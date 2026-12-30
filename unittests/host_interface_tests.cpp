#include <sysio/chain/account_object.hpp>
#include <sysio/chain/chain_config.hpp>
#include <sysio/chain/config.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/genesis_intrinsics.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/chain/transaction_context.hpp>
#include <sysio/chain/wasm_sysio_constraints.hpp>
#include <sysio/testing/tester.hpp>

#include "test_utils.hpp"

#include <fc/crypto/hex.hpp>
#include <fc/crypto/ripemd160.hpp>
#include <fc/crypto/sha1.hpp>
#include <fc/crypto/sha256.hpp>
#include <fc/crypto/sha512.hpp>
#include <fc/io/raw.hpp>
#include <fmt/format.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#ifdef SYSIO_NATIVE_MODULE_RUNTIME_ENABLED
   #include <sysio/chain/webassembly/native-module/native_context_stack.hpp>
/// The native exports of the privileged intrinsics and the public reads, as a contract built as a shared library calls
/// them.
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
void     set_finalizers(uint64_t packed_finalizer_format, const char* data, uint32_t datalen);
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

/// A host function, and a call to it.
struct host_call {
   std::string_view name;
   std::string_view call;
};

// The buffers are zeroed memory, which is an empty list to the functions that take one.

/// The functions that change chain state: each needs a privileged account and a writable transaction.
constexpr host_call privileged_calls[] = {
   {"preactivate_feature", "(call $f (i32.const 64) (i32.const 32))"},
   {"set_finalizers", "(call $f (i64.const 0) (i32.const 64) (i32.const 9))"},
   {"set_parameters_packed", "(call $f (i32.const 64) (i32.const 1))"},
   {"set_privileged", "(call $f (get_local $0) (i32.const 1))"},
   {"set_proposed_producers", "(call $f (i32.const 64) (i32.const 1))"},
   {"set_resource_limits", "(call $f (get_local $0) (i64.const -1) (i64.const -1) (i64.const -1))"},
   {"set_wasm_parameters_packed", "(call $f (i32.const 64) (i32.const 48))"},
};

/// The functions that read what the privileged ones set: any contract may call them.
constexpr host_call public_reads[] = {
   {"get_parameters_packed", "(call $f (i32.const 64) (i32.const 1) (i32.const 128) (i32.const 8))"},
   {"get_resource_limits", "(call $f (get_local $0) (i32.const 64) (i32.const 72) (i32.const 80))"},
   {"get_wasm_parameters_packed", "(call $f (i32.const 128) (i32.const 256) (i32.const 0))"},
   {"is_privileged", "(call $f (get_local $0))"},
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

/// Appends `more` to `to`.
void append(bytes& to, const bytes& more) { to.insert(to.end(), more.begin(), more.end()); }

/// What a variable-size reader returns for a buffer that is not empty.
enum class reader_returns {
   full_size,   ///< the full size of its result
   bytes_copied ///< the bytes it copied
};

/// One chain parameter: its id, and the field of chain_config it names.
struct config_parameter {
   uint32_t                                  id;
   std::function<bytes(const chain_config&)> packed; ///< the value of the field, packed
   std::function<void(chain_config&)>        step;   ///< adds `id + 1` to the field, a change no other id makes
};

template <typename T>
config_parameter parameter(uint32_t id, T chain_config::*field) {
   return {id, [field](const chain_config& config) { return fc::raw::pack(config.*field); },
           [id, field](chain_config& config) { config.*field += static_cast<T>(id + 1); }};
}

/// Every parameter id with the field it names, written out here rather than taken from the chain's own switch.
std::vector<config_parameter> config_parameters() {
   return {
      parameter(chain_config::max_block_net_usage_id, &chain_config::max_block_net_usage),
      parameter(chain_config::target_block_net_usage_pct_id, &chain_config::target_block_net_usage_pct),
      parameter(chain_config::max_transaction_net_usage_id, &chain_config::max_transaction_net_usage),
      parameter(chain_config::net_usage_leeway_id, &chain_config::net_usage_leeway),
      parameter(chain_config::max_block_cpu_usage_id, &chain_config::max_block_cpu_usage),
      parameter(chain_config::target_block_cpu_usage_pct_id, &chain_config::target_block_cpu_usage_pct),
      parameter(chain_config::max_transaction_cpu_usage_id, &chain_config::max_transaction_cpu_usage),
      parameter(chain_config::min_transaction_cpu_usage_id, &chain_config::min_transaction_cpu_usage),
      parameter(chain_config::max_transaction_lifetime_id, &chain_config::max_transaction_lifetime),
      parameter(chain_config::max_inline_action_size_id, &chain_config::max_inline_action_size),
      parameter(chain_config::max_inline_action_depth_id, &chain_config::max_inline_action_depth),
      parameter(chain_config::max_authority_depth_id, &chain_config::max_authority_depth),
      parameter(chain_config::max_action_return_value_size_id, &chain_config::max_action_return_value_size),
      parameter(chain_config::max_kv_key_size_id, &chain_config::max_kv_key_size),
      parameter(chain_config::max_kv_value_size_id, &chain_config::max_kv_value_size),
      parameter(chain_config::max_kv_secondary_key_size_id, &chain_config::max_kv_secondary_key_size),
      parameter(chain_config::notify_cpu_stipend_id, &chain_config::notify_cpu_stipend),
      parameter(chain_config::max_transaction_inline_bytes_id, &chain_config::max_transaction_inline_bytes),
   };
}

/// The packed list of parameter ids get_parameters_packed reads.
bytes pack_ids(const std::vector<uint32_t>& ids) {
   const std::vector<fc::unsigned_int> list(ids.begin(), ids.end());
   return fc::raw::pack(list);
}

/// One id and value pair as get_parameters_packed writes and set_parameters_packed reads it.
bytes pack_entry(uint32_t id, const bytes& value) {
   bytes entry = fc::raw::pack(fc::unsigned_int(id));
   append(entry, value);
   return entry;
}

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
   for (const host_call& function : privileged_calls) {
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
   for (const host_call& function : privileged_calls) {
      BOOST_TEST_CONTEXT(function.name) {
         deploy(privileged_contract, wast_calling(function.name, drop_result(function.name, function.call)));
         BOOST_CHECK_EXCEPTION(call_read_only(privileged_contract), wasm_execution_error,
                               fc_exception_message_is(
                                  fmt::format("{} not allowed in a readonly transaction", function.name)));
      }
   }
} FC_LOG_AND_RETHROW() }

// The reads run for an account that is not privileged, in a read-only transaction too.
BOOST_FIXTURE_TEST_CASE(reads_need_no_privilege, host_tester) { try {
   for (const host_call& function : public_reads) {
      BOOST_TEST_CONTEXT(function.name) {
         deploy(contract, wast_calling(function.name, drop_result(function.name, function.call)));
         BOOST_CHECK_NO_THROW(call(contract));
         BOOST_CHECK_NO_THROW(call_read_only(contract));
      }
   }
} FC_LOG_AND_RETHROW() }

// is_privileged reports the flag of the account it names. An account that does not exist is not privileged.
BOOST_FIXTURE_TEST_CASE(is_privileged_reports_the_flag, host_tester) { try {
   deploy(contract, wast_calling("is_privileged", R"=====(
  (drop (call $read_action_data (i32.const 0) (i32.const 8)))
  (i32.store (i32.const 8) (call $f (i64.load (i32.const 0))))
  (call $return (i32.const 8) (i32.const 4)))====="));
   const auto is_privileged = [&](account_name account) {
      return fc::raw::unpack<uint32_t>(call(contract, fc::raw::pack(account)));
   };
   BOOST_CHECK_EQUAL(is_privileged(privileged_contract), 1u);
   BOOST_CHECK_EQUAL(is_privileged(config::system_account_name), 1u);
   BOOST_CHECK_EQUAL(is_privileged(contract), 0u);
   BOOST_CHECK_EQUAL(is_privileged(alice), 0u);
   BOOST_CHECK_EQUAL(is_privileged("nobody"_n), 0u);
} FC_LOG_AND_RETHROW() }

#ifdef SYSIO_NATIVE_MODULE_RUNTIME_ENABLED
// A contract run natively meets the same privilege check, and its reads need none.
BOOST_FIXTURE_TEST_CASE(privileged_native_exports_need_a_privileged_account, host_tester) { try {
   const uint64_t         account = contract.to_uint64_t();
   std::array<char, 256>  buffer{};
   std::array<int64_t, 3> limits{};
   const std::vector<std::pair<std::string_view, std::function<void()>>> calls = {
      {"preactivate_feature", [&] { ::preactivate_feature(buffer.data(), 32); }},
      {"set_finalizers", [&] { ::set_finalizers(0, buffer.data(), 9); }},
      {"set_parameters_packed", [&] { ::set_parameters_packed(buffer.data(), 1); }},
      {"set_privileged", [&] { ::set_privileged(account, true); }},
      {"set_proposed_producers", [&] { ::set_proposed_producers(buffer.data(), 1); }},
      {"set_resource_limits", [&] { ::set_resource_limits(account, -1, -1, -1); }},
      {"set_wasm_parameters_packed", [&] { ::set_wasm_parameters_packed(buffer.data(), 48); }},
   };
   BOOST_REQUIRE_EQUAL(calls.size(), std::size(privileged_calls));
   const std::vector<std::pair<std::string_view, std::function<void()>>> reads = {
      {"get_parameters_packed", [&] { ::get_parameters_packed(buffer.data(), 1, buffer.data() + 8, 8); }},
      {"get_resource_limits", [&] { ::get_resource_limits(account, &limits[0], &limits[1], &limits[2]); }},
      {"get_wasm_parameters_packed", [&] { ::get_wasm_parameters_packed(buffer.data(), buffer.size(), 0); }},
      {"is_privileged", [&] { ::is_privileged(account); }},
   };
   BOOST_REQUIRE_EQUAL(reads.size(), std::size(public_reads));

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
         for (const auto& [name, read] : reads) {
            BOOST_TEST_CONTEXT(name) {
               BOOST_CHECK_NO_THROW(read());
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

      // The assert forms compare with the digest of the input, so only the deadline can stop them.
      const auto check_hash = [&](auto digest_type, std::string_view name, auto hash, auto assert_hash) {
         using Digest = typename decltype(digest_type)::type;
         BOOST_TEST_CONTEXT(name) {
            std::array<char, sizeof(Digest)> out{};
            const Digest one_block_digest = Digest::hash(one_block.data(), one_block.size());
            const Digest longer_digest    = Digest::hash(longer.data(), longer.size());
            const span<const char> one_block_expected{one_block_digest.data(), sizeof(Digest)};
            const span<const char> longer_expected{longer_digest.data(), sizeof(Digest)};
            BOOST_CHECK_NO_THROW((host.*hash)(one_block, out));
            BOOST_CHECK_THROW((host.*hash)(longer, out), deadline_exception);
            BOOST_CHECK_NO_THROW((host.*assert_hash)(one_block, one_block_expected));
            BOOST_CHECK_THROW((host.*assert_hash)(longer, longer_expected), deadline_exception);
         }
      };
      using webassembly::interface;
      check_hash(std::type_identity<fc::sha1>{}, "sha1", &interface::sha1, &interface::assert_sha1);
      check_hash(std::type_identity<fc::sha256>{}, "sha256", &interface::sha256, &interface::assert_sha256);
      check_hash(std::type_identity<fc::sha512>{}, "sha512", &interface::sha512, &interface::assert_sha512);
      check_hash(std::type_identity<fc::ripemd160>{}, "ripemd160", &interface::ripemd160, &interface::assert_ripemd160);

      // blake2_f checks the deadline after its first round, then after every hundredth.
      const std::array<char, 64>  state{};
      const std::array<char, 128> message{};
      const std::array<char, 8>   offset{};
      std::array<char, 64>        result{};
      const auto blake2_f = [&](uint32_t rounds) {
         host.blake2_f(rounds, state, message, offset, offset, true, result);
      };
      BOOST_CHECK_NO_THROW(blake2_f(0));
      BOOST_CHECK_THROW(blake2_f(1), deadline_exception);
   });
} FC_LOG_AND_RETHROW() }

// require_recipient notifies an account that exists, and refuses one that does not when it is called.
BOOST_FIXTURE_TEST_CASE(require_recipient_needs_an_account, host_tester) { try {
   deploy(contract, wast_calling("require_recipient", R"=====(
  (drop (call $read_action_data (i32.const 0) (i32.const 8)))
  (call $f (i64.load (i32.const 0))))====="));
   signed_transaction          trx   = make_transaction(contract, fc::raw::pack(alice));
   const transaction_trace_ptr trace = push_transaction(trx);
   produce_block();
   BOOST_REQUIRE_EQUAL(trace->action_traces.size(), 2u);
   BOOST_CHECK_EQUAL(trace->action_traces[1].receiver, alice);

   BOOST_CHECK_EXCEPTION(call(contract, fc::raw::pack("nobody"_n)), action_validate_exception,
                         fc_exception_message_is("require_recipient: account nobody does not exist"));
} FC_LOG_AND_RETHROW() }

// check_transaction_authorization answers false for an action that names a permission that does not exist, as it does
// for one the keys do not satisfy. Input it cannot read still aborts.
BOOST_FIXTURE_TEST_CASE(check_transaction_authorization_of_a_missing_permission, host_tester) { try {
   const bytes keys = fc::raw::pack(flat_set<public_key_type>{get_public_key(alice, "active")});
   const auto  packed_trx = [&](const permission_level& level) {
      transaction trx;
      trx.actions.emplace_back(std::vector<permission_level>{level}, contract, ""_n, bytes{});
      return fc::raw::pack(trx);
   };
   test_utils::with_interface(*this, make_transaction(contract), [&](webassembly::interface& host, auto&) {
      const auto authorized = [&](const permission_level& level) {
         return host.check_transaction_authorization(packed_trx(level), keys, {});
      };
      BOOST_CHECK(authorized({alice, config::active_name}));
      BOOST_CHECK(!authorized({bob, config::active_name}));
      BOOST_CHECK(!authorized({alice, "missing"_n}));

      bytes trailing = packed_trx({alice, config::active_name});
      trailing.push_back(0);
      BOOST_CHECK_EXCEPTION(host.check_transaction_authorization(trailing, keys, {}), wasm_execution_error,
                            fc_exception_message_is(
                               "check_transaction_authorization: 1 trailing bytes after the packed argument"));
   });
} FC_LOG_AND_RETHROW() }

// memcpy, memmove and memset that copy nothing take addresses from 0 to the end of memory, as every other buffer does,
// also when the module has no pages. One byte past the end aborts.
BOOST_FIXTURE_TEST_CASE(empty_memory_calls_take_the_end_of_memory, host_tester) { try {
   const auto memory_wast = [](uint32_t pages, std::string_view body) {
      return fmt::format(R"=====(
(module
 (import "env" "memcpy" (func $memcpy (param i32 i32 i32) (result i32)))
 (import "env" "memmove" (func $memmove (param i32 i32 i32) (result i32)))
 (import "env" "memset" (func $memset (param i32 i32 i32) (result i32)))
 (memory $0 {})
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
  {}
 )
)
)=====",
                         pages, body);
   };
   /// The empty calls with `at` as each address in turn, the other address 0. A set, since they coincide for 0.
   const auto empty_calls = [](uint32_t at) {
      return std::set<std::string>{
         fmt::format("(drop (call $memcpy (i32.const {}) (i32.const 0) (i32.const 0)))", at),
         fmt::format("(drop (call $memcpy (i32.const 0) (i32.const {}) (i32.const 0)))", at),
         fmt::format("(drop (call $memmove (i32.const {}) (i32.const 0) (i32.const 0)))", at),
         fmt::format("(drop (call $memmove (i32.const 0) (i32.const {}) (i32.const 0)))", at),
         fmt::format("(drop (call $memset (i32.const {}) (i32.const 0) (i32.const 0)))", at),
      };
   };
   for (const uint32_t pages : {0u, 1u}) {
      const uint32_t end = pages * wasm_constraints::wasm_page_size;
      for (const std::string& body : empty_calls(end)) {
         BOOST_TEST_CONTEXT(pages << " pages: " << body) {
            deploy(contract, memory_wast(pages, body));
            BOOST_CHECK_NO_THROW(call(contract));
         }
      }
      for (const std::string& body : empty_calls(end + 1)) {
         BOOST_TEST_CONTEXT(pages << " pages: " << body) {
            deploy(contract, memory_wast(pages, body));
            BOOST_CHECK_THROW(call(contract), wasm_execution_error);
         }
      }
   }
} FC_LOG_AND_RETHROW() }

// The message of sysio_assert_message is cut at 1024 bytes.
BOOST_FIXTURE_TEST_CASE(assert_message_is_cut_at_1024_bytes, host_tester) { try {
   constexpr size_t  kept = 1024;
   const std::string message = std::string(kept, 'a') + "b";
   const std::string expected = "assertion failure with message: " + std::string(kept, 'a');
   test_utils::with_interface(*this, make_transaction(contract), [&](webassembly::interface& host, auto&) {
      BOOST_CHECK_EXCEPTION(host.sysio_assert_message({message.data(), kept}), sysio_assert_message_exception,
                            fc_exception_message_is(expected));
      BOOST_CHECK_EXCEPTION(host.sysio_assert_message({message.data(), message.size()}),
                            sysio_assert_message_exception, fc_exception_message_is(expected));
   });
} FC_LOG_AND_RETHROW() }

// set_resource_limits takes -1 for no limit and refuses anything lower.
BOOST_FIXTURE_TEST_CASE(resource_limits_below_minus_one_abort, host_tester) { try {
   test_utils::with_interface(*this, make_transaction(contract), [&](webassembly::interface& host, auto&) {
      constexpr int64_t below = -2;
      BOOST_CHECK_EXCEPTION(host.set_resource_limits(alice, below, -1, -1), wasm_execution_error,
                            fc_exception_message_is("invalid value for ram resource limit expected [-1,INT64_MAX]"));
      BOOST_CHECK_EXCEPTION(host.set_resource_limits(alice, -1, below, -1), wasm_execution_error,
                            fc_exception_message_is("invalid value for net resource weight expected [-1,INT64_MAX]"));
      BOOST_CHECK_EXCEPTION(host.set_resource_limits(alice, -1, -1, below), wasm_execution_error,
                            fc_exception_message_is("invalid value for cpu resource weight expected [-1,INT64_MAX]"));
      BOOST_CHECK_NO_THROW(host.set_resource_limits(alice, -1, -1, -1));
   });
} FC_LOG_AND_RETHROW() }

// Each variable-size reader copies the prefix of its result into a short buffer and leaves the bytes after it alone.
// For an empty buffer every reader returns the full size. Otherwise read_action_data, read_transaction and
// get_active_producers return the bytes copied, as on Antelope, and the other readers the full size.
BOOST_FIXTURE_TEST_CASE(short_buffers_receive_the_prefix, host_tester) { try {
   constexpr size_t         action_data_size = 20;
   const signed_transaction trx              = make_transaction(contract, counting_bytes(action_data_size));
   const auto&              metadata         = control->db().get<account_metadata_object, by_name>(contract);
   bytes code_hash_result = fc::raw::pack(fc::unsigned_int(0));
   append(code_hash_result, fc::raw::pack(metadata.code_sequence));
   append(code_hash_result, fc::raw::pack(metadata.code_hash));
   append(code_hash_result, fc::raw::pack(metadata.vm_type));
   append(code_hash_result, fc::raw::pack(metadata.vm_version));
   bytes wasm_parameters = fc::raw::pack(uint32_t{0});
   append(wasm_parameters, fc::raw::pack(control->get_global_properties().wasm_configuration));

   test_utils::with_interface(*this, trx, [&](webassembly::interface& host, auto&) {
      static constexpr char canary = '\x5a';
      const auto            check_reader = [&](std::string_view name, const bytes& expected, reader_returns returns,
                                    const std::function<int64_t(span<char>)>& read) {
         BOOST_TEST_CONTEXT(name) {
            BOOST_REQUIRE_GT(expected.size(), 2u);
            for (const size_t size : {size_t{0}, size_t{1}, expected.size() / 2, expected.size() - 1, expected.size(),
                                      expected.size() + 1}) {
               BOOST_TEST_CONTEXT(size << "-byte buffer") {
                  bytes          buffer(expected.size() + 2, canary);
                  const int64_t  result = read(span<char>{buffer.data(), size});
                  const size_t   copied = std::min(size, expected.size());
                  const bool     full   = size == 0 || returns == reader_returns::full_size;
                  BOOST_CHECK_EQUAL(result, static_cast<int64_t>(full ? expected.size() : copied));
                  BOOST_CHECK(std::equal(expected.begin(), expected.begin() + copied, buffer.begin()));
                  BOOST_CHECK(std::all_of(buffer.begin() + copied, buffer.end(), [](char c) { return c == canary; }));
               }
            }
         }
      };

      const std::vector<account_name> active = host.get_context().get_active_producers();
      bytes producers(active.size() * sizeof(account_name));
      std::memcpy(producers.data(), active.data(), producers.size());

      check_reader("read_action_data", trx.actions.front().data, reader_returns::bytes_copied,
                   [&](span<char> out) { return host.read_action_data(out); });
      check_reader("read_transaction", fc::raw::pack(static_cast<const transaction&>(trx)),
                   reader_returns::bytes_copied, [&](span<char> out) { return host.read_transaction(out); });
      check_reader("get_active_producers", producers, reader_returns::bytes_copied,
                   [&](span<char> out) { return host.get_active_producers(out); });
      check_reader("get_action", fc::raw::pack(trx.actions.front()), reader_returns::full_size,
                   [&](span<char> out) { return host.get_action(0, out); });
      check_reader("get_code_hash", code_hash_result, reader_returns::full_size,
                   [&](span<char> out) { return host.get_code_hash(contract, 0, out); });
      check_reader("get_wasm_parameters_packed", wasm_parameters, reader_returns::full_size,
                   [&](span<char> out) { return host.get_wasm_parameters_packed(out, 0); });
   });
} FC_LOG_AND_RETHROW() }

// recover_key and assert_recover_key accept an EM or ED signature made for signing_purpose::message only.
BOOST_FIXTURE_TEST_CASE(recover_key_checks_wallet_signatures_as_messages, host_tester) { try {
   using fc::crypto::private_key;
   using fc::crypto::signing_purpose;
   const digest_type digest = digest_type::hash(std::string("wallet signature"));

   test_utils::with_interface(*this, make_transaction(contract), [&](webassembly::interface& host, auto&) {
      const span<const char> digest_bytes{digest.data(), digest.data_size()};
      for (const private_key::key_type type : {private_key::key_type::em, private_key::key_type::ed}) {
         const private_key key         = private_key::generate(type);
         const bytes       expected    = fc::raw::pack(key.get_public_key());
         const bytes       message     = fc::raw::pack(key.sign(digest, signing_purpose::message));
         const bytes       transaction = fc::raw::pack(key.sign(digest, signing_purpose::transaction));

         bytes recovered(expected.size());
         BOOST_REQUIRE_EQUAL(host.recover_key(digest_bytes, message, recovered), static_cast<int32_t>(expected.size()));
         BOOST_CHECK(recovered == expected);
         BOOST_CHECK_NO_THROW(host.assert_recover_key(digest_bytes, message, expected));

         // Over another text an EM signature recovers another key, and an ED signature does not verify.
         recovered.assign(expected.size(), 0);
         const int32_t result = host.recover_key(digest_bytes, transaction, recovered);
         BOOST_CHECK(recovered != expected);
         if (type == private_key::key_type::ed) BOOST_CHECK_EQUAL(result, -1);
         BOOST_CHECK_THROW(host.assert_recover_key(digest_bytes, transaction, expected), fc::exception);
      }
   });
} FC_LOG_AND_RETHROW() }

// recover_key and get_action write nothing when they return -1.
BOOST_FIXTURE_TEST_CASE(failed_readers_write_nothing, host_tester) { try {
   const digest_type digest    = digest_type::hash(std::string("failed readers"));
   const bytes       signature =
      fc::raw::pack(get_private_key(alice, "active").sign(digest, fc::crypto::signing_purpose::message));
   const auto        edited    = [&](size_t at, char value) {
      bytes result = signature;
      result[at]   = value;
      return result;
   };
   bytes trailing = signature;
   trailing.push_back(0);
   constexpr size_t recovery_byte = 1; ///< after the variant tag
   const std::vector<std::pair<std::string_view, bytes>> signatures = {
      {"empty", {}},
      {"variant tag only", bytes(signature.begin(), signature.begin() + 1)},
      {"unknown variant", edited(0, '\x7f')},
      {"recovery byte out of range", edited(recovery_byte, 0)},
      {"trailing byte", trailing},
   };

   test_utils::with_interface(*this, make_transaction(contract), [&](webassembly::interface& host, auto&) {
      constexpr char canary = '\x5a';
      const bytes    untouched(128, canary);
      bytes          buffer = untouched;
      BOOST_REQUIRE_GT(host.recover_key({digest.data(), digest.data_size()}, signature, buffer), 0);
      for (const auto& [name, sig] : signatures) {
         BOOST_TEST_CONTEXT(name) {
            buffer = untouched;
            BOOST_CHECK_EQUAL(host.recover_key({digest.data(), digest.data_size()}, sig, buffer), -1);
            BOOST_CHECK(buffer == untouched);
         }
      }

      constexpr uint32_t past_the_actions = 1;
      buffer                              = untouched;
      BOOST_CHECK_EQUAL(host.get_action(past_the_actions, buffer), -1);
      BOOST_CHECK(buffer == untouched);
   });
} FC_LOG_AND_RETHROW() }

// Each parameter id reads and writes its own field, compared by value. A repeated id fails both calls.
BOOST_FIXTURE_TEST_CASE(parameter_ids_name_their_fields, host_tester) { try {
   const std::vector<config_parameter> parameters = config_parameters();
   BOOST_REQUIRE_EQUAL(parameters.size(), static_cast<size_t>(chain_config::PARAMS_COUNT));

   test_utils::with_interface(*this, make_transaction(contract), [&](webassembly::interface& host, auto&) {
      const auto live = [&]() -> const chain_config& { return control->get_global_properties().configuration; };
      const auto get  = [&](const std::vector<uint32_t>& ids) {
         const bytes          packed_ids = pack_ids(ids);
         std::array<char, 64> out{};
         const uint32_t       size = host.get_parameters_packed(packed_ids, out);
         BOOST_REQUIRE_LE(size, out.size());
         return bytes(out.begin(), out.begin() + size);
      };
      const auto check_get = [&](const chain_config& config) {
         for (const config_parameter& p : parameters) {
            BOOST_TEST_CONTEXT("id " << p.id) {
               bytes expected = fc::raw::pack(fc::unsigned_int(1));
               append(expected, pack_entry(p.id, p.packed(config)));
               BOOST_CHECK(get({p.id}) == expected);
            }
         }
      };
      check_get(live());

      chain_config expected = live();
      bytes        all      = fc::raw::pack(fc::unsigned_int(parameters.size()));
      for (const config_parameter& p : parameters) {
         p.step(expected);
         append(all, pack_entry(p.id, p.packed(expected)));
      }
      host.set_parameters_packed(all);
      for (const config_parameter& p : parameters) {
         BOOST_TEST_CONTEXT("id " << p.id) {
            BOOST_CHECK(p.packed(live()) == p.packed(expected));
         }
      }
      BOOST_CHECK(live() == expected);
      check_get(expected);

      const config_parameter& first = parameters.front();
      std::array<char, 64>    out{};
      BOOST_CHECK_EXCEPTION(host.get_parameters_packed(pack_ids({first.id, first.id}), out), config_parse_error,
                            fc_exception_message_is(fmt::format("duplicate id provided: {}", first.id)));
      bytes repeated = fc::raw::pack(fc::unsigned_int(2));
      append(repeated, pack_entry(first.id, first.packed(expected)));
      append(repeated, pack_entry(first.id, first.packed(expected)));
      BOOST_CHECK_EXCEPTION(host.set_parameters_packed(repeated), config_parse_error,
                            fc_exception_message_is(fmt::format("duplicate id provided: {}", first.id)));
   });
} FC_LOG_AND_RETHROW() }

// check_transaction_authorization and check_permission_authorization check the deadline as they unpack each list. A
// deadline that passes on the way ends the call before the byte left over, which is an error of its own.
BOOST_FIXTURE_TEST_CASE(authorization_lists_check_the_deadline, host_tester) { try {
   constexpr uint32_t         elements = 1 << 16;
   constexpr fc::microseconds time_limit(100);
   const auto zeroes_with_byte_left_over = [](size_t element_size) {
      bytes list = fc::raw::pack(fc::unsigned_int(elements));
      list.resize(list.size() + elements * element_size + 1);
      return list;
   };
   const bytes keys        = zeroes_with_byte_left_over(fc::raw::pack_size(public_key_type{}));
   const bytes permissions = zeroes_with_byte_left_over(fc::raw::pack_size(permission_level{}));
   const bytes trx         = fc::raw::pack(transaction{});
   const bytes none;

   test_utils::with_interface(*this, make_transaction(contract), [&](webassembly::interface& host, auto& trx_context) {
      const std::array<std::function<void()>, 4> calls{
         [&] { host.check_transaction_authorization(trx, keys, none); },
         [&] { host.check_transaction_authorization(trx, none, permissions); },
         [&] { host.check_permission_authorization(contract, config::active_name, keys, none); },
         [&] { host.check_permission_authorization(contract, config::active_name, none, permissions); }};
      for (const std::function<void()>& call : calls)
         BOOST_CHECK_THROW(call(), wasm_execution_error);
      for (const std::function<void()>& call : calls) {
         trx_context.transaction_timer.stop();
         trx_context.transaction_timer.start(fc::time_point::now() + time_limit);
         BOOST_CHECK_THROW(call(), deadline_exception);
      }
   });
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_SUITE_END()
