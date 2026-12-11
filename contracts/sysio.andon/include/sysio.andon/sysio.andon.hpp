#pragma once
/**
 * @file sysio.andon.hpp
 * @brief Depot emergency stops, authorized through native account permissions.
 *
 * Two independent cords live here, and pulling one changes nothing on the other:
 *
 * - The custody cord (`cord`, `pull` / `clear`). Readers gate custody exits; intake and OPP consensus
 *   continue. Privileged sysio.synd pulls it automatically on a custody shortfall with sysio.andon@active
 *   authorization.
 * - The account-creation cord (`acctcord`, `pullacct` / `clearacct`). While it is pulled, sysio.roa refuses
 *   `newuser`, the account-creation path a tier-1 node owner's key reaches. Privileged sysio.roa pulls it
 *   automatically when the `newuser` rate reaches its configured threshold, with sysio.andon@active
 *   authorization.
 *
 * Bootstrap links `pull` and `pullacct` to the sysio.andon@pull permission and `clear` and `clearacct` to
 * sysio.andon@clear, whose authorities delegate to governance and the panic account, so one permission model
 * pulls and clears both cords.
 */
#include <sysio/sysio.hpp>
#include <sysio/kv_global.hpp>
#include <sysio/time.hpp>
#include <algorithm>
#include <array>
#include <string>

namespace sysio {
   class [[sysio::contract("sysio.andon")]] andon : public contract {
   public:
      using contract::contract;
      /// Deployment account shared by every freeze reader.
      static constexpr name ANDON_ACCOUNT = "sysio.andon"_n;
      /// Governance pays for this privileged contract's singletons.
      static constexpr name SYSTEM_ACCOUNT = "sysio"_n;
      /// Custody destinations remain available for deposits during a freeze.
      static constexpr std::array<name, 3> CUSTODY_ACCOUNTS{"sysio.bond"_n, "sysio.synd"_n, "sysio.opreg"_n};
      /// Maximum stored reason/note length in bytes.
      static constexpr uint32_t MAX_TEXT_BYTES = 256;
      /// Whether an account may receive a custody deposit while frozen.
      static constexpr bool is_custody(name account) {
         return std::find(CUSTODY_ACCOUNTS.begin(), CUSTODY_ACCOUNTS.end(), account) != CUSTODY_ACCOUNTS.end();
      }
      /// Pull the custody cord; repeated pulls preserve the first reason and timestamp. Auth=get_self().
      [[sysio::action]] void pull(std::string reason);
      /// Clear the custody cord; repeated clears are no-ops. Auth=get_self().
      [[sysio::action]] void clear(std::string note);
      /// Pull the account-creation cord; repeated pulls preserve the first reason and timestamp. Auth=get_self().
      [[sysio::action]] void pullacct(std::string reason);
      /// Clear the account-creation cord; repeated clears are no-ops. Auth=get_self().
      [[sysio::action]] void clearacct(std::string note);
      /// Shared layout: redeploy Andon and its readers together on a fresh deployment.
      struct [[sysio::table("cord")]] cord_state {
         bool pulled = false;       ///< Whether the cord is pulled.
         time_point when{};         ///< Time of the last state transition.
         std::string reason;        ///< Reason or recovery note of that transition.
         SYSLIB_SERIALIZE(cord_state, (pulled)(when)(reason))
      };
      /// The account-creation cord: the custody cord's fields, plus a count of its clears.
      struct [[sysio::table("acctcord")]] account_cord_state : cord_state {
         /// Clears so far. Identifies each clear, where `when` cannot tell apart two in one block; sysio.roa
         /// restarts its account-creation window once per clear by it.
         uint64_t clears = 0;
         SYSLIB_SERIALIZE_DERIVED(account_cord_state, cord_state, (clears))
      };
      /// Depot custody emergency-stop singleton.
      using cord_t = kv::global<"cord"_n, cord_state>;
      /// Depot account-creation emergency-stop singleton.
      using account_cord_t = kv::global<"acctcord"_n, account_cord_state>;
      /// An absent row reads as clear.
      static cord_state cord_of(name account) { return cord_t(account).get_or_default(cord_state{}); }
      /// The common freeze check used by custody readers.
      static bool pulled(name account) { return cord_of(account).pulled; }
      /// Refusal returned by signed actions that would move funds out of custody.
      static constexpr const char* FROZEN_MESSAGE = "the andon cord is pulled: funds cannot leave custody";
      /// Refuse a custody exit while the cord is pulled.
      static void check_clear(name account) { check(!pulled(account), FROZEN_MESSAGE); }
      /// The account-creation cord; an absent row reads as clear.
      static account_cord_state account_cord_of(name account) {
         return account_cord_t(account).get_or_default(account_cord_state{});
      }
      /// Whether account creation is frozen.
      static bool account_creation_pulled(name account) { return account_cord_of(account).pulled; }
      /// Refusal returned by account creation while the account-creation cord is pulled.
      static constexpr const char* ACCOUNT_CREATION_FROZEN_MESSAGE =
         "the account-creation andon cord is pulled: account creation is frozen";
      /// Refuse account creation while the account-creation cord is pulled.
      static void check_account_creation_clear(name account) {
         check(!account_creation_pulled(account), ACCOUNT_CREATION_FROZEN_MESSAGE);
      }

   private:
      /**
       * Move the singleton `Cord` to `pulled`, recording `text` (truncated to MAX_TEXT_BYTES) and the time, and
       * counting the clear on the account-creation cord. A call that would not change `pulled` prints
       * `unchanged_note` and leaves the row untouched, so the first reason and timestamp of a transition survive
       * repeats.
       */
      template <typename Cord>
      void transition(bool pulled, std::string text, const char* unchanged_note);
   };
} // namespace sysio
