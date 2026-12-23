#include <sysio/chain/account_object.hpp>
#include <sysio/chain/apply_context.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/chain/kv_context.hpp>
#include <sysio/chain/producer_schedule.hpp>
#include <sysio/chain/transaction.hpp>
#include <sysio/chain/wasm_interface.hpp>
#include <sysio/chain/webassembly/common.hpp>
#include <sysio/testing/tester.hpp>

#include "test_utils.hpp"

#include <crypto/ecdsa_forms.hpp>

#include <fc/io/raw.hpp>
#include <fc/scoped_exit.hpp>
#include <fmt/format.h>
#include <magic_enum/magic_enum.hpp>

#include <boost/test/unit_test.hpp>

#include <array>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#ifdef SYSIO_NATIVE_MODULE_RUNTIME_ENABLED
   #include <sysio/chain/webassembly/native-module/native_context_stack.hpp>
/// Native exports a contract built as a shared library calls: the asserts, the two that take a flag, and the ones the
/// overlap test calls.
extern "C" {
void sha256(const char* data, uint32_t data_len, char* hash, uint32_t hash_len);
void assert_sha256(const char* data, uint32_t data_len, const char* hash, uint32_t hash_len);
void get_resource_limits(uint64_t account, int64_t* ram_bytes, int64_t* net_weight, int64_t* cpu_weight);
int32_t kv_it_read(int32_t handle, uint32_t offset, char* key, uint32_t key_len, char* value, uint32_t value_len,
                   uint32_t* key_size, uint32_t* value_size);
void sysio_assert_message(const char* msg, uint32_t msg_len);
void sysio_assert_code(uint64_t code);
void blake2_f(uint32_t rounds, const char* state, uint32_t state_len, const char* msg, uint32_t msg_len,
              const char* t0_offset, uint32_t t0_len, const char* t1_offset, uint32_t t1_len, bool final,
              char* result, uint32_t result_len);
void sha3(const char* data, uint32_t data_len, char* hash, uint32_t hash_len, bool keccak);
}
#endif

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::testing;
using sysio::test_utils::to_wast_string;
using fc::crypto::signing_purpose;

// Every value a protocol feature might one day give a meaning has to abort until then, or contracts that pass it today
// would change behavior when the feature lands. These contracts are hand-written wast so they can pass what a compiled
// contract cannot, such as 2 for a bool.
namespace {

constexpr auto contract     = "intrinsic"_n;
constexpr auto other_account = "target"_n;

/// Where a test's packed argument sits in linear memory. Everything below it stays zero, which the calls use as buffers.
constexpr uint32_t data_offset = 1024;

/// A zero digest, in the zeroed memory below data_offset.
constexpr uint32_t digest_offset = 64;

/// The size of the digest a signature covers.
constexpr uint32_t digest_size = 32;

/// Flags take 0 or 1. These cover the next value up, a set high bit, and the patterns a narrowing conversion would miss.
constexpr std::array<int32_t, 4> junk_flags{2, 256, 65536, -1};

/// Versions, formats and exit codes take 0 today.
constexpr std::array<int32_t, 3> junk_versions{1, 2, -1};

constexpr auto flag_error     = "intrinsic flag must be 0 or 1";
constexpr auto trailing_error = "trailing bytes after the packed argument";
constexpr char junk_byte      = 0;

/**
 * A contract whose apply makes one intrinsic call.
 * @param intrinsic name imported from env, bound to $f
 * @param signature its wast signature
 * @param call the body of apply
 * @param data placed at data_offset
 */
std::string wast_calling(std::string_view intrinsic, std::string_view signature, std::string_view call,
                         const bytes& data = {}) {
   return fmt::format(R"=====(
(module
 (import "env" "{}" (func $f {}))
 (memory $0 1)
 (data (i32.const {}) "{}")
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
  {}
 )
)
)=====",
                      intrinsic, signature, data_offset, to_wast_string(data), call);
}

template <typename T>
bytes pack_with_junk(const T& value) {
   bytes packed = fc::raw::pack(value);
   packed.push_back(junk_byte);
   return packed;
}

/// Where recover_key writes the key it recovers, in the zeroed memory below data_offset, and the room it has there.
constexpr uint32_t recovered_key_offset   = 512;
constexpr int32_t  recovered_key_capacity = 128;

/// What recover_key returns when it recovers no key.
constexpr int32_t recover_key_failure = -1;

/// The WebAuthn key the signature size tests sign with.
mock::webauthn_private_key webauthn_key() {
   return base_tester::get_private_key<mock::webauthn_private_key>(contract, "active");
}

/// An ECDSA signature over the zero digest at digest_offset, and the key that made it, both packed.
struct ecdsa_signature {
   fc::crypto::signature::sig_type type;
   bytes                           signature;
   bytes                           public_key;
};

/// A signature of each ECDSA type: K1, R1, WebAuthn and EM.
std::vector<ecdsa_signature> ecdsa_signatures() {
   const auto signed_by = [](const auto& key) {
      const fc::crypto::signature sig = key.sign(digest_type{}, signing_purpose::message);
      return ecdsa_signature{sig.type(), fc::raw::pack(sig), fc::raw::pack(key.get_public_key())};
   };
   return {signed_by(base_tester::get_private_key(contract, "active")),
           signed_by(base_tester::get_private_key<fc::crypto::r1::private_key_shim>(contract, "active")),
           signed_by(webauthn_key()),
           signed_by(base_tester::get_private_key<fc::em::private_key_shim>(contract, "active"))};
}

/// A contract that aborts unless recover_key returns @p expected for @p sig.
std::string recover_key_returning(const bytes& sig, int32_t expected) {
   return wast_calling("recover_key", "(param i32 i32 i32 i32 i32 i32) (result i32)",
                       fmt::format("(if (i32.ne (call $f (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}) "
                                   "(i32.const {}) (i32.const {})) (i32.const {})) (then (unreachable)))",
                                   digest_offset, digest_size, data_offset, sig.size(), recovered_key_offset,
                                   recovered_key_capacity, expected),
                       sig);
}

/// A contract that calls assert_recover_key with @p sig and @p public_key.
std::string assert_recover_key_with(const bytes& sig, const bytes& public_key) {
   bytes data = sig;
   data.insert(data.end(), public_key.begin(), public_key.end());
   return wast_calling("assert_recover_key", "(param i32 i32 i32 i32 i32 i32)",
                       fmt::format("(call $f (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}) "
                                   "(i32.const {}) (i32.const {}))",
                                   digest_offset, digest_size, data_offset, sig.size(), data_offset + sig.size(),
                                   public_key.size()),
                       data);
}

struct value_tester : validating_tester {
   value_tester() {
      create_accounts({contract, other_account});
      const std::string placeholder = wast_calling("print_fmt", "(param i32 i32 i32 i32)",
                                                   "(call $f (i32.const 0) (i32.const 0) (i32.const 0) (i32.const 0))");
      set_code(contract, placeholder.c_str());
      set_code(other_account, placeholder.c_str());
      set_privileged(contract);
      produce_block();
   }

   /// A signed transaction with one action to the contract.
   signed_transaction call_to_contract() {
      signed_transaction trx;
      trx.actions.emplace_back(vector<permission_level>{{contract, config::active_name}}, contract, ""_n, bytes{});
      set_transaction_headers(trx);
      trx.sign(get_private_key(contract, "active"), get_chain_id());
      return trx;
   }

   /// Deploys the wast and pushes one action to it.
   void run(const std::string& wast) {
      set_code(contract, wast.c_str());
      produce_block();
      signed_transaction trx = call_to_contract();
      push_transaction(trx);
      produce_block();
   }
};

/// One intrinsic with a closed-set argument. `call` has a {} where the value goes.
struct value_case {
   std::string_view intrinsic;
   std::string_view signature;
   std::string_view call;

   std::string with(int64_t value) const {
      return wast_calling(intrinsic, signature, fmt::format(fmt::runtime(call), value));
   }
};

constexpr value_case sha3_keccak{"sha3", "(param i32 i32 i32 i32 i32)",
                                 "(call $f (i32.const 0) (i32.const 0) (i32.const 64) (i32.const 32) (i32.const {}))"};

constexpr value_case blake2_f_final{"blake2_f", "(param i32 i32 i32 i32 i32 i32 i32 i32 i32 i32 i32 i32)",
                                    R"((call $f (i32.const 12) (i32.const 0) (i32.const 64) (i32.const 64)
                                       (i32.const 128) (i32.const 192) (i32.const 8) (i32.const 200) (i32.const 8)
                                       (i32.const {}) (i32.const 208) (i32.const 64)))"};

constexpr value_case sysio_exit_code{"sysio_exit", "(param i32)", "(call $f (i32.const {}))"};

constexpr value_case code_hash_version{"get_code_hash", "(param i64 i32 i32 i32) (result i32)",
                                       "(drop (call $f (get_local $0) (i32.const {}) (i32.const 0) (i32.const 64)))"};

constexpr value_case wasm_parameters_version{"get_wasm_parameters_packed", "(param i32 i32 i32) (result i32)",
                                             "(drop (call $f (i32.const 0) (i32.const 0) (i32.const {})))"};

constexpr value_case finalizer_format{"set_finalizers", "(param i64 i32 i32)",
                                      "(call $f (i64.const {}) (i32.const 0) (i32.const 1))"};

/// One packed argument, with the call that reads it from data_offset. `call` has a {} for its size.
struct packed_case {
   std::string_view intrinsic;
   std::string_view signature;
   std::string_view call;

   std::string with(const bytes& data) const {
      return wast_calling(intrinsic, signature, fmt::format(fmt::runtime(call), data_offset, data.size()), data);
   }
};

constexpr std::string_view one_span_signature = "(param i32 i32)";
constexpr std::string_view one_span_call      = "(call $f (i32.const {}) (i32.const {}))";

/// Calls with the packed argument in each of the three spans check_transaction_authorization reads.
constexpr std::string_view trx_auth_signature = "(param i32 i32 i32 i32 i32 i32) (result i32)";

/// The KV arguments with a closed range, on every call that takes one. One byte at address 8 serves as each key and
/// stored value, the empty spans start there too, kv_get writes its value at 1000 (an output may not overlap another
/// argument), and the two size outputs sit at 64 and 68.
constexpr std::string_view kv_lookup_signature = "(param i32 i64 i32 i32 i32 i32) (result i32)";
constexpr std::string_view kv_value_signature  = "(param i32 i64 i32 i32 i32 i32 i32) (result i32)";
constexpr std::string_view kv_move_signature   = "(param i32 i32 i32 i32 i32 i32 i32) (result i32)";
constexpr std::string_view kv_seek_signature   = "(param i32 i32 i32 i32 i32 i32 i32 i32 i32) (result i32)";
constexpr std::string_view kv_read_signature   = "(param i32 i32 i32 i32 i32 i32 i32 i32) (result i32)";

constexpr std::array<value_case, 9> kv_table_id_calls{{
   {"kv_set", kv_value_signature,
    R"((drop (call $f (i32.const {}) (get_local $0) (i32.const 8) (i32.const 1) (i32.const 8) (i32.const 1)
       (i32.const 0))))"},
   {"kv_erase", "(param i32 i32 i32) (result i32)", "(drop (call $f (i32.const {}) (i32.const 8) (i32.const 1)))"},
   {"kv_get", kv_value_signature,
    R"((drop (call $f (i32.const {}) (get_local $0) (i32.const 8) (i32.const 1) (i32.const 0) (i32.const 1000)
       (i32.const 1))))"},
   {"kv_idx_store", kv_lookup_signature,
    "(drop (call $f (i32.const {}) (get_local $0) (i32.const 8) (i32.const 1) (i32.const 8) (i32.const 1)))"},
   {"kv_idx_update", "(param i32 i64 i32 i32 i32 i32 i32 i32) (result i32)",
    R"((drop (call $f (i32.const {}) (get_local $0) (i32.const 8) (i32.const 1) (i32.const 8) (i32.const 1)
       (i32.const 8) (i32.const 1))))"},
   {"kv_idx_erase", "(param i32 i32 i32 i32 i32) (result i32)",
    "(drop (call $f (i32.const {}) (i32.const 8) (i32.const 1) (i32.const 8) (i32.const 1)))"},
   {"kv_it_create", kv_lookup_signature,
    "(drop (call $f (i32.const {}) (get_local $0) (i32.const 8) (i32.const 0) (i32.const 8) (i32.const 0)))"},
   {"kv_idx_create", kv_lookup_signature,
    "(drop (call $f (i32.const {}) (get_local $0) (i32.const 8) (i32.const 0) (i32.const 8) (i32.const 0)))"},
   {"kv_idx_find", kv_lookup_signature,
    "(drop (call $f (i32.const {}) (get_local $0) (i32.const 8) (i32.const 0) (i32.const 8) (i32.const 1)))"},
}};

constexpr value_case kv_set_mode_argument{
   "kv_set", kv_value_signature,
   R"((drop (call $f (i32.const 1) (get_local $0) (i32.const 8) (i32.const 1) (i32.const 8) (i32.const 1)
      (i32.const {}))))"};

/// kv_set with a mode that is never valid, and the table id to fill in.
constexpr value_case kv_set_with_junk_mode{
   "kv_set", kv_value_signature,
   R"((drop (call $f (i32.const {}) (get_local $0) (i32.const 8) (i32.const 1) (i32.const 8) (i32.const 1)
      (i32.const -1))))"};

constexpr std::string_view kv_move_call =
   R"((drop (call $f (i32.const {}) (i32.const 8) (i32.const 0) (i32.const 8) (i32.const 0) (i32.const 64)
      (i32.const 68))))";
constexpr std::string_view kv_seek_call =
   R"((drop (call $f (i32.const {}) (i32.const 8) (i32.const 0) (i32.const 8) (i32.const 0) (i32.const 8) (i32.const 0)
      (i32.const 64) (i32.const 68))))";
constexpr std::string_view kv_read_call =
   R"((drop (call $f (i32.const {}) (i32.const 0) (i32.const 8) (i32.const 0) (i32.const 8) (i32.const 0) (i32.const 64)
      (i32.const 68))))";
constexpr std::string_view kv_destroy_call = "(call $f (i32.const {}))";

constexpr std::array<value_case, 5> kv_row_handle_calls{{{"kv_it_next", kv_move_signature, kv_move_call},
                                                         {"kv_it_prev", kv_move_signature, kv_move_call},
                                                         {"kv_it_lower_bound", kv_seek_signature, kv_seek_call},
                                                         {"kv_it_read", kv_read_signature, kv_read_call},
                                                         {"kv_it_destroy", "(param i32)", kv_destroy_call}}};

constexpr std::array<value_case, 5> kv_entry_handle_calls{{{"kv_idx_next", kv_move_signature, kv_move_call},
                                                           {"kv_idx_prev", kv_move_signature, kv_move_call},
                                                           {"kv_idx_lower_bound", kv_seek_signature, kv_seek_call},
                                                           {"kv_idx_read", kv_move_signature, kv_move_call},
                                                           {"kv_idx_destroy", "(param i32)", kv_destroy_call}}};

constexpr int32_t top_bit = std::numeric_limits<int32_t>::min();

/// Past the top table id, with the values a narrowing to uint16_t would turn into a live id.
constexpr std::array<int32_t, 4> junk_table_ids{65536, 65537, top_bit, -1};

/// Past the last kv_set mode, with the values a narrowing to a byte or a short would turn into a live mode.
constexpr std::array<int32_t, 5> junk_kv_modes{3, 256, 65536, top_bit, -1};

/**
 * The handles a call must refuse while `live` is open. Two are slots that were never opened, one is the same slot in
 * the other pool, and the rest set a reserved bit, which a check that only masked a handle down to its slot would take
 * for `live`. -1 means no handle.
 */
std::array<int32_t, 7> junk_handles(int32_t live) {
   constexpr int32_t unopened_slot = 1;
   constexpr int32_t top_slot      = kv_handle_slot_index_mask;
   constexpr int32_t low_reserved  = kv_handle_slot_index_mask + 1;
   constexpr int32_t high_reserved = kv_secondary_handle_tag << 1;
   constexpr int32_t other_pool    = kv_secondary_handle_tag;
   return {live | unopened_slot, live | top_slot, live ^ other_pool, live | low_reserved, live | high_reserved,
           live | top_bit,       -1};
}

/// The call `use` makes, after opening one iterator of each family so that slot 0 is live in both pools.
std::string wast_with_open_iterators(const value_case& use, int32_t handle) {
   return fmt::format(R"=====(
(module
 (import "env" "kv_it_create" (func $open_rows {0}))
 (import "env" "kv_idx_create" (func $open_entries {0}))
 (import "env" "{1}" (func $f {2}))
 (memory $0 1)
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
  (drop (call $open_rows (i32.const 1) (get_local $0) (i32.const 8) (i32.const 0) (i32.const 8) (i32.const 0)))
  (drop (call $open_entries (i32.const 1) (get_local $0) (i32.const 8) (i32.const 0) (i32.const 8) (i32.const 0)))
  {3}
 )
)
)=====",
                      kv_lookup_signature, use.intrinsic, use.signature, fmt::format(fmt::runtime(use.call), handle));
}

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(intrinsic_value_tests)

BOOST_FIXTURE_TEST_CASE(flags_take_zero_or_one, value_tester) { try {
   for (const auto& flag : {sha3_keccak, blake2_f_final}) {
      BOOST_TEST_CONTEXT(flag.intrinsic) {
         run(flag.with(0));
         run(flag.with(1));
         for (const int32_t junk : junk_flags)
            BOOST_CHECK_EXCEPTION(run(flag.with(junk)), wasm_execution_error, fc_exception_message_contains(flag_error));
      }
   }
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(set_privileged_takes_zero_or_one, value_tester) { try {
   const std::string call = fmt::format("(call $f (i64.const {}) (i32.const {{}}))", other_account.to_uint64_t());
   const value_case set_privileged_flag{"set_privileged", "(param i64 i32)", call};

   const auto target_is_privileged = [&] {
      return control->db().get<account_metadata_object, by_name>(other_account).is_privileged();
   };

   run(set_privileged_flag.with(1));
   BOOST_CHECK(target_is_privileged());
   run(set_privileged_flag.with(0));
   BOOST_CHECK(!target_is_privileged());
   for (const int32_t junk : junk_flags) {
      BOOST_CHECK_EXCEPTION(run(set_privileged_flag.with(junk)), wasm_execution_error,
                            fc_exception_message_contains(flag_error));
   }
} FC_LOG_AND_RETHROW() }

// The asserts take no condition: the contract tests its own, and each call aborts.
BOOST_FIXTURE_TEST_CASE(asserts_always_abort, value_tester) { try {
   const std::string message = wast_calling("sysio_assert_message", "(param i32 i32)",
                                            fmt::format("(call $f (i32.const {}) (i32.const 4))", data_offset),
                                            bytes{'o', 'o', 'p', 's'});
   BOOST_CHECK_EXCEPTION(run(message), sysio_assert_message_exception,
                         fc_exception_message_is("assertion failure with message: oops"));

   constexpr uint64_t assert_code = 7;
   const std::string code = wast_calling("sysio_assert_code", "(param i64)",
                                         fmt::format("(call $f (i64.const {}))", assert_code));
   BOOST_CHECK_EXCEPTION(run(code), sysio_assert_code_exception, [&](const sysio_assert_code_exception& e) {
      return e.error_code == assert_code;
   });
} FC_LOG_AND_RETHROW() }

#ifdef SYSIO_NATIVE_MODULE_RUNTIME_ENABLED
// A native contract passes the two flags as bool, the CDT's type, so each takes 0 or 1 and selects a different result.
// The asserts abort without a condition.
BOOST_FIXTURE_TEST_CASE(native_exports_take_zero_or_one, value_tester) { try {
   constexpr uint32_t blake2_rounds   = 12;
   constexpr uint64_t assert_code     = 7;
   std::array<char, 64>  blake2_state{};
   std::array<char, 128> blake2_message{};
   std::array<char, 8>   blake2_offset{};
   std::array<char, 32>  digest{};

   const auto call_blake2_f = [&](bool final) {
      std::array<char, 64> result{};
      ::blake2_f(blake2_rounds, blake2_state.data(), blake2_state.size(), blake2_message.data(), blake2_message.size(),
                 blake2_offset.data(), blake2_offset.size(), blake2_offset.data(), blake2_offset.size(), final,
                 result.data(), result.size());
      return result;
   };
   const auto call_sha3 = [&](bool keccak) {
      ::sha3(blake2_state.data(), blake2_state.size(), digest.data(), digest.size(), keccak);
      return digest;
   };

   test_utils::with_interface(*this, call_to_contract(), [&](webassembly::interface& host, transaction_context&) {
      webassembly::native_module::native_context_stack::guard guard(&host);

      BOOST_CHECK_THROW(::sysio_assert_message("", 0), sysio_assert_message_exception);
      BOOST_CHECK_THROW(::sysio_assert_code(assert_code), sysio_assert_code_exception);
      BOOST_CHECK(call_blake2_f(false) != call_blake2_f(true));
      BOOST_CHECK(call_sha3(false) != call_sha3(true));
   });
} FC_LOG_AND_RETHROW() }
#endif

// An output over another argument aborts the same way whether the contract runs as WASM or natively. Outputs next to an
// input pass, and so do inputs over each other: assert_sha256 then gets as far as comparing the hash.
BOOST_FIXTURE_TEST_CASE(output_overlap_aborts_as_wasm_and_natively, value_tester) { try {
   fc_exception_message_contains overlap("pointers not allowed to alias");
   fc_exception_message_contains mismatch("hash mismatch");

   // Each call leaves one address open: the hash, the second limit, and the key size.
   constexpr value_case sha256_at{"sha256", "(param i32 i32 i32 i32)",
                                  "(call $f (i32.const 64) (i32.const 64) (i32.const {}) (i32.const 32))"};
   constexpr value_case assert_sha256_at{"assert_sha256", "(param i32 i32 i32 i32)",
                                         "(call $f (i32.const 64) (i32.const 64) (i32.const {}) (i32.const 32))"};
   constexpr value_case resource_limits_at{"get_resource_limits", "(param i64 i32 i32 i32)",
                                           "(call $f (get_local $0) (i32.const 64) (i32.const {}) (i32.const 80))"};
   constexpr value_case kv_size_at{"kv_it_read", "(param i32 i32 i32 i32 i32 i32 i32 i32) (result i32)",
                                   "(drop (call $f (i32.const 0) (i32.const 0) (i32.const 64) (i32.const 8) "
                                   "(i32.const 72) (i32.const 8) (i32.const {}) (i32.const 96)))"};
   // The seek is an input: it may not lie over the key size, an output.
   constexpr value_case kv_seek_at{"kv_it_lower_bound", "(param i32 i32 i32 i32 i32 i32 i32 i32 i32) (result i32)",
                                   "(drop (call $f (i32.const 0) (i32.const {}) (i32.const 4) (i32.const 128) "
                                   "(i32.const 8) (i32.const 136) (i32.const 8) (i32.const 96) (i32.const 100)))"};
   BOOST_CHECK_EXCEPTION(run(kv_size_at.with(76)), wasm_exception, overlap);
   BOOST_CHECK_EXCEPTION(run(kv_seek_at.with(94)), wasm_exception, overlap);
   BOOST_CHECK_EXCEPTION(run(resource_limits_at.with(64)), wasm_exception, overlap);
   run(resource_limits_at.with(72));
   BOOST_CHECK_EXCEPTION(run(assert_sha256_at.with(96)), crypto_api_exception, mismatch);
   BOOST_CHECK_EXCEPTION(run(sha256_at.with(96)), wasm_exception, overlap);
   run(sha256_at.with(128));

#ifdef SYSIO_NATIVE_MODULE_RUNTIME_ENABLED
   test_utils::with_interface(*this, call_to_contract(), [&](webassembly::interface& host, transaction_context&) {
      webassembly::native_module::native_context_stack::guard guard(&host);

      std::array<char, 96> buffer{};
      char* const          data = buffer.data();
      BOOST_CHECK_EXCEPTION(::sha256(data, 64, data + 32, 32), wasm_exception, overlap);
      BOOST_CHECK_NO_THROW(::sha256(data, 64, data + 64, 32));
      BOOST_CHECK_EXCEPTION(::assert_sha256(data, 64, data + 32, 32), crypto_api_exception, mismatch);

      std::array<int64_t, 3> limits{};
      const uint64_t         account = contract.to_uint64_t();
      BOOST_CHECK_EXCEPTION(::get_resource_limits(account, &limits[0], &limits[0], &limits[2]), wasm_exception, overlap);
      BOOST_CHECK_NO_THROW(::get_resource_limits(account, &limits[0], &limits[1], &limits[2]));

      std::array<uint32_t, 8> words{};
      char* const             key   = reinterpret_cast<char*>(&words[0]);
      char* const             value = reinterpret_cast<char*>(&words[2]);
      BOOST_CHECK_EXCEPTION(::kv_it_read(0, 0, key, 8, value, 8, &words[3], &words[6]), wasm_exception, overlap);
   });
#endif
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(checked_bool_accepts_only_zero_and_one) { try {
   BOOST_CHECK(!checked_bool(0));
   BOOST_CHECK(checked_bool(1));
   for (const int32_t junk : junk_flags) {
      BOOST_CHECK_EXCEPTION(checked_bool(static_cast<uint32_t>(junk)), wasm_execution_error,
                            fc_exception_message_contains(flag_error));
   }
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(reserved_error_codes_abort_as_restricted, value_tester) { try {
   constexpr value_case assert_code{"sysio_assert_code", "(param i64)", "(call $f (i64.const {}))"};
   const auto first_reserved = static_cast<int64_t>(static_cast<uint64_t>(system_error_code::generic_system_error));

   BOOST_CHECK_THROW(run(assert_code.with(first_reserved - 1)), sysio_assert_code_exception);
   BOOST_CHECK_THROW(run(assert_code.with(first_reserved)), restricted_error_code_exception);
   BOOST_CHECK_THROW(run(assert_code.with(-1)), restricted_error_code_exception);
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(sha3_output_must_be_one_digest, value_tester) { try {
   constexpr value_case sha3_output{"sha3", "(param i32 i32 i32 i32 i32)",
                                    "(call $f (i32.const 0) (i32.const 0) (i32.const 64) (i32.const {}) (i32.const 1))"};
   run(sha3_output.with(32));
   for (const int32_t junk : {0, 16, 31, 33, 64}) {
      BOOST_CHECK_EXCEPTION(run(sha3_output.with(junk)), wasm_execution_error,
                            fc_exception_message_contains("sha3: digest must be 32 bytes"));
   }
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(exit_code_must_be_zero, value_tester) { try {
   run(sysio_exit_code.with(0));
   for (const int32_t junk : junk_versions) {
      BOOST_CHECK_EXCEPTION(run(sysio_exit_code.with(junk)), wasm_execution_error,
                            fc_exception_message_contains("sysio_exit code must be 0"));
   }
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(struct_versions_must_be_known, value_tester) { try {
   run(code_hash_version.with(0));
   run(wasm_parameters_version.with(0));
   for (const int32_t junk : junk_versions) {
      BOOST_CHECK_EXCEPTION(run(code_hash_version.with(junk)), wasm_execution_error,
                            fc_exception_message_contains("Unknown struct version"));
      BOOST_CHECK_THROW(run(wasm_parameters_version.with(junk)), wasm_config_unknown_version);
   }
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(closed_sets_reject_the_next_value, value_tester) { try {
   constexpr int64_t past_32_bits = int64_t{1} << 32;
   for (const int64_t junk : {int64_t{1}, past_32_bits}) {
      BOOST_CHECK_EXCEPTION(run(finalizer_format.with(junk)), wasm_execution_error,
                            fc_exception_message_contains("unknown format"));
   }
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(packed_arguments_reject_trailing_bytes, value_tester) { try {
   const auto& gpo = control->get_global_properties();
   const vector<permission_level> contract_active{{contract, config::active_name}};
   const action self_action{contract_active, contract, "x"_n, bytes{}};

   const bytes wasm_config_bytes = fc::raw::pack(gpo.wasm_configuration);
   const auto versioned_wasm_parameters = [&](uint32_t version) {
      bytes packed = fc::raw::pack(version);
      packed.insert(packed.end(), wasm_config_bytes.begin(), wasm_config_bytes.end());
      return packed;
   };

   const packed_case set_wasm_parameters{"set_wasm_parameters_packed", one_span_signature, one_span_call};
   BOOST_CHECK_THROW(run(set_wasm_parameters.with(versioned_wasm_parameters(1))), wasm_config_unknown_version);

   const packed_case send_inline{"send_inline", one_span_signature, one_span_call};
   const packed_case set_parameters{"set_parameters_packed", one_span_signature, one_span_call};

   bytes wasm_parameters = versioned_wasm_parameters(0);
   wasm_parameters.push_back(junk_byte);

   constexpr std::string_view finalizers_call   = "(call $f (i64.const 0) (i32.const {}) (i32.const {}))";
   constexpr std::string_view parameters_call =
      "(drop (call $f (i32.const {}) (i32.const {}) (i32.const 0) (i32.const 0)))";

   const packed_case get_parameters{"get_parameters_packed", "(param i32 i32 i32 i32) (result i32)", parameters_call};
   const packed_case set_proposed_producers{"set_proposed_producers", one_span_signature, one_span_call};
   const packed_case set_finalizers{"set_finalizers", "(param i64 i32 i32)", finalizers_call};

   const std::vector<producer_authority> no_producers;
   const std::vector<fc::unsigned_int> no_ids;
   // threshold, then an empty finalizer list
   const bytes empty_finalizer_policy(sizeof(uint64_t) + 1, junk_byte);
   bytes finalizer_policy = empty_finalizer_policy;
   finalizer_policy.push_back(junk_byte);

   const std::vector<std::pair<packed_case, bytes>> cases{
      {send_inline, pack_with_junk(self_action)},
      {set_wasm_parameters, wasm_parameters},
      {set_parameters, pack_with_junk(no_ids)},
      {get_parameters, pack_with_junk(no_ids)},
      {set_proposed_producers, pack_with_junk(no_producers)},
      {set_finalizers, finalizer_policy},
   };

   for (const auto& [argument, data] : cases) {
      BOOST_TEST_CONTEXT(argument.intrinsic) {
         BOOST_CHECK_EXCEPTION(run(argument.with(data)), wasm_execution_error,
                               fc_exception_message_contains(trailing_error));
      }
   }

   // The loop above would also pass against a check that refused everything, so each argument has to read at its exact
   // size. The inline actions go to other_account, as a contract sending itself this call would repeat it forever.
   const action target_action{contract_active, other_account, "x"_n, bytes{}};
   const std::vector<std::pair<packed_case, bytes>> exact_cases{
      {send_inline, fc::raw::pack(target_action)},
      {set_wasm_parameters, versioned_wasm_parameters(0)},
      {set_parameters, fc::raw::pack(no_ids)},
      {get_parameters, fc::raw::pack(no_ids)},
   };
   for (const auto& [argument, data] : exact_cases) {
      BOOST_TEST_CONTEXT(argument.intrinsic) {
         BOOST_CHECK_NO_THROW(run(argument.with(data)));
      }
   }

   // The empty lists read at their exact size too, and stop at the validation behind the trailing check.
   BOOST_CHECK_EXCEPTION(run(set_proposed_producers.with(fc::raw::pack(no_producers))), wasm_execution_error,
                         fc_exception_message_contains("producer schedule must not be empty"));
   BOOST_CHECK_EXCEPTION(run(set_finalizers.with(empty_finalizer_policy)), wasm_execution_error,
                         fc_exception_message_contains("finalizers must not be empty"));
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(authorization_arguments_reject_trailing_bytes, value_tester) { try {
   const bytes trx          = fc::raw::pack(transaction{});
   const bytes empty_list   = fc::raw::pack(flat_set<public_key_type>{});
   const bytes junk_trx     = pack_with_junk(transaction{});
   const bytes junk_list    = pack_with_junk(flat_set<public_key_type>{});

   // Lays out trx, then keys, then permissions at data_offset and passes each span.
   const auto check_authorization = [&](const bytes& trx_data, const bytes& keys, const bytes& permissions) {
      bytes data = trx_data;
      data.insert(data.end(), keys.begin(), keys.end());
      data.insert(data.end(), permissions.begin(), permissions.end());
      const uint32_t keys_offset        = data_offset + trx_data.size();
      const uint32_t permissions_offset = keys_offset + keys.size();
      return wast_calling("check_transaction_authorization", trx_auth_signature,
                          fmt::format("(drop (call $f (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}) "
                                      "(i32.const {}) (i32.const {})))",
                                      data_offset, trx_data.size(), keys_offset, keys.size(), permissions_offset,
                                      permissions.size()),
                          data);
   };

   run(check_authorization(trx, empty_list, empty_list));
   BOOST_CHECK_EXCEPTION(run(check_authorization(junk_trx, empty_list, empty_list)), wasm_execution_error,
                         fc_exception_message_contains(trailing_error));
   BOOST_CHECK_EXCEPTION(run(check_authorization(trx, junk_list, empty_list)), wasm_execution_error,
                         fc_exception_message_contains(trailing_error));
   BOOST_CHECK_EXCEPTION(run(check_authorization(trx, empty_list, junk_list)), wasm_execution_error,
                         fc_exception_message_contains(trailing_error));

   transaction with_extension;
   with_extension.transaction_extensions.emplace_back(uint16_t{0}, std::vector<char>{});
   BOOST_CHECK_THROW(run(check_authorization(fc::raw::pack(with_extension), empty_list, empty_list)),
                     invalid_transaction_extension);

   transaction with_context_free_action;
   with_context_free_action.context_free_actions.emplace_back(vector<permission_level>{}, contract, ""_n, bytes{});
   BOOST_CHECK_EXCEPTION(run(check_authorization(fc::raw::pack(with_context_free_action), empty_list, empty_list)),
                         transaction_exception, fc_exception_message_is("context-free actions are not supported"));

   // sysio.msig checks its delayed proposals through this call, so a delay is accepted.
   transaction delayed;
   delayed.delay_sec = 1;
   run(check_authorization(fc::raw::pack(delayed), empty_list, empty_list));

   const auto check_permission = [&](const bytes& keys, const bytes& permissions) {
      bytes data = keys;
      data.insert(data.end(), permissions.begin(), permissions.end());
      return wast_calling("check_permission_authorization", "(param i64 i64 i32 i32 i32 i32) (result i32)",
                          fmt::format("(drop (call $f (get_local $0) (i64.const {}) (i32.const {}) (i32.const {}) "
                                      "(i32.const {}) (i32.const {})))",
                                      static_cast<int64_t>(config::active_name.to_uint64_t()), data_offset, keys.size(),
                                      data_offset + keys.size(), permissions.size()),
                          data);
   };

   run(check_permission(empty_list, empty_list));
   BOOST_CHECK_EXCEPTION(run(check_permission(junk_list, empty_list)), wasm_execution_error,
                         fc_exception_message_contains(trailing_error));
   BOOST_CHECK_EXCEPTION(run(check_permission(empty_list, junk_list)), wasm_execution_error,
                         fc_exception_message_contains(trailing_error));
} FC_LOG_AND_RETHROW() }

// A valid WebAuthn key reaches the check that it is not the signature's type, so that error shows the key unpacked.
BOOST_FIXTURE_TEST_CASE(webauthn_keys_reject_unknown_user_presence, value_tester) { try {
   using fc::crypto::webauthn::public_key;
   constexpr std::size_t compressed_key_size = 33;

   const auto key        = get_private_key(contract, "active");
   const bytes signature = fc::raw::pack(key.sign(digest_type{}, signing_purpose::message));

   const auto assert_recover = [&](uint8_t presence) {
      bytes data = signature;
      data.push_back(static_cast<char>(magic_enum::enum_integer(fc::crypto::public_key::key_type::wa)));
      data.resize(data.size() + compressed_key_size, 0);
      data.push_back(static_cast<char>(presence));
      const bytes rpid = fc::raw::pack(std::string{"wire.network"});
      data.insert(data.end(), rpid.begin(), rpid.end());
      return wast_calling("assert_recover_key", "(param i32 i32 i32 i32 i32 i32)",
                          fmt::format("(call $f (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}) "
                                      "(i32.const {}))",
                                      digest_offset, digest_size, data_offset, signature.size(), data_offset + signature.size(),
                                      data.size() - signature.size()),
                          data);
   };

   for (const auto presence : magic_enum::enum_values<public_key::user_presence_t>())
      BOOST_CHECK_THROW(run(assert_recover(magic_enum::enum_integer(presence))), crypto_api_exception);

   const uint8_t next_value = magic_enum::enum_count<public_key::user_presence_t>();
   for (const uint8_t junk : {next_value, uint8_t{255}}) {
      BOOST_CHECK_EXCEPTION(run(assert_recover(junk)), fc::assert_exception,
                            fc_exception_message_contains("unknown user presence"));
   }
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(signature_arguments_reject_trailing_bytes, value_tester) { try {
   const auto key         = get_private_key(contract, "active");
   const bytes signature  = fc::raw::pack(key.sign(digest_type{}, signing_purpose::message));
   const bytes public_key = fc::raw::pack(key.get_public_key());
   const bytes junk_signature  = pack_with_junk(key.sign(digest_type{}, signing_purpose::message));
   const bytes junk_public_key = pack_with_junk(key.get_public_key());

   const auto assert_recover = [&](const bytes& sig, const bytes& pub) {
      bytes data = sig;
      data.insert(data.end(), pub.begin(), pub.end());
      return wast_calling("assert_recover_key", "(param i32 i32 i32 i32 i32 i32)",
                          fmt::format("(call $f (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}) "
                                      "(i32.const {}))",
                                      digest_offset, digest_size, data_offset, sig.size(), data_offset + sig.size(), pub.size()),
                          data);
   };

   run(assert_recover(signature, public_key));
   BOOST_CHECK_EXCEPTION(run(assert_recover(junk_signature, public_key)), wasm_execution_error,
                         fc_exception_message_contains(trailing_error));
   BOOST_CHECK_EXCEPTION(run(assert_recover(signature, junk_public_key)), wasm_execution_error,
                         fc_exception_message_contains(trailing_error));
} FC_LOG_AND_RETHROW() }

// recover_key reports a malformed signature as -1 so a contract can refuse untrusted input without aborting.
BOOST_FIXTURE_TEST_CASE(recover_key_returns_failure_on_trailing_bytes, value_tester) { try {
   const auto recover = [](const bytes& sig, std::string_view comparison) {
      const auto call = fmt::format(
         "(if ({} (call $recover (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}) (i32.const 512) "
         "(i32.const 128)) (i32.const -1)) (then (unreachable)))",
         comparison, digest_offset, digest_size, data_offset, sig.size());
      return fmt::format(R"=====(
(module
 (import "env" "recover_key" (func $recover (param i32 i32 i32 i32 i32 i32) (result i32)))
 (memory $0 1)
 (data (i32.const {}) "{}")
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
  {}
 )
)
)=====",
                         data_offset, to_wast_string(sig), call);
   };

   constexpr std::string_view recovered     = "i32.eq"; // traps if recover_key failed
   constexpr std::string_view not_recovered = "i32.ne"; // traps if recover_key succeeded

   const auto key = get_private_key(contract, "active");
   run(recover(fc::raw::pack(key.sign(digest_type{}, signing_purpose::message)), recovered));
   run(recover(pack_with_junk(key.sign(digest_type{}, signing_purpose::message)), not_recovered));
} FC_LOG_AND_RETHROW() }

// recover_key and assert_recover_key take either s of an ECDSA signature: n - s with the other recovery id recovers the
// same key.
BOOST_FIXTURE_TEST_CASE(high_s_signatures_recover_the_signing_key, value_tester) { try {
   for (const ecdsa_signature& signed_digest : ecdsa_signatures()) {
      BOOST_TEST_CONTEXT(magic_enum::enum_name(signed_digest.type)) {
         const int32_t key_size = static_cast<int32_t>(signed_digest.public_key.size());
         BOOST_REQUIRE_LE(key_size, recovered_key_capacity);

         const bytes high_s = ecdsa_forms::high_s_form(signed_digest.signature, signed_digest.type);
         BOOST_CHECK_NO_THROW(run(recover_key_returning(high_s, key_size)));
         BOOST_CHECK_NO_THROW(run(assert_recover_key_with(high_s, signed_digest.public_key)));
      }
   }
} FC_LOG_AND_RETHROW() }

// recover_key and assert_recover_key take r and s in [1, n-1] only. libsecp256k1 checks K1 and EM signatures.
BOOST_FIXTURE_TEST_CASE(signature_scalars_outside_the_group_order_recover_no_key, value_tester) { try {
   using ecdsa_forms::part;
   using ecdsa_forms::scalar;
   using sig_type = fc::crypto::signature::sig_type;
   const scalar one = ecdsa_forms::small_scalar(1);

   for (const ecdsa_signature& signed_digest : ecdsa_signatures()) {
      BOOST_TEST_CONTEXT(magic_enum::enum_name(signed_digest.type)) {
         const scalar& order = ecdsa_forms::order_of(signed_digest.type);
         const bool on_secp256k1 = signed_digest.type == sig_type::k1 || signed_digest.type == sig_type::em;

         for (const part which : {part::r, part::s}) {
            for (const scalar& outside : {scalar{}, order}) {
               BOOST_TEST_CONTEXT(magic_enum::enum_name(which) << (outside == order ? " = n" : " = 0")) {
                  const bytes sig = ecdsa_forms::with(signed_digest.signature, signed_digest.type, which, outside);
                  BOOST_CHECK_NO_THROW(run(recover_key_returning(sig, recover_key_failure)));
                  if (on_secp256k1) {
                     BOOST_CHECK_THROW(run(assert_recover_key_with(sig, signed_digest.public_key)),
                                       fc::assert_exception);
                  } else {
                     BOOST_CHECK_EXCEPTION(run(assert_recover_key_with(sig, signed_digest.public_key)), fc::exception,
                                           fc_exception_message_contains(std::string{ecdsa_forms::range_error}));
                  }
               }
            }
         }

         // any s in [1, n-1] recovers some key
         for (const scalar& inside : {one, ecdsa_forms::subtract(order, one)}) {
            const bytes sig = ecdsa_forms::with(signed_digest.signature, signed_digest.type, part::s, inside);
            const int32_t key_size = static_cast<int32_t>(signed_digest.public_key.size());
            BOOST_CHECK_NO_THROW(run(recover_key_returning(sig, key_size)));
         }
      }
   }
} FC_LOG_AND_RETHROW() }

// Correct WebAuthn signatures on both sides of config::max_signature_variable_size isolate the size rule. run()
// executes each call on the producer and again on the validating node.
BOOST_FIXTURE_TEST_CASE(recover_key_fails_past_signature_variable_size_limit, value_tester) { try {
   const mock::webauthn_private_key key = webauthn_key();
   const int32_t key_size = static_cast<int32_t>(fc::raw::pack_size(key.get_public_key()));
   BOOST_REQUIRE_LE(key_size, recovered_key_capacity);

   const auto recover = [&](size_t variable_size, int32_t expected) {
      const bytes sig = fc::raw::pack(key.sign_with_variable_size(digest_type{}, variable_size));
      return wast_calling("recover_key", "(param i32 i32 i32 i32 i32 i32) (result i32)",
                          fmt::format("(if (i32.ne (call $f (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}) "
                                      "(i32.const {}) (i32.const {})) (i32.const {})) (then (unreachable)))",
                                      digest_offset, digest_size, data_offset, sig.size(), recovered_key_offset,
                                      recovered_key_capacity, expected),
                          sig);
   };

   run(recover(config::max_signature_variable_size, key_size));
   run(recover(config::max_signature_variable_size + 1, recover_key_failure));
} FC_LOG_AND_RETHROW() }

// assert_recover_key aborts on a correct WebAuthn signature past config::max_signature_variable_size on the producer
// and on the validating node. The producer would abort the transaction, so to put it in a block the producer skips
// the contract; the validating node then runs it.
BOOST_FIXTURE_TEST_CASE(assert_recover_key_aborts_past_signature_variable_size_limit, value_tester) { try {
   const mock::webauthn_private_key key = webauthn_key();
   const bytes public_key = fc::raw::pack(key.get_public_key());

   const auto assert_recover = [&](size_t variable_size) {
      bytes data = fc::raw::pack(key.sign_with_variable_size(digest_type{}, variable_size));
      const size_t sig_size = data.size();
      data.insert(data.end(), public_key.begin(), public_key.end());
      return wast_calling("assert_recover_key", "(param i32 i32 i32 i32 i32 i32)",
                          fmt::format("(call $f (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}) "
                                      "(i32.const {}) (i32.const {}))",
                                      digest_offset, digest_size, data_offset, sig_size, data_offset + sig_size,
                                      public_key.size()),
                          data);
   };

   run(assert_recover(config::max_signature_variable_size));

   const std::string oversized = assert_recover(config::max_signature_variable_size + 1);
   set_code(contract, oversized.c_str());
   produce_block();
   signed_transaction trx = call_to_contract();
   BOOST_CHECK_THROW(push_transaction(trx), sig_variable_size_limit_exception);

   auto& substitute_apply = control->get_wasm_interface().substitute_apply;
   auto reset_substitute_apply = fc::make_scoped_exit([&]() { substitute_apply = {}; });
   substitute_apply = [](const digest_type&, uint8_t, uint8_t, apply_context& context) {
      return context.get_receiver() == contract;
   };
   push_transaction(trx);
   const signed_block_ptr block = produce_block_no_validation();
   BOOST_CHECK_THROW(validate_push_block(block), sig_variable_size_limit_exception);
   skip_validate = true;
} FC_LOG_AND_RETHROW() }

namespace {

/// A contract that aborts unless recover_key returns @p expected for the signature @p sig.
std::string recover_key_expecting(const bytes& sig, int32_t expected) {
   return wast_calling("recover_key", "(param i32 i32 i32 i32 i32 i32) (result i32)",
                       fmt::format("(if (i32.ne (call $f (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}) "
                                   "(i32.const {}) (i32.const {})) (i32.const {})) (then (unreachable)))",
                                   digest_offset, digest_size, data_offset, sig.size(), recovered_key_offset,
                                   recovered_key_capacity, expected),
                       sig);
}

/// A contract that calls assert_recover_key with the signature @p sig and the public key @p pub.
std::string assert_recover_key_calling(const bytes& sig, const bytes& pub) {
   bytes data = sig;
   data.insert(data.end(), pub.begin(), pub.end());
   return wast_calling("assert_recover_key", "(param i32 i32 i32 i32 i32 i32)",
                       fmt::format("(call $f (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}) "
                                   "(i32.const {}) (i32.const {}))",
                                   digest_offset, digest_size, data_offset, sig.size(), data_offset + sig.size(),
                                   pub.size()),
                       data);
}

/// The longest form fc::raw reads an unsigned_int in: five bytes of seven value bits, all but the last continued.
constexpr size_t   longest_varint_size = 5;
constexpr uint32_t varint_value_bits   = 7;
constexpr uint8_t  varint_value_mask   = 0x7f;
constexpr uint8_t  varint_continued    = 0x80;

/// Appends @p value to @p out as an unsigned_int in its longest form.
void append_longest_varint(bytes& out, uint32_t value) {
   for (size_t i = 0; i < longest_varint_size; ++i) {
      const bool last = i + 1 == longest_varint_size;
      out.push_back(static_cast<char>((value & varint_value_mask) | (last ? 0 : varint_continued)));
      value >>= varint_value_bits;
   }
}

/// @p packed, a packed WebAuthn signature, with its variant index and both length prefixes in their longest form.
bytes with_longest_varints(const bytes& packed) {
   fc::datastream<const char*> ds(packed.data(), packed.size());
   bytes result;
   const auto copy_varint = [&]() {
      fc::unsigned_int value;
      fc::raw::unpack(ds, value);
      append_longest_varint(result, value.value);
      return value.value;
   };
   const auto copy_bytes = [&](size_t size) {
      const size_t start = ds.tellp();
      ds.skip(size);
      result.insert(result.end(), packed.begin() + start, packed.begin() + start + size);
   };
   copy_varint();                                         // variant index
   copy_bytes(sizeof(fc::crypto::r1::compact_signature));
   copy_bytes(copy_varint());                             // authenticator data
   copy_bytes(copy_varint());                             // client data
   BOOST_REQUIRE_EQUAL(ds.remaining(), 0u);
   return result;
}

} // namespace

// recover_key returns -1 for a WebAuthn signature whose client data challenge ends in a lone base64 character.
BOOST_FIXTURE_TEST_CASE(recover_key_returns_failure_on_truncated_webauthn_challenge, value_tester) { try {
   const mock::webauthn_private_key key = webauthn_key();
   const std::vector<uint8_t> auth_data(mock::webauthn_private_key::min_auth_data_size);
   for (const std::string_view challenge : {"A", "AAAAA"}) {
      BOOST_TEST_CONTEXT("challenge " << challenge) {
         const std::string json = fmt::format(R"({{"origin":"https://{}","type":"webauthn.get","challenge":"{}"}})",
                                              mock::webauthn_private_key::_origin, challenge);
         const bytes sig = fc::raw::pack(fc::crypto::signature(fc::crypto::signature::storage_type(
            fc::crypto::webauthn::signature(key.priv_key.sign_sha256(digest_type{}), auth_data, json))));
         BOOST_CHECK_NO_THROW(run(recover_key_expecting(sig, recover_key_failure)));
      }
   }
} FC_LOG_AND_RETHROW() }

// The largest signature recover_key and assert_recover_key unpack is a WebAuthn signature at
// config::max_signature_variable_size with its variant index and length prefixes in their longest form. One byte more
// is refused before it is unpacked.
BOOST_FIXTURE_TEST_CASE(signatures_past_the_largest_packed_size_are_refused, value_tester) { try {
   const mock::webauthn_private_key key = webauthn_key();
   const bytes public_key = fc::raw::pack(key.get_public_key());
   const bytes largest    = with_longest_varints(
      fc::raw::pack(key.sign_with_variable_size(digest_type{}, config::max_signature_variable_size)));
   bytes oversized = largest;
   oversized.push_back(junk_byte);

   BOOST_CHECK_NO_THROW(run(recover_key_expecting(largest, static_cast<int32_t>(public_key.size()))));
   BOOST_CHECK_NO_THROW(run(assert_recover_key_calling(largest, public_key)));
   BOOST_CHECK_NO_THROW(run(recover_key_expecting(oversized, recover_key_failure)));
   BOOST_CHECK_THROW(run(assert_recover_key_calling(oversized, public_key)), sig_variable_size_limit_exception);
} FC_LOG_AND_RETHROW() }

// The largest public key assert_recover_key unpacks is a WebAuthn key whose relying party ID has
// config::max_signature_variable_size bytes, with its variant index and length prefix in their longest form. It
// cannot equal a recovered key. One byte more is refused before it is unpacked.
BOOST_FIXTURE_TEST_CASE(public_keys_past_the_largest_packed_size_are_refused, value_tester) { try {
   using webauthn_key_type = fc::crypto::webauthn::public_key;
   constexpr size_t variant_index_size = 1; // the WebAuthn index in its shortest form
   constexpr size_t point_and_presence =
      std::tuple_size_v<webauthn_key_type::public_key_data_type> + sizeof(webauthn_key_type::user_presence_t);
   constexpr char rpid_char = 'a';

   const mock::webauthn_private_key key = webauthn_key();
   const bytes sig        = fc::raw::pack(key.sign(digest_type{}, signing_purpose::message));
   const bytes packed_key = fc::raw::pack(key.get_public_key());

   // the variant index, then the point and user presence of the signing key, then the relying party ID
   bytes largest;
   append_longest_varint(largest, magic_enum::enum_integer(fc::crypto::public_key::key_type::wa));
   largest.insert(largest.end(), packed_key.begin() + variant_index_size,
                  packed_key.begin() + variant_index_size + point_and_presence);
   append_longest_varint(largest, config::max_signature_variable_size);
   largest.insert(largest.end(), config::max_signature_variable_size, rpid_char);
   bytes oversized = largest;
   oversized.push_back(junk_byte);

   BOOST_CHECK_EXCEPTION(run(assert_recover_key_calling(sig, largest)), crypto_api_exception,
                         fc_exception_message_contains("Error expected key different than recovered key"));
   BOOST_CHECK_THROW(run(assert_recover_key_calling(sig, oversized)), sig_variable_size_limit_exception);
} FC_LOG_AND_RETHROW() }

// Each of these has a host check already. They hold every call to it, with the values a narrowing would let through.
BOOST_FIXTURE_TEST_CASE(kv_table_ids_stop_at_the_top, value_tester) { try {
   constexpr int32_t top_table_id = std::numeric_limits<uint16_t>::max();
   for (const auto& call : kv_table_id_calls) {
      BOOST_TEST_CONTEXT(call.intrinsic) {
         run(call.with(0));
         run(call.with(top_table_id));
         for (const int32_t junk : junk_table_ids)
            BOOST_CHECK_THROW(run(call.with(junk)), kv_invalid_table_id);
      }
   }
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(kv_set_modes_are_a_closed_set, value_tester) { try {
   for (const auto mode : magic_enum::enum_values<kv_set_mode>())
      run(kv_set_mode_argument.with(magic_enum::enum_integer(mode)));
   for (const int32_t junk : junk_kv_modes)
      BOOST_CHECK_THROW(run(kv_set_mode_argument.with(junk)), kv_invalid_mode);
} FC_LOG_AND_RETHROW() }

// Every node has to abort with the same exception, so with both arguments bad the table id is the one reported.
BOOST_FIXTURE_TEST_CASE(kv_set_checks_the_table_id_first, value_tester) { try {
   for (const int32_t junk : junk_table_ids)
      BOOST_CHECK_THROW(run(kv_set_with_junk_mode.with(junk)), kv_invalid_table_id);
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(kv_handles_are_checked_on_every_call, value_tester) { try {
   const auto check_calls = [&](const auto& calls, int32_t live) {
      for (const auto& call : calls) {
         BOOST_TEST_CONTEXT(call.intrinsic) {
            run(wast_with_open_iterators(call, live));
            for (const int32_t junk : junk_handles(live)) {
               BOOST_TEST_CONTEXT("handle " << junk) {
                  BOOST_CHECK_THROW(run(wast_with_open_iterators(call, junk)), kv_invalid_iterator);
               }
            }
         }
      }
   };
   constexpr int32_t first_row_handle   = 0;
   constexpr int32_t first_entry_handle = kv_secondary_handle_tag;
   check_calls(kv_row_handle_calls, first_row_handle);
   check_calls(kv_entry_handle_calls, first_entry_handle);
} FC_LOG_AND_RETHROW() }

// `code` has no closed range: any uint64 is a name an account could hold, and one with no account is a plain miss.
BOOST_FIXTURE_TEST_CASE(kv_reads_take_any_code, value_tester) { try {
   constexpr value_case get_miss{
      "kv_get", kv_value_signature,
      R"((if (i32.ne (call $f (i32.const 1) (i64.const {}) (i32.const 8) (i32.const 1) (i32.const 0) (i32.const 1000)
         (i32.const 1)) (i32.const -1)) (then (unreachable))))"};
   constexpr value_case find_miss{
      "kv_idx_find", kv_lookup_signature,
      R"((if (i32.ne (call $f (i32.const 1) (i64.const {}) (i32.const 8) (i32.const 0) (i32.const 8) (i32.const 1))
         (i32.const -1)) (then (unreachable))))"};
   constexpr value_case open_rows{
      "kv_it_create", kv_lookup_signature,
      "(drop (call $f (i32.const 1) (i64.const {}) (i32.const 8) (i32.const 0) (i32.const 8) (i32.const 0)))"};
   constexpr value_case open_entries{
      "kv_idx_create", kv_lookup_signature,
      "(drop (call $f (i32.const 1) (i64.const {}) (i32.const 8) (i32.const 0) (i32.const 8) (i32.const 0)))"};

   for (const int64_t code : {int64_t{0}, int64_t{1}, std::numeric_limits<int64_t>::min(), int64_t{-1}}) {
      for (const auto& call : {get_miss, find_miss, open_rows, open_entries}) {
         BOOST_TEST_CONTEXT(call.intrinsic << " code " << code) {
            run(call.with(code));
         }
      }
   }
} FC_LOG_AND_RETHROW() }

// No row can have an empty key, so a call that passes one aborts rather than misses.
BOOST_FIXTURE_TEST_CASE(kv_keys_must_not_be_empty, value_tester) { try {
   constexpr std::array<value_case, 7> empty_key_calls{{
      {"kv_get", kv_value_signature,
       R"((drop (call $f (i32.const 1) (get_local $0) (i32.const 8) (i32.const {}) (i32.const 0) (i32.const 1000)
          (i32.const 1))))"},
      {"kv_idx_update", "(param i32 i64 i32 i32 i32 i32 i32 i32) (result i32)",
       R"((drop (call $f (i32.const 1) (get_local $0) (i32.const 8) (i32.const {}) (i32.const 8) (i32.const 1)
          (i32.const 8) (i32.const 1))))"},
      {"kv_idx_update", "(param i32 i64 i32 i32 i32 i32 i32 i32) (result i32)",
       R"((drop (call $f (i32.const 1) (get_local $0) (i32.const 8) (i32.const 1) (i32.const 8) (i32.const {})
          (i32.const 8) (i32.const 1))))"},
      {"kv_idx_update", "(param i32 i64 i32 i32 i32 i32 i32 i32) (result i32)",
       R"((drop (call $f (i32.const 1) (get_local $0) (i32.const 8) (i32.const 1) (i32.const 8) (i32.const 1)
          (i32.const 8) (i32.const {}))))"},
      {"kv_idx_erase", "(param i32 i32 i32 i32 i32) (result i32)",
       "(drop (call $f (i32.const 1) (i32.const 8) (i32.const {}) (i32.const 8) (i32.const 1)))"},
      {"kv_idx_erase", "(param i32 i32 i32 i32 i32) (result i32)",
       "(drop (call $f (i32.const 1) (i32.const 8) (i32.const 1) (i32.const 8) (i32.const {})))"},
      {"kv_idx_find", kv_lookup_signature,
       "(drop (call $f (i32.const 1) (get_local $0) (i32.const 8) (i32.const 0) (i32.const 8) (i32.const {})))"},
   }};
   constexpr int64_t empty = 0, one_byte = 1;
   for (const auto& call : empty_key_calls) {
      BOOST_TEST_CONTEXT(call.call) {
         run(call.with(one_byte));
         BOOST_CHECK_THROW(run(call.with(empty)), kv_empty_key);
      }
   }
} FC_LOG_AND_RETHROW() }

// A prefix or a seek is not a key, so these stay legal.
BOOST_FIXTURE_TEST_CASE(kv_prefix_and_seek_may_be_empty, value_tester) { try {
   constexpr std::array<value_case, 3> open_calls{{
      {"kv_it_create", kv_lookup_signature,
       "(drop (call $f (i32.const 1) (get_local $0) (i32.const 8) (i32.const {0}) (i32.const 8) (i32.const {0})))"},
      {"kv_idx_create", kv_lookup_signature,
       "(drop (call $f (i32.const 1) (get_local $0) (i32.const 8) (i32.const {0}) (i32.const 8) (i32.const {0})))"},
      {"kv_idx_find", kv_lookup_signature,
       "(drop (call $f (i32.const 1) (get_local $0) (i32.const 8) (i32.const {0}) (i32.const 8) (i32.const 1)))"},
   }};
   for (const auto& call : open_calls)
      run(call.with(0));

   // A seek of "b" under a prefix of "a".
   const bytes letters{'a', 'b'};
   run(wast_calling("kv_it_create", kv_lookup_signature,
                    fmt::format("(drop (call $f (i32.const 1) (get_local $0) (i32.const {}) (i32.const 1) "
                                "(i32.const {}) (i32.const 1)))",
                                data_offset, data_offset + 1),
                    letters));
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(kv_idx_find_key_must_start_with_the_prefix, value_tester) { try {
   constexpr uint32_t key_offset = data_offset;
   constexpr std::string_view prefix_bytes = "ab";
   const auto find = [&](uint32_t prefix_size, uint32_t key_at, uint32_t key_size) {
      return wast_calling("kv_idx_find", kv_lookup_signature,
                          fmt::format("(drop (call $f (i32.const 1) (get_local $0) (i32.const {}) (i32.const {}) "
                                      "(i32.const {}) (i32.const {})))",
                                      key_offset, prefix_size, key_at, key_size),
                          bytes(prefix_bytes.begin(), prefix_bytes.end()));
   };
   run(find(2, key_offset, 2));                                     // the key is the prefix
   run(find(1, key_offset, 2));                                     // the key extends it
   BOOST_CHECK_THROW(run(find(2, key_offset, 1)), kv_key_outside_prefix); // shorter than the prefix
   BOOST_CHECK_THROW(run(find(1, key_offset + 1, 1)), kv_key_outside_prefix); // "b" lacks "a"
} FC_LOG_AND_RETHROW() }

// A key over the absolute limit still looks up as a plain miss: no row can hold it, but no check needs to say so.
BOOST_FIXTURE_TEST_CASE(kv_lookup_past_the_key_limit_is_a_miss, value_tester) { try {
   constexpr value_case get_long_key{
      "kv_get", kv_value_signature,
      R"((if (i32.ne (call $f (i32.const 1) (get_local $0) (i32.const 8) (i32.const {}) (i32.const 0) (i32.const 1000)
         (i32.const 1)) (i32.const -1)) (then (unreachable))))"};
   run(get_long_key.with(int64_t{config::max_kv_key_size_limit} + 1));
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_SUITE_END()
