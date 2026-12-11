// Native intrinsic exports for the native_module runtime.
//
// These extern "C" functions match the CDT C API signatures and are resolved
// at dlopen time by native-compiled contract .so files. Each dispatches
// through the thread-local webassembly::interface* context stack.
//
// The test executable (unit_test) exports these symbols via --dynamic-list.

#include <sysio/chain/webassembly/native-module/native_context_stack.hpp>
#include <sysio/chain/webassembly/common.hpp>
#include <sysio/chain/apply_context.hpp>

#include <cstdint>
#include <cstdlib>
#include <vector>

#define INTRINSIC_EXPORT extern "C" __attribute__((visibility("default")))

using namespace sysio::chain;
using sysio::chain::webassembly::native_module::native_context_stack;

// For native code, memory is already in host address space - no WASM bounds checking needed.

// ============================================================================
// System
// ============================================================================

INTRINSIC_EXPORT
[[noreturn]] void sysio_assert_message(const char* msg, uint32_t msg_len) {
   native_context_stack::current()->sysio_assert_message(span<const char>{msg, msg_len});
   __builtin_unreachable(); // sysio_assert_message throws
}

INTRINSIC_EXPORT
[[noreturn]] void sysio_assert_code(uint64_t code) {
   native_context_stack::current()->sysio_assert_code(code);
   __builtin_unreachable(); // sysio_assert_code throws
}

INTRINSIC_EXPORT
[[noreturn]] void sysio_exit(int32_t code) {
   native_context_stack::current()->sysio_exit(code);
   __builtin_unreachable(); // sysio_exit throws, but compiler needs this
}

INTRINSIC_EXPORT
uint64_t current_time() {
   return native_context_stack::current()->current_time();
}

INTRINSIC_EXPORT
uint32_t get_block_num() {
   return native_context_stack::current()->get_block_num();
}

INTRINSIC_EXPORT
bool is_feature_activated(const char* feature_digest, uint32_t len) {
   return native_context_stack::current()->is_feature_activated(span<const char>{feature_digest, len});
}

INTRINSIC_EXPORT
uint64_t get_sender() {
   return native_context_stack::current()->get_sender().to_uint64_t();
}

INTRINSIC_EXPORT
int64_t get_ram_usage(uint64_t account) {
   return native_context_stack::current()->get_ram_usage(name{account});
}

// ============================================================================
// Action
// ============================================================================

INTRINSIC_EXPORT
uint32_t read_action_data(void* msg, uint32_t len) {
   return native_context_stack::current()->read_action_data(span<char>{static_cast<char*>(msg), len});
}

INTRINSIC_EXPORT
uint32_t action_data_size() {
   return native_context_stack::current()->action_data_size();
}

INTRINSIC_EXPORT
uint64_t current_receiver() {
   return native_context_stack::current()->current_receiver().to_uint64_t();
}

INTRINSIC_EXPORT
void set_action_return_value(void* data, size_t size) {
   native_context_stack::current()->set_action_return_value(
      sysio::vm::span<const char>{static_cast<const char*>(data), size});
}

// ============================================================================
// Authorization
// ============================================================================

INTRINSIC_EXPORT
void require_auth(uint64_t account) {
   native_context_stack::current()->require_auth(name{account});
}

INTRINSIC_EXPORT
void require_auth2(uint64_t account, uint64_t permission) {
   native_context_stack::current()->require_auth2(name{account}, name{permission});
}

INTRINSIC_EXPORT
bool has_auth(uint64_t account) {
   return native_context_stack::current()->has_auth(name{account});
}

INTRINSIC_EXPORT
void require_recipient(uint64_t recipient) {
   native_context_stack::current()->require_recipient(name{recipient});
}

INTRINSIC_EXPORT
bool is_account(uint64_t account) {
   return native_context_stack::current()->is_account(name{account});
}

INTRINSIC_EXPORT
uint32_t get_code_hash(uint64_t account, uint32_t struct_version, char* result_buffer, size_t buffer_size) {
   return native_context_stack::current()->get_code_hash(
      name{account}, struct_version,
      sysio::vm::span<char>{result_buffer, buffer_size});
}

// ============================================================================
// Crypto
// ============================================================================

INTRINSIC_EXPORT
void assert_sha256(const char* data, uint32_t datalen, const char* hash, uint32_t hash_len) {
   native_context_stack::current()->assert_sha256(span<const char>{data, datalen}, span<const char>{hash, hash_len});
}

INTRINSIC_EXPORT
void assert_sha1(const char* data, uint32_t datalen, const char* hash, uint32_t hash_len) {
   native_context_stack::current()->assert_sha1(span<const char>{data, datalen}, span<const char>{hash, hash_len});
}

INTRINSIC_EXPORT
void assert_sha512(const char* data, uint32_t datalen, const char* hash, uint32_t hash_len) {
   native_context_stack::current()->assert_sha512(span<const char>{data, datalen}, span<const char>{hash, hash_len});
}

INTRINSIC_EXPORT
void assert_ripemd160(const char* data, uint32_t datalen, const char* hash, uint32_t hash_len) {
   native_context_stack::current()->assert_ripemd160(span<const char>{data, datalen}, span<const char>{hash, hash_len});
}

INTRINSIC_EXPORT
void sha256(const char* data, uint32_t datalen, char* hash, uint32_t hash_len) {
   native_context_stack::current()->sha256(span<const char>{data, datalen}, span<char>{hash, hash_len});
}

INTRINSIC_EXPORT
void sha1(const char* data, uint32_t datalen, char* hash, uint32_t hash_len) {
   native_context_stack::current()->sha1(span<const char>{data, datalen}, span<char>{hash, hash_len});
}

INTRINSIC_EXPORT
void sha512(const char* data, uint32_t datalen, char* hash, uint32_t hash_len) {
   native_context_stack::current()->sha512(span<const char>{data, datalen}, span<char>{hash, hash_len});
}

INTRINSIC_EXPORT
void ripemd160(const char* data, uint32_t datalen, char* hash, uint32_t hash_len) {
   native_context_stack::current()->ripemd160(span<const char>{data, datalen}, span<char>{hash, hash_len});
}

INTRINSIC_EXPORT
int32_t recover_key(const char* digest, uint32_t digest_len, const char* sig, uint32_t siglen, char* pub,
                    uint32_t publen) {
   return native_context_stack::current()->recover_key(span<const char>{digest, digest_len},
                                                       span<const char>{sig, siglen}, span<char>{pub, publen});
}

INTRINSIC_EXPORT
void assert_recover_key(const char* digest, uint32_t digest_len, const char* sig, uint32_t siglen, const char* pub,
                        uint32_t publen) {
   native_context_stack::current()->assert_recover_key(span<const char>{digest, digest_len},
                                                       span<const char>{sig, siglen}, span<const char>{pub, publen});
}

// ============================================================================
// Console / Print
// ============================================================================

INTRINSIC_EXPORT
void print_fmt(const char* fmt, uint32_t fmt_len, const char* args, uint32_t args_len) {
   native_context_stack::current()->print_fmt(span<const char>{fmt, fmt_len}, span<const char>{args, args_len});
}

// ============================================================================
// KV Database
// ============================================================================

INTRINSIC_EXPORT
int32_t kv_set(uint32_t table_id, uint64_t payer, const char* key, uint32_t key_len, const char* value, uint32_t value_len, uint32_t mode) {
   return native_context_stack::current()->kv_set(table_id, payer, span<const char>{key, key_len}, span<const char>{value, value_len}, mode);
}

INTRINSIC_EXPORT
int32_t kv_erase(uint32_t table_id, const char* key, uint32_t key_len) {
   return native_context_stack::current()->kv_erase(table_id, span<const char>{key, key_len});
}

INTRINSIC_EXPORT
int32_t kv_get(uint32_t table_id, uint64_t code, const char* key, uint32_t key_len, uint32_t offset, char* value, uint32_t value_len) {
   return native_context_stack::current()->kv_get(table_id, code, span<const char>{key, key_len}, offset, span<char>{value, value_len});
}

INTRINSIC_EXPORT
int32_t kv_idx_store(uint32_t table_id, uint64_t payer, const char* pri_key, uint32_t pri_key_len, const char* sec_key, uint32_t sec_key_len) {
   return native_context_stack::current()->kv_idx_store(table_id, payer, span<const char>{pri_key, pri_key_len}, span<const char>{sec_key, sec_key_len});
}

INTRINSIC_EXPORT
int32_t kv_idx_update(uint32_t table_id, uint64_t payer, const char* pri_key, uint32_t pri_key_len, const char* old_sec_key, uint32_t old_sec_key_len, const char* new_sec_key, uint32_t new_sec_key_len) {
   return native_context_stack::current()->kv_idx_update(table_id, payer, span<const char>{pri_key, pri_key_len}, span<const char>{old_sec_key, old_sec_key_len}, span<const char>{new_sec_key, new_sec_key_len});
}

INTRINSIC_EXPORT
int32_t kv_idx_erase(uint32_t table_id, const char* pri_key, uint32_t pri_key_len, const char* sec_key, uint32_t sec_key_len) {
   return native_context_stack::current()->kv_idx_erase(table_id, span<const char>{pri_key, pri_key_len}, span<const char>{sec_key, sec_key_len});
}

INTRINSIC_EXPORT
int32_t kv_it_create(uint32_t table_id, uint64_t code, const char* prefix, uint32_t prefix_len, const char* seek, uint32_t seek_len) {
   return native_context_stack::current()->kv_it_create(table_id, code, span<const char>{prefix, prefix_len}, span<const char>{seek, seek_len});
}

INTRINSIC_EXPORT
int32_t kv_it_next(int32_t handle, char* key, uint32_t key_len, char* value, uint32_t value_len, uint32_t* key_size, uint32_t* value_size) {
   return native_context_stack::current()->kv_it_next(handle, span<char>{key, key_len}, span<char>{value, value_len}, value_ptr<uint32_t>{key_size}, value_ptr<uint32_t>{value_size});
}

INTRINSIC_EXPORT
int32_t kv_it_prev(int32_t handle, char* key, uint32_t key_len, char* value, uint32_t value_len, uint32_t* key_size, uint32_t* value_size) {
   return native_context_stack::current()->kv_it_prev(handle, span<char>{key, key_len}, span<char>{value, value_len}, value_ptr<uint32_t>{key_size}, value_ptr<uint32_t>{value_size});
}

INTRINSIC_EXPORT
int32_t kv_it_lower_bound(int32_t handle, const char* seek, uint32_t seek_len, char* key, uint32_t key_len, char* value, uint32_t value_len, uint32_t* key_size, uint32_t* value_size) {
   return native_context_stack::current()->kv_it_lower_bound(handle, span<const char>{seek, seek_len}, span<char>{key, key_len}, span<char>{value, value_len}, value_ptr<uint32_t>{key_size}, value_ptr<uint32_t>{value_size});
}

INTRINSIC_EXPORT
int32_t kv_it_read(int32_t handle, uint32_t offset, char* key, uint32_t key_len, char* value, uint32_t value_len, uint32_t* key_size, uint32_t* value_size) {
   return native_context_stack::current()->kv_it_read(handle, offset, span<char>{key, key_len}, span<char>{value, value_len}, value_ptr<uint32_t>{key_size}, value_ptr<uint32_t>{value_size});
}

INTRINSIC_EXPORT
void kv_it_destroy(int32_t handle) {
   native_context_stack::current()->kv_it_destroy(handle);
}

INTRINSIC_EXPORT
int32_t kv_idx_create(uint32_t table_id, uint64_t code, const char* prefix, uint32_t prefix_len, const char* seek, uint32_t seek_len) {
   return native_context_stack::current()->kv_idx_create(table_id, code, span<const char>{prefix, prefix_len}, span<const char>{seek, seek_len});
}

INTRINSIC_EXPORT
int32_t kv_idx_next(int32_t handle, char* sec_key, uint32_t sec_key_len, char* pri_key, uint32_t pri_key_len, uint32_t* sec_size, uint32_t* pri_size) {
   return native_context_stack::current()->kv_idx_next(handle, span<char>{sec_key, sec_key_len}, span<char>{pri_key, pri_key_len}, value_ptr<uint32_t>{sec_size}, value_ptr<uint32_t>{pri_size});
}

INTRINSIC_EXPORT
int32_t kv_idx_prev(int32_t handle, char* sec_key, uint32_t sec_key_len, char* pri_key, uint32_t pri_key_len, uint32_t* sec_size, uint32_t* pri_size) {
   return native_context_stack::current()->kv_idx_prev(handle, span<char>{sec_key, sec_key_len}, span<char>{pri_key, pri_key_len}, value_ptr<uint32_t>{sec_size}, value_ptr<uint32_t>{pri_size});
}

INTRINSIC_EXPORT
int32_t kv_idx_lower_bound(int32_t handle, const char* seek, uint32_t seek_len, char* sec_key, uint32_t sec_key_len, char* pri_key, uint32_t pri_key_len, uint32_t* sec_size, uint32_t* pri_size) {
   return native_context_stack::current()->kv_idx_lower_bound(handle, span<const char>{seek, seek_len}, span<char>{sec_key, sec_key_len}, span<char>{pri_key, pri_key_len}, value_ptr<uint32_t>{sec_size}, value_ptr<uint32_t>{pri_size});
}

INTRINSIC_EXPORT
int32_t kv_idx_read(int32_t handle, char* sec_key, uint32_t sec_key_len, char* pri_key, uint32_t pri_key_len, uint32_t* sec_size, uint32_t* pri_size) {
   return native_context_stack::current()->kv_idx_read(handle, span<char>{sec_key, sec_key_len}, span<char>{pri_key, pri_key_len}, value_ptr<uint32_t>{sec_size}, value_ptr<uint32_t>{pri_size});
}

INTRINSIC_EXPORT
void kv_idx_destroy(int32_t handle) {
   native_context_stack::current()->kv_idx_destroy(handle);
}

INTRINSIC_EXPORT
int32_t kv_idx_find(uint32_t table_id, uint64_t code, const char* prefix, uint32_t prefix_len, const char* sec_key, uint32_t sec_key_len) {
   return native_context_stack::current()->kv_idx_find(table_id, code, span<const char>{prefix, prefix_len}, span<const char>{sec_key, sec_key_len});
}

// ============================================================================
// Transaction
// ============================================================================

INTRINSIC_EXPORT
void send_inline(char* serialized_action, size_t size) {
   native_context_stack::current()->send_inline(span<const char>{serialized_action, size});
}

INTRINSIC_EXPORT
int32_t read_transaction(char* buffer, size_t buffer_size) {
   return native_context_stack::current()->read_transaction(span<char>{buffer, buffer_size});
}

INTRINSIC_EXPORT
int32_t get_action(uint32_t index, char* buffer, size_t buffer_size) {
   return native_context_stack::current()->get_action(index, span<char>{buffer, buffer_size});
}

// ============================================================================
// Privileged
// ============================================================================

INTRINSIC_EXPORT
void set_resource_limits(uint64_t account, int64_t ram_bytes, int64_t net_weight, int64_t cpu_weight) {
   native_context_stack::current()->set_resource_limits(name{account}, ram_bytes, net_weight, cpu_weight);
}

INTRINSIC_EXPORT
void get_resource_limits(uint64_t account, int64_t* ram_bytes, int64_t* net_weight, int64_t* cpu_weight) {
   native_context_stack::current()->get_resource_limits(name{account}, value_ptr<int64_t>{ram_bytes},
                                                        value_ptr<int64_t>{net_weight}, value_ptr<int64_t>{cpu_weight});
}

INTRINSIC_EXPORT
uint32_t get_parameters_packed(const char* ids, uint32_t ids_len, char* params, uint32_t params_len) {
   return native_context_stack::current()->get_parameters_packed(
      sysio::vm::span<const char>{ids, ids_len},
      sysio::vm::span<char>{params, params_len});
}

INTRINSIC_EXPORT
void set_parameters_packed(const char* params, uint32_t params_len) {
   native_context_stack::current()->set_parameters_packed(
      sysio::vm::span<const char>{params, params_len});
}

INTRINSIC_EXPORT
uint32_t get_wasm_parameters_packed(char* data, uint32_t datalen, uint32_t max_version) {
   return native_context_stack::current()->get_wasm_parameters_packed(span<char>{data, datalen}, max_version);
}

INTRINSIC_EXPORT
void set_wasm_parameters_packed(const char* data, uint32_t datalen) {
   native_context_stack::current()->set_wasm_parameters_packed(span<const char>{data, datalen});
}

INTRINSIC_EXPORT
bool is_privileged(uint64_t account) {
   return native_context_stack::current()->is_privileged(name{account});
}

INTRINSIC_EXPORT
void set_privileged(uint64_t account, bool is_priv) {
   native_context_stack::current()->set_privileged(name{account}, is_priv);
}

INTRINSIC_EXPORT
void preactivate_feature(const char* feature_digest, uint32_t len) {
   native_context_stack::current()->preactivate_feature(span<const char>{feature_digest, len});
}

INTRINSIC_EXPORT
void set_proposed_producers(const char* data, uint32_t datalen) {
   native_context_stack::current()->set_proposed_producers(span<const char>{data, datalen});
}

INTRINSIC_EXPORT
int32_t get_active_producers(uint64_t* producers, uint32_t datalen) {
   // datalen is a byte count (CDT-side ABI); the interface takes a byte span
   return native_context_stack::current()->get_active_producers(
      sysio::vm::span<char>{(char*)producers, datalen});
}

INTRINSIC_EXPORT
void set_finalizers(uint64_t packed_finalizer_format, const char* data, size_t datalen) {
   native_context_stack::current()->set_finalizers(packed_finalizer_format,
      sysio::vm::span<const char>{data, datalen});
}

// ============================================================================
// Permission
// ============================================================================

INTRINSIC_EXPORT
int32_t check_transaction_authorization(const char* trx_data, uint32_t trx_size,
                                        const char* pubkeys_data, uint32_t pubkeys_size,
                                        const char* perms_data, uint32_t perms_size) {
   return native_context_stack::current()->check_transaction_authorization(
      span<const char>{trx_data, trx_size},
      span<const char>{pubkeys_data, pubkeys_size},
      span<const char>{perms_data, perms_size});
}

INTRINSIC_EXPORT
int32_t check_permission_authorization(uint64_t account, uint64_t permission,
                                       const char* pubkeys_data, uint32_t pubkeys_size,
                                       const char* perms_data, uint32_t perms_size) {
   return native_context_stack::current()->check_permission_authorization(
      name{account}, name{permission},
      span<const char>{pubkeys_data, pubkeys_size},
      span<const char>{perms_data, perms_size});
}

INTRINSIC_EXPORT
int32_t get_permission_lower_bound(uint64_t account, uint64_t permission, char* buffer, uint32_t buffer_size) {
   return native_context_stack::current()->get_permission_lower_bound(name{account}, name{permission}, span<char>{buffer, buffer_size});
}

// ============================================================================
// Crypto extensions
// ============================================================================

/// Dispatch one detached Ed25519 verification through the active native contract context.
INTRINSIC_EXPORT
int32_t ed25519_verify(const char* msg, uint32_t msg_len, const char* sig, uint32_t sig_len,
                       const char* pub, uint32_t pub_len) {
   return native_context_stack::current()->ed25519_verify(
      span<const char>{msg, msg_len}, span<const char>{sig, sig_len}, span<const char>{pub, pub_len});
}

INTRINSIC_EXPORT
int32_t alt_bn128_add(const char* op1, uint32_t op1_len, const char* op2, uint32_t op2_len, char* result, uint32_t result_len) {
   return native_context_stack::current()->alt_bn128_add(
      sysio::vm::span<const char>{op1, op1_len},
      sysio::vm::span<const char>{op2, op2_len},
      sysio::vm::span<char>{result, result_len});
}

INTRINSIC_EXPORT
int32_t alt_bn128_mul(const char* g1, uint32_t g1_len, const char* scalar, uint32_t scalar_len, char* result, uint32_t result_len) {
   return native_context_stack::current()->alt_bn128_mul(
      sysio::vm::span<const char>{g1, g1_len},
      sysio::vm::span<const char>{scalar, scalar_len},
      sysio::vm::span<char>{result, result_len});
}

INTRINSIC_EXPORT
int32_t alt_bn128_pair(const char* pairs, uint32_t pairs_len) {
   return native_context_stack::current()->alt_bn128_pair(
      sysio::vm::span<const char>{pairs, pairs_len});
}

INTRINSIC_EXPORT
int32_t mod_exp(const char* base, uint32_t base_len, const char* exp, uint32_t exp_len, const char* mod, uint32_t mod_len, char* result, uint32_t result_len) {
   return native_context_stack::current()->mod_exp(
      sysio::vm::span<const char>{base, base_len},
      sysio::vm::span<const char>{exp, exp_len},
      sysio::vm::span<const char>{mod, mod_len},
      sysio::vm::span<char>{result, result_len});
}

INTRINSIC_EXPORT
void blake2_f(uint32_t rounds, const char* state, uint32_t state_len, const char* msg, uint32_t msg_len, const char* t0_offset, uint32_t t0_len, const char* t1_offset, uint32_t t1_len, int32_t final, char* result, uint32_t result_len) {
   native_context_stack::current()->blake2_f(rounds,
      sysio::vm::span<const char>{state, state_len},
      sysio::vm::span<const char>{msg, msg_len},
      sysio::vm::span<const char>{t0_offset, t0_len},
      sysio::vm::span<const char>{t1_offset, t1_len},
      checked_bool(final),
      sysio::vm::span<char>{result, result_len});
}

INTRINSIC_EXPORT
void sha3(const char* data, uint32_t data_len, char* hash, uint32_t hash_len, int32_t keccak) {
   native_context_stack::current()->sha3(
      sysio::vm::span<const char>{data, data_len},
      sysio::vm::span<char>{hash, hash_len},
      checked_bool(keccak));
}

INTRINSIC_EXPORT
int32_t k1_recover(const char* dig, uint32_t dig_len, const char* sig, uint32_t sig_len, char* pub, uint32_t pub_len) {
   return native_context_stack::current()->k1_recover(
      sysio::vm::span<const char>{dig, dig_len},
      sysio::vm::span<const char>{sig, sig_len},
      sysio::vm::span<char>{pub, pub_len});
}

INTRINSIC_EXPORT
void blake2b_256(const char* data, uint32_t data_len, char* hash, uint32_t hash_len) {
   native_context_stack::current()->blake2b_256(
      sysio::vm::span<const char>{data, data_len},
      sysio::vm::span<char>{hash, hash_len});
}

// ============================================================================
// BLS primitives
// ============================================================================

INTRINSIC_EXPORT
int32_t bls_g1_add(const char* op1, uint32_t op1_len, const char* op2, uint32_t op2_len, char* result, uint32_t result_len) {
   return native_context_stack::current()->bls_g1_add(
      sysio::vm::span<const char>{op1, op1_len},
      sysio::vm::span<const char>{op2, op2_len},
      sysio::vm::span<char>{result, result_len});
}

INTRINSIC_EXPORT
int32_t bls_g2_add(const char* op1, uint32_t op1_len, const char* op2, uint32_t op2_len, char* result, uint32_t result_len) {
   return native_context_stack::current()->bls_g2_add(
      sysio::vm::span<const char>{op1, op1_len},
      sysio::vm::span<const char>{op2, op2_len},
      sysio::vm::span<char>{result, result_len});
}

INTRINSIC_EXPORT
int32_t bls_g1_weighted_sum(const char* points, uint32_t points_len, const char* scalars, uint32_t scalars_len, char* result, uint32_t result_len) {
   return native_context_stack::current()->bls_g1_weighted_sum(
      sysio::vm::span<const char>{points, points_len},
      sysio::vm::span<const char>{scalars, scalars_len},
      sysio::vm::span<char>{result, result_len});
}

INTRINSIC_EXPORT
int32_t bls_g2_weighted_sum(const char* points, uint32_t points_len, const char* scalars, uint32_t scalars_len, char* result, uint32_t result_len) {
   return native_context_stack::current()->bls_g2_weighted_sum(
      sysio::vm::span<const char>{points, points_len},
      sysio::vm::span<const char>{scalars, scalars_len},
      sysio::vm::span<char>{result, result_len});
}

INTRINSIC_EXPORT
int32_t bls_pairing(const char* g1_points, uint32_t g1_len, const char* g2_points, uint32_t g2_len, char* result, uint32_t result_len) {
   return native_context_stack::current()->bls_pairing(
      sysio::vm::span<const char>{g1_points, g1_len},
      sysio::vm::span<const char>{g2_points, g2_len},
      sysio::vm::span<char>{result, result_len});
}

INTRINSIC_EXPORT
int32_t bls_g1_map(const char* e, uint32_t e_len, char* result, uint32_t result_len) {
   return native_context_stack::current()->bls_g1_map(
      sysio::vm::span<const char>{e, e_len},
      sysio::vm::span<char>{result, result_len});
}

INTRINSIC_EXPORT
int32_t bls_g2_map(const char* e, uint32_t e_len, char* result, uint32_t result_len) {
   return native_context_stack::current()->bls_g2_map(
      sysio::vm::span<const char>{e, e_len},
      sysio::vm::span<char>{result, result_len});
}

INTRINSIC_EXPORT
void bls_fp_mod(const char* s, uint32_t s_len, char* result, uint32_t result_len) {
   native_context_stack::current()->bls_fp_mod(
      sysio::vm::span<const char>{s, s_len},
      sysio::vm::span<char>{result, result_len});
}

INTRINSIC_EXPORT
int32_t bls_fp_mul(const char* op1, uint32_t op1_len, const char* op2, uint32_t op2_len, char* result, uint32_t result_len) {
   return native_context_stack::current()->bls_fp_mul(
      sysio::vm::span<const char>{op1, op1_len},
      sysio::vm::span<const char>{op2, op2_len},
      sysio::vm::span<char>{result, result_len});
}

INTRINSIC_EXPORT
int32_t bls_fp_exp(const char* base, uint32_t base_len, const char* exp_val, uint32_t exp_len, char* result, uint32_t result_len) {
   return native_context_stack::current()->bls_fp_exp(
      sysio::vm::span<const char>{base, base_len},
      sysio::vm::span<const char>{exp_val, exp_len},
      sysio::vm::span<char>{result, result_len});
}
