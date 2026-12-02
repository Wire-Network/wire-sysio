#pragma once

#include <sysio.system/auth_sponsor_constants.hpp>

#include <sysio/kv_global.hpp>
#include <sysio/kv_table.hpp>
#include <sysio/name.hpp>

#include <optional>
#include <vector>

/// RAM sponsorship of permissions and action links. The chain bills a permission or link to its account. The
/// `updateauth`, `deleteauth`, `linkauth` and `unlinkauth` handlers of sysio.system run after the chain's, and move
/// the same bytes between sysio's RAM quota and the account, so the first few of each cost the account nothing.
///
/// Rules:
/// - A permission is sponsored with `auth_sponsor::permission_gift` bytes, a link with `auth_sponsor::link_ram`, up to
///   the configured count of each per account. Owner and active are never sponsored.
/// - The hook cannot tell a new permission or link from a change to one the account paid for. Either way the chain
///   now bills at least the gift for it, so the first touch under the cap sponsors it.
/// - Sponsorship is skipped rather than failed: past the cap, when sysio lacks the free RAM at the time or the ceiling
///   is reached, for sysio and accounts under its prefix, privileged accounts and accounts with unlimited RAM. The
///   account then pays, as without sponsorship. A transaction that later uses up sysio's free RAM fails at its end,
///   as any transaction billing sysio does.
/// - Removing a sponsored permission or link, or shrinking a sponsored authority, returns exactly the bytes recorded
///   for it. The chain frees at least that much in the same action, so this never needs RAM the account lacks.
/// - Exception: once the account or sysio has unlimited RAM (governance `setalimits` with -1), removal moves nothing
///   and clears the record, writing the sponsored bytes off sysio's pool.
namespace sysiosystem {

   using sysio::name;

   /// Governance settings for sponsorship, set with `setauthspon`.
   struct [[sysio::table("authsponcfg"), sysio::contract("sysio.system")]] auth_sponsor_config {
      uint32_t                max_permissions = auth_sponsor::default_max_permissions; ///< sponsored per account
      uint32_t                max_links       = auth_sponsor::default_max_links;       ///< sponsored per account
      std::optional<uint64_t> max_total_bytes; ///< ceiling on bytes moved to accounts (not sysio's rows); none if unset

      SYSLIB_SERIALIZE(auth_sponsor_config, (max_permissions)(max_links)(max_total_bytes))
   };

   using auth_sponsor_config_global = sysio::kv::global<"authsponcfg"_n, auth_sponsor_config>;

   /// Totals across all accounts.
   struct [[sysio::table("authsponst"), sysio::contract("sysio.system")]] auth_sponsor_state {
      uint64_t total_bytes = 0; ///< bytes moved to accounts and not yet returned

      SYSLIB_SERIALIZE(auth_sponsor_state, (total_bytes))
   };

   using auth_sponsor_state_global = sysio::kv::global<"authsponst"_n, auth_sponsor_state>;

   /// A sponsored permission and the bytes moved to the account for it.
   struct sponsored_permission {
      name     permission;
      uint32_t bytes = 0;

      SYSLIB_SERIALIZE(sponsored_permission, (permission)(bytes))
   };

   /// A sponsored action link, keyed like the chain's link; always `auth_sponsor::link_ram` bytes.
   struct sponsored_link {
      name code;
      name type; ///< empty for a link covering every action of `code`

      SYSLIB_SERIALIZE(sponsored_link, (code)(type))
   };

   /// Key of `authspons`: the sponsored account.
   struct authspons_key {
      uint64_t account;
      SYSLIB_SERIALIZE(authspons_key, (account))
   };

   /// What is sponsored for one account. Billed to sysio; erased once empty.
   struct [[sysio::table("authspons"), sysio::contract("sysio.system")]] auth_sponsorship {
      name                              account;
      std::vector<sponsored_permission> permissions;
      std::vector<sponsored_link>       links;

      SYSLIB_SERIALIZE(auth_sponsorship, (account)(permissions)(links))
   };

   using auth_sponsorship_table = sysio::kv::table<"authspons"_n, authspons_key, auth_sponsorship>;

   /**
    * Sponsor `account`'s `permission` after the chain created or changed it, or settle a sponsored one to its new
    * size. Skips, rather than fails, whatever it cannot sponsor.
    *
    * @param self       the sysio.system account
    * @param account    the permission's account
    * @param permission the permission the chain just wrote
    * @param gift       `auth_sponsor::permission_gift` for its new authority
    */
   void sponsor_permission(name self, name account, name permission, uint32_t gift);

   /// Return what was sponsored for `account`'s `permission` after the chain deleted it.
   void reclaim_permission(name self, name account, name permission);

   /// Sponsor `account`'s link for `code::type` after the chain created or changed it. Skips, rather than fails,
   /// whatever it cannot sponsor.
   void sponsor_link(name self, name account, name code, name type);

   /// Return what was sponsored for `account`'s link for `code::type` after the chain removed it.
   void reclaim_link(name self, name account, name code, name type);

} // namespace sysiosystem
