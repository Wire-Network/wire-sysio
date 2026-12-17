#pragma once
//
// Consensus-critical signature registry for host intrinsics.
//
// Every `env` intrinsic is pinned below via a static_assert on decltype(&interface::fn), so an accidental change to
// a signature -- a constness flip, a parameter reordering, a span <-> value_ptr swap -- fires a build error here
// instead of silently changing what contracts link against. The softfloat _sysio_f32/f64_* helpers are not pinned:
// they are OC-internal and contracts cannot import them.
//
// When one fires:
//   1. Confirm the signature change in interface.hpp is intentional.
//   2. Update this registry to match.
//   3. After launch, a contract-visible change needs a new intrinsic behind a protocol feature.
//   4. Regenerate reference data (deep-mind log, snapshots, consensus blockchain) per CLAUDE.md.
//   5. Update the wire-cdt declarations to match.
//
// This file is intentionally redundant with interface.hpp: the redundancy is what catches silent drift.
//
// Include once per build (from libraries/chain/webassembly/runtimes/sys-vm.cpp) so the asserts compile once.

#include <sysio/chain/webassembly/interface.hpp>
#include <type_traits>

namespace sysio::chain::webassembly {

// __VA_ARGS__ captures the full member-pointer type (commas within the
// signature would otherwise split across macro args).
#define SYS_PIN_INTRINSIC( NAME, ... )                                  \
   static_assert( ::std::is_same_v<decltype(&interface::NAME),          \
                                   __VA_ARGS__>,                        \
                  #NAME " host-intrinsic signature drifted -- update "  \
                  "intrinsic_signature_registry.hpp, bump protocol "    \
                  "feature, regen reference data, sync wire-cdt" )

// =============================================================================
// Privileged
// =============================================================================
SYS_PIN_INTRINSIC( preactivate_feature,
                   void (interface::*)(span<const char>) );
SYS_PIN_INTRINSIC( set_resource_limits,
                   void (interface::*)(account_name, int64_t, int64_t, int64_t) );
SYS_PIN_INTRINSIC( get_resource_limits,
                   void (interface::*)(account_name, value_ptr<int64_t>, value_ptr<int64_t>, value_ptr<int64_t>) const );
SYS_PIN_INTRINSIC( get_wasm_parameters_packed,
                   uint32_t (interface::*)(span<char>, uint32_t) const );
SYS_PIN_INTRINSIC( set_wasm_parameters_packed,
                   void (interface::*)(span<const char>) );
SYS_PIN_INTRINSIC( set_proposed_producers,
                   void (interface::*)(span<const char>) );
SYS_PIN_INTRINSIC( set_finalizers,
                   void (interface::*)(uint64_t, span<const char>) );
SYS_PIN_INTRINSIC( get_parameters_packed,
                   uint32_t (interface::*)(span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( set_parameters_packed,
                   void (interface::*)(span<const char>) );
SYS_PIN_INTRINSIC( is_privileged,
                   bool (interface::*)(account_name) const );
SYS_PIN_INTRINSIC( set_privileged,
                   void (interface::*)(account_name, bool) );

// =============================================================================
// Producers
// =============================================================================
SYS_PIN_INTRINSIC( get_active_producers,
                   uint32_t (interface::*)(span<char>) const );

// =============================================================================
// Crypto -- hashes + signature recovery
// =============================================================================
SYS_PIN_INTRINSIC( ed25519_verify,
                   int32_t (interface::*)(span<const char>, span<const char>, span<const char>) const );
SYS_PIN_INTRINSIC( assert_recover_key,
                   void (interface::*)(span<const char>, span<const char>, span<const char>) const );
SYS_PIN_INTRINSIC( recover_key,
                   int32_t (interface::*)(span<const char>, span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( assert_sha256,
                   void (interface::*)(span<const char>, span<const char>) const );
SYS_PIN_INTRINSIC( assert_sha1,
                   void (interface::*)(span<const char>, span<const char>) const );
SYS_PIN_INTRINSIC( assert_sha512,
                   void (interface::*)(span<const char>, span<const char>) const );
SYS_PIN_INTRINSIC( assert_ripemd160,
                   void (interface::*)(span<const char>, span<const char>) const );
SYS_PIN_INTRINSIC( sha256,
                   void (interface::*)(span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( sha1,
                   void (interface::*)(span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( sha512,
                   void (interface::*)(span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( ripemd160,
                   void (interface::*)(span<const char>, span<char>) const );

// =============================================================================
// Permission + authorization
// =============================================================================
SYS_PIN_INTRINSIC( check_transaction_authorization,
                   bool (interface::*)(span<const char>, span<const char>, span<const char>) const );
SYS_PIN_INTRINSIC( check_permission_authorization,
                   bool (interface::*)(account_name, permission_name, span<const char>, span<const char>) const );
SYS_PIN_INTRINSIC( get_permission_lower_bound,
                   int32_t (interface::*)(account_name, permission_name, span<char>) );
SYS_PIN_INTRINSIC( require_auth,
                   void (interface::*)(account_name) const );
SYS_PIN_INTRINSIC( require_auth2,
                   void (interface::*)(account_name, permission_name) const );
SYS_PIN_INTRINSIC( has_auth,
                   bool (interface::*)(account_name) const );
SYS_PIN_INTRINSIC( require_recipient,
                   void (interface::*)(account_name) );
SYS_PIN_INTRINSIC( is_account,
                   bool (interface::*)(account_name) const );
SYS_PIN_INTRINSIC( get_code_hash,
                   uint32_t (interface::*)(account_name, uint32_t, span<char>) const );

// =============================================================================
// System
// =============================================================================
SYS_PIN_INTRINSIC( current_time,
                   uint64_t (interface::*)() const );
SYS_PIN_INTRINSIC( get_block_num,
                   uint32_t (interface::*)() const );
SYS_PIN_INTRINSIC( is_feature_activated,
                   bool (interface::*)(span<const char>) const );
SYS_PIN_INTRINSIC( get_sender,
                   name (interface::*)() const );
SYS_PIN_INTRINSIC( get_ram_usage,
                   int64_t (interface::*)(account_name) const );
SYS_PIN_INTRINSIC( sysio_assert_message,
                   void (interface::*)(span<const char>) const );
SYS_PIN_INTRINSIC( sysio_assert_code,
                   void (interface::*)(uint64_t) const );
SYS_PIN_INTRINSIC( sysio_exit,
                   void (interface::*)(int32_t) const );

// =============================================================================
// Action
// =============================================================================
SYS_PIN_INTRINSIC( read_action_data,
                   uint32_t (interface::*)(span<char>) const );
SYS_PIN_INTRINSIC( action_data_size,
                   uint32_t (interface::*)() const );
SYS_PIN_INTRINSIC( current_receiver,
                   name (interface::*)() const );
SYS_PIN_INTRINSIC( set_action_return_value,
                   void (interface::*)(span<const char>) );

// =============================================================================
// Console
// =============================================================================
SYS_PIN_INTRINSIC( print_fmt,
                   void (interface::*)(span<const char>, span<const char>) );

// =============================================================================
// KV database
// =============================================================================
SYS_PIN_INTRINSIC( kv_set,
                   int32_t (interface::*)(uint32_t, uint64_t, span<const char>, span<const char>, uint32_t) );
SYS_PIN_INTRINSIC( kv_erase,
                   int32_t (interface::*)(uint32_t, span<const char>) );
SYS_PIN_INTRINSIC( kv_get,
                   int32_t (interface::*)(uint32_t, uint64_t, span<const char>, uint32_t, span<char>) );
SYS_PIN_INTRINSIC( kv_idx_store,
                   int32_t (interface::*)(uint32_t, uint64_t, span<const char>, span<const char>) );
SYS_PIN_INTRINSIC( kv_idx_update,
                   int32_t (interface::*)(uint32_t, uint64_t, span<const char>, span<const char>, span<const char>) );
SYS_PIN_INTRINSIC( kv_idx_erase,
                   int32_t (interface::*)(uint32_t, span<const char>, span<const char>) );
SYS_PIN_INTRINSIC( kv_it_create,
                   int32_t (interface::*)(uint32_t, uint64_t, span<const char>, span<const char>) );
SYS_PIN_INTRINSIC( kv_it_next,
                   int32_t (interface::*)(int32_t, span<char>, span<char>, value_ptr<uint32_t>, value_ptr<uint32_t>) );
SYS_PIN_INTRINSIC( kv_it_prev,
                   int32_t (interface::*)(int32_t, span<char>, span<char>, value_ptr<uint32_t>, value_ptr<uint32_t>) );
SYS_PIN_INTRINSIC( kv_it_lower_bound,
                   int32_t (interface::*)(int32_t, span<const char>, span<char>, span<char>, value_ptr<uint32_t>,
                                          value_ptr<uint32_t>) );
SYS_PIN_INTRINSIC( kv_it_read,
                   int32_t (interface::*)(int32_t, uint32_t, span<char>, span<char>, value_ptr<uint32_t>,
                                          value_ptr<uint32_t>) );
SYS_PIN_INTRINSIC( kv_it_destroy,
                   void (interface::*)(int32_t) );
SYS_PIN_INTRINSIC( kv_idx_create,
                   int32_t (interface::*)(uint32_t, uint64_t, span<const char>, span<const char>) );
SYS_PIN_INTRINSIC( kv_idx_next,
                   int32_t (interface::*)(int32_t, span<char>, span<char>, value_ptr<uint32_t>, value_ptr<uint32_t>) );
SYS_PIN_INTRINSIC( kv_idx_prev,
                   int32_t (interface::*)(int32_t, span<char>, span<char>, value_ptr<uint32_t>, value_ptr<uint32_t>) );
SYS_PIN_INTRINSIC( kv_idx_lower_bound,
                   int32_t (interface::*)(int32_t, span<const char>, span<char>, span<char>, value_ptr<uint32_t>,
                                          value_ptr<uint32_t>) );
SYS_PIN_INTRINSIC( kv_idx_read,
                   int32_t (interface::*)(int32_t, span<char>, span<char>, value_ptr<uint32_t>, value_ptr<uint32_t>) );
SYS_PIN_INTRINSIC( kv_idx_destroy,
                   void (interface::*)(int32_t) );
SYS_PIN_INTRINSIC( kv_idx_find,
                   int32_t (interface::*)(uint32_t, uint64_t, span<const char>, span<const char>) );

// =============================================================================
// Memory (struct-by-value params; the argument unpacking is consensus-critical)
// =============================================================================
SYS_PIN_INTRINSIC( memcpy,
                   void* (interface::*)(memcpy_params) const );
SYS_PIN_INTRINSIC( memmove,
                   void* (interface::*)(memcpy_params) const );
SYS_PIN_INTRINSIC( memset,
                   void* (interface::*)(memset_params) const );

// =============================================================================
// Transaction
// =============================================================================
SYS_PIN_INTRINSIC( send_inline,
                   void (interface::*)(span<const char>) );
SYS_PIN_INTRINSIC( read_transaction,
                   uint32_t (interface::*)(span<char>) const );
SYS_PIN_INTRINSIC( get_action,
                   int32_t (interface::*)(uint32_t, span<char>) const );

// =============================================================================
// alt_bn128 / mod_exp / blake2 / sha3 / k1_recover
// =============================================================================
SYS_PIN_INTRINSIC( alt_bn128_add,
                   int32_t (interface::*)(span<const char>, span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( alt_bn128_mul,
                   int32_t (interface::*)(span<const char>, span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( alt_bn128_pair,
                   int32_t (interface::*)(span<const char>) const );
SYS_PIN_INTRINSIC( mod_exp,
                   int32_t (interface::*)(span<const char>, span<const char>, span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( blake2_f,
                   void (interface::*)(uint32_t, span<const char>, span<const char>, span<const char>,
                                       span<const char>, bool, span<char>) const );
SYS_PIN_INTRINSIC( blake2b_256,
                   void (interface::*)(span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( sha3,
                   void (interface::*)(span<const char>, span<char>, bool) const );
SYS_PIN_INTRINSIC( k1_recover,
                   int32_t (interface::*)(span<const char>, span<const char>, span<char>) const );

// =============================================================================
// BLS12-381
// =============================================================================
SYS_PIN_INTRINSIC( bls_g1_add,
                   int32_t (interface::*)(span<const char>, span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( bls_g2_add,
                   int32_t (interface::*)(span<const char>, span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( bls_g1_weighted_sum,
                   int32_t (interface::*)(span<const char>, span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( bls_g2_weighted_sum,
                   int32_t (interface::*)(span<const char>, span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( bls_pairing,
                   int32_t (interface::*)(span<const char>, span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( bls_g1_map,
                   int32_t (interface::*)(span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( bls_g2_map,
                   int32_t (interface::*)(span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( bls_fp_mod,
                   void (interface::*)(span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( bls_fp_mul,
                   int32_t (interface::*)(span<const char>, span<const char>, span<char>) const );
SYS_PIN_INTRINSIC( bls_fp_exp,
                   int32_t (interface::*)(span<const char>, span<const char>, span<char>) const );

#undef SYS_PIN_INTRINSIC

} // namespace sysio::chain::webassembly
