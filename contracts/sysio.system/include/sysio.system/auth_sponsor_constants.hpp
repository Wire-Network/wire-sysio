#pragma once

#include <algorithm>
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
/// What the chain bills an action link: `billable_size_v<permission_link_object>`.
inline constexpr uint32_t link_ram = 144;
/// The most sponsored for one permission: one with a single key.
inline constexpr uint32_t max_permission_gift = permission_base_ram + key_entry_ram;
/// What the chain bills a KV row on top of its key and value: `config::kv_row_overhead_ram_bytes`.
inline constexpr uint32_t kv_row_overhead_ram = 112;

/// Sponsored permissions per account until governance sets otherwise.
inline constexpr uint32_t default_max_permissions = 10;
/// Sponsored action links per account until governance sets otherwise.
inline constexpr uint32_t default_max_links = 10;

inline constexpr auto action_setauthspon = "setauthspon";
inline constexpr auto table_config       = "authsponcfg";
inline constexpr auto table_state        = "authsponst";
inline constexpr auto table_accounts     = "authspons";

/**
 * RAM sponsored for a permission whose authority has `key_count` keys and `account_count` accounts: what the chain
 * bills for it without the bytes keys hold outside their element, up to one key's worth. Never more than the chain
 * bills, whatever the key types.
 */
constexpr uint32_t permission_gift(uint64_t key_count, uint64_t account_count) {
   // validate() caps an authority at 2^16 entries, far inside uint64 for these products.
   const uint64_t fixed_ram = permission_base_ram + key_count * key_entry_ram + account_count * account_entry_ram;
   return static_cast<uint32_t>(std::min<uint64_t>(fixed_ram, max_permission_gift));
}

} // namespace sysiosystem::auth_sponsor
