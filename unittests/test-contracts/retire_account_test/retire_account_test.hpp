#pragma once
#include <sysio/sysio.hpp>
#include <vector>

/// Drives the privileged retire_account host function from real WASM actions.
class [[sysio::contract]] retire_account_test : public sysio::contract {
public:
   /// A row billed to a chosen payer, so an account can pay for rows in this contract.
   struct [[sysio::table]] row {
      uint64_t id;

      uint64_t primary_key() const { return id; }
   };
   using rows_table = sysio::multi_index<"rows"_n, row>;

   using sysio::contract::contract;

   /// Retire one account and return the bytes still billed to it.
   [[sysio::action]] int64_t retire(sysio::name account, sysio::name payer);
   /// Retire each account in turn and return the bytes still billed to all of them.
   [[sysio::action]] int64_t retiremany(const std::vector<sysio::name>& accounts, sysio::name payer);
   /// Retire an account, then set its resource limits.
   [[sysio::action]] void retthenlim(sysio::name account, sysio::name payer);
   /// Zero an account's resource limits, then retire it, and return the bytes still billed to it.
   [[sysio::action]] int64_t limthenret(sysio::name account, sysio::name payer);
   /// Set an account's resource limits.
   [[sysio::action]] void setlimits(sysio::name account, int64_t ram_bytes, int64_t net_weight, int64_t cpu_weight);
   /// Check an account's RAM usage and resource limits as a contract reads them.
   [[sysio::action]] void checkres(sysio::name account, int64_t ram_usage, int64_t ram_bytes, int64_t net_weight,
                                   int64_t cpu_weight);
   /// Retire the account this contract runs on.
   [[sysio::action]] void retireself(sysio::name payer);
   /// Store a row in this contract's table, billed to `payer`.
   [[sysio::action]] void store(uint64_t id, sysio::name payer);
   /// Erase a row from this contract's table, refunding its payer.
   [[sysio::action]] void erase(uint64_t id);
   /// Set an empty ABI on `account` through an inline setabi sent with the account's authority.
   [[sysio::action]] void setabiof(sysio::name account);
   /// Notify `account` of this action.
   [[sysio::action]] void ping(sysio::name account);
   /// Retire the contract whose ping notified this one, which is the current action's account.
   [[sysio::on_notify("*::ping")]] void onping(sysio::name account);
};
