#pragma once

#include <sysio.system/auth_sponsor_constants.hpp>

#include <sysio/kv_global.hpp>
#include <sysio/kv_table.hpp>
#include <sysio/name.hpp>

#include <vector>

/// RAM sponsorship of permissions and action links. The chain bills a permission or link to its account. The
/// `updateauth`, `deleteauth`, `linkauth` and `unlinkauth` handlers of sysio.system run after the chain's, and move
/// the same bytes between sysio's RAM quota and the account, so they cost the account nothing up to a per-account
/// byte allowance.
///
/// Rules:
/// - A permission is sponsored with what the chain bills for its authority, measured from the `updateauth` data and
///   counting the bytes WebAuthn and BLS keys hold outside their element. Each update moves the difference from what
///   is recorded for it: a larger bill is gifted, a smaller one gives back what it frees.
/// - Owner and active are sponsored only past `creation_baseline_ram`, the one-key authority every account is created
///   with, so replacing that key gifts nothing.
/// - A link is sponsored with `auth_sponsor::link_ram`.
/// - Everything sponsored for an account shares `max_account_bytes`. A permission that would cross it is sponsored up
///   to what remains and the account pays the rest; a link is sponsored only if all of it fits.
/// - The hook cannot tell a new permission or link from a change to one the account paid for. Either way the chain
///   now bills at least what is recorded, so the first touch with room in the allowance sponsors it.
/// - Sponsorship is skipped rather than failed: when sysio lacks the free RAM at the time, for sysio and accounts
///   under its prefix, privileged accounts and accounts with unlimited RAM. The account then pays, as without
///   sponsorship. A transaction that later uses up sysio's free RAM fails at its end,
///   as any transaction billing sysio does.
/// - Removing a sponsored permission or link, or shrinking a sponsored authority, returns at most what the chain frees
///   in the same action, so this never needs RAM the account lacks. A lowered allowance takes nothing back.
/// - Exception: once the account or sysio has unlimited RAM (governance `setalimits` with -1), removal moves nothing
///   and clears the record, writing the sponsored bytes off sysio's pool.
namespace sysiosystem {

   using sysio::name;

   /// Governance settings for sponsorship, set with `setauthspon`.
   struct [[sysio::table("authsponcfg"), sysio::contract("sysio.system")]] auth_sponsor_config {
      uint32_t max_account_bytes = auth_sponsor::default_max_account_bytes; ///< ceiling per account

      SYSLIB_SERIALIZE(auth_sponsor_config, (max_account_bytes))
   };

   using auth_sponsor_config_global = sysio::kv::global<"authsponcfg"_n, auth_sponsor_config>;

   /// Totals across all accounts, kept as a record of how much of sysio's pool sponsorship holds.
   struct [[sysio::table("authsponst"), sysio::contract("sysio.system")]] auth_sponsor_state {
      uint64_t total_bytes = 0; ///< bytes moved to accounts and not yet returned

      SYSLIB_SERIALIZE(auth_sponsor_state, (total_bytes))
   };

   using auth_sponsor_state_global = sysio::kv::global<"authsponst"_n, auth_sponsor_state>;

   /// A sponsored permission and the bytes moved to the account for it; for owner and active, only those past
   /// `auth_sponsor::creation_baseline_ram`.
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

   struct authority; // native.hpp

   /**
    * Settle the sponsorship of `account`'s `permission` after the chain wrote it with `auth`: gift what the chain now
    * bills for it beyond what is recorded, up to the account's allowance, or take back what a smaller bill frees.
    * Skips, rather than fails, whatever it cannot sponsor.
    *
    * @param self       the sysio.system account
    * @param account    the permission's account
    * @param permission the permission the chain just wrote
    * @param auth       its new authority
    */
   void sponsor_permission(name self, name account, name permission, const authority& auth);

   /// Return what was sponsored for `account`'s `permission` after the chain deleted it.
   void reclaim_permission(name self, name account, name permission);

   /// Sponsor `account`'s link for `code::type` after the chain created or changed it. Skips, rather than fails,
   /// whatever it cannot sponsor.
   void sponsor_link(name self, name account, name code, name type);

   /// Return what was sponsored for `account`'s link for `code::type` after the chain removed it.
   void reclaim_link(name self, name account, name code, name type);

} // namespace sysiosystem
