#include <sysio/chain/config.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/genesis_intrinsics.hpp>
#include <sysio/chain/transaction_context.hpp>
#include <sysio/testing/tester.hpp>

#include "test_utils.hpp"

#include <fc/crypto/hex.hpp>
#include <fc/io/raw.hpp>
#include <fmt/format.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#ifdef SYSIO_NATIVE_MODULE_RUNTIME_ENABLED
   #include <sysio/chain/webassembly/native-module/native_context_stack.hpp>
/// The privileged native exports a contract built as a shared library calls.
extern "C" {
void     preactivate_feature(const char* feature_digest, uint32_t len);
void     set_resource_limits(uint64_t account, int64_t ram_bytes, int64_t net_weight, int64_t cpu_weight);
void     get_resource_limits(uint64_t account, int64_t* ram_bytes, int64_t* net_weight, int64_t* cpu_weight);
uint32_t get_parameters_packed(const char* ids, uint32_t ids_len, char* params, uint32_t params_len);
void     set_parameters_packed(const char* params, uint32_t params_len);
uint32_t get_wasm_parameters_packed(char* data, uint32_t datalen, uint32_t max_version);
void     set_wasm_parameters_packed(const char* data, uint32_t datalen);
void     set_proposed_producers(const char* data, uint32_t datalen);
bool     is_privileged(uint64_t account);
void     set_privileged(uint64_t account, bool is_priv);
void     set_finalizers(uint64_t packed_finalizer_format, const char* data, size_t datalen);
}
#endif

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::testing;

// Rules of the host interface as a whole: the functions a contract can import and their signatures, the size of every
// fixed-size buffer, and which functions need a privileged account or refuse a read-only transaction. The contracts are
// hand-written wast, so that they can make calls a compiled contract does not.
namespace {

constexpr auto contract            = "hostcalls"_n;
constexpr auto privileged_contract = "hostpriv"_n;
constexpr auto alice               = "alice"_n;
constexpr auto bob                 = "bob"_n;

struct import_signature {
   std::string_view name;
   std::string_view signature;
};

/// Every function a contract can import, by name. Contracts on chain are linked against these, so an entry never
/// changes: a function that needs another signature gets another name.
constexpr import_signature host_functions[] = {
   {"action_data_size", "(result i32)"},
   {"alt_bn128_add", "(param i32 i32 i32 i32 i32 i32) (result i32)"},
   {"alt_bn128_mul", "(param i32 i32 i32 i32 i32 i32) (result i32)"},
   {"alt_bn128_pair", "(param i32 i32) (result i32)"},
   {"assert_recover_key", "(param i32 i32 i32 i32 i32 i32)"},
   {"assert_ripemd160", "(param i32 i32 i32 i32)"},
   {"assert_sha1", "(param i32 i32 i32 i32)"},
   {"assert_sha256", "(param i32 i32 i32 i32)"},
   {"assert_sha512", "(param i32 i32 i32 i32)"},
   {"blake2_f", "(param i32 i32 i32 i32 i32 i32 i32 i32 i32 i32 i32 i32)"},
   {"blake2b_256", "(param i32 i32 i32 i32)"},
   {"bls_fp_exp", "(param i32 i32 i32 i32 i32 i32) (result i32)"},
   {"bls_fp_mod", "(param i32 i32 i32 i32)"},
   {"bls_fp_mul", "(param i32 i32 i32 i32 i32 i32) (result i32)"},
   {"bls_g1_add", "(param i32 i32 i32 i32 i32 i32) (result i32)"},
   {"bls_g1_map", "(param i32 i32 i32 i32) (result i32)"},
   {"bls_g1_weighted_sum", "(param i32 i32 i32 i32 i32 i32) (result i32)"},
   {"bls_g2_add", "(param i32 i32 i32 i32 i32 i32) (result i32)"},
   {"bls_g2_map", "(param i32 i32 i32 i32) (result i32)"},
   {"bls_g2_weighted_sum", "(param i32 i32 i32 i32 i32 i32) (result i32)"},
   {"bls_pairing", "(param i32 i32 i32 i32 i32 i32) (result i32)"},
   {"check_permission_authorization", "(param i64 i64 i32 i32 i32 i32) (result i32)"},
   {"check_transaction_authorization", "(param i32 i32 i32 i32 i32 i32) (result i32)"},
   {"current_receiver", "(result i64)"},
   {"current_time", "(result i64)"},
   {"ed25519_verify", "(param i32 i32 i32 i32 i32 i32) (result i32)"},
   {"get_action", "(param i32 i32 i32) (result i32)"},
   {"get_active_producers", "(param i32 i32) (result i32)"},
   {"get_block_num", "(result i32)"},
   {"get_code_hash", "(param i64 i32 i32 i32) (result i32)"},
   {"get_parameters_packed", "(param i32 i32 i32 i32) (result i32)"},
   {"get_permission_lower_bound", "(param i64 i64 i32 i32) (result i32)"},
   {"get_ram_usage", "(param i64) (result i64)"},
   {"get_resource_limits", "(param i64 i32 i32 i32)"},
   {"get_sender", "(result i64)"},
   {"get_wasm_parameters_packed", "(param i32 i32 i32) (result i32)"},
   {"has_auth", "(param i64) (result i32)"},
   {"is_account", "(param i64) (result i32)"},
   {"is_feature_activated", "(param i32 i32) (result i32)"},
   {"is_privileged", "(param i64) (result i32)"},
   {"k1_recover", "(param i32 i32 i32 i32 i32 i32) (result i32)"},
   {"kv_erase", "(param i32 i32 i32) (result i32)"},
   {"kv_get", "(param i32 i64 i32 i32 i32 i32 i32) (result i32)"},
   {"kv_idx_create", "(param i32 i64 i32 i32 i32 i32) (result i32)"},
   {"kv_idx_destroy", "(param i32)"},
   {"kv_idx_erase", "(param i32 i32 i32 i32 i32) (result i32)"},
   {"kv_idx_find", "(param i32 i64 i32 i32 i32 i32) (result i32)"},
   {"kv_idx_lower_bound", "(param i32 i32 i32 i32 i32 i32 i32 i32 i32) (result i32)"},
   {"kv_idx_next", "(param i32 i32 i32 i32 i32 i32 i32) (result i32)"},
   {"kv_idx_prev", "(param i32 i32 i32 i32 i32 i32 i32) (result i32)"},
   {"kv_idx_read", "(param i32 i32 i32 i32 i32 i32 i32) (result i32)"},
   {"kv_idx_store", "(param i32 i64 i32 i32 i32 i32) (result i32)"},
   {"kv_idx_update", "(param i32 i64 i32 i32 i32 i32 i32 i32) (result i32)"},
   {"kv_it_create", "(param i32 i64 i32 i32 i32 i32) (result i32)"},
   {"kv_it_destroy", "(param i32)"},
   {"kv_it_lower_bound", "(param i32 i32 i32 i32 i32 i32 i32 i32 i32) (result i32)"},
   {"kv_it_next", "(param i32 i32 i32 i32 i32 i32 i32) (result i32)"},
   {"kv_it_prev", "(param i32 i32 i32 i32 i32 i32 i32) (result i32)"},
   {"kv_it_read", "(param i32 i32 i32 i32 i32 i32 i32 i32) (result i32)"},
   {"kv_set", "(param i32 i64 i32 i32 i32 i32 i32) (result i32)"},
   {"memcpy", "(param i32 i32 i32) (result i32)"},
   {"memmove", "(param i32 i32 i32) (result i32)"},
   {"memset", "(param i32 i32 i32) (result i32)"},
   {"mod_exp", "(param i32 i32 i32 i32 i32 i32 i32 i32) (result i32)"},
   {"preactivate_feature", "(param i32 i32)"},
   {"print_fmt", "(param i32 i32 i32 i32)"},
   {"read_action_data", "(param i32 i32) (result i32)"},
   {"read_transaction", "(param i32 i32) (result i32)"},
   {"recover_key", "(param i32 i32 i32 i32 i32 i32) (result i32)"},
   {"require_auth", "(param i64)"},
   {"require_auth2", "(param i64 i64)"},
   {"require_recipient", "(param i64)"},
   {"ripemd160", "(param i32 i32 i32 i32)"},
   {"send_inline", "(param i32 i32)"},
   {"set_action_return_value", "(param i32 i32)"},
   {"set_finalizers", "(param i64 i32 i32)"},
   {"set_parameters_packed", "(param i32 i32)"},
   {"set_privileged", "(param i64 i32)"},
   {"set_proposed_producers", "(param i32 i32)"},
   {"set_resource_limits", "(param i64 i64 i64 i64)"},
   {"set_wasm_parameters_packed", "(param i32 i32)"},
   {"sha1", "(param i32 i32 i32 i32)"},
   {"sha256", "(param i32 i32 i32 i32)"},
   {"sha3", "(param i32 i32 i32 i32 i32)"},
   {"sha512", "(param i32 i32 i32 i32)"},
   {"sysio_assert_code", "(param i64)"},
   {"sysio_assert_message", "(param i32 i32)"},
   {"sysio_exit", "(param i32)"},
};

/// An argument of a host function that takes a fixed-size buffer.
struct call_argument {
   enum class kind : uint8_t {
      fixed,    ///< a buffer that must have `size` bytes; its size error calls it `what`
      variable, ///< a buffer of any size, passed with `size` bytes
      value     ///< an integer, passed as `size`
   };
   kind             type;
   uint32_t         size;
   std::string_view what;
};

call_argument fixed(std::string_view what, uint32_t size) { return {call_argument::kind::fixed, size, what}; }
call_argument variable(uint32_t size) { return {call_argument::kind::variable, size, {}}; }
call_argument value(uint32_t v) { return {call_argument::kind::value, v, {}}; }

struct fixed_size_call {
   std::string_view           name;
   std::vector<call_argument> arguments;
};

/// Every host function with a fixed-size buffer, except the BLS ones, which bls_primitives_tests covers.
std::vector<fixed_size_call> fixed_size_calls() {
   constexpr uint32_t k1_signature = 1 + 65; ///< packed fc::crypto::signature
   constexpr uint32_t k1_key       = 1 + 33; ///< packed fc::crypto::public_key
   return {
      {"alt_bn128_add", {fixed("first operand", 64), fixed("second operand", 64), fixed("result", 64)}},
      {"alt_bn128_mul", {fixed("point", 64), fixed("scalar", 32), fixed("result", 64)}},
      {"assert_recover_key", {fixed("digest", 32), variable(k1_signature), variable(k1_key)}},
      {"assert_ripemd160", {variable(8), fixed("digest", 20)}},
      {"assert_sha1", {variable(8), fixed("digest", 20)}},
      {"assert_sha256", {variable(8), fixed("digest", 32)}},
      {"assert_sha512", {variable(8), fixed("digest", 64)}},
      {"blake2_f",
       {value(1), fixed("state", 64), fixed("message", 128), fixed("t0 offset", 8), fixed("t1 offset", 8), value(0),
        fixed("result", 64)}},
      {"blake2b_256", {variable(8), fixed("digest", 32)}},
      {"ed25519_verify", {variable(8), fixed("signature", 64), fixed("public key", 32)}},
      {"is_feature_activated", {fixed("feature digest", 32)}},
      {"k1_recover", {fixed("digest", 32), fixed("signature", 65), fixed("public key", 65)}},
      {"mod_exp", {variable(8), variable(1), variable(8), fixed("result", 8)}},
      {"preactivate_feature", {fixed("feature digest", 32)}},
      {"recover_key", {fixed("digest", 32), variable(k1_signature), variable(k1_key)}},
      {"ripemd160", {variable(8), fixed("digest", 20)}},
      {"sha1", {variable(8), fixed("digest", 20)}},
      {"sha256", {variable(8), fixed("digest", 32)}},
      {"sha3", {variable(8), fixed("digest", 32), value(0)}},
      {"sha512", {variable(8), fixed("digest", 64)}},
   };
}

std::string_view signature_of(std::string_view name) {
   const auto* found = std::ranges::find(host_functions, name, &import_signature::name);
   BOOST_REQUIRE(found != std::end(host_functions));
   return found->signature;
}

/// A contract whose apply runs `body`, which calls the host function `name` as $f and may read its action data.
std::string wast_calling(std::string_view name, std::string_view body) {
   const std::string_view signature = signature_of(name);
   return fmt::format(R"=====(
(module
 (import "env" "read_action_data" (func $read_action_data (param i32 i32) (result i32)))
 (import "env" "set_action_return_value" (func $return (param i32 i32)))
 (import "env" "{}" (func $f {}))
 (memory $0 2)
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
  {}
 )
)
)=====",
                      name, signature, body);
}

/// Wraps a call to the host function `name` so that it leaves nothing on the stack.
std::string drop_result(std::string_view name, std::string_view call) {
   return signature_of(name).contains("result") ? fmt::format("(drop {})", call) : std::string(call);
}

/// A contract that does nothing.
std::string noop_wast() { return wast_calling("action_data_size", "(drop (call $f))"); }

/// A contract that makes `call` on zeroed buffers, with the sizes and values its action data holds, 4 bytes each.
std::string sized_wast(const fixed_size_call& call) {
   constexpr uint32_t stride = 1024; ///< between the buffers; the action data is below the first
   std::string arguments;
   for (size_t i = 0; i < call.arguments.size(); ++i) {
      if (call.arguments[i].type != call_argument::kind::value)
         arguments += fmt::format(" (i32.const {})", stride * (i + 1));
      arguments += fmt::format(" (i32.load (i32.const {}))", sizeof(uint32_t) * i);
   }
   return wast_calling(call.name, fmt::format("(drop (call $read_action_data (i32.const 0) (i32.const {})))\n  {}",
                                              stride, drop_result(call.name, fmt::format("(call $f{})", arguments))));
}

/// A host function that needs a privileged account, and a call to it.
struct privileged_call {
   std::string_view name;
   std::string_view call;
   bool             writes; ///< refused in a read-only transaction
};

// The buffers are zeroed memory, which is an empty list to the functions that take one.
constexpr privileged_call privileged_calls[] = {
   {"get_parameters_packed", "(call $f (i32.const 64) (i32.const 1) (i32.const 128) (i32.const 8))", false},
   {"get_resource_limits", "(call $f (get_local $0) (i32.const 64) (i32.const 72) (i32.const 80))", false},
   {"get_wasm_parameters_packed", "(call $f (i32.const 128) (i32.const 256) (i32.const 0))", false},
   {"is_privileged", "(call $f (get_local $0))", false},
   {"preactivate_feature", "(call $f (i32.const 64) (i32.const 32))", true},
   {"set_finalizers", "(call $f (i64.const 0) (i32.const 64) (i32.const 9))", true},
   {"set_parameters_packed", "(call $f (i32.const 64) (i32.const 1))", true},
   {"set_privileged", "(call $f (get_local $0) (i32.const 1))", true},
   {"set_proposed_producers", "(call $f (i32.const 64) (i32.const 1))", true},
   {"set_resource_limits", "(call $f (get_local $0) (i64.const -1) (i64.const -1) (i64.const -1))", true},
   {"set_wasm_parameters_packed", "(call $f (i32.const 64) (i32.const 48))", true},
};

struct host_tester : validating_tester {
   host_tester() {
      create_accounts({contract, privileged_contract, alice, bob});
      deploy(contract, noop_wast());
      deploy(privileged_contract, noop_wast());
      set_privileged(privileged_contract);
      produce_block();
   }

   void deploy(account_name account, const std::string& wast) {
      set_code(account, wast.c_str());
      produce_block();
   }

   signed_transaction make_transaction(account_name account, const bytes& data,
                                       const std::vector<permission_level>& authorization) {
      signed_transaction trx;
      trx.actions.emplace_back(authorization, account, ""_n, data);
      set_transaction_headers(trx);
      for (const permission_level& level : authorization)
         trx.sign(get_private_key(level.actor, level.permission.to_string()), get_chain_id());
      return trx;
   }

   signed_transaction make_transaction(account_name account, const bytes& data = {}) {
      return make_transaction(account, data, {{account, config::active_name}});
   }

   /// Runs the contract on `account` and returns its action return value.
   bytes call(account_name account, const bytes& data = {}) { return call(make_transaction(account, data)); }

   bytes call(signed_transaction trx) {
      const transaction_trace_ptr trace = push_transaction(trx);
      produce_block();
      return trace->action_traces.front().return_value;
   }

   /// Runs the contract on `account` in a read-only transaction.
   void call_read_only(account_name account) {
      signed_transaction trx = make_transaction(account, {}, {});
      push_transaction(trx, fc::time_point::maximum(), DEFAULT_BILLED_CPU_TIME_US, false,
                       transaction_metadata::trx_type::read_only);
   }
};

/// `size` bytes counting from 0 to 250, over and over.
bytes counting_bytes(size_t size) {
   constexpr size_t period = 251;
   bytes result(size);
   for (size_t i = 0; i < size; ++i)
      result[i] = static_cast<char>(i % period);
   return result;
}

/// Bytes a host function hashes before it checks the deadline again.
constexpr size_t hash_block = config::hashing_checktime_block_size;
static_assert(hash_block == 10240, "the blake2b_256 digests below are for data around this size");

} // namespace

BOOST_AUTO_TEST_SUITE(host_interface_tests)

// A contract importing every host function with the signature above deploys and runs, and there is no other function to
// import: the names are the genesis whitelist's.
BOOST_FIXTURE_TEST_CASE(every_import_links_with_its_signature, host_tester) { try {
   std::string           imports;
   std::set<std::string> names;
   for (const import_signature& function : host_functions) {
      imports += fmt::format(" (import \"env\" \"{0}\" (func ${0} {1}))\n", function.name, function.signature);
      names.emplace(function.name);
   }
   BOOST_CHECK_EQUAL(names.size(), std::size(host_functions));
   BOOST_CHECK(names == std::set<std::string>(genesis_intrinsics.begin(), genesis_intrinsics.end()));

   deploy(contract, fmt::format(R"=====(
(module
{} (memory $0 1)
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
  (i64.store (i32.const 0) (call $current_receiver))
  (call $set_action_return_value (i32.const 0) (i32.const 8))
 )
)
)=====",
                                imports));
   BOOST_CHECK(call(contract) == fc::raw::pack(contract));
} FC_LOG_AND_RETHROW() }

// Each fixed-size buffer aborts when it is empty or one byte short or long, and the error names it. With the exact
// sizes a call gets past the size checks; whether zeroed buffers are valid input does not matter here.
BOOST_FIXTURE_TEST_CASE(fixed_size_buffers_are_exact, host_tester) { try {
   for (const fixed_size_call& function : fixed_size_calls()) {
      BOOST_TEST_CONTEXT(function.name) {
         deploy(privileged_contract, sized_wast(function));
         const auto call_with = [&](const std::vector<uint32_t>& sizes) {
            bytes data(sizes.size() * sizeof(uint32_t));
            std::memcpy(data.data(), sizes.data(), data.size());
            call(privileged_contract, data);
         };

         std::vector<uint32_t> exact;
         for (const call_argument& argument : function.arguments)
            exact.push_back(argument.size);
         try {
            call_with(exact);
         } catch (const fc::exception& e) {
            BOOST_CHECK_MESSAGE(!e.to_detail_string().contains("bytes, got"), e.to_detail_string());
         }

         for (size_t i = 0; i < exact.size(); ++i) {
            const call_argument& argument = function.arguments[i];
            if (argument.type != call_argument::kind::fixed)
               continue;
            for (const uint32_t wrong : {0u, argument.size - 1, argument.size + 1}) {
               std::vector<uint32_t> sizes = exact;
               sizes[i] = wrong;
               BOOST_CHECK_EXCEPTION(call_with(sizes), wasm_execution_error,
                                     fc_exception_message_is(fmt::format("{}: {} must be {} bytes, got {}",
                                                                         function.name, argument.what, argument.size,
                                                                         wrong)));
            }
         }
      }
   }
} FC_LOG_AND_RETHROW() }

// The same contract that an ordinary account may not run gets past the privilege check on a privileged account.
BOOST_FIXTURE_TEST_CASE(privileged_functions_need_a_privileged_account, host_tester) { try {
   for (const privileged_call& function : privileged_calls) {
      BOOST_TEST_CONTEXT(function.name) {
         const std::string wast = wast_calling(function.name, drop_result(function.name, function.call));
         deploy(contract, wast);
         BOOST_CHECK_EXCEPTION(call(contract), unaccessible_api,
                               fc_exception_message_is(
                                  fmt::format("{} does not have permission to call this API", contract)));
         deploy(privileged_contract, wast);
         try {
            call(privileged_contract);
         } catch (const fc::exception& e) {
            BOOST_CHECK_NE(e.code(), unaccessible_api::code_value);
         }
      }
   }
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(privileged_writes_need_a_writable_transaction, host_tester) { try {
   for (const privileged_call& function : privileged_calls) {
      BOOST_TEST_CONTEXT(function.name) {
         deploy(privileged_contract, wast_calling(function.name, drop_result(function.name, function.call)));
         if (function.writes) {
            BOOST_CHECK_EXCEPTION(call_read_only(privileged_contract), wasm_execution_error,
                                  fc_exception_message_is(
                                     fmt::format("{} not allowed in a readonly transaction", function.name)));
         } else {
            BOOST_CHECK_NO_THROW(call_read_only(privileged_contract));
         }
      }
   }
} FC_LOG_AND_RETHROW() }

#ifdef SYSIO_NATIVE_MODULE_RUNTIME_ENABLED
// A contract run natively meets the same privilege check.
BOOST_FIXTURE_TEST_CASE(privileged_native_exports_need_a_privileged_account, host_tester) { try {
   const uint64_t         account = contract.to_uint64_t();
   std::array<char, 256>  buffer{};
   std::array<int64_t, 3> limits{};
   const std::vector<std::pair<std::string_view, std::function<void()>>> calls = {
      {"get_parameters_packed", [&] { ::get_parameters_packed(buffer.data(), 1, buffer.data() + 8, 8); }},
      {"get_resource_limits", [&] { ::get_resource_limits(account, &limits[0], &limits[1], &limits[2]); }},
      {"get_wasm_parameters_packed", [&] { ::get_wasm_parameters_packed(buffer.data(), buffer.size(), 0); }},
      {"is_privileged", [&] { ::is_privileged(account); }},
      {"preactivate_feature", [&] { ::preactivate_feature(buffer.data(), 32); }},
      {"set_finalizers", [&] { ::set_finalizers(0, buffer.data(), 9); }},
      {"set_parameters_packed", [&] { ::set_parameters_packed(buffer.data(), 1); }},
      {"set_privileged", [&] { ::set_privileged(account, true); }},
      {"set_proposed_producers", [&] { ::set_proposed_producers(buffer.data(), 1); }},
      {"set_resource_limits", [&] { ::set_resource_limits(account, -1, -1, -1); }},
      {"set_wasm_parameters_packed", [&] { ::set_wasm_parameters_packed(buffer.data(), 48); }},
   };
   BOOST_REQUIRE_EQUAL(calls.size(), std::size(privileged_calls));

   for (const account_name caller : {contract, privileged_contract}) {
      test_utils::with_interface(*this, make_transaction(caller), [&](webassembly::interface& host, auto&) {
         webassembly::native_module::native_context_stack::guard guard(&host);
         for (const auto& [name, call] : calls) {
            BOOST_TEST_CONTEXT(name) {
               bool refused = false;
               try {
                  call();
               } catch (const unaccessible_api&) {
                  refused = true;
               } catch (const fc::exception&) {
                  // An empty list or a zero digest, refused after the privilege check.
               }
               BOOST_CHECK_EQUAL(refused, caller == contract);
            }
         }
      });
   }
} FC_LOG_AND_RETHROW() }
#endif

// require_auth2 wants that very permission, and has_auth any permission of the account.
BOOST_FIXTURE_TEST_CASE(require_auth2_and_has_auth, host_tester) { try {
   const permission_level alice_owner{alice, config::owner_name};
   const permission_level alice_active{alice, config::active_name};
   const permission_level bob_active{bob, config::active_name};

   deploy(contract, wast_calling("require_auth2", R"=====(
  (drop (call $read_action_data (i32.const 0) (i32.const 16)))
  (call $f (i64.load (i32.const 0)) (i64.load (i32.const 8))))====="));
   const auto require_auth2 = [&](const permission_level& wanted, const std::vector<permission_level>& given) {
      call(make_transaction(contract, fc::raw::pack(wanted), given));
   };
   require_auth2(alice_active, {alice_active});
   require_auth2(alice_owner, {alice_owner});
   require_auth2(alice_owner, {bob_active, alice_owner});
   require_auth2(bob_active, {bob_active, alice_owner});
   const std::vector<std::pair<permission_level, std::vector<permission_level>>> missing = {
      {alice_owner, {alice_active}},
      {alice_active, {alice_owner}},
      {bob_active, {alice_active}},
      {alice_active, {bob_active, alice_owner}},
   };
   for (const auto& [wanted, given] : missing) {
      BOOST_CHECK_EXCEPTION(require_auth2(wanted, given), missing_auth_exception,
                            fc_exception_message_is(
                               fmt::format("missing authority of {}/{}", wanted.actor, wanted.permission)));
   }

   deploy(contract, wast_calling("has_auth", R"=====(
  (drop (call $read_action_data (i32.const 0) (i32.const 8)))
  (i32.store (i32.const 8) (call $f (i64.load (i32.const 0))))
  (call $return (i32.const 8) (i32.const 4)))====="));
   const auto has_auth = [&](account_name account, const std::vector<permission_level>& given) {
      return fc::raw::unpack<uint32_t>(call(make_transaction(contract, fc::raw::pack(account), given)));
   };
   BOOST_CHECK_EQUAL(has_auth(alice, {alice_active}), 1u);
   BOOST_CHECK_EQUAL(has_auth(alice, {bob_active, alice_owner}), 1u);
   BOOST_CHECK_EQUAL(has_auth(bob, {alice_active}), 0u);
   BOOST_CHECK_EQUAL(has_auth(contract, {alice_active}), 0u);
} FC_LOG_AND_RETHROW() }

// The digests are Python's hashlib.blake2b(data, digest_size=32). The sizes surround the 128-byte block of BLAKE2b and
// the block of data that is hashed between two deadline checks.
BOOST_FIXTURE_TEST_CASE(blake2b_256_digests, host_tester) { try {
   deploy(contract, wast_calling("blake2b_256", R"=====(
  (call $f (i32.const 64) (call $read_action_data (i32.const 64) (i32.const 65536)) (i32.const 0) (i32.const 32))
  (call $return (i32.const 0) (i32.const 32)))====="));
   const std::string_view abc = "abc";
   BOOST_CHECK_EQUAL(fc::to_hex(call(contract, bytes(abc.begin(), abc.end()))),
                     "bddd813c634239723171ef3fee98579b94964e3bb1cb3e427262c8c068d52319");
   const std::vector<std::pair<size_t, std::string_view>> digests = {
      {0, "0e5751c026e543b2e8ab2eb06099daa1d1e5df47778f7787faab45cdf12fe3a8"},
      {1, "03170a2e7597b7b7e3d84c05391d139a62b157e78786d8c082f29dcf4c111314"},
      {127, "f2fe67ff342e21b8f45e8f2e0bcd1d9243245d50ee6c78042e9c491388791c72"},
      {128, "c3582f71ebb2be66fa5dd750f80baae97554f3b015663c8be377cfcb2488c1d1"},
      {129, "f7f3c46ba2564ff4c4c162da1f5b605f9f1c4aa6a20652a9f9a337c1a2f5b9c9"},
      {hash_block - 1, "df58aad7d077418548eb43bd22bf8646df12f49e33061ac23ef86b33728544cc"},
      {hash_block, "b67120d458c3ce2e8a5b89bd0f72e81a2f5e0d7d908b5916c8fdd246bb169bdb"},
      {hash_block + 1, "4fc055a8c5c008b81e0289273a7704a2013d735d724b95b4a28a6dff2a4b309a"},
      {2 * hash_block, "7f2d2e1ac6a2382132a9cc245bd172153b3956c49d79bb8f7a32bc5357c26cb5"},
      {2 * hash_block + 1, "6387b2f867f66e9ea29b90864a34245c1a6547c739995069a435c621a2805526"},
   };
   for (const auto& [size, digest] : digests) {
      BOOST_TEST_CONTEXT(size << " bytes") {
         BOOST_CHECK_EQUAL(fc::to_hex(call(contract, counting_bytes(size))), digest);
      }
   }
} FC_LOG_AND_RETHROW() }

// The functions here run as long as their input asks for, so they check the deadline on the way. Past it, an input
// short enough to need no check still returns, and the next size up does not.
BOOST_FIXTURE_TEST_CASE(long_calls_check_the_deadline, host_tester) { try {
   test_utils::with_interface(*this, make_transaction(contract), [](webassembly::interface& host, auto& trx_context) {
      trx_context.transaction_timer.set_expired();

      const bytes           data = counting_bytes(hash_block + 1);
      const span<const char> one_block{data.data(), hash_block};
      const span<const char> longer{data.data(), hash_block + 1};
      std::array<char, 32>  digest{};
      BOOST_CHECK_NO_THROW(host.blake2b_256(one_block, digest));
      BOOST_CHECK_THROW(host.blake2b_256(longer, digest), deadline_exception);
      for (const bool keccak : {false, true}) {
         BOOST_CHECK_NO_THROW(host.sha3(one_block, digest, keccak));
         BOOST_CHECK_THROW(host.sha3(longer, digest, keccak), deadline_exception);
      }

      constexpr uint32_t          many_rounds = 1000;
      const std::array<char, 64>  state{};
      const std::array<char, 128> message{};
      const std::array<char, 8>   offset{};
      std::array<char, 64>        result{};
      const auto blake2_f = [&](uint32_t rounds) {
         host.blake2_f(rounds, state, message, offset, offset, true, result);
      };
      BOOST_CHECK_NO_THROW(blake2_f(1));
      BOOST_CHECK_THROW(blake2_f(many_rounds), deadline_exception);
   });
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_SUITE_END()
