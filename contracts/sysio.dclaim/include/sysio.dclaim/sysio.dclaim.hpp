#pragma once

#include <sysio/sysio.hpp>
#include <sysio/kv_global.hpp>
#include <sysio/kv_table.hpp>
#include <sysio/asset.hpp>
#include <sysio/crypto.hpp>
#include <sysio/opp/types/types.pb.hpp>
#include <sysio.opp.common/opp_table_types.hpp>
#include <sysio.opp.common/wire_asset.hpp>

#include <cstring>
#include <cstdint>
#include <string>
#include <vector>

namespace sysio {

   /**
    * @brief sysio.dclaim — depot-side WIRE distribution and claim ledger.
    *
    * Holds funded pre-launch WIRE distribution credits and preserves existing claims.
    * External staking rewards no longer create credits or draw from T5.
    *
    * Ledgers:
    * - `pclaims` — per-Wire-account WIRE owed. `claim` drains a row via
    *   inline transfer.
    * - `unmapped` — per-(chain, native_pubkey) WIRE owed for stakers /
    *   purchasers without a Wire account yet. Completing AuthX linking
    *   inline-calls `linkswept`, which moves the credit into `pclaims`.
    *
    * Credited and imported balances never expire, including balances waiting
    * for AuthX linking. They remain owed until claimed; there is no expiry
    * cleanup or forfeiture to the capital fund. Unclaimed rows retain RAM
    * indefinitely under this policy.
    *
    * No cooldown/withdrawal machinery for v1 (no withdrawal flow in this
    * wave). When withdrawals come online post-launch, the cooldown-queue +
    * maturation-flush pattern can be added back — see opreg's
    * `withdraw_queue` for reference.
    */
   class [[sysio::contract("sysio.dclaim")]] dclaim : public contract {
   public:
      using contract::contract;

      // Well-known accounts.
      static constexpr name AUTHEX_ACCOUNT = "sysio.authex"_n;
      static constexpr name TOKEN_ACCOUNT  = "sysio.token"_n;

      /// WIRE token symbol with the system-wide nine-decimal precision.
      static constexpr symbol WIRE_SYM = opp::wire::asset_symbol;

      // -----------------------------------------------------------------------
      //  Actions
      // -----------------------------------------------------------------------

      /// Initialize the bootstrap import config singleton (idempotent).
      [[sysio::action]]
      void setconfig();

      /// User-callable: drain the caller's `pclaims` row via an inline
      /// transfer of WIRE from `sysio.dclaim` to `wire_account`. Erases the row.
      /// Reverts if no row exists or the balance is zero.
      [[sysio::action]]
      void claim(name wire_account);

      /// Internal: sweep an `unmapped` entry into `pclaims` when
      /// the staker / purchaser completes AuthX linking. Called inline by
      /// `sysio.authex` after a successful link. The parked balance joins the
      /// account's pending balance regardless of age. No-op if nothing matches.
      /// Auth=sysio.authex.
      [[sysio::action]]
      void linkswept(name wire_account,
                     opp::types::ChainKind chain,
                     std::vector<char> native_pubkey);

      /// One row of an import batch: a pre-launch holder's WIRE credit on
      /// `chain`. `native_address` is the raw on-chain key (20 B for ETH,
      /// 32 B for Solana). `wire_atomic` is denominated in WIRE's 9-decimal
      /// atomic units; the off-chain converter floors the source pretoken
      /// value at the 1e9 boundary (sub-atomic dust dropped — total dust
      /// pool bounded at < num_users * 1 atomic WIRE).
      struct import_credit {
         std::vector<char> native_address;
         int64_t           wire_atomic = 0;

         SYSLIB_SERIALIZE(import_credit, (native_address)(wire_atomic))
      };

      /// Bootstrap import, authorized by the contract itself: batched credit of
      /// pre-launch holders. If AuthX resolves an EVM address to an existing
      /// WIRE funding account, credit that account's `pclaims` row. Otherwise,
      /// credit the `unmapped` row for `(chain, native_address)`. Same
      /// `native_address` across batches sums into the existing row. Aborts once
      /// `cap_config::imported_complete` is true (set by `importdone`).
      [[sysio::action]]
      void importseed(opp::types::ChainKind chain, std::vector<import_credit> credits);

      /// Finalize the bootstrap import. Flips `imported_complete` to true;
      /// subsequent `importseed` calls revert.
      [[sysio::action]]
      void importdone();

      // -----------------------------------------------------------------------
      //  Tables
      // -----------------------------------------------------------------------

      /// Pending-claims: per-Wire-account WIRE owed.
      struct pclaim_key {
         uint64_t wire_account;
         uint64_t primary_key() const { return wire_account; }
         SYSLIB_SERIALIZE(pclaim_key, (wire_account))
      };

      struct [[sysio::table("pclaims")]] pending_claim {
         name     wire_account;
         asset    balance        = asset{0, WIRE_SYM};

         uint64_t primary_key() const { return wire_account.value; }

         SYSLIB_SERIALIZE(pending_claim, (wire_account)(balance))
      };

      using pclaims_t = sysio::kv::table<"pclaims"_n, pclaim_key, pending_claim>;

      /// Unmapped-tokens: per-(chain, native_pubkey) WIRE owed for stakers /
      /// purchasers who don't have a Wire account yet.
      struct unmapped_key {
         uint64_t id;
         uint64_t primary_key() const { return id; }
         SYSLIB_SERIALIZE(unmapped_key, (id))
      };

      struct [[sysio::table("unmapped")]] unmapped_token {
         uint64_t                  id              = 0;
         opp::types::ChainKind     chain_kind      = opp::types::ChainKind::CHAIN_KIND_UNKNOWN;
         std::vector<char>         native_pubkey;
         asset                     balance         = asset{0, WIRE_SYM};

         uint64_t primary_key() const { return id; }

         uint128_t by_chain_addr() const {
            return chain_addr_key(chain_kind, native_pubkey);
         }

         SYSLIB_SERIALIZE(unmapped_token, (id)(chain_kind)(native_pubkey)(balance))
      };

      using unmapped_t = sysio::kv::table<"unmapped"_n, unmapped_key, unmapped_token,
         sysio::kv::index<"bychainad"_n,
            sysio::const_mem_fun<unmapped_token, uint128_t, &unmapped_token::by_chain_addr>>
      >;

      /// Bootstrap import config singleton.
      struct [[sysio::table("capcfg")]] cap_config {
         /// One-way flag protecting the bootstrap `importseed` action.
         bool     imported_complete = false;
         SYSLIB_SERIALIZE(cap_config, (imported_complete))
      };

      using capcfg_t = sysio::kv::global<"capcfg"_n, cap_config>;

      /// Monotonic id counters.
      struct [[sysio::table("capcounters")]] cap_counters {
         uint64_t next_unmapped_id = 1;

         SYSLIB_SERIALIZE(cap_counters, (next_unmapped_id))
      };

      using capcounters_t = sysio::kv::global<"capcounters"_n, cap_counters>;

      // -----------------------------------------------------------------------
      //  Shared key derivation
      //
      //  uint128 secondary keys only NARROW a scan; the full identity is
      //  re-checked by an exact predicate (see scan_find in the .cpp), so an
      //  address-prefix collision is resolved deterministically rather than
      //  risking a hash collision on a 64-bit primary key.
      // -----------------------------------------------------------------------

      /// (chain, native address) -> uint128 narrowing key. High 64 bits =
      /// chain; low 64 = first 8 bytes of the address.
      static uint128_t chain_addr_key(opp::types::ChainKind chain,
                                      const std::vector<char>& addr) {
         if (addr.empty()) return 0;
         uint64_t prefix = 0;
         const size_t n = addr.size() < sizeof(uint64_t) ? addr.size() : sizeof(uint64_t);
         std::memcpy(&prefix, addr.data(), n);
         return (static_cast<uint128_t>(chain) << 64) | prefix;
      }

   private:
      using ChainKind   = opp::types::ChainKind;
      using TokenKind   = opp::types::TokenKind;
   };

} // namespace sysio
