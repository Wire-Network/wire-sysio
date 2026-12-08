#pragma once
#include <sysio/sysio.hpp>
#include <vector>

/// Sends the native `sysio::retireacct` action from a privileged contract, and bills and reads accounts around it.
class [[sysio::contract]] retire_account_test : public sysio::contract {
public:
   /// A row billed to a chosen payer, so an account can pay for rows in this contract.
   struct [[sysio::table]] row {
      uint64_t id;

      uint64_t primary_key() const { return id; }
   };
   using rows_table = sysio::multi_index<"rows"_n, row>;

   using sysio::contract::contract;

   /// Retire one account through an inline `sysio::retireacct`.
   [[sysio::action]] void retire(sysio::name account);
   /// Retire each account in turn, one inline `sysio::retireacct` per account.
   [[sysio::action]] void retiremany(const std::vector<sysio::name>& accounts);
   /// Queue the retirement of an account, then an action the account authorizes.
   [[sysio::action]] void retirethen(sysio::name account);
   /// Create `account` through an inline `sysio::newaccount` whose `owner` and `active` are this contract's `active`.
   [[sysio::action]] void mkaccount(sysio::name account);
   /// Set an account's resource limits.
   [[sysio::action]] void setlimits(sysio::name account, int64_t ram_bytes, int64_t net_weight, int64_t cpu_weight);
   /// Check an account's RAM usage and resource limits as a contract reads them.
   [[sysio::action]] void checkres(sysio::name account, int64_t ram_usage, int64_t ram_bytes, int64_t net_weight,
                                   int64_t cpu_weight);
   /// Store a row in this contract's table, billed to `payer`.
   [[sysio::action]] void store(uint64_t id, sysio::name payer);
   /// Erase a row from this contract's table, refunding its payer.
   [[sysio::action]] void erase(uint64_t id);
   /// Set an empty ABI on `account` through an inline setabi sent with the account's authority.
   [[sysio::action]] void setabiof(sysio::name account);
   /// Notify `account` of this action.
   [[sysio::action]] void ping(sysio::name account);
};
