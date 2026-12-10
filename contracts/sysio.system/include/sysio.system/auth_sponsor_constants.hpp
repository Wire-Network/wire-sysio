#pragma once

#include <cstdint>

/// Constants for sysio's RAM sponsorship of permissions and action links, shared by the sysio.system contract and the
/// host tests that check them against the chain's billing. Include only headers that both CDT and the host build
/// provide.
namespace sysiosystem::auth_sponsor {

/// What the chain bills a permission before its keys and accounts: `billable_size_v<permission_object>`.
inline constexpr uint32_t permission_base_ram = 224;
/// What the chain bills per key in an authority, not counting a key's bytes outside its element (WebAuthn, BLS):
/// `billable_size_v<key_weight>`.
inline constexpr uint32_t key_entry_ram = 64;
/// What the chain bills per account in an authority: `billable_size_v<permission_level_weight>`.
inline constexpr uint32_t account_entry_ram = 32;
/// What the chain bills on top of the payload of a key it holds outside its element: the header of the chainbase
/// string holding it, `shared_string_header_billable_size`.
inline constexpr uint32_t shared_string_header_ram = 8;
/// What the chain bills an action link: `billable_size_v<permission_link_object>`.
inline constexpr uint32_t link_ram = 144;
/// What the chain bills a KV row on top of its key and value: `config::kv_row_overhead_ram_bytes`.
inline constexpr uint32_t kv_row_overhead_ram = 112;

/// What owner and active each hold from account creation: a one-key authority, as `sysio.roa` creates them. Only
/// their growth past it is sponsored.
inline constexpr uint32_t creation_baseline_ram = permission_base_ram + key_entry_ram;

/// Bytes sponsored per account until governance sets otherwise: room for ten one-key permissions and ten links.
inline constexpr uint32_t default_max_account_bytes = 10 * (creation_baseline_ram + link_ram);

inline constexpr auto action_setauthspon = "setauthspon";
inline constexpr auto table_config       = "authsponcfg";
inline constexpr auto table_state        = "authsponst";
inline constexpr auto table_accounts     = "authspons";

/// What the chain bills, beyond its element, for a key whose `payload_bytes` it holds in a chainbase string
/// (WebAuthn, BLS): `heap_size`. Keys stored inside their element (K1, R1, EM, Ed25519) add nothing.
constexpr uint64_t heap_key_ram(uint64_t payload_bytes) { return shared_string_header_ram + payload_bytes; }

/**
 * What the chain bills a permission (`billable_ram_size`) whose authority has `key_count` keys and `account_count`
 * accounts, with `key_heap_bytes` the sum of `heap_key_ram` over its keys held outside their element.
 */
constexpr uint64_t permission_ram(uint64_t key_count, uint64_t key_heap_bytes, uint64_t account_count) {
   // validate() caps an authority at 2^16 entries, far inside uint64 for these products.
   return permission_base_ram + key_count * key_entry_ram + key_heap_bytes + account_count * account_entry_ram;
}

} // namespace sysiosystem::auth_sponsor
