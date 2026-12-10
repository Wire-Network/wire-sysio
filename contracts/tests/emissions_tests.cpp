// contracts/tests/emissions_tests.cpp
//
// Focus: emissions logic in sysio.system:
//  - setinittime singleton initialization and immutability
//  - addnodeowner authorization + input validation + row creation per tier
//  - viewnodedist functional behavior (claimable/can_claim) across time states
//  - claimnodedis authorization + gating rules + claimed accounting updates + inline token transfer
//  - sysio.roa::forcereg wiring: inline addnodeowner occurs (guarded on emitcfg.exists())
//  - payepoch (driven by sysio.epoch::advance gate): opreg status filter, batch-op rotation group
//                  pay, slashed/terminated share rollback to treasury, treasury balance/floor
//                  enforcement via the gate's block path (recorded depot-locally in
//                  sysio.epoch::blocklog; the gate broadcasts nothing cross-chain)
//
// This fixture deploys the real sysio.opreg and sysio.epoch contracts (not a mock) so that
// emissions's cross-contract reads (operators_t, epochstate_t) exercise the same code paths
// that production will use. Helpers:
//   - register_operator(acct, type, bootstrapped=true) -> marks as OPERATOR_STATUS_ACTIVE
//   - slash_operator(acct)                            -> marks as OPERATOR_STATUS_SLASHED
//   - init_epoch_state() + advance_epoch_state()      -> starts the network, then ticks the economic clock
//   - setup_producers(N) registers each producer as an ACTIVE opreg operator before calling
//     regproducer, matching the contract's collateral-admission gate.

#include "contracts.hpp"

// fp_math.hpp is dependency-free __int128 fixed-point math; reused here so
// test expectations match the contract's per-epoch derivations bit-for-bit.
#include <sysio.system/fp_math.hpp>
#include <sysio.system/producer_rank_constants.hpp>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <map>

#include <sysio/testing/tester.hpp>
#include <sysio/chain/abi_serializer.hpp>
#include <sysio/opp/opp.hpp>

#include "sysio.system_tester.hpp"
#include <sysio/testing/bls_utils.hpp>

#include "finalizer_test_keys.hpp"
#include "contract_test_support.hpp"

#include <fc/variant_object.hpp>
#include <fc/io/raw.hpp>
#include <fc/reflect/reflect.hpp>
#include <fc/slug_name.hpp>
#include <fc/io/json.hpp>

using namespace sysio::testing;
using namespace sysio;
using namespace sysio::chain;
using namespace sysio::opp::types;
using namespace fc;
using namespace std;

using mvo = fc::mutable_variant_object;

// sysio.roa is the authority expected by sysio.system::addnodeowner (require_auth("sysio.roa"_n))
static constexpr account_name ROA   = "sysio.roa"_n;
static constexpr account_name OPREG = "sysio.opreg"_n;
static constexpr account_name EPOCH = "sysio.epoch"_n;
static constexpr account_name CHALG = "sysio.chalg"_n;
static constexpr account_name MSGCH = "sysio.msgch"_n;

/// sysio.opreg actions the producer collateral and held-pay tests push.
namespace opreg_action {
constexpr auto regoperator = "regoperator"_n;
constexpr auto deposit     = "deposit"_n;
constexpr auto withdraw    = "withdraw"_n;
constexpr auto cancelwtdw  = "cancelwtdw"_n;
constexpr auto claimremit  = "claimremit"_n;
} // namespace opreg_action

/// sysio.opreg tables the held-pay tests read, with the ABI type of a decoded row.
namespace opreg_table {
constexpr auto opcounters       = "opcounters"_n;
constexpr char opcounters_row[] = "op_counters";
constexpr auto wtdwqueue        = "wtdwqueue"_n;
} // namespace opreg_table

/// sysio.opreg action and row fields the producer collateral and held-pay tests use.
namespace opreg_field {
constexpr char account[]          = "account";
constexpr char type[]             = "type";
constexpr char is_bootstrapped[]  = "is_bootstrapped";
constexpr char token_code[]       = "token_code";
constexpr char amount[]           = "amount";
constexpr char request_id[]       = "request_id";
constexpr char status[]           = "status";
constexpr char next_withdraw_id[] = "next_withdraw_id";
} // namespace opreg_field

/// sysio.system `epochlog` field the held-pay payout check reads.
namespace epochlog_field {
constexpr char compute_amount[] = "compute_amount";
} // namespace epochlog_field

// Keep these in sync with contracts/sysio.system/src/emissions.cpp
static constexpr uint32_t SECONDS_PER_MONTH = 30u * 24u * 60u * 60u;
static constexpr uint32_t T1_DURATION       = 12u * SECONDS_PER_MONTH;
static constexpr uint32_t T2_DURATION       = 24u * SECONDS_PER_MONTH;
static constexpr uint32_t T3_DURATION       = 36u * SECONDS_PER_MONTH;

// MIN_CLAIMABLE in emissions.cpp: asset(10000000000, WIRE_SYMBOL)
static constexpr int64_t MIN_CLAIMABLE_AMOUNT = 10'000'000'000;

// In unit tests we use sysio::chain::* types; chain::symbol is not constexpr.
static const symbol WIRE_SYMBOL = symbol(9, "WIRE");

// Node Owner total_claimable amounts (in WIRE subunits)
static const asset T1_ALLOCATION(7500000000000000, WIRE_SYMBOL);
static const asset T2_ALLOCATION(1000000000000000, WIRE_SYMBOL);
static const asset T3_ALLOCATION(100000000000000,   WIRE_SYMBOL);

static constexpr account_name TOKEN = "sysio.token"_n;
static constexpr uint8_t      NETWORK_GEN = 0;

// Keep as a string because sysio.token table helpers in tests use symbol::from_string("p,SYM")
static const std::string WIRE_SYM_STR = "9,WIRE";

// Fund sysio heavily so claims never fail due to insufficient token balance.
static const asset WIRE_MAX_SUPPLY = asset::from_string("1000000000.000000000 WIRE");
static const asset WIRE_ISSUE_TO_SYSIO = asset::from_string("1000000000.000000000 WIRE");

// Mirror the on-chain return struct layout for viewnodedist.
// sysio.system::viewnodedist returns a packed node_claim_result.
struct node_claim_result {
   asset total_allocation;
   asset claimed;
   asset claimable;
   bool  can_claim;
};
FC_REFLECT( node_claim_result, (total_allocation)(claimed)(claimable)(can_claim) )

// T5 return struct mirror. last_epoch_index is a monotonic counter that
// mirrors sysio.epoch's current_epoch_index and is bumped by payepoch on
// each successful gate-passing advance.
struct t5_epoch_info {
   uint64_t       epoch_count;
   uint32_t       last_epoch_index;
   time_point_sec last_epoch_time;
   int64_t        last_epoch_emission;
   int64_t        total_distributed;
   int64_t        treasury_remaining;
   int64_t        next_emission_est;
   uint32_t       seconds_until_next;
};
FC_REFLECT( t5_epoch_info,
   (epoch_count)(last_epoch_index)(last_epoch_time)(last_epoch_emission)
   (total_distributed)(treasury_remaining)(next_emission_est)(seconds_until_next) )

// Mirror emission_config for viewemitcfg return value. Epoch length is
// canonical on sysio.epoch::epochcfg::epoch_duration_sec; mirror updated
// to drop epoch_duration_secs.
struct emit_cfg_result {
   int64_t   t1_allocation;
   int64_t   t2_allocation;
   int64_t   t3_allocation;
   uint32_t  t1_duration;
   uint32_t  t2_duration;
   uint32_t  t3_duration;
   int64_t   min_claimable;
   int64_t   t5_distributable;
   int64_t   t5_floor;
   uint16_t  target_annual_decay_bps;
   int64_t   annual_initial_emission;
   int64_t   annual_max_emission;
   int64_t   annual_min_emission;
   uint16_t  compute_bps;
   uint16_t  capex_bps;
   uint16_t  governance_bps;
   uint16_t  producer_bps;
   uint16_t  batch_op_bps;
   uint32_t  standby_end_rank;
   uint16_t  standby_bps;
   uint32_t  epoch_log_retention_count;
};
FC_REFLECT( emit_cfg_result,
   (t1_allocation)(t2_allocation)(t3_allocation)
   (t1_duration)(t2_duration)(t3_duration)(min_claimable)
   (t5_distributable)(t5_floor)
   (target_annual_decay_bps)
   (annual_initial_emission)(annual_max_emission)(annual_min_emission)
   (compute_bps)(capex_bps)(governance_bps)
   (producer_bps)(batch_op_bps)
   (standby_end_rank)(standby_bps)(epoch_log_retention_count) )

// T5 test helper: compute expected split
static int64_t test_split_bps(int64_t total, uint16_t bps) {
   __int128 p = static_cast<__int128>(total) * static_cast<__int128>(bps);
   return static_cast<int64_t>(p / 10000);
}

static time_point_sec tpsec(uint32_t secs) {
   return time_point_sec{ secs };
}

// Quiet substring checker for action_result strings; a miss reports both strings.
static void require_substr(const std::string& s, const std::string& needle) {
   BOOST_REQUIRE_MESSAGE( s.find(needle) != std::string::npos, "expected \"" << needle << "\" in \"" << s << "\"" );
}

// ---------------------------------------------------------------------------
// T5 Treasury Emissions mirror constants (keep in sync with emission_config defaults)
// ---------------------------------------------------------------------------
static constexpr int64_t T5_DISTRIBUTABLE        = 375'000'000'000'000'000LL;
static constexpr int64_t T5_FLOOR                = 125'000'000'000'000'000LL;

// Annual emission config (replaces former per-epoch constants).
// 6940 bps surviving / year reproduces the old DECAY_NUMERATOR/DECAY_DENOMINATOR
// (9990/10000) shape when scaled to 1-day epochs (0.999^365 ~= 0.694).
// The annual_* values are the old per-(1-day) epoch values multiplied by 365.
static constexpr uint16_t TARGET_ANNUAL_DECAY_BPS  = 6940;
static constexpr int64_t  ANNUAL_INITIAL_EMISSION  = 563'150'000'000'000LL    * 365;
static constexpr int64_t  ANNUAL_MAX_EMISSION      = 3'000'000'000'000'000LL  * 365;
static constexpr int64_t  ANNUAL_MIN_EMISSION      = 100'000'000'000'000LL    * 365;

static constexpr int64_t SECONDS_PER_YEAR = 31'536'000;

// Mirror of the contract's scale_annual_to_epoch helper (linear scaling).
static int64_t test_scale_annual_to_epoch(int64_t annual, uint32_t epoch_secs) {
   return static_cast<int64_t>(
      (static_cast<__int128>(annual) * epoch_secs) / SECONDS_PER_YEAR);
}

// Mirror of the contract's per-epoch decay computation, using the same
// Q32.32 fp_math used on chain so test expectations are bit-exact.
static sysiosystem::fp_math::fp_t test_per_epoch_decay(
   uint16_t target_bps, uint32_t epoch_secs)
{
   namespace fp = sysiosystem::fp_math;
   const fp::fp_t base = (static_cast<fp::fp_t>(target_bps) << fp::FRAC_BITS) / 10000;
   const fp::fp_t exponent = fp::div(
      static_cast<fp::fp_t>(epoch_secs) << fp::FRAC_BITS,
      static_cast<fp::fp_t>(SECONDS_PER_YEAR) << fp::FRAC_BITS);
   return fp::pow_frac(base, exponent);
}

// Apply per-epoch decay to a previous emission (Q32.32 factor * int64_t).
static int64_t test_apply_decay(int64_t prev_emission,
                                uint16_t target_bps, uint32_t epoch_secs)
{
   namespace fp = sysiosystem::fp_math;
   const fp::fp_t factor = test_per_epoch_decay(target_bps, epoch_secs);
   return static_cast<int64_t>(
      (static_cast<__int128>(prev_emission) * factor) / fp::ONE);
}

/// Mirror of the contract's decayed share at the fixture's curve: the last positive share `last`, accrued over an
/// epoch of `last_secs`, rescaled to an epoch of `epoch_secs`, decayed over it and kept within the per-epoch min and max.
static int64_t test_next_share(int64_t last, uint32_t last_secs, uint32_t epoch_secs) {
   const int64_t rescaled = static_cast<int64_t>(static_cast<__int128>(last) * epoch_secs / last_secs);
   return std::clamp(test_apply_decay(rescaled, TARGET_ANNUAL_DECAY_BPS, epoch_secs),
                     test_scale_annual_to_epoch(ANNUAL_MIN_EMISSION, epoch_secs),
                     test_scale_annual_to_epoch(ANNUAL_MAX_EMISSION, epoch_secs));
}
static constexpr uint16_t COMPUTE_BPS            = 4000;
static constexpr uint16_t CAPEX_BPS              = 2000;
static constexpr uint16_t GOV_BPS                = 1000;
// Implicit capital reserve = whatever the three explicit shares leave behind.
// At the fixture defaults (4000 + 2000 + 1000), this is 3000 bps,
// held in the treasury, not paid at payepoch and excluded from
// t5state.total_distributed.
// The implicit capital reserve at these defaults is
// 10000 - COMPUTE_BPS - CAPEX_BPS - GOV_BPS = 3000 bps.
static constexpr uint16_t PRODUCER_BPS           = 7000;

// Performance-based pay constants (keep in sync with emissions.cpp)
static constexpr uint32_t T_ACTIVE_PRODUCER_COUNT = 21;
static constexpr uint32_t T_STANDBY_START_RANK    = 22;
static constexpr uint32_t T_STANDBY_END_RANK      = 28;
/// Share of the producer pool reserved for the standby retainer -- 8% keeps the economics where
/// the weight-based model left them (28 of 343 weight units at full attendance).
static constexpr uint16_t T_STANDBY_BPS           = 800;
/// The fixture's default epoch (init_epoch_state) is 60s at one block per 500ms.
static constexpr uint32_t T_EPOCH_SECS            = 60;
/// Mirrors sysio.system's emissions::MAX_DUTY_SETTLEMENT_ROWS: batchduty rows one settlement step examines.
static constexpr uint32_t MAX_DUTY_SETTLEMENT_ROWS = 50;
/// Seconds in one T5 emission epoch (24 hours).
static constexpr uint32_t ONE_EPOCH               = 86400u;

// Helper: amount NOT transferred at payepoch when no producers / batch
// members are paid. Equals producer_pool + batch_pool (compute share, both
// undistributed) + implicit capital reserve (never paid at payepoch --
// retained in the treasury). The implicit reserve naturally absorbs
// the rounding dust from per-share split_bps floors, so the cleanest
// definition is `emission - (everything payepoch actually transfers)`,
// which collapses to `emission - capex_split - gov_split` when no
// producers / batch members are paid.
static int64_t compute_undistributed_if_no_operators(int64_t emission) {
   const int64_t capex = test_split_bps(emission, CAPEX_BPS);
   const int64_t gov   = test_split_bps(emission, GOV_BPS);
   return emission - capex - gov;
}

// ---------------------------------------------------------------------------
// Producer pay model (pay per block + a position-decaying standby retainer)
// ---------------------------------------------------------------------------

/// Block slots a pay period of `epoch_secs` (cadence 1) holds: one per 500ms block interval.
static uint64_t test_nominal_slots(uint32_t epoch_secs) {
   return static_cast<uint64_t>(epoch_secs) * 1000 / 500;
}
/// The slice of the producer pool spread over the period's slots as the per-block rate.
static int64_t test_active_pool(int64_t compute) {
   const int64_t producer_pool = test_split_bps(compute, PRODUCER_BPS);
   return producer_pool - test_split_bps(producer_pool, T_STANDBY_BPS);
}
/// The slice of the producer pool reserved for the standby retainer.
static int64_t test_standby_pool(int64_t compute) {
   return test_split_bps(test_split_bps(compute, PRODUCER_BPS), T_STANDBY_BPS);
}
/// What `blocks` blocks earn: the active slice over `divisor` slots (the nominal count, raised to
/// the blocks actually produced when the period ran long), truncated exactly as payepoch does.
static int64_t test_block_pay(int64_t active_pool, uint64_t blocks, uint64_t divisor) {
   return static_cast<int64_t>(static_cast<__int128>(active_pool) * blocks / divisor);
}
/// A standby POSITION's fixed share of the retainer: weight N at position 22 down to 1 at
/// T_STANDBY_END_RANK, over the constant sum of every position's weight.
static int64_t test_standby_pay(int64_t standby_pool, uint32_t position) {
   const uint64_t positions  = T_STANDBY_END_RANK + 1 - T_STANDBY_START_RANK;
   const uint64_t weight_sum = positions * (positions + 1) / 2;
   const uint64_t weight     = T_STANDBY_END_RANK + 1 - position;
   return static_cast<int64_t>(static_cast<__int128>(standby_pool) * weight / weight_sum);
}

class sysio_emissions_tester : public tester {
public:
   sysio_emissions_tester() {
      deploy_system_contract();

      base_tester::push_action(
         config::system_account_name,
         "init"_n,
         config::system_account_name,
         mvo()("version", 0)
              ("core", symbol(CORE_SYMBOL).to_string())
      );
      produce_blocks(1);

      bind_system_abi();

      // --- sysio.roa is expected to already be deployed by the harness ---
      {
         const auto* accnt = control->find_account_metadata( ROA );
         BOOST_REQUIRE( accnt != nullptr );
         abi_def abi;
         BOOST_REQUIRE_EQUAL( abi_serializer::to_abi(accnt->abi, abi), true );
         roa_abi_ser.set_abi( abi, fixture_abi_yield_function() );
      }

      // --- sysio.token setup (only create the account if it doesn't exist) ---
      if (!control->db().find<account_object, by_name>(TOKEN)) {
         create_accounts({ TOKEN }, false, false, false, true); // include_ram_gift = true
         produce_blocks(1);
      }

      // --- RAM policy for sysio.token ---
      if (get_roa_policy(TOKEN, "nodedaddy"_n).is_null()) {
         auto tr = addpolicy_ram_only( "nodedaddy"_n, TOKEN, asset::from_string("500.0000 SYS") );
         BOOST_REQUIRE( tr );
         BOOST_REQUIRE( !tr->except );
         produce_blocks(1);
      }

      set_code( TOKEN, contracts::token_wasm() );
      set_abi ( TOKEN, contracts::token_abi().data() );
      set_privileged( TOKEN );
      produce_blocks(1);

      // sysio.token ABI serializer
      {
         const auto* accnt = control->find_account_metadata( TOKEN );
         BOOST_REQUIRE( accnt != nullptr );
         abi_def abi;
         BOOST_REQUIRE_EQUAL( abi_serializer::to_abi(accnt->abi, abi), true );
         token_abi_ser.set_abi( abi, fixture_abi_yield_function() );
      }

      // --- Ensure WIRE exists + fund sysio for claim transfers ---
      if (get_token_stats(WIRE_SYM_STR).is_null()) {
         BOOST_REQUIRE_EQUAL( success(), token_create(config::system_account_name, WIRE_MAX_SUPPLY) );
         produce_blocks(1);
      }

      if (get_wire_balance(config::system_account_name) < WIRE_ISSUE_TO_SYSIO) {
         BOOST_REQUIRE_EQUAL(
            success(),
            token_issue_to_self(
               config::system_account_name,
               WIRE_ISSUE_TO_SYSIO,
               "fund sysio for emissions claim tests"
            )
         );
         produce_blocks(1);
      }

      // --- sysio.opreg + sysio.epoch (real, not mocks) for emissions integration ---
      // payepoch reads operator status from sysio.opreg::operators; sysio.epoch's
      // gate reads emitcfg / t5state from sysio.system. Deploying the real contracts
      // here gives us cross-contract exercise of the kv::table reads.
      //
      // Under ROA (active via the base tester), accounts need explicit ROA
      // RAM policies before set_code can succeed for a large contract.
      create_accounts({ OPREG, EPOCH, CHALG, MSGCH });
      produce_blocks(1);

      // OPREG and EPOCH have real contract code set below and need the
      // full RAM policy; CHALG and MSGCH are inline-target placeholders with
      // no code deployed. Sizing the placeholders down keeps the sixth
      // allocation within nodedaddy's tier-1 SYS pool.
      for (auto acct : { OPREG, EPOCH, CHALG, MSGCH }) {
         if (get_roa_policy(acct, "nodedaddy"_n).is_null()) {
            const bool has_code = acct == OPREG || acct == EPOCH;
            auto tr = addpolicy_ram_only("nodedaddy"_n, acct,
               asset::from_string(has_code ? "500.0000 SYS" : "100.0000 SYS"));
            BOOST_REQUIRE( tr );
            BOOST_REQUIRE( !tr->except );
         }
      }
      produce_blocks(1);

      set_code( OPREG, contracts::opreg_wasm() );
      set_abi ( OPREG, contracts::opreg_abi().data() );
      set_privileged( OPREG );

      set_code( EPOCH, contracts::epoch_wasm() );
      set_abi ( EPOCH, contracts::epoch_abi().data() );
      set_privileged( EPOCH );

      produce_blocks(1);

      {
         const auto* accnt = control->find_account_metadata( OPREG );
         BOOST_REQUIRE( accnt != nullptr );
         abi_def abi;
         BOOST_REQUIRE_EQUAL( abi_serializer::to_abi(accnt->abi, abi), true );
         opreg_abi_ser.set_abi( abi, fixture_abi_yield_function() );
      }
      {
         const auto* accnt = control->find_account_metadata( EPOCH );
         BOOST_REQUIRE( accnt != nullptr );
         abi_def abi;
         BOOST_REQUIRE_EQUAL( abi_serializer::to_abi(accnt->abi, abi), true );
         epoch_abi_ser.set_abi( abi, fixture_abi_yield_function() );
      }

      // --- Set default emission configuration ---
      BOOST_REQUIRE_EQUAL( success(), setemitcfg_defaults( config::system_account_name ) );
      produce_blocks(1);

      // --- Bootstrap sysio.epoch (config only, network not started) ---
      // bootstrap_epoch() sets epochcfg and the economic clock; the first
      // advance_epoch_state starts the network, so each test controls when
      // (and whether) the economic clock opens its first epoch. Later
      // advance_epoch_state calls need produce_blocks to cross the economic
      // boundary first.
      bootstrap_epoch();
   }

protected:
   /// Put sysio.system on chain.
   void deploy_system_contract() {
      produce_blocks(2);

      // --- sysio.system (emissions lives here) ---
      set_code( config::system_account_name, contracts::system_wasm() );
      set_abi ( config::system_account_name, contracts::system_abi().data() );
   }

   /// Bind the sysio.system ABI serializer from the deployed account's metadata.
   void bind_system_abi() {
      const auto* accnt = control->find_account_metadata( config::system_account_name );
      BOOST_REQUIRE( accnt != nullptr );
      abi_def abi;
      BOOST_REQUIRE_EQUAL( abi_serializer::to_abi(accnt->abi, abi), true );
      sysio_abi_ser.set_abi( abi, fixture_abi_yield_function() );
   }

public:
   /// Raw bytes of sysio.system's `global` singleton row, empty when the row does not exist.
   ///
   /// Spelled out rather than routed through get_row_by_id, which probes a 16-byte [scope][pk] key
   /// before falling back to the unscoped one -- this test asserts on the row's ABSENCE, so a
   /// lookup with a second way to match is the wrong instrument.
   ///
   /// kv::global keys its single entry by the table name alone: table_id = compute_table_id(name)
   /// and an 8-byte big-endian key of that same name, no scope.
   vector<char> global_row() const {
      char key_buf[chain::kv_pri_key_size];
      chain::kv_encode_be64( key_buf, "global"_n.to_uint64_t() );

      const auto row = control->kv().find_row( config::system_account_name,
                                               chain::compute_table_id( "global"_n.to_uint64_t() ),
                                               std::string_view( key_buf, chain::kv_pri_key_size ) );

      vector<char> data;
      if( row )
         data.assign( row->value.begin(), row->value.end() );
      return data;
   }

   bool global_row_exists() const { return !global_row().empty(); }

   /// Current head block time in seconds since epoch (used for deterministic time tests).
   uint32_t head_secs() const {
      return time_point_sec(control->head().block_time()).sec_since_epoch();
   }

   /// IMPORTANT:
   /// Create accounts using the same behavior as the other suites in this repo
   /// The last bool parameter `include_ram_gift=true` ensures accounts have RAM,
   void create_user_accounts( std::initializer_list<account_name> accts ) {
      vector<account_name> v(accts.begin(), accts.end());
      create_accounts( v, false, false, false, true );
      produce_blocks(1);
   }

   // -----------------------------
   // T5 holding accounts
   // -----------------------------
   void create_t5_holding_accounts() {
      vector<account_name> accts = {
         "sysio.dclaim"_n, "sysio.gov"_n, "sysio.batch"_n, "sysio.ops"_n
      };
      for (auto a : accts) {
         if (!control->db().find<account_object, by_name>(a)) {
            create_accounts({ a }, false, false, false, true);
         }
      }
      produce_blocks(1);
   }

   /// Deploy and privilege sysio.liq for native shadow collateral tests.
   void deploy_liq_for_signing() {
      const account_name LIQ = "sysio.liq"_n;
      if (!control->db().find<account_object, by_name>(LIQ)) {
         create_accounts({ LIQ }, false, false, false, true);
         produce_blocks(1);
      }
      if (get_roa_policy(LIQ, "nodedaddy"_n).is_null()) {
         auto tr = addpolicy_ram_only("nodedaddy"_n, LIQ,
            asset::from_string("500.0000 SYS"));
         BOOST_REQUIRE( tr );
         BOOST_REQUIRE( !tr->except );
         produce_blocks(1);
      }
      set_code( LIQ, contracts::liq_wasm() );
      set_abi ( LIQ, contracts::liq_abi().data() );
      set_privileged( LIQ );
      produce_blocks(1);
   }

   // -----------------------------
   // sysio.system action helpers
   // -----------------------------

   action_result setemitcfg( account_name signer, const variant_object& cfg ) {
      return push_system_action(signer, "setemitcfg"_n, mvo()("cfg", cfg));
   }

   action_result setemitcfg_defaults( account_name signer ) {
      return setemitcfg_with_cadence(signer, uint16_t(1));
   }

   /// Same as setemitcfg_defaults but with a configurable pay_cadence_epochs.
   /// Tests that exercise cadence > 1 behavior call this directly.
   action_result setemitcfg_with_cadence( account_name signer, uint16_t cadence ) {
      return setemitcfg(signer, default_emit_cfg(cadence));
   }

   /// The default emission config payload, split out so a caller pushing `setemitcfg` directly does
   /// not restate twenty fields.
   fc::variant_object default_emit_cfg( uint16_t cadence,
                                        int64_t annual_max_emission = ANNUAL_MAX_EMISSION,
                                        uint32_t epoch_log_retention_count = 8640 ) {
      return mvo()
         ("t1_allocation",          T1_ALLOCATION.get_amount())
         ("t2_allocation",          T2_ALLOCATION.get_amount())
         ("t3_allocation",          T3_ALLOCATION.get_amount())
         ("t1_duration",            T1_DURATION)
         ("t2_duration",            T2_DURATION)
         ("t3_duration",            T3_DURATION)
         ("min_claimable",          MIN_CLAIMABLE_AMOUNT)
         ("t5_distributable",       T5_DISTRIBUTABLE)
         ("t5_floor",               125'000'000'000'000'000LL)
         ("target_annual_decay_bps", TARGET_ANNUAL_DECAY_BPS)
         ("annual_initial_emission", ANNUAL_INITIAL_EMISSION)
         ("annual_max_emission",     annual_max_emission)
         ("annual_min_emission",     ANNUAL_MIN_EMISSION)
         ("compute_bps",            COMPUTE_BPS)
         ("capex_bps",              CAPEX_BPS)
         ("governance_bps",         uint16_t(1000))
         ("producer_bps",           PRODUCER_BPS)
         ("batch_op_bps",           uint16_t(3000))
         ("standby_end_rank",       T_STANDBY_END_RANK)
         ("standby_bps",            T_STANDBY_BPS)
         ("epoch_log_retention_count", epoch_log_retention_count)
         ("pay_cadence_epochs",     cadence);
   }

   /// An emission config whose every economic epoch (at T_EPOCH_SECS) accrues exactly `batch_pool`, all of it paid
   /// to batch operators: no decay, pay cadence 1, the whole share to compute and the whole compute share to duty.
   fc::variant_object flat_batch_pool_cfg( int64_t batch_pool ) {
      constexpr uint16_t all_bps = 10000;
      const int64_t annual = batch_pool * (SECONDS_PER_YEAR / T_EPOCH_SECS);
      mvo cfg(default_emit_cfg(1));
      cfg("target_annual_decay_bps", all_bps)
         ("annual_initial_emission", annual)("annual_max_emission", annual)("annual_min_emission", annual)
         ("compute_bps", all_bps)("capex_bps", uint16_t(0))("governance_bps", uint16_t(0))
         ("producer_bps", uint16_t(0))("batch_op_bps", all_bps)("standby_bps", uint16_t(0));
      return cfg;
   }

   /// Simulate an emission config written before the cadence bounds existed.
   /// This deliberately bypasses the current action validation and is used
   /// only to exercise the mixed-version recovery paths in sysio.epoch.
   void set_legacy_emitcfg_cadence_raw( uint16_t cadence ) {
      const auto bytes = sysio_abi_ser.variant_to_binary(
         "emission_config", default_emit_cfg(cadence),
         fixture_abi_yield_function());

      char key_buf[chain::kv_pri_key_size];
      chain::kv_encode_be64(key_buf, "emitcfg"_n.to_uint64_t());
      auto& store = const_cast<chain::kv_store&>(control->kv());
      const auto row = store.find_row(config::system_account_name, chain::compute_table_id("emitcfg"_n.to_uint64_t()),
                                      std::string_view(key_buf, chain::kv_pri_key_size));
      BOOST_REQUIRE(row);
      store.update_row(*row, row->payer, {bytes.data(), bytes.size()});
   }

   action_result setinittime( account_name signer, time_point_sec start ) {
      return push_system_action(
         signer,
         "setinittime"_n,
         mvo()("no_reward_init_time", start)
      );
   }

   action_result addnodeowner( account_name signer, account_name owner, uint8_t tier ) {
      return push_system_action(
         signer,
         "addnodeowner"_n,
         mvo()("account_name", owner)
              ("tier", tier)
      );
   }

   action_result claimnodedis( account_name signer, account_name owner ) {
      return push_system_action(
         signer,
         "claimnodedis"_n,
         mvo()("account_name", owner)
      );
   }

   // -----------------------------
   // T5 action helpers
   // -----------------------------

   /// initt5 takes its start time from sysio.epoch's economic clock, so the economy must be set first.
   action_result initt5( account_name signer ) {
      return push_system_action( signer, "initt5"_n, mvo() );
   }

   /// Push a sysio.system action as a READ-ONLY transaction.
   ///
   /// Read-only transactions carry no authorization and no signature, and the chain refuses any
   /// KV write attempted while one executes. Before sysio_global_state moved to
   /// kv::cached_global, ~system_contract() wrote the global unconditionally, so every action --
   /// including these pure-query view actions -- died here with table_operation_not_permitted
   /// ("cannot store a KV record when executing a readonly transaction").
   transaction_trace_ptr push_system_action_readonly( name action_name, const fc::variant_object& data ) {
      action act;
      act.account = config::system_account_name;
      act.name    = action_name;
      act.data    = sysio_abi_ser.variant_to_binary(
         sysio_abi_ser.get_action_type(action_name), data,
         fixture_abi_yield_function());

      signed_transaction trx;
      trx.actions.emplace_back(std::move(act));
      set_transaction_headers(trx);
      return push_transaction(trx, fc::time_point::maximum(), DEFAULT_BILLED_CPU_TIME_US,
                              false, transaction_metadata::trx_type::read_only);
   }

   t5_epoch_info viewepoch() {
      auto trace = push_system_action_trace(
         config::system_account_name,
         "viewepoch"_n,
         mvo()
      );
      BOOST_REQUIRE(trace);
      if (trace->except) BOOST_FAIL( trace->except->to_detail_string() );
      BOOST_REQUIRE(!trace->action_traces.empty());

      const action_trace* found = nullptr;
      for (const auto& at : trace->action_traces) {
         if (at.receiver == config::system_account_name && at.act.name == "viewepoch"_n) {
            found = &at;
            break;
         }
      }
      BOOST_REQUIRE(found != nullptr);
      BOOST_REQUIRE(!found->return_value.empty());
      return fc::raw::unpack<t5_epoch_info>( found->return_value );
   }

   emit_cfg_result viewemitcfg() {
      auto trace = push_system_action_trace(
         config::system_account_name,
         "viewemitcfg"_n,
         mvo()
      );
      BOOST_REQUIRE(trace);
      if (trace->except) BOOST_FAIL( trace->except->to_detail_string() );
      BOOST_REQUIRE(!trace->action_traces.empty());

      const action_trace* found = nullptr;
      for (const auto& at : trace->action_traces) {
         if (at.receiver == config::system_account_name && at.act.name == "viewemitcfg"_n) {
            found = &at;
            break;
         }
      }
      BOOST_REQUIRE(found != nullptr);
      BOOST_REQUIRE(!found->return_value.empty());
      return fc::raw::unpack<emit_cfg_result>( found->return_value );
   }

   // -----------------------------
   // T5 table readers
   // -----------------------------
   //
   // kv::global singletons are stored under the table-name-as-primary-key,
   // mirroring opreg::opconfig / epoch::epochstate. Multi-row kv::table rows
   // use the row's primary_key value.

   fc::variant get_node_count_state() {
      auto data = get_row_by_account(config::system_account_name,
                                     config::system_account_name,
                                     "nodecount"_n,
                                     "nodecount"_n);
      if (data.empty()) return fc::variant();
      return sysio_abi_ser.binary_to_variant("node_count_state", data,
          fixture_abi_yield_function());
   }

   fc::variant get_blocklog_row(uint64_t epoch_index) {
      auto data = get_row_by_account(EPOCH, EPOCH, "blocklog"_n, account_name(epoch_index));
      if (data.empty()) return fc::variant();
      return epoch_abi_ser.binary_to_variant("blocklog_entry", data,
          fixture_abi_yield_function());
   }

   fc::variant get_t5_state() {
      auto data = get_row_by_account(config::system_account_name,
                                     config::system_account_name,
                                     "t5state"_n,
                                     "t5state"_n);
      if (data.empty()) return fc::variant();
      return sysio_abi_ser.binary_to_variant("t5_state", data,
          fixture_abi_yield_function());
   }

   /// Block slots accumulated for the OPEN pay period, one accrual at a time.
   uint64_t pending_nominal_slots() {
      auto state = get_t5_state();
      BOOST_REQUIRE_MESSAGE(!state.is_null(), "t5 state not initialized");
      return state["pending_nominal_slots"].as_uint64();
   }

   // Reads the audit-log row of the economic epoch that paid it.
   fc::variant get_epoch_log( uint64_t economic_epoch_index ) {
      auto data = get_row_by_account(config::system_account_name,
                                     config::system_account_name,
                                     "epochlog"_n,
                                     account_name(economic_epoch_index));
      if (data.empty()) return fc::variant();
      return sysio_abi_ser.binary_to_variant("epoch_log", data,
          fixture_abi_yield_function());
   }

   /// Require economic epoch `epoch_index`'s epochlog row to record a catch-up payout: the period's `total_emission`,
   /// with every category zero because nothing was spent.
   void require_catch_up_payout_row( uint32_t epoch_index, int64_t total_emission ) {
      const fc::variant row = get_epoch_log(epoch_index);
      BOOST_REQUIRE( !row.is_null() );
      BOOST_REQUIRE_EQUAL( total_emission, row["total_emission"].as<int64_t>() );
      for (const char* category : { "compute_amount", "capex_amount", "governance_amount", "batch_emission",
                                    "batch_emission_retained" }) {
         BOOST_REQUIRE_EQUAL( int64_t(0), row[category].as<int64_t>() );
      }
      BOOST_REQUIRE( row["batch_settled"].as_bool() );
   }

   /// One operator's unpaid batch duty on `chain_code`, or null when it holds none there. The row key is
   /// (account, chain), the `[scope][id]` layout `get_row_by_id` reads.
   fc::variant get_batch_duty( account_name account, std::string_view chain_code = EPOCH_CHAIN ) {
      auto data = get_row_by_id(config::system_account_name, account, "batchduty"_n,
                                fc::slug_name{chain_code}.value);
      if (data.empty()) return fc::variant();
      return sysio_abi_ser.binary_to_variant("batch_duty", data, fixture_abi_yield_function());
   }

   /// The duty accounting singleton (open period, settling period).
   fc::variant get_duty_state() {
      auto data = get_row_by_account(config::system_account_name, config::system_account_name,
                                     "dutystate"_n, "dutystate"_n);
      if (data.empty()) return fc::variant();
      return sysio_abi_ser.binary_to_variant("duty_state", data, fixture_abi_yield_function());
   }

   /// Credit `duty_seconds` seat-seconds to each of `members` for consensus epoch `consensus_epoch_index`
   /// of `chain_code`, as sysio.epoch::advance does when that chain's epoch closes.
   action_result rcrdduty( uint32_t consensus_epoch_index, const vector<name>& members,
                           uint32_t duty_seconds = T_EPOCH_SECS, std::string_view chain_code = EPOCH_CHAIN ) {
      return push_system_action(EPOCH, "rcrdduty"_n, mvo()
         ("chain_code", chain_code)("epoch_index", consensus_epoch_index)("members", members)
         ("duty_seconds", duty_seconds));
   }

   /// Forfeit `account`'s unsettled duty on `chain_code`, as sysio.opreg::termcheck does when it evicts it
   /// from the chain; `signer` defaults to sysio.opreg.
   action_result forfeitduty( name account, std::string_view chain_code, name signer = OPREG ) {
      return push_system_action(signer, "forfeitduty"_n, mvo()("account", account)("chain_code", chain_code));
   }

   /// One bounded settlement step, as sysio.epoch::tickeconomy runs every economic epoch.
   action_result settleduty() {
      return push_system_action(EPOCH, "settleduty"_n, mvo());
   }

   /// Accrue economic epoch `epoch_index`'s share directly, as tickeconomy does once it has opened the epoch. Opens it
   /// by writing the economic clock's state, so a test that accrues this way does not tick the clock afterwards.
   action_result accrue( uint32_t epoch_index, int64_t share, uint32_t closed_epoch_duration_sec = T_EPOCH_SECS ) {
      sysio_system::test_support::epoch_state::open_economic_epoch(*this, epoch_abi_ser, epoch_index,
                                                                   economic_duration_sec());
      return push_accrueepoch(epoch_index, share, closed_epoch_duration_sec);
   }

   /// Push `sysio.system::accrueepoch` as sysio.epoch, leaving the economic clock as it is.
   action_result push_accrueepoch( uint32_t epoch_index, int64_t share,
                                   uint32_t closed_epoch_duration_sec = T_EPOCH_SECS ) {
      return push_system_action(EPOCH, "accrueepoch"_n, mvo()
         ("epoch_index", epoch_index)("per_epoch_emission", share)
         ("closed_epoch_duration_sec", closed_epoch_duration_sec));
   }

   /// Pay the period ending at economic epoch `epoch_index` directly.
   action_result pay( uint32_t epoch_index, int64_t period_emission ) {
      return push_system_action(EPOCH, "payepoch"_n, mvo()
         ("epoch_index", epoch_index)("period_emission", period_emission)("spend", true));
   }

   // -----------------------------
   // Producer info reader
   // -----------------------------

   fc::variant get_producer_info( account_name producer ) {
      auto data = get_row_by_account(config::system_account_name,
                                     config::system_account_name,
                                     "producers"_n,
                                     producer);
      if (data.empty()) return fc::variant();
      return sysio_abi_ser.binary_to_variant("producer_info", data,
          fixture_abi_yield_function());
   }

   /// Blocks `producer` has made this pay period -- the row's `unpaid_blocks`, the one pay input.
   /// Read after the last block-closing call (`produce_blocks`, and every `push_system_action`
   /// such as `initt5`) and before the advance is pushed: the pending block's onblock has already
   /// counted, and the advance lands in that same pending block.
   uint32_t unpaid_blocks_of( account_name producer ) {
      auto info = get_producer_info(producer);
      BOOST_REQUIRE_MESSAGE(!info.is_null(), "no producers row for " << producer.to_string());
      return info["unpaid_blocks"].as<uint32_t>();
   }

   // -----------------------------
   // Producer name helpers
   // -----------------------------

   static name producer_name_at(uint32_t index) {
      std::string name_str;
      if (index < 26) {
         name_str = "producer";
         name_str += static_cast<char>('a' + index);
      } else {
         name_str = "standby";
         name_str += static_cast<char>('a' + (index - 26));
      }
      return name(name_str);
   }

   // -----------------------------
   // Producer setup helper
   // -----------------------------
   //
   // Creates N test accounts, registers each as a bootstrapped opreg operator
   // (-> OPERATOR_STATUS_ACTIVE), and only then registers it in sysio.system.
   /// Derive a producer's rank -- POSITION in the score-ordered index, counting from 1.
   ///
   /// `rank` is no longer a stored field: it is position in the "prodrank" index among schedulable
   /// producers. A test that asserts on rank therefore reproduces the contract's own ordering --
   /// ascending `rank_score`, which orders equal composites by registration, and equal keys by
   /// account name (the primary key). Scans the fixture's `producer_name_at` roster, which is every
   /// producer these fixtures create.
   ///
   /// @param target the producer whose position is wanted.
   /// @param scan   how many roster slots to consider.
   /// @return the 1-based position, or 0 when the producer holds none.
   uint32_t producer_rank_position(account_name target, uint32_t scan = 40) {
      std::vector<std::pair<uint64_t, uint64_t>> ordered;
      for (uint32_t i = 0; i < scan; ++i) {
         auto candidate = producer_name_at(i);
         auto info      = get_producer_info(candidate);
         if (info.is_null()) continue;
         if (!info["is_active"].as<bool>()) continue;
         ordered.emplace_back(info["rank_score"].as<uint64_t>(), candidate.to_uint64_t());
      }
      std::sort(ordered.begin(), ordered.end());
      for (uint32_t i = 0; i < ordered.size(); ++i) {
         if (ordered[i].second == target.to_uint64_t()) return i + 1;
      }
      return 0;
   }

   action_result register_finalizer_key(account_name act, const std::string& key, const std::string& pop) {
      return push_system_action(act, "regfinkey"_n, mvo()
         ("finalizer_name", act)("finalizer_key", key)("proof_of_possession", pop));
   }

   /// Register an active finalizer key for each of the first `count` names, and configure the node
   /// to vote with them. regfinkey auto-activates a producer's first key, which is what
   /// `producer_rank::is_schedulable` requires -- a producer without one occupies no rank position,
   /// so it is neither scheduled nor paid.
   ///
   /// The keys come from `get_bls_key(name)`, which the tester HOLDS the private half of. That is
   /// load-bearing: update_ranked_producers proposes a finalizer policy built from the registered
   /// keys, and a policy this node cannot sign for stops it voting -- LIB freezes, and a frozen LIB
   /// means a pending producer schedule never becomes final and so never activates. Deriving from
   /// the account name also gives a distinct key per producer, satisfying regfinkey's global
   /// uniqueness check without a fixed key table.
   void register_finalizer_keys(const std::vector<account_name>& names, uint32_t count) {
      std::vector<account_name> registered;
      for (uint32_t i = 0; i < count && i < names.size(); ++i) {
         auto [privkey, pubkey, pop, sig_provider] = sysio::testing::get_bls_key(names[i]);
         BOOST_REQUIRE_EQUAL(success(),
            register_finalizer_key(names[i], pubkey.to_string(), pop.to_string()));
         registered.push_back(names[i]);
      }
      set_node_finalizers(registered);
   }

   void setup_producers( uint32_t count ) {
      std::vector<account_name> prod_names;
      for (uint32_t i = 0; i < count; ++i) {
         prod_names.push_back(producer_name_at(i));
      }

      // Create accounts
      create_accounts(prod_names, false, false, false, true);
      produce_blocks(1);

      // Producer registration is admitted only after sysio.opreg reports the correct ACTIVE role.
      for (auto& pname : prod_names) {
         BOOST_REQUIRE_EQUAL(
            success(),
            register_operator(pname, OperatorType::OPERATOR_TYPE_PRODUCER, /*bootstrapped=*/true)
         );
      }
      produce_blocks(1);

      for (auto& pname : prod_names) {
         auto key = get_public_key(pname, "active");
         BOOST_REQUIRE_EQUAL(success(), push_system_action(pname, "regproducer"_n, mvo()
            ("producer", pname)
            ("producer_key", key)
            ("url", "")
            ("location", 0)
         ));
      }
      produce_blocks(1);

      // Every producer needs an active finalizer key: rank is position among SCHEDULABLE producers,
      // and a producer without one holds no position -- so it is neither scheduled nor paid.
      // sysio.system pays for these bounded rows; producers need no RAM allocation of their own.
      register_finalizer_keys(prod_names, count);
      produce_blocks(1);

      // Build schedule and call setprodkeys
      set_producer_schedule(prod_names);
      produce_blocks(1);
   }

   // Set the active producer schedule via setprodkeys
   action_result set_producer_schedule( const std::vector<account_name>& prod_names ) {
      std::vector<fc::variant> schedule;
      for (auto& pname : prod_names) {
         auto key = get_public_key(pname, "active");
         schedule.push_back(mvo()
            ("producer_name", pname)
            ("block_signing_key", key)
         );
      }
      return push_system_action(config::system_account_name, "setprodkeys"_n, mvo()
         ("schedule", schedule)
      );
   }

   // Wait for the producer schedule to activate (new producers producing blocks)
   void wait_for_producer_schedule() {
      int max_attempts = 500;
      while (control->head().header().producer == config::system_account_name && max_attempts-- > 0) {
         produce_blocks(1);
      }
   }

   // Produce exact number of complete round-robin cycles for N producers
   void produce_complete_cycles(uint32_t num_producers, uint32_t num_cycles) {
      produce_blocks(num_producers * 12 * num_cycles);
   }

   // -----------------------------
   // viewnodedist return decoding
   // -----------------------------

   /// Calls sysio.system::viewnodedist and decodes the return_value into node_claim_result.
   /// We search action_traces for the sysio.system receiver trace for this action to avoid
   /// decoding the wrong trace in a nested/inline scenario.
   node_claim_result viewnodedist( account_name owner ) {
      auto trace = push_system_action_trace(
         config::system_account_name,
         "viewnodedist"_n,
         mvo()("account_name", owner)
      );

      BOOST_REQUIRE(trace);
      if (trace->except) {
         BOOST_FAIL( trace->except->to_detail_string() );
      }
      BOOST_REQUIRE(!trace->action_traces.empty());

      const action_trace* found = nullptr;
      for (const auto& at : trace->action_traces) {
         if (at.receiver == config::system_account_name && at.act.name == "viewnodedist"_n) {
            found = &at;
            break;
         }
      }

      BOOST_REQUIRE(found != nullptr);
      BOOST_REQUIRE(!found->return_value.empty());

      return fc::raw::unpack<node_claim_result>( found->return_value );
   }

   // -----------------------------
   // sysio.roa wiring (forcereg)
   // -----------------------------

   /// Executes sysio.roa::forcereg and returns a trace so we can assert that
   /// an inline sysio.system::addnodeowner occurred.
   transaction_trace_ptr forcereg_trace( account_name signer, account_name owner, uint8_t tier ) {
      return push_roa_action_trace(
         signer,
         "forcereg"_n,
         mvo()("owner", owner)
              ("tier", tier)
      );
   }

   // -----------------------------
   // Table readers (ABI decoding)
   // -----------------------------

   fc::variant get_emission_state() {
      // kv::global stores under the table-name-as-primary-key.
      auto data = get_row_by_account(
         config::system_account_name,
         config::system_account_name,
         "emissionmngr"_n,
         "emissionmngr"_n
      );
      if (data.empty()) return fc::variant();
      return sysio_abi_ser.binary_to_variant(
         "emission_state",
         data,
         fixture_abi_yield_function()
      );
   }

   /// Reads a row from the node owner distribution table:
   ///   typedef sysio::multi_index<"nodedist"_n, node_owner_distribution> nodedist_t;
   fc::variant get_nodedist_row( account_name owner ) {
      vector<char> data = get_row_by_account(
         config::system_account_name,
         config::system_account_name,
         "nodedist"_n,
         owner
      );

      return data.empty()
         ? fc::variant()
         : sysio_abi_ser.binary_to_variant(
              "node_owner_distribution",
              data,
              fixture_abi_yield_function()
           );
   }

   asset get_wire_balance( account_name acc ) {
      auto row = get_token_account_row(acc, WIRE_SYM_STR);
      if (row.is_null())
         return asset(0, WIRE_SYMBOL);
      return row["balance"].as<asset>();
   }

   /// Epoch pay credited by payepoch but not yet pulled. Zero when nothing is owed.
   ///
   /// payepoch credits `payclaims` instead of pushing `sysio.token::transfer`, because it runs
   /// inline from sysio.epoch::advance and a recipient's transfer-notify handler would otherwise
   /// be able to abort advance and halt epoch advancement chain-wide.
   int64_t pay_claimable( account_name acc ) {
      auto data = get_row_by_account(config::system_account_name, config::system_account_name,
                                     "payclaims"_n, acc);
      if (data.empty()) return 0;
      auto v = sysio_abi_ser.binary_to_variant(
         "pay_claim", data, fixture_abi_yield_function());
      return static_cast<int64_t>(v["balance"].as_uint64());
   }

   /// Total epoch pay credited but not yet pulled, across every recipient (the `payclaimtot`
   /// singleton the contract maintains). This WIRE still sits in the treasury's token balance
   /// while being fully owed, which is why treasury withdrawals and the epoch readiness gate both reserve
   /// it -- and why treasury-balance assertions must account for it.
   int64_t pay_outstanding_total() {
      auto data = get_row_by_account(config::system_account_name, config::system_account_name,
                                     "payclaimtot"_n, "payclaimtot"_n);
      if (data.empty()) return 0;
      auto v = sysio_abi_ser.binary_to_variant(
         "pay_claim_total", data, fixture_abi_yield_function());
      return static_cast<int64_t>(v["outstanding"].as_uint64());
   }

   /// Pull `acc`'s credited epoch pay. No-op when nothing is owed. A block is produced afterwards
   /// so repeated claims across a test are distinct transactions rather than duplicates.
   void claim_pay( account_name acc ) {
      if (pay_claimable(acc) == 0) return;
      BOOST_REQUIRE_EQUAL(success(),
         push_system_action(acc, "claimpay"_n, mvo()("account_name", acc)));
      produce_blocks();
   }

   /// Balance after pulling any credited epoch pay -- the end state the previous push produced
   /// directly. Balance-based pay assertions use this so they keep measuring what was distributed.
   asset get_wire_balance_paid( account_name acc ) {
      claim_pay(acc);
      return get_wire_balance(acc);
   }

   fc::variant get_token_stats( const std::string& symbolname ) {
      auto symb = sysio::chain::symbol::from_string(symbolname);
      auto symbol_code = symb.to_symbol_code().value;

      std::vector<char> data = get_row_by_account(
         TOKEN,
         name(symbol_code),     // scope = symbol_code
         "stat"_n,
         account_name(symbol_code)
      );

      return data.empty()
         ? fc::variant()
         : token_abi_ser.binary_to_variant(
              "currency_stats",
              data,
              fixture_abi_yield_function()
           );
   }

   fc::variant get_token_account_row( account_name acc, const std::string& symbolname ) {
      auto symb = sysio::chain::symbol::from_string(symbolname);
      auto symbol_code = symb.to_symbol_code().value;

      std::vector<char> data = get_row_by_account(
         TOKEN,
         acc,
         "accounts"_n,
         account_name(symbol_code)
      );

      return data.empty()
         ? fc::variant()
         : token_abi_ser.binary_to_variant(
              "account",
              data,
              fixture_abi_yield_function()
           );
   }

   transaction_trace_ptr addpolicy_ram_only( account_name issuer, account_name owner, asset ram_weight ) {
      // NOTE: owner == sysio.token (sysio.*), so NET/CPU MUST be zero per ROA rules.
      return base_tester::push_action(
         ROA,
         "addpolicy"_n,
         vector<permission_level>{{ issuer, "active"_n }},
         mvo()
           ("owner", owner)
           ("issuer", issuer)
           ("net_weight", asset::from_string("0.0000 SYS"))
           ("cpu_weight", asset::from_string("0.0000 SYS"))
           ("ram_weight", ram_weight)
           ("time_block", control->head().block_num())
           ("network_gen", NETWORK_GEN)
      );
   }

protected:
   // -----------------------------
   // Internal push helpers
   // -----------------------------

   action_result push_system_action( const account_name& signer,
                                    const action_name& name,
                                    const variant_object& data ) {
      const string action_type_name = sysio_abi_ser.get_action_type(name);

      action act;
      act.account = config::system_account_name;
      act.name    = name;
      act.data    = sysio_abi_ser.variant_to_binary(
                      action_type_name,
                      data,
                      fixture_abi_yield_function()
                    );

      return base_tester::push_action( std::move(act), signer.to_uint64_t() );
   }

   transaction_trace_ptr push_system_action_trace( const account_name& signer,
                                                  const action_name& name,
                                                  const variant_object& data ) {
      return base_tester::push_action(
         config::system_account_name,
         name,
         vector<permission_level>{{ signer, "active"_n }},
         data
      );
   }

   transaction_trace_ptr push_roa_action_trace( const account_name& signer,
                                                const action_name& name,
                                                const variant_object& data ) {
      return base_tester::push_action(
         ROA,
         name,
         vector<permission_level>{{ signer, "active"_n }},
         data
      );
   }

   action_result push_token_action( const account_name& signer,
                                 const action_name& name,
                                 const variant_object& data ) {
      const std::string action_type_name = token_abi_ser.get_action_type(name);

      action act;
      act.account = TOKEN;
      act.name    = name;
      act.data    = token_abi_ser.variant_to_binary(
                      action_type_name, data,
                      fixture_abi_yield_function()
                    );

      return base_tester::push_action( std::move(act), signer.to_uint64_t() );
   }

   action_result token_create( account_name issuer, asset maximum_supply ) {
      // signer is sysio.token (matches sysio.token_tests.cpp)
      return push_token_action( TOKEN, "create"_n, mvo()
         ("issuer", issuer)
         ("maximum_supply", maximum_supply)
      );
   }

   action_result token_issue_to_self( account_name issuer, asset quantity, const std::string& memo ) {
      // signer is issuer, and token contract enforces "to == issuer" (matches sysio.token_tests.cpp)
      return push_token_action( issuer, "issue"_n, mvo()
         ("to", issuer)
         ("quantity", quantity)
         ("memo", memo)
      );
   }

   fc::variant get_roa_policy( account_name policy_owner, account_name issuer ) {
      // policies table: code=sysio.roa, scope=issuer, table=policies, primary_key=policy_owner
      auto data = get_row_by_account(ROA, issuer, "policies"_n, policy_owner);
      if (data.empty()) return fc::variant();
      return roa_abi_ser.binary_to_variant(
         "policies", data,
         fixture_abi_yield_function()
      );
   }

public:
   // =============================================================================
   // sysio.opreg action helpers
   // =============================================================================

   action_result register_operator(account_name account,
                                    OperatorType type,
                                    bool is_bootstrapped) {
      return push_opreg_action(OPREG, "regoperator"_n, mvo()
         ("account", account)
         ("type", type)
         ("is_bootstrapped", is_bootstrapped)
      );
   }

   // Permanently slash an operator. Callable only by sysio.chalg per opreg auth.
   action_result slash_operator(account_name account, const std::string& reason = "test slash") {
      return push_opreg_action(CHALG, "slash"_n, mvo()
         ("account", account)
         ("reason", reason)
      );
   }

   /// Terminate an operator through governance (sysio.opreg's own authority).
   action_result terminate_operator(account_name account, const std::string& reason = "test terminate") {
      return push_opreg_action(OPREG, "terminate"_n, mvo()("account", account)("reason", reason));
   }

   // =============================================================================
   // sysio.epoch action helpers
   // =============================================================================

   // Initialize sysio.epoch with a minimum viable configuration. Values are chosen
   // so emissions tests can advance the epoch index without having to populate
   // 21 batch operator accounts -- batch_op_groups is empty until initgroups is
   // called, so no duty accrues and the batch-op share stays in the treasury
   // (what we want in producer-focused tests).
   //
   // Sets BOTH clocks to `epoch_duration_sec` (by default 60 s, the economic
   // clock's minimum): the consensus epoch via setconfig and the economic clock via
   // seteconomy, its grid starting UNANCHORED_ECONOMIC_START_SEC ahead until the
   // first advance_epoch_state anchors it. Tests cross a boundary by produce_blocks(120).
   action_result init_epoch_state(uint32_t epoch_duration_sec = 60,
                                   uint32_t operators_per_epoch = 7) {
      auto r = push_epoch_action(EPOCH, "setconfig"_n, mvo()
         ("chain_code", EPOCH_CHAIN)
         ("epoch_duration_sec", epoch_duration_sec)
         ("traffic_wait_sec", 0)
         ("late_window_sec", 0)
         ("operators_per_epoch", operators_per_epoch)
         ("batch_operator_minimum_active", operators_per_epoch)
         ("batch_op_groups", 1)
         ("epoch_retention_envelope_log_count", 1000u)
      );
      if (r != success()) return r;
      return push_seteconomy(epoch_duration_sec, tpsec(head_secs() + UNANCHORED_ECONOMIC_START_SEC));
   }

   /// How far ahead init_epoch_state starts the economic grid: no boundary passes during a test's setup, so
   /// seteconomy accepts the first tick's anchor.
   static constexpr uint32_t UNANCHORED_ECONOMIC_START_SEC = 10u * 365u * 24u * 60u * 60u;

   /// Set the economic clock: its epoch length and the start of its grid. Pins the start: advance_epoch_state no
   /// longer moves it to the first tick.
   action_result seteconomy(uint32_t epoch_duration_sec, time_point_sec start_time) {
      economic_start_pinned = true;
      return push_seteconomy(epoch_duration_sec, start_time);
   }

   /// Push `sysio.epoch::seteconomy` without pinning the start.
   action_result push_seteconomy(uint32_t epoch_duration_sec, time_point_sec start_time) {
      return push_epoch_action(EPOCH, "seteconomy"_n, mvo()
         ("epoch_duration_sec", epoch_duration_sec)
         ("start_time", start_time)
      );
   }

   /// Set the economic epoch duration, keeping the grid's start.
   void set_economic_duration( uint32_t epoch_secs ) {
      const auto data = get_row_by_account(EPOCH, EPOCH, "economycfg"_n, "economycfg"_n);
      BOOST_REQUIRE( !data.empty() );
      const auto start = epoch_abi_ser.binary_to_variant("economic_config", data, fixture_abi_yield_function())
         ["start_time"].as<time_point_sec>();
      BOOST_REQUIRE_EQUAL( success(), seteconomy(epoch_secs, start) );
   }

   /// The configured economic epoch duration.
   uint32_t economic_duration_sec() {
      auto data = get_row_by_account(EPOCH, EPOCH, "economycfg"_n, "economycfg"_n);
      BOOST_REQUIRE( !data.empty() );
      return epoch_abi_ser.binary_to_variant("economic_config", data, fixture_abi_yield_function())
         ["epoch_duration_sec"].as<uint32_t>();
   }

   /// True once a test set the economic start itself; until then the first tick anchors the grid.
   bool economic_start_pinned = false;

   /// The economic clock's current epoch index (0 before its first tick).
   uint32_t economic_epoch_index() {
      auto data = get_row_by_account(EPOCH, EPOCH, "economystate"_n, "economystate"_n);
      if (data.empty()) return 0;
      return epoch_abi_ser.binary_to_variant("economic_state", data, fixture_abi_yield_function())
         ["current_epoch_index"].as<uint32_t>();
   }

   /// The economic boundary the next tick opens: the clock's next_epoch_start once it has ticked, else its start.
   fc::time_point next_economic_boundary() {
      auto data = get_row_by_account(EPOCH, EPOCH, "economystate"_n, "economystate"_n);
      if (!data.empty()) {
         const auto state = epoch_abi_ser.binary_to_variant("economic_state", data, fixture_abi_yield_function());
         if (state["current_epoch_index"].as<uint32_t>() > 0) return state["next_epoch_start"].as<fc::time_point>();
      }
      auto cfg = get_row_by_account(EPOCH, EPOCH, "economycfg"_n, "economycfg"_n);
      BOOST_REQUIRE( !cfg.empty() );
      return epoch_abi_ser.binary_to_variant("economic_config", cfg, fixture_abi_yield_function())
         ["start_time"].as<fc::time_point_sec>().to_time_point();
   }

   /// Produce blocks until `count` more economic boundaries have passed, with no tick: the crank falls behind.
   void cross_economic_boundaries(uint32_t count) {
      const int64_t duration_sec = economic_duration_sec();
      fc::time_point ahead = next_economic_boundary();
      while (ahead <= control->head().block_time()) ahead += fc::seconds(duration_sec);
      const fc::time_point target = ahead + fc::seconds(static_cast<int64_t>(count - 1) * duration_sec);
      while (control->head().block_time() < target) produce_blocks(1);
   }

   /// Whether a tick has found no later economic boundary passed (`economystate.caught_up`).
   bool economic_clock_caught_up() {
      auto data = get_row_by_account(EPOCH, EPOCH, "economystate"_n, "economystate"_n);
      if (data.empty()) return false;
      return epoch_abi_ser.binary_to_variant("economic_state", data, fixture_abi_yield_function())["caught_up"].as_bool();
   }

   /// Whether the economic grid has passed a boundary no tick has opened yet.
   bool economic_epoch_due() {
      auto data = get_row_by_account(EPOCH, EPOCH, "economystate"_n, "economystate"_n);
      if (data.empty()) return true;
      const auto state = epoch_abi_ser.binary_to_variant("economic_state", data, fixture_abi_yield_function());
      return control->head().block_time() >= state["next_epoch_start"].as<fc::time_point>();
   }

   /// The consensus epoch's current index (0 before the network starts).
   uint32_t consensus_epoch_index() {
      auto state = get_epoch_state_row();
      return state.is_null() ? 0 : state["current_epoch_index"].as<uint32_t>();
   }

   /// Open the next economic epoch -- the clock emissions run on. The first call also starts the
   /// network, which the economic clock waits for, and, unless the test pinned the start, anchors the
   /// economic grid at itself so a long setup does not leave the crank behind. Tests cross the economic
   /// boundary with produce_blocks before every call after the first.
   action_result advance_epoch_state(account_name signer = EPOCH) {
      if (consensus_epoch_index() == 0) {
         sysio_system::test_support::epoch_state::start_network(*this, epoch_abi_ser, EPOCH_CHAIN);
      }
      if (economic_epoch_index() == 0 && !economic_start_pinned) {
         auto r = push_seteconomy(economic_duration_sec(), tpsec(head_secs()));
         if (r != success()) return r;
      }
      return push_epoch_action(signer, "tickeconomy"_n, mvo()("epoch_index", economic_epoch_index() + 1));
   }

   /// How far ahead of the head block reach_the_grid leaves the boundary after the first tick: room for the
   /// transactions up to that tick, so it still finds the boundary ahead.
   static constexpr uint32_t REACHING_TICK_MARGIN_SEC = 5;

   /// The economic epoch the first tick after reach_the_grid opens: the clock's first payout that spends.
   static constexpr uint32_t FIRST_SPENDING_EPOCH = 2;

   /// Bring the economic clock to its grid before the test's first payout. A payout spends only once the clock had
   /// caught up before its tick, so this starts the grid one epoch, less REACHING_TICK_MARGIN_SEC, before now, opens
   /// the first economic epoch, which reaches the grid and spends nothing (before initt5 the gate holds it), and
   /// crosses the next boundary. The next advance_epoch_state then pays its own period, and all the blocks and duty
   /// counted before it.
   void reach_the_grid() {
      const uint32_t duration_sec = economic_duration_sec();
      BOOST_REQUIRE_EQUAL( success(),
                           seteconomy(duration_sec, tpsec(head_secs() + REACHING_TICK_MARGIN_SEC - duration_sec)) );
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      BOOST_REQUIRE( economic_clock_caught_up() );
      cross_economic_boundaries(1);
   }

   // Convenience: set epoch config only. The network start is deferred so each
   // test can decide whether to initt5 (and thus pass the emissions gate) or
   // exercise gate-block behavior. The first advance_epoch_state ALSO ticks the
   // first economic epoch, whose payepoch requires t5state, so initt5 must
   // precede any paying tick.
   void bootstrap_epoch() {
      BOOST_REQUIRE_EQUAL( success(), init_epoch_state() );
      produce_blocks(1);
   }

   // =============================================================================
   // opreg / epoch table readers
   // =============================================================================

   fc::variant get_opreg_operator(account_name account) {
      auto data = get_row_by_account(OPREG, OPREG, "operators"_n, account);
      if (data.empty()) return fc::variant();
      return opreg_abi_ser.binary_to_variant("operator_entry", data,
         fixture_abi_yield_function());
   }

   /// The outpost chain whose consensus epoch the fixture configures. It is not registered on sysio.chains: the
   /// fixture starts the network by writing the state the genesis leaves (`epoch_state::start_network`), and its
   /// consensus epoch never closes, so it owes no deliveries.
   static constexpr std::string_view EPOCH_CHAIN = "ETH";

   fc::variant get_epoch_state_row() {
      auto data = get_row_by_id(EPOCH, EPOCH, "epochstate"_n, fc::slug_name{EPOCH_CHAIN}.value);
      if (data.empty()) return fc::variant();
      return epoch_abi_ser.binary_to_variant("epoch_state", data,
         fixture_abi_yield_function());
   }

protected:
   action_result push_opreg_action(account_name signer, action_name act, const variant_object& data) {
      try {
         base_tester::push_action(OPREG, act, signer, data);
         return success();
      } catch (const fc::exception& ex) {
         return error(ex.top_message());
      }
   }

   action_result push_epoch_action(account_name signer, action_name act, const variant_object& data) {
      try {
         base_tester::push_action(EPOCH, act, signer, data);
         return success();
      } catch (const fc::exception& ex) {
         return error(ex.top_message());
      }
   }

   abi_serializer sysio_abi_ser;
   abi_serializer roa_abi_ser;
   abi_serializer token_abi_ser;
   abi_serializer opreg_abi_ser;
   abi_serializer epoch_abi_ser;
};

BOOST_AUTO_TEST_SUITE(sysio_emissions_tests)

// -----------------------------------------------------------------------------
// setinittime
// -----------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( setinittime_requires_sysio_auth, sysio_emissions_tester ) try {
   // setinittime requires sysio.system's authority (require_auth(get_self()))
   create_user_accounts({ "alice"_n });

   auto r = setinittime( "alice"_n, tpsec(head_secs()) );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "missing authority of sysio" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setinittime_singleton_write_and_reprotect, sysio_emissions_tester ) try {
   // First call should initialize the singleton, second call should be blocked.
   auto before = get_emission_state();
   BOOST_REQUIRE( before.is_null() );

   const uint32_t start = head_secs(); // must be > 0 to pass compute checks elsewhere
   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(start) ) );

   auto after = get_emission_state();
   BOOST_REQUIRE( !after.is_null() );
   BOOST_REQUIRE( after.is_object() );
   BOOST_REQUIRE_EQUAL( after["node_rewards_start"].as<time_point_sec>().sec_since_epoch(), start );

   auto r = setinittime( config::system_account_name, tpsec(start) );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "emission state already initialized" );
} FC_LOG_AND_RETHROW()

// -----------------------------------------------------------------------------
// addnodeowner
// -----------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( addnodeowner_requires_sysio_roa_auth, sysio_emissions_tester ) try {
   create_user_accounts({ "alice"_n, "nodeowner2"_n });

   auto r = addnodeowner( "alice"_n, "nodeowner2"_n, 1 );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "missing authority of sysio.roa" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( addnodeowner_rejects_invalid_tier, sysio_emissions_tester ) try {
   // Tier must be 1..3
   create_user_accounts({ "nodeowner3"_n });

   auto r1 = addnodeowner( ROA, "nodeowner3"_n, 0 );
   BOOST_REQUIRE( r1 != success() );
   require_substr( r1, "invalid tier" );

   auto r2 = addnodeowner( ROA, "nodeowner3"_n, 4 );
   BOOST_REQUIRE( r2 != success() );
   require_substr( r2, "invalid tier" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( addnodeowner_writes_expected_rows_for_each_tier, sysio_emissions_tester ) try {
   // Valid tiers should create a row in nodedist with expected allocations/durations.
   // Also verifies uniqueness constraint (account already exists).
   create_user_accounts({ "t1"_n, "t2"_n, "t3"_n });

   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "t1"_n, 1 ) );
   auto r1 = get_nodedist_row("t1"_n);
   BOOST_REQUIRE( !r1.is_null() );
   BOOST_REQUIRE_EQUAL( r1["account_name"].as<name>(), "t1"_n );
   BOOST_REQUIRE_EQUAL( r1["total_allocation"].as<asset>(), T1_ALLOCATION );
   BOOST_REQUIRE_EQUAL( r1["claimed"].as<asset>(), asset(0, WIRE_SYMBOL) );
   BOOST_REQUIRE_EQUAL( r1["total_duration"].as<uint32_t>(), T1_DURATION );

   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "t2"_n, 2 ) );
   auto r2 = get_nodedist_row("t2"_n);
   BOOST_REQUIRE( !r2.is_null() );
   BOOST_REQUIRE_EQUAL( r2["total_allocation"].as<asset>(), T2_ALLOCATION );
   BOOST_REQUIRE_EQUAL( r2["claimed"].as<asset>(), asset(0, WIRE_SYMBOL) );
   BOOST_REQUIRE_EQUAL( r2["total_duration"].as<uint32_t>(), T2_DURATION );

   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "t3"_n, 3 ) );
   auto r3 = get_nodedist_row("t3"_n);
   BOOST_REQUIRE( !r3.is_null() );
   BOOST_REQUIRE_EQUAL( r3["total_allocation"].as<asset>(), T3_ALLOCATION );
   BOOST_REQUIRE_EQUAL( r3["claimed"].as<asset>(), asset(0, WIRE_SYMBOL) );
   BOOST_REQUIRE_EQUAL( r3["total_duration"].as<uint32_t>(), T3_DURATION );

   auto dup = addnodeowner( ROA, "t3"_n, 3 );
   BOOST_REQUIRE( dup != success() );
   require_substr( dup, "account already registered" );
} FC_LOG_AND_RETHROW()

// -----------------------------------------------------------------------------
// Per-tier registration cap (T1=21, T2=84, T3=1000)
// -----------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( addnodeowner_t1_cap_rejects_22nd, sysio_emissions_tester ) try {
   // T1_MAX_NODE_OWNERS = 21. Register 21 successfully; 22nd must be rejected
   // with "t1 node owner cap reached". node_count_state singleton tracks the
   // running count.
   std::vector<account_name> names;
   const char digits[] = "abcdefghijklmnopqrstuvwxyz"; // sysio names: a-z
   for (uint32_t i = 0; i < 22; ++i) {
      std::string s = "nt1x";
      s += digits[i / 26];
      s += digits[i % 26];
      names.push_back(account_name(s));
   }
   create_accounts(names, false, false, false, true);
   produce_blocks(1);

   for (uint32_t i = 0; i < 21; ++i) {
      BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, names[i], 1 ) );
   }

   auto r = addnodeowner( ROA, names[21], 1 );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "t1 node owner cap reached" );

   // T2 / T3 still register: tier counts are independent.
   create_user_accounts({ "nt2caps"_n });
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "nt2caps"_n, 2 ) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( addnodeowner_invalid_tier_above_max, sysio_emissions_tester ) try {
   // Coverage for the upper-bound side of the tier check: tier 100 / 255
   // (uint8_t max) must fail "invalid tier" the same as 0 / 4 / 5.
   create_user_accounts({ "nthione"_n, "nthi255"_n });

   auto r100 = addnodeowner( ROA, "nthione"_n, 100 );
   BOOST_REQUIRE( r100 != success() );
   require_substr( r100, "invalid tier" );

   auto r255 = addnodeowner( ROA, "nthi255"_n, 255 );
   BOOST_REQUIRE( r255 != success() );
   require_substr( r255, "invalid tier" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( addnodeowner_increments_node_count_per_tier, sysio_emissions_tester ) try {
   // Verify the nodecount singleton updates correctly across mixed tiers and
   // that all three counters are independent.
   create_user_accounts({ "ncntt1a"_n, "ncntt1b"_n, "ncntt2a"_n, "ncntt3a"_n, "ncntt3b"_n });

   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "ncntt1a"_n, 1 ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "ncntt2a"_n, 2 ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "ncntt3a"_n, 3 ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "ncntt1b"_n, 1 ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "ncntt3b"_n, 3 ) );

   auto row = get_node_count_state();
   BOOST_REQUIRE( !row.is_null() );
   BOOST_REQUIRE_EQUAL( row["t1_count"].as<uint32_t>(), 2u );
   BOOST_REQUIRE_EQUAL( row["t2_count"].as<uint32_t>(), 1u );
   BOOST_REQUIRE_EQUAL( row["t3_count"].as<uint32_t>(), 2u );
} FC_LOG_AND_RETHROW()

// -----------------------------------------------------------------------------
// viewnodedist / claimnodedis
// -----------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( no_vesting_yet_start_in_future_blocks_claim, sysio_emissions_tester ) try {
   // If start time is in the future, elapsed==0 => claimable==0 and can_claim==false.
   create_user_accounts({ "nodefuture"_n });

   const uint32_t start_future = head_secs() + 10'000;
   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(start_future) ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "nodefuture"_n, 1 ) );

   auto info = viewnodedist( "nodefuture"_n );
   BOOST_REQUIRE_EQUAL(info.total_allocation, T1_ALLOCATION);
   BOOST_REQUIRE_EQUAL( info.claimed, asset(0, WIRE_SYMBOL) );
   BOOST_REQUIRE_EQUAL( info.claimable, asset(0, WIRE_SYMBOL) );
   BOOST_REQUIRE( !info.can_claim );

   const asset sys_before  = get_wire_balance(config::system_account_name);
   const asset user_before = get_wire_balance("nodefuture"_n);

   auto r = claimnodedis( "nodefuture"_n, "nodefuture"_n );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "claim amount below minimum threshold" );

   BOOST_REQUIRE_EQUAL( get_wire_balance(config::system_account_name), sys_before );
   BOOST_REQUIRE_EQUAL( get_wire_balance("nodefuture"_n), user_before );

   // Ensure claim did not mutate table
   auto row = get_nodedist_row("nodefuture"_n);
   BOOST_REQUIRE_EQUAL( row["claimed"].as<asset>(), asset(0, WIRE_SYMBOL) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( mid_vesting_claimable_grows_but_gate_blocks_until_min_threshold, sysio_emissions_tester ) try {
   create_user_accounts({ "nodemid"_n });

   // Use Tier 3 so MIN_CLAIMABLE is not reached quickly.
   // Only ~60s vested => claimable > 0 but still < MIN.
   const uint32_t now   = head_secs();
   const uint32_t start = now - 60;

   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(start) ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "nodemid"_n, 3 ) );

   auto info1 = viewnodedist( "nodemid"_n );
   BOOST_REQUIRE_EQUAL(info1.total_allocation, T3_ALLOCATION);
   BOOST_REQUIRE_EQUAL( info1.claimed, asset(0, WIRE_SYMBOL) );
   BOOST_REQUIRE( info1.claimable.get_amount() > 0 );
   BOOST_REQUIRE( info1.claimable.get_amount() < MIN_CLAIMABLE_AMOUNT );
   BOOST_REQUIRE( !info1.can_claim );

   // Move time forward a bit; claimable should increase but still stay below MIN.
   produce_blocks(200);

   auto info2 = viewnodedist( "nodemid"_n );
   BOOST_REQUIRE_EQUAL( info2.claimed, asset(0, WIRE_SYMBOL) );
   BOOST_REQUIRE( info2.claimable.get_amount() > info1.claimable.get_amount() );
   BOOST_REQUIRE( info2.claimable.get_amount() < MIN_CLAIMABLE_AMOUNT );
   BOOST_REQUIRE( !info2.can_claim );

   auto r = claimnodedis( "nodemid"_n, "nodemid"_n );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "claim amount below minimum threshold" );

} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( full_vesting_allows_claim_then_blocks_second_claim, sysio_emissions_tester ) try {
   // If elapsed >= duration, compute_node_claim clamps elapsed to duration and makes all remaining claimable.
   // Then claimnodedis should update claimed to equal total_allocation and block subsequent claims.
   create_user_accounts({ "nodefull"_n });

   const uint32_t start = head_secs() - (T1_DURATION + 10);
   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(start) ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "nodefull"_n, 1 ) );

   auto before = viewnodedist( "nodefull"_n );
   BOOST_REQUIRE_EQUAL(before.total_allocation, T1_ALLOCATION);
   BOOST_REQUIRE_EQUAL( before.claimed, asset(0, WIRE_SYMBOL) );
   BOOST_REQUIRE_EQUAL( before.claimable, before.total_allocation );
   BOOST_REQUIRE( before.can_claim );

   // Get initial $WIRE balance
   const asset sys_before  = get_wire_balance(config::system_account_name);
   const asset user_before = get_wire_balance("nodefull"_n);
   const asset expected    = before.claimable;

   BOOST_REQUIRE_EQUAL( success(), claimnodedis( "nodefull"_n, "nodefull"_n ) );
   produce_blocks(1);

   // Ensure sysio.token transfer succeeds.
   BOOST_REQUIRE_EQUAL( get_wire_balance("nodefull"_n), user_before + expected );
   BOOST_REQUIRE_EQUAL( get_wire_balance(config::system_account_name), sys_before - expected );

   auto row = get_nodedist_row("nodefull"_n);
   BOOST_REQUIRE_EQUAL( row["claimed"].as<asset>(), row["total_allocation"].as<asset>() );

   auto after = viewnodedist( "nodefull"_n );
   BOOST_REQUIRE_EQUAL( after.claimable, asset(0, WIRE_SYMBOL) );

   // Snapshot of balance before expected failure to claim.
   const asset sys_before2  = get_wire_balance(config::system_account_name);
   const asset user_before2 = get_wire_balance("nodefull"_n);

   auto r = claimnodedis( "nodefull"_n, "nodefull"_n );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "all node owner rewards already claimed" );

   // Ensure $WIRE balance didn't change after failed claim
   BOOST_REQUIRE_EQUAL( get_wire_balance("nodefull"_n), user_before2 );
   BOOST_REQUIRE_EQUAL( get_wire_balance(config::system_account_name), sys_before2 );

} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( claimnodedis_requires_self_auth, sysio_emissions_tester ) try {
   // claimnodedis requires_auth(account_name)
   create_user_accounts({ "alice"_n, "bob"_n });

   const uint32_t start = head_secs() - (T1_DURATION + 10);
   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(start) ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "alice"_n, 1 ) );

   auto r = claimnodedis( "bob"_n, "alice"_n );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "missing authority of alice" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( final_vesting_allows_small_final_remainder_below_min_threshold, sysio_emissions_tester ) try {
   create_user_accounts({ "nodesmall"_n });

   // Make vesting almost complete, but not quite:
   // elapsed = duration - 10 seconds (so first claim leaves a small remainder)
   const uint32_t now   = head_secs();
   const uint32_t start = now - (T1_DURATION - 10);

   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(start) ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "nodesmall"_n, 1 ) );

   // First claim: should be large and allowed (>= MIN)
   auto info_pre = viewnodedist( "nodesmall"_n );
   BOOST_REQUIRE_EQUAL( info_pre.claimed, asset(0, WIRE_SYMBOL) );
   BOOST_REQUIRE( info_pre.can_claim );
   BOOST_REQUIRE( info_pre.claimable.get_amount() >= MIN_CLAIMABLE_AMOUNT );

   const asset sys_before1  = get_wire_balance( config::system_account_name );
   const asset user_before1 = get_wire_balance( "nodesmall"_n );
   const asset claimed1     = info_pre.claimable;

   BOOST_REQUIRE_EQUAL( success(), claimnodedis( "nodesmall"_n, "nodesmall"_n ) );
   produce_blocks(1);

   auto row_after_first = get_nodedist_row( "nodesmall"_n );
   BOOST_REQUIRE( !row_after_first.is_null() );

   const auto claimed_after_first = row_after_first["claimed"].as<asset>();
   const auto total_after_first   = row_after_first["total_allocation"].as<asset>();

   BOOST_REQUIRE( claimed_after_first > asset(0, WIRE_SYMBOL) );
   BOOST_REQUIRE( claimed_after_first < total_after_first );

   BOOST_REQUIRE_EQUAL( get_wire_balance("nodesmall"_n), user_before1 + claimed1 );
   BOOST_REQUIRE_EQUAL( get_wire_balance(config::system_account_name), sys_before1 - claimed1 );

   // Advance past the remaining ~10 seconds to reach full vesting.
   // (Assuming 0.5s block interval; 25 blocks ~ 12.5s)
   produce_blocks(25);

   // Final remainder: should be >0 but < MIN, and allowed because elapsed == duration.
   auto info_final = viewnodedist( "nodesmall"_n );
   BOOST_REQUIRE( info_final.can_claim );
   BOOST_REQUIRE( info_final.claimable.get_amount() > 0 );
   BOOST_REQUIRE( info_final.claimable.get_amount() < MIN_CLAIMABLE_AMOUNT );

   const asset sys_before2  = get_wire_balance( config::system_account_name );
   const asset user_before2 = get_wire_balance( "nodesmall"_n );
   const asset remainder    = info_final.claimable;

   BOOST_REQUIRE_EQUAL( success(), claimnodedis( "nodesmall"_n, "nodesmall"_n ) );
   produce_blocks(1);

   BOOST_REQUIRE_EQUAL( get_wire_balance("nodesmall"_n), user_before2 + remainder );
   BOOST_REQUIRE_EQUAL( get_wire_balance(config::system_account_name), sys_before2 - remainder );

   // Table shows fully claimed.
   auto row = get_nodedist_row( "nodesmall"_n );
   BOOST_REQUIRE( !row.is_null() );
   BOOST_REQUIRE_EQUAL( row["claimed"].as<asset>(), row["total_allocation"].as<asset>() );

} FC_LOG_AND_RETHROW()

// -----------------------------------------------------------------------------
// sysio.roa::forcereg wiring -> inline sysio.system::addnodeowner
// -----------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( forcereg_inlines_addnodeowner_and_writes_nodedist, sysio_emissions_tester ) try {
   // forcereg should inline sysio.system::addnodeowner under sysio.roa authority,
   // resulting in a nodedist row for the registered owner.
   create_user_accounts({ "emissinline"_n });

   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(head_secs()) ) );

   auto trace = forcereg_trace( ROA, "emissinline"_n, 1 );
   BOOST_REQUIRE(trace);
   BOOST_REQUIRE(!trace->except);

   bool saw_inline = false;
   for (const auto& at : trace->action_traces) {
      if (at.receiver == config::system_account_name &&
          at.act.account == config::system_account_name &&
          at.act.name == "addnodeowner"_n) {
         saw_inline = true;
         break;
      }
   }
   BOOST_REQUIRE( saw_inline );

   auto row = get_nodedist_row("emissinline"_n);
   BOOST_REQUIRE( !row.is_null() );
   BOOST_REQUIRE_EQUAL( row["account_name"].as<name>(), "emissinline"_n );
   BOOST_REQUIRE_EQUAL( row["total_allocation"].as<asset>(), T1_ALLOCATION );
   BOOST_REQUIRE_EQUAL( row["claimed"].as<asset>(), asset(0, WIRE_SYMBOL) );
   BOOST_REQUIRE_EQUAL( row["total_duration"].as<uint32_t>(), T1_DURATION );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( forcereg_duplicate_is_blocked_by_roa, sysio_emissions_tester ) try {
   // ROA maintains its own registration table; calling forcereg twice should fail in ROA.
   // We also advance blocks to avoid duplicate-trx-id issues due to identical TAPOS.
   create_user_accounts({ "emissdup"_n });

   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(head_secs()) ) );

   auto t1 = forcereg_trace( ROA, "emissdup"_n, 1 );
   BOOST_REQUIRE(t1);
   BOOST_REQUIRE(!t1->except);

   // Avoid "Duplicate transaction" by moving TAPOS window forward.
   produce_blocks(2);

   // Expected ROA error message (per sysio.roa contract).
   BOOST_REQUIRE_EXCEPTION(
      forcereg_trace( ROA, "emissdup"_n, 1 ),
      sysio_assert_message_exception,
      sysio_assert_message_is("This account is already registered.")
   );
} FC_LOG_AND_RETHROW()

// -----------------------------------------------------------------------------
// Error paths: missing prerequisites
// -----------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( claimnodedis_fails_before_setinittime, sysio_emissions_tester ) try {
   create_user_accounts({ "nodenostart"_n });
   // Add node owner without calling setinittime first
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "nodenostart"_n, 1 ) );

   auto r = claimnodedis( "nodenostart"_n, "nodenostart"_n );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "emission state not initialized" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( viewnodedist_fails_before_setinittime, sysio_emissions_tester ) try {
   create_user_accounts({ "nodenoview"_n });
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "nodenoview"_n, 2 ) );

   // viewnodedist should throw — we catch the assert
   BOOST_REQUIRE_EXCEPTION(
      viewnodedist( "nodenoview"_n ),
      sysio_assert_message_exception,
      sysio_assert_message_is("emission state not initialized")
   );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( claimnodedis_fails_for_nonexistent_account, sysio_emissions_tester ) try {
   create_user_accounts({ "nobody"_n });
   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(head_secs()) ) );

   auto r = claimnodedis( "nobody"_n, "nobody"_n );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "account is not a node owner" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( viewnodedist_fails_for_nonexistent_account, sysio_emissions_tester ) try {
   create_user_accounts({ "nobody2"_n });
   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(head_secs()) ) );

   BOOST_REQUIRE_EXCEPTION(
      viewnodedist( "nobody2"_n ),
      sysio_assert_message_exception,
      sysio_assert_message_is("account is not a node owner")
   );
} FC_LOG_AND_RETHROW()

// -----------------------------------------------------------------------------
// Mid-vesting partial claim (above MIN threshold)
// -----------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( mid_vesting_claim_above_min_succeeds, sysio_emissions_tester ) try {
   // T1: 7.5M WIRE over 12 months. After ~50% elapsed, claimable ~3.75M WIRE >> MIN (10 WIRE).
   create_user_accounts({ "nodehalf"_n });

   const uint32_t half_elapsed = T1_DURATION / 2;
   const uint32_t start = head_secs() - half_elapsed;

   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(start) ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "nodehalf"_n, 1 ) );

   auto info = viewnodedist( "nodehalf"_n );
   BOOST_REQUIRE( info.can_claim );
   BOOST_REQUIRE( info.claimable.get_amount() >= MIN_CLAIMABLE_AMOUNT );
   // Approximately half of T1_ALLOCATION
   BOOST_REQUIRE( info.claimable.get_amount() > T1_ALLOCATION.get_amount() / 3 );
   BOOST_REQUIRE( info.claimable.get_amount() < T1_ALLOCATION.get_amount() * 2 / 3 );

   const asset sys_before  = get_wire_balance(config::system_account_name);
   const asset user_before = get_wire_balance("nodehalf"_n);
   const asset expected    = info.claimable;

   BOOST_REQUIRE_EQUAL( success(), claimnodedis( "nodehalf"_n, "nodehalf"_n ) );
   produce_blocks(1);

   // Token transfer succeeded
   BOOST_REQUIRE_EQUAL( get_wire_balance("nodehalf"_n), user_before + expected );
   BOOST_REQUIRE_EQUAL( get_wire_balance(config::system_account_name), sys_before - expected );

   // Table updated correctly
   auto row = get_nodedist_row("nodehalf"_n);
   BOOST_REQUIRE_EQUAL( row["claimed"].as<asset>(), expected );
   BOOST_REQUIRE( row["claimed"].as<asset>() < row["total_allocation"].as<asset>() );
} FC_LOG_AND_RETHROW()

// -----------------------------------------------------------------------------
// Multiple sequential partial claims
// -----------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( multiple_sequential_partial_claims, sysio_emissions_tester ) try {
   // Claim at 25%, 50%, 75%, and 100% of vesting — all should succeed,
   // and cumulative claimed should equal total_allocation at the end.
   create_user_accounts({ "nodeseq"_n });

   // Start T1 at 25% elapsed
   const uint32_t quarter = T1_DURATION / 4;
   const uint32_t start = head_secs() - quarter;

   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(start) ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "nodeseq"_n, 1 ) );

   int64_t total_claimed = 0;

   // Claim 1: at ~25% vesting
   auto info1 = viewnodedist( "nodeseq"_n );
   BOOST_REQUIRE( info1.can_claim );
   BOOST_REQUIRE( info1.claimable.get_amount() > 0 );

   BOOST_REQUIRE_EQUAL( success(), claimnodedis( "nodeseq"_n, "nodeseq"_n ) );
   produce_blocks(1);
   total_claimed += info1.claimable.get_amount();

   auto row1 = get_nodedist_row("nodeseq"_n);
   BOOST_REQUIRE_EQUAL( row1["claimed"].as<asset>().get_amount(), total_claimed );

   // Advance another ~25% of duration
   produce_block( fc::seconds(quarter) );

   // Claim 2: at ~50% vesting
   auto info2 = viewnodedist( "nodeseq"_n );
   BOOST_REQUIRE( info2.can_claim );
   BOOST_REQUIRE( info2.claimable.get_amount() > 0 );

   BOOST_REQUIRE_EQUAL( success(), claimnodedis( "nodeseq"_n, "nodeseq"_n ) );
   produce_blocks(1);
   total_claimed += info2.claimable.get_amount();

   auto row2 = get_nodedist_row("nodeseq"_n);
   BOOST_REQUIRE_EQUAL( row2["claimed"].as<asset>().get_amount(), total_claimed );

   // Advance past full duration
   produce_block( fc::seconds(T1_DURATION) );

   // Claim 3: final claim at 100% vesting
   auto info3 = viewnodedist( "nodeseq"_n );
   BOOST_REQUIRE( info3.can_claim );
   BOOST_REQUIRE( info3.claimable.get_amount() > 0 );

   BOOST_REQUIRE_EQUAL( success(), claimnodedis( "nodeseq"_n, "nodeseq"_n ) );
   produce_blocks(1);
   total_claimed += info3.claimable.get_amount();

   // After full vesting + final claim, total claimed == total allocation
   auto row3 = get_nodedist_row("nodeseq"_n);
   BOOST_REQUIRE_EQUAL( row3["claimed"].as<asset>(), row3["total_allocation"].as<asset>() );
   BOOST_REQUIRE_EQUAL( total_claimed, T1_ALLOCATION.get_amount() );

   // Subsequent claim should fail
   auto r = claimnodedis( "nodeseq"_n, "nodeseq"_n );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "all node owner rewards already claimed" );
} FC_LOG_AND_RETHROW()

// -----------------------------------------------------------------------------
// Tier-specific full claim flows (T2 and T3)
// -----------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( tier2_full_vesting_claim, sysio_emissions_tester ) try {
   create_user_accounts({ "nodet2"_n });

   const uint32_t start = head_secs() - (T2_DURATION + 10);
   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(start) ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "nodet2"_n, 2 ) );

   auto info = viewnodedist( "nodet2"_n );
   BOOST_REQUIRE_EQUAL( info.total_allocation, T2_ALLOCATION );
   BOOST_REQUIRE_EQUAL( info.claimable, T2_ALLOCATION );
   BOOST_REQUIRE( info.can_claim );

   const asset user_before = get_wire_balance("nodet2"_n);
   BOOST_REQUIRE_EQUAL( success(), claimnodedis( "nodet2"_n, "nodet2"_n ) );
   produce_blocks(1);

   BOOST_REQUIRE_EQUAL( get_wire_balance("nodet2"_n), user_before + T2_ALLOCATION );

   auto row = get_nodedist_row("nodet2"_n);
   BOOST_REQUIRE_EQUAL( row["claimed"].as<asset>(), T2_ALLOCATION );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( tier3_full_vesting_claim, sysio_emissions_tester ) try {
   create_user_accounts({ "nodet3"_n });

   const uint32_t start = head_secs() - (T3_DURATION + 10);
   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(start) ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "nodet3"_n, 3 ) );

   auto info = viewnodedist( "nodet3"_n );
   BOOST_REQUIRE_EQUAL( info.total_allocation, T3_ALLOCATION );
   BOOST_REQUIRE_EQUAL( info.claimable, T3_ALLOCATION );
   BOOST_REQUIRE( info.can_claim );

   const asset user_before = get_wire_balance("nodet3"_n);
   BOOST_REQUIRE_EQUAL( success(), claimnodedis( "nodet3"_n, "nodet3"_n ) );
   produce_blocks(1);

   BOOST_REQUIRE_EQUAL( get_wire_balance("nodet3"_n), user_before + T3_ALLOCATION );

   auto row = get_nodedist_row("nodet3"_n);
   BOOST_REQUIRE_EQUAL( row["claimed"].as<asset>(), T3_ALLOCATION );
} FC_LOG_AND_RETHROW()

// -----------------------------------------------------------------------------
// Linear vesting precision
// -----------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( linear_vesting_precision_at_known_fraction, sysio_emissions_tester ) try {
   // Verify exact vested amount at 1/4 of T1 duration.
   // Expected: T1_ALLOCATION * (T1_DURATION/4) / T1_DURATION = T1_ALLOCATION / 4
   create_user_accounts({ "nodeprec"_n });

   const uint32_t quarter = T1_DURATION / 4;
   const uint32_t start = head_secs() - quarter;

   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(start) ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "nodeprec"_n, 1 ) );

   auto info = viewnodedist( "nodeprec"_n );

   // Expected vested: total_amount * quarter / T1_DURATION
   // Use __int128 for precision matching
   __int128 expected_vested = static_cast<__int128>(T1_ALLOCATION.get_amount()) *
                              static_cast<__int128>(quarter) / T1_DURATION;
   int64_t expected = static_cast<int64_t>(expected_vested);

   // claimable == expected (within 1 subunit tolerance for block time rounding)
   int64_t diff = info.claimable.get_amount() - expected;
   // Block time can advance slightly beyond quarter, so claimable >= expected
   BOOST_REQUIRE( diff >= 0 );
   // But not by more than a few seconds' worth of vesting
   // T1: 7.5M WIRE over ~31M seconds ≈ 0.24 WIRE/sec ≈ 24000000 subunits/sec
   // Allow up to 5 seconds of drift
   int64_t per_sec = T1_ALLOCATION.get_amount() / T1_DURATION;
   BOOST_REQUIRE( diff <= per_sec * 5 );
} FC_LOG_AND_RETHROW()

// -----------------------------------------------------------------------------
// Token balance conservation across claims
// -----------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( token_conservation_across_claims, sysio_emissions_tester ) try {
   // After any claim, sysio_loss == user_gain == claimable amount
   create_user_accounts({ "nodecons"_n });

   const uint32_t third = T1_DURATION / 3;
   const uint32_t start = head_secs() - third;

   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(start) ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "nodecons"_n, 1 ) );

   // Claim 1
   auto info1 = viewnodedist( "nodecons"_n );
   BOOST_REQUIRE( info1.can_claim );

   asset sys_before  = get_wire_balance(config::system_account_name);
   asset user_before = get_wire_balance("nodecons"_n);

   BOOST_REQUIRE_EQUAL( success(), claimnodedis( "nodecons"_n, "nodecons"_n ) );
   produce_blocks(1);

   asset sys_after  = get_wire_balance(config::system_account_name);
   asset user_after = get_wire_balance("nodecons"_n);

   // Conservation: sysio lost == user gained == claimable
   asset sysio_loss = sys_before - sys_after;
   asset user_gain  = user_after - user_before;
   BOOST_REQUIRE_EQUAL( sysio_loss, user_gain );
   BOOST_REQUIRE_EQUAL( sysio_loss, info1.claimable );

   // Advance to full vesting and claim remainder
   produce_block( fc::seconds(T1_DURATION) );

   auto info2 = viewnodedist( "nodecons"_n );
   BOOST_REQUIRE( info2.can_claim );

   sys_before  = get_wire_balance(config::system_account_name);
   user_before = get_wire_balance("nodecons"_n);

   BOOST_REQUIRE_EQUAL( success(), claimnodedis( "nodecons"_n, "nodecons"_n ) );
   produce_blocks(1);

   sys_after  = get_wire_balance(config::system_account_name);
   user_after = get_wire_balance("nodecons"_n);

   sysio_loss = sys_before - sys_after;
   user_gain  = user_after - user_before;
   BOOST_REQUIRE_EQUAL( sysio_loss, user_gain );
   BOOST_REQUIRE_EQUAL( sysio_loss, info2.claimable );

   // Total user balance should be exactly T1_ALLOCATION
   auto row = get_nodedist_row("nodecons"_n);
   BOOST_REQUIRE_EQUAL( row["claimed"].as<asset>(), T1_ALLOCATION );
} FC_LOG_AND_RETHROW()

// -----------------------------------------------------------------------------
// setemitcfg
// -----------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( setemitcfg_requires_sysio_auth, sysio_emissions_tester ) try {
   create_user_accounts({ "alice"_n });

   auto cfg = mvo()
      ("t1_allocation", int64_t(1)) ("t2_allocation", int64_t(1)) ("t3_allocation", int64_t(1))
      ("t1_duration", uint32_t(1))  ("t2_duration", uint32_t(1))  ("t3_duration", uint32_t(1))
      ("min_claimable", int64_t(0))
      ("t5_distributable", int64_t(1)) ("t5_floor", int64_t(0))
      ("target_annual_decay_bps", uint16_t(6940))
      ("annual_initial_emission", int64_t(1)) ("annual_max_emission", int64_t(1)) ("annual_min_emission", int64_t(0))
      ("compute_bps", uint16_t(10000)) ("capex_bps", uint16_t(0)) ("governance_bps", uint16_t(0))
      ("producer_bps", uint16_t(5000)) ("batch_op_bps", uint16_t(5000))
      ("standby_end_rank", uint32_t(28))("standby_bps", T_STANDBY_BPS)
      ("epoch_log_retention_count", uint32_t(8640))("pay_cadence_epochs", uint16_t(1));

   auto r = setemitcfg("alice"_n, cfg);
   BOOST_REQUIRE( r != success() );
   require_substr( r, "missing authority of sysio" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_rejects_bad_category_bps, sysio_emissions_tester ) try {
   // compute + capex + governance must be <= 10000 (the remainder is the
   // unallocated remainder retained in the treasury).
   auto cfg = mvo()
      ("t1_allocation", int64_t(1)) ("t2_allocation", int64_t(1)) ("t3_allocation", int64_t(1))
      ("t1_duration", uint32_t(1))  ("t2_duration", uint32_t(1))  ("t3_duration", uint32_t(1))
      ("min_claimable", int64_t(0))
      ("t5_distributable", int64_t(1)) ("t5_floor", int64_t(0))
      ("target_annual_decay_bps", uint16_t(6940))
      ("annual_initial_emission", int64_t(1)) ("annual_max_emission", int64_t(1)) ("annual_min_emission", int64_t(0))
      ("compute_bps", uint16_t(5000)) ("capex_bps", uint16_t(4000)) ("governance_bps", uint16_t(2000))
      ("producer_bps", uint16_t(5000)) ("batch_op_bps", uint16_t(5000))
      ("standby_end_rank", uint32_t(28))("standby_bps", T_STANDBY_BPS)
      ("epoch_log_retention_count", uint32_t(8640))("pay_cadence_epochs", uint16_t(1));

   auto r = setemitcfg(config::system_account_name, cfg);
   BOOST_REQUIRE( r != success() );
   require_substr( r, "compute + capex + governance BPS must be <= 10000" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_rejects_bad_compute_subsplit, sysio_emissions_tester ) try {
   auto cfg = mvo()
      ("t1_allocation", int64_t(1)) ("t2_allocation", int64_t(1)) ("t3_allocation", int64_t(1))
      ("t1_duration", uint32_t(1))  ("t2_duration", uint32_t(1))  ("t3_duration", uint32_t(1))
      ("min_claimable", int64_t(0))
      ("t5_distributable", int64_t(1)) ("t5_floor", int64_t(0))
      ("target_annual_decay_bps", uint16_t(6940))
      ("annual_initial_emission", int64_t(1)) ("annual_max_emission", int64_t(1)) ("annual_min_emission", int64_t(0))
      ("compute_bps", uint16_t(4000)) ("capex_bps", uint16_t(2000)) ("governance_bps", uint16_t(1000))
      ("producer_bps", uint16_t(6000)) ("batch_op_bps", uint16_t(3000))
      ("standby_end_rank", uint32_t(28))("standby_bps", T_STANDBY_BPS)
      ("epoch_log_retention_count", uint32_t(8640))("pay_cadence_epochs", uint16_t(1));

   auto r = setemitcfg(config::system_account_name, cfg);
   BOOST_REQUIRE( r != success() );
   require_substr( r, "compute sub-split BPS must sum to 10000" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_rejects_zero_duration, sysio_emissions_tester ) try {
   auto cfg = mvo()
      ("t1_allocation", int64_t(1)) ("t2_allocation", int64_t(1)) ("t3_allocation", int64_t(1))
      ("t1_duration", uint32_t(0))  ("t2_duration", uint32_t(1))  ("t3_duration", uint32_t(1))
      ("min_claimable", int64_t(0))
      ("t5_distributable", int64_t(1)) ("t5_floor", int64_t(0))
      ("target_annual_decay_bps", uint16_t(6940))
      ("annual_initial_emission", int64_t(1)) ("annual_max_emission", int64_t(1)) ("annual_min_emission", int64_t(0))
      ("compute_bps", uint16_t(4000)) ("capex_bps", uint16_t(2000)) ("governance_bps", uint16_t(1000))
      ("producer_bps", uint16_t(7000)) ("batch_op_bps", uint16_t(3000))
      ("standby_end_rank", uint32_t(28))("standby_bps", T_STANDBY_BPS)
      ("epoch_log_retention_count", uint32_t(8640))("pay_cadence_epochs", uint16_t(1));

   auto r = setemitcfg(config::system_account_name, cfg);
   BOOST_REQUIRE( r != success() );
   require_substr( r, "t1_duration must be positive" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_rejects_invalid_decay_target, sysio_emissions_tester ) try {
   // target_annual_decay_bps must be in (0, 10000]; both extremes rejected.
   auto build_cfg = [&](uint16_t target_bps) {
      return mvo()
         ("t1_allocation", int64_t(1)) ("t2_allocation", int64_t(1)) ("t3_allocation", int64_t(1))
         ("t1_duration", uint32_t(1))  ("t2_duration", uint32_t(1))  ("t3_duration", uint32_t(1))
         ("min_claimable", int64_t(0))
         ("t5_distributable", int64_t(1)) ("t5_floor", int64_t(0))
         ("target_annual_decay_bps", target_bps)
         ("annual_initial_emission", int64_t(1)) ("annual_max_emission", int64_t(1)) ("annual_min_emission", int64_t(0))
         ("compute_bps", uint16_t(4000)) ("capex_bps", uint16_t(2000)) ("governance_bps", uint16_t(1000))
         ("producer_bps", uint16_t(7000)) ("batch_op_bps", uint16_t(3000))
         ("standby_end_rank", uint32_t(28))("standby_bps", T_STANDBY_BPS)
         ("epoch_log_retention_count", uint32_t(8640))("pay_cadence_epochs", uint16_t(1));
   };

   auto r0 = setemitcfg(config::system_account_name, build_cfg(0));
   BOOST_REQUIRE( r0 != success() );
   require_substr( r0, "target_annual_decay_bps must be in (0, 10000]" );

   auto r_high = setemitcfg(config::system_account_name, build_cfg(10001));
   BOOST_REQUIRE( r_high != success() );
   require_substr( r_high, "target_annual_decay_bps must be in (0, 10000]" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_rejects_round_to_zero_per_epoch, sysio_emissions_tester ) try {
   // Annual values that scale to 0 at the canonical epoch_duration_sec would
   // silently disable emissions (gate sees emission_amount = 0 and blocks
   // every advance). With the test fixture's 60-sec epoch, annual values
   // below SECONDS_PER_YEAR/60 = 525600 round down to 0; the contract must
   // reject such configs at setemitcfg time.
   auto build_cfg = [&](int64_t annual_initial) {
      return mvo()
         ("t1_allocation", T1_ALLOCATION.get_amount())
         ("t2_allocation", T2_ALLOCATION.get_amount())
         ("t3_allocation", T3_ALLOCATION.get_amount())
         ("t1_duration", T1_DURATION) ("t2_duration", T2_DURATION) ("t3_duration", T3_DURATION)
         ("min_claimable", MIN_CLAIMABLE_AMOUNT)
         ("t5_distributable", T5_DISTRIBUTABLE) ("t5_floor", int64_t(125000000000000000LL))
         ("target_annual_decay_bps", TARGET_ANNUAL_DECAY_BPS)
         ("annual_initial_emission", annual_initial)
         ("annual_max_emission", ANNUAL_MAX_EMISSION)
         ("annual_min_emission", int64_t(0))
         ("compute_bps", COMPUTE_BPS)
         ("capex_bps", CAPEX_BPS) ("governance_bps", uint16_t(1000))
         ("producer_bps", PRODUCER_BPS) ("batch_op_bps", uint16_t(3000))
         ("standby_end_rank", T_STANDBY_END_RANK)("standby_bps", T_STANDBY_BPS)
         ("epoch_log_retention_count", uint32_t(8640))("pay_cadence_epochs", uint16_t(1));
   };

   // annual_initial = 1 scales to 0 at 60s -> reject.
   auto r_tiny = setemitcfg(config::system_account_name, build_cfg(int64_t(1)));
   BOOST_REQUIRE( r_tiny != success() );
   require_substr( r_tiny, "annual_initial_emission per-epoch share rounds to 0" );

   // annual_initial = SECONDS_PER_YEAR/60 - 1 still rounds to 0.
   auto r_just_under = setemitcfg(config::system_account_name,
                                   build_cfg(int64_t(SECONDS_PER_YEAR / 60 - 1)));
   BOOST_REQUIRE( r_just_under != success() );
   require_substr( r_just_under, "annual_initial_emission per-epoch share rounds to 0" );

   // SECONDS_PER_YEAR/60 scales to exactly 1 -- accepted.
   BOOST_REQUIRE_EQUAL( success(),
      setemitcfg(config::system_account_name, build_cfg(int64_t(SECONDS_PER_YEAR / 60))) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_rejects_bad_standby_rank, sysio_emissions_tester ) try {
   auto cfg = mvo()
      ("t1_allocation", int64_t(1)) ("t2_allocation", int64_t(1)) ("t3_allocation", int64_t(1))
      ("t1_duration", uint32_t(1))  ("t2_duration", uint32_t(1))  ("t3_duration", uint32_t(1))
      ("min_claimable", int64_t(0))
      ("t5_distributable", int64_t(1)) ("t5_floor", int64_t(0))
      ("target_annual_decay_bps", uint16_t(6940))
      ("annual_initial_emission", int64_t(1)) ("annual_max_emission", int64_t(1)) ("annual_min_emission", int64_t(0))
      ("compute_bps", uint16_t(4000)) ("capex_bps", uint16_t(2000)) ("governance_bps", uint16_t(1000))
      ("producer_bps", uint16_t(7000)) ("batch_op_bps", uint16_t(3000))
      ("standby_end_rank", uint32_t(21))("standby_bps", T_STANDBY_BPS)
      ("epoch_log_retention_count", uint32_t(8640))("pay_cadence_epochs", uint16_t(1));

   auto r = setemitcfg(config::system_account_name, cfg);
   BOOST_REQUIRE( r != success() );
   require_substr( r, "standby_end_rank must be >= standby_start_rank" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_rejects_standby_rank_over_cap, sysio_emissions_tester ) try {
   // Upper cap on standby_end_rank bounds inline-action count in payepoch.
   auto cfg = mvo()
      ("t1_allocation", int64_t(1)) ("t2_allocation", int64_t(1)) ("t3_allocation", int64_t(1))
      ("t1_duration", uint32_t(1))  ("t2_duration", uint32_t(1))  ("t3_duration", uint32_t(1))
      ("min_claimable", int64_t(0))
      ("t5_distributable", int64_t(1)) ("t5_floor", int64_t(0))
      ("target_annual_decay_bps", uint16_t(6940))
      ("annual_initial_emission", int64_t(1)) ("annual_max_emission", int64_t(1)) ("annual_min_emission", int64_t(0))
      ("compute_bps", uint16_t(4000)) ("capex_bps", uint16_t(2000)) ("governance_bps", uint16_t(1000))
      ("producer_bps", uint16_t(7000)) ("batch_op_bps", uint16_t(3000))
      ("standby_end_rank", uint32_t(101))("standby_bps", T_STANDBY_BPS)
      ("epoch_log_retention_count", uint32_t(8640))("pay_cadence_epochs", uint16_t(1));

   auto r = setemitcfg(config::system_account_name, cfg);
   BOOST_REQUIRE( r != success() );
   require_substr( r, "standby_end_rank exceeds safety cap" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_rejects_standby_bps_over_full, sysio_emissions_tester ) try {
   // The retainer is a slice of the producer pool; more than the whole pool is a typo.
   auto cfg = mvo(default_emit_cfg(uint16_t(1)))("standby_bps", uint16_t(10001));
   auto r = setemitcfg(config::system_account_name, cfg);
   BOOST_REQUIRE( r != success() );
   require_substr( r, "standby_bps must be <= 10000" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setinittime_rejects_epoch_zero, sysio_emissions_tester ) try {
   // time_point_sec{} default-constructs to epoch 0; accepting it would brick
   // claim paths permanently via compute_node_claim's start_secs > 0 guard.
   auto r = setinittime( config::system_account_name, tpsec(0) );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "node_rewards_start must be non-zero" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_reconfigurable, sysio_emissions_tester ) try {
   // Change allocation mid-stream; new node owner gets new amount
   auto cfg = mvo()
      ("t1_allocation", int64_t(999000000000))  // much smaller than default
      ("t2_allocation", int64_t(1000000000000000))
      ("t3_allocation", int64_t(100000000000000))
      ("t1_duration", uint32_t(12u * 30u * 24u * 3600u))
      ("t2_duration", uint32_t(24u * 30u * 24u * 3600u))
      ("t3_duration", uint32_t(36u * 30u * 24u * 3600u))
      ("min_claimable", int64_t(10000000000))
      ("t5_distributable", int64_t(375000000000000000LL))
      ("t5_floor", int64_t(125000000000000000LL))
      ("target_annual_decay_bps", uint16_t(6940))
      ("annual_initial_emission", int64_t(563150000000000LL * 365))
      ("annual_max_emission", int64_t(3000000000000000LL * 365))
      ("annual_min_emission", int64_t(100000000000000LL * 365))
      ("compute_bps", uint16_t(4000))
      ("capex_bps", uint16_t(2000))
      ("governance_bps", uint16_t(1000))
      ("producer_bps", uint16_t(7000))
      ("batch_op_bps", uint16_t(3000))
      ("standby_end_rank", uint32_t(28))("standby_bps", T_STANDBY_BPS)
      ("epoch_log_retention_count", uint32_t(8640))("pay_cadence_epochs", uint16_t(1));

   BOOST_REQUIRE_EQUAL( success(), setemitcfg(config::system_account_name, cfg) );

   // Register a tier-1 node owner after reconfiguration
   create_user_accounts({ "newt1"_n });
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "newt1"_n, 1 ) );

   auto row = get_nodedist_row("newt1"_n);
   BOOST_REQUIRE( !row.is_null() );
   BOOST_REQUIRE_EQUAL( row["total_allocation"].as<asset>(), asset(999000000000, WIRE_SYMBOL) );
} FC_LOG_AND_RETHROW()

// -----------------------------------------------------------------------------
// viewemitcfg
// -----------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( viewemitcfg_returns_current_config, sysio_emissions_tester ) try {
   // Default config was set in constructor; verify viewemitcfg returns it
   auto cfg = viewemitcfg();
   BOOST_REQUIRE_EQUAL( cfg.t1_allocation, T1_ALLOCATION.get_amount() );
   BOOST_REQUIRE_EQUAL( cfg.t2_allocation, T2_ALLOCATION.get_amount() );
   BOOST_REQUIRE_EQUAL( cfg.t3_allocation, T3_ALLOCATION.get_amount() );
   BOOST_REQUIRE_EQUAL( cfg.t1_duration, T1_DURATION );
   BOOST_REQUIRE_EQUAL( cfg.t2_duration, T2_DURATION );
   BOOST_REQUIRE_EQUAL( cfg.t3_duration, T3_DURATION );
   BOOST_REQUIRE_EQUAL( cfg.min_claimable, MIN_CLAIMABLE_AMOUNT );
   BOOST_REQUIRE_EQUAL( cfg.t5_distributable, T5_DISTRIBUTABLE );
   BOOST_REQUIRE_EQUAL( cfg.target_annual_decay_bps, TARGET_ANNUAL_DECAY_BPS );
   BOOST_REQUIRE_EQUAL( cfg.annual_initial_emission, ANNUAL_INITIAL_EMISSION );
   BOOST_REQUIRE_EQUAL( cfg.annual_max_emission, ANNUAL_MAX_EMISSION );
   BOOST_REQUIRE_EQUAL( cfg.annual_min_emission, ANNUAL_MIN_EMISSION );
   BOOST_REQUIRE_EQUAL( cfg.compute_bps, COMPUTE_BPS );
   BOOST_REQUIRE_EQUAL( cfg.capex_bps, CAPEX_BPS );
   BOOST_REQUIRE_EQUAL( cfg.governance_bps, uint16_t(1000) );
   BOOST_REQUIRE_EQUAL( cfg.producer_bps, PRODUCER_BPS );
   BOOST_REQUIRE_EQUAL( cfg.batch_op_bps, uint16_t(3000) );
   BOOST_REQUIRE_EQUAL( cfg.standby_end_rank, T_STANDBY_END_RANK );
   BOOST_REQUIRE_EQUAL( cfg.standby_bps, T_STANDBY_BPS );
} FC_LOG_AND_RETHROW()

/// The view actions exist to be called through clio --read / send_read_only_transaction, so they
/// must execute inside a read-only transaction.
///
/// This is the regression for "cannot store a KV record when executing a readonly transaction".
/// The dispatcher instantiates system_contract as a temporary and destroys it the moment the
/// action returns; while sysio_global_state was a plain kv::global written unconditionally from
/// ~system_contract(), that destructor issued a kv_set on EVERY action and the chain refused it
/// here. The failure appeared only on the success path -- viewnodedist with a bad account still
/// reported "account is not a node owner", because sysio::check traps before the destructor runs.
/// With kv::cached_global the write happens only when an action actually mutated the global, so a
/// query issues none.
BOOST_FIXTURE_TEST_CASE( view_actions_execute_in_readonly_transaction, sysio_emissions_tester ) try {
   auto trace = push_system_action_readonly( "viewemitcfg"_n, mvo() );
   BOOST_REQUIRE( trace );
   if ( trace->except ) BOOST_FAIL( trace->except->to_detail_string() );
   BOOST_REQUIRE( !trace->action_traces.empty() );
   BOOST_REQUIRE( !trace->action_traces[0].return_value.empty() );

   // A read-only call must return exactly what a normal call returns.
   const auto ro_cfg = fc::raw::unpack<emit_cfg_result>( trace->action_traces[0].return_value );
   const auto rw_cfg = viewemitcfg();
   BOOST_REQUIRE_EQUAL( ro_cfg.t1_allocation,          rw_cfg.t1_allocation );
   BOOST_REQUIRE_EQUAL( ro_cfg.t5_distributable,       rw_cfg.t5_distributable );
   BOOST_REQUIRE_EQUAL( ro_cfg.annual_initial_emission, rw_cfg.annual_initial_emission );
   BOOST_REQUIRE_EQUAL( ro_cfg.producer_bps,           rw_cfg.producer_bps );

   // Repeatable: the query must not have left the singleton in a state that breaks the next call.
   auto again = push_system_action_readonly( "viewemitcfg"_n, mvo() );
   BOOST_REQUIRE( again );
   if ( again->except ) BOOST_FAIL( again->except->to_detail_string() );
} FC_LOG_AND_RETHROW()

/// viewnodedist's failure path was the misleading half of the bug report: it reported its own
/// error correctly even while the success path died in the destructor. Both halves must now work
/// inside a read-only transaction.
BOOST_FIXTURE_TEST_CASE( viewnodedist_readonly_reports_its_own_error, sysio_emissions_tester ) try {
   create_user_accounts({ "nobody3"_n });
   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(head_secs()) ) );

   BOOST_REQUIRE_EXCEPTION(
      push_system_action_readonly( "viewnodedist"_n, mvo()("account_name", "nobody3"_n) ),
      sysio_assert_message_exception,
      sysio_assert_message_is( "account is not a node owner" )
   );
} FC_LOG_AND_RETHROW()

/// The missing-row half of the same regression: the global must not reach storage until an action
/// genuinely mutates it.
///
/// Only `setram` and `setparams` write `global`, and the fixture calls neither, so the row is still
/// absent here although the fixture has produced blocks: `onblock` keeps its state in `prodstate`.
/// The behaviour only has teeth while the row is absent.
///
/// What this pins, and what it does not. The write-suppression SEMANTICS -- that materializing a
/// default leaves the handle clean, so a pure read owes no kv_set -- belong to kv::cached_value and
/// are covered by its own unit tests, which fail when that property is broken. What is asserted
/// here is the integrated behaviour this contract depends on: a chain where nobody has written the
/// global still serves reads, a query does not bring the row into existence, the values served are
/// the declared defaults rather than a zero-initialized struct, and the first real mutation stores
/// defaults plus that change.
///
/// Order is load-bearing. Each action constructs its own system_contract and flushes on return, so
/// an action that persisted the row early would mask everything after it. setemitcfg is the probe
/// because it succeeds without touching the global at all, and every push here also crosses a
/// block boundary, so `onblock` runs between them and must leave the row absent too.
BOOST_FIXTURE_TEST_CASE( seeded_global_defaults_owe_no_write, sysio_emissions_tester ) try {
   // sysio_global_state::max_ram_size's in-contract default. Mirrored rather than included because
   // the tests link against the chain, not the contract.
   constexpr uint64_t DEFAULT_MAX_RAM_SIZE = 64ll*1024*1024*1024;

   // Nothing has written the singleton on this chain, though blocks have run `onblock`.
   BOOST_REQUIRE( !global_row_exists() );

   // An action that succeeds without mutating the global must not bring the row into existence.
   BOOST_REQUIRE_EQUAL( success(),
                        push_system_action( config::system_account_name, "setemitcfg"_n,
                                            mvo()("cfg", default_emit_cfg(1)) ) );
   BOOST_REQUIRE( !global_row_exists() );

   // The read-only query runs with the row still missing -- the case that used to fail outright --
   // and must not create it either.
   auto trace = push_system_action_readonly( "viewemitcfg"_n, mvo() );
   BOOST_REQUIRE( trace );
   if ( trace->except ) BOOST_FAIL( trace->except->to_detail_string() );
   BOOST_REQUIRE( !trace->action_traces.empty() );
   BOOST_REQUIRE( !trace->action_traces[0].return_value.empty() );
   BOOST_REQUIRE( !global_row_exists() );

   // Seeded means the defaults are what the contract reads, not a zero-initialized struct: 64GiB
   // is already the max, so a decrease is rejected. Against a zeroed cache this would succeed.
   BOOST_REQUIRE_EQUAL( wasm_assert_msg("ram may only be increased"),
                        push_system_action( config::system_account_name, "setram"_n,
                                            mvo()("max_ram_size", DEFAULT_MAX_RAM_SIZE - 1) ) );
   BOOST_REQUIRE( !global_row_exists() );

   // The first genuine mutation is what persists the row.
   BOOST_REQUIRE_EQUAL( success(),
                        push_system_action( config::system_account_name, "setram"_n,
                                            mvo()("max_ram_size", DEFAULT_MAX_RAM_SIZE + 1024) ) );
   BOOST_REQUIRE( global_row_exists() );

   // And what landed carries the mutation on top of the seeded defaults -- a value above the
   // default but below what was just stored has to be rejected on the stored value.
   BOOST_REQUIRE_EQUAL( wasm_assert_msg("ram may only be increased"),
                        push_system_action( config::system_account_name, "setram"_n,
                                            mvo()("max_ram_size", DEFAULT_MAX_RAM_SIZE + 512) ) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( viewemitcfg_reflects_update, sysio_emissions_tester ) try {
   // Update config and verify viewemitcfg returns new values
   auto cfg = mvo()
      ("t1_allocation", int64_t(42))
      ("t2_allocation", int64_t(43))
      ("t3_allocation", int64_t(44))
      ("t1_duration", uint32_t(100))
      ("t2_duration", uint32_t(200))
      ("t3_duration", uint32_t(300))
      ("min_claimable", int64_t(5))
      ("t5_distributable", int64_t(999))
      ("t5_floor", int64_t(111))
      ("target_annual_decay_bps", uint16_t(5000))
      // Annual values must be large enough that scale_annual_to_epoch at the
      // fixture's 60s epoch (= annual * 60 / 31'536'000) is non-zero.
      ("annual_initial_emission", int64_t(500'000'000))
      ("annual_max_emission", int64_t(1'000'000'000))
      ("annual_min_emission", int64_t(10'000'000))
      ("compute_bps", uint16_t(2500))
      ("capex_bps", uint16_t(2500))
      ("governance_bps", uint16_t(2500))
      ("producer_bps", uint16_t(5000))
      ("batch_op_bps", uint16_t(5000))
      ("standby_end_rank", uint32_t(30))("standby_bps", uint16_t(1234))
      ("epoch_log_retention_count", uint32_t(2880))("pay_cadence_epochs", uint16_t(1));

   BOOST_REQUIRE_EQUAL( success(), setemitcfg(config::system_account_name, cfg) );

   auto result = viewemitcfg();
   BOOST_REQUIRE_EQUAL( result.t1_allocation, int64_t(42) );
   BOOST_REQUIRE_EQUAL( result.t2_allocation, int64_t(43) );
   BOOST_REQUIRE_EQUAL( result.t3_allocation, int64_t(44) );
   BOOST_REQUIRE_EQUAL( result.t1_duration, uint32_t(100) );
   BOOST_REQUIRE_EQUAL( result.target_annual_decay_bps, uint16_t(5000) );
   BOOST_REQUIRE_EQUAL( result.compute_bps, uint16_t(2500) );
   BOOST_REQUIRE_EQUAL( result.producer_bps, uint16_t(5000) );
   BOOST_REQUIRE_EQUAL( result.standby_end_rank, uint32_t(30) );
   BOOST_REQUIRE_EQUAL( result.standby_bps, uint16_t(1234) );
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END() // sysio_emissions_tests

// =============================================================================
// T5 Treasury Emissions Tests
// =============================================================================

BOOST_AUTO_TEST_SUITE(t5_emissions_tests)

// ---------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( initt5_requires_sysio_auth, sysio_emissions_tester ) try {
   create_user_accounts({ "alice"_n });
   auto r = initt5( "alice"_n );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "missing authority of sysio" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( initt5_writes_state_and_blocks_reinit, sysio_emissions_tester ) try {
   auto before = get_t5_state();
   BOOST_REQUIRE( before.is_null() );

   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   auto after = get_t5_state();
   BOOST_REQUIRE( !after.is_null() );
   BOOST_REQUIRE_EQUAL( after["epoch_count"].as<uint64_t>(), 0u );
   BOOST_REQUIRE_EQUAL( after["total_distributed"].as<int64_t>(), 0 );
   // The decay base is seeded with one epoch of the configured duration's initial share, and that length.
   BOOST_REQUIRE_EQUAL( after["last_epoch_emission"].as<int64_t>(),
                        test_scale_annual_to_epoch(ANNUAL_INITIAL_EMISSION, T_EPOCH_SECS) );
   BOOST_REQUIRE_EQUAL( after["last_epoch_duration_sec"].as<uint32_t>(), T_EPOCH_SECS );

   auto r = initt5( config::system_account_name );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "t5 state already initialized" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( accrueepoch_saturates_pending_accumulator, sysio_emissions_tester ) try {
   // accrueepoch runs as an inline action on sysio.epoch::tickeconomy, so it caps the
   // pending accumulator at asset::max_amount rather than throwing or wrapping.
   // Two near-max accruals would drive the raw int64 sum past the asset ceiling;
   // assert the running total saturates there instead of overflowing negative.
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   const int64_t near_max = asset::max_amount - 10;  // 2^62 - 11
   BOOST_REQUIRE_EQUAL( success(), accrue(1, near_max) );
   BOOST_REQUIRE_EQUAL( near_max,
      get_t5_state()["pending_emission_amount"].as<int64_t>() );

   // Second accrual: room is only 10, so the accumulator clamps to the ceiling.
   BOOST_REQUIRE_EQUAL( success(), accrue(2, near_max) );
   BOOST_REQUIRE_EQUAL( asset::max_amount,
      get_t5_state()["pending_emission_amount"].as<int64_t>() );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( accrueepoch_accepts_a_zero_share_and_keeps_the_decay_base, sysio_emissions_tester ) try {
   // The gate passes a zero share to an open pay period with emission pending once the rest of the budget is committed
   // or the curve is zero. The epoch must still count toward the period, while the decay base stays at the last
   // positive share and the length it accrued over: resetting it would restart the curve at the per-epoch minimum.
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   constexpr int64_t positive_share = 5'000'000'000;
   BOOST_REQUIRE_EQUAL( success(), accrue(1, positive_share) );
   const uint64_t slots_per_epoch = pending_nominal_slots();
   BOOST_REQUIRE_GT( slots_per_epoch, 0u );

   BOOST_REQUIRE_EQUAL( T_EPOCH_SECS, get_t5_state()["last_epoch_duration_sec"].as<uint32_t>() );

   BOOST_REQUIRE_EQUAL( success(), accrue(2, int64_t(0), 2 * T_EPOCH_SECS) );
   const auto state = get_t5_state();
   BOOST_REQUIRE_EQUAL( state["last_epoch_emission"].as<int64_t>(), positive_share );
   BOOST_REQUIRE_EQUAL( state["last_epoch_duration_sec"].as<uint32_t>(), T_EPOCH_SECS );
   BOOST_REQUIRE_EQUAL( state["pending_emission_amount"].as<int64_t>(), positive_share );
   BOOST_REQUIRE_EQUAL( state["last_epoch_index"].as<uint32_t>(), 2u );
   BOOST_REQUIRE_EQUAL( pending_nominal_slots(), 3 * slots_per_epoch );

   // A negative share is still refused.
   auto r = accrue(3, int64_t(-1));
   BOOST_REQUIRE( r != success() );
   require_substr( r, "accrueepoch per_epoch_emission must be non-negative" );
} FC_LOG_AND_RETHROW()

// An accrual past the economic epoch sysio.epoch has opened would put last_epoch_index ahead of every later tick, and
// each tick's own accrual would then fail. A direct call with such an index is refused and the clock keeps accruing.
BOOST_FIXTURE_TEST_CASE( accrueepoch_refuses_an_epoch_the_economic_clock_has_not_opened, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL( success(), setemitcfg_with_cadence( config::system_account_name, uint16_t(2) ) );
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_EQUAL( get_t5_state()["last_epoch_index"].as<uint32_t>(), 1u );

   // Epoch 2's boundary passes but its tick has not run: the bound is the epoch opened, not the time-derived one.
   produce_blocks(130);
   BOOST_REQUIRE( economic_epoch_due() );
   BOOST_REQUIRE_EQUAL( economic_epoch_index(), 1u );
   const auto t5_row = get_row_by_account(config::system_account_name, config::system_account_name,
                                          "t5state"_n, "t5state"_n);

   for (const uint32_t ahead : { 2u, std::numeric_limits<uint32_t>::max() }) {
      require_substr( push_accrueepoch(ahead, 0), "accrueepoch epoch_index is ahead of the economic clock" );
   }
   require_substr( push_accrueepoch(1, 0), "accrueepoch epoch already accrued" );
   BOOST_REQUIRE( t5_row == get_row_by_account(config::system_account_name, config::system_account_name,
                                               "t5state"_n, "t5state"_n) );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_EQUAL( economic_epoch_index(), 2u );
   BOOST_REQUIRE_EQUAL( get_t5_state()["last_epoch_index"].as<uint32_t>(), 2u );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( payepoch_with_no_duty_retains_the_batch_pool, sysio_emissions_tester ) try {
   // No consensus epoch credited any duty, so the period's batch pool stays in the treasury: it is
   // neither distributed nor reserved, and the audit row records it as retained and settled.
   constexpr int64_t period_emission = 10'000;
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), accrue(1, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(1, period_emission));

   const auto state = get_t5_state();
   BOOST_REQUIRE_EQUAL(int64_t(0), state["pending_emission_amount"].as<int64_t>());
   BOOST_REQUIRE_EQUAL(uint32_t(2), state["period_start_epoch"].as<uint32_t>());
   BOOST_REQUIRE_EQUAL(int64_t(0), state["unsettled_batch_emission"].as<int64_t>());

   const int64_t compute = test_split_bps(period_emission, COMPUTE_BPS);
   const int64_t batch_pool = compute - test_split_bps(compute, PRODUCER_BPS);
   const auto log = get_epoch_log(1);
   BOOST_REQUIRE_EQUAL(batch_pool, log["batch_emission"].as<int64_t>());
   BOOST_REQUIRE_EQUAL(batch_pool, log["batch_emission_retained"].as<int64_t>());
   BOOST_REQUIRE(log["batch_settled"].as_bool());
   BOOST_REQUIRE(!get_duty_state()["settling_period"].as<uint32_t>());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( payepoch_splits_the_batch_pool_by_seat_seconds, sysio_emissions_tester ) try {
   // Two operators served the period, one twice as often: the pool splits 2:1 by seat-seconds, the
   // rows are consumed, and the integer remainder stays in the treasury.
   const account_name OFTEN = "batchopa"_n;
   const account_name ONCE  = "batchopb"_n;
   constexpr int64_t period_emission = 1'000'003;
   create_t5_holding_accounts();
   create_accounts({ OFTEN, ONCE }, false, false, false, true);
   BOOST_REQUIRE_EQUAL(success(), register_operator(OFTEN, OperatorType::OPERATOR_TYPE_BATCH, true));
   BOOST_REQUIRE_EQUAL(success(), register_operator(ONCE, OperatorType::OPERATOR_TYPE_BATCH, true));
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));

   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, { OFTEN, ONCE }));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(2, { OFTEN }));
   BOOST_REQUIRE_EQUAL(2u * T_EPOCH_SECS, get_batch_duty(OFTEN)["seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(3u * T_EPOCH_SECS, get_duty_state()["open_seat_seconds"].as<uint64_t>());

   BOOST_REQUIRE_EQUAL(success(), accrue(1, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(1, period_emission));

   const int64_t compute = test_split_bps(period_emission, COMPUTE_BPS);
   const int64_t batch_pool = compute - test_split_bps(compute, PRODUCER_BPS);
   const int64_t often_pay = batch_pool * 2 / 3;
   const int64_t once_pay  = batch_pool / 3;
   BOOST_REQUIRE_EQUAL(often_pay, get_wire_balance_paid(OFTEN).get_amount());
   BOOST_REQUIRE_EQUAL(once_pay, get_wire_balance_paid(ONCE).get_amount());
   BOOST_REQUIRE(get_batch_duty(OFTEN).is_null());
   BOOST_REQUIRE(get_batch_duty(ONCE).is_null());

   const auto log = get_epoch_log(1);
   BOOST_REQUIRE(log["batch_settled"].as_bool());
   BOOST_REQUIRE_EQUAL(batch_pool - often_pay - once_pay, log["batch_emission_retained"].as<int64_t>());
   BOOST_REQUIRE_EQUAL(int64_t(0), get_t5_state()["unsettled_batch_emission"].as<int64_t>());
   // New duty after the close belongs to the next period.
   BOOST_REQUIRE_EQUAL(0u, get_duty_state()["open_seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(2u, get_duty_state()["open_period"].as<uint32_t>());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( payepoch_pays_a_seat_second_the_same_on_every_chain, sysio_emissions_tester ) try {
   // Two chains at different epoch durations share the one batch pool by seat-seconds: one seat on the
   // 120 s chain earns what two seats on the 60 s chain earn, and one 60 s seat earns half of that.
   const account_name LONG_SEAT   = "batchopa"_n;
   const account_name SHORT_SEATS = "batchopb"_n;
   const account_name SHORT_SEAT  = "batchopc"_n;
   constexpr std::string_view SHORT_CHAIN     = "ETH";
   constexpr std::string_view LONG_CHAIN      = "SOL";
   constexpr uint32_t         short_seconds   = T_EPOCH_SECS;
   constexpr uint32_t         long_seconds    = 2 * T_EPOCH_SECS;
   constexpr int64_t          period_emission = 1'000'000'000;
   create_t5_holding_accounts();
   create_accounts({ LONG_SEAT, SHORT_SEATS, SHORT_SEAT }, false, false, false, true);
   for (const account_name& op : { LONG_SEAT, SHORT_SEATS, SHORT_SEAT }) {
      BOOST_REQUIRE_EQUAL(success(), register_operator(op, OperatorType::OPERATOR_TYPE_BATCH, true));
   }
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));

   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, { LONG_SEAT }, long_seconds, LONG_CHAIN));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, { SHORT_SEATS, SHORT_SEAT }, short_seconds, SHORT_CHAIN));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(2, { SHORT_SEATS }, short_seconds, SHORT_CHAIN));
   const uint64_t period_seat_seconds = uint64_t{long_seconds} + 3 * uint64_t{short_seconds};
   BOOST_REQUIRE_EQUAL(uint64_t{long_seconds},
                       get_batch_duty(LONG_SEAT, LONG_CHAIN)["seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(2 * uint64_t{short_seconds},
                       get_batch_duty(SHORT_SEATS, SHORT_CHAIN)["seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(uint64_t{short_seconds}, get_batch_duty(SHORT_SEAT, SHORT_CHAIN)["seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(period_seat_seconds, get_duty_state()["open_seat_seconds"].as<uint64_t>());

   BOOST_REQUIRE_EQUAL(success(), accrue(1, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(1, period_emission));

   const int64_t compute    = test_split_bps(period_emission, COMPUTE_BPS);
   const int64_t batch_pool = compute - test_split_bps(compute, PRODUCER_BPS);
   const int64_t total      = static_cast<int64_t>(period_seat_seconds);
   const int64_t long_pay   = get_wire_balance_paid(LONG_SEAT).get_amount();
   const int64_t short_pay  = get_wire_balance_paid(SHORT_SEATS).get_amount();
   const int64_t single_pay = get_wire_balance_paid(SHORT_SEAT).get_amount();
   BOOST_REQUIRE_GT(single_pay, 0);
   BOOST_REQUIRE_EQUAL(long_pay, short_pay);
   BOOST_REQUIRE_EQUAL(batch_pool * int64_t{long_seconds} / total, long_pay);
   BOOST_REQUIRE_EQUAL(batch_pool * int64_t{short_seconds} / total, single_pay);
   BOOST_REQUIRE_EQUAL(batch_pool - long_pay - short_pay - single_pay,
                       get_epoch_log(1)["batch_emission_retained"].as<int64_t>());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( rcrdduty_credits_nothing_for_zero_duty_seconds, sysio_emissions_tester ) try {
   // An epoch of no length earns no seat-seconds, so it opens no duty row.
   const account_name MEMBER = "batchopa"_n;
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, { MEMBER }, 0));
   BOOST_REQUIRE(get_batch_duty(MEMBER).is_null());
   const auto duty = get_duty_state();
   BOOST_REQUIRE(duty.is_null() || duty["open_seat_seconds"].as<uint64_t>() == 0);
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( payepoch_retains_the_duty_share_of_an_inactive_operator, sysio_emissions_tester ) try {
   // An operator slashed after serving draws nothing; its share stays in the treasury.
   const account_name ACTIVE   = "batchopa"_n;
   const account_name SLASHED  = "batchopb"_n;
   constexpr int64_t period_emission = 1'000'000;
   create_t5_holding_accounts();
   create_accounts({ ACTIVE, SLASHED }, false, false, false, true);
   BOOST_REQUIRE_EQUAL(success(), register_operator(ACTIVE, OperatorType::OPERATOR_TYPE_BATCH, true));
   BOOST_REQUIRE_EQUAL(success(), register_operator(SLASHED, OperatorType::OPERATOR_TYPE_BATCH, true));
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));

   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, { ACTIVE, SLASHED }));
   BOOST_REQUIRE_EQUAL(success(), slash_operator(SLASHED));
   BOOST_REQUIRE_EQUAL(success(), accrue(1, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(1, period_emission));

   const int64_t compute = test_split_bps(period_emission, COMPUTE_BPS);
   const int64_t batch_pool = compute - test_split_bps(compute, PRODUCER_BPS);
   BOOST_REQUIRE_EQUAL(batch_pool / 2, get_wire_balance_paid(ACTIVE).get_amount());
   BOOST_REQUIRE_EQUAL(int64_t(0), get_wire_balance_paid(SLASHED).get_amount());
   BOOST_REQUIRE_EQUAL(batch_pool - batch_pool / 2, get_epoch_log(1)["batch_emission_retained"].as<int64_t>());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( duty_settlement_spans_economic_epochs_and_reserves_its_pool, sysio_emissions_tester ) try {
   // More operators served than one settlement step examines: payepoch settles the first step and
   // leaves the rest open, still reserved against the budget, until settleduty finishes it.
   constexpr uint32_t operators = MAX_DUTY_SETTLEMENT_ROWS + 10;
   constexpr int64_t period_emission = 1'000'000'000;
   vector<name> members;
   for (uint64_t value = 1; value <= operators; ++value) members.emplace_back(value);
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, members));
   BOOST_REQUIRE_EQUAL(success(), accrue(1, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(1, period_emission));

   const int64_t compute = test_split_bps(period_emission, COMPUTE_BPS);
   const int64_t batch_pool = compute - test_split_bps(compute, PRODUCER_BPS);
   // None of these names is a registered batch operator, so nothing is credited, but the walk
   // still covers every row; one step examines MAX_DUTY_SETTLEMENT_ROWS of them.
   BOOST_REQUIRE_EQUAL(1u, get_duty_state()["settling_period"].as<uint32_t>());
   BOOST_REQUIRE_EQUAL(batch_pool, get_t5_state()["unsettled_batch_emission"].as<int64_t>());
   BOOST_REQUIRE(!get_epoch_log(1)["batch_settled"].as_bool());
   BOOST_REQUIRE(get_batch_duty(members.front()).is_null());
   BOOST_REQUIRE(!get_batch_duty(members.back()).is_null());

   BOOST_REQUIRE_EQUAL(success(), settleduty());
   BOOST_REQUIRE_EQUAL(0u, get_duty_state()["settling_period"].as<uint32_t>());
   BOOST_REQUIRE_EQUAL(int64_t(0), get_t5_state()["unsettled_batch_emission"].as<int64_t>());
   BOOST_REQUIRE(get_batch_duty(members.back()).is_null());
   const auto log = get_epoch_log(1);
   BOOST_REQUIRE(log["batch_settled"].as_bool());
   BOOST_REQUIRE_EQUAL(batch_pool, log["batch_emission_retained"].as<int64_t>());

   // With nothing open, a step is a no-op.
   BOOST_REQUIRE_EQUAL(success(), settleduty());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( duty_rows_of_a_period_without_a_pool_are_pruned, sysio_emissions_tester ) try {
   // A period that closes with duty but no batch pool opens no settlement, so its rows are obsolete. A
   // later settlement walks only its own period's rows, and settleduty erases the obsolete ones in
   // bounded steps.
   constexpr uint32_t stale_count     = MAX_DUTY_SETTLEMENT_ROWS + 10;
   constexpr int64_t  tiny_emission   = 1;
   constexpr int64_t  period_emission = 1'000'000'000;
   vector<name> stale;
   for (uint64_t value = 1; value <= stale_count; ++value) stale.emplace_back(value);
   const vector<name> serving{ name{uint64_t{stale_count} + 1} };
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));

   const int64_t tiny_compute = test_split_bps(tiny_emission, COMPUTE_BPS);
   BOOST_REQUIRE_EQUAL(int64_t(0), tiny_compute - test_split_bps(tiny_compute, PRODUCER_BPS));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, stale));
   BOOST_REQUIRE_EQUAL(success(), accrue(1, tiny_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(1, tiny_emission));
   BOOST_REQUIRE_EQUAL(0u, get_duty_state()["settling_period"].as<uint32_t>());
   BOOST_REQUIRE(!get_batch_duty(stale.front()).is_null());

   // Period 2's settlement walks its one row and finishes in payepoch's first step.
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(2, serving));
   BOOST_REQUIRE_EQUAL(success(), accrue(2, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(2, period_emission));
   BOOST_REQUIRE_EQUAL(0u, get_duty_state()["settling_period"].as<uint32_t>());
   BOOST_REQUIRE(get_batch_duty(serving.front()).is_null());
   BOOST_REQUIRE(get_epoch_log(2)["batch_settled"].as_bool());

   BOOST_REQUIRE_EQUAL(success(), settleduty());
   BOOST_REQUIRE(get_batch_duty(stale.front()).is_null());
   BOOST_REQUIRE(!get_batch_duty(stale.back()).is_null());
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(success(), settleduty());
   BOOST_REQUIRE(get_batch_duty(stale.back()).is_null());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( claimnodedis_reserves_batch_emission_still_settling, sysio_emissions_tester ) try {
   // A settlement left open across economic epochs still owes its pool to the period's operators, so a
   // node-owner claim between settlement steps may spend only what is left beyond it.
   constexpr uint32_t operators = MAX_DUTY_SETTLEMENT_ROWS + 10;
   constexpr int64_t period_emission = 1'000'000'000;
   const account_name owner = "nodesettle"_n;
   vector<name> members;
   for (uint64_t value = 1; value <= operators; ++value) members.emplace_back(value);
   create_t5_holding_accounts();
   create_user_accounts({ owner, "settledrain"_n });
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), setinittime(config::system_account_name, tpsec(head_secs() - (T1_DURATION + 10))));
   BOOST_REQUIRE_EQUAL(success(), addnodeowner(ROA, owner, 1));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, members));
   BOOST_REQUIRE_EQUAL(success(), accrue(1, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(1, period_emission));

   const int64_t unsettled = get_t5_state()["unsettled_batch_emission"].as<int64_t>();
   BOOST_REQUIRE_GT(unsettled, 0);
   const int64_t claimable = viewnodedist(owner).claimable.get_amount();
   BOOST_REQUIRE_GT(claimable, 0);

   // Leave the treasury one unit short of the settling pool, the outstanding pay and this claim.
   const int64_t balance = get_wire_balance(config::system_account_name).get_amount();
   const int64_t target  = unsettled + pay_outstanding_total() + claimable - 1;
   BOOST_REQUIRE_GT(balance, target);
   base_tester::push_action(TOKEN, "transfer"_n,
      vector<permission_level>{{ config::system_account_name, "active"_n }},
      mvo()("from", config::system_account_name)("to", "settledrain"_n)
           ("quantity", asset(balance - target, WIRE_SYMBOL))("memo", "leave one short"));
   produce_blocks(1);

   require_substr(claimnodedis(owner, owner), "treasury balance is reserved against owed epoch pay");
   BOOST_REQUIRE_EQUAL(get_wire_balance(config::system_account_name).get_amount(), target);

   base_tester::push_action(TOKEN, "transfer"_n,
      vector<permission_level>{{ "settledrain"_n, "active"_n }},
      mvo()("from", "settledrain"_n)("to", config::system_account_name)
           ("quantity", asset(1, WIRE_SYMBOL))("memo", "one unit of headroom"));
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(success(), claimnodedis(owner, owner));
   BOOST_REQUIRE_EQUAL(get_wire_balance(owner).get_amount(), claimable);
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( payepoch_waits_while_a_settlement_is_open, sysio_emissions_tester ) try {
   // Each period settles at its own rate, so a payout cannot open a second settlement: it steps the
   // open one and, if that is still not done, leaves its period pending for a later economic epoch.
   constexpr uint32_t operators = 3 * MAX_DUTY_SETTLEMENT_ROWS;
   constexpr int64_t period_emission = 1'000'000;
   vector<name> members;
   for (uint64_t value = 1; value <= operators; ++value) members.emplace_back(value);
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, members));
   BOOST_REQUIRE_EQUAL(success(), accrue(1, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(1, period_emission));   // opens the settlement, one step
   BOOST_REQUIRE_EQUAL(1u, get_duty_state()["settling_period"].as<uint32_t>());

   BOOST_REQUIRE_EQUAL(success(), accrue(2, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(2, period_emission));   // second step; still open -> waits
   auto state = get_t5_state();
   BOOST_REQUIRE_EQUAL(period_emission, state["pending_emission_amount"].as<int64_t>());
   BOOST_REQUIRE_EQUAL(uint32_t(2), state["period_start_epoch"].as<uint32_t>());
   BOOST_REQUIRE(get_epoch_log(2).is_null());

   BOOST_REQUIRE_EQUAL(success(), accrue(3, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(3, 2 * period_emission));   // third step finishes it, then pays
   state = get_t5_state();
   BOOST_REQUIRE_EQUAL(int64_t(0), state["pending_emission_amount"].as<int64_t>());
   BOOST_REQUIRE_EQUAL(uint32_t(4), state["period_start_epoch"].as<uint32_t>());
   BOOST_REQUIRE(get_epoch_log(1)["batch_settled"].as_bool());
   BOOST_REQUIRE_EQUAL(2 * period_emission, get_epoch_log(3)["total_emission"].as<int64_t>());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( rcrdduty_settles_a_member_still_holding_settling_seat_seconds, sysio_emissions_tester ) try {
   // A member whose settling-period seat-seconds the walk has not reached yet is paid at that
   // period's rate before its new duty opens a row in the open period.
   const account_name LATE = "zzzzbatchop"_n;   // sorts after every numeric name below
   constexpr uint32_t operators = MAX_DUTY_SETTLEMENT_ROWS + 5;
   constexpr int64_t period_emission = 1'000'000'000;
   vector<name> members;
   for (uint64_t value = 1; value < operators; ++value) members.emplace_back(value);
   members.push_back(LATE);
   create_t5_holding_accounts();
   create_accounts({ LATE }, false, false, false, true);
   BOOST_REQUIRE_EQUAL(success(), register_operator(LATE, OperatorType::OPERATOR_TYPE_BATCH, true));
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, members));
   BOOST_REQUIRE_EQUAL(success(), accrue(1, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(1, period_emission));
   BOOST_REQUIRE_EQUAL(1u, get_batch_duty(LATE)["period"].as<uint32_t>());   // not reached yet

   BOOST_REQUIRE_EQUAL(success(), rcrdduty(2, { LATE }));
   const int64_t compute = test_split_bps(period_emission, COMPUTE_BPS);
   const int64_t batch_pool = compute - test_split_bps(compute, PRODUCER_BPS);
   BOOST_REQUIRE_EQUAL(batch_pool / operators, get_wire_balance_paid(LATE).get_amount());
   const auto row = get_batch_duty(LATE);
   BOOST_REQUIRE_EQUAL(2u, row["period"].as<uint32_t>());
   BOOST_REQUIRE_EQUAL(T_EPOCH_SECS, row["seat_seconds"].as<uint64_t>());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( duty_rows_are_kept_per_chain_and_settle_as_one_pool, sysio_emissions_tester ) try {
   // An operator serving two chains holds one duty row on each. With no share rounding, the settlement pays
   // the two rows exactly what one row of their summed seat-seconds would earn.
   const account_name BOTH = "batchopa"_n;
   const account_name ONE  = "batchopb"_n;
   constexpr std::string_view OTHER_CHAIN     = "SOL";
   constexpr uint32_t         other_seconds   = 2 * T_EPOCH_SECS;
   constexpr int64_t          period_emission = 1'000'000'000;
   create_t5_holding_accounts();
   create_accounts({ BOTH, ONE }, false, false, false, true);
   for (const account_name& op : { BOTH, ONE }) {
      BOOST_REQUIRE_EQUAL(success(), register_operator(op, OperatorType::OPERATOR_TYPE_BATCH, true));
   }
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));

   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, { BOTH, ONE }));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, { BOTH }, other_seconds, OTHER_CHAIN));
   BOOST_REQUIRE_EQUAL(uint64_t{T_EPOCH_SECS}, get_batch_duty(BOTH)["seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(uint64_t{other_seconds}, get_batch_duty(BOTH, OTHER_CHAIN)["seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(uint64_t{T_EPOCH_SECS}, get_batch_duty(ONE)["seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE(get_batch_duty(ONE, OTHER_CHAIN).is_null());
   const uint64_t period_seat_seconds = 2 * uint64_t{T_EPOCH_SECS} + other_seconds;
   BOOST_REQUIRE_EQUAL(period_seat_seconds, get_duty_state()["open_seat_seconds"].as<uint64_t>());

   BOOST_REQUIRE_EQUAL(success(), accrue(1, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(1, period_emission));

   const int64_t compute    = test_split_bps(period_emission, COMPUTE_BPS);
   const int64_t batch_pool = compute - test_split_bps(compute, PRODUCER_BPS);
   const int64_t total      = static_cast<int64_t>(period_seat_seconds);
   const int64_t both_seat_seconds = int64_t{T_EPOCH_SECS} + int64_t{other_seconds};
   BOOST_REQUIRE_EQUAL(int64_t(0), batch_pool * int64_t{T_EPOCH_SECS} % total);   // no share rounds
   BOOST_REQUIRE_EQUAL(batch_pool * both_seat_seconds / total, get_wire_balance_paid(BOTH).get_amount());
   BOOST_REQUIRE_EQUAL(batch_pool * int64_t{T_EPOCH_SECS} / total, get_wire_balance_paid(ONE).get_amount());
   for (const std::string_view chain : { EPOCH_CHAIN, OTHER_CHAIN }) {
      BOOST_REQUIRE(get_batch_duty(BOTH, chain).is_null());
   }
   BOOST_REQUIRE_EQUAL(int64_t(0), get_epoch_log(1)["batch_emission_retained"].as<int64_t>());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( forfeitduty_drops_one_chain_of_open_duty_and_keeps_the_period_total,
                         sysio_emissions_tester ) try {
   // An eviction from one chain forfeits the operator's open duty there: its row on that chain is erased while
   // the period keeps the seat-seconds, so the settlement credits that share to nobody. Its other chain pays.
   const account_name EVICTED = "batchopa"_n;
   const account_name PEER    = "batchopb"_n;
   constexpr std::string_view OTHER_CHAIN     = "SOL";
   constexpr int64_t          period_emission = 1'000'000'000;
   create_t5_holding_accounts();
   create_accounts({ EVICTED, PEER }, false, false, false, true);
   for (const account_name& op : { EVICTED, PEER }) {
      BOOST_REQUIRE_EQUAL(success(), register_operator(op, OperatorType::OPERATOR_TYPE_BATCH, true));
   }
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));

   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, { EVICTED, PEER }));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, { EVICTED }, T_EPOCH_SECS, OTHER_CHAIN));
   const uint64_t period_seat_seconds = 3 * uint64_t{T_EPOCH_SECS};

   BOOST_REQUIRE_EQUAL(success(), forfeitduty(EVICTED, EPOCH_CHAIN));
   BOOST_REQUIRE(get_batch_duty(EVICTED).is_null());
   BOOST_REQUIRE_EQUAL(uint64_t{T_EPOCH_SECS}, get_batch_duty(EVICTED, OTHER_CHAIN)["seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(uint64_t{T_EPOCH_SECS}, get_batch_duty(PEER)["seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(period_seat_seconds, get_duty_state()["open_seat_seconds"].as<uint64_t>());

   // With no row on the chain there is nothing to forfeit, and the operator's other rows are untouched.
   BOOST_REQUIRE_EQUAL(success(), forfeitduty(EVICTED, EPOCH_CHAIN));
   BOOST_REQUIRE_EQUAL(success(), forfeitduty(PEER, OTHER_CHAIN));
   BOOST_REQUIRE_EQUAL(uint64_t{T_EPOCH_SECS}, get_batch_duty(PEER)["seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(period_seat_seconds, get_duty_state()["open_seat_seconds"].as<uint64_t>());

   BOOST_REQUIRE_EQUAL(success(), accrue(1, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(1, period_emission));

   const int64_t compute    = test_split_bps(period_emission, COMPUTE_BPS);
   const int64_t batch_pool = compute - test_split_bps(compute, PRODUCER_BPS);
   const int64_t seat_pay   = batch_pool * int64_t{T_EPOCH_SECS} / static_cast<int64_t>(period_seat_seconds);
   BOOST_REQUIRE_EQUAL(seat_pay, get_wire_balance_paid(EVICTED).get_amount());
   BOOST_REQUIRE_EQUAL(seat_pay, get_wire_balance_paid(PEER).get_amount());
   const auto log = get_epoch_log(1);
   BOOST_REQUIRE(log["batch_settled"].as_bool());
   BOOST_REQUIRE_EQUAL(batch_pool - 2 * seat_pay, log["batch_emission_retained"].as<int64_t>());
   BOOST_REQUIRE_EQUAL(int64_t(0), get_t5_state()["unsettled_batch_emission"].as<int64_t>());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( forfeitduty_drops_settling_duty_at_the_settlement_cursor, sysio_emissions_tester ) try {
   // A forfeit while the settlement is open erases the operator's settling row on that chain, here the row the
   // settlement's cursor rests on. The walk resumes at the operator's next row, on its other chain, at the
   // period's unchanged rate, and the forfeited share stays in the treasury.
   const account_name LATE = "zzzzbatchop"_n;   // sorts after every numeric name below
   constexpr std::string_view OTHER_CHAIN     = "SOL";
   constexpr int64_t          period_emission = 1'000'000'000;
   // Exactly one settlement step of rows sorts before LATE, so payepoch's step stops at LATE's first row.
   vector<name> members;
   for (uint64_t value = 1; value <= MAX_DUTY_SETTLEMENT_ROWS; ++value) members.emplace_back(value);
   members.push_back(LATE);
   create_t5_holding_accounts();
   create_accounts({ LATE }, false, false, false, true);
   BOOST_REQUIRE_EQUAL(success(), register_operator(LATE, OperatorType::OPERATOR_TYPE_BATCH, true));
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, members));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, { LATE }, T_EPOCH_SECS, OTHER_CHAIN));
   BOOST_REQUIRE_EQUAL(success(), accrue(1, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(1, period_emission));

   auto duty = get_duty_state();
   BOOST_REQUIRE_EQUAL(1u, duty["settling_period"].as<uint32_t>());
   BOOST_REQUIRE_EQUAL(LATE.to_uint64_t(), duty["settle_cursor"].as<uint64_t>());
   const uint64_t period_seat_seconds = duty["settling_seat_seconds"].as<uint64_t>();
   BOOST_REQUIRE_EQUAL((uint64_t{MAX_DUTY_SETTLEMENT_ROWS} + 2) * T_EPOCH_SECS, period_seat_seconds);
   BOOST_REQUIRE_EQUAL(1u, get_batch_duty(LATE)["period"].as<uint32_t>());

   BOOST_REQUIRE_EQUAL(success(), forfeitduty(LATE, EPOCH_CHAIN));
   BOOST_REQUIRE(get_batch_duty(LATE).is_null());
   BOOST_REQUIRE(!get_batch_duty(LATE, OTHER_CHAIN).is_null());
   duty = get_duty_state();
   BOOST_REQUIRE_EQUAL(period_seat_seconds, duty["settling_seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(LATE.to_uint64_t(), duty["settle_cursor"].as<uint64_t>());

   BOOST_REQUIRE_EQUAL(success(), settleduty());
   BOOST_REQUIRE_EQUAL(0u, get_duty_state()["settling_period"].as<uint32_t>());
   BOOST_REQUIRE(get_batch_duty(LATE, OTHER_CHAIN).is_null());

   const int64_t compute    = test_split_bps(period_emission, COMPUTE_BPS);
   const int64_t batch_pool = compute - test_split_bps(compute, PRODUCER_BPS);
   const int64_t late_pay   = batch_pool * int64_t{T_EPOCH_SECS} / static_cast<int64_t>(period_seat_seconds);
   BOOST_REQUIRE_EQUAL(late_pay, get_wire_balance_paid(LATE).get_amount());
   // None of the numeric names is a registered operator, so LATE's one row is all the settlement paid.
   const auto log = get_epoch_log(1);
   BOOST_REQUIRE(log["batch_settled"].as_bool());
   BOOST_REQUIRE_EQUAL(batch_pool - late_pay, log["batch_emission_retained"].as<int64_t>());
   BOOST_REQUIRE_EQUAL(int64_t(0), get_t5_state()["unsettled_batch_emission"].as<int64_t>());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( forfeitduty_requires_sysio_opreg, sysio_emissions_tester ) try {
   // Only sysio.opreg's eviction forfeits duty: sysio.epoch and the operator itself are refused, and the row
   // stays.
   const account_name MEMBER = "batchopa"_n;
   create_t5_holding_accounts();
   create_accounts({ MEMBER }, false, false, false, true);
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, { MEMBER }));

   for (const name signer : { EPOCH, MEMBER }) {
      const action_result r = forfeitduty(MEMBER, EPOCH_CHAIN, signer);
      BOOST_REQUIRE( r != success() );
      require_substr( r, "missing authority of sysio.opreg" );
   }
   BOOST_REQUIRE_EQUAL(uint64_t{T_EPOCH_SECS}, get_batch_duty(MEMBER)["seat_seconds"].as<uint64_t>());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( registering_again_forfeits_every_chain_of_the_earlier_duty, sysio_emissions_tester ) try {
   // A terminated account that registers again, ACTIVE at once, forfeits its earlier registration's duty on
   // every chain: its settling rows, which the settlement cursor rests on, and its open row are erased while
   // both periods keep their seat-seconds, so the settlement pays it nothing for them. The duty it serves
   // after registering again is paid.
   const account_name LATE = "zzzzbatchop"_n;   // sorts after every numeric name below
   constexpr std::string_view OTHER_CHAIN     = "SOL";
   constexpr std::string_view LATER_CHAIN     = "BASE";
   constexpr int64_t          period_emission = 1'000'000'000;
   // Exactly one settlement step of rows sorts before LATE, so payepoch's step stops at LATE's first row.
   vector<name> members;
   for (uint64_t value = 1; value <= MAX_DUTY_SETTLEMENT_ROWS; ++value) members.emplace_back(value);
   members.push_back(LATE);
   create_t5_holding_accounts();
   create_accounts({ LATE }, false, false, false, true);
   BOOST_REQUIRE_EQUAL(success(), register_operator(LATE, OperatorType::OPERATOR_TYPE_BATCH, true));
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, members));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, { LATE }, T_EPOCH_SECS, OTHER_CHAIN));
   BOOST_REQUIRE_EQUAL(success(), accrue(1, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(1, period_emission));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(2, { LATE }, T_EPOCH_SECS, LATER_CHAIN));

   auto duty = get_duty_state();
   BOOST_REQUIRE_EQUAL(1u, duty["settling_period"].as<uint32_t>());
   BOOST_REQUIRE_EQUAL(LATE.to_uint64_t(), duty["settle_cursor"].as<uint64_t>());
   const uint64_t settling_seat_seconds = duty["settling_seat_seconds"].as<uint64_t>();
   BOOST_REQUIRE_EQUAL(uint64_t{T_EPOCH_SECS}, duty["open_seat_seconds"].as<uint64_t>());
   for (const std::string_view chain : { EPOCH_CHAIN, OTHER_CHAIN }) {
      BOOST_REQUIRE_EQUAL(1u, get_batch_duty(LATE, chain)["period"].as<uint32_t>());
   }
   BOOST_REQUIRE_EQUAL(2u, get_batch_duty(LATE, LATER_CHAIN)["period"].as<uint32_t>());

   BOOST_REQUIRE_EQUAL(success(), terminate_operator(LATE));
   BOOST_REQUIRE_EQUAL(success(), register_operator(LATE, OperatorType::OPERATOR_TYPE_BATCH, true));
   BOOST_REQUIRE_EQUAL("OPERATOR_STATUS_ACTIVE", get_opreg_operator(LATE)["status"].as_string());
   for (const std::string_view chain : { EPOCH_CHAIN, OTHER_CHAIN, LATER_CHAIN }) {
      BOOST_REQUIRE(get_batch_duty(LATE, chain).is_null());
   }
   duty = get_duty_state();
   BOOST_REQUIRE_EQUAL(settling_seat_seconds, duty["settling_seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(uint64_t{T_EPOCH_SECS}, duty["open_seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(LATE.to_uint64_t(), duty["settle_cursor"].as<uint64_t>());

   // The settlement walks on past the cursor and completes, paying LATE nothing: none of the numeric names is a
   // registered operator, so the whole pool stays in the treasury.
   BOOST_REQUIRE_EQUAL(success(), settleduty());
   BOOST_REQUIRE_EQUAL(0u, get_duty_state()["settling_period"].as<uint32_t>());
   BOOST_REQUIRE_EQUAL(int64_t(0), get_wire_balance_paid(LATE).get_amount());
   const int64_t compute    = test_split_bps(period_emission, COMPUTE_BPS);
   const int64_t batch_pool = compute - test_split_bps(compute, PRODUCER_BPS);
   const auto    log        = get_epoch_log(1);
   BOOST_REQUIRE(log["batch_settled"].as_bool());
   BOOST_REQUIRE_EQUAL(batch_pool, log["batch_emission_retained"].as<int64_t>());

   // Its first seat after registering again is paid at period 2's rate, which still counts the forfeited seat.
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(3, { LATE }));
   BOOST_REQUIRE_EQUAL(2u * T_EPOCH_SECS, get_duty_state()["open_seat_seconds"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(success(), accrue(2, period_emission));
   BOOST_REQUIRE_EQUAL(success(), pay(2, period_emission));
   BOOST_REQUIRE_EQUAL(batch_pool / 2, get_wire_balance_paid(LATE).get_amount());
   BOOST_REQUIRE_EQUAL(batch_pool - batch_pool / 2, get_epoch_log(2)["batch_emission_retained"].as<int64_t>());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( registering_afresh_forfeits_nothing, sysio_emissions_tester ) try {
   // An account registering for the first time holds no duty: its registration sends no forfeit, and other
   // operators' duty is untouched.
   const account_name PEER  = "batchopa"_n;
   const account_name FRESH = "batchopb"_n;
   create_t5_holding_accounts();
   create_accounts({ PEER, FRESH }, false, false, false, true);
   BOOST_REQUIRE_EQUAL(success(), register_operator(PEER, OperatorType::OPERATOR_TYPE_BATCH, true));
   BOOST_REQUIRE_EQUAL(success(), setemitcfg_defaults(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), rcrdduty(1, { PEER }));

   const transaction_trace_ptr trace = base_tester::push_action(OPREG, "regoperator"_n, OPREG, mvo()
      ("account", FRESH)("type", OperatorType::OPERATOR_TYPE_BATCH)("is_bootstrapped", true));
   for (const action_trace& act : trace->action_traces) {
      BOOST_REQUIRE(act.act.name != "forfeitduty"_n);
   }
   BOOST_REQUIRE_EQUAL(uint64_t{T_EPOCH_SECS}, get_batch_duty(PEER)["seat_seconds"].as<uint64_t>());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_bounds_period_accrual_to_asset_range, sysio_emissions_tester ) try {
   // The pending accumulator saturates at asset::max_amount (previous test), and
   // a saturated accumulator leaves the pay-epoch readiness gate demanding a
   // balance no account can hold -- permanently blocking every payout. So
   // setemitcfg must reject any config whose worst-case pay-period accumulation
   // (per-epoch emission ceiling * pay_cadence_epochs) could reach the clamp.
   // A deliberately high annual ceiling scales to ~4.93e17 at a 30-day economic epoch:
   // cadence 9 fits the asset range, whereas cadence 10 must be rejected.
   constexpr int64_t high_annual_max = 6'000'000'000'000'000'000LL;
   BOOST_REQUIRE_EQUAL( success(), init_epoch_state(2'592'000) ); // 30-day epochs

   BOOST_REQUIRE_EQUAL( success(),
      setemitcfg(config::system_account_name, default_emit_cfg(uint16_t(9), high_annual_max)) );

   auto r = setemitcfg(config::system_account_name, default_emit_cfg(uint16_t(10), high_annual_max));
   BOOST_REQUIRE( r != success() );
   require_substr( r, "per-epoch emission ceiling x pay_cadence_epochs exceeds the asset range" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_caps_pay_cadence, sysio_emissions_tester ) try {
   BOOST_REQUIRE_EQUAL( success(),
      setemitcfg_with_cadence(config::system_account_name, uint16_t(10)) );

   auto r = setemitcfg_with_cadence(config::system_account_name, uint16_t(11));
   BOOST_REQUIRE( r != success() );
   require_substr(r, "pay_cadence_epochs exceeds the pay-period cap");
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( seteconomy_rejects_duration_breaking_accrual_bound, sysio_emissions_tester ) try {
   // Mirror of the setemitcfg bound from the other config boundary:
   // scale_annual_to_epoch is linear in the economic epoch_duration_sec, so a duration raise
   // can invalidate the period-accrual bound setemitcfg validated at the old
   // duration. With a high annual ceiling and maximum bounded cadence, 60s
   // epochs fit, a raise to 30-day epochs must block, and 600s still fits.
   constexpr int64_t high_annual_max = 6'000'000'000'000'000'000LL;
   BOOST_REQUIRE_EQUAL( success(),
      setemitcfg(config::system_account_name, default_emit_cfg(uint16_t(10), high_annual_max)) );

   auto r = seteconomy(2'592'000, tpsec(head_secs()));
   BOOST_REQUIRE( r != success() );
   require_substr( r, "per-epoch emission ceiling x pay_cadence_epochs exceeds the asset range" );

   BOOST_REQUIRE_EQUAL( success(), seteconomy(600, tpsec(head_secs())) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( the_accrual_bound_counts_the_open_epochs_length, sysio_emissions_tester ) try {
   // The next tick closes the open economic epoch at the length it opened with, whatever duration is set since, so the
   // period-accrual bound takes the longer of the two. A 30-day epoch open under a 60s duration still refuses a cadence
   // its 30-day share would carry past the asset range, though 60s epochs alone would fit it.
   constexpr int64_t  high_annual_max = 6'000'000'000'000'000'000LL;
   constexpr uint32_t month_secs      = 2'592'000;
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL( success(),
      setemitcfg(config::system_account_name, default_emit_cfg(uint16_t(9), high_annual_max)) );
   BOOST_REQUIRE_EQUAL( success(), push_seteconomy(month_secs, tpsec(head_secs() + UNANCHORED_ECONOMIC_START_SEC)) );
   BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );   // opens a 30-day epoch

   set_economic_duration(T_EPOCH_SECS);
   auto r = setemitcfg(config::system_account_name, default_emit_cfg(uint16_t(10), high_annual_max));
   BOOST_REQUIRE( r != success() );
   require_substr( r, "per-epoch emission ceiling x pay_cadence_epochs exceeds the asset range" );
   BOOST_REQUIRE_EQUAL( success(),
      setemitcfg(config::system_account_name, default_emit_cfg(uint16_t(9), high_annual_max)) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_post_initt5_rejects_brick_reduce, sysio_emissions_tester ) try {
   // After t5_state exists and epochs have run, setemitcfg must reject a
   // t5_distributable reduction that would make remaining (= distributable -
   // floor - total_distributed) negative. Otherwise the treasury silently
   // bricks on the next advance: the gate sees treasury exhausted and refuses to
   // advance the epoch.
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto cfg = mvo()
      ("t1_allocation", T1_ALLOCATION.get_amount())
      ("t2_allocation", T2_ALLOCATION.get_amount())
      ("t3_allocation", T3_ALLOCATION.get_amount())
      ("t1_duration", T1_DURATION) ("t2_duration", T2_DURATION) ("t3_duration", T3_DURATION)
      ("min_claimable", MIN_CLAIMABLE_AMOUNT)
      // Shrink distributable below already-distributed + floor.
      ("t5_distributable", int64_t(1))
      ("t5_floor", int64_t(0))
      ("target_annual_decay_bps", TARGET_ANNUAL_DECAY_BPS)
      ("annual_initial_emission", ANNUAL_INITIAL_EMISSION)
      ("annual_max_emission", ANNUAL_MAX_EMISSION) ("annual_min_emission", ANNUAL_MIN_EMISSION)
      ("compute_bps", COMPUTE_BPS)
      ("capex_bps", CAPEX_BPS) ("governance_bps", uint16_t(1000))
      ("producer_bps", PRODUCER_BPS) ("batch_op_bps", uint16_t(3000))
      ("standby_end_rank", T_STANDBY_END_RANK)("standby_bps", T_STANDBY_BPS)
      ("epoch_log_retention_count", uint32_t(8640))("pay_cadence_epochs", uint16_t(1));

   auto r = setemitcfg(config::system_account_name, cfg);
   BOOST_REQUIRE( r != success() );
   require_substr( r, "t5_distributable must cover floor + already-distributed" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_post_initt5_rejects_unreachable_min_emission, sysio_emissions_tester ) try {
   // After t5_state exists, setemitcfg must also reject an annual_min_emission
   // whose per-epoch share exceeds the remaining distributable budget -- the
   // floor would otherwise drain the treasury faster than the decay curve
   // suggests.
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto state = get_t5_state();
   const int64_t total_distributed = state["total_distributed"].as<int64_t>();
   BOOST_REQUIRE_GT( total_distributed, 0 );

   // Make remaining_distributable a small handful of subunits, then pick an
   // annual_min whose per-epoch share at the fixture's 60-sec epoch duration
   // exceeds it. annual = SECONDS_PER_YEAR scales to exactly epoch_secs (=60)
   // subunits per epoch, comfortably above small_remaining (=10).
   const int64_t small_remaining = 10;
   const int64_t annual_floor = SECONDS_PER_YEAR; // per-epoch at 60s = 60 subunits

   auto cfg = mvo()
      ("t1_allocation", T1_ALLOCATION.get_amount())
      ("t2_allocation", T2_ALLOCATION.get_amount())
      ("t3_allocation", T3_ALLOCATION.get_amount())
      ("t1_duration", T1_DURATION) ("t2_duration", T2_DURATION) ("t3_duration", T3_DURATION)
      ("min_claimable", MIN_CLAIMABLE_AMOUNT)
      ("t5_distributable", int64_t(T5_FLOOR + total_distributed + small_remaining))
      ("t5_floor", T5_FLOOR)
      ("target_annual_decay_bps", TARGET_ANNUAL_DECAY_BPS)
      ("annual_initial_emission", int64_t(0))
      ("annual_max_emission", annual_floor)
      ("annual_min_emission", annual_floor)
      ("compute_bps", COMPUTE_BPS)
      ("capex_bps", CAPEX_BPS) ("governance_bps", uint16_t(1000))
      ("producer_bps", PRODUCER_BPS) ("batch_op_bps", uint16_t(3000))
      ("standby_end_rank", T_STANDBY_END_RANK)("standby_bps", T_STANDBY_BPS)
      ("epoch_log_retention_count", uint32_t(8640))("pay_cadence_epochs", uint16_t(1));

   auto r = setemitcfg(config::system_account_name, cfg);
   BOOST_REQUIRE( r != success() );
   require_substr( r, "annual_min_emission per-epoch share exceeds remaining distributable" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setemitcfg_post_initt5_counts_pending_emission, sysio_emissions_tester ) try {
   // The open pay period's accrual is owed at its boundary, so the post-init guard must count it alongside what has
   // been paid out: a budget that covers only the payouts would let the boundary pay past the floor, and the per-epoch
   // floor must fit in what is left uncommitted.
   create_t5_holding_accounts();
   constexpr uint16_t cadence = 2;
   BOOST_REQUIRE_EQUAL( success(), setemitcfg_with_cadence( config::system_account_name, cadence ) );
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );   // epoch 2: the shortened genesis period pays
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );   // epoch 3: accrues toward epoch 4

   const auto state = get_t5_state();
   const int64_t pending = state["pending_emission_amount"].as<int64_t>();
   BOOST_REQUIRE_GT( pending, 0 );
   BOOST_REQUIRE_GT( state["total_distributed"].as<int64_t>(), 0 );
   const int64_t committed = T5_FLOOR + state["total_distributed"].as<int64_t>() + pending;
   const int64_t per_epoch_min = test_scale_annual_to_epoch(ANNUAL_MIN_EMISSION, T_EPOCH_SECS);

   auto budget_cfg = [&](int64_t t5_distributable, int64_t annual_min_emission) {
      return fc::mutable_variant_object( default_emit_cfg(cadence) )
         .set("t5_distributable",    t5_distributable)
         .set("annual_min_emission", annual_min_emission);
   };

   auto r = setemitcfg( config::system_account_name, budget_cfg(committed - 1, 0) );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "t5_distributable must cover floor + already-distributed + pending emission" );

   r = setemitcfg( config::system_account_name, budget_cfg(committed + per_epoch_min - 1, ANNUAL_MIN_EMISSION) );
   BOOST_REQUIRE( r != success() );
   require_substr( r, "annual_min_emission per-epoch share exceeds remaining distributable" );

   // Exactly floor + distributed + pending is a workable budget: the boundary accrues a zero share and pays the period
   // in full.
   BOOST_REQUIRE_EQUAL( success(), setemitcfg( config::system_account_name, budget_cfg(committed, 0) ) );
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );   // epoch 4
   BOOST_REQUIRE_EQUAL( get_epoch_log(4)["total_emission"].as<int64_t>(), pending );
   BOOST_REQUIRE_EQUAL( get_t5_state()["pending_emission_amount"].as<int64_t>(), 0 );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Timing
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( economic_tick_holds_emissions_before_initt5, sysio_emissions_tester ) try {
   // initt5 has not been called yet -- the readiness gate sees t5state missing and holds this
   // economic epoch's emissions. The clock itself still ticks: both clocks reach index 1.
   create_t5_holding_accounts();

   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state(EPOCH) );

   BOOST_REQUIRE_EQUAL( economic_epoch_index(), 1u );
   BOOST_REQUIRE_EQUAL( consensus_epoch_index(), 1u );
   BOOST_REQUIRE( get_t5_state().is_null() );

   // The open block episode is keyed by its first economic epoch.
   auto bl = get_blocklog_row(1u);
   BOOST_REQUIRE( !bl.is_null() );
   BOOST_REQUIRE_EQUAL( bl["epoch_index"].as<uint32_t>(),  1u );
   BOOST_REQUIRE_EQUAL( bl["last_epoch_index"].as<uint32_t>(), 1u );
   BOOST_REQUIRE_EQUAL( bl["reason"].as_string(), "EMISSIONS_BLOCK_REASON_STATE_UNINITIALIZED" );
   BOOST_REQUIRE_EQUAL( bl["blocked_epochs"].as<uint32_t>(),  1u );
   // attempted_emission is 0 here -- gate never reached emission compute (no t5state).
   BOOST_REQUIRE_EQUAL( bl["attempted_emission"].as<int64_t>(), 0 );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( gate_block_episode_spans_blocked_epochs, sysio_emissions_tester ) try {
   // Two consecutive blocked economic epochs refresh the ONE episode row: blocked_epochs counts
   // them, last_epoch_index and last_blocked_at move, and first_blocked_at dates the episode.
   create_t5_holding_accounts();

   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state(EPOCH) );

   auto bl1 = get_blocklog_row(1u);
   BOOST_REQUIRE( !bl1.is_null() );
   const uint32_t first_blocked_at = bl1["last_blocked_at"].as<uint32_t>();

   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state(EPOCH) );
   BOOST_REQUIRE_EQUAL( economic_epoch_index(), 2u );

   auto bl2 = get_blocklog_row(1u);
   BOOST_REQUIRE( !bl2.is_null() );
   BOOST_REQUIRE( get_blocklog_row(2u).is_null() );
   BOOST_REQUIRE_EQUAL( bl2["blocked_epochs"].as<uint32_t>(), 2u );
   BOOST_REQUIRE_EQUAL( bl2["last_epoch_index"].as<uint32_t>(), 2u );
   BOOST_REQUIRE_GE( bl2["last_blocked_at"].as<uint32_t>(), first_blocked_at );
   BOOST_REQUIRE_EQUAL( bl2["first_blocked_at"].as<uint32_t>(), bl1["first_blocked_at"].as<uint32_t>() );
   BOOST_REQUIRE_EQUAL( bl2["reason"].as_string(), "EMISSIONS_BLOCK_REASON_STATE_UNINITIALIZED" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( gate_block_reason_change_updates_row, sysio_emissions_tester ) try {
   // First block: STATE_UNINITIALIZED (no initt5).
   // Second block: switch to TREASURY_EXHAUSTED by initt5'ing AND configuring
   // a tight cfg whose remaining is zero. Reason changes; row is updated and
   // first_blocked_at is preserved (still records the original block time).
   create_t5_holding_accounts();

   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state(EPOCH) );

   auto bl1 = get_blocklog_row(1u);
   BOOST_REQUIRE( !bl1.is_null() );
   BOOST_REQUIRE_EQUAL( bl1["reason"].as_string(), "EMISSIONS_BLOCK_REASON_STATE_UNINITIALIZED" );
   const uint32_t orig_blocked_at = bl1["first_blocked_at"].as<uint32_t>();

   // Reconfigure with t5_distributable == t5_floor so remaining is zero.
   auto cfg = mvo()
      ("t1_allocation",          T1_ALLOCATION.get_amount())
      ("t2_allocation",          T2_ALLOCATION.get_amount())
      ("t3_allocation",          T3_ALLOCATION.get_amount())
      ("t1_duration",            T1_DURATION) ("t2_duration", T2_DURATION) ("t3_duration", T3_DURATION)
      ("min_claimable",          MIN_CLAIMABLE_AMOUNT)
      ("t5_distributable",       int64_t(125000000000000000LL))
      ("t5_floor",               int64_t(125000000000000000LL))
      ("target_annual_decay_bps", TARGET_ANNUAL_DECAY_BPS)
      ("annual_initial_emission", int64_t(0))
      ("annual_max_emission",     ANNUAL_MAX_EMISSION) ("annual_min_emission", int64_t(0))
      ("compute_bps",            COMPUTE_BPS)
      ("capex_bps",              CAPEX_BPS)   ("governance_bps", uint16_t(1000))
      ("producer_bps",           PRODUCER_BPS)("batch_op_bps", uint16_t(3000))
      ("standby_end_rank",       T_STANDBY_END_RANK)("standby_bps", T_STANDBY_BPS)
      ("epoch_log_retention_count", uint32_t(8640))("pay_cadence_epochs", uint16_t(1));
   BOOST_REQUIRE_EQUAL( success(), setemitcfg(config::system_account_name, cfg) );
   BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );

   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state(EPOCH) );

   auto bl2 = get_blocklog_row(1u);
   BOOST_REQUIRE( !bl2.is_null() );
   BOOST_REQUIRE_EQUAL( bl2["reason"].as_string(), "EMISSIONS_BLOCK_REASON_TREASURY_EXHAUSTED" );
   BOOST_REQUIRE_EQUAL( bl2["first_blocked_at"].as<uint32_t>(), orig_blocked_at );
   BOOST_REQUIRE_EQUAL( bl2["blocked_epochs"].as<uint32_t>(), 2u );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( gate_block_clears_on_unblock, sysio_emissions_tester ) try {
   // Gate fails (no initt5), the episode row appears, then the gate passes after initt5 -- the
   // first economic epoch whose emissions pass closes the episode.
   create_t5_holding_accounts();

   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state(EPOCH) );
   BOOST_REQUIRE( !get_blocklog_row(1u).is_null() );

   BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );

   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state(EPOCH) );

   BOOST_REQUIRE_EQUAL( economic_epoch_index(), 2u );
   BOOST_REQUIRE( get_blocklog_row(1u).is_null() );
   BOOST_REQUIRE_EQUAL( get_t5_state()["epoch_count"].as<uint64_t>(), 1u );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( economic_clock_catches_up_on_a_fixed_grid, sysio_emissions_tester ) try {
   // A start time three and a half epochs in the past: after the network genesis the crank opens
   // epochs 1..4 back to back, each dated by the grid rather than by when it ran, then waits.
   create_t5_holding_accounts();
   constexpr uint32_t epoch_secs = 60;
   const uint32_t start = head_secs() - 3 * epoch_secs - epoch_secs / 2;
   BOOST_REQUIRE_EQUAL( success(), seteconomy(epoch_secs, tpsec(start)) );
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );   // network genesis + economic epoch 1
   auto tick = [&](uint32_t index) {
      return push_epoch_action(EPOCH, "tickeconomy"_n, mvo()("epoch_index", index));
   };
   // Out of order is refused either way. Fresh blocks keep the repeated pushes from being duplicates.
   produce_blocks(1);
   require_substr( tick(1), "economic epoch_index is not the next economic epoch" );
   require_substr( tick(3), "economic epoch_index is not the next economic epoch" );
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL( success(), tick(2) );
   BOOST_REQUIRE_EQUAL( success(), tick(3) );
   BOOST_REQUIRE_EQUAL( success(), tick(4) );
   require_substr( tick(5), "economic epoch boundary has not passed" );

   auto data = get_row_by_account(EPOCH, EPOCH, "economystate"_n, "economystate"_n);
   const auto economy = epoch_abi_ser.binary_to_variant("economic_state", data, fixture_abi_yield_function());
   BOOST_REQUIRE_EQUAL( economy["current_epoch_index"].as<uint32_t>(), 4u );
   BOOST_REQUIRE( economy["current_epoch_start"].as<fc::time_point>() ==
                  fc::time_point(fc::seconds(start + 3 * epoch_secs)) );
   // Every caught-up epoch accrued, and before the clock first reached the grid each pay epoch paid its own period.
   BOOST_REQUIRE( economy["caught_up"].as_bool() );
   BOOST_REQUIRE_EQUAL( get_t5_state()["epoch_count"].as<uint64_t>(), 4u );
   BOOST_REQUIRE_EQUAL( get_t5_state()["pending_emission_amount"].as<int64_t>(), int64_t(0) );
   for (uint32_t index = 1; index <= 4; ++index) {
      BOOST_REQUIRE_EQUAL( index, get_epoch_log(index)["economic_epoch_index"].as<uint32_t>() );
   }
   // The consensus clock did not move with it.
   BOOST_REQUIRE_EQUAL( consensus_epoch_index(), 1u );

   produce_blocks(2 * epoch_secs);
   BOOST_REQUIRE_EQUAL( success(), tick(5) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( seteconomy_start_time_is_fixed_once_ticked, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   const uint32_t start = head_secs();
   BOOST_REQUIRE_EQUAL( success(), seteconomy(60, tpsec(start)) );
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   require_substr( seteconomy(60, tpsec(start - 60)), "economic start_time is fixed once the economic clock has started" );
   // The duration may still change; boundaries after the current one use it.
   BOOST_REQUIRE_EQUAL( success(), seteconomy(120, tpsec(start)) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( economic_clock_runs_while_consensus_is_paused, sysio_emissions_tester ) try {
   // A dispute pause stops the consensus epoch; the economic clock keeps ticking and paying.
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_EQUAL( success(), push_epoch_action(CHALG, "pause"_n, mvo()("chain_code", EPOCH_CHAIN)) );

   produce_blocks(130);
   require_substr( push_epoch_action(EPOCH, "advance"_n, mvo()("chain_code", EPOCH_CHAIN)),
                   "epoch advancement is paused" );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_EQUAL( economic_epoch_index(), 2u );
   BOOST_REQUIRE_EQUAL( consensus_epoch_index(), 1u );
   BOOST_REQUIRE_EQUAL( get_t5_state()["epoch_count"].as<uint64_t>(), 2u );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( emissions_pay_and_claim_while_the_andon_cord_is_pulled, sysio_emissions_tester ) try {
   // The andon cord freezes depot custody exits; emissions keep accruing and paying, and both claims pay out.
   const account_name owner    = "nodeandon"_n;
   const account_name producer = "producera"_n;
   create_t5_holding_accounts();
   create_user_accounts({ owner });
   setup_producers(3);
   wait_for_producer_schedule();
   produce_complete_cycles(3, 2);
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   const uint32_t vested_start = head_secs() - (T1_DURATION + 10);
   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(vested_start) ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, owner, 1 ) );

   namespace andon = sysio_system::test_support::andon;
   // Under sysio.system a new account has only base RAM; grant what the contract image needs.
   create_accounts({ andon::account });
   control->get_mutable_resource_limits_manager().set_account_limits(andon::account, 1024 * 1024, -1, -1, false);
   produce_blocks();
   abi_serializer andon_ser;
   andon::deploy(*this, andon_ser, contracts::andon_wasm(), contracts::andon_abi());
   BOOST_REQUIRE_EQUAL( success(), andon::pull(*this, andon_ser) );
   const fc::variant cord = andon_ser.binary_to_variant(
      "cord_state", get_row_by_account(andon::account, andon::account, "cord"_n, "cord"_n),
      fixture_abi_yield_function());
   BOOST_REQUIRE( cord["pulled"].as_bool() );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_EQUAL( get_t5_state()["epoch_count"].as<uint64_t>(), 2u );

   const int64_t owed = pay_claimable(producer);
   BOOST_REQUIRE_GT( owed, 0 );
   const int64_t producer_before = get_wire_balance(producer).get_amount();
   BOOST_REQUIRE_EQUAL( success(), push_system_action(producer, "claimpay"_n, mvo()("account_name", producer)) );
   BOOST_REQUIRE_EQUAL( producer_before + owed, get_wire_balance(producer).get_amount() );

   const asset vested = viewnodedist( owner ).claimable;
   BOOST_REQUIRE_EQUAL( vested, T1_ALLOCATION );
   const asset owner_before = get_wire_balance( owner );
   BOOST_REQUIRE_EQUAL( success(), claimnodedis( owner, owner ) );
   BOOST_REQUIRE_EQUAL( get_wire_balance( owner ), owner_before + vested );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( a_held_first_payout_decays_after_its_pay_epoch, sysio_emissions_tester ) try {
   // The first pay period accrues the initial share only for its scheduled epochs. Held past its pay epoch, the
   // period keeps accruing at the decayed rate, as it would have after paying.
   constexpr uint32_t held_epochs = 3;
   const account_name drain = "helddrain"_n;
   create_t5_holding_accounts();
   create_user_accounts({ drain });
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   base_tester::push_action(TOKEN, "transfer"_n,
      vector<permission_level>{{ config::system_account_name, "active"_n }},
      mvo()("from", config::system_account_name)("to", drain)
           ("quantity", get_wire_balance(config::system_account_name))("memo", "hold every payout"));
   produce_blocks(1);

   const int64_t initial = test_scale_annual_to_epoch(ANNUAL_INITIAL_EMISSION, T_EPOCH_SECS);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );   // the first pay epoch that spends, held
   BOOST_REQUIRE( !get_blocklog_row(1).is_null() );            // the episode the tick before initt5 opened
   BOOST_REQUIRE_EQUAL( 0u, get_t5_state()["epoch_count"].as<uint64_t>() );
   BOOST_REQUIRE_EQUAL( initial, get_t5_state()["pending_emission_amount"].as<int64_t>() );

   int64_t share = initial;
   for (uint32_t held = 0; held < held_epochs; ++held) {
      const int64_t pending_before = get_t5_state()["pending_emission_amount"].as<int64_t>();
      produce_blocks(130);
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      const int64_t decayed = std::clamp(test_apply_decay(share, TARGET_ANNUAL_DECAY_BPS, T_EPOCH_SECS),
                                         test_scale_annual_to_epoch(ANNUAL_MIN_EMISSION, T_EPOCH_SECS),
                                         test_scale_annual_to_epoch(ANNUAL_MAX_EMISSION, T_EPOCH_SECS));
      BOOST_REQUIRE_LT( decayed, share );
      BOOST_REQUIRE_EQUAL( decayed, get_t5_state()["pending_emission_amount"].as<int64_t>() - pending_before );
      share = decayed;
   }
   BOOST_REQUIRE_EQUAL( 0u, get_t5_state()["epoch_count"].as<uint64_t>() );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( a_late_crank_pays_every_overdue_periods_producer_pool_once, sysio_emissions_tester ) try {
   // Three boundaries pass with no tick. The two pay ticks run while a later boundary has passed defer their payouts,
   // and the tick that reaches the grid pays all three periods' pools in one payout, over all three periods' slots, to
   // every block counted since the last payout: full production draws the whole active slice of all three.
   const vector<account_name> producers{ "producera"_n, "producerb"_n, "producerc"_n };
   create_t5_holding_accounts();
   setup_producers(3);
   wait_for_producer_schedule();
   produce_complete_cycles(3, 2);
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   // Catch up to the grid, then pay the next epoch as its boundary passes, so the block counters reset on the grid.
   do {
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   } while (economic_epoch_due());
   cross_economic_boundaries(1);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   constexpr uint32_t overdue = 3;
   cross_economic_boundaries(overdue);
   const uint64_t payouts = get_t5_state()["epoch_count"].as<uint64_t>();
   for (uint32_t deferred = 1; deferred < overdue; ++deferred) {
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      BOOST_REQUIRE_EQUAL( payouts, get_t5_state()["epoch_count"].as<uint64_t>() );
      BOOST_REQUIRE( get_epoch_log(economic_epoch_index()).is_null() );
      BOOST_REQUIRE( get_blocklog_row(economic_epoch_index()).is_null() );
   }

   std::map<account_name, uint32_t> blocks;
   std::map<account_name, int64_t>  owed;
   uint64_t produced = 0;
   for (const auto& p : producers) {
      blocks[p] = unpaid_blocks_of(p);
      owed[p]   = pay_claimable(p);
      produced += blocks.at(p);
   }
   const uint64_t slots = overdue * test_nominal_slots(T_EPOCH_SECS);
   BOOST_REQUIRE_EQUAL( slots, produced );
   const int64_t pending = get_t5_state()["pending_emission_amount"].as<int64_t>();

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE( !economic_epoch_due() );
   const auto state = get_t5_state();
   BOOST_REQUIRE_EQUAL( payouts + 1, state["epoch_count"].as<uint64_t>() );
   const auto log = get_epoch_log(economic_epoch_index());
   BOOST_REQUIRE_EQUAL( pending + state["last_epoch_emission"].as<int64_t>(), log["total_emission"].as<int64_t>() );
   const int64_t active_pool = test_active_pool(log["compute_amount"].as<int64_t>());
   int64_t paid = 0;
   for (const auto& p : producers) {
      const int64_t got = pay_claimable(p) - owed.at(p);
      BOOST_REQUIRE_EQUAL( test_block_pay(active_pool, blocks.at(p), slots), got );
      BOOST_REQUIRE_EQUAL( 0u, unpaid_blocks_of(p) );
      paid += got;
   }
   BOOST_REQUIRE_GT( paid, active_pool - static_cast<int64_t>(producers.size()) );
} FC_LOG_AND_RETHROW()

/// Emissions fixture whose every economic epoch accrues one flat batch pool, paid by duty, with batch operators
/// registered and a way to hold a payout by moving sysio's WIRE out and back.
class merged_catch_up_tester : public sysio_emissions_tester {
public:
   /// One economic epoch's batch pool: 100 WIRE.
   static constexpr int64_t pool = 100'000'000'000;

   const account_name alice = "batchalice"_n;
   const account_name bob   = "batchbob"_n;
   const account_name drain = "helddrain"_n;

   /// What `hold_payouts` leaves in sysio's balance: less than any period's total.
   const asset kept = asset::from_string("1.000000000 WIRE");

   /// Register the operators, configure the flat pool and run the first tick, which reaches the grid and so closes the
   /// first period without spending it.
   void start() {
      create_t5_holding_accounts();
      create_accounts({ alice, bob }, false, false, false, true);
      for (const auto& op : { alice, bob }) {
         BOOST_REQUIRE_EQUAL( success(), register_operator(op, OperatorType::OPERATOR_TYPE_BATCH, true) );
      }
      create_user_accounts({ drain });
      BOOST_REQUIRE_EQUAL( success(), setemitcfg(config::system_account_name, flat_batch_pool_cfg(pool)) );
      BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      BOOST_REQUIRE_EQUAL( 1u, payouts() );
   }

   /// Payouts so far.
   uint64_t payouts() { return get_t5_state()["epoch_count"].as<uint64_t>(); }

   /// Move all but `kept` of sysio's WIRE to `drain`, so the next payout is held for balance.
   void hold_payouts() { transfer_wire(config::system_account_name, drain, get_wire_balance(config::system_account_name) - kept); }

   /// Move the WIRE back.
   void release_payouts() { transfer_wire(drain, config::system_account_name, get_wire_balance(drain)); }

   /// Tick the next economic epoch and require it to defer its payout: no payout, no epochlog row, and the open block
   /// episode, if any, exactly as it was.
   void tick_defers() {
      const uint64_t    paid = payouts();
      const std::string open = open_block_episode();
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      BOOST_REQUIRE( economic_epoch_due() );
      BOOST_REQUIRE_EQUAL( paid, payouts() );
      BOOST_REQUIRE( get_epoch_log(economic_epoch_index()).is_null() );
      BOOST_REQUIRE_EQUAL( open, open_block_episode() );
   }

   /// Start a grid `reaching_tick` epochs less half of one in the past at pay cadence `cadence`, with Alice serving every
   /// epoch, and tick it to the grid. `closed` maps each tick that closes a period on the way, the one reaching the grid
   /// included, to that period's pools: each closes it without spending, and no other tick pays out. The first payout
   /// that spends, `cadence` epochs after the reaching tick, then pays only its own period's pools, for all her units.
   void catch_up_to_the_grid( uint16_t cadence, uint32_t reaching_tick, const std::map<uint32_t, int64_t>& closed ) {
      create_t5_holding_accounts();
      create_accounts({ alice }, false, false, false, true);
      BOOST_REQUIRE_EQUAL( success(), register_operator(alice, OperatorType::OPERATOR_TYPE_BATCH, true) );
      mvo cfg(flat_batch_pool_cfg(pool));
      cfg("pay_cadence_epochs", cadence);
      BOOST_REQUIRE_EQUAL( success(), setemitcfg(config::system_account_name, cfg) );
      BOOST_REQUIRE_EQUAL( success(), seteconomy(T_EPOCH_SECS,
                                                 tpsec(head_secs() - reaching_tick * T_EPOCH_SECS + T_EPOCH_SECS / 2)) );
      BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );

      BOOST_REQUIRE_EQUAL( success(), rcrdduty(1, { alice }) );
      for (uint32_t epoch = 1; epoch <= reaching_tick; ++epoch) {
         BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
         BOOST_REQUIRE_EQUAL( epoch == reaching_tick, economic_clock_caught_up() );
         const auto closing = closed.find(epoch);
         if (closing != closed.end()) {
            require_catch_up_payout_row(epoch, closing->second * pool);
         } else {
            BOOST_REQUIRE( get_epoch_log(epoch).is_null() );
         }
         BOOST_REQUIRE_EQUAL( success(), rcrdduty(epoch + 1, { alice }) );
      }
      BOOST_REQUIRE_EQUAL( closed.size(), payouts() );
      BOOST_REQUIRE_EQUAL( reaching_tick + 1, get_t5_state()["period_start_epoch"].as<uint32_t>() );
      BOOST_REQUIRE_EQUAL( int64_t(0), get_t5_state()["pending_emission_amount"].as<int64_t>() );
      BOOST_REQUIRE_EQUAL( int64_t(0), get_t5_state()["total_distributed"].as<int64_t>() );
      BOOST_REQUIRE_EQUAL( uint64_t(reaching_tick + 1) * T_EPOCH_SECS,
                           get_duty_state()["open_seat_seconds"].as<uint64_t>() );
      BOOST_REQUIRE_EQUAL( int64_t(0), pay_claimable(alice) );

      const uint32_t first_spending = reaching_tick + cadence;
      for (uint32_t epoch = reaching_tick + 1; epoch <= first_spending; ++epoch) {
         cross_economic_boundaries(1);
         BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
         BOOST_REQUIRE( !economic_epoch_due() );
         BOOST_REQUIRE_EQUAL( epoch == first_spending, !get_epoch_log(epoch).is_null() );
      }
      BOOST_REQUIRE_EQUAL( closed.size() + 1, payouts() );
      const fc::variant paid = get_epoch_log(first_spending);
      BOOST_REQUIRE_EQUAL( cadence * pool, paid["total_emission"].as<int64_t>() );
      BOOST_REQUIRE_EQUAL( cadence * pool, paid["batch_emission"].as<int64_t>() );
      BOOST_REQUIRE_EQUAL( cadence * pool, pay_claimable(alice) );
      BOOST_REQUIRE_EQUAL( cadence * pool, get_t5_state()["total_distributed"].as<int64_t>() );
   }

   /// The open emissions block episode as JSON, or empty when none is open.
   std::string open_block_episode() {
      for (uint32_t index = 1; index <= economic_epoch_index(); ++index) {
         const fc::variant row = get_blocklog_row(index);
         if (!row.is_null()) return fc::json::to_string(row, fc::time_point::maximum());
      }
      return {};
   }

private:
   void transfer_wire( account_name from, account_name to, const asset& quantity ) {
      base_tester::push_action(TOKEN, "transfer"_n, vector<permission_level>{{ from, "active"_n }},
         mvo()("from", from)("to", to)("quantity", quantity)("memo", "hold a payout"));
   }
};

BOOST_FIXTURE_TEST_CASE( a_late_crank_pays_an_idle_periods_batch_pool_to_the_merged_periods_duty,
                         merged_catch_up_tester ) try {
   // Alice serves in one period, nobody in the next, Bob in the one after, and no tick runs until all three have
   // passed. The two pay ticks run while a later boundary has passed defer, and the tick that reaches the grid pays
   // the three pools in one payout to the two seats of duty counted since the last one: each operator draws one and a
   // half pools, and nothing is retained.
   start();
   const uint32_t opened = economic_epoch_index();
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(1, { alice }) );
   cross_economic_boundaries(2);
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(2, { bob }) );
   cross_economic_boundaries(1);
   BOOST_REQUIRE_EQUAL( 2u * T_EPOCH_SECS, get_duty_state()["open_seat_seconds"].as<uint64_t>() );

   tick_defers();
   tick_defers();
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE( !economic_epoch_due() );
   BOOST_REQUIRE_EQUAL( 3 * pool / 2, pay_claimable(alice) );
   BOOST_REQUIRE_EQUAL( 3 * pool / 2, pay_claimable(bob) );
   const auto paid = get_epoch_log(opened + 3);
   BOOST_REQUIRE_EQUAL( 3 * pool, paid["batch_emission"].as<int64_t>() );
   BOOST_REQUIRE_EQUAL( int64_t(0), paid["batch_emission_retained"].as<int64_t>() );
   BOOST_REQUIRE( paid["batch_settled"].as_bool() );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( a_past_start_keeps_each_pre_launch_batch_pool_in_the_treasury, merged_catch_up_tester ) try {
   // A grid started two and a half epochs in the past. No pay tick through the one that reaches the grid spends its
   // period, though Alice serves before and during the catch-up: her duty carries, and the next tick pays it its own
   // period's pool only. From then on a late crank merges, and its payout spends.
   create_t5_holding_accounts();
   create_accounts({ alice }, false, false, false, true);
   BOOST_REQUIRE_EQUAL( success(), register_operator(alice, OperatorType::OPERATOR_TYPE_BATCH, true) );
   BOOST_REQUIRE_EQUAL( success(), setemitcfg(config::system_account_name, flat_batch_pool_cfg(pool)) );
   BOOST_REQUIRE_EQUAL( success(), seteconomy(T_EPOCH_SECS, tpsec(head_secs() - 2 * T_EPOCH_SECS - T_EPOCH_SECS / 2)) );
   BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );

   constexpr uint32_t reaching_tick = 3;
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(1, { alice }) );
   for (uint32_t epoch = 1; epoch <= reaching_tick; ++epoch) {
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      BOOST_REQUIRE_EQUAL( epoch < reaching_tick, economic_epoch_due() );
      BOOST_REQUIRE_EQUAL( epoch == reaching_tick, economic_clock_caught_up() );
      BOOST_REQUIRE_EQUAL( epoch, payouts() );
      require_catch_up_payout_row(epoch, pool);
      BOOST_REQUIRE_EQUAL( uint64_t(epoch) * T_EPOCH_SECS, get_duty_state()["open_seat_seconds"].as<uint64_t>() );
      BOOST_REQUIRE_EQUAL( int64_t(0), pay_claimable(alice) );
      BOOST_REQUIRE_EQUAL( success(), rcrdduty(epoch + 1, { alice }) );
   }
   BOOST_REQUIRE_EQUAL( int64_t(0), get_t5_state()["total_distributed"].as<int64_t>() );

   cross_economic_boundaries(1);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE( !economic_epoch_due() );
   BOOST_REQUIRE_EQUAL( 4u, payouts() );
   BOOST_REQUIRE_EQUAL( pool, get_epoch_log(4)["total_emission"].as<int64_t>() );
   BOOST_REQUIRE_EQUAL( int64_t(0), get_epoch_log(4)["batch_emission_retained"].as<int64_t>() );
   BOOST_REQUIRE_EQUAL( 0u, get_duty_state()["open_seat_seconds"].as<uint64_t>() );
   BOOST_REQUIRE_EQUAL( pool, pay_claimable(alice) );
   BOOST_REQUIRE_EQUAL( pool, get_t5_state()["total_distributed"].as<int64_t>() );

   // Caught up: two boundaries pass with no tick, and the late crank merges them into one payout.
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(5, { alice }) );
   cross_economic_boundaries(2);
   tick_defers();
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE( !economic_epoch_due() );
   BOOST_REQUIRE_EQUAL( 5u, payouts() );
   BOOST_REQUIRE_EQUAL( 2 * pool, get_epoch_log(economic_epoch_index())["total_emission"].as<int64_t>() );
   BOOST_REQUIRE_EQUAL( 3 * pool, pay_claimable(alice) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( a_past_start_keeps_each_pre_launch_batch_pool_in_the_treasury_at_a_pay_cadence_of_two,
                         merged_catch_up_tester ) try {
   // As above with two economic epochs to a pay period and a grid four and a half epochs in the past: the periods
   // ending at epochs 1, 3 and 5 spend nothing, the last on the tick that reaches the grid, though Alice serves
   // throughout; the next period, epochs 6 and 7, pays all her duty.
   constexpr uint16_t cadence       = 2;
   constexpr uint32_t reaching_tick = 5;
   create_t5_holding_accounts();
   create_accounts({ alice }, false, false, false, true);
   BOOST_REQUIRE_EQUAL( success(), register_operator(alice, OperatorType::OPERATOR_TYPE_BATCH, true) );
   mvo cfg(flat_batch_pool_cfg(pool));
   cfg("pay_cadence_epochs", cadence);
   BOOST_REQUIRE_EQUAL( success(), setemitcfg(config::system_account_name, cfg) );
   BOOST_REQUIRE_EQUAL( success(), seteconomy(T_EPOCH_SECS, tpsec(head_secs() - 4 * T_EPOCH_SECS - T_EPOCH_SECS / 2)) );
   BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );

   BOOST_REQUIRE_EQUAL( success(), rcrdduty(1, { alice }) );
   for (uint32_t epoch = 1; epoch <= reaching_tick; ++epoch) {
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      BOOST_REQUIRE_EQUAL( epoch < reaching_tick, economic_epoch_due() );
      BOOST_REQUIRE_EQUAL( epoch == reaching_tick, economic_clock_caught_up() );
      BOOST_REQUIRE_EQUAL( success(), rcrdduty(epoch + 1, { alice }) );
   }
   BOOST_REQUIRE_EQUAL( 3u, payouts() );
   require_catch_up_payout_row(1, pool);
   require_catch_up_payout_row(3, cadence * pool);
   require_catch_up_payout_row(5, cadence * pool);
   BOOST_REQUIRE_EQUAL( 6u * T_EPOCH_SECS, get_duty_state()["open_seat_seconds"].as<uint64_t>() );
   BOOST_REQUIRE_EQUAL( int64_t(0), pay_claimable(alice) );

   for (uint32_t epoch = 6; epoch <= 7; ++epoch) {
      cross_economic_boundaries(1);
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      BOOST_REQUIRE( !economic_epoch_due() );
   }
   BOOST_REQUIRE_EQUAL( 4u, payouts() );
   BOOST_REQUIRE_EQUAL( cadence * pool, get_epoch_log(7)["batch_emission"].as<int64_t>() );
   BOOST_REQUIRE_EQUAL( cadence * pool, pay_claimable(alice) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( a_catch_up_ending_between_pay_ticks_closes_its_period_at_a_pay_cadence_of_two,
                         merged_catch_up_tester ) try {
   // Two economic epochs to a pay period and a grid three and a half epochs in the past: the periods ending at epochs 1
   // and 3 spend nothing, and the tick reaching the grid at epoch 4, though no pay epoch, closes its one-epoch period
   // the same way. The next period, epochs 5 and 6, pays only its own two pools.
   catch_up_to_the_grid(2, 4, { {1, 1}, {3, 2}, {4, 1} });
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( a_catch_up_ending_between_pay_ticks_closes_its_period_at_a_pay_cadence_of_three,
                         merged_catch_up_tester ) try {
   // Three economic epochs to a pay period: the period ending at epoch 2 spends nothing, and the tick reaching the grid
   // at epoch 4 closes epochs 3 and 4 the same way. The next period, epochs 5 to 7, pays only its own three pools.
   catch_up_to_the_grid(3, 4, { {2, 2}, {4, 2} });
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( a_catch_up_payout_spends_nothing_and_is_never_held_for_balance, merged_catch_up_tester ) try {
   // The treasury holds less than any period's total while a grid started two and a half epochs in the past catches
   // up. A payout that does not spend is never held: each through the tick reaching the grid closes its period with no
   // block episode and the balance untouched. The next tick spends, so the short balance holds it; with the balance
   // back, the tick after pays both periods.
   create_t5_holding_accounts();
   create_accounts({ alice }, false, false, false, true);
   BOOST_REQUIRE_EQUAL( success(), register_operator(alice, OperatorType::OPERATOR_TYPE_BATCH, true) );
   create_user_accounts({ drain });
   BOOST_REQUIRE_EQUAL( success(), setemitcfg(config::system_account_name, flat_batch_pool_cfg(pool)) );
   BOOST_REQUIRE_EQUAL( success(), seteconomy(T_EPOCH_SECS, tpsec(head_secs() - 2 * T_EPOCH_SECS - T_EPOCH_SECS / 2)) );
   BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(1, { alice }) );
   hold_payouts();
   BOOST_REQUIRE_EQUAL( kept, get_wire_balance(config::system_account_name) );

   constexpr uint32_t reaching_tick = 3;
   for (uint32_t epoch = 1; epoch <= reaching_tick; ++epoch) {
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      BOOST_REQUIRE_EQUAL( epoch == reaching_tick, economic_clock_caught_up() );
      BOOST_REQUIRE_EQUAL( epoch, payouts() );
      BOOST_REQUIRE( open_block_episode().empty() );
      require_catch_up_payout_row(epoch, pool);
      BOOST_REQUIRE_EQUAL( kept, get_wire_balance(config::system_account_name) );
      BOOST_REQUIRE_EQUAL( int64_t(0), get_t5_state()["pending_emission_amount"].as<int64_t>() );
   }
   BOOST_REQUIRE_EQUAL( int64_t(0), get_t5_state()["total_distributed"].as<int64_t>() );

   cross_economic_boundaries(1);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_EQUAL( 3u, payouts() );
   BOOST_REQUIRE_EQUAL( "EMISSIONS_BLOCK_REASON_BALANCE_INSUFFICIENT",
                        get_blocklog_row(economic_epoch_index())["reason"].as_string() );

   release_payouts();
   cross_economic_boundaries(1);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE( open_block_episode().empty() );
   BOOST_REQUIRE_EQUAL( 4u, payouts() );
   BOOST_REQUIRE_EQUAL( 2 * pool, get_epoch_log(economic_epoch_index())["total_emission"].as<int64_t>() );
   BOOST_REQUIRE_EQUAL( 2 * pool, pay_claimable(alice) );
} FC_LOG_AND_RETHROW()

/// Emissions fixture for the economic clock's first payouts: 21 producers produce, one more ranks as a standby with no
/// block scheduled, and a batch operator is registered.
class launch_payout_tester : public sysio_emissions_tester {
public:
   const account_name batch_op = "batchalice"_n;
   /// The producer ranked just past the active set.
   const account_name standby  = producer_name_at(T_ACTIVE_PRODUCER_COUNT);

   /// Register the producers and the batch operator, and let the active producers make a full rotation.
   void start_producing() {
      create_t5_holding_accounts();
      setup_producers(T_STANDBY_START_RANK);
      create_accounts({ batch_op }, false, false, false, true);
      BOOST_REQUIRE_EQUAL( success(), register_operator(batch_op, OperatorType::OPERATOR_TYPE_BATCH, true) );
      wait_for_producer_schedule();
      produce_complete_cycles(T_ACTIVE_PRODUCER_COUNT, 1);
   }

   /// Every producer's counted, unpaid blocks.
   std::map<account_name, uint32_t> counted_blocks() {
      std::map<account_name, uint32_t> blocks;
      for (uint32_t i = 0; i < T_STANDBY_START_RANK; ++i) {
         blocks[producer_name_at(i)] = unpaid_blocks_of(producer_name_at(i));
      }
      return blocks;
   }

   /// Require economic epoch `epoch_index`'s payout, the first to spend, to have split its own one-epoch period and
   /// nothing more: every block in `blocks` at its active slice's rate, the standby the retainer of `standby_position`,
   /// and `batch_op` the whole batch pool for its duty, consuming every count.
   void require_first_operator_payout(uint32_t epoch_index, const std::map<account_name, uint32_t>& blocks,
                                      uint32_t standby_position) {
      const auto log = get_epoch_log(epoch_index);
      const int64_t total = log["total_emission"].as<int64_t>();
      BOOST_REQUIRE_EQUAL( get_t5_state()["last_epoch_emission"].as<int64_t>(), total );
      BOOST_REQUIRE_EQUAL( test_split_bps(total, CAPEX_BPS), log["capex_amount"].as<int64_t>() );
      BOOST_REQUIRE_EQUAL( test_split_bps(total, GOV_BPS), log["governance_amount"].as<int64_t>() );
      const int64_t compute = log["compute_amount"].as<int64_t>();
      BOOST_REQUIRE_EQUAL( test_split_bps(total, COMPUTE_BPS), compute );

      uint64_t produced = 0;
      for (const auto& [producer, count] : blocks) produced += count;
      const uint64_t divisor     = std::max<uint64_t>(test_nominal_slots(T_EPOCH_SECS), produced);
      const int64_t  active_pool = test_active_pool(compute);
      int64_t block_paid = 0;
      for (const auto& [producer, count] : blocks) {
         const int64_t block_pay = test_block_pay(active_pool, count, divisor);
         const int64_t retainer  =
            producer == standby ? test_standby_pay(test_standby_pool(compute), standby_position) : 0;
         BOOST_REQUIRE_EQUAL( block_pay + retainer, pay_claimable(producer) );
         BOOST_REQUIRE_EQUAL( 0u, unpaid_blocks_of(producer) );
         block_paid += block_pay;
      }
      BOOST_REQUIRE_LE( block_paid, active_pool );

      const int64_t batch_pool = compute - test_split_bps(compute, PRODUCER_BPS);
      BOOST_REQUIRE_EQUAL( batch_pool, log["batch_emission"].as<int64_t>() );
      BOOST_REQUIRE_EQUAL( int64_t(0), log["batch_emission_retained"].as<int64_t>() );
      BOOST_REQUIRE_EQUAL( batch_pool, pay_claimable(batch_op) );
      BOOST_REQUIRE_EQUAL( 0u, get_duty_state()["open_seat_seconds"].as<uint64_t>() );
   }
};

BOOST_FIXTURE_TEST_CASE( a_past_start_carries_live_blocks_and_duty_to_the_first_payout_after_catching_up,
                         launch_payout_tester ) try {
   // Producers are producing and the batch operator has served when the grid starts 150 s (two and a half epochs)
   // before the first tick, and both keep at it through the catch-up. No payout through the tick that reaches the grid
   // spends, though that tick closes a period that ended before it: no producer, standby or batch operator is
   // credited, neither capex nor governance is pushed, and no count is consumed. The next tick pays every carried block
   // and seat-second, the standby's retainer, and capex and governance, from its own period alone.
   const account_name capex_account = "sysio.ops"_n;
   const account_name gov_account   = "sysio.gov"_n;
   constexpr uint32_t reaching_tick = 3;
   start_producing();
   BOOST_REQUIRE_EQUAL( success(), seteconomy(T_EPOCH_SECS, tpsec(head_secs() - 2 * T_EPOCH_SECS - T_EPOCH_SECS / 2)) );
   BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(1, { batch_op }) );
   const asset capex_before = get_wire_balance(capex_account);
   const asset gov_before   = get_wire_balance(gov_account);

   for (uint32_t epoch = 1; epoch <= reaching_tick; ++epoch) {
      const std::map<account_name, uint32_t> before = counted_blocks();
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      BOOST_REQUIRE_EQUAL( epoch < reaching_tick, economic_epoch_due() );
      BOOST_REQUIRE_EQUAL( epoch == reaching_tick, economic_clock_caught_up() );
      BOOST_REQUIRE_EQUAL( epoch, get_t5_state()["epoch_count"].as<uint64_t>() );

      require_catch_up_payout_row(epoch, get_t5_state()["last_epoch_emission"].as<int64_t>());
      BOOST_REQUIRE_EQUAL( int64_t(0), get_t5_state()["total_distributed"].as<int64_t>() );
      BOOST_REQUIRE_EQUAL( capex_before, get_wire_balance(capex_account) );
      BOOST_REQUIRE_EQUAL( gov_before, get_wire_balance(gov_account) );
      BOOST_REQUIRE_EQUAL( int64_t(0), pay_outstanding_total() );
      for (const auto& [producer, count] : before) BOOST_REQUIRE_GE( unpaid_blocks_of(producer), count );
      BOOST_REQUIRE_EQUAL( uint64_t(epoch) * T_EPOCH_SECS, get_duty_state()["open_seat_seconds"].as<uint64_t>() );

      BOOST_REQUIRE_EQUAL( success(), rcrdduty(epoch + 1, { batch_op }) );
      produce_blocks(12);
   }
   BOOST_REQUIRE_EQUAL( int64_t(0), get_t5_state()["pending_emission_amount"].as<int64_t>() );

   cross_economic_boundaries(1);
   const uint32_t position = producer_rank_position(standby);
   BOOST_REQUIRE_EQUAL( T_STANDBY_START_RANK, position );
   const std::map<account_name, uint32_t> blocks = counted_blocks();
   BOOST_REQUIRE_EQUAL( 0u, blocks.at(standby) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE( !economic_epoch_due() );
   BOOST_REQUIRE_EQUAL( reaching_tick + 1, get_t5_state()["epoch_count"].as<uint64_t>() );
   require_first_operator_payout(reaching_tick + 1, blocks, position);
   const auto paid = get_epoch_log(reaching_tick + 1);
   BOOST_REQUIRE_EQUAL( capex_before.get_amount() + paid["capex_amount"].as<int64_t>(),
                        get_wire_balance(capex_account).get_amount() );
   BOOST_REQUIRE_EQUAL( gov_before.get_amount() + paid["governance_amount"].as<int64_t>(),
                        get_wire_balance(gov_account).get_amount() );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( an_on_time_start_spends_nothing_on_its_first_tick_and_pays_the_carried_work_on_its_second,
                         launch_payout_tester ) try {
   // The grid starts ahead while producers are producing and the batch operator has served. The first tick reaches
   // the grid, so its payout spends nothing and consumes no count. The second pays every block and seat-second counted
   // before and since the start, and the standby's retainer, from its own period's pools.
   start_producing();
   const uint32_t start = head_secs() + T_EPOCH_SECS / 2;
   BOOST_REQUIRE_EQUAL( success(), seteconomy(T_EPOCH_SECS, tpsec(start)) );
   BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );
   sysio_system::test_support::epoch_state::start_network(*this, epoch_abi_ser, EPOCH_CHAIN);   // network genesis
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(1, { batch_op }) );
   while (head_secs() < start) produce_blocks(1);

   const std::map<account_name, uint32_t> before = counted_blocks();
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE( !economic_epoch_due() );
   BOOST_REQUIRE( economic_clock_caught_up() );
   BOOST_REQUIRE_EQUAL( 1u, get_t5_state()["epoch_count"].as<uint64_t>() );
   require_catch_up_payout_row(1, get_t5_state()["last_epoch_emission"].as<int64_t>());
   BOOST_REQUIRE_EQUAL( int64_t(0), pay_outstanding_total() );
   for (const auto& [producer, count] : before) BOOST_REQUIRE_GE( unpaid_blocks_of(producer), count );
   BOOST_REQUIRE_EQUAL( 1u * T_EPOCH_SECS, get_duty_state()["open_seat_seconds"].as<uint64_t>() );

   cross_economic_boundaries(1);
   const uint32_t position = producer_rank_position(standby);
   BOOST_REQUIRE_EQUAL( T_STANDBY_START_RANK, position );
   const std::map<account_name, uint32_t> blocks = counted_blocks();
   BOOST_REQUIRE_EQUAL( 0u, blocks.at(standby) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE( !economic_epoch_due() );
   BOOST_REQUIRE_EQUAL( 2u, get_t5_state()["epoch_count"].as<uint64_t>() );
   require_first_operator_payout(2, blocks, position);
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( a_catch_up_held_for_balance_pays_the_whole_merged_period_on_the_next_tick,
                         merged_catch_up_tester ) try {
   // Two boundaries pass with no tick and the treasury is short. The first pay tick defers; the tick that reaches the
   // grid is held for balance and opens a block episode. Once the balance is back, the next on-time tick pays every
   // epoch the period ran over, deferred, held and its own, in one payout.
   start();
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(1, { alice }) );
   cross_economic_boundaries(2);
   hold_payouts();
   tick_defers();
   BOOST_REQUIRE( open_block_episode().empty() );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE( !economic_epoch_due() );
   BOOST_REQUIRE_EQUAL( 1u, payouts() );
   const fc::variant held = get_blocklog_row(economic_epoch_index());
   BOOST_REQUIRE_EQUAL( "EMISSIONS_BLOCK_REASON_BALANCE_INSUFFICIENT", held["reason"].as_string() );
   BOOST_REQUIRE_EQUAL( 2 * pool, held["attempted_emission"].as<int64_t>() );

   release_payouts();
   cross_economic_boundaries(1);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_EQUAL( 2u, payouts() );
   BOOST_REQUIRE( open_block_episode().empty() );
   BOOST_REQUIRE_EQUAL( 3 * pool, get_epoch_log(economic_epoch_index())["total_emission"].as<int64_t>() );
   BOOST_REQUIRE_EQUAL( 3 * pool, pay_claimable(alice) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( a_deferral_leaves_an_open_block_episode_as_it_is, merged_catch_up_tester ) try {
   // An on-time pay tick is held for balance and opens a block episode. The crank then falls two boundaries behind:
   // the deferred tick neither refreshes the episode nor closes it, and the tick that reaches the grid, with the
   // balance back, pays the whole period and closes it.
   start();
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(1, { alice }) );
   hold_payouts();
   cross_economic_boundaries(1);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   const uint32_t held_epoch = economic_epoch_index();
   BOOST_REQUIRE_EQUAL( 1u, get_blocklog_row(held_epoch)["blocked_epochs"].as<uint32_t>() );
   const std::string held = open_block_episode();

   cross_economic_boundaries(2);
   tick_defers();
   BOOST_REQUIRE_EQUAL( held, open_block_episode() );

   release_payouts();
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE( !economic_epoch_due() );
   BOOST_REQUIRE( open_block_episode().empty() );
   BOOST_REQUIRE_EQUAL( 2u, payouts() );
   BOOST_REQUIRE_EQUAL( 3 * pool, get_epoch_log(economic_epoch_index())["total_emission"].as<int64_t>() );
   BOOST_REQUIRE_EQUAL( 3 * pool, pay_claimable(alice) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( a_catch_up_payout_waits_on_an_open_settlement, merged_catch_up_tester ) try {
   // The last payout opened a settlement too large for its tick to finish. Two boundaries pass: the deferred tick steps
   // the settlement, the tick that reaches the grid steps it again from its payout and waits with the period pending,
   // and its own settleduty finishes it. The next on-time tick pays the whole period: every epoch since the last
   // payout, to the duty counted since.
   constexpr uint32_t placeholders = 5 * MAX_DUTY_SETTLEMENT_ROWS;
   vector<name> members;
   for (uint64_t value = 1; value <= placeholders; ++value) members.emplace_back(value);
   start();
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(1, members) );
   cross_economic_boundaries(1);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );   // pays, steps its settlement twice
   BOOST_REQUIRE_EQUAL( 2u, payouts() );
   const uint32_t settling = get_duty_state()["settling_period"].as<uint32_t>();
   BOOST_REQUIRE_NE( 0u, settling );

   BOOST_REQUIRE_EQUAL( success(), rcrdduty(2, { alice }) );
   cross_economic_boundaries(2);
   tick_defers();
   BOOST_REQUIRE_EQUAL( settling, get_duty_state()["settling_period"].as<uint32_t>() );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );   // reaches the grid; its payout waits
   BOOST_REQUIRE( !economic_epoch_due() );
   BOOST_REQUIRE_EQUAL( 2u, payouts() );
   BOOST_REQUIRE( get_epoch_log(economic_epoch_index()).is_null() );
   BOOST_REQUIRE_EQUAL( 2 * pool, get_t5_state()["pending_emission_amount"].as<int64_t>() );
   BOOST_REQUIRE_EQUAL( 0u, get_duty_state()["settling_period"].as<uint32_t>() );

   cross_economic_boundaries(1);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_EQUAL( 3u, payouts() );
   BOOST_REQUIRE_EQUAL( 3 * pool, get_epoch_log(economic_epoch_index())["total_emission"].as<int64_t>() );
   BOOST_REQUIRE_EQUAL( 3 * pool, pay_claimable(alice) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( advance_pays_after_epoch_duration, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   // Set start_time in the past so epoch has already elapsed
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto state = get_t5_state();
   BOOST_REQUIRE( !state.is_null() );
   BOOST_REQUIRE_EQUAL( state["epoch_count"].as<uint64_t>(), 1u );
   BOOST_REQUIRE( state["total_distributed"].as<int64_t>() > 0 );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Emission curve
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( first_epoch_uses_initial_emission, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   // Test fixture's epoch_duration_sec = 60. Initial per-epoch is the annual
   // value scaled to 60 seconds.
   const int64_t initial_per_epoch =
      test_scale_annual_to_epoch(ANNUAL_INITIAL_EMISSION, 60);

   auto state = get_t5_state();
   BOOST_REQUIRE_EQUAL( state["last_epoch_emission"].as<int64_t>(), initial_per_epoch );

   // With no producers registered AND no batch-op rotation group populated,
   // both the producer_pool and the batch_pool stay in the treasury.
   int64_t undist = compute_undistributed_if_no_operators(initial_per_epoch);
   BOOST_REQUIRE_EQUAL( state["total_distributed"].as<int64_t>(), initial_per_epoch - undist );

   auto log = get_epoch_log(FIRST_SPENDING_EPOCH);
   BOOST_REQUIRE( !log.is_null() );
   BOOST_REQUIRE_EQUAL( log["total_emission"].as<int64_t>(), initial_per_epoch );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( subsequent_epochs_apply_decay, sysio_emissions_tester ) try {
   // Use a longer epoch so the per-epoch decay factor is large enough to
   // observe across two epochs. At 60s epochs the factor is ~0.99999930
   // (annual decay applied once per minute), invisible at int64 precision.
   // 86400s (1 day) gives factor ~= 0.999, matching the legacy curve shape.
   constexpr uint32_t EPOCH_SECS = 86400;
   BOOST_REQUIRE_EQUAL( success(), init_epoch_state(EPOCH_SECS) );

   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // The first payout that spends.
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   // Epoch 2: cross the wall-clock boundary (86400s = 172800 blocks at 0.5s);
   // produce a bit more for safety margin.
   produce_blocks(2 * EPOCH_SECS + 10);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto state = get_t5_state();
   BOOST_REQUIRE_EQUAL( state["epoch_count"].as<uint64_t>(), 2u );

   const int64_t initial_per_epoch =
      test_scale_annual_to_epoch(ANNUAL_INITIAL_EMISSION, EPOCH_SECS);
   const int64_t expected_e2 =
      test_apply_decay(initial_per_epoch, TARGET_ANNUAL_DECAY_BPS, EPOCH_SECS);

   BOOST_REQUIRE_EQUAL( state["last_epoch_emission"].as<int64_t>(), expected_e2 );

   // Without producers OR a populated batch-op rotation group, both pools are
   // undistributed in each epoch.
   int64_t undist1 = compute_undistributed_if_no_operators(initial_per_epoch);
   int64_t undist2 = compute_undistributed_if_no_operators(expected_e2);
   BOOST_REQUIRE_EQUAL( state["total_distributed"].as<int64_t>(),
      (initial_per_epoch - undist1) + (expected_e2 - undist2) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( emission_clamped_to_max, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   const int64_t per_epoch_max = test_scale_annual_to_epoch(ANNUAL_MAX_EMISSION, 60);
   const int64_t per_epoch_min = test_scale_annual_to_epoch(ANNUAL_MIN_EMISSION, 60);

   auto state = get_t5_state();
   BOOST_REQUIRE( state["last_epoch_emission"].as<int64_t>() <= per_epoch_max );
   BOOST_REQUIRE( state["last_epoch_emission"].as<int64_t>() >= per_epoch_min );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( emission_capped_at_distributable_ceiling, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto state = get_t5_state();
   BOOST_REQUIRE_GT( state["total_distributed"].as<int64_t>(), 0 );
   BOOST_REQUIRE( state["total_distributed"].as<int64_t>() <= T5_DISTRIBUTABLE );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Category distribution
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( category_split_matches_basis_points, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto log = get_epoch_log(FIRST_SPENDING_EPOCH);
   BOOST_REQUIRE( !log.is_null() );

   int64_t total     = log["total_emission"].as<int64_t>();
   int64_t compute   = log["compute_amount"].as<int64_t>();
   int64_t capex     = log["capex_amount"].as<int64_t>();

   BOOST_REQUIRE_EQUAL( compute, test_split_bps(total, COMPUTE_BPS) );
   // capex gets only its base split (no producer dust redirect)
   BOOST_REQUIRE_EQUAL( capex, test_split_bps(total, CAPEX_BPS) );
   // the unallocated remainder is not an epoch_log payout category.
   BOOST_REQUIRE( !log.get_object().contains("capital_amount") );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( governance_gets_remainder_no_dust_loss, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto log = get_epoch_log(FIRST_SPENDING_EPOCH);
   int64_t total   = log["total_emission"].as<int64_t>();
   int64_t gov     = log["governance_amount"].as<int64_t>();

   // governance is its own BPS share of total (independent of compute/capex):
   // the unallocated treasury remainder is what
   // absorbs any unallocated remainder, not governance.
   BOOST_REQUIRE_EQUAL( gov, test_split_bps(total, uint16_t(1000)) );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Compute distribution (producers)
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( no_producers_undistributed_stays_in_sysio, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   const asset sysio_before = get_wire_balance_paid(config::system_account_name);

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto log = get_epoch_log(FIRST_SPENDING_EPOCH);
   int64_t emission = log["total_emission"].as<int64_t>();
   int64_t capex_base = test_split_bps(emission, CAPEX_BPS);

   // Capex gets only its base split (no producer dust redirect). The category buckets are PUSHED
   // rather than credited (they can neither sign a claim nor host a contract to emit one), so
   // what capex "received" is a real balance.
   int64_t capex_received = get_wire_balance("sysio.ops"_n).get_amount();
   BOOST_REQUIRE_EQUAL( capex_received, capex_base );

   // sysio's balance decreases by (emission - producer_pool - batch_pool) since
   // both producer and batch-op pools are undistributed when no operators are
   // registered and no batch-op rotation group has been populated.
   const asset sysio_after = get_wire_balance_paid(config::system_account_name);
   // payepoch credits rather than transfers, so the treasury only sheds WIRE as
   // recipients claim. Add back what is still owed to recover the pre-change quantity.
   int64_t sysio_decrease = sysio_before.get_amount() - sysio_after.get_amount() + pay_outstanding_total();
   int64_t undist = compute_undistributed_if_no_operators(emission);
   BOOST_REQUIRE_EQUAL( sysio_decrease, emission - undist );
} FC_LOG_AND_RETHROW()

// Pay is per block: every producer is credited the period's per-block rate times the blocks it
// made, and the slots nobody filled are paid to nobody -- they stay in the treasury rather than
// flowing to the producers that did show up.
// Integer division is the one way the no-forfeiture rule could be broken silently: a real block
// count over a pool too small to represent it pays zero, and consuming the count then would destroy
// work that was actually done. The blocks wait instead, for a period whose pool can pay them.
BOOST_FIXTURE_TEST_CASE( pay_rounding_to_zero_does_not_consume_the_blocks, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   setup_producers(3);
   wait_for_producer_schedule();
   produce_complete_cycles(3, 1);

   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   const auto  target = "producera"_n;
   const asset before = get_wire_balance_paid(target);

   // A period whose entire producer pool is one unit. active_pool * blocks / slot_divisor is
   // integer division, so every producer's block pay floors to zero.
   const int64_t tiny_emission = 2;
   BOOST_REQUIRE_EQUAL( success(), accrue(1, tiny_emission) );

   // Read the count LAST, immediately before the payout: every push_system_action closes a block,
   // and the target keeps producing into its own counter while the setup runs.
   const uint32_t blocks = unpaid_blocks_of(target);
   BOOST_REQUIRE_GT( blocks, 0u );
   // Fewer blocks than the period's nominal slots, so the divisor is the nominal count.
   BOOST_REQUIRE_LT( uint64_t(blocks), test_nominal_slots(T_EPOCH_SECS) );

   BOOST_REQUIRE_EQUAL( success(), push_system_action(EPOCH, "payepoch"_n, mvo()
      ("epoch_index", 1)("batch_op_groups", vector<vector<name>>{})("period_emission", tiny_emission)
      ("spend", true)) );

   // Nothing was credited ...
   BOOST_REQUIRE_MESSAGE( get_wire_balance_paid(target) == before,
      "the pool was large enough to pay after all -- this test no longer exercises the rounding case" );
   // ... so nothing may be consumed. The count can only have GROWN, by the blocks the payout's own
   // transaction produced; a reset would drop it far below what it was.
   BOOST_REQUIRE_MESSAGE( unpaid_blocks_of(target) >= blocks,
      "uncredited blocks were consumed: had " << blocks << ", now " << unpaid_blocks_of(target) );
} FC_LOG_AND_RETHROW()

// The divisor counts, tick by tick, the slots of the epoch each tick closes, as sysio.epoch::tickeconomy passes it,
// never the duration configured when the tick runs: a 60s epoch closed after the duration doubles still holds 120
// slots, and counting 240 would pay full production half the active slice.
BOOST_FIXTURE_TEST_CASE( nominal_slots_accrue_at_each_closed_epochs_duration, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   BOOST_REQUIRE_EQUAL( success(), accrue(1, int64_t{1'000'000}) );
   BOOST_REQUIRE_EQUAL( test_nominal_slots(T_EPOCH_SECS), pending_nominal_slots() );

   // The configured duration doubles; the next tick still closes a 60s epoch, and the one after it a 120s epoch.
   set_economic_duration(T_EPOCH_SECS * 2);
   BOOST_REQUIRE_EQUAL( success(), accrue(2, int64_t{1'000'000}) );
   BOOST_REQUIRE_EQUAL( 2 * test_nominal_slots(T_EPOCH_SECS), pending_nominal_slots() );
   BOOST_REQUIRE_EQUAL( success(), accrue(3, int64_t{1'000'000}, T_EPOCH_SECS * 2) );
   BOOST_REQUIRE_EQUAL( 2 * test_nominal_slots(T_EPOCH_SECS) + test_nominal_slots(T_EPOCH_SECS * 2),
                        pending_nominal_slots() );
} FC_LOG_AND_RETHROW()

// The solvency invariant the two-pass divisor exists to preserve. The first pass decides which
// rows are payable and removes the rest from the divisor; the second only PRICES that set. Paying
// a row the first pass excluded would pay for blocks the divisor no longer counts, and the claims
// credited could then exceed the pool they were drawn from -- real money the treasury never had.
BOOST_FIXTURE_TEST_CASE( a_tiny_pool_never_credits_more_than_it_holds, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   setup_producers(3);
   wait_for_producer_schedule();

   // Enough rotations that EVERY producer holds at least a full period's nominal slots. That is
   // what lets the divisor collapse: the first pass sees produced_blocks (~3x nominal) and rounds
   // every row to zero, all of them leave the divisor, and it falls back to the nominal count --
   // at which point each row's blocks alone would price at a whole unit.
   produce_complete_cycles(3, 12);

   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // 5 subunits is the smallest emission that survives the bps splits to a NONZERO active pool:
   // compute 5*4000/10000 = 2, producer 2*7000/10000 = 1, standby 1*800/10000 = 0, active = 1.
   // At 1 the whole pool is a single subunit, so any second row credited is money that does not
   // exist. An emission of 1 leaves active_pool at 0 and the test can observe nothing at all.
   const int64_t emission = 5;
   BOOST_REQUIRE_EQUAL( 1, test_active_pool(test_split_bps(emission, COMPUTE_BPS)) );

   const int64_t outstanding_before = pay_outstanding_total();
   const uint64_t nominal = test_nominal_slots(T_EPOCH_SECS);

   // Precondition: at least two rows individually clear the nominal count, so a collapsed divisor
   // would price each of them at a full unit. Without this the path is unreachable and the test
   // passes for the wrong reason.
   uint32_t rows_over_nominal = 0;
   for (const auto& producer : { "producera"_n, "producerb"_n, "producerc"_n }) {
      if (uint64_t(unpaid_blocks_of(producer)) >= nominal) ++rows_over_nominal;
   }
   BOOST_REQUIRE_MESSAGE( rows_over_nominal >= 2,
      "only " << rows_over_nominal << " producers hold a full period of blocks -- the divisor "
      "cannot collapse and this test would not exercise the over-distribution path" );

   BOOST_REQUIRE_EQUAL( success(), accrue(1, emission) );
   BOOST_REQUIRE_EQUAL( success(), push_system_action(EPOCH, "payepoch"_n, mvo()
      ("epoch_index", 1)("batch_op_groups", vector<vector<name>>{})("period_emission", emission)("spend", true)) );

   // The invariant: a period may never credit more than the pool it was drawn from. Reverting the
   // `block_payable` guard credits one unit per row that crossed back over the threshold -- two or
   // three units out of a one-unit pool -- and fails here.
   const int64_t credited = pay_outstanding_total() - outstanding_before;
   BOOST_REQUIRE_MESSAGE( credited <= 1,
      "payepoch credited " << credited << " from an active pool of 1 -- rows excluded from the "
      "divisor were priced against the collapsed one" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( active_producers_are_paid_per_block, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   setup_producers(3);

   // Wait for schedule to activate, then produce complete cycles
   wait_for_producer_schedule();
   produce_complete_cycles(3, 2);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   const std::vector<name> producers{ "producera"_n, "producerb"_n, "producerc"_n };
   std::map<name, uint32_t> blocks;
   std::map<name, asset>    before;
   uint64_t produced = 0;
   for (const auto& p : producers) {
      blocks.emplace(p, unpaid_blocks_of(p));
      before.emplace(p, get_wire_balance_paid(p));
      produced += blocks.at(p);
   }
   BOOST_REQUIRE_GT( produced, 0u );
   // Two rotations of three producers fill far fewer than the period's slots, so the divisor is
   // the nominal count and the unfilled slots are the treasury's.
   const uint64_t slots = test_nominal_slots(T_EPOCH_SECS);
   BOOST_REQUIRE_LT( produced, slots );

   const int64_t t5_before = get_t5_state()["total_distributed"].as<int64_t>();
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto log = get_epoch_log(FIRST_SPENDING_EPOCH);
   const int64_t compute     = log["compute_amount"].as<int64_t>();
   const int64_t active_pool = test_active_pool(compute);
   int64_t paid = 0;
   for (const auto& p : producers) {
      const int64_t got = get_wire_balance_paid(p).get_amount() - before.at(p).get_amount();
      BOOST_REQUIRE_EQUAL( got, test_block_pay(active_pool, blocks.at(p), slots) );
      BOOST_REQUIRE_GT( got, 0 );
      paid += got;
   }
   // The unfilled slots' pay was distributed to no one.
   BOOST_REQUIRE_LT( paid, active_pool );
   BOOST_REQUIRE_EQUAL( get_t5_state()["total_distributed"].as<int64_t>() - t5_before,
                        paid + log["capex_amount"].as<int64_t>() + log["governance_amount"].as<int64_t>() );
} FC_LOG_AND_RETHROW()

// A producer cannot halt epoch pay for everyone by refusing its own payout.
//
// `sysio.token::transfer` notifies `to`, and the chain runs notified receivers with no exception
// isolation, so a recipient asserting in its transfer-notify handler aborts the WHOLE transaction.
// While payepoch pushed transfers, any ranked producer could park such a handler and abort
// payepoch -- and because payepoch runs inline from sysio.epoch::advance, that halted epoch
// advancement, emissions accrual and outbound envelope construction chain-wide, every pay-epoch,
// for as long as the producer stayed ranked.
//
// payepoch now credits `payclaims` and transfers nothing, so no recipient handler runs on the
// advance path at all. The hostile producer is still credited its full share; the only thing its
// handler can block is its own claimpay.
BOOST_FIXTURE_TEST_CASE( blocking_producer_cannot_stall_payepoch, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   setup_producers(3);
   wait_for_producer_schedule();
   produce_complete_cycles(3, 2);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // Park a contract on producerb that asserts on every incoming transfer. Producers are created
   // with only enough RAM to exist, so grant what the contract image needs before deploying it.
   control->get_mutable_resource_limits_manager()
      .set_account_limits("producerb"_n, 1024 * 1024, -1, -1, false);
   produce_blocks();
   set_code("producerb"_n, contracts::util::block_transfer_wasm());
   set_abi("producerb"_n, contracts::util::block_transfer_abi().data());
   produce_blocks();

   // The epoch still advances and payepoch still runs to completion. Before this change it aborted.
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   // Every producer is credited, the blocker included -- pay is owed, not withheld.
   const int64_t owed_a = pay_claimable("producera"_n);
   const int64_t owed_b = pay_claimable("producerb"_n);
   const int64_t owed_c = pay_claimable("producerc"_n);
   BOOST_REQUIRE( owed_a > 0 );
   BOOST_REQUIRE( owed_b > 0 );   // the blocker is credited for its blocks like anyone else
   BOOST_REQUIRE( owed_c > 0 );

   // The cooperative producers pull their pay normally.
   BOOST_REQUIRE_EQUAL( success(),
      push_system_action("producera"_n, "claimpay"_n, mvo()("account_name", "producera")) );
   produce_blocks();
   BOOST_REQUIRE_EQUAL( owed_a, get_wire_balance("producera"_n).get_amount() );

   // The blocker's reach ends at its own claim: its handler rejects the incoming transfer.
   auto r = push_system_action("producerb"_n, "claimpay"_n, mvo()("account_name", "producerb"));
   BOOST_REQUIRE_MESSAGE( r != success(), "blocking producer unexpectedly claimed its own pay" );
   BOOST_REQUIRE_MESSAGE( r.find("block_transfer: rejecting incoming transfer") != std::string::npos,
                          "unexpected failure reason: " + r );

   // The failed claim rolled back whole -- still owed, not burned.
   BOOST_REQUIRE_EQUAL( owed_b, pay_claimable("producerb"_n) );
   BOOST_REQUIRE_EQUAL( 0, get_wire_balance("producerb"_n).get_amount() );
} FC_LOG_AND_RETHROW()

/// Earned pay remains reserved and claimable after years without a new credit.
BOOST_FIXTURE_TEST_CASE( payclaims_never_expire, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   setup_producers(3);
   wait_for_producer_schedule();
   produce_complete_cycles(3, 2);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   const auto producer = "producera"_n;
   const int64_t owed = pay_claimable(producer);
   const int64_t outstanding = pay_outstanding_total();
   const int64_t balance_before_claim = get_wire_balance(producer).get_amount();
   BOOST_REQUIRE_GT( owed, 0 );

   constexpr uint32_t INACTIVE_DAYS = 3 * 365;
   produce_block();
   produce_block(fc::days(INACTIVE_DAYS));
   produce_blocks(2);
   BOOST_REQUIRE_EQUAL( owed, pay_claimable(producer) );
   BOOST_REQUIRE_EQUAL( outstanding, pay_outstanding_total() );

   BOOST_REQUIRE_EQUAL( success(),
      push_system_action(producer, "claimpay"_n, mvo()("account_name", producer)) );
   BOOST_REQUIRE_EQUAL( balance_before_claim + owed, get_wire_balance(producer).get_amount() );
   BOOST_REQUIRE_EQUAL( 0, pay_claimable(producer) );
   BOOST_REQUIRE_EQUAL( outstanding - owed, pay_outstanding_total() );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Holding account stub transfers
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( holding_accounts_receive_correct_amounts, sysio_emissions_tester ) try {
   // Category bucket recipients are fixed accounts (sysio.dclaim / sysio.gov / sysio.ops).
   // The batch-op share is NOT sent to a holding account -- it is split across the
   // members of the current sysio.epoch batch_op_groups rotation slot. When no
   // operators are registered, the entire batch_pool stays in the treasury.
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   asset dclaim_before   = get_wire_balance("sysio.dclaim"_n);
   asset batch_before = get_wire_balance("sysio.batch"_n);
   asset gov_before   = get_wire_balance("sysio.gov"_n);
   asset ops_before   = get_wire_balance("sysio.ops"_n);

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto log = get_epoch_log(FIRST_SPENDING_EPOCH);
   int64_t emission = log["total_emission"].as<int64_t>();
   int64_t gov      = log["governance_amount"].as<int64_t>();
   int64_t capex_base = test_split_bps(emission, CAPEX_BPS);

   // The category buckets are PUSHED, not credited -- the deliberate exception to the pull rule,
   // so what they "received" is a real balance delta. They are protocol-owned holding accounts
   // with no code (no notify handler to abort `advance`) and, being `sysio.*`, no net/cpu to sign
   // a claim with and no contract to emit one inline: crediting them would strand the pay in
   // `payclaims` permanently.
   int64_t dclaim_received   = get_wire_balance("sysio.dclaim"_n).get_amount() - dclaim_before.get_amount();
   int64_t gov_received   = get_wire_balance("sysio.gov"_n).get_amount() - gov_before.get_amount();
   int64_t batch_received = get_wire_balance("sysio.batch"_n).get_amount() - batch_before.get_amount();
   int64_t ops_received   = get_wire_balance("sysio.ops"_n).get_amount() - ops_before.get_amount();

   // DClaim receives no emissions allocation.
   BOOST_REQUIRE_EQUAL( dclaim_received, 0 );
   BOOST_REQUIRE_EQUAL( gov_received, gov );
   // sysio.batch is not an emissions recipient anymore -- batch pay goes to the
   // current rotation group, not a holding account.
   BOOST_REQUIRE_EQUAL( batch_received, 0 );
   BOOST_REQUIRE_EQUAL( ops_received, capex_base );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Read-only
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( viewepoch_returns_correct_state, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   const int64_t initial_per_epoch =
      test_scale_annual_to_epoch(ANNUAL_INITIAL_EMISSION, 60);
   int64_t undist = compute_undistributed_if_no_operators(initial_per_epoch);
   int64_t expected_distributed = initial_per_epoch - undist;

   auto info = viewepoch();
   BOOST_REQUIRE_EQUAL( info.epoch_count, 1u );
   BOOST_REQUIRE_EQUAL( info.last_epoch_emission, initial_per_epoch );
   BOOST_REQUIRE_EQUAL( info.total_distributed, expected_distributed );
   BOOST_REQUIRE( info.treasury_remaining > 0 );
   BOOST_REQUIRE_EQUAL( info.treasury_remaining, T5_DISTRIBUTABLE - T5_FLOOR - expected_distributed );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( viewepoch_estimates_next_emission, sysio_emissions_tester ) try {
   // Use a longer epoch so the per-epoch decay factor is visible.
   constexpr uint32_t EPOCH_SECS = 86400;
   BOOST_REQUIRE_EQUAL( success(), init_epoch_state(EPOCH_SECS) );

   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto info = viewepoch();

   const int64_t initial_per_epoch =
      test_scale_annual_to_epoch(ANNUAL_INITIAL_EMISSION, EPOCH_SECS);
   const int64_t expected_next =
      test_apply_decay(initial_per_epoch, TARGET_ANNUAL_DECAY_BPS, EPOCH_SECS);

   BOOST_REQUIRE_EQUAL( info.next_emission_est, expected_next );
   BOOST_REQUIRE( info.seconds_until_next > 0 );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Integration
// ---------------------------------------------------------------------------

// payepoch's auth (require_auth(sysio.epoch)) is exercised implicitly by every
// other emissions test that drives advance_epoch_state -- if the auth check
// were absent, those tests would either spuriously pay or spuriously fail.
// A direct-push-as-non-epoch test would need sysio.system's payepoch helper
// in the test fixture's public surface; not worth the boilerplate.

// ---------------------------------------------------------------------------
// Performance-based producer pay
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( non_producing_active_excluded, sysio_emissions_tester ) try {
   // Producers holding active positions but with 0 blocks made are paid nothing
   create_t5_holding_accounts();
   reach_the_grid();
   setup_producers(3);
   // Do NOT produce extra blocks — schedule hasn't activated, so no producer has made a block

   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   asset bal_a_before = get_wire_balance_paid("producera"_n);
   asset bal_b_before = get_wire_balance_paid("producerb"_n);
   asset bal_c_before = get_wire_balance_paid("producerc"_n);

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_GT( get_epoch_log(FIRST_SPENDING_EPOCH)["compute_amount"].as<int64_t>(), 0 );

   // Producers should receive nothing (0 blocks → nothing to pay for)
   BOOST_REQUIRE_EQUAL( get_wire_balance_paid("producera"_n), bal_a_before );
   BOOST_REQUIRE_EQUAL( get_wire_balance_paid("producerb"_n), bal_b_before );
   BOOST_REQUIRE_EQUAL( get_wire_balance_paid("producerc"_n), bal_c_before );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( partial_uptime_pays_the_per_block_rate, sysio_emissions_tester ) try {
   // A producer that made a fraction of its period's slots is paid exactly that fraction. A long
   // epoch makes the slot count dwarf the blocks the test produces (~24 of 14400), so the rate is
   // small and the pay is far below an even third of the pool.
   constexpr uint32_t EPOCH_SECS = 7200;
   BOOST_REQUIRE_EQUAL( success(), init_epoch_state(EPOCH_SECS) );
   create_t5_holding_accounts();
   setup_producers(3);

   wait_for_producer_schedule();
   produce_complete_cycles(3, 2);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   const uint32_t blocks_a = unpaid_blocks_of("producera"_n);
   BOOST_REQUIRE_GT( blocks_a, 0u );
   asset bal_a_before = get_wire_balance_paid("producera"_n);

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   int64_t got_a = get_wire_balance_paid("producera"_n).get_amount() - bal_a_before.get_amount();
   BOOST_REQUIRE( got_a > 0 );

   auto log = get_epoch_log(FIRST_SPENDING_EPOCH);
   const int64_t compute = log["compute_amount"].as<int64_t>();
   BOOST_REQUIRE_EQUAL( got_a, test_block_pay(test_active_pool(compute), blocks_a,
                                              test_nominal_slots(EPOCH_SECS)) );
   BOOST_REQUIRE_LT( got_a, test_split_bps(compute, PRODUCER_BPS) / 3 );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( standby_paid_without_block_check, sysio_emissions_tester ) try {
   // Standby producers (rank 22-28) get full weight share without performance check
   create_t5_holding_accounts();

   // Set up 24 producers: 21 active + 3 standby (ranks 22-24)
   setup_producers(24);
   wait_for_producer_schedule();
   produce_complete_cycles(21, 1);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // Standby producer (rank 22) is "producerw" (index 22)
   name standby_name = producer_name_at(21); // index 21 = 'v', rank 22
   BOOST_REQUIRE_EQUAL( 0u, unpaid_blocks_of(standby_name) );
   asset standby_before = get_wire_balance_paid(standby_name);

   // Verify the standby producer has rank 22
   auto standby_info = get_producer_info(standby_name);
   BOOST_REQUIRE( !standby_info.is_null() );
   uint32_t standby_rank = producer_rank_position(standby_name);
   BOOST_REQUIRE( standby_rank >= T_STANDBY_START_RANK && standby_rank <= T_STANDBY_END_RANK );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   // Standby should receive payment even with 0 blocks produced -- its POSITION's fixed share of
   // the retainer slice, not the whole slice: the vacant positions' shares stay in the treasury.
   int64_t standby_got = get_wire_balance_paid(standby_name).get_amount() - standby_before.get_amount();
   BOOST_REQUIRE( standby_got > 0 );
   const int64_t standby_pool = test_standby_pool(get_epoch_log(FIRST_SPENDING_EPOCH)["compute_amount"].as<int64_t>());
   BOOST_REQUIRE_EQUAL( standby_got, test_standby_pay(standby_pool, standby_rank) );
   BOOST_REQUIRE_LT( standby_got, standby_pool );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( block_count_reset_after_pay, sysio_emissions_tester ) try {
   // After the pay-epoch every paid producer's block count starts over
   create_t5_holding_accounts();
   setup_producers(3);
   wait_for_producer_schedule();
   produce_complete_cycles(3, 2);

   BOOST_REQUIRE_GT( unpaid_blocks_of("producera"_n), 0u );

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   produce_blocks(1);

   // The count is reset by payepoch; the block that followed it is produced by one of the test
   // producers, so onblock may have counted one block for producera again.
   BOOST_REQUIRE_LE( unpaid_blocks_of("producera"_n), 1u );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( total_distributed_excludes_undistributed, sysio_emissions_tester ) try {
   // When some producers are excluded, total_distributed < emission
   create_t5_holding_accounts();
   setup_producers(3);
   // No producer has made a block - nothing to pay - producer_pool undistributed.
   // Batch-op pool is also undistributed (no members in the rotation group).

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto state = get_t5_state();
   int64_t emission = state["last_epoch_emission"].as<int64_t>();
   int64_t distributed = state["total_distributed"].as<int64_t>();

   // Both pools undistributed: total_distributed = emission minus (producer + batch)
   int64_t undist = compute_undistributed_if_no_operators(emission);
   BOOST_REQUIRE_EQUAL( distributed, emission - undist );
   BOOST_REQUIRE( distributed < emission );
} FC_LOG_AND_RETHROW()

// There is no round threshold: a producer that made a handful of blocks in a round it did not
// complete is paid for exactly those blocks. (A fork switch or a rough handoff costs a producer
// the blocks it lost, and nothing more.)
BOOST_FIXTURE_TEST_CASE( every_block_is_paid_without_a_round_threshold, sysio_emissions_tester ) try {
   // The clock reaches the grid before the producers start, so none of its blocks counts. A ten-minute economic epoch
   // leaves the setup time to finish before the first payout that spends falls behind its boundary.
   constexpr uint32_t EPOCH_SECS = 600;
   BOOST_REQUIRE_EQUAL( success(), init_epoch_state(EPOCH_SECS) );
   create_t5_holding_accounts();
   reach_the_grid();
   setup_producers(3);
   wait_for_producer_schedule();

   // A few blocks past activation: whoever holds the current window has made fewer than half a
   // round, and no producer has completed one.
   produce_blocks(2);

   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // Read AFTER initt5 -- push_system_action closes a block, and its producer is credited for it.
   const std::vector<name> producers{ "producera"_n, "producerb"_n, "producerc"_n };
   std::map<name, uint32_t> blocks;
   std::map<name, asset>    before;
   uint32_t partial_producers = 0;
   for (const auto& p : producers) {
      blocks.emplace(p, unpaid_blocks_of(p));
      before.emplace(p, get_wire_balance_paid(p));
      BOOST_REQUIRE_LT( blocks.at(p), 6u );
      if (blocks.at(p) > 0) ++partial_producers;
   }
   BOOST_REQUIRE_GT( partial_producers, 0u );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   const int64_t active_pool =
      test_active_pool(get_epoch_log(FIRST_SPENDING_EPOCH)["compute_amount"].as<int64_t>());
   for (const auto& p : producers) {
      const int64_t got = get_wire_balance_paid(p).get_amount() - before.at(p).get_amount();
      BOOST_REQUIRE_EQUAL( got, test_block_pay(active_pool, blocks.at(p), test_nominal_slots(EPOCH_SECS)) );
      if (blocks.at(p) > 0) BOOST_REQUIRE_GT( got, 0 );
   }
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Mid-epoch schedule changes
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( producer_promoted_mid_epoch, sysio_emissions_tester ) try {
   // Producer starts as standby, gets promoted to active mid-epoch
   // Should be paid for the blocks it made after promotion
   create_t5_holding_accounts();

   // Start with 22 producers: 21 active + 1 standby
   setup_producers(22);
   wait_for_producer_schedule();
   produce_complete_cycles(21, 1); // 1 cycle sufficient

   // Promote the standby (position 22) into the active band. Rank is POSITION in the score-ordered
   // index, so governance can no longer hand out ranks -- `setprodkeys` proposes a schedule and
   // nothing more. The lever that actually moves a position is the set of schedulable producers:
   // unregistering the producer holding position 1 shifts every later producer up by one, promoting
   // the standby at 22 into 21.
   BOOST_REQUIRE_EQUAL( success(), push_system_action(producer_name_at(0), "unregprod"_n,
      mvo()("producer", producer_name_at(0))) );
   produce_blocks(1);

   // `setprodkeys` still publishes a schedule -- it simply no longer assigns ranks -- so it stays
   // the way this fixture puts the promoted producer on the roster that produces blocks.
   std::vector<account_name> new_schedule;
   for (uint32_t i = 1; i <= 21; ++i) {
      new_schedule.push_back(producer_name_at(i));
   }
   BOOST_REQUIRE_EQUAL( success(), set_producer_schedule(new_schedule) );
   produce_blocks(1);

   // Produce more blocks with new schedule
   wait_for_producer_schedule();
   produce_complete_cycles(21, 1);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // The promoted producer (producerv, was standby) should now have active rank
   name promoted = producer_name_at(21); // "producerv"
   auto promoted_info = get_producer_info(promoted);
   BOOST_REQUIRE( !promoted_info.is_null() );
   uint32_t promoted_rank = producer_rank_position(promoted);
   BOOST_REQUIRE( promoted_rank >= 1 && promoted_rank <= T_ACTIVE_PRODUCER_COUNT );

   asset promoted_before = get_wire_balance_paid(promoted);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   int64_t promoted_got = get_wire_balance_paid(promoted).get_amount() - promoted_before.get_amount();
   // Should get proportional active pay (they produced blocks after promotion)
   BOOST_REQUIRE( promoted_got > 0 );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( producer_unregistered_mid_epoch, sysio_emissions_tester ) try {
   // Producer starts as active and makes blocks, then unregisters mid-epoch.
   // It holds no rank position at epoch end, so it draws neither active nor standby pay.
   create_t5_holding_accounts();

   // Start with 22 producers: 21 active + 1 standby
   setup_producers(22);
   wait_for_producer_schedule();
   produce_complete_cycles(21, 1); // producera makes blocks

   // Take producera out of the schedulable set. Rank is POSITION in the score-ordered index, so
   // governance cannot demote a producer by republishing a schedule -- `setprodkeys` proposes and
   // nothing more. `unregprod` is the real lever: it clears `is_active`, which drops the producer
   // out of every rank position.
   BOOST_REQUIRE_EQUAL( success(), push_system_action("producera"_n, "unregprod"_n,
      mvo()("producer", "producera"_n)) );
   produce_blocks(1);
   wait_for_producer_schedule();
   produce_complete_cycles(21, 1);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // An unregistered producer holds NO rank position -- it is not merely pushed into the standby
   // band. Displacement into standby by a higher-scoring producer is a different scenario, covered
   // by the collateral-ordering tests.
   uint32_t pa_rank = producer_rank_position("producera"_n);
   BOOST_REQUIRE_EQUAL( 0u, pa_rank );

   asset demoted_before = get_wire_balance_paid("producera"_n);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_GT( get_epoch_log(FIRST_SPENDING_EPOCH)["compute_amount"].as<int64_t>(), 0 );

   // No position means no pay at THIS payout -- neither block pay nor the standby retainer. The
   // blocks it made before parking stay on the row and are paid at the first payout after it
   // re-registers (see the park_and_return tests).
   BOOST_REQUIRE_EQUAL( get_wire_balance_paid("producera"_n), demoted_before );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( producer_replaced_mid_epoch, sysio_emissions_tester ) try {
   // One active producer replaced by another. Old goes to standby, new gets active.
   // Both receive partial payment. Total distributed < full emission.
   create_t5_holding_accounts();

   // Start with 22 producers
   setup_producers(22);
   wait_for_producer_schedule();
   produce_complete_cycles(21, 1); // 1 cycle sufficient

   // Replace producera with the standby producer (index 21)
   std::vector<account_name> new_schedule;
   for (uint32_t i = 1; i <= 21; ++i) {
      new_schedule.push_back(producer_name_at(i));
   }
   BOOST_REQUIRE_EQUAL( success(), set_producer_schedule(new_schedule) );
   produce_blocks(1);
   wait_for_producer_schedule();
   produce_complete_cycles(21, 1);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   asset old_before = get_wire_balance_paid("producera"_n);
   name new_producer = producer_name_at(21);
   asset new_before = get_wire_balance_paid(new_producer);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto log = get_epoch_log(FIRST_SPENDING_EPOCH);
   int64_t emission = log["total_emission"].as<int64_t>();

   // Verify: old producer (now standby) gets standby pay if in range
   auto pa_info = get_producer_info("producera"_n);
   uint32_t pa_rank = producer_rank_position("producera"_n);
   if (pa_rank <= T_STANDBY_END_RANK) {
      int64_t old_got = get_wire_balance_paid("producera"_n).get_amount() - old_before.get_amount();
      BOOST_REQUIRE( old_got > 0 );
   }

   // Verify: new active producer gets proportional active pay
   int64_t new_got = get_wire_balance_paid(new_producer).get_amount() - new_before.get_amount();
   BOOST_REQUIRE( new_got > 0 );

   // Total distributed should be less than full emission (both had partial epochs)
   auto state = get_t5_state();
   BOOST_REQUIRE( state["total_distributed"].as<int64_t>() < emission );
} FC_LOG_AND_RETHROW()

// Every block a producer makes is paid, at the first payout where it is back in the pay walk.
// A park (`unregprod`) does not cost the blocks made before it: re-register before the payout and
// they are paid at that payout like anyone else's.
BOOST_FIXTURE_TEST_CASE( park_and_return_before_the_payout_keeps_the_blocks, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   setup_producers(3);
   wait_for_producer_schedule();
   produce_complete_cycles(3, 2);

   const uint32_t made_before_park = unpaid_blocks_of("producera"_n);
   BOOST_REQUIRE_GT( made_before_park, 0u );

   // Park, fix "the issue", come back -- all before the payout.
   BOOST_REQUIRE_EQUAL( success(), push_system_action("producera"_n, "unregprod"_n,
      mvo()("producer", "producera"_n)) );
   BOOST_REQUIRE_GE( unpaid_blocks_of("producera"_n), made_before_park );   // the park kept them
   BOOST_REQUIRE_EQUAL( success(), push_system_action("producera"_n, "regproducer"_n, mvo()
      ("producer", "producera"_n)
      ("producer_key", get_public_key("producera"_n, "active"))
      ("url", "")("location", 0)) );

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   const uint32_t blocks_a = unpaid_blocks_of("producera"_n);
   BOOST_REQUIRE_GE( blocks_a, made_before_park );
   asset bal_a_before = get_wire_balance_paid("producera"_n);

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   const int64_t got_a = get_wire_balance_paid("producera"_n).get_amount() - bal_a_before.get_amount();
   const int64_t active_pool = test_active_pool(get_epoch_log(FIRST_SPENDING_EPOCH)["compute_amount"].as<int64_t>());
   BOOST_REQUIRE_EQUAL( got_a, test_block_pay(active_pool, blocks_a, test_nominal_slots(T_EPOCH_SECS)) );
   BOOST_REQUIRE_GT( got_a, 0 );
} FC_LOG_AND_RETHROW()

// A park that spans a payout defers the blocks rather than losing them: nothing at that payout
// (the row sits below the walk), and the carried count is paid at the first payout after the
// return -- at that period's rate, and counted in that period's divisor.
BOOST_FIXTURE_TEST_CASE( park_across_a_payout_defers_the_blocks_to_the_return, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   setup_producers(3);
   wait_for_producer_schedule();
   produce_complete_cycles(3, 2);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   BOOST_REQUIRE_EQUAL( success(), push_system_action("producera"_n, "unregprod"_n,
      mvo()("producer", "producera"_n)) );
   const uint32_t carried = unpaid_blocks_of("producera"_n);
   BOOST_REQUIRE_GT( carried, 0u );

   // Payout 1 pays the producers in the walk; producera is parked, so nothing -- and its count is untouched.
   asset bal_a_before = get_wire_balance_paid("producera"_n);
   const asset bal_b_before = get_wire_balance_paid("producerb"_n);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_GT( get_epoch_log(FIRST_SPENDING_EPOCH)["compute_amount"].as<int64_t>(), 0 );
   BOOST_REQUIRE_GT( get_wire_balance_paid("producerb"_n).get_amount(), bal_b_before.get_amount() );
   BOOST_REQUIRE_EQUAL( get_wire_balance_paid("producera"_n), bal_a_before );
   BOOST_REQUIRE_EQUAL( carried, unpaid_blocks_of("producera"_n) );

   // Return, then run out the next period.
   BOOST_REQUIRE_EQUAL( success(), push_system_action("producera"_n, "regproducer"_n, mvo()
      ("producer", "producera"_n)
      ("producer_key", get_public_key("producera"_n, "active"))
      ("url", "")("location", 0)) );
   produce_blocks(130);

   const std::vector<name> producers{ "producera"_n, "producerb"_n, "producerc"_n };
   uint64_t produced = 0;
   for (const auto& p : producers) produced += unpaid_blocks_of(p);
   const uint32_t blocks_a = unpaid_blocks_of("producera"_n);
   BOOST_REQUIRE_GE( blocks_a, carried );
   bal_a_before = get_wire_balance_paid("producera"_n);

   // Payout 2: the carried blocks are paid with this period's, at this period's rate.
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   const int64_t got_a = get_wire_balance_paid("producera"_n).get_amount() - bal_a_before.get_amount();
   const int64_t active_pool =
      test_active_pool(get_epoch_log(FIRST_SPENDING_EPOCH + 1)["compute_amount"].as<int64_t>());
   const uint64_t divisor = std::max<uint64_t>(produced, test_nominal_slots(T_EPOCH_SECS));
   BOOST_REQUIRE_EQUAL( got_a, test_block_pay(active_pool, blocks_a, divisor) );
   BOOST_REQUIRE_GT( got_a, 0 );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Additional coverage: timing & epoch boundaries
// ---------------------------------------------------------------------------

// `delayed_epoch_processes_only_once` removed: tested the cranker-era
// idempotency guard ("emissions already caught up to sysio.epoch"). Under the
// gate-based model, every successful advance pays exactly once -- there is no
// idempotency to test. advance()'s due gate (due_at) is covered by the
// sysio.epoch and sysio.msgch suites.

BOOST_FIXTURE_TEST_CASE( multi_epoch_cumulative_accounting, sysio_emissions_tester ) try {
   // Run 3 epochs and verify total_distributed equals sum of per-epoch effective distributions
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   int64_t cumulative = 0;

   // The first payout that spends.
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   auto log1 = get_epoch_log(FIRST_SPENDING_EPOCH);
   int64_t e1 = log1["total_emission"].as<int64_t>();
   int64_t undist1 = compute_undistributed_if_no_operators(e1);
   cumulative += (e1 - undist1);

   auto state1 = get_t5_state();
   BOOST_REQUIRE_EQUAL( state1["epoch_count"].as<uint64_t>(), 1u );
   BOOST_REQUIRE_EQUAL( state1["total_distributed"].as<int64_t>(), cumulative );

   // The next economic epoch.
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   auto log2 = get_epoch_log(FIRST_SPENDING_EPOCH + 1);
   int64_t e2 = log2["total_emission"].as<int64_t>();
   int64_t undist2 = compute_undistributed_if_no_operators(e2);
   cumulative += (e2 - undist2);

   auto state2 = get_t5_state();
   BOOST_REQUIRE_EQUAL( state2["epoch_count"].as<uint64_t>(), 2u );
   BOOST_REQUIRE_EQUAL( state2["total_distributed"].as<int64_t>(), cumulative );

   // Verify decay applied
   BOOST_REQUIRE( e2 < e1 );

   // And the one after.
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   auto log3 = get_epoch_log(FIRST_SPENDING_EPOCH + 2);
   int64_t e3 = log3["total_emission"].as<int64_t>();
   int64_t undist3 = compute_undistributed_if_no_operators(e3);
   cumulative += (e3 - undist3);

   auto state3 = get_t5_state();
   BOOST_REQUIRE_EQUAL( state3["epoch_count"].as<uint64_t>(), 3u );
   BOOST_REQUIRE_EQUAL( state3["total_distributed"].as<int64_t>(), cumulative );

   // Verify monotonic decay
   BOOST_REQUIRE( e3 < e2 );
   BOOST_REQUIRE( e2 < e1 );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Additional coverage: category split arithmetic
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( category_splits_sum_to_emission, sysio_emissions_tester ) try {
   // Verify compute + capex + governance + implicit_capital_reserve == total_emission.
   // The implicit capital reserve isn't recorded in epoch_log (drained lazily
   // in the treasury); back it out from the curve total to confirm the math.
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto log = get_epoch_log(FIRST_SPENDING_EPOCH);
   int64_t emission    = log["total_emission"].as<int64_t>();
   int64_t compute     = log["compute_amount"].as<int64_t>();
   int64_t capex       = log["capex_amount"].as<int64_t>();
   int64_t governance  = log["governance_amount"].as<int64_t>();

   // Each non-capital share is its own BPS split of period_emission (no
   // remainder-absorption). Implicit capital reserve = whatever's left.
   BOOST_REQUIRE_EQUAL( compute,    test_split_bps(emission, COMPUTE_BPS) );
   BOOST_REQUIRE_EQUAL( capex,      test_split_bps(emission, CAPEX_BPS) );
   BOOST_REQUIRE_EQUAL( governance, test_split_bps(emission, uint16_t(1000)) );
   const int64_t implicit_capital = emission - compute - capex - governance;
   BOOST_REQUIRE( implicit_capital >= 0 );

   // Compute sub-split: producer_pool + batch_pool == compute_amount
   int64_t producer_pool = test_split_bps(compute, PRODUCER_BPS);
   int64_t batch_pool    = compute - producer_pool;
   BOOST_REQUIRE_EQUAL( producer_pool + batch_pool, compute );
   BOOST_REQUIRE( producer_pool > 0 );
   BOOST_REQUIRE( batch_pool > 0 );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Additional coverage: epoch log field verification
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( epoch_log_records_all_fields, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto log = get_epoch_log(FIRST_SPENDING_EPOCH);
   BOOST_REQUIRE( !log.is_null() );

   // economic_epoch_index is the economic epoch that paid; epoch_count is
   // sysio.system's payout counter, which the tick before initt5 did not advance.
   BOOST_REQUIRE_EQUAL( log["economic_epoch_index"].as<uint32_t>(), FIRST_SPENDING_EPOCH );
   BOOST_REQUIRE_EQUAL( log["epoch_count"].as<uint64_t>(), 1u );

   // timestamp is set (non-zero)
   BOOST_REQUIRE( log["timestamp"].as<time_point_sec>().sec_since_epoch() > 0 );

   // total_emission matches expected first epoch
   BOOST_REQUIRE_EQUAL( log["total_emission"].as<int64_t>(),
      test_scale_annual_to_epoch(ANNUAL_INITIAL_EMISSION, 60) );

   // All recorded category amounts are positive (capital_amount is no
   // longer in epoch_log -- retained in the treasury).
   BOOST_REQUIRE( log["compute_amount"].as<int64_t>() > 0 );
   BOOST_REQUIRE( log["capex_amount"].as<int64_t>() > 0 );
   BOOST_REQUIRE( log["governance_amount"].as<int64_t>() > 0 );
   BOOST_REQUIRE( !log.get_object().contains("capital_amount") );

   // Category amounts match expected BPS splits.
   int64_t emission = log["total_emission"].as<int64_t>();
   BOOST_REQUIRE_EQUAL( log["compute_amount"].as<int64_t>(), test_split_bps(emission, COMPUTE_BPS) );
   BOOST_REQUIRE_EQUAL( log["capex_amount"].as<int64_t>(), test_split_bps(emission, CAPEX_BPS) );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Additional coverage: producer pay edge cases
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( all_actives_excluded_standbys_still_paid, sysio_emissions_tester ) try {
   // When no active producer has made a block, only standbys receive payment.
   create_t5_holding_accounts();

   // Set up 24 producers: 21 active + 3 standby
   // Do NOT wait for schedule or produce blocks — no active has made a block
   setup_producers(24);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // Active producer has made no block
   name active = producer_name_at(0);
   name standby = producer_name_at(21);

   asset active_before  = get_wire_balance_paid(active);
   asset standby_before = get_wire_balance_paid(standby);

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   // Active should get nothing (0 blocks)
   BOOST_REQUIRE_EQUAL( get_wire_balance_paid(active), active_before );

   // Standby should get paid (no block production check for standbys)
   auto standby_info = get_producer_info(standby);
   uint32_t standby_rank = producer_rank_position(standby);
   if (standby_rank >= T_STANDBY_START_RANK && standby_rank <= T_STANDBY_END_RANK) {
      int64_t standby_got = get_wire_balance_paid(standby).get_amount() - standby_before.get_amount();
      BOOST_REQUIRE( standby_got > 0 );
   }
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( single_active_producer_paid_per_block, sysio_emissions_tester ) try {
   // A lone producer is paid the per-block rate for its blocks -- never the whole pool: the slots
   // it did not fill and the standby slice both stay in the treasury.
   create_t5_holding_accounts();
   setup_producers(1);
   wait_for_producer_schedule();
   produce_complete_cycles(1, 2);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   const uint32_t blocks = unpaid_blocks_of("producera"_n);
   asset bal_before = get_wire_balance_paid("producera"_n);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   int64_t got = get_wire_balance_paid("producera"_n).get_amount() - bal_before.get_amount();
   BOOST_REQUIRE( got > 0 );

   const int64_t compute = get_epoch_log(FIRST_SPENDING_EPOCH)["compute_amount"].as<int64_t>();
   BOOST_REQUIRE_EQUAL( got, test_block_pay(test_active_pool(compute), blocks,
                                            test_nominal_slots(T_EPOCH_SECS)) );
   BOOST_REQUIRE_LT( got, test_active_pool(compute) );
} FC_LOG_AND_RETHROW()

// Lowering pay_cadence_epochs MID-PERIOD must not multiply the payout: the period that
// closes after the drop holds two accrued epochs and pays its batch pool once, split by
// seat-seconds, and its producer pay once over both epochs' slots.
BOOST_FIXTURE_TEST_CASE( cadence_drop_midperiod_does_not_multiply_batch_payout,
                         sysio_emissions_tester ) try {
   const account_name BATCH_OP = "batchopb"_n;

   create_t5_holding_accounts();

   create_accounts( { BATCH_OP }, false, false, false, true );
   BOOST_REQUIRE_EQUAL( success(),
      register_operator( BATCH_OP, OperatorType::OPERATOR_TYPE_BATCH, /*is_bootstrapped*/true ) );
   BOOST_REQUIRE_EQUAL( success(), init_epoch_state(60, /*operators_per_epoch*/1) );
   produce_blocks(1);

   setup_producers(1);
   wait_for_producer_schedule();
   produce_complete_cycles(1, 2);

   // Cadence 3: the first economic epoch reaches the grid, so it closes its own period without spending, and the second
   // accrues without paying.
   BOOST_REQUIRE_EQUAL( success(), setemitcfg_with_cadence( config::system_account_name, uint16_t(3) ) );
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_EQUAL( get_t5_state()["epoch_count"].as<uint64_t>(), 1u );
   BOOST_REQUIRE_EQUAL( get_t5_state()["total_distributed"].as<int64_t>(), 0 );
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_EQUAL( get_t5_state()["epoch_count"].as<uint64_t>(), 1u ); // non-pay
   BOOST_REQUIRE_GT( get_t5_state()["pending_emission_amount"].as<int64_t>(), 0 );
   // The group served consensus epoch 1, so the period holds its one seat's seat-seconds.
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(1, { BATCH_OP }) );

   // Drop to cadence 1 mid-period: the next economic epoch closes a two-epoch period.
   BOOST_REQUIRE_EQUAL( success(), setemitcfg_with_cadence( config::system_account_name, uint16_t(1) ) );

   const int64_t bal_before = get_wire_balance(BATCH_OP).get_amount();
   produce_blocks(130);
   const uint32_t producer_blocks = unpaid_blocks_of("producera"_n);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );   // pay-epoch
   BOOST_REQUIRE_EQUAL( get_t5_state()["epoch_count"].as<uint64_t>(), 2u );

   auto log = get_epoch_log(3);
   const int64_t compute       = log["compute_amount"].as<int64_t>();
   const int64_t producer_pool = test_split_bps(compute, PRODUCER_BPS);
   const int64_t batch_pool    = compute - producer_pool;

   // The period's only duty draws the whole pool exactly once -- not twice.
   const int64_t got = get_wire_balance_paid(BATCH_OP).get_amount() - bal_before;
   BOOST_REQUIRE_EQUAL( got, batch_pool );

   // And the emission side is not double-paid either: the producer's count spans both accrued
   // epochs, with the blocks carried from before the first one, and is paid once, over the two
   // epochs' worth of slots or the blocks counted, whichever is more.
   const int64_t capex = log["capex_amount"].as<int64_t>();
   const int64_t gov   = log["governance_amount"].as<int64_t>();
   const uint64_t slot_divisor = std::max<uint64_t>(2 * test_nominal_slots(T_EPOCH_SECS), producer_blocks);
   const int64_t producer_pay = test_block_pay(test_active_pool(compute), producer_blocks, slot_divisor);
   BOOST_REQUIRE_EQUAL( get_t5_state()["total_distributed"].as<int64_t>(),
                        producer_pay + batch_pool + capex + gov );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( standby_weight_decreases_by_rank, sysio_emissions_tester ) try {
   // Position 22 receives more than 23, which receives more than 24, etc. -- each an exact,
   // position-fixed share of the retainer slice: weight 29 - position (22→7, 23→6, 24→5) over
   // the constant sum 28, so the four vacant positions' shares stay in the treasury.
   create_t5_holding_accounts();

   // Set up 25 producers: 21 active + 4 standby (ranks 22-25)
   setup_producers(25);
   wait_for_producer_schedule();
   produce_complete_cycles(21, 1); // active producers produce blocks

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   name sb1 = producer_name_at(21); // rank 22, weight 7
   name sb2 = producer_name_at(22); // rank 23, weight 6
   name sb3 = producer_name_at(23); // rank 24, weight 5

   // The fixture's setprodkeys schedule names all 25 producers until the ranked rebuild trims it
   // to 21, so a standby may have held a window -- and block pay is not gated on position, so
   // those blocks are paid on top of the retainer. Expect both, over the roster-wide divisor
   // (one 21-producer rotation already exceeds the 120 slots a 60s period holds).
   uint64_t produced = 0;
   for (uint32_t i = 0; i < 25; ++i) produced += unpaid_blocks_of(producer_name_at(i));
   const uint64_t divisor = std::max<uint64_t>(produced, test_nominal_slots(T_EPOCH_SECS));
   const uint32_t blocks1 = unpaid_blocks_of(sb1), blocks2 = unpaid_blocks_of(sb2), blocks3 = unpaid_blocks_of(sb3);

   asset sb1_before = get_wire_balance_paid(sb1);
   asset sb2_before = get_wire_balance_paid(sb2);
   asset sb3_before = get_wire_balance_paid(sb3);

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   int64_t got1 = get_wire_balance_paid(sb1).get_amount() - sb1_before.get_amount();
   int64_t got2 = get_wire_balance_paid(sb2).get_amount() - sb2_before.get_amount();
   int64_t got3 = get_wire_balance_paid(sb3).get_amount() - sb3_before.get_amount();

   // Higher rank (lower number) should get more: got1 > got2 > got3
   BOOST_REQUIRE( got1 > got2 );
   BOOST_REQUIRE( got2 > got3 );
   BOOST_REQUIRE( got3 > 0 );

   const int64_t compute      = get_epoch_log(FIRST_SPENDING_EPOCH)["compute_amount"].as<int64_t>();
   const int64_t standby_pool = test_standby_pool(compute);
   const int64_t active_pool  = test_active_pool(compute);
   BOOST_REQUIRE_EQUAL( got1, test_standby_pay(standby_pool, 22) + test_block_pay(active_pool, blocks1, divisor) );
   BOOST_REQUIRE_EQUAL( got2, test_standby_pay(standby_pool, 23) + test_block_pay(active_pool, blocks2, divisor) );
   BOOST_REQUIRE_EQUAL( got3, test_standby_pay(standby_pool, 24) + test_block_pay(active_pool, blocks3, divisor) );
   // The retainer alone never exhausts its slice: four positions are vacant.
   BOOST_REQUIRE_LT( test_standby_pay(standby_pool, 22) + test_standby_pay(standby_pool, 23)
                     + test_standby_pay(standby_pool, 24), standby_pool );
} FC_LOG_AND_RETHROW()

// A single standby holds position 22's share alone: the six vacant positions pay nobody.
BOOST_FIXTURE_TEST_CASE( vacant_standby_positions_pay_nobody, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   setup_producers(22);
   wait_for_producer_schedule();
   produce_complete_cycles(21, 1);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   const name standby = producer_name_at(21);
   BOOST_REQUIRE_EQUAL( 22u, producer_rank_position(standby) );
   asset standby_before = get_wire_balance_paid(standby);

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   const int64_t standby_pool =
      test_standby_pool(get_epoch_log(FIRST_SPENDING_EPOCH)["compute_amount"].as<int64_t>());
   BOOST_REQUIRE_GT( standby_pool, 0 );
   const int64_t got = get_wire_balance_paid(standby).get_amount() - standby_before.get_amount();
   BOOST_REQUIRE_GT( got, 0 );
   BOOST_REQUIRE_EQUAL( got, test_standby_pay(standby_pool, 22) );
   BOOST_REQUIRE_EQUAL( got, standby_pool * 7 / 28 );
} FC_LOG_AND_RETHROW()

// A period that runs long holds more blocks than its nominal slots (an epoch can extend while a
// batch operator delivers). The divisor rises to the blocks actually produced, so the rate scales
// down and the active slice is never exceeded.
BOOST_FIXTURE_TEST_CASE( period_running_long_scales_the_rate_down, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   setup_producers(3);
   wait_for_producer_schedule();
   // Four rotations of three producers: 144 blocks, past the 120 slots a 60s period holds.
   produce_complete_cycles(3, 4);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   const std::vector<name> producers{ "producera"_n, "producerb"_n, "producerc"_n };
   std::map<name, uint32_t> blocks;
   std::map<name, asset>    before;
   uint64_t produced = 0;
   for (const auto& p : producers) {
      blocks.emplace(p, unpaid_blocks_of(p));
      before.emplace(p, get_wire_balance_paid(p));
      produced += blocks.at(p);
   }
   BOOST_REQUIRE_GT( produced, test_nominal_slots(T_EPOCH_SECS) );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   const int64_t active_pool =
      test_active_pool(get_epoch_log(FIRST_SPENDING_EPOCH)["compute_amount"].as<int64_t>());
   BOOST_REQUIRE_GT( active_pool, 0 );
   int64_t paid = 0;
   for (const auto& p : producers) {
      const int64_t got = get_wire_balance_paid(p).get_amount() - before.at(p).get_amount();
      BOOST_REQUIRE_GT( got, 0 );
      BOOST_REQUIRE_EQUAL( got, test_block_pay(active_pool, blocks.at(p), produced) );
      paid += got;
   }
   BOOST_REQUIRE_LE( paid, active_pool );
   // Within rounding of the whole slice: every slot the period held was filled.
   BOOST_REQUIRE_GT( paid, active_pool - static_cast<int64_t>(producers.size()) );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Additional coverage: sysio balance accounting
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( sysio_balance_decreases_by_distributed_amount, sysio_emissions_tester ) try {
   // The sysio account should lose exactly (emission - undistributed_producer) in WIRE balance
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   asset sysio_before = get_wire_balance_paid(config::system_account_name);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   asset sysio_after = get_wire_balance_paid(config::system_account_name);

   auto state = get_t5_state();
   int64_t distributed = state["total_distributed"].as<int64_t>();
   BOOST_REQUIRE_GT( distributed, 0 );

   // payepoch commits `distributed` but no longer MOVES it -- recipients are credited and
   // the WIRE stays in the treasury's balance until each one pulls it. The conservation law is
   // therefore "what left + what is owed == what was distributed", which reduces to the original
   // assertion once every recipient has claimed.
   int64_t sysio_decrease = sysio_before.get_amount() - sysio_after.get_amount();
   BOOST_REQUIRE_EQUAL( sysio_decrease + pay_outstanding_total(), distributed );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( sysio_balance_with_producers, sysio_emissions_tester ) try {
   // When producers ARE paid, sysio loses emission minus only the rounding dust
   create_t5_holding_accounts();
   setup_producers(3);
   wait_for_producer_schedule();
   produce_complete_cycles(3, 2);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   asset sysio_before = get_wire_balance_paid(config::system_account_name);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   asset sysio_after = get_wire_balance_paid(config::system_account_name);

   auto state = get_t5_state();
   int64_t distributed = state["total_distributed"].as<int64_t>();

   // payepoch credits rather than transfers, so the treasury only sheds WIRE as
   // recipients claim. Add back what is still owed to recover the pre-change quantity.
   int64_t sysio_decrease = sysio_before.get_amount() - sysio_after.get_amount() + pay_outstanding_total();
   BOOST_REQUIRE_EQUAL( sysio_decrease, distributed );

   // With producers paid, distributed must exceed the "no operators" baseline
   // (producer_pool + batch_pool both undistributed), meaning at least some
   // producer pool was consumed by the eligible producers.
   auto log = get_epoch_log(FIRST_SPENDING_EPOCH);
   int64_t emission = log["total_emission"].as<int64_t>();
   int64_t baseline_no_ops = emission - compute_undistributed_if_no_operators(emission);
   BOOST_REQUIRE( distributed > baseline_no_ops );
   BOOST_REQUIRE( distributed <= emission );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Additional coverage: viewepoch edge cases
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( viewepoch_before_first_epoch, sysio_emissions_tester ) try {
   // viewepoch works before any epoch is processed; until the first tick the next boundary is the
   // economic start time.
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL( success(), seteconomy(60, tpsec(head_secs() + 60)) );
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   auto info = viewepoch();
   BOOST_REQUIRE_EQUAL( info.epoch_count, 0u );
   BOOST_REQUIRE_EQUAL( info.total_distributed, 0 );
   BOOST_REQUIRE_EQUAL( info.treasury_remaining, T5_DISTRIBUTABLE - T5_FLOOR );
   BOOST_REQUIRE_EQUAL( info.next_emission_est,
      test_scale_annual_to_epoch(ANNUAL_INITIAL_EMISSION, 60) );
   BOOST_REQUIRE( info.seconds_until_next > 0 );
   BOOST_REQUIRE( info.seconds_until_next <= 60 );

   // A start time already passed is due now.
   BOOST_REQUIRE_EQUAL( success(), seteconomy(60, tpsec(head_secs() - 60)) );
   produce_blocks(1);   // a fresh block, so the repeat viewepoch is not a duplicate transaction
   BOOST_REQUIRE_EQUAL( viewepoch().seconds_until_next, 0u );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( viewepoch_after_multiple_epochs, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // Epoch 1 (sysio.epoch already at index 1 from fixture's bootstrap_epoch).
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   // Advance sysio.epoch to index 2 across the wall-clock boundary.
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto info = viewepoch();
   BOOST_REQUIRE_EQUAL( info.epoch_count, 2u );
   BOOST_REQUIRE( info.total_distributed > 0 );
   BOOST_REQUIRE_EQUAL( info.treasury_remaining, T5_DISTRIBUTABLE - T5_FLOOR - info.total_distributed );

   // next_emission_est should reflect decay from epoch 2's emission
   const int64_t expected_next =
      test_apply_decay(info.last_epoch_emission, TARGET_ANNUAL_DECAY_BPS, 60);
   BOOST_REQUIRE_EQUAL( info.next_emission_est, expected_next );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Additional coverage: rank boundaries
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( rank_29_and_above_get_nothing, sysio_emissions_tester ) try {
   // Producers with rank > STANDBY_END_RANK (28) should receive nothing
   create_t5_holding_accounts();

   // Set up 30 producers: 21 active + 7 standby (22-28) + 2 beyond (29-30)
   setup_producers(30);
   wait_for_producer_schedule();
   produce_complete_cycles(21, 1);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // Producers at index 28 and 29 should be rank 29 and 30
   name beyond1 = producer_name_at(28);
   name beyond2 = producer_name_at(29);

   asset beyond1_before = get_wire_balance_paid(beyond1);
   asset beyond2_before = get_wire_balance_paid(beyond2);

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_GT( get_epoch_log(FIRST_SPENDING_EPOCH)["compute_amount"].as<int64_t>(), 0 );

   auto b1_info = get_producer_info(beyond1);
   auto b2_info = get_producer_info(beyond2);

   // Only check if their rank is actually > 28
   if (!b1_info.is_null() && producer_rank_position(beyond1) > T_STANDBY_END_RANK) {
      BOOST_REQUIRE_EQUAL( get_wire_balance_paid(beyond1), beyond1_before );
   }
   if (!b2_info.is_null() && producer_rank_position(beyond2) > T_STANDBY_END_RANK) {
      BOOST_REQUIRE_EQUAL( get_wire_balance_paid(beyond2), beyond2_before );
   }
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( rank_28_standby_gets_minimum_weight, sysio_emissions_tester ) try {
   // Rank 28 = weight 1 (29 - 28). Should be the smallest standby payment.
   create_t5_holding_accounts();

   // Set up 28 producers: 21 active + 7 standby (ranks 22-28)
   setup_producers(28);
   wait_for_producer_schedule();
   produce_complete_cycles(21, 1);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   name last_standby = producer_name_at(27); // index 27 = rank 28
   asset last_before = get_wire_balance_paid(last_standby);

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto info = get_producer_info(last_standby);
   if (!info.is_null() && producer_rank_position(last_standby) == T_STANDBY_END_RANK) {
      int64_t got = get_wire_balance_paid(last_standby).get_amount() - last_before.get_amount();
      BOOST_REQUIRE( got > 0 ); // weight = 1, should still get paid
   }
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Additional coverage: inactive producer handling
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( inactive_producer_excluded_from_distribution, sysio_emissions_tester ) try {
   // A producer marked is_active=false should be skipped even if they have valid rank
   create_t5_holding_accounts();
   setup_producers(3);
   wait_for_producer_schedule();
   produce_complete_cycles(3, 2);

   // Deactivate producera by unregistering
   base_tester::push_action(
      config::system_account_name,
      "unregprod"_n,
      vector<permission_level>{{"producera"_n, "active"_n}},
      mvo()("producer", "producera"_n)
   );
   produce_blocks(1);

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   asset bal_a_before = get_wire_balance_paid("producera"_n);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_GT( get_epoch_log(FIRST_SPENDING_EPOCH)["compute_amount"].as<int64_t>(), 0 );

   // Inactive producer should receive nothing
   auto pa_info = get_producer_info("producera"_n);
   if (!pa_info.is_null() && !pa_info["is_active"].as<bool>()) {
      BOOST_REQUIRE_EQUAL( get_wire_balance_paid("producera"_n), bal_a_before );
   }
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Additional coverage: round tracking correctness
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( unpaid_blocks_track_actual_production, sysio_emissions_tester ) try {
   // Verify unpaid_blocks counts actual blocks produced
   create_t5_holding_accounts();
   setup_producers(3);
   wait_for_producer_schedule();

   // Produce 2 complete cycles: 3 producers × 12 blocks × 2 = 72 blocks total
   // Each producer should have ~24 unpaid_blocks
   produce_complete_cycles(3, 2);

   auto pa_info = get_producer_info("producera"_n);
   BOOST_REQUIRE( !pa_info.is_null() );
   uint32_t unpaid = pa_info["unpaid_blocks"].as<uint32_t>();
   BOOST_REQUIRE( unpaid >= 20 ); // at least ~24 blocks produced (allowing for schedule transition)
   BOOST_REQUIRE( unpaid <= 30 ); // bounded above
} FC_LOG_AND_RETHROW()

// =============================================================================
// OPP integration tests
// -----------------------------------------------------------------------------
// These tests exercise emissions's cross-contract reads against the real
// sysio.opreg and sysio.epoch contracts deployed by the fixture, covering:
//
//   - opreg status filter (slashed / terminated producers excluded from pay)
//   - treasury balance floor (gate blocks advance when sysio has insufficient WIRE)
//   - sysio.roa::regnodeowner inline-addnodeowner guard when emitcfg is unset
// =============================================================================

BOOST_FIXTURE_TEST_CASE( opreg_slashed_producer_excluded_from_pay, sysio_emissions_tester ) try {
   // A producer whose opreg status flips from ACTIVE to SLASHED must stop
   // receiving emission pay; their share stays in the treasury rather than
   // being redistributed to surviving producers.
   create_t5_holding_accounts();
   setup_producers(3);
   wait_for_producer_schedule();
   produce_complete_cycles(3, 2);

   // Slash producerb. Emissions should skip it but keep paying the other two.
   BOOST_REQUIRE_EQUAL( success(), slash_operator("producerb"_n) );
   produce_blocks(1);

   auto op_row = get_opreg_operator("producerb"_n);
   BOOST_REQUIRE( !op_row.is_null() );
   // Proto enum fields come through the abi_serializer as their string name.
   BOOST_REQUIRE_EQUAL( op_row["status"].as_string(), "OPERATOR_STATUS_SLASHED" );

   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   const uint32_t blocks_a = unpaid_blocks_of("producera"_n);
   const uint32_t blocks_c = unpaid_blocks_of("producerc"_n);
   asset bal_a_before = get_wire_balance_paid("producera"_n);
   asset bal_b_before = get_wire_balance_paid("producerb"_n);
   asset bal_c_before = get_wire_balance_paid("producerc"_n);

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   int64_t got_a = get_wire_balance_paid("producera"_n).get_amount() - bal_a_before.get_amount();
   int64_t got_b = get_wire_balance_paid("producerb"_n).get_amount() - bal_b_before.get_amount();
   int64_t got_c = get_wire_balance_paid("producerc"_n).get_amount() - bal_c_before.get_amount();

   BOOST_REQUIRE_EQUAL( got_b, 0 );
   BOOST_REQUIRE( got_a > 0 );
   BOOST_REQUIRE( got_c > 0 );
   // producera / producerc are paid exactly their own blocks at the period's rate; producerb's
   // slots' pay does not flow to them.
   const int64_t active_pool = test_active_pool(get_epoch_log(FIRST_SPENDING_EPOCH)["compute_amount"].as<int64_t>());
   BOOST_REQUIRE_EQUAL( got_a, test_block_pay(active_pool, blocks_a, test_nominal_slots(T_EPOCH_SECS)) );
   BOOST_REQUIRE_EQUAL( got_c, test_block_pay(active_pool, blocks_c, test_nominal_slots(T_EPOCH_SECS)) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( opreg_unregistered_account_cannot_become_producer, sysio_emissions_tester ) try {
   const auto producer = producer_name_at(0);
   create_accounts({producer}, false, false, false, true);
   produce_blocks(1);

   BOOST_REQUIRE_EQUAL(
      wasm_assert_msg("producer operator is not eligible for admission"),
      push_system_action(producer, "regproducer"_n, mvo()
         ("producer", producer)
         ("producer_key", get_public_key(producer, "active"))
         ("url", "")
         ("location", 0)) );
   BOOST_REQUIRE(get_producer_info(producer).is_null());
} FC_LOG_AND_RETHROW()

// Node-owner vesting draws on the same `sysio` WIRE balance that backs unclaimed epoch pay, so it
// has to respect the same reserve the epoch gate holds. Without that, a vested owner
// can withdraw WIRE already promised to a `payclaims` row, leaving the later `claimpay` unpayable
// and `payepoch` balance-blocked from then on. That exposure is new: before payouts became
// claimable, epoch pay had already left the treasury by the time a node claim ran.
BOOST_FIXTURE_TEST_CASE( claimnodedis_reserves_outstanding_epoch_pay, sysio_emissions_tester ) try {
   create_t5_holding_accounts();

   // A fully vested T1 owner: claimable == the whole allocation.
   create_user_accounts({ "noderesv"_n });
   const uint32_t start = head_secs() - (T1_DURATION + 10);
   BOOST_REQUIRE_EQUAL( success(), setinittime( config::system_account_name, tpsec(start) ) );
   BOOST_REQUIRE_EQUAL( success(), addnodeowner( ROA, "noderesv"_n, 1 ) );

   const auto vested = viewnodedist( "noderesv"_n );
   BOOST_REQUIRE( vested.can_claim );
   const int64_t claimable = vested.claimable.get_amount();
   BOOST_REQUIRE_GT( claimable, 0 );

   // Credit epoch pay so something is outstanding, using the real payepoch path: one ACTIVE
   // bootstrapped batch operator holding the period's only duty takes the whole batch pool.
   const account_name BATCH_OP = "batchresv"_n;
   create_accounts( { BATCH_OP }, false, false, false, true );
   BOOST_REQUIRE_EQUAL( success(),
      register_operator( BATCH_OP, OperatorType::OPERATOR_TYPE_BATCH, /*is_bootstrapped*/true ) );
   BOOST_REQUIRE_EQUAL( success(), init_epoch_state(60, /*operators_per_epoch*/1) );
   produce_blocks(1);
   setup_producers(1);
   wait_for_producer_schedule();
   produce_complete_cycles(1, 2);
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(1, { BATCH_OP }) );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   const int64_t outstanding = pay_outstanding_total();
   BOOST_REQUIRE_GT( outstanding, 0 );

   // Leave the treasury able to cover the outstanding pay but NOT that plus this node claim.
   create_user_accounts({ "resvdrain"_n });
   const int64_t balance = get_wire_balance(config::system_account_name).get_amount();
   const int64_t target  = outstanding + claimable - 1;   // one short of both
   BOOST_REQUIRE_GT( balance, target );
   base_tester::push_action(
      TOKEN, "transfer"_n,
      vector<permission_level>{{ config::system_account_name, "active"_n }},
      mvo()("from", config::system_account_name)
           ("to", "resvdrain"_n)
           ("quantity", asset(balance - target, WIRE_SYMBOL))
           ("memo", "leave the treasury one short of pay + node claim")
   );
   produce_blocks(1);

   // The withdrawal would eat into WIRE already owed to `payclaims`, so it is refused -- and
   // nothing is spent: the outstanding pay is still fully backed.
   auto blocked = claimnodedis( "noderesv"_n, "noderesv"_n );
   BOOST_REQUIRE( blocked != success() );
   require_substr( blocked, "treasury balance is reserved against owed epoch pay" );
   BOOST_REQUIRE_EQUAL( get_wire_balance(config::system_account_name).get_amount(), target );
   BOOST_REQUIRE_EQUAL( pay_outstanding_total(), outstanding );

   // Fund the treasury by exactly the missing unit and the same claim goes through: the reserve
   // gates on real headroom, it does not block node owners categorically.
   base_tester::push_action(
      TOKEN, "transfer"_n,
      vector<permission_level>{{ "resvdrain"_n, "active"_n }},
      mvo()("from", "resvdrain"_n)
           ("to", config::system_account_name)
           ("quantity", asset(1, WIRE_SYMBOL))
           ("memo", "one unit of headroom")
   );
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL( success(), claimnodedis( "noderesv"_n, "noderesv"_n ) );

   // The point of the reserve: the epoch pay promised earlier is STILL fully backed after the
   // node owner withdrew. Its claim is untouched and the balance can honour it.
   BOOST_REQUIRE_EQUAL( pay_outstanding_total(), outstanding );
   BOOST_REQUIRE_GE( get_wire_balance(config::system_account_name).get_amount(), outstanding );

   // And it really is payable, not merely covered on paper.
   BOOST_REQUIRE_EQUAL(success(),
      push_system_action(BATCH_OP, "claimpay"_n, mvo()("account_name", BATCH_OP)));
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( economic_tick_holds_pay_on_insufficient_treasury_balance, sysio_emissions_tester ) try {
   // The fixture funds sysio with 1_000_000_000 WIRE which easily covers the
   // default emission schedule. If sysio's balance is drained below the period's
   // emission, the readiness gate holds the payout that would spend but neither
   // clock: the economic epoch opens and accrues, and the open blocklog episode (the
   // tick before initt5 started it) records the hold. The gate state is depot-local --
   // nothing is queued for the outposts.
   create_t5_holding_accounts();
   reach_the_grid();
   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // Drain sysio's WIRE balance into a dummy account. Transfer amount chosen
   // so sysio keeps a small balance (much less than epoch_initial_emission).
   create_user_accounts({ "drainacct"_n });
   asset drain_amount = asset::from_string("999999999.000000000 WIRE");
   base_tester::push_action(
      TOKEN, "transfer"_n,
      vector<permission_level>{{ config::system_account_name, "active"_n }},
      mvo()("from", config::system_account_name)
           ("to", "drainacct"_n)
           ("quantity", drain_amount)
           ("memo", "drain for balance-floor test")
   );

   // The tick must succeed (no throw -- the gate records the block and returns cleanly).
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state(EPOCH) );
   BOOST_REQUIRE_EQUAL( consensus_epoch_index(), 1u );
   BOOST_REQUIRE_EQUAL( economic_epoch_index(), FIRST_SPENDING_EPOCH );

   const auto bl = get_blocklog_row(1u);
   BOOST_REQUIRE( !bl.is_null() );
   BOOST_REQUIRE_EQUAL( bl["reason"].as_string(), "EMISSIONS_BLOCK_REASON_BALANCE_INSUFFICIENT" );
   BOOST_REQUIRE_EQUAL( bl["last_epoch_index"].as<uint32_t>(), FIRST_SPENDING_EPOCH );

   // Accrued, not paid: no payepoch ran.
   const auto t5 = get_t5_state();
   BOOST_REQUIRE_EQUAL( t5["last_epoch_index"].as<uint32_t>(), FIRST_SPENDING_EPOCH );
   BOOST_REQUIRE_GT( t5["pending_emission_amount"].as<int64_t>(), 0 );
   BOOST_REQUIRE_EQUAL( t5["epoch_count"].as<uint64_t>(), 0u );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( roa_forcereg_inlines_addnodeowner_happy_path, sysio_emissions_tester ) try {
   // Happy path: with emitcfg present (fixture default), sysio.roa::forcereg
   // fires an inline sysio.system::addnodeowner which writes a nodedist row.
   //
   // The complementary "emitcfg absent -> skip" path is exercised by the
   // Python TestHarness bootstrap in Cluster.py when loadSystemContract=False
   // (not covered by this Boost suite; see sysio.roa_tests.cpp notes). The
   // guard itself (`if (emitcfg.exists())` in sysio.roa::regnodeowner) is
   // load-bearing for bootstrap flows without sysio.system deployed.
   create_user_accounts({ "forceregt1"_n });

   auto trace = forcereg_trace( ROA, "forceregt1"_n, 1 );
   BOOST_REQUIRE( trace );
   BOOST_REQUIRE( !trace->except );

   // Walk the action traces looking for the inline sysio::addnodeowner notice.
   bool saw_addnodeowner = false;
   for (const auto& at : trace->action_traces) {
      if (at.receiver == config::system_account_name && at.act.name == "addnodeowner"_n) {
         saw_addnodeowner = true;
         break;
      }
   }
   BOOST_REQUIRE( saw_addnodeowner );

   // nodedist row created on sysio.system
   auto row = get_nodedist_row("forceregt1"_n);
   BOOST_REQUIRE( !row.is_null() );
   BOOST_REQUIRE_EQUAL( row["account_name"].as<name>(), "forceregt1"_n );
   BOOST_REQUIRE_EQUAL( row["total_allocation"].as<asset>(), T1_ALLOCATION );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// epochlog retention
// ---------------------------------------------------------------------------

BOOST_FIXTURE_TEST_CASE( setemitcfg_rejects_zero_retention, sysio_emissions_tester ) try {
   // epoch_log_retention_count = 0 would never prune; reject so the audit log
   // can never grow unbounded by misconfig.
   auto cfg = mvo()
      ("t1_allocation", T1_ALLOCATION.get_amount())
      ("t2_allocation", T2_ALLOCATION.get_amount())
      ("t3_allocation", T3_ALLOCATION.get_amount())
      ("t1_duration", T1_DURATION) ("t2_duration", T2_DURATION) ("t3_duration", T3_DURATION)
      ("min_claimable", MIN_CLAIMABLE_AMOUNT)
      ("t5_distributable", T5_DISTRIBUTABLE) ("t5_floor", int64_t(125000000000000000LL))
      ("target_annual_decay_bps", TARGET_ANNUAL_DECAY_BPS)
      ("annual_initial_emission", ANNUAL_INITIAL_EMISSION)
      ("annual_max_emission", ANNUAL_MAX_EMISSION) ("annual_min_emission", ANNUAL_MIN_EMISSION)
      ("compute_bps", COMPUTE_BPS)
      ("capex_bps", CAPEX_BPS) ("governance_bps", uint16_t(1000))
      ("producer_bps", PRODUCER_BPS) ("batch_op_bps", uint16_t(3000))
      ("standby_end_rank", T_STANDBY_END_RANK)("standby_bps", T_STANDBY_BPS)
      ("epoch_log_retention_count", uint32_t(0))("pay_cadence_epochs", uint16_t(1));

   auto r = setemitcfg(config::system_account_name, cfg);
   BOOST_REQUIRE( r != success() );
   require_substr( r, "epoch_log_retention_count must be positive" );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( epochlog_prunes_past_retention_cap, sysio_emissions_tester ) try {
   // Set retention cap to 3, advance through 5 epochs, verify only the last
   // 3 epoch_log rows survive.
   create_t5_holding_accounts();

   auto cfg = mvo()
      ("t1_allocation", T1_ALLOCATION.get_amount())
      ("t2_allocation", T2_ALLOCATION.get_amount())
      ("t3_allocation", T3_ALLOCATION.get_amount())
      ("t1_duration", T1_DURATION) ("t2_duration", T2_DURATION) ("t3_duration", T3_DURATION)
      ("min_claimable", MIN_CLAIMABLE_AMOUNT)
      ("t5_distributable", T5_DISTRIBUTABLE) ("t5_floor", int64_t(125000000000000000LL))
      ("target_annual_decay_bps", TARGET_ANNUAL_DECAY_BPS)
      ("annual_initial_emission", ANNUAL_INITIAL_EMISSION)
      ("annual_max_emission", ANNUAL_MAX_EMISSION) ("annual_min_emission", ANNUAL_MIN_EMISSION)
      ("compute_bps", COMPUTE_BPS)
      ("capex_bps", CAPEX_BPS) ("governance_bps", uint16_t(1000))
      ("producer_bps", PRODUCER_BPS) ("batch_op_bps", uint16_t(3000))
      ("standby_end_rank", T_STANDBY_END_RANK)("standby_bps", T_STANDBY_BPS)
      ("epoch_log_retention_count", uint32_t(3))("pay_cadence_epochs", uint16_t(1));
   BOOST_REQUIRE_EQUAL( success(), setemitcfg(config::system_account_name, cfg) );

   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // Epoch 1: the network starts and the first economic epoch opens at once.
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   // Epochs 2-5: cross the wall-clock boundary each time.
   for (int i = 0; i < 4; ++i) {
      produce_blocks(130);
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   }

   // Cap is 3; only epochs 3, 4, 5 should remain. Epochs 1 and 2 are pruned.
   BOOST_REQUIRE( get_epoch_log(1).is_null() );
   BOOST_REQUIRE( get_epoch_log(2).is_null() );
   BOOST_REQUIRE( !get_epoch_log(3).is_null() );
   BOOST_REQUIRE( !get_epoch_log(4).is_null() );
   BOOST_REQUIRE( !get_epoch_log(5).is_null() );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( epochlog_retention_counts_payment_rows_not_epoch_distance,
                         sysio_emissions_tester ) try {
   // With cadence > 1, pay-epoch indexes are spaced apart. Retention is a row
   // count, so an index-distance calculation would prematurely prune rows.
   create_t5_holding_accounts();
   auto cfg = default_emit_cfg(uint16_t(2), ANNUAL_MAX_EMISSION, uint32_t(3));
   BOOST_REQUIRE_EQUAL(success(), setemitcfg(config::system_account_name, cfg));
   BOOST_REQUIRE_EQUAL(success(), initt5(config::system_account_name));

   for (const uint32_t epoch_index : {1u, 3u, 5u, 7u, 9u}) {
      BOOST_REQUIRE_EQUAL(success(), accrue(epoch_index, int64_t(1)));
      BOOST_REQUIRE_EQUAL(success(), push_system_action(EPOCH, "payepoch"_n, mvo()
         ("epoch_index", epoch_index)
         ("batch_op_groups", vector<vector<name>>{})
         ("period_emission", int64_t(1))
         ("spend", true)));
   }

   BOOST_REQUIRE(get_epoch_log(1).is_null());
   BOOST_REQUIRE(get_epoch_log(3).is_null());
   BOOST_REQUIRE(!get_epoch_log(5).is_null());
   BOOST_REQUIRE(!get_epoch_log(7).is_null());
   BOOST_REQUIRE(!get_epoch_log(9).is_null());
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// pay_cadence_epochs > 1 (period-based pay)
// ---------------------------------------------------------------------------
//
// The cases below exercise the cadence-aware path: accrueepoch fires every
// epoch, payepoch fires only on the period boundary (target_epoch >=
// period_start_epoch + cadence - 1). Per-epoch state (last_epoch_emission,
// last_epoch_index) is owned by accrueepoch; the period accumulator
// (pending_emission_amount, batch_group_epochs, period_start_epoch) is
// drained by payepoch.

BOOST_FIXTURE_TEST_CASE( pay_cadence_2_pays_every_other_epoch, sysio_emissions_tester ) try {
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL( success(), setemitcfg_with_cadence( config::system_account_name, uint16_t(2) ) );

   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // First advance: target_epoch=1. With period_start_epoch=0 and cadence=2
   // the pay condition (target >= 0 + 2 - 1) is target >= 1, so this IS a
   // pay-epoch. But pending_emission_amount starts at 0, so the period
   // emission equals one per-epoch share -- effectively the same payout the
   // cadence=1 case would produce on epoch 1, modulo the period_start_epoch
   // moving to 2 instead of 2 (no difference for genesis).
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   {
      auto state = get_t5_state();
      BOOST_REQUIRE_EQUAL( state["epoch_count"].as<uint64_t>(), 1u );
      BOOST_REQUIRE_EQUAL( state["pending_emission_amount"].as<int64_t>(), 0 );
      BOOST_REQUIRE_EQUAL( state["period_start_epoch"].as<uint32_t>(), 2u );
   }

   // Second advance: target_epoch=2, period_start=2. Condition (target >= 2 +
   // 2 - 1 = 3) is FALSE, so this is a NON-pay epoch. accrueepoch fires
   // alone; epoch_count stays at 1, pending grows by one per-epoch share.
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   {
      auto state = get_t5_state();
      BOOST_REQUIRE_EQUAL( state["epoch_count"].as<uint64_t>(), 1u );  // payepoch did NOT fire
      BOOST_REQUIRE( state["pending_emission_amount"].as<int64_t>() > 0 );  // accumulating
      BOOST_REQUIRE_EQUAL( state["last_epoch_index"].as<uint32_t>(), 2u );  // accrueepoch advanced index
   }

   // Third advance: target_epoch=3, period_start=2. Condition (target >= 3)
   // is TRUE; pay-epoch fires. pending drains, epoch_count==2,
   // period_start_epoch advances to 4 for the next period.
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   {
      auto state = get_t5_state();
      BOOST_REQUIRE_EQUAL( state["epoch_count"].as<uint64_t>(), 2u );  // payepoch fired
      BOOST_REQUIRE_EQUAL( state["pending_emission_amount"].as<int64_t>(), 0 );  // drained
      BOOST_REQUIRE_EQUAL( state["period_start_epoch"].as<uint32_t>(), 4u );  // next period anchor
   }
} FC_LOG_AND_RETHROW()

// WNS-13 / WIRE-343: a pay period pays every roster that served in it, not the
// roster in place when it closes. Seat-seconds name their members when each
// consensus epoch closes, so two rotating one-member rosters split a cadence-two
// period evenly, and the consumed seat-seconds leave the next period to pay
// independently as well.
BOOST_FIXTURE_TEST_CASE( pay_cadence_rotating_batch_rosters_receive_their_own_epochs,
                         sysio_emissions_tester ) try {
   const account_name BATCH_OP_A = "batchopa"_n;
   const account_name BATCH_OP_B = "batchopb"_n;

   create_t5_holding_accounts();
   create_accounts({ BATCH_OP_A, BATCH_OP_B }, false, false, false, true);
   BOOST_REQUIRE_EQUAL( success(),
      register_operator(BATCH_OP_A, OperatorType::OPERATOR_TYPE_BATCH, /*is_bootstrapped*/true) );
   BOOST_REQUIRE_EQUAL( success(),
      register_operator(BATCH_OP_B, OperatorType::OPERATOR_TYPE_BATCH, /*is_bootstrapped*/true) );

   BOOST_REQUIRE_EQUAL( success(),
      setemitcfg_with_cadence(config::system_account_name, uint16_t(2)) );
   BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );

   // Economic epoch 1 is the shortened genesis pay period. Claim it before
   // comparing the two full cadence-two periods below.
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   const int64_t a_before = get_wire_balance_paid(BATCH_OP_A).get_amount();
   const int64_t b_before = get_wire_balance_paid(BATCH_OP_B).get_amount();

   // Economic epochs 2 and 3 are the first full period; each roster closes one
   // consensus epoch in it.
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(1, { BATCH_OP_A }) );
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() ); // epoch 2, non-pay
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(2, { BATCH_OP_B }) );
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() ); // epoch 3, pay
   const int64_t a_first = get_wire_balance_paid(BATCH_OP_A).get_amount() - a_before;
   const int64_t b_first = get_wire_balance_paid(BATCH_OP_B).get_amount() - b_before;
   BOOST_REQUIRE_GT(a_first, 0);
   BOOST_REQUIRE_GT(b_first, 0);
   BOOST_REQUIRE_EQUAL(a_first, b_first);

   // A second period proves payepoch consumed the first period's seat-seconds: rows
   // surviving it would skew this period's split.
   const int64_t a_after_first = get_wire_balance(BATCH_OP_A).get_amount();
   const int64_t b_after_first = get_wire_balance(BATCH_OP_B).get_amount();
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(3, { BATCH_OP_A }) );
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() ); // epoch 4, non-pay
   BOOST_REQUIRE_EQUAL( success(), rcrdduty(4, { BATCH_OP_B }) );
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() ); // epoch 5, pay
   const int64_t a_second = get_wire_balance_paid(BATCH_OP_A).get_amount() - a_after_first;
   const int64_t b_second = get_wire_balance_paid(BATCH_OP_B).get_amount() - b_after_first;
   BOOST_REQUIRE_GT(a_second, 0);
   BOOST_REQUIRE_GT(b_second, 0);
   BOOST_REQUIRE_EQUAL(a_second, b_second);
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( pay_cadence_pending_accumulates_then_drains, sysio_emissions_tester ) try {
   // Cadence=3 under period_start_epoch=0: pay-epoch condition is target >= 2,
   // but target=1, run on time, reaches the grid and so closes its own period
   // off cadence. From period_start_epoch=2, target=2..3 are non-pay and
   // target=4 pays.
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL( success(), setemitcfg_with_cadence( config::system_account_name, uint16_t(3) ) );

   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // First advance is target=1: the tick reaching the grid pays its one per-epoch
   // share out without spending it. pending drains, epoch_count becomes 1,
   // period_start_epoch advances to 2.
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   {
      auto state = get_t5_state();
      BOOST_REQUIRE_EQUAL( state["epoch_count"].as<uint64_t>(), 1u );
      BOOST_REQUIRE_EQUAL( state["pending_emission_amount"].as<int64_t>(), 0 );
      BOOST_REQUIRE_EQUAL( state["period_start_epoch"].as<uint32_t>(), 2u );
      BOOST_REQUIRE_EQUAL( state["total_distributed"].as<int64_t>(), 0 );
      const int64_t per_epoch_after_genesis = state["last_epoch_emission"].as<int64_t>();
      BOOST_REQUIRE( per_epoch_after_genesis > 0 );
      require_catch_up_payout_row(1, per_epoch_after_genesis);
   }

   // Second + third advances: target=2, target=3. Both non-pay (2 < 4 and
   // 3 < 4 under period_start=2, cadence=3). pending grows by
   // per-epoch share each advance.
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );  // target=2 non-pay
   const int64_t pending_after_one = get_t5_state()["pending_emission_amount"].as<int64_t>();
   BOOST_REQUIRE( pending_after_one > 0 );

   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );  // target=3 non-pay
   const int64_t pending_after_two = get_t5_state()["pending_emission_amount"].as<int64_t>();
   BOOST_REQUIRE( pending_after_two > pending_after_one );
   BOOST_REQUIRE_EQUAL( get_t5_state()["epoch_count"].as<uint64_t>(), 1u );

   // Fourth advance: target=4, pay-epoch (4 >= 2 + 3 - 1 = 4). pending drains,
   // epoch_count==2, period_start_epoch advances to 5.
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   {
      auto state = get_t5_state();
      BOOST_REQUIRE_EQUAL( state["epoch_count"].as<uint64_t>(), 2u );
      BOOST_REQUIRE_EQUAL( state["pending_emission_amount"].as<int64_t>(), 0 );
      BOOST_REQUIRE_EQUAL( state["period_start_epoch"].as<uint32_t>(), 5u );
   }
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( pay_cadence_epochlog_only_on_pay_epoch, sysio_emissions_tester ) try {
   // Audit log (`epochlog` table) gains one row per payepoch invocation; non-
   // pay epochs add nothing. With cadence=2, advancing through epochs 1..4
   // produces exactly two epochlog rows (epochs 1 and 3 -- the genesis pay-
   // epoch under cadence=2 and the next period boundary).
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL( success(), setemitcfg_with_cadence( config::system_account_name, uint16_t(2) ) );

   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );  // target=1 pay (genesis)
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );  // target=2 non-pay
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );  // target=3 pay

   BOOST_REQUIRE( !get_epoch_log(1).is_null() );  // pay-epoch -> row written
   BOOST_REQUIRE(  get_epoch_log(2).is_null() );  // non-pay   -> no row
   BOOST_REQUIRE( !get_epoch_log(3).is_null() );  // pay-epoch -> row written
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( pay_cadence_treasury_exhausted_gates_non_pay_epoch, sysio_emissions_tester ) try {
   // TREASURY_EXHAUSTED gates EVERY epoch (pay or non-pay), not just pay-epochs.
   // Otherwise the gate would silently advance non-pay epochs into a depleted
   // treasury and only block at the period boundary. Verifies that with
   // pay_cadence_epochs > 1 and a treasury at floor, the FIRST non-pay
   // advance attempt blocks with TREASURY_EXHAUSTED and state does not
   // advance.
   create_t5_holding_accounts();

   auto cfg = mvo()
      ("t1_allocation", T1_ALLOCATION.get_amount())
      ("t2_allocation", T2_ALLOCATION.get_amount())
      ("t3_allocation", T3_ALLOCATION.get_amount())
      ("t1_duration", T1_DURATION) ("t2_duration", T2_DURATION) ("t3_duration", T3_DURATION)
      ("min_claimable", MIN_CLAIMABLE_AMOUNT)
      ("t5_distributable", int64_t(125000000000000000LL))
      ("t5_floor",         int64_t(125000000000000000LL))   // distributable == floor -> remaining=0
      ("target_annual_decay_bps", TARGET_ANNUAL_DECAY_BPS)
      ("annual_initial_emission", int64_t(0))               // forces per-epoch emission == 0
      ("annual_max_emission", ANNUAL_MAX_EMISSION) ("annual_min_emission", int64_t(0))
      ("compute_bps", COMPUTE_BPS)
      ("capex_bps", CAPEX_BPS) ("governance_bps", uint16_t(1000))
      ("producer_bps", PRODUCER_BPS) ("batch_op_bps", uint16_t(3000))
      ("standby_end_rank", T_STANDBY_END_RANK)("standby_bps", T_STANDBY_BPS)
      ("epoch_log_retention_count", uint32_t(8640))
      ("pay_cadence_epochs", uint16_t(3));                  // non-pay epochs in the period
   BOOST_REQUIRE_EQUAL( success(), setemitcfg(config::system_account_name, cfg) );
   BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );

   // Genesis advance (target=1) is a non-pay epoch under cadence=3 but the
   // gate must still block it because per-epoch emission is zero.
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );

   auto bl = get_blocklog_row(1u);
   BOOST_REQUIRE( !bl.is_null() );
   BOOST_REQUIRE_EQUAL( bl["reason"].as_string(), "EMISSIONS_BLOCK_REASON_TREASURY_EXHAUSTED" );

   // State must not have advanced: no accrueepoch fired, last_epoch_index
   // stays at 0 (the initt5 value), pending stays at 0.
   auto state = get_t5_state();
   BOOST_REQUIRE_EQUAL( state["last_epoch_index"].as<uint32_t>(), 0u );
   BOOST_REQUIRE_EQUAL( state["pending_emission_amount"].as<int64_t>(), 0 );
   BOOST_REQUIRE_EQUAL( state["epoch_count"].as<uint64_t>(), 0u );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( pay_cadence_change_via_setemitcfg_takes_effect, sysio_emissions_tester ) try {
   // setemitcfg can change pay_cadence_epochs at any time; the new value
   // takes effect on the next advance. Verifies that lowering cadence
   // mid-period turns a previously-non-pay epoch into a pay-epoch.
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL( success(), setemitcfg_with_cadence( config::system_account_name, uint16_t(3) ) );

   BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );

   // Advance 1 under cadence=3: target=1 reaches the grid, so it closes its
   // own period off cadence; period_start_epoch advances to 2.
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   BOOST_REQUIRE_EQUAL( get_t5_state()["epoch_count"].as<uint64_t>(), 1u );

   // Advance 2 under cadence=3: target=2 is non-pay (2 < 2 + 3 - 1 = 4).
   // pending grows; epoch_count stays at 1.
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   {
      auto state = get_t5_state();
      BOOST_REQUIRE_EQUAL( state["epoch_count"].as<uint64_t>(), 1u );
      BOOST_REQUIRE( state["pending_emission_amount"].as<int64_t>() > 0 );
   }

   // Lower cadence to 1 mid-period. Next advance should pay.
   BOOST_REQUIRE_EQUAL( success(), setemitcfg_with_cadence( config::system_account_name, uint16_t(1) ) );

   // Advance 3 under cadence=1: target=3, period_start=2, condition
   // (3 >= 2 + 1 - 1 = 2) TRUE -> pay-epoch. period_emission = pending +
   // this-epoch's share; payepoch drains pending to 0 and advances
   // period_start_epoch to 4.
   produce_blocks(130);
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   {
      auto state = get_t5_state();
      BOOST_REQUIRE_EQUAL( state["epoch_count"].as<uint64_t>(), 2u );
      BOOST_REQUIRE_EQUAL( state["pending_emission_amount"].as<int64_t>(), 0 );
      BOOST_REQUIRE_EQUAL( state["period_start_epoch"].as<uint32_t>(), 4u );
   }
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// The end of the T5 budget: shares sized on the headroom net of pending
// ---------------------------------------------------------------------------

/// Drives the T5 budget to its end at a pay cadence above one.
///
/// Its config pushes the whole period emission to the capex bucket, so nothing is credited or retained: every payepoch
/// adds exactly the period total to total_distributed, and the budget can be checked to the subunit.
class t5_budget_tail_tester : public sysio_emissions_tester {
public:
   /// Every epoch of the first pay period accrues this share (60s epochs).
   const int64_t initial_share = test_scale_annual_to_epoch(ANNUAL_INITIAL_EMISSION, T_EPOCH_SECS);

   /// Capex-only config at `cadence` whose T5 budget is `budget` subunits above the floor.
   fc::variant_object capex_only_cfg( uint16_t cadence, int64_t budget ) {
      return fc::mutable_variant_object( default_emit_cfg(cadence) )
         .set("t5_distributable", T5_FLOOR + budget)
         .set("compute_bps",      uint16_t(0))
         .set("capex_bps",        uint16_t(10'000))
         .set("governance_bps",   uint16_t(0));
   }

   /// Apply capex_only_cfg and initialize T5.
   void start( uint16_t cadence, int64_t budget ) {
      create_t5_holding_accounts();
      BOOST_REQUIRE_EQUAL( success(), setemitcfg(config::system_account_name, capex_only_cfg(cadence, budget)) );
      BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );
   }

   /// Tick the next economic epoch on time: close the pending block, then cross the epoch's boundary unless it has
   /// passed. A gate block also returns success.
   void advance_one() {
      produce_blocks(1);
      if (!economic_epoch_due()) cross_economic_boundaries(1);
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   }

   /// The share the gate accrues next, mirroring compute_epoch_emission: the initial share during the first pay
   /// period's scheduled epochs, then the decayed last positive share clamped to the per-epoch min/max, either way
   /// capped at the budget left net of the pending accrual.
   int64_t expected_share( const fc::variant& state, int64_t budget, uint16_t cadence ) const {
      const int64_t net = budget - state["total_distributed"].as<int64_t>()
                                 - state["pending_emission_amount"].as<int64_t>();
      if (net <= 0) return 0;
      const uint64_t last_accrued   = state["last_epoch_index"].as<uint64_t>();
      const bool     initial_window = state["epoch_count"].as<uint64_t>() == 0 &&
         (last_accrued == 0 || last_accrued + 1 < state["period_start_epoch"].as<uint64_t>() + cadence);
      int64_t curve = initial_share;
      if (!initial_window) {
         curve = std::clamp(
            test_apply_decay(state["last_epoch_emission"].as<int64_t>(), TARGET_ANNUAL_DECAY_BPS, T_EPOCH_SECS),
            test_scale_annual_to_epoch(ANNUAL_MIN_EMISSION, T_EPOCH_SECS),
            test_scale_annual_to_epoch(ANNUAL_MAX_EMISSION, T_EPOCH_SECS));
      }
      return std::min(curve, net);
   }

   /// Advance the economic epochs after the current one through `last_epoch`, checking after every advance that the
   /// epoch moved, that total_distributed + pending_emission_amount never exceeds the budget, and that the epoch
   /// accrued expected_share. Each boundary must pay exactly what its period accrued, zero-share epochs included, leave
   /// nothing pending, and settle its batch pool.
   ///
   /// @return how many of those epochs accrued a zero share.
   uint32_t walk_epochs( uint16_t cadence, int64_t budget, uint32_t last_epoch ) {
      uint32_t zero_shares = 0;
      for (uint32_t epoch = economic_epoch_index() + 1; epoch <= last_epoch; ++epoch) {
         const auto before = get_t5_state();
         const int64_t share              = expected_share(before, budget, cadence);
         const int64_t distributed_before = before["total_distributed"].as<int64_t>();
         const int64_t pending_before     = before["pending_emission_amount"].as<int64_t>();
         const int64_t capex_before       = get_wire_balance(CAPEX_ACCOUNT).get_amount();
         advance_one();

         const auto after = get_t5_state();
         const int64_t distributed = after["total_distributed"].as<int64_t>();
         const int64_t pending     = after["pending_emission_amount"].as<int64_t>();
         BOOST_REQUIRE_EQUAL( after["last_epoch_index"].as<uint32_t>(), epoch );
         BOOST_REQUIRE_LE( distributed + pending, budget );
         if (share == 0) ++zero_shares;

         // The gate's pay rule. period_start_epoch starts at 0, so the genesis period ends at economic epoch
         // cadence - 1, or at the first accrual when that is later.
         if (epoch >= before["period_start_epoch"].as<uint32_t>() + cadence - 1) {
            const int64_t period = pending_before + share;
            const auto log = get_epoch_log(epoch);
            BOOST_REQUIRE_EQUAL( log["total_emission"].as<int64_t>(), period );
            BOOST_REQUIRE( log["batch_settled"].as_bool() );
            BOOST_REQUIRE_EQUAL( distributed - distributed_before, period );
            BOOST_REQUIRE_EQUAL( get_wire_balance(CAPEX_ACCOUNT).get_amount() - capex_before, period );
            BOOST_REQUIRE_EQUAL( pending, 0 );
         } else {
            BOOST_REQUIRE_EQUAL( pending - pending_before, share );
            BOOST_REQUIRE_EQUAL( distributed, distributed_before );
         }
      }
      return zero_shares;
   }

   /// The clock reaches the grid before initt5, so every payout spends. The budget is the genesis period's shares plus
   /// half a share: the genesis period accrues a full share per epoch, leaving the first full period half a share, less
   /// than `cadence` epochs of emission. That period's first epoch takes the half, its other epochs accrue nothing, and
   /// its boundary pays exactly the half. The budget is then spent, so the next epoch halts.
   void check_budget_holds_through_the_tail( uint16_t cadence ) {
      reach_the_grid();
      const uint32_t first_accrual   = economic_epoch_index() + 1;
      const uint32_t genesis_end     = std::max<uint32_t>(first_accrual, cadence - 1u);
      const int64_t  genesis_epochs  = genesis_end - first_accrual + 1;
      const int64_t  budget          = (2 * genesis_epochs + 1) * initial_share / 2;
      const uint32_t tail_end        = genesis_end + cadence;
      start(cadence, budget);
      BOOST_REQUIRE_EQUAL( walk_epochs(cadence, budget, tail_end), static_cast<uint32_t>(cadence - 1) );
      BOOST_REQUIRE_EQUAL( get_t5_state()["total_distributed"].as<int64_t>(), budget );

      advance_one();
      const uint32_t halted = tail_end + 1;
      const auto row = get_blocklog_row(halted);
      BOOST_REQUIRE( !row.is_null() );
      BOOST_REQUIRE_EQUAL( row["reason"].as_string(), "EMISSIONS_BLOCK_REASON_TREASURY_EXHAUSTED" );
      BOOST_REQUIRE_EQUAL( get_t5_state()["last_epoch_index"].as<uint32_t>(), halted - 1 );
   }

   /// Move `amount` WIRE from `from` to `to`, signed by `from`.
   void transfer_wire( account_name from, account_name to, int64_t amount ) {
      base_tester::push_action( TOKEN, "transfer"_n, vector<permission_level>{{ from, "active"_n }},
         mvo()("from", from)("to", to)("quantity", asset(amount, WIRE_SYMBOL))("memo", "t5 budget tail test") );
      produce_blocks(1);
   }

   static constexpr account_name CAPEX_ACCOUNT = "sysio.ops"_n;
};

BOOST_FIXTURE_TEST_CASE( tail_pay_period_stays_within_budget_at_cadence_2, t5_budget_tail_tester ) try {
   check_budget_holds_through_the_tail(2);
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( tail_pay_period_stays_within_budget_at_cadence_4, t5_budget_tail_tester ) try {
   check_budget_holds_through_the_tail(4);
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( genesis_pay_period_caps_its_shares_at_net_headroom, t5_budget_tail_tester ) try {
   // Every genesis-period epoch accrues the initial share, capped only by the budget. The clock reaches the grid before
   // initt5, so the genesis period is epochs 2 to 4. With 1.5 shares of budget, epoch 2 takes a full share, epoch 3 the
   // half left net of it, and boundary epoch 4 accrues nothing and pays the 1.5 shares. The budget is then spent, so
   // epoch 5 halts.
   constexpr uint16_t cadence = 5;
   const int64_t budget = 3 * initial_share / 2;
   reach_the_grid();
   start(cadence, budget);
   BOOST_REQUIRE_EQUAL( walk_epochs(cadence, budget, cadence - 1u), 1u );
   BOOST_REQUIRE_EQUAL( get_epoch_log(cadence - 1u)["total_emission"].as<int64_t>(), budget );
   BOOST_REQUIRE_EQUAL( get_t5_state()["total_distributed"].as<int64_t>(), budget );

   advance_one();
   const auto row = get_blocklog_row(cadence);
   BOOST_REQUIRE( !row.is_null() );
   BOOST_REQUIRE_EQUAL( row["reason"].as_string(), "EMISSIONS_BLOCK_REASON_TREASURY_EXHAUSTED" );
   BOOST_REQUIRE_EQUAL( get_t5_state()["last_epoch_index"].as<uint32_t>(), cadence - 1u );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( zero_share_epochs_keep_the_decay_base, t5_budget_tail_tester ) try {
   // The clock reaches the grid before initt5, so the genesis period is epochs 2 and 3, and the first full period opens
   // with 1.5 shares left: a decayed share, then the clamped remainder, then two zero shares. The zero shares must
   // leave the decay base at that remainder, so once governance raises the budget the curve resumes from it, not from
   // the per-epoch minimum a reset base would give. The halted economic epoch is spent; the next one accrues.
   constexpr uint16_t cadence = 4;
   const int64_t budget = 7 * initial_share / 2;
   reach_the_grid();
   start(cadence, budget);
   BOOST_REQUIRE_EQUAL( walk_epochs(cadence, budget, 2u * cadence - 1), 2u );

   const int64_t decayed   = test_apply_decay(initial_share, TARGET_ANNUAL_DECAY_BPS, T_EPOCH_SECS);
   const int64_t remainder = budget - 2 * initial_share - decayed;
   BOOST_REQUIRE_GT( remainder, 0 );
   BOOST_REQUIRE_LT( remainder, decayed );
   BOOST_REQUIRE_EQUAL( get_t5_state()["last_epoch_emission"].as<int64_t>(), remainder );

   advance_one();
   const auto halted = get_blocklog_row(2u * cadence);
   BOOST_REQUIRE( !halted.is_null() );
   BOOST_REQUIRE_EQUAL( halted["reason"].as_string(), "EMISSIONS_BLOCK_REASON_TREASURY_EXHAUSTED" );

   BOOST_REQUIRE_EQUAL( success(),
      setemitcfg(config::system_account_name, capex_only_cfg(cadence, budget + 10 * initial_share)) );
   advance_one();
   const int64_t resumed = test_apply_decay(remainder, TARGET_ANNUAL_DECAY_BPS, T_EPOCH_SECS);
   BOOST_REQUIRE_GT( resumed, test_scale_annual_to_epoch(ANNUAL_MIN_EMISSION, T_EPOCH_SECS) );
   const auto state = get_t5_state();
   BOOST_REQUIRE_EQUAL( state["last_epoch_index"].as<uint32_t>(), 2u * cadence + 1 );
   BOOST_REQUIRE_EQUAL( state["pending_emission_amount"].as<int64_t>(), resumed );
   BOOST_REQUIRE_EQUAL( state["last_epoch_emission"].as<int64_t>(), resumed );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( zero_curve_pays_the_open_period_then_blocks_with_budget_left, t5_budget_tail_tester ) try {
   // Governance can zero the curve mid-period while budget remains. The period's remaining epochs accrue nothing but
   // still advance, and its boundary pays what was pending. The next epoch has a zero share with nothing pending and
   // must block as TREASURY_EXHAUSTED: letting it through would reach a boundary with an empty period, which payepoch
   // refuses, aborting every tick. Restoring the curve resumes from the last positive share at the next economic
   // epoch.
   constexpr uint16_t cadence = 4;
   const int64_t budget = 100 * initial_share;
   reach_the_grid();
   start(cadence, budget);
   walk_epochs(cadence, budget, cadence);   // the genesis period pays at epoch 3; epoch 4 accrues a decayed share

   const int64_t decayed = test_apply_decay(initial_share, TARGET_ANNUAL_DECAY_BPS, T_EPOCH_SECS);
   BOOST_REQUIRE_EQUAL( get_t5_state()["pending_emission_amount"].as<int64_t>(), decayed );

   BOOST_REQUIRE_EQUAL( success(), setemitcfg(config::system_account_name,
      fc::mutable_variant_object( capex_only_cfg(cadence, budget) )
         .set("annual_max_emission", int64_t(0))
         .set("annual_min_emission", int64_t(0))) );

   const uint32_t boundary = 2u * cadence - 1;
   for (uint32_t epoch = cadence + 1; epoch < boundary; ++epoch) {
      advance_one();
      const auto state = get_t5_state();
      BOOST_REQUIRE_EQUAL( state["last_epoch_index"].as<uint32_t>(), epoch );
      BOOST_REQUIRE_EQUAL( state["pending_emission_amount"].as<int64_t>(), decayed );
      BOOST_REQUIRE_EQUAL( state["last_epoch_emission"].as<int64_t>(), decayed );
   }

   const int64_t distributed_before = get_t5_state()["total_distributed"].as<int64_t>();
   advance_one();
   BOOST_REQUIRE_EQUAL( get_epoch_log(boundary)["total_emission"].as<int64_t>(), decayed );
   auto state = get_t5_state();
   BOOST_REQUIRE_EQUAL( state["last_epoch_index"].as<uint32_t>(), boundary );
   BOOST_REQUIRE_EQUAL( state["pending_emission_amount"].as<int64_t>(), 0 );
   const int64_t distributed = state["total_distributed"].as<int64_t>();
   BOOST_REQUIRE_EQUAL( distributed, distributed_before + decayed );

   advance_one();
   const auto row = get_blocklog_row(boundary + 1);
   BOOST_REQUIRE( !row.is_null() );
   BOOST_REQUIRE_EQUAL( row["reason"].as_string(), "EMISSIONS_BLOCK_REASON_TREASURY_EXHAUSTED" );
   BOOST_REQUIRE_EQUAL( row["treasury_remaining"].as<int64_t>(), budget - distributed );
   BOOST_REQUIRE_LT( distributed, budget );
   BOOST_REQUIRE_EQUAL( get_t5_state()["last_epoch_index"].as<uint32_t>(), boundary );

   BOOST_REQUIRE_EQUAL( success(), setemitcfg(config::system_account_name, capex_only_cfg(cadence, budget)) );
   advance_one();
   const int64_t resumed = test_apply_decay(decayed, TARGET_ANNUAL_DECAY_BPS, T_EPOCH_SECS);
   state = get_t5_state();
   BOOST_REQUIRE_EQUAL( state["last_epoch_index"].as<uint32_t>(), boundary + 2 );
   BOOST_REQUIRE_EQUAL( state["pending_emission_amount"].as<int64_t>(), resumed );
   BOOST_REQUIRE_EQUAL( state["last_epoch_emission"].as<int64_t>(), resumed );
   BOOST_REQUIRE( get_blocklog_row(boundary + 1).is_null() );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( viewepoch_reports_headroom_net_of_pending, t5_budget_tail_tester ) try {
   // treasury_remaining must exclude what the open pay period has already accrued, and next_emission_est must be the
   // share the gate then accrues: zero once the period holds the rest of the budget.
   constexpr uint16_t cadence = 4;
   const int64_t budget = 9 * initial_share / 2;
   reach_the_grid();
   start(cadence, budget);

   bool saw_partial_commit = false; // pending > 0 with budget still uncommitted
   bool saw_full_commit    = false; // pending > 0 and nothing left uncommitted
   for (uint32_t epoch = economic_epoch_index() + 1; epoch <= 2u * cadence - 1; ++epoch) {
      const auto state = get_t5_state();
      const int64_t pending = state["pending_emission_amount"].as<int64_t>();
      const int64_t net     = budget - state["total_distributed"].as<int64_t>() - pending;
      const auto info = viewepoch();
      BOOST_REQUIRE_EQUAL( info.treasury_remaining, std::max<int64_t>(net, 0) );
      saw_partial_commit = saw_partial_commit || (pending > 0 && net > 0);
      saw_full_commit    = saw_full_commit || (pending > 0 && net == 0 && info.next_emission_est == 0);

      advance_one();
      const bool boundary = epoch == cadence - 1u || epoch == 2u * cadence - 1;
      const int64_t accrued = boundary
         ? get_epoch_log(epoch)["total_emission"].as<int64_t>() - pending
         : get_t5_state()["pending_emission_amount"].as<int64_t>() - pending;
      BOOST_REQUIRE_EQUAL( accrued, info.next_emission_est );
   }
   BOOST_REQUIRE( saw_partial_commit );
   BOOST_REQUIRE( saw_full_commit );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( balance_blocked_zero_share_boundary_records_the_period_total, t5_budget_tail_tester ) try {
   // The tail boundary accrues a zero share, so its period total is all pending. If the treasury cannot cover it, the
   // blocklog must record that total (the amount the balance test compared) rather than the zero share. The period
   // stays open past its cadence, and the next economic epoch pays it in full once the balance is back.
   const account_name DRAIN = "tailbaldrain"_n;
   constexpr uint16_t cadence = 4;
   const int64_t budget = 9 * initial_share / 2;
   reach_the_grid();
   start(cadence, budget);
   const uint32_t boundary = 2u * cadence - 1;
   while (economic_epoch_index() + 1 < boundary) advance_one();

   const auto state = get_t5_state();
   const int64_t pending = state["pending_emission_amount"].as<int64_t>();
   BOOST_REQUIRE_GT( pending, 0 );
   BOOST_REQUIRE_EQUAL( expected_share(state, budget, cadence), 0 );

   create_user_accounts({ DRAIN });
   const int64_t drained = get_wire_balance(config::system_account_name).get_amount() - pending / 2;
   transfer_wire(config::system_account_name, DRAIN, drained);
   advance_one();

   const auto row = get_blocklog_row(boundary);
   BOOST_REQUIRE( !row.is_null() );
   BOOST_REQUIRE_EQUAL( row["reason"].as_string(), "EMISSIONS_BLOCK_REASON_BALANCE_INSUFFICIENT" );
   BOOST_REQUIRE_EQUAL( row["attempted_emission"].as<int64_t>(), pending );
   BOOST_REQUIRE_EQUAL( row["treasury_remaining"].as<int64_t>(), 0 );
   BOOST_REQUIRE_EQUAL( row["sysio_balance"].as<int64_t>(), pending / 2 );
   // The boundary accrued its zero share; only the payout waits.
   BOOST_REQUIRE_EQUAL( get_t5_state()["last_epoch_index"].as<uint32_t>(), boundary );
   BOOST_REQUIRE_EQUAL( get_t5_state()["pending_emission_amount"].as<int64_t>(), pending );

   transfer_wire(DRAIN, config::system_account_name, drained);
   advance_one();
   BOOST_REQUIRE( get_blocklog_row(boundary).is_null() );
   BOOST_REQUIRE_EQUAL( get_epoch_log(boundary + 1)["total_emission"].as<int64_t>(), pending );
   const auto after = get_t5_state();
   BOOST_REQUIRE_EQUAL( after["pending_emission_amount"].as<int64_t>(), 0 );
   BOOST_REQUIRE_EQUAL( after["total_distributed"].as<int64_t>(), budget );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Emission and producer pay sized on the length of the economic epoch each tick closes
// ---------------------------------------------------------------------------

/// Three producers making every block on an economic clock whose duration changes, for tests that check each tick
/// accrues the share and the block slots of exactly the epoch it closes, so the emission per second holds across a
/// change, and each payout spreads the active slice over the slots of exactly the interval whose blocks it pays.
class producer_period_pay_tester : public sysio_emissions_tester {
public:
   /// The producers on the schedule.
   const vector<account_name> producers{ "producera"_n, "producerb"_n, "producerc"_n };

   /// A long economic epoch: ten of the fixture's.
   static constexpr uint32_t long_epoch_secs = 10 * T_EPOCH_SECS;

   /// The boundary the open pay period's work started at: the boundary of the economic epoch whose tick paid last.
   fc::time_point period_start;

   /// Block slots of the open pay period that no block filled.
   uint32_t missed_slots = 0;

   /// The shares and the block slots the open pay period has accrued.
   int64_t  period_emission = 0;
   uint64_t period_slots    = 0;

   /// Put the producers on the schedule and T5 at pay cadence `cadence`, then tick until two periods have paid, so the
   /// open period's work starts at a boundary with the crank on the grid, past the initial emission.
   void start_paying( uint16_t cadence ) {
      create_t5_holding_accounts();
      BOOST_REQUIRE_EQUAL( success(), setemitcfg_with_cadence(config::system_account_name, cadence) );
      setup_producers(static_cast<uint32_t>(producers.size()));
      wait_for_producer_schedule();
      BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      while (get_t5_state()["epoch_count"].as<uint64_t>() < 2) {
         cross_economic_boundaries(1);
         BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      }
      period_start = economic_epoch_start();
   }

   /// The boundary the current economic epoch opened at.
   fc::time_point economic_epoch_start() {
      const auto data = get_row_by_account(EPOCH, EPOCH, "economystate"_n, "economystate"_n);
      BOOST_REQUIRE( !data.empty() );
      return epoch_abi_ser.binary_to_variant("economic_state", data, fixture_abi_yield_function())
         ["current_epoch_start"].as<fc::time_point>();
   }

   /// Leave the next `count` block slots empty.
   void miss_slots( uint32_t count ) {
      produce_block();
      produce_block(fc::microseconds(config::block_interval_us * (count + 1)));
      missed_slots += count;
   }

   /// Every producer's blocks counted toward the open pay period.
   std::map<account_name, uint32_t> counted_blocks() {
      std::map<account_name, uint32_t> blocks;
      for (const account_name& p : producers) blocks[p] = unpaid_blocks_of(p);
      return blocks;
   }

   /// Tick the next economic epoch and require it to pay, or not. The tick must accrue the curve share of the epoch it
   /// closes, as viewepoch estimated it: the last positive share rescaled from the length it accrued over to the closed
   /// epoch's, then decayed over it, so per second the share moves only by the decay whatever duration is set. It must
   /// add the closed epoch's block slots, and a payout must pay the shares its period accrued. Returns the closed
   /// epoch's length.
   uint32_t tick_accrues( bool pays ) {
      const fc::variant    before       = get_t5_state();
      const fc::time_point opened       = economic_epoch_start();
      const uint32_t       closing_secs = static_cast<uint32_t>((next_economic_boundary() - opened).to_seconds());
      const int64_t        last         = before["last_epoch_emission"].as<int64_t>();
      const uint32_t       last_secs    = before["last_epoch_duration_sec"].as<uint32_t>();
      const int64_t        share        = test_next_share(last, last_secs, closing_secs);
      BOOST_REQUIRE_EQUAL( share, viewepoch().next_emission_est );

      const uint64_t payouts = before["epoch_count"].as<uint64_t>();
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      const fc::variant after = get_t5_state();
      BOOST_REQUIRE_EQUAL( payouts + (pays ? 1u : 0u), after["epoch_count"].as<uint64_t>() );
      BOOST_REQUIRE( economic_epoch_start() - opened == fc::seconds(closing_secs) );
      BOOST_REQUIRE_EQUAL( share, after["last_epoch_emission"].as<int64_t>() );
      BOOST_REQUIRE_EQUAL( closing_secs, after["last_epoch_duration_sec"].as<uint32_t>() );

      // Per second the share is the last one's decayed: never above it, and short of it by far less than a thousandth.
      const __int128 per_second_now  = static_cast<__int128>(share) * last_secs;
      const __int128 per_second_last = static_cast<__int128>(last) * closing_secs;
      BOOST_REQUIRE( per_second_now <= per_second_last );
      BOOST_REQUIRE( per_second_now * 1000 >= per_second_last * 999 );

      period_emission += share;
      period_slots    += test_nominal_slots(closing_secs);
      if (pays) {
         BOOST_REQUIRE_EQUAL( period_emission, get_epoch_log(economic_epoch_index())["total_emission"].as<int64_t>() );
         BOOST_REQUIRE_EQUAL( 0u, pending_nominal_slots() );
         period_emission = 0;
         period_slots    = 0;
      } else {
         BOOST_REQUIRE_EQUAL( period_emission, after["pending_emission_amount"].as<int64_t>() );
         BOOST_REQUIRE_EQUAL( period_slots, pending_nominal_slots() );
      }
      return closing_secs;
   }

   /// tick_accrues, and require a payout to credit each producer its counted blocks at the active slice over the slots
   /// of [period_start, the paying boundary), every one of which but the missed slots holds a counted block.
   void tick( bool pays ) {
      const std::map<account_name, uint32_t> blocks = counted_blocks();
      std::map<account_name, int64_t> owed;
      uint64_t produced = 0;
      for (const account_name& p : producers) {
         owed[p]   = pay_claimable(p);
         produced += blocks.at(p);
      }
      tick_accrues(pays);
      if (!pays) return;

      const fc::time_point boundary = economic_epoch_start();
      const uint64_t slots = static_cast<uint64_t>((boundary - period_start).count() / config::block_interval_us);
      BOOST_REQUIRE_EQUAL( slots - missed_slots, produced );
      const int64_t active_pool =
         test_active_pool(get_epoch_log(economic_epoch_index())["compute_amount"].as<int64_t>());
      for (const account_name& p : producers) {
         BOOST_REQUIRE_EQUAL( test_block_pay(active_pool, blocks.at(p), slots), pay_claimable(p) - owed.at(p) );
      }
      period_start = boundary;
      missed_slots = 0;
   }

   /// Cross the next economic boundary, then tick it (see tick).
   void cross_and_tick( bool pays ) {
      cross_economic_boundaries(1);
      tick(pays);
   }
};

BOOST_FIXTURE_TEST_CASE( full_production_and_emission_per_second_hold_across_duration_changes,
                         producer_period_pay_tester ) try {
   // Each tick accrues the share and the slots of the epoch it closes, and each payout spreads the active slice over
   // the slots between its boundaries, so producers filling every slot draw all of it and the emission per second
   // holds, whatever duration is set when the tick runs. A longer duration keeps the next boundary where it was, so
   // the tick at that boundary still closes a short epoch; a shorter one leaves a long epoch to close, where an empty
   // slot's share stays in the treasury.
   start_paying(1);
   cross_and_tick(true);
   set_economic_duration(long_epoch_secs);
   cross_and_tick(true);   // the short epoch the change found open
   cross_and_tick(true);   // a long epoch
   set_economic_duration(T_EPOCH_SECS);
   miss_slots(1);
   cross_and_tick(true);   // the long epoch the change found open
   cross_and_tick(true);
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( full_production_and_emission_per_second_hold_across_duration_changes_at_a_pay_cadence_of_two,
                         producer_period_pay_tester ) try {
   // As above with two economic epochs to a pay period, the duration changing between a period's two ticks.
   start_paying(2);
   cross_and_tick(false);
   cross_and_tick(true);
   cross_and_tick(false);
   set_economic_duration(long_epoch_secs);
   cross_and_tick(true);    // its second epoch is the short one the change found open
   cross_and_tick(false);
   cross_and_tick(true);    // two long epochs
   cross_and_tick(false);
   set_economic_duration(T_EPOCH_SECS);
   miss_slots(1);
   cross_and_tick(true);    // its second epoch is the long one the change found open
   cross_and_tick(false);
   cross_and_tick(true);
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( a_catch_up_after_a_duration_change_accrues_each_epoch_at_its_own_length,
                         producer_period_pay_tester ) try {
   // The duration rises, then three boundaries pass with no tick: the short epoch the change found open, then two long
   // ones. Each catch-up tick accrues the share and the slots of the epoch it closes, exactly as on time; the pay tick
   // run while a later boundary has passed defers, and the tick that reaches the grid pays all three epochs at once.
   // A block between the ticks keeps their viewepoch reads from being duplicate transactions.
   start_paying(2);
   set_economic_duration(long_epoch_secs);
   cross_economic_boundaries(3);
   BOOST_REQUIRE_EQUAL( T_EPOCH_SECS, tick_accrues(false) );
   produce_block();
   BOOST_REQUIRE_EQUAL( long_epoch_secs, tick_accrues(false) );
   produce_block();
   BOOST_REQUIRE_EQUAL( long_epoch_secs, tick_accrues(true) );
   BOOST_REQUIRE( !economic_epoch_due() );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( the_first_tick_accrues_one_epoch_of_the_duration_in_force, sysio_emissions_tester ) try {
   // The first tick has no earlier boundary: it closes one epoch of the duration configured when it runs, for both the
   // share and the slots, even after initt5 seeded the decay base at another duration. The grid starts one and a half
   // epochs in the past, so that tick does not reach it and, at cadence 3, accrues without paying.
   constexpr uint32_t long_secs = 10 * T_EPOCH_SECS;
   create_t5_holding_accounts();
   BOOST_REQUIRE_EQUAL( success(), setemitcfg_with_cadence(config::system_account_name, 3) );
   BOOST_REQUIRE_EQUAL( success(), initt5(config::system_account_name) );
   BOOST_REQUIRE_EQUAL( T_EPOCH_SECS, get_t5_state()["last_epoch_duration_sec"].as<uint32_t>() );
   BOOST_REQUIRE_EQUAL( success(), seteconomy(long_secs, tpsec(head_secs() - long_secs - long_secs / 2)) );

   const int64_t share = test_scale_annual_to_epoch(ANNUAL_INITIAL_EMISSION, long_secs);
   BOOST_REQUIRE_EQUAL( share, viewepoch().next_emission_est );
   BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
   const auto state = get_t5_state();
   BOOST_REQUIRE_EQUAL( 0u, state["epoch_count"].as<uint64_t>() );
   BOOST_REQUIRE_EQUAL( share, state["pending_emission_amount"].as<int64_t>() );
   BOOST_REQUIRE_EQUAL( share, state["last_epoch_emission"].as<int64_t>() );
   BOOST_REQUIRE_EQUAL( long_secs, state["last_epoch_duration_sec"].as<uint32_t>() );
   BOOST_REQUIRE_EQUAL( test_nominal_slots(long_secs), pending_nominal_slots() );
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END() // t5_emissions_tests

// ===========================================================================
// Producer scheduling eligibility
//
// update_ranked_producers must schedule only producers that are ACTIVE
// OPERATOR_TYPE_PRODUCER operators in sysio.opreg, backfill vacated active slots
// from standbys, and never shrink the schedule (with its lock-step finalizer
// policy) below the BFT safety floor (min_schedule_size). The gate treats every
// non-ACTIVE status identically (UNKNOWN from a collateral withdrawal, SLASHED,
// TERMINATED all fail is_op_active), so slash / terminate exercise the same
// decision the withdrawal path reaches once flushwtdw flips status to UNKNOWN
// (that transition itself is covered by the opreg / epoch suites).
//
// Scheduling is asserted through the last-proposed finalizer policy, which
// update_ranked_producers writes in the same loop as the producer schedule, so
// its key_ids are exactly the scheduled producers -- and reading it does not
// depend on the (unsignable, test-key) policy ever activating.
// ===========================================================================

struct producer_eligibility_tester : public sysio_emissions_tester {

   /// producera, producerb, ... for the first `count` indices.
   std::vector<account_name> producer_names(uint32_t count) {
      std::vector<account_name> names;
      names.reserve(count);
      for (uint32_t i = 0; i < count; ++i) names.push_back(producer_name_at(i));
      return names;
   }

   /// Create producer accounts. Producer and finalizer rows are billed to sysio.system, so these
   /// accounts deliberately receive no extra RAM allocation.
   void create_producer_accounts(const std::vector<account_name>& names) {
      create_accounts(names, false, false, false, true);
      produce_blocks(1);
   }

   /// Registers `count` producers, each an ACTIVE bootstrapped PRODUCER operator
   /// with an active finalizer key.
   ///
   /// Rank is POSITION in the score-ordered "prodrank" index, not a stored ordinal, so nothing
   /// assigns it here. Every producer registered by this fixture is bootstrapped, so they all land
   /// in the bootstrapped tier with an identical composite until they accrue an hour of seniority --
   /// and equal composites order by registration. They register in `producer_name_at` order, which
   /// is ascending names, so positions 1..count follow the index order the caller expects.
   /// The producer/finalizer rows are populated but no schedule is published
   /// until the caller triggers update_ranked_producers via trigger_reschedule().
   std::vector<account_name> setup_ranked_producers(uint32_t count) {
      auto names = producer_names(count);
      create_producer_accounts(names);
      for (auto& p : names) {
         BOOST_REQUIRE_EQUAL(success(), register_operator(p, OperatorType::OPERATOR_TYPE_PRODUCER, true));
      }
      for (auto& p : names) {
         BOOST_REQUIRE_EQUAL(success(), push_system_action(p, "regproducer"_n, mvo()
            ("producer", p)("producer_key", get_public_key(p, "active"))("url", "")("location", 0)));
      }
      register_finalizer_keys(names, count);
      produce_blocks(1);
      return names;
   }

   /// Fire onblock's update_ranked_producers rebuild (throttled to once per 120
   /// slots). Advance 130 blocks (~65s) so the threshold is crossed gradually --
   /// a single large time jump would expire subsequently pushed transactions.
   void trigger_reschedule() {
      produce_blocks(130);
   }

   /// True iff `producer`'s active finalizer key appears in the finalizer policy
   /// that update_ranked_producers last proposed -- i.e. the producer is scheduled.
   /// Finalizer key_ids are zero-based, so row presence (not a non-zero id) is the
   /// "producer has an active key" test.
   bool is_scheduled(account_name producer) {
      auto data = get_row_by_account(config::system_account_name, config::system_account_name,
                                     "finalizers"_n, producer);
      if (data.empty()) return false;
      auto v = sysio_abi_ser.binary_to_variant("finalizer_info", data,
         fixture_abi_yield_function());
      auto ids = sysio_test::get_last_prop_fin_ids(*this, sysio_abi_ser);
      return ids.count(v["active_key_id"].as_uint64()) > 0;
   }
};

BOOST_AUTO_TEST_SUITE(sysio_producer_eligibility_tests)

// Baseline: collateralized, finalizer-keyed producers are all scheduled.
BOOST_FIXTURE_TEST_CASE( active_producers_scheduled, producer_eligibility_tester ) try {
   auto names = setup_ranked_producers(5);
   trigger_reschedule();

   for (const auto& p : names) {
      BOOST_REQUIRE_MESSAGE(is_scheduled(p), "expected " << p.to_string() << " scheduled");
   }
} FC_LOG_AND_RETHROW()

// A slashed producer (status SLASHED) is dropped from the schedule; the others
// remain (4 eligible >= min_schedule_size).
// The rank walk runs inside onblock, so a schedule it cannot publish stops every future schedule
// update rather than just this one: update_ranked_producers writes last_producer_schedule_update
// before proposing, and a throw rolls that write back with the rest of the transaction. A producer
// holding a key nothing can sign with is the case that used to do it -- regproducer accepts the
// key, the walk proposes it, and set_proposed_producers rejected the whole schedule.
BOOST_FIXTURE_TEST_CASE( unsignable_producer_key_does_not_stall_rebuild, producer_eligibility_tester ) try {
   auto names = setup_ranked_producers(5);
   trigger_reschedule();
   for (const auto& p : names) {
      BOOST_REQUIRE_MESSAGE(is_scheduled(p), "expected " << p.to_string() << " scheduled");
   }

   // One producer re-registers with a key no signature can ever yield: a well-formed compressed
   // R1 point prefix over an x coordinate above the field prime. Registration admits it -- it is
   // an R1 key and it is not all zero, which is as far as the contract can check without curve
   // arithmetic -- so this is the case the contract guard cannot close.
   fc::crypto::r1::public_key_data undecodable{};
   undecodable[0] = 0x02;
   std::fill(undecodable.begin() + 1, undecodable.end(), '\xff');
   const fc::crypto::public_key unsignable_key{
      fc::crypto::public_key::storage_type{std::in_place_index<1>,
                                           fc::crypto::r1::public_key_shim{undecodable}}};

   const auto bad = names.back();
   BOOST_REQUIRE_EQUAL(success(), push_system_action(bad, "regproducer"_n, mvo()
      ("producer", bad)("producer_key", unsignable_key)("url", "")("location", 0)));

   // A block carries a proposer policy diff only when set_proposed_producers accepted the
   // schedule, so that diff is the rebuild succeeding. Advance one block at a time and stop as
   // soon as it appears: continuing past it would activate a policy this producer cannot sign
   // for, and the harness signs every block itself.
   bool proposed = false;
   size_t blocks = 0;
   for (; blocks < 200 && !proposed; ++blocks) {
      proposed = produce_block()->new_proposer_policy_diff.has_value();
   }
   BOOST_REQUIRE_MESSAGE(proposed,
                         "the rank walk never published a schedule with an unsignable key registered");
   BOOST_TEST_MESSAGE("proposal landed after " << blocks << " blocks");

   // One landing is proof enough: the stall was per block and permanent, so the row could not have
   // moved at all unless onblock completed. Recovery beyond this point is not observable here --
   // the harness holds no private half for an unsignable key and cannot sign that producer's slot
   // once the policy activates, which is the intended consequence of admitting the key rather than
   // a chain failure.
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( slashed_producer_removed, producer_eligibility_tester ) try {
   auto names = setup_ranked_producers(5);
   trigger_reschedule();
   BOOST_REQUIRE( is_scheduled(names[4]) );

   BOOST_REQUIRE_EQUAL( success(), slash_operator(names[4]) );
   trigger_reschedule();

   BOOST_REQUIRE( !is_scheduled(names[4]) );
   BOOST_REQUIRE(  is_scheduled(names[0]) );
   BOOST_REQUIRE(  is_scheduled(names[3]) );
} FC_LOG_AND_RETHROW()

// A terminated producer (status TERMINATED) is dropped from the schedule.
BOOST_FIXTURE_TEST_CASE( terminated_producer_removed, producer_eligibility_tester ) try {
   auto names = setup_ranked_producers(5);
   trigger_reschedule();
   BOOST_REQUIRE( is_scheduled(names[2]) );

   BOOST_REQUIRE_EQUAL( success(), terminate_operator(names[2]) );
   trigger_reschedule();

   BOOST_REQUIRE( !is_scheduled(names[2]) );
   BOOST_REQUIRE(  is_scheduled(names[0]) );
} FC_LOG_AND_RETHROW()

// Parking a producer row makes the next regproducer a reactivation, so even a bootstrapped
// operator must still have ACTIVE standing. Bootstrap bypasses collateral, never status.
BOOST_FIXTURE_TEST_CASE( parked_producer_cannot_reactivate_after_slash_or_termination,
                         producer_eligibility_tester ) try {
   auto names = setup_ranked_producers(2);
   for (const auto& producer : names) {
      BOOST_REQUIRE_EQUAL(success(), push_system_action(
         producer, "unregprod"_n, mvo()("producer", producer)));
   }

   BOOST_REQUIRE_EQUAL(success(), slash_operator(names[0]));
   BOOST_REQUIRE_EQUAL(success(), terminate_operator(names[1]));
   for (const auto& producer : names) {
      BOOST_REQUIRE_EQUAL(
         wasm_assert_msg("producer operator is not eligible for admission"),
         push_system_action(producer, "regproducer"_n, mvo()
            ("producer", producer)
            ("producer_key", get_public_key(producer, "active"))
            ("url", "")
            ("location", 0)));
      BOOST_REQUIRE(!get_producer_info(producer)["is_active"].as<bool>());
   }
} FC_LOG_AND_RETHROW()

// An account without an ACTIVE producer operator cannot create the persistent producer row. Once
// opreg admits it, registration succeeds and ordinary schedule eligibility takes over.
BOOST_FIXTURE_TEST_CASE( noncollateralized_account_cannot_register_then_can_join, producer_eligibility_tester ) try {
   auto names = producer_names(5);
   create_producer_accounts(names);
   for (uint32_t i = 0; i < 4; ++i) {
      BOOST_REQUIRE_EQUAL( success(), register_operator(names[i], OperatorType::OPERATOR_TYPE_PRODUCER, true) );
      BOOST_REQUIRE_EQUAL( success(), push_system_action(names[i], "regproducer"_n, mvo()
         ("producer", names[i])("producer_key", get_public_key(names[i], "active"))("url", "")("location", 0)) );
   }
   BOOST_REQUIRE_EQUAL(
      wasm_assert_msg("producer operator is not eligible for admission"),
      push_system_action(names[4], "regproducer"_n, mvo()
         ("producer", names[4])("producer_key", get_public_key(names[4], "active"))("url", "")("location", 0)) );
   BOOST_REQUIRE(get_producer_info(names[4]).is_null());

   // Configure every key the node will need before it starts voting. The tester's
   // `my_finalizers_t::set_keys` helper does not reset `inactive_safety_info_written_pos` and
   // `inactive_crc32` when re-keying, so replacing its key set after the safety file is written
   // trips the tester's bad-magic guard. The fifth private key is harmless until its public key
   // is registered and enters the proposed policy.
   for (uint32_t i = 0; i < 4; ++i) {
      auto [privkey, pubkey, pop, sig_provider] = sysio::testing::get_bls_key(names[i]);
      BOOST_REQUIRE_EQUAL(success(),
         register_finalizer_key(names[i], pubkey.to_string(), pop.to_string()));
   }
   set_node_finalizers(names);
   produce_blocks(1);
   trigger_reschedule();

   BOOST_REQUIRE(  is_scheduled(names[0]) );
   BOOST_REQUIRE( !is_scheduled(names[4]) );

   BOOST_REQUIRE_EQUAL( success(), register_operator(names[4], OperatorType::OPERATOR_TYPE_PRODUCER, true) );
   BOOST_REQUIRE_EQUAL( success(), push_system_action(names[4], "regproducer"_n, mvo()
      ("producer", names[4])("producer_key", get_public_key(names[4], "active"))("url", "")("location", 0)) );
   {
      auto [privkey, pubkey, pop, sig_provider] = sysio::testing::get_bls_key(names[4]);
      BOOST_REQUIRE_EQUAL(success(),
         register_finalizer_key(names[4], pubkey.to_string(), pop.to_string()));
   }
   trigger_reschedule();

   BOOST_REQUIRE( is_scheduled(names[4]) );
} FC_LOG_AND_RETHROW()

// ACTIVE is role-specific at admission: collateral for another operator role cannot allocate a
// producer row.
BOOST_FIXTURE_TEST_CASE( active_batch_operator_cannot_register_as_producer,
                         producer_eligibility_tester ) try {
   const auto producer = producer_names(1).front();
   create_producer_accounts({producer});
   BOOST_REQUIRE_EQUAL(
      success(), register_operator(producer, OperatorType::OPERATOR_TYPE_BATCH, true));
   BOOST_REQUIRE_EQUAL(
      wasm_assert_msg("producer operator is not eligible for admission"),
      push_system_action(producer, "regproducer"_n, mvo()
         ("producer", producer)
         ("producer_key", get_public_key(producer, "active"))
         ("url", "")
         ("location", 0)));
   BOOST_REQUIRE(get_producer_info(producer).is_null());
} FC_LOG_AND_RETHROW()

// When an active-rank producer becomes ineligible and a standby is available,
// the standby backfills the vacated slot (schedule stays full).
BOOST_FIXTURE_TEST_CASE( standby_backfills_ineligible_active, producer_eligibility_tester ) try {
   // emitcfg must exist for standby_end_rank (else backfill is disabled and the
   // schedule caps at max_producers with no standbys considered).
   BOOST_REQUIRE_EQUAL( success(), setemitcfg_defaults( config::system_account_name ) );
   produce_blocks(1);

   // 21 active-rank (1..21) + one standby at rank 22.
   auto names = setup_ranked_producers(22);
   trigger_reschedule();

   BOOST_REQUIRE(  is_scheduled(names[0])  );   // rank 1 active
   BOOST_REQUIRE( !is_scheduled(names[21]) );   // rank 22 standby: not scheduled while actives are full

   BOOST_REQUIRE_EQUAL( success(), slash_operator(names[0]) );
   trigger_reschedule();

   BOOST_REQUIRE( !is_scheduled(names[0])  );   // slashed active removed
   BOOST_REQUIRE(  is_scheduled(names[21]) );   // standby backfilled into the schedule
} FC_LOG_AND_RETHROW()

// The schedule (and its lock-step finalizer policy) never shrinks below the BFT
// safety floor: with min_schedule_size producers and no standbys, making one
// ineligible leaves fewer than the floor eligible, so the last good schedule is
// retained rather than published smaller -- the ineligible producer stays.
BOOST_FIXTURE_TEST_CASE( schedule_not_shrunk_below_floor, producer_eligibility_tester ) try {
   auto names = setup_ranked_producers(4);      // min_schedule_size == 4
   trigger_reschedule();
   for (const auto& p : names) BOOST_REQUIRE( is_scheduled(p) );

   BOOST_REQUIRE_EQUAL( success(), slash_operator(names[3]) );
   trigger_reschedule();

   // Only 3 eligible (< floor). update_ranked_producers returns early, so the
   // last good 4-member schedule -- including the slashed producer -- is kept.
   BOOST_REQUIRE( is_scheduled(names[3]) );
   BOOST_REQUIRE( is_scheduled(names[0]) );
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END() // sysio_producer_eligibility_tests

// ===========================================================================
// Producer SCORE, tiers and demotion (sysio_producer_score_tests)
//
// The suite above asserts WHO is schedulable. This one asserts the ORDER they
// are schedulable in, and the demotion model that can take a producer out of
// the schedule with no governance action at all.
//
// Nothing here reads a `rank` field, because none exists: rank is POSITION in
// the "prodrank" index among schedulable producers. What IS stored is
// `rank_score`, the packed key that index sorts on --
// `tier << 62 | (composite_max - composite) << 22 | registration order`, the
// composite in seconds of seniority-equivalent. Three consequences drive every
// assertion below: a HIGHER composite is a NUMERICALLY LOWER key, equal
// composites order by registration, and a higher tier outweighs any composite
// whatsoever.
//
// A collateral-backed producer needs an opreg `opconfig` row to exist at all --
// with none, `req_prod_collat` reads empty and `meets_role_min` refuses every
// non-bootstrapped operator by design (SEC-22). That is why the eligibility
// fixture above registers everything bootstrapped, and why this fixture's
// collateral helpers install a config first.
// ===========================================================================

struct producer_score_tester : public producer_eligibility_tester {

   /// Packed-key tier values, mirroring `producer_tier` in producer_rank.hpp.
   static constexpr uint64_t tier_healthy      = 0;
   static constexpr uint64_t tier_bootstrapped = 1;
   static constexpr uint64_t tier_demoted      = 2;

   /// Slots one producer holds before the round-robin rotates (config::producer_repetitions).
   static constexpr uint32_t slots_per_producer = 12;

   /// Milliseconds in a second, for converting block slots to the seconds seniority counts in.
   static constexpr uint64_t milliseconds_per_second = 1'000;

   /// Seconds one producer's round lasts.
   static constexpr uint64_t round_sec = slots_per_producer * config::block_interval_ms / milliseconds_per_second;

   /// The composite's collateral unit at exactly the minimum bond (1x).
   static constexpr uint64_t one_x = sysiosystem::producer_rank::collateral_multiple_scale;

   /// The default seniority base every producer's time term carries.
   static constexpr uint64_t default_base_sec = sysiosystem::producer_rank::default_seniority_base_sec;

   /// Chain/token pair the collateral helpers use. Any pair works -- opreg stores slug names
   /// opaquely -- so these name a plausible outpost rather than carrying meaning.
   static constexpr std::string_view collateral_chain = "WIRE";
   static constexpr std::string_view collateral_token = "WIRE";

   /// A second pair, for the "minimum across pairs" case.
   static constexpr std::string_view second_chain = "WIRE";
   static constexpr std::string_view second_token = "NTA";

   /// The minimum bond every collateral test measures its ratios against.
   static constexpr uint64_t base_min_bond = 1'000'000;

   /// The tier packed into a `rank_score`, mirroring `producer_rank::tier_of`.
   static uint64_t tier_of(uint64_t rank_score) { return rank_score >> sysiosystem::producer_rank::tier_shift; }

   /// The composite score packed into a `rank_score`, in seconds, undoing the inversion.
   static uint64_t composite_of(uint64_t rank_score) {
      using namespace sysiosystem::producer_rank;
      return composite_max - ((rank_score >> registration_bits) & composite_max);
   }

   /// The key `producer_rank::pack` builds, for asserting a stored `rank_score` exactly.
   static uint64_t expected_key(uint64_t tier, uint64_t composite, uint64_t registration_seq) {
      using namespace sysiosystem::producer_rank;
      const uint64_t order = registration_seq == 0 ? registration_max : std::min(registration_seq, registration_max);
      return tier << tier_shift | (composite_max - std::min(composite, composite_max)) << registration_bits | order;
   }

   /// The composite `producer_rank::weighted_composite` builds: `multiple` hundredths of the minimum
   /// bond times `time_sec` in whole hours, saturated.
   static uint64_t expected_composite(uint64_t multiple, uint64_t time_sec) {
      using namespace sysiosystem::producer_rank;
      const unsigned __int128 product = static_cast<unsigned __int128>(multiple) * (time_sec / seniority_quantum_sec);
      return product > composite_max ? composite_max : static_cast<uint64_t>(product);
   }

   /// `service_sec` floored to whole hours, mirroring `producer_rank::seniority_credit`.
   static uint64_t seniority_credit(uint64_t service_sec) {
      using sysiosystem::producer_rank::seniority_quantum_sec;
      return service_sec / seniority_quantum_sec * seniority_quantum_sec;
   }

   /// One `(chain, token, min_bond)` entry for opreg's `req_*_collat` vectors. The
   /// `config_timestamp_ms` supplied here is ignored -- `setconfig` overwrites it with on-chain
   /// time so consumers never trust the caller's clock.
   static fc::variant min_bond_mvo(std::string_view chain, std::string_view token, uint64_t min_bond) {
      return fc::variant(mvo()
         ("chain_code",          chain)
         ("token_code",          token)
         ("min_bond",            min_bond)
         ("config_timestamp_ms", uint64_t{0}));
   }

   /// Install an opreg configuration carrying `req_prod_collat`.
   ///
   /// @param req_prod_collat producer collateral requirement, built from `min_bond_mvo`.
   /// @return the action result.
   action_result set_producer_collateral(const fc::variants& req_prod_collat,
                                         uint64_t prune_delay_ms = 600'000) {
      return push_opreg_action(OPREG, "setconfig"_n, mvo()
         ("terminate_prune_delay_ms",         prune_delay_ms)
         ("terminate_max_consecutive_misses", uint32_t{5})
         ("terminate_max_pct_misses_24h",     uint32_t{5})
         ("terminate_min_pct_samples",        uint32_t{20})
         ("terminate_window_ms",              uint64_t{24ULL * 60 * 60 * 1000})
         ("req_prod_collat",                  req_prod_collat)
         ("req_batchop_collat",               fc::variants{})
         ("req_uw_collat",                    fc::variants{}));
   }

   /// The single-pair requirement most tests use.
   action_result set_single_pair_collateral(uint64_t min_bond = base_min_bond) {
      return set_producer_collateral(fc::variants{
         min_bond_mvo(collateral_chain, collateral_token, min_bond)});
   }

   action_result prune_operators() {
      return push_opreg_action(OPREG, "prune"_n, mvo());
   }

   /// Credit an outpost-side collateral row the way `sysio.msgch` does when it dispatches an
   /// inbound DEPOSIT_REQUEST. Signing as sysio.opreg satisfies `depositinle`'s
   /// `require_auth(get_self())`.
   ///
   /// This is the seam the score hangs off: a credit runs `reevaluate_eligibility`, which
   /// dispatches `processprod` for producers on EVERY balance change, whose notification
   /// sysio.system turns into a rescore.
   bool native_shadow_ready = false;

   void setup_score_shadow() {
      if (native_shadow_ready) return;
      const auto chains = "sysio.chains"_n;
      const auto tokens = "sysio.tokens"_n;
      const auto synd = "sysio.synd"_n;
      const auto liq = "sysio.liq"_n;
      for (auto account : {chains, tokens, synd}) {
         if (!control->db().find<account_object, by_name>(account)) {
            create_accounts({account}, false, false, false, true);
            produce_blocks(1);
         }
         if (account != synd && get_roa_policy(account, "nodedaddy"_n).is_null()) {
            const auto trace = addpolicy_ram_only("nodedaddy"_n, account, asset::from_string("100.0000 SYS"));
            BOOST_REQUIRE(trace && !trace->except);
            produce_blocks(1);
         }
      }
      set_code(chains, contracts::chains_wasm());
      set_abi(chains, contracts::chains_abi().data());
      set_privileged(chains);
      set_code(tokens, contracts::tokens_wasm());
      set_abi(tokens, contracts::tokens_abi().data());
      set_privileged(tokens);
      deploy_liq_for_signing();
      const std::vector<char> address(20, '\x31');
      base_tester::push_action(chains, "regchain"_n, chains,
         mvo()("kind", ChainKind::CHAIN_KIND_EVM)("code", "EC1")("external_chain_id", 1)
         ("name", "External Chain 1")("description", "")
         ("outpost", sysio_system::test_support::no_outpost_mvo()));
      base_tester::push_action(tokens, "regtoken"_n, tokens,
         mvo()("kind", TokenKind::TOKEN_KIND_LIQ)("code", "NTA")("symbol_name", "NTA")
         ("description", "Native Token 1")("precision", 9)
         ("address", mvo()("kind", ChainKind::CHAIN_KIND_EVM)("address", address)));
      base_tester::push_action(tokens, "regctok"_n, tokens,
         mvo()("chain_code", "EC1")("token_code", "NTA")("contract_addr", address)("is_native", false));
      base_tester::push_action(liq, "create"_n, liq,
         mvo()("sym", "9,NTA")("chain_code", "EC1")("token_code", "NTA"));
      native_shadow_ready = true;
   }

   /// Fund and bond real depot-native collateral, driving the production rescore notification.
   action_result credit_collateral(account_name account, uint64_t amount,
                                   std::string_view chain = collateral_chain,
                                   std::string_view token = collateral_token) {
      BOOST_REQUIRE_EQUAL(chain, "WIRE");
      if (token == "WIRE") {
         BOOST_REQUIRE_EQUAL(success(), push_token_action(config::system_account_name, "transfer"_n,
            mvo()("from", "sysio")("to", account)
            ("quantity", asset(static_cast<int64_t>(amount), WIRE_SYMBOL))("memo", "bond funding")));
      } else {
         BOOST_REQUIRE_EQUAL(token, "NTA");
         setup_score_shadow();
         base_tester::push_action("sysio.liq"_n, "mint"_n, "sysio.synd"_n,
            mvo()("to", account)("token_code", token)("amount", amount));
      }
      return deposit_collateral(account, amount, token);
   }

   /// Bond `amount` of `token` the account already holds.
   action_result deposit_collateral(account_name account, uint64_t amount,
                                    std::string_view token = collateral_token) {
      return push_opreg_action(account, opreg_action::deposit, mvo()
         (opreg_field::account, account)(opreg_field::token_code, token)(opreg_field::amount, amount));
   }

   /// Push `setscorecfg`. Defaults mirror the contract's own so a test names only the field it
   /// is exercising.
   action_result set_score_config(uint32_t snapshot_weight = sysiosystem::producer_rank::default_snapshot_weight_sec,
                                  uint32_t max_consecutive_missed_rounds = 3,
                                  uint32_t snapshot_target_attestations  = 1,
                                  uint32_t min_blocks_per_round = 6,
                                  uint32_t miss_penalty_sec = sysiosystem::producer_rank::default_miss_penalty_sec,
                                  uint32_t seniority_base_sec = sysiosystem::producer_rank::default_seniority_base_sec,
                                  uint32_t reserved_weight  = 0) {
      return push_system_action(config::system_account_name, "setscorecfg"_n, mvo()
         ("weights", mvo()
            ("snapshot_weight",               snapshot_weight)
            ("relay_weight",                  reserved_weight)
            ("api_weight",                    reserved_weight)
            ("benchmark_weight",              reserved_weight)
            ("max_consecutive_missed_rounds", max_consecutive_missed_rounds)
            ("snapshot_target_attestations",  snapshot_target_attestations)
            ("min_blocks_per_round",          min_blocks_per_round)
            ("miss_penalty_sec",              miss_penalty_sec)
            ("seniority_base_sec",            seniority_base_sec)));
   }

   /// Push `setscorecfg` with the default fields and the given miss penalty.
   action_result set_miss_penalty(uint32_t miss_penalty_sec) {
      return set_score_config(sysiosystem::producer_rank::default_snapshot_weight_sec, 3, 1, 6, miss_penalty_sec);
   }

   /// Push `setscorecfg` with the default thresholds and the given time-term values.
   action_result set_time_terms(uint32_t snapshot_weight, uint32_t miss_penalty_sec, uint32_t seniority_base_sec) {
      return set_score_config(snapshot_weight, 3, 1, 6, miss_penalty_sec, seniority_base_sec);
   }

   /// The packed sort key stored on a producer.
   uint64_t rank_score_of(account_name producer) {
      auto info = get_producer_info(producer);
      BOOST_REQUIRE_MESSAGE(!info.is_null(), "no producers row for " << producer.to_string());
      return info["rank_score"].as<uint64_t>();
   }

   uint32_t missed_rounds_of(account_name producer) {
      auto info = get_producer_info(producer);
      BOOST_REQUIRE_MESSAGE(!info.is_null(), "no producers row for " << producer.to_string());
      return info["consecutive_missed_rounds"].as<uint32_t>();
   }

   bool demoted(account_name producer) {
      auto info = get_producer_info(producer);
      BOOST_REQUIRE_MESSAGE(!info.is_null(), "no producers row for " << producer.to_string());
      return info["is_demoted"].as<bool>();
   }

   /// The producer's accrued seniority, `producer_info::service_sec`.
   uint64_t service_sec_of(account_name producer) {
      auto info = get_producer_info(producer);
      BOOST_REQUIRE_MESSAGE(!info.is_null(), "no producers row for " << producer.to_string());
      return info["service_sec"].as<uint64_t>();
   }

   /// The producer's registration order, `producer_info::registration_seq`.
   uint64_t registration_seq_of(account_name producer) {
      auto info = get_producer_info(producer);
      BOOST_REQUIRE_MESSAGE(!info.is_null(), "no producers row for " << producer.to_string());
      return info["registration_seq"].as<uint64_t>();
   }

   /// The round pay last counted for the producer, `producer_info::last_paid_round`; seniority is
   /// credited for the same rounds.
   uint32_t last_paid_round_of(account_name producer) {
      auto info = get_producer_info(producer);
      BOOST_REQUIRE_MESSAGE(!info.is_null(), "no producers row for " << producer.to_string());
      return info["last_paid_round"].as<uint32_t>();
   }

   /// The scheduled round index of the head block (slot / `slots_per_producer`).
   uint32_t head_round() {
      return control->head().header().timestamp.slot / slots_per_producer;
   }

   /// Push `regproducer` for `producer` with its fixture key at location 0.
   action_result push_regproducer(account_name producer) {
      return push_system_action(producer, "regproducer"_n, mvo()
         ("producer", producer)("producer_key", get_public_key(producer, "active"))("url", "")("location", 0));
   }

   /// Seconds of wall-clock time between two block slots.
   static uint64_t elapsed_sec(uint32_t from_slot, uint32_t to_slot) {
      return uint64_t{to_slot - from_slot} * config::block_interval_ms / milliseconds_per_second;
   }

   /// The sysio.system `prodstate` singleton: round cursor, schedule-rebuild stamp, rescore cursor
   /// and registration counter.
   fc::variant get_producer_state() {
      auto data = get_row_by_account(config::system_account_name, config::system_account_name,
                                     "prodstate"_n, "prodstate"_n);
      if (data.empty()) return fc::variant();
      return sysio_abi_ser.binary_to_variant("producer_runtime_state", data,
         fixture_abi_yield_function());
   }

   bool rescore_pending() {
      auto g = get_producer_state();
      BOOST_REQUIRE(!g.is_null());
      return g["rescore_pending"].as<bool>();
   }

   /// The last registration order the global counter assigned.
   uint64_t last_registration_seq() {
      auto g = get_producer_state();
      BOOST_REQUIRE(!g.is_null());
      return g["last_registration_seq"].as<uint64_t>();
   }

   uint32_t unpaid_blocks_of(account_name producer) {
      auto info = get_producer_info(producer);
      BOOST_REQUIRE_MESSAGE(!info.is_null(), "no producers row for " << producer.to_string());
      return info["unpaid_blocks"].as<uint32_t>();
   }

   /// The RAM quota `account` holds; -1 is unlimited.
   int64_t ram_quota_of(account_name account) {
      int64_t ram = 0, net = 0, cpu = 0;
      control->get_resource_limits_manager().get_account_limits(account, ram, net, cpu);
      return ram;
   }

   /// Create `producer` as an ACTIVE, collateral-backed PRODUCER operator, stopping short of `regproducer`.
   void setup_collateralized_operator(account_name producer) {
      BOOST_REQUIRE_EQUAL(success(), set_single_pair_collateral());
      create_producer_accounts({producer});
      BOOST_REQUIRE_EQUAL(success(), register_operator(producer, OperatorType::OPERATOR_TYPE_PRODUCER, false));
      BOOST_REQUIRE_EQUAL(success(), credit_collateral(producer, base_min_bond));
      produce_blocks(1);
   }

   /// Register `count` producers as NON-bootstrapped operators, each bonded at `deposit` on the
   /// single required pair, with an active finalizer key.
   ///
   /// Order is load-bearing: opreg registration and OPP collateral credit must make the operator
   /// ACTIVE before `regproducer` is admitted. Deposit notifications before the producer row are a
   /// harmless no-op; `regproducer` computes the initial score after creating the row.
   ///
   /// @param count   how many producers to create, from the fixture's roster.
   /// @param deposit the bond credited to each, in the same units as the configured minimum.
   /// @return the producer names, in roster (and therefore name) order.
   std::vector<account_name> setup_collateralized_producers(uint32_t count,
                                                            uint64_t deposit = base_min_bond) {
      BOOST_REQUIRE_EQUAL(success(), set_single_pair_collateral());
      produce_blocks(1);

      auto names = producer_names(count);
      create_producer_accounts(names);
      for (auto& p : names) {
         BOOST_REQUIRE_EQUAL(success(), register_operator(p, OperatorType::OPERATOR_TYPE_PRODUCER, false));
      }
      for (auto& p : names) {
         BOOST_REQUIRE_EQUAL(success(), credit_collateral(p, deposit));
      }
      produce_blocks(1);
      for (auto& p : names) {
         auto op = get_opreg_operator(p);
         BOOST_REQUIRE_MESSAGE(!op.is_null(), "no opreg row for " << p.to_string());
         BOOST_REQUIRE_EQUAL("OPERATOR_STATUS_ACTIVE", op["status"].as_string());
      }
      for (auto& p : names) {
         BOOST_REQUIRE_EQUAL(success(), push_system_action(p, "regproducer"_n, mvo()
            ("producer", p)("producer_key", get_public_key(p, "active"))("url", "")("location", 0)));
      }
      register_finalizer_keys(names, count);
      produce_blocks(1);
      return names;
   }

   /// Attestable heights for `credit_snapshot_attestation` are multiples of this.
   static constexpr uint32_t snapshot_test_spacing = 10;

   /// A synthetic block id carrying `block_num` big-endian in its first four bytes, where
   /// `votesnaphash` reads the height from.
   static fc::sha256 snapshot_block_id(uint32_t block_num) {
      fc::sha256 id;
      std::memset(id.data(), 0, id.data_size());
      id.data()[0] = static_cast<char>((block_num >> 24) & 0xFF);
      id.data()[1] = static_cast<char>((block_num >> 16) & 0xFF);
      id.data()[2] = static_cast<char>((block_num >> 8) & 0xFF);
      id.data()[3] = static_cast<char>(block_num & 0xFF);
      return id;
   }

   /// Credit `producer` one snapshot attestation that reaches quorum, voted by the producer itself.
   ///
   /// With `min_providers` at 1 the producer's vote attests a fresh height on its own, and the
   /// first-K credit lands on it.
   void credit_snapshot_attestation(account_name producer) {
      BOOST_REQUIRE_EQUAL(success(), push_system_action(config::system_account_name, "setsnpcfg"_n, mvo()
         ("min_providers", uint32_t{1})("block_spacing", snapshot_test_spacing)));
      // Past the next attestable height, so this vote is above any record already attested.
      produce_blocks(snapshot_test_spacing);
      const uint32_t height = control->head().block_num() / snapshot_test_spacing * snapshot_test_spacing;
      BOOST_REQUIRE_EQUAL(success(), push_system_action(producer, "votesnaphash"_n, mvo()
         ("producer", producer)
         ("block_id", snapshot_block_id(height))
         ("snapshot_hash", fc::sha256::hash(std::to_string(height)))));
   }

   /// Produce `blocks` blocks of a settled schedule and require each of `scheduled` to gain exactly
   /// the wall-clock seconds they took.
   ///
   /// `blocks` must be whole rotations: a producer's round is scored once per rotation, at the
   /// next producer's first block, so whole rotations score whole rounds wherever they start.
   void require_seniority_tracks_wall_clock(const std::vector<account_name>& scheduled, uint32_t blocks) {
      BOOST_REQUIRE_EQUAL(0u, blocks % (scheduled.size() * slots_per_producer));
      std::map<account_name, uint64_t> before;
      for (const auto& p : scheduled) before[p] = service_sec_of(p);
      const uint32_t start_slot = control->head().header().timestamp.slot;
      produce_blocks(blocks);
      const uint64_t elapsed = elapsed_sec(start_slot, control->head().header().timestamp.slot);
      for (const auto& p : scheduled) {
         BOOST_REQUIRE_MESSAGE(service_sec_of(p) - before[p] == elapsed,
            p.to_string() << " gained " << service_sec_of(p) - before[p] << " s of seniority in " << elapsed << " s");
      }
   }

   /// The active producer schedule, in schedule order.
   std::vector<account_name> active_schedule_names() {
      std::vector<account_name> names;
      for (const auto& p : control->active_producers().producers) {
         names.push_back(p.producer_name);
      }
      return names;
   }

   /// Produce until `expected` is in the ACTIVE schedule -- not merely proposed.
   ///
   /// Miss attribution reads the live schedule, so these tests need the proposal to have gone
   /// final and activated, which the eligibility suite's `is_scheduled` deliberately does not
   /// wait for.
   void wait_for_active_schedule(account_name expected, uint32_t max_blocks = 400) {
      for (uint32_t produced = 0; produced < max_blocks; ++produced) {
         const auto schedule = active_schedule_names();
         if (std::find(schedule.begin(), schedule.end(), expected) != schedule.end()) return;
         produce_blocks(1);
      }
      BOOST_FAIL("producer " << expected.to_string() << " never entered the active schedule");
   }

   /// Produce until the ACTIVE schedule is exactly `expected`, in order, then require it.
   void wait_for_active_schedule_order(const std::vector<account_name>& expected,
                                       uint32_t max_blocks = 400) {
      for (uint32_t produced = 0; produced < max_blocks && active_schedule_names() != expected; ++produced) {
         produce_blocks(1);
      }
      const auto schedule = active_schedule_names();
      BOOST_REQUIRE_EQUAL_COLLECTIONS(schedule.begin(), schedule.end(), expected.begin(), expected.end());
   }

   /// Re-register `producer` with its fixture key at `location`, the schedule-order key.
   action_result set_location(account_name producer, uint16_t location) {
      return push_system_action(producer, "regproducer"_n, mvo()
         ("producer", producer)("producer_key", get_public_key(producer, "active"))("url", "")
         ("location", location));
   }

   /// Skip `target`'s rounds until the schedule has actually dropped it.
   ///
   /// A rebuild only PROPOSES, so a sunk producer holds its slot until that proposal goes final --
   /// and a tester produces every scheduled block, so simply waiting would have the target serve a
   /// round and recover before it ever left. Missing every round it still holds is what carries a
   /// demotion out of the schedule intact.
   void miss_until_dropped_from_schedule(account_name target, uint32_t max_rounds = 40) {
      for (uint32_t round = 0; round < max_rounds; ++round) {
         const auto schedule = active_schedule_names();
         if (std::find(schedule.begin(), schedule.end(), target) == schedule.end()) return;
         skip_round_of(target);
      }
      BOOST_FAIL("producer " << target.to_string() << " never left the active schedule");
   }

   /// Produce up to the last slot of the window immediately BEFORE `target`'s, so that the next
   /// block can skip the target's whole window.
   ///
   /// Every round the target served is scored by then, so its row is what a miss would start from.
   ///
   /// @param target the producer whose round the caller is about to skip.
   void advance_to_round_before(account_name target) {
      const auto schedule = active_schedule_names();
      BOOST_REQUIRE_MESSAGE(schedule.size() >= 3,
         "skipping a round needs at least three scheduled producers");

      const auto target_it = std::find(schedule.begin(), schedule.end(), target);
      BOOST_REQUIRE_MESSAGE(target_it != schedule.end(),
         target.to_string() << " is not in the active schedule");
      const size_t target_index = static_cast<size_t>(std::distance(schedule.begin(), target_it));
      const size_t before_index = (target_index + schedule.size() - 1) % schedule.size();

      // Producer for a slot, exactly as the chain assigns it.
      const auto index_at = [&](uint32_t slot) {
         return (slot % (schedule.size() * slots_per_producer)) / slots_per_producer;
      };

      // Advance to the window immediately before the target's. Bounded by one full rotation plus
      // a window, so a schedule change mid-walk fails loudly rather than spinning.
      const uint32_t walk_limit = static_cast<uint32_t>(schedule.size() + 1) * slots_per_producer;
      uint32_t walked = 0;
      while (index_at(control->head().header().timestamp.slot) != before_index) {
         produce_blocks(1);
         BOOST_REQUIRE_MESSAGE(++walked < walk_limit,
            "never reached the window before " << target.to_string());
      }

      // Finish the PREVIOUS producer's window before jumping. Cutting it short would leave it a
      // partial round, which now counts against it -- the helper would demote a bystander.
      while (control->head().header().timestamp.slot % slots_per_producer != slots_per_producer - 1) {
         produce_blocks(1);
      }
   }

   /// Skip `target`'s entire slot window so it produces nothing and is charged a missed round.
   ///
   /// A tester produces every scheduled block, so a miss has to be manufactured: advance one
   /// window at a time until the producer immediately BEFORE the target holds the head block,
   /// then jump the rest of that window plus the target's whole window in one step. The next
   /// block therefore belongs to the producer AFTER the target, and the contract's walk from the
   /// previous producer to this one finds exactly the target in between.
   ///
   /// @param target the producer whose round should go unproduced.
   void skip_round_of(account_name target) {
      advance_to_round_before(target);
      // From the previous producer's last slot, +1 enters the target's window and
      // +slots_per_producer clears it, so the next block is the following producer's first.
      produce_block(fc::milliseconds(int64_t(config::block_interval_ms) * (slots_per_producer + 1)));

      BOOST_REQUIRE_MESSAGE(control->head().header().producer != target,
         "the jump landed on " << target.to_string() << " instead of skipping it");
   }
};

/// Bonded producers on a published schedule, for tests that terminate one, bring it back and
/// check which payouts pay its held blocks.
struct terminated_producer_tester : public producer_score_tester {

   /// Producers on the published schedule.
   static constexpr uint32_t producer_count = 3;

   /// Full rotations produced before the first payout, so every producer holds counted blocks.
   static constexpr uint32_t warmup_rotations = 2;

   /// T5 starts this many seconds more than one T5 epoch ago, so the first advance pays.
   static constexpr uint32_t t5_start_overdue_secs = 1;

   /// Blocks produced beyond one sysio.epoch of slots, so the next advance is past the boundary.
   static constexpr uint32_t epoch_crossing_margin_blocks = 10;

   /// Bond the producers, publish their schedule, produce the warm-up rotations and start T5.
   std::vector<account_name> setup_paid_producers() {
      create_t5_holding_accounts();
      auto names = setup_collateralized_producers(producer_count);
      BOOST_REQUIRE_EQUAL( success(), set_producer_schedule(names) );
      produce_blocks(1);
      wait_for_producer_schedule();
      produce_complete_cycles(producer_count, warmup_rotations);
      reach_the_grid();
      BOOST_REQUIRE_EQUAL( success(), initt5( config::system_account_name ) );
      return names;
   }

   /// Produce past the next sysio.epoch boundary, so the next advance may run.
   void cross_epoch_boundary() {
      produce_blocks(test_nominal_slots(T_EPOCH_SECS) + epoch_crossing_margin_blocks);
   }

   OperatorStatus operator_status(account_name account) {
      return get_opreg_operator(account)[opreg_field::status].as<OperatorStatus>();
   }

   /// Register `account` as a producer operator under its own authority, as an operator would.
   action_result regoperator(account_name account) {
      return push_opreg_action(account, opreg_action::regoperator, mvo()
         (opreg_field::account, account)
         (opreg_field::type, OperatorType::OPERATOR_TYPE_PRODUCER)
         (opreg_field::is_bootstrapped, false));
   }

   action_result withdraw(account_name account, uint64_t amount) {
      return push_opreg_action(account, opreg_action::withdraw, mvo()
         (opreg_field::account, account)(opreg_field::token_code, collateral_token)(opreg_field::amount, amount));
   }

   action_result cancelwtdw(account_name account, uint64_t request_id) {
      return push_opreg_action(account, opreg_action::cancelwtdw, mvo()
         (opreg_field::account, account)(opreg_field::request_id, request_id));
   }

   action_result claimremit(account_name account) {
      return push_opreg_action(account, opreg_action::claimremit, mvo()
         (opreg_field::account, account)(opreg_field::token_code, collateral_token));
   }

   /// The id `withdraw` gave the latest request: one below opreg's next free id.
   uint64_t last_withdraw_request_id() {
      const auto data = get_row_by_account(OPREG, OPREG, opreg_table::opcounters, opreg_table::opcounters);
      BOOST_REQUIRE( !data.empty() );
      const auto counters = opreg_abi_ser.binary_to_variant(opreg_table::opcounters_row, data,
                                                            fixture_abi_yield_function());
      return counters[opreg_field::next_withdraw_id].as<uint64_t>() - 1;
   }

   bool withdraw_request_queued(uint64_t request_id) {
      return !get_row_by_id(OPREG, OPREG, opreg_table::wtdwqueue, request_id).empty();
   }

   /// A payout `producer` is not payable at pays it nothing and keeps its count.
   void assert_unpaid_payout(account_name producer) {
      const uint32_t blocks = unpaid_blocks_of(producer);
      const asset before = get_wire_balance_paid(producer);
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      BOOST_REQUIRE_EQUAL( get_wire_balance_paid(producer), before );
      BOOST_REQUIRE_GE( unpaid_blocks_of(producer), blocks );
   }

   /// The next payout pays `producer` every block it holds, at least `held`, at that period's rate.
   void assert_payout_pays_held_blocks(const std::vector<account_name>& names, account_name producer,
                                       uint32_t held) {
      uint64_t produced = 0;
      for (const auto& p : names) produced += unpaid_blocks_of(p);
      const uint32_t blocks = unpaid_blocks_of(producer);
      BOOST_REQUIRE_GE( blocks, held );
      const asset before = get_wire_balance_paid(producer);
      BOOST_REQUIRE_EQUAL( success(), advance_epoch_state() );
      const int64_t got = get_wire_balance_paid(producer).get_amount() - before.get_amount();
      // The payout logs the economic epoch the tick opened.
      const auto paid_epoch = economic_epoch_index();
      const int64_t active_pool =
         test_active_pool(get_epoch_log(paid_epoch)[epochlog_field::compute_amount].as<int64_t>());
      const uint64_t divisor = std::max<uint64_t>(produced, test_nominal_slots(T_EPOCH_SECS));
      BOOST_REQUIRE_EQUAL( got, test_block_pay(active_pool, blocks, divisor) );
      BOOST_REQUIRE_GT( got, 0 );
   }
};

BOOST_AUTO_TEST_SUITE(sysio_producer_score_tests)

// ACTIVE is role-specific at schedule time too. Force a full rescore after replacing a settled
// producer operator with an ACTIVE BATCH row; without the role match, its bootstrap flag would put
// the historical producer/finalizer row back into the schedulable tier.
BOOST_FIXTURE_TEST_CASE( active_batch_operator_is_not_schedulable_as_producer,
                         producer_score_tester ) try {
   auto names = setup_ranked_producers(5);
   trigger_reschedule();
   BOOST_REQUIRE(is_scheduled(names[4]));

   BOOST_REQUIRE_EQUAL(success(), terminate_operator(names[4]));
   BOOST_REQUIRE_EQUAL(
      success(), register_operator(names[4], OperatorType::OPERATOR_TYPE_BATCH, true));
   BOOST_REQUIRE_EQUAL(success(), set_score_config());
   BOOST_REQUIRE(rescore_pending());
   trigger_reschedule();

   BOOST_REQUIRE(!rescore_pending());
   BOOST_REQUIRE_EQUAL(tier_demoted, tier_of(rank_score_of(names[4])));
   BOOST_REQUIRE(  is_scheduled(names[0]) );
   BOOST_REQUIRE( !is_scheduled(names[4]) );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Composite score
// ---------------------------------------------------------------------------

// Collateral multiplies the time term: the composite is the multiple of the minimum, in hundredths,
// times seniority plus the seniority base. Below the live minimum a producer is still unscored.
BOOST_FIXTURE_TEST_CASE( collateral_multiplies_the_score, producer_score_tester ) try {
   auto names = setup_collateralized_producers(5);
   for (const auto& p : names) {
      BOOST_REQUIRE_EQUAL( expected_composite(one_x, default_base_sec), composite_of(rank_score_of(p)) );
   }

   BOOST_REQUIRE_EQUAL( success(), credit_collateral(names[4], base_min_bond * 4) );
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL( expected_composite(5 * one_x, default_base_sec), composite_of(rank_score_of(names[4])) );
   BOOST_REQUIRE_EQUAL( 1u, producer_rank_position(names[4]) );

   // A minimum raised above the base bond sinks every producer holding only that, and halves the
   // multiple of the one holding more.
   BOOST_REQUIRE_EQUAL( success(), set_single_pair_collateral(base_min_bond * 2) );
   trigger_reschedule();
   BOOST_REQUIRE_EQUAL( tier_demoted, tier_of(rank_score_of(names[0])) );
   BOOST_REQUIRE_EQUAL( tier_healthy, tier_of(rank_score_of(names[4])) );
   BOOST_REQUIRE_EQUAL( expected_composite(5 * one_x / 2, default_base_sec), composite_of(rank_score_of(names[4])) );
} FC_LOG_AND_RETHROW()

// Collateral is linear and uncapped, so a top-up strictly improves the score and moves the producer
// up the index. It also covers the top-up seam: a deposit while already ACTIVE changes no status, and
// only reaches sysio.system because producers dispatch `processprod` on every balance change.
BOOST_FIXTURE_TEST_CASE( collateral_topup_raises_score_and_position, producer_score_tester ) try {
   auto names = setup_collateralized_producers(5);

   // Equal bonds, so the composites are equal and the index falls through to registration order.
   const uint64_t before = rank_score_of(names[4]);
   BOOST_REQUIRE_EQUAL( composite_of(before), composite_of(rank_score_of(names[0])) );
   BOOST_REQUIRE_EQUAL( 5u, producer_rank_position(names[4]) );

   BOOST_REQUIRE_EQUAL( success(), credit_collateral(names[4], base_min_bond * 4) );
   produce_blocks(1);

   // A higher composite is a numerically LOWER key, and the last-registered producer is now first.
   BOOST_REQUIRE_LT( rank_score_of(names[4]), before );
   BOOST_REQUIRE_EQUAL( 1u, producer_rank_position(names[4]) );
   BOOST_REQUIRE_EQUAL( 2u, producer_rank_position(names[0]) );
} FC_LOG_AND_RETHROW()

// With no seniority the time term is the base alone, so producers rank by stake; equal stakes fall to
// registration order.
BOOST_FIXTURE_TEST_CASE( zero_seniority_producers_rank_by_stake, producer_score_tester ) try {
   auto names = setup_collateralized_producers(5);
   const std::vector<uint64_t> extra_bonds = { 0, 2, 1, 3, 0 };   // 1x, 3x, 2x, 4x, 1x
   for (uint32_t i = 0; i < names.size(); ++i) {
      if (extra_bonds[i] > 0) BOOST_REQUIRE_EQUAL( success(), credit_collateral(names[i], base_min_bond * extra_bonds[i]) );
   }
   produce_blocks(1);

   for (uint32_t i = 0; i < names.size(); ++i) {
      BOOST_REQUIRE_EQUAL( expected_composite((1 + extra_bonds[i]) * one_x, default_base_sec),
                           composite_of(rank_score_of(names[i])) );
   }
   const std::vector<account_name> by_stake = { names[3], names[1], names[2], names[0], names[4] };
   for (uint32_t i = 0; i < by_stake.size(); ++i) {
      BOOST_REQUIRE_EQUAL( i + 1, producer_rank_position(by_stake[i]) );
   }
} FC_LOG_AND_RETHROW()

// Stake moves a producer's rank, but a set that is already scheduled keeps both its membership and
// its order: the rebuild republishes the same schedule.
BOOST_FIXTURE_TEST_CASE( stake_reorders_ranks_without_changing_the_schedule, producer_score_tester ) try {
   auto names = setup_collateralized_producers(5);
   trigger_reschedule();
   wait_for_active_schedule_order(names);
   const auto version = control->active_producers().version;

   BOOST_REQUIRE_EQUAL( success(), credit_collateral(names[4], base_min_bond * 4) );
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL( 1u, producer_rank_position(names[4]) );

   trigger_reschedule();
   produce_blocks(3 * slots_per_producer);   // time for any proposal to activate
   BOOST_REQUIRE_EQUAL( version, control->active_producers().version );
   const auto schedule = active_schedule_names();
   BOOST_REQUIRE_EQUAL_COLLECTIONS(schedule.begin(), schedule.end(), names.begin(), names.end());
} FC_LOG_AND_RETHROW()

// Snapshot credit sits inside the multiplied time term, so the same credit is worth twice as much at
// twice the stake. An hour each of credit and base keeps the values small.
BOOST_FIXTURE_TEST_CASE( snapshot_credit_scales_with_the_collateral_multiple, producer_score_tester ) try {
   using sysiosystem::producer_rank::seniority_quantum_sec;
   auto names = setup_collateralized_producers(2);
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(names[1], base_min_bond) );   // 2x
   BOOST_REQUIRE_EQUAL( success(), set_time_terms(seniority_quantum_sec,
                                                  sysiosystem::producer_rank::default_miss_penalty_sec,
                                                  seniority_quantum_sec) );
   trigger_reschedule();   // drains the sweep the config change opened
   BOOST_REQUIRE_EQUAL( expected_composite(one_x, seniority_quantum_sec), composite_of(rank_score_of(names[0])) );
   BOOST_REQUIRE_EQUAL( expected_composite(2 * one_x, seniority_quantum_sec), composite_of(rank_score_of(names[1])) );

   credit_snapshot_attestation(names[0]);
   credit_snapshot_attestation(names[1]);
   BOOST_REQUIRE_EQUAL( expected_composite(one_x, 2 * seniority_quantum_sec), composite_of(rank_score_of(names[0])) );
   BOOST_REQUIRE_EQUAL( expected_composite(2 * one_x, 2 * seniority_quantum_sec),
                        composite_of(rank_score_of(names[1])) );
} FC_LOG_AND_RETHROW()

// The collateral factor is the MINIMUM across the required pairs, with no sum term: posting extra
// on the cheapest chain must do nothing at all, so raising the score requires lifting EVERY pair.
BOOST_FIXTURE_TEST_CASE( collateral_is_minimum_across_required_pairs, producer_score_tester ) try {
   BOOST_REQUIRE_EQUAL( success(), set_producer_collateral(fc::variants{
      min_bond_mvo(collateral_chain, collateral_token, base_min_bond),
      min_bond_mvo(second_chain,     second_token,     base_min_bond)}) );
   produce_blocks(1);

   auto names = producer_names(2);
   create_producer_accounts(names);
   for (auto& p : names) {
      BOOST_REQUIRE_EQUAL( success(), register_operator(p, OperatorType::OPERATOR_TYPE_PRODUCER, false) );
      BOOST_REQUIRE_EQUAL( success(), credit_collateral(p, base_min_bond) );
      BOOST_REQUIRE_EQUAL( success(), credit_collateral(p, base_min_bond, second_chain, second_token) );
      BOOST_REQUIRE_EQUAL( success(), push_system_action(p, "regproducer"_n, mvo()
         ("producer", p)("producer_key", get_public_key(p, "active"))("url", "")("location", 0)) );
   }
   register_finalizer_keys(names, 2);
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL( composite_of(rank_score_of(names[0])), composite_of(rank_score_of(names[1])) );

   // Ten times the bond on ONE pair leaves the minimum -- and so the score -- untouched.
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(names[1], base_min_bond * 9) );
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL( composite_of(rank_score_of(names[0])), composite_of(rank_score_of(names[1])) );

   // Lifting the OTHER pair moves the minimum, and only then does the score improve.
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(names[1], base_min_bond, second_chain, second_token) );
   produce_blocks(1);
   BOOST_REQUIRE_LT( rank_score_of(names[1]), rank_score_of(names[0]) );
} FC_LOG_AND_RETHROW()

// A weight of zero removes its factor's influence entirely -- the property that lets a new factor
// ship at weight 0 without disturbing any existing ordering.
BOOST_FIXTURE_TEST_CASE( zero_weight_removes_factor_influence, producer_score_tester ) try {
   auto names = setup_collateralized_producers(3);
   credit_snapshot_attestation(names[2]);
   BOOST_REQUIRE_LT( rank_score_of(names[2]), rank_score_of(names[0]) );

   BOOST_REQUIRE_EQUAL( success(), set_score_config(/*snapshot_weight=*/0) );
   trigger_reschedule();

   // The attestation now buys nothing: every producer carries the same composite.
   BOOST_REQUIRE_EQUAL( composite_of(rank_score_of(names[0])), composite_of(rank_score_of(names[2])) );
   BOOST_REQUIRE_EQUAL( composite_of(rank_score_of(names[1])), composite_of(rank_score_of(names[2])) );
   BOOST_REQUIRE_EQUAL( 3u, producer_rank_position(names[2]) );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Rescore sweep
// ---------------------------------------------------------------------------

// A weight change invalidates every stored score at once, and `producers` may retain a large
// historical roster even though admission is collateral-gated. The rewrite is therefore a cursor
// `onblock` drains a bounded slice of per schedule-rebuild tick. With more producers than one slice
// holds, the sweep must survive across ticks: still in progress after the first, finished after the
// second.
BOOST_FIXTURE_TEST_CASE( rescore_sweep_drains_across_ticks, producer_score_tester ) try {
   constexpr uint32_t max_rescore_per_tick = 32;
   constexpr uint32_t producer_count       = max_rescore_per_tick + 2;

   auto names = setup_ranked_producers(producer_count);
   trigger_reschedule();
   BOOST_REQUIRE( !rescore_pending() );

   BOOST_REQUIRE_EQUAL( success(), set_score_config() );
   BOOST_REQUIRE( rescore_pending() );

   trigger_reschedule();
   BOOST_REQUIRE_MESSAGE( rescore_pending(),
      "a sweep of " << producer_count << " rows must not finish in one "
      << max_rescore_per_tick << "-row tick" );

   trigger_reschedule();
   BOOST_REQUIRE( !rescore_pending() );
} FC_LOG_AND_RETHROW()

// The collateral minimums live on sysio.opreg, whose `setconfig` notifies sysio.system on the
// same channel `processprod` uses. The notification opens the sweep at once -- no throttle tick
// has to notice a stamp -- so two changes inside one second cannot lose the second one.
BOOST_FIXTURE_TEST_CASE( collateral_minimum_change_opens_rescore_sweep, producer_score_tester ) try {
   auto names = setup_collateralized_producers(3);
   trigger_reschedule();
   BOOST_REQUIRE( !rescore_pending() );
   const uint64_t before = rank_score_of(names[0]);

   // Halving the minimum doubles every ratio, so every stored score is now wrong -- and the
   // sweep is pending the moment setconfig lands, before any tick.
   BOOST_REQUIRE_EQUAL( success(), set_single_pair_collateral(base_min_bond / 2) );
   BOOST_REQUIRE( rescore_pending() );
   trigger_reschedule();

   BOOST_REQUIRE( !rescore_pending() );   // three rows drain in one tick
   const uint64_t halved = rank_score_of(names[0]);
   BOOST_REQUIRE_LT( halved, before );

   // Every change opens a sweep, the second as surely as the first; the drain scores against the
   // config that is live when it runs.
   BOOST_REQUIRE_EQUAL( success(), set_single_pair_collateral(base_min_bond / 4) );
   BOOST_REQUIRE( rescore_pending() );
   trigger_reschedule();
   BOOST_REQUIRE( !rescore_pending() );
   BOOST_REQUIRE_LT( rank_score_of(names[0]), halved );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Tiers
// ---------------------------------------------------------------------------

// A bootstrap is the foundation-run backstop, so every healthy producer outranks it -- and does so
// on the TIER, not on the composite: the bootstrap holds no collateral and could not close the gap
// by posting any, because the tier sits above the composite in the packed key.
BOOST_FIXTURE_TEST_CASE( healthy_tier_outranks_the_bootstrap_backstop, producer_score_tester ) try {
   auto collateralized = setup_collateralized_producers(2);

   // A bootstrapped producer: ACTIVE by fiat, holding no collateral at all. It still needs a
   // finalizer key -- without one it could not take part in finality, so it would be unschedulable
   // and sink below both tiers, and this test would be comparing something else entirely.
   const auto bootstrap = producer_name_at(5);
   create_producer_accounts({bootstrap});
   BOOST_REQUIRE_EQUAL( success(), register_operator(bootstrap, OperatorType::OPERATOR_TYPE_PRODUCER, true) );
   BOOST_REQUIRE_EQUAL( success(), push_system_action(bootstrap, "regproducer"_n, mvo()
      ("producer", bootstrap)("producer_key", get_public_key(bootstrap, "active"))("url", "")("location", 0)) );
   {
      auto [privkey, pubkey, pop, sig_provider] = sysio::testing::get_bls_key(bootstrap);
      BOOST_REQUIRE_EQUAL( success(),
         register_finalizer_key(bootstrap, pubkey.to_string(), pop.to_string()) );
   }
   produce_blocks(1);

   BOOST_REQUIRE_EQUAL( tier_healthy,      tier_of(rank_score_of(collateralized[0])) );
   BOOST_REQUIRE_EQUAL( tier_bootstrapped, tier_of(rank_score_of(bootstrap)) );

   // Every healthy producer outranks the bootstrap backstop, whatever the composites are.
   BOOST_REQUIRE_LT( rank_score_of(collateralized[0]), rank_score_of(bootstrap) );
   BOOST_REQUIRE_LT( rank_score_of(collateralized[1]), rank_score_of(bootstrap) );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Missed rounds and demotion
// ---------------------------------------------------------------------------

// Attribution is exact: skipping one producer's window charges that producer and nobody else, and
// producing clears the streak.
BOOST_FIXTURE_TEST_CASE( missed_round_is_charged_only_to_the_skipped_producer, producer_score_tester ) try {
   auto names = setup_ranked_producers(5);
   trigger_reschedule();
   wait_for_active_schedule(names[2]);

   for (const auto& p : names) BOOST_REQUIRE_EQUAL( 0u, missed_rounds_of(p) );
   const uint64_t before = rank_score_of(names[2]);

   skip_round_of(names[2]);

   // One miss is not a demotion. It costs the default week of seniority, which takes everything
   // accrued here; under an hour scores nothing, so the key does not move.
   BOOST_REQUIRE_EQUAL( 1u, missed_rounds_of(names[2]) );
   BOOST_REQUIRE_EQUAL( 0u, service_sec_of(names[2]) );
   BOOST_REQUIRE_EQUAL( before, rank_score_of(names[2]) );
   for (const auto& p : names) {
      if (p == names[2]) continue;
      BOOST_REQUIRE_MESSAGE( missed_rounds_of(p) == 0u,
         p.to_string() << " was charged a miss it did not earn" );
   }

   // One full rotation returns the skipped producer to its slot; producing resets the streak and
   // credits the rotation.
   produce_blocks(names.size() * slots_per_producer + slots_per_producer);
   BOOST_REQUIRE_EQUAL( 0u, missed_rounds_of(names[2]) );
   BOOST_REQUIRE_EQUAL( names.size() * round_sec, service_sec_of(names[2]) );
   BOOST_REQUIRE_EQUAL( before, rank_score_of(names[2]) );
} FC_LOG_AND_RETHROW()

// Demotion fires at EXACTLY the configured threshold -- not before -- and no amount of money
// survives it. The target below carries twenty times every other producer's bond, which buys it
// rank 1 while it is healthy and buys it nothing at all once it is demoted: the tier sits above
// the composite in the packed key, which is precisely what makes the uncapped collateral term safe.
BOOST_FIXTURE_TEST_CASE( demotion_fires_at_threshold_and_outweighs_collateral, producer_score_tester ) try {
   auto names = setup_collateralized_producers(5);
   const auto target = names[2];
   trigger_reschedule();
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(target, base_min_bond * 19) );
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL( 1u, producer_rank_position(target) );

   wait_for_active_schedule(target);

   // One full rotation, so the target has produced its own window and holds pay counters to
   // lose -- which is what the reclaim assertions after the demotion need.
   produce_blocks(names.size() * slots_per_producer);
   BOOST_REQUIRE_GT( unpaid_blocks_of(target), 0u );

   for (uint32_t miss = 1; miss <= 3; ++miss) {
      skip_round_of(target);
      BOOST_REQUIRE_EQUAL( miss, missed_rounds_of(target) );
      BOOST_REQUIRE_MESSAGE( demoted(target) == (miss == 3),
         "demotion at miss " << miss << " should be " << (miss == 3) );
   }

   BOOST_REQUIRE_EQUAL( tier_demoted, tier_of(rank_score_of(target)) );
   for (const auto& p : names) {
      if (p == target) continue;
      BOOST_REQUIRE_LT( rank_score_of(p), rank_score_of(target) );
   }
   BOOST_REQUIRE_EQUAL( names.size(), producer_rank_position(target) );   // last, despite the bond

   // Demotion does NOT touch the block count: the producer is paid for the blocks it made at the
   // first payepoch after regproducer brings it back into the pay walk.
   BOOST_REQUIRE_GT( unpaid_blocks_of(target), 0u );
} FC_LOG_AND_RETHROW()

// A collateral-backed producer's first registration moves `regproducer_ram` out of sysio's pool, and
// only the first: producer rows are never erased, so parking and returning finds the row.
BOOST_FIXTURE_TEST_CASE( regproducer_grants_ram_once_to_a_collateralized_producer, producer_score_tester ) try {
   const account_name producer = producer_names(1).front();
   setup_collateralized_operator(producer);

   const int64_t producer_before = ram_quota_of(producer);
   const int64_t pool_before     = ram_quota_of(config::system_account_name);
   BOOST_REQUIRE_GE( producer_before, 0 );
   BOOST_REQUIRE_GE( pool_before, 0 );
   const int64_t grant = static_cast<int64_t>(regproducer_ram);

   BOOST_REQUIRE_EQUAL( success(), push_regproducer(producer) );
   BOOST_REQUIRE_EQUAL( producer_before + grant, ram_quota_of(producer) );
   BOOST_REQUIRE_EQUAL( pool_before - grant, ram_quota_of(config::system_account_name) );

   BOOST_REQUIRE_EQUAL( success(), push_system_action(producer, "unregprod"_n, mvo()("producer", producer)) );
   BOOST_REQUIRE_EQUAL( success(), push_regproducer(producer) );
   BOOST_REQUIRE_EQUAL( producer_before + grant, ram_quota_of(producer) );
   BOOST_REQUIRE_EQUAL( pool_before - grant, ram_quota_of(config::system_account_name) );
} FC_LOG_AND_RETHROW()

// sysio sponsors a producer's snapshot-vote and claim keys and their links, so a producer starting from exactly
// `newaccount_ram` adds them without the grant. The grant pays for what sponsorship does not, such as more keys on
// `active` once the account's sponsorship allowance is used up.
BOOST_FIXTURE_TEST_CASE( regproducer_grant_covers_what_sponsorship_does_not, producer_score_tester ) try {
   const account_name producer = producer_names(1).front();
   setup_collateralized_operator(producer);
   BOOST_REQUIRE_EQUAL( success(), push_system_action(config::system_account_name, "setacctram"_n, mvo()
      ("account", producer)("ram_bytes", static_cast<int64_t>(newaccount_ram))) );

   auto free_ram = [&] {
      return ram_quota_of(producer) - control->get_resource_limits_manager().get_account_ram_usage(producer);
   };
   const int64_t free_before = free_ram();

   const permission_name snapshot_permission = "snapshot"_n;
   const permission_name claim_permission    = "claim"_n;
   set_authority(producer, snapshot_permission, authority(get_public_key(producer, snapshot_permission.to_string())),
                 config::active_name);
   link_authority(producer, config::system_account_name, snapshot_permission, "votesnaphash"_n);
   set_authority(producer, claim_permission, authority(get_public_key(producer, claim_permission.to_string())),
                 config::active_name);
   link_authority(producer, config::system_account_name, claim_permission, "claimpay"_n);
   link_authority(producer, OPREG, claim_permission, "claimremit"_n);
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL( free_before, free_ram() );

   // An allowance of zero stands in for a used-up one: what is sponsored stays, and nothing more is.
   BOOST_REQUIRE_EQUAL( success(), push_system_action(config::system_account_name, "setauthspon"_n, mvo()
      ("max_account_bytes", 0)) );
   authority wide_active;
   wide_active.threshold = 1;
   for (uint32_t i = 0; i < 5; ++i)
      wide_active.keys.push_back(key_weight{get_public_key(producer, "active" + std::to_string(i)), 1});
   wide_active.sort_fields();
   BOOST_REQUIRE_EQUAL( free_before, free_ram() );
   BOOST_REQUIRE_EXCEPTION( set_authority(producer, config::active_name, wide_active, config::owner_name),
                            ram_usage_exceeded, [](const auto&) { return true; } );

   BOOST_REQUIRE_EQUAL( success(), push_regproducer(producer) );
   set_authority(producer, config::active_name, wide_active, config::owner_name);
   produce_blocks(1);
   BOOST_REQUIRE_GE( free_ram(), 0 );
} FC_LOG_AND_RETHROW()

// Bootstrapped producers keep a single owner/active key, so their registration moves no RAM.
BOOST_FIXTURE_TEST_CASE( regproducer_grants_no_ram_to_a_bootstrapped_producer, producer_score_tester ) try {
   const account_name producer = producer_names(1).front();
   create_producer_accounts({producer});
   BOOST_REQUIRE_EQUAL( success(), register_operator(producer, OperatorType::OPERATOR_TYPE_PRODUCER, true) );

   const int64_t producer_before = ram_quota_of(producer);
   const int64_t pool_before     = ram_quota_of(config::system_account_name);
   BOOST_REQUIRE_EQUAL( success(), push_regproducer(producer) );
   BOOST_REQUIRE_EQUAL( producer_before, ram_quota_of(producer) );
   BOOST_REQUIRE_EQUAL( pool_before, ram_quota_of(config::system_account_name) );
} FC_LOG_AND_RETHROW()

// An account with unlimited RAM needs no grant, and adding to its -1 limit would make it finite.
BOOST_FIXTURE_TEST_CASE( regproducer_grants_no_ram_to_an_unlimited_account, producer_score_tester ) try {
   const account_name producer = producer_names(1).front();
   setup_collateralized_operator(producer);
   constexpr int64_t unlimited = -1;
   BOOST_REQUIRE_EQUAL( success(), push_system_action(config::system_account_name, "setalimits"_n, mvo()
      ("account", producer)("ram_bytes", unlimited)("net_weight", unlimited)("cpu_weight", unlimited)) );

   const int64_t pool_before = ram_quota_of(config::system_account_name);
   BOOST_REQUIRE_EQUAL( success(), push_regproducer(producer) );
   BOOST_REQUIRE_EQUAL( unlimited, ram_quota_of(producer) );
   BOOST_REQUIRE_EQUAL( pool_before, ram_quota_of(config::system_account_name) );
} FC_LOG_AND_RETHROW()

// `regproducer` costs a signature and may be repeated, so pardoning a producer that still holds a
// slot would defeat the whole demotion model: an offline operator could run it on a timer, clearing
// the flag between the demotion and the next rebuild, and hold its slot forever without producing.
// Four producers, one demoted, leaves three schedulable -- under `min_schedule_size` -- so the floor
// keeps the target scheduled and the loop below is the actual cron the gate has to survive.
BOOST_FIXTURE_TEST_CASE( regproducer_cannot_pardon_a_scheduled_producer, producer_score_tester ) try {
   auto names = setup_ranked_producers(4);
   trigger_reschedule();
   wait_for_active_schedule(names[2]);
   const auto target = names[2];

   for (uint32_t attempt = 1; attempt <= 3; ++attempt) {
      for (uint32_t miss = 0; miss < 3; ++miss) skip_round_of(target);
      BOOST_REQUIRE_MESSAGE( demoted(target), "not demoted on attempt " << attempt );

      const auto schedule = active_schedule_names();
      BOOST_REQUIRE_MESSAGE(
         std::find(schedule.begin(), schedule.end(), target) != schedule.end(),
         "the floor should have kept the target scheduled on attempt " << attempt );

      BOOST_REQUIRE_EQUAL( success(), push_system_action(target, "regproducer"_n, mvo()
         ("producer", target)("producer_key", get_public_key(target, "active"))("url", "")("location", 0)) );
      produce_blocks(1);

      // Refused as a pardon, and the streak it would have reset is untouched -- so the next
      // unserved round demotes again immediately rather than restarting the count.
      BOOST_REQUIRE_MESSAGE( demoted(target), "regproducer pardoned a scheduled producer on attempt " << attempt );
      BOOST_REQUIRE_EQUAL( tier_demoted, tier_of(rank_score_of(target)) );
      BOOST_REQUIRE_EQUAL( 3u * attempt, missed_rounds_of(target) );
   }
} FC_LOG_AND_RETHROW()

// The other side of that gate: once the schedule has actually dropped the producer there are no
// rounds left for it to serve, so `regproducer` is its only door back and clears the streak with
// the demotion. Five producers, one demoted, leaves four -- exactly `min_schedule_size` -- so the
// rebuild publishes without it.
//
// The pardon restores the tier, not the seniority: each unserved round cost a penalty, and the
// producer returns with what is left and its original registration order. A five-second penalty
// keeps the arithmetic inside what a few rotations accrue.
BOOST_FIXTURE_TEST_CASE( regproducer_pardons_a_producer_the_schedule_dropped, producer_score_tester ) try {
   constexpr uint32_t penalty = 5;
   auto names = setup_ranked_producers(5);
   BOOST_REQUIRE_EQUAL( success(), set_miss_penalty(penalty) );
   trigger_reschedule();
   wait_for_active_schedule(names[2]);
   const auto target = names[2];
   const uint64_t registration_seq = registration_seq_of(target);
   produce_blocks(names.size() * slots_per_producer * 2);

   advance_to_round_before(target);
   const uint64_t accrued = service_sec_of(target);
   BOOST_REQUIRE_GT( accrued, 3u * penalty );
   for (uint32_t miss = 0; miss < 3; ++miss) skip_round_of(target);
   BOOST_REQUIRE( demoted(target) );
   BOOST_REQUIRE_EQUAL( accrued - 3u * penalty, service_sec_of(target) );

   // Carry the demotion out of the schedule: a served round would clear it before the drop, and
   // the pardon below would then be testing nothing. Every further unserved round costs a penalty.
   miss_until_dropped_from_schedule(target);
   BOOST_REQUIRE( demoted(target) );
   const uint64_t missed = missed_rounds_of(target);
   BOOST_REQUIRE_GE( missed, 3u );
   const uint64_t remaining = accrued - std::min<uint64_t>(accrued, missed * penalty);
   BOOST_REQUIRE_EQUAL( remaining, service_sec_of(target) );

   BOOST_REQUIRE_EQUAL( success(), push_regproducer(target) );
   produce_blocks(1);

   BOOST_REQUIRE( !demoted(target) );
   BOOST_REQUIRE_EQUAL( 0u, missed_rounds_of(target) );
   BOOST_REQUIRE_EQUAL( remaining, service_sec_of(target) );
   BOOST_REQUIRE_EQUAL( registration_seq, registration_seq_of(target) );
   BOOST_REQUIRE_EQUAL( expected_key(tier_bootstrapped,
                                     expected_composite(one_x, seniority_credit(remaining) + default_base_sec),
                                     registration_seq),
                        rank_score_of(target) );
} FC_LOG_AND_RETHROW()

// `tier_for` reads the stored demotion flag, not the streak, so a changed threshold that only
// rewrote the config would never reach a producer already past it. That matters most exactly where
// this test puts the target: off the schedule it observes no rounds, so no later miss could ever
// flip the flag and the standing would be frozen against the config for good. The sweep re-derives
// the flag from the streak, which is the evidence -- one expression, so it binds a lowered limit
// and releases a raised one alike.
BOOST_FIXTURE_TEST_CASE( a_raised_miss_threshold_reconciles_an_existing_demotion, producer_score_tester ) try {
   auto names = setup_ranked_producers(5);
   trigger_reschedule();
   wait_for_active_schedule(names[2]);
   const auto target = names[2];

   for (uint32_t miss = 0; miss < 3; ++miss) skip_round_of(target);
   BOOST_REQUIRE( demoted(target) );

   // Four schedulable producers remain -- exactly the floor -- so the rebuild publishes without the
   // target. Past that point it observes no rounds and the streak is frozen.
   miss_until_dropped_from_schedule(target);
   const uint32_t frozen_streak = missed_rounds_of(target);
   BOOST_REQUIRE_GE( frozen_streak, 3u );
   BOOST_REQUIRE( demoted(target) );

   BOOST_REQUIRE_EQUAL( success(), set_score_config(sysiosystem::producer_rank::default_snapshot_weight_sec,
                                                    /*max_missed=*/frozen_streak + 1) );
   trigger_reschedule();   // drains the sweep the config change opened

   // Released by the sweep alone: the target held no slot and `regproducer` was never called. The
   // streak is not asserted after -- release reschedules it, and serving then clears it legitimately.
   BOOST_REQUIRE_MESSAGE( !demoted(target),
      "a threshold raised over the streak must release the flag -- unscheduled, no round ever can" );
} FC_LOG_AND_RETHROW()

// Raising a producer collateral minimum has to reach the producers already below it. `setconfig`
// rewrites the requirement vector and re-evaluates nobody -- an operator's status is only ever
// re-derived when its own BALANCE moves -- so a producer left ACTIVE under the old minimum would
// otherwise stay scheduled and paid on a bond the chain no longer accepts. Scoring tests the live
// minimum itself, and the sweep `setconfig` opens carries that across the table.
BOOST_FIXTURE_TEST_CASE( raising_the_collateral_minimum_sinks_producers_now_below_it, producer_score_tester ) try {
   auto names = setup_collateralized_producers(5);
   const auto target = names[0];
   // Lift everyone EXCEPT the target well clear of the bar, so the raise below catches exactly
   // one producer and the others stay put as the control.
   for (uint32_t i = 1; i < names.size(); ++i) {
      BOOST_REQUIRE_EQUAL( success(), credit_collateral(names[i], base_min_bond * 3) );
   }
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL( tier_healthy, tier_of(rank_score_of(target)) );
   BOOST_REQUIRE_GT( producer_rank_position(target), 0u );

   // Raised above the target's bond but below everyone else's. opreg still says ACTIVE -- nothing
   // moved this operator's balance.
   BOOST_REQUIRE_EQUAL( success(), set_single_pair_collateral(base_min_bond * 2) );
   {
      const auto op = get_opreg_operator(target);
      BOOST_REQUIRE_EQUAL( "OPERATOR_STATUS_ACTIVE", op["status"].as_string() );
   }

   // The sweep the config change opened carries the new minimum across the table.
   trigger_reschedule();

   BOOST_REQUIRE_MESSAGE( tier_of(rank_score_of(target)) == tier_demoted,
      "a producer below the RAISED minimum must stop being schedulable, whatever its stored status says" );
   // Sorted behind every producer still meeting the bar, so every walk stops before reaching it.
   BOOST_REQUIRE_EQUAL( names.size(), producer_rank_position(target) );
   for (uint32_t i = 1; i < names.size(); ++i) {
      BOOST_REQUIRE_EQUAL( tier_healthy, tier_of(rank_score_of(names[i])) );
   }

   // Updating an existing active producer row allocates nothing new, so key and metadata rotation
   // remains available. It cannot restore schedule standing: the live-minimum rescore keeps the
   // producer in the demoted tier until its bond clears the new bar.
   const auto rotated_key = get_public_key(target, "rotated");
   BOOST_REQUIRE_EQUAL(success(), push_system_action(target, "regproducer"_n, mvo()
      ("producer", target)
      ("producer_key", rotated_key)
      ("url", "https://rotated.example")
      ("location", 7)) );
   BOOST_REQUIRE_EQUAL(
      rotated_key,
      fc::crypto::public_key::from_string(get_producer_info(target)["producer_key"].as_string()));
   BOOST_REQUIRE_EQUAL(tier_demoted, tier_of(rank_score_of(target)));
   BOOST_REQUIRE(!is_scheduled(target));

   // Topping back up over the new bar restores it -- the deposit re-evaluates status in opreg and
   // the score follows.
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(target, base_min_bond * 3) );
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL( tier_healthy, tier_of(rank_score_of(target)) );
} FC_LOG_AND_RETHROW()

// `setscorecfg` writes ten governance-tunable fields and used to validate none of them. The one
// that matters most is the pair below: the rate gate's minimum sample is DERIVED as
// max_consecutive * 100 / max_pct, so at max_consecutive == 0 -- which reads as "disable the
// consecutive gate" -- the sample floor collapses to zero and the rate gate fires on a sample of
// ONE, where a single missed round is a 100% miss rate. Every producer would be demoted on its
// first missed slot and the schedule would fall below its floor chain-wide.
// The whole demotion rule, in one test: a round is SERVED at `min_blocks_per_round` or more, and
// a short round counts against the producer exactly as an unproduced one does.
//
// Without a threshold, one block of twelve was indistinguishable from twelve -- the miss walk only
// charged a round that produced NOTHING -- so a producer could hold a scheduled slot indefinitely
// while delivering a fraction of it. This is what closed that, and it is now the only gate: no
// rolling window, no rate, no second mechanism to keep in step.
BOOST_FIXTURE_TEST_CASE( a_short_round_counts_against_the_producer, producer_score_tester ) try {
   auto names = setup_ranked_producers(5);
   // Demote on two unserved rounds, and demand the full round to serve one, so the test can drive
   // the threshold without depending on how many blocks a partial round happens to land.
   BOOST_REQUIRE_EQUAL( success(), set_score_config(
      sysiosystem::producer_rank::default_snapshot_weight_sec,
      /*max_consecutive_missed_rounds=*/2, /*snapshot_target_attestations=*/1,
      /*min_blocks_per_round=*/slots_per_producer) );
   trigger_reschedule();
   wait_for_active_schedule(names[2]);

   const auto target = names[2];
   BOOST_REQUIRE( !demoted(target) );

   // Two rounds it never appears for: unserved by definition.
   skip_round_of(target);
   BOOST_REQUIRE_EQUAL( 1u, missed_rounds_of(target) );
   skip_round_of(target);

   BOOST_REQUIRE_MESSAGE( demoted(target),
      "two unserved rounds in a row must demote at a limit of two" );
   BOOST_REQUIRE_EQUAL( tier_demoted, tier_of(rank_score_of(target)) );

   // Serving a round clears both the streak and the demotion -- the door back that needs no
   // action from the operator, and the one a mass outage depends on.
   produce_blocks(names.size() * slots_per_producer * 2);
   BOOST_REQUIRE_MESSAGE( !demoted(target),
      "serving rounds must clear a demotion while the producer still holds its slot" );
   BOOST_REQUIRE_EQUAL( 0u, missed_rounds_of(target) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( setscorecfg_bounds_every_field_it_accepts, producer_score_tester ) try {
   constexpr uint32_t snapshot_weight = sysiosystem::producer_rank::default_snapshot_weight_sec;
   constexpr uint32_t any_value       = std::numeric_limits<uint32_t>::max();

   // A round holds 12 slots, so a threshold above it can never be met: every fully served round
   // would count against the producer and the streak would demote the entire network.
   BOOST_REQUIRE_EQUAL(
      wasm_assert_msg("min_blocks_per_round cannot exceed the round size"),
      set_score_config(snapshot_weight, 3, 1, /*min_blocks_per_round=*/13) );
   // The boundary and the disabled spelling are both accepted.
   BOOST_REQUIRE_EQUAL( success(), set_score_config(snapshot_weight, 3, 1, 12) );
   BOOST_REQUIRE_EQUAL( success(), set_score_config(snapshot_weight, 3, 1, 0) );

   // A zero target would divide by zero in the snapshot factor.
   BOOST_REQUIRE_EQUAL(
      wasm_assert_msg("snapshot_target_attestations must be positive"),
      set_score_config(snapshot_weight, 3, /*snapshot_target=*/0) );

   // Weights, the miss penalty and the seniority base are seconds with no ceiling: every term
   // saturates instead.
   BOOST_REQUIRE_EQUAL( success(), set_score_config(any_value, 3, 1, 6, /*miss_penalty_sec=*/any_value,
                                                    /*seniority_base_sec=*/any_value, /*reserved_weight=*/any_value) );
   // Zero disables the penalty, and a zero base is accepted.
   BOOST_REQUIRE_EQUAL( success(), set_time_terms(snapshot_weight, 0, 0) );
} FC_LOG_AND_RETHROW()

// `rmvproducer` performs the same deactivation `unregprod` does, and was the one is_active path
// this work left unrescored. A removed producer that keeps its healthy-tier sort key is VISITED
// and skipped by every rank walk -- consuming a position and an examined-row budget slot -- for as
// long as nothing else happens to rescore it, which for a removed row is forever.
BOOST_FIXTURE_TEST_CASE( rmvproducer_sinks_the_key_and_consumes_the_credit, producer_score_tester ) try {
   auto names = setup_ranked_producers(5);
   trigger_reschedule();

   const auto target = names[1];
   // `setup_ranked_producers` seeds the bootstrapped backstop, not collateral-backed producers.
   BOOST_REQUIRE_EQUAL( tier_bootstrapped, tier_of(rank_score_of(target)) );

   BOOST_REQUIRE_EQUAL( success(), push_system_action(config::system_account_name, "rmvproducer"_n,
      mvo()("producer", target)) );
   produce_blocks(1);

   BOOST_REQUIRE_MESSAGE( tier_of(rank_score_of(target)) == tier_demoted,
      "a removed producer must sink immediately, or every walk keeps visiting a row it can never use" );
   BOOST_REQUIRE_EQUAL( 0u, get_producer_info(target)["snapshot_attestations"].as<uint32_t>() );
   // No position AT ALL, not merely the last one: `deactivate` clears `is_active`, and position is
   // counted over active rows only. The remaining producers close ranks over the gap.
   BOOST_REQUIRE_EQUAL( 0u, producer_rank_position(target) );
   for (uint32_t i = 0; i < names.size(); ++i) {
      if (names[i] == target) continue;
      BOOST_REQUIRE_GT( producer_rank_position(names[i]), 0u );
   }
} FC_LOG_AND_RETHROW()

// The OTHER door back, and the one no operator has to walk through: a demoted producer that is
// still in the active schedule recovers by producing a block.
//
// Demotion and rescheduling are separate events, and the schedule-size floor can hold the gap
// between them open indefinitely. Four producers here, one demoted, leaves three schedulable --
// below `min_schedule_size` -- so `update_ranked_producers` retains the last good schedule rather
// than publish a short one, and the demoted producer keeps its slot. That is the shape a mass
// outage takes: without this, those producers would produce indefinitely while `payepoch` skipped
// them, earning nothing until every operator pushed `regproducer` by hand.
BOOST_FIXTURE_TEST_CASE( producing_while_still_scheduled_clears_a_demotion, producer_score_tester ) try {
   auto names = setup_ranked_producers(4);
   trigger_reschedule();
   wait_for_active_schedule(names[2]);

   const auto target = names[2];
   for (uint32_t miss = 0; miss < 3; ++miss) skip_round_of(target);
   BOOST_REQUIRE( demoted(target) );
   BOOST_REQUIRE_EQUAL( tier_demoted, tier_of(rank_score_of(target)) );

   // The floor kept it in the schedule: three schedulable producers cannot replace four.
   trigger_reschedule();
   const auto schedule = active_schedule_names();
   BOOST_REQUIRE_MESSAGE(
      std::find(schedule.begin(), schedule.end(), target) != schedule.end(),
      "the demoted producer should still hold its slot under the schedule-size floor" );

   // Its window comes round and it produces. One block is proof of life, so the demotion and the
   // streak both clear and the key returns to the tier its standing earns.
   produce_blocks(names.size() * slots_per_producer + slots_per_producer);

   BOOST_REQUIRE( !demoted(target) );
   BOOST_REQUIRE_EQUAL( 0u, missed_rounds_of(target) );
   BOOST_REQUIRE_EQUAL( tier_bootstrapped, tier_of(rank_score_of(target)) );
} FC_LOG_AND_RETHROW()

// A voluntary park costs the producer its schedule slot and its rank position, but nothing else:
// its opreg status, bond, seniority and registration order are untouched, so it returns where it
// left.
BOOST_FIXTURE_TEST_CASE( unregprod_parks_without_touching_the_bond, producer_score_tester ) try {
   auto names = setup_collateralized_producers(5);
   trigger_reschedule();
   BOOST_REQUIRE( is_scheduled(names[0]) );
   const uint64_t before = rank_score_of(names[0]);

   BOOST_REQUIRE_EQUAL( success(),
      push_system_action(names[0], "unregprod"_n, mvo()("producer", names[0])) );
   // The park rescores at once: a parked row is not a live producer, so its key sinks to the
   // demoted tier where no walk visits it -- not left in the healthy tier until some unrelated
   // event happened to rescore it.
   BOOST_REQUIRE_EQUAL( tier_demoted, tier_of(rank_score_of(names[0])) );
   trigger_reschedule();

   BOOST_REQUIRE( !is_scheduled(names[0]) );
   BOOST_REQUIRE_EQUAL( 0u, producer_rank_position(names[0]) );   // consumes no position
   {
      const auto op = get_opreg_operator(names[0]);
      BOOST_REQUIRE_EQUAL( "OPERATOR_STATUS_ACTIVE", op["status"].as_string() );
   }

   BOOST_REQUIRE_EQUAL( success(), push_system_action(names[0], "regproducer"_n, mvo()
      ("producer", names[0])("producer_key", get_public_key(names[0], "active"))("url", "")("location", 0)) );
   BOOST_REQUIRE_EQUAL( tier_healthy, tier_of(rank_score_of(names[0])) );
   trigger_reschedule();

   BOOST_REQUIRE( is_scheduled(names[0]) );
   BOOST_REQUIRE_EQUAL( before, rank_score_of(names[0]) );        // same standing, same position
   BOOST_REQUIRE_EQUAL( 1u, producer_rank_position(names[0]) );
} FC_LOG_AND_RETHROW()

// A slash or a termination ends a producer's standing, and its rank key has to say so at once:
// opreg dispatches the same `processprod` notification it uses for balance changes, and the
// rescore sinks the key to the demoted tier in the same transaction. Before this, a slashed
// position-1 producer stayed first in the index -- skipped by every walk, but visited by every
// one of them -- until an unrelated event rescored it.
BOOST_FIXTURE_TEST_CASE( slash_and_termination_sink_the_key_at_once, producer_score_tester ) try {
   auto names = setup_collateralized_producers(5);
   for (const auto& p : names) BOOST_REQUIRE_EQUAL( tier_healthy, tier_of(rank_score_of(p)) );

   BOOST_REQUIRE_EQUAL( success(), slash_operator(names[4]) );
   BOOST_REQUIRE_EQUAL( tier_demoted, tier_of(rank_score_of(names[4])) );

   BOOST_REQUIRE_EQUAL( success(), terminate_operator(names[3]) );
   BOOST_REQUIRE_EQUAL( tier_demoted, tier_of(rank_score_of(names[3])) );

   // The others are untouched, and the two sunk rows now sort BEHIND every one of them in index
   // order (equal demoted keys fall back to name order), so a walk stops before reaching either.
   for (uint32_t i = 0; i < 3; ++i) BOOST_REQUIRE_EQUAL( tier_healthy, tier_of(rank_score_of(names[i])) );
   BOOST_REQUIRE_EQUAL( 3u, producer_rank_position(names[2]) );
   BOOST_REQUIRE_EQUAL( 4u, producer_rank_position(names[3]) );
   BOOST_REQUIRE_EQUAL( 5u, producer_rank_position(names[4]) );
} FC_LOG_AND_RETHROW()

// A producer row can outlive its opreg row after a settled termination is pruned. A later sweep
// must treat that missing cross-contract row as ineligible and complete rather than trapping the
// cursor on a lookup failure.
BOOST_FIXTURE_TEST_CASE( pruned_operator_row_stays_demoted_through_rescore_sweep,
                         producer_score_tester ) try {
   auto names = setup_collateralized_producers(5);
   const auto target = names[4];

   BOOST_REQUIRE_EQUAL(success(), terminate_operator(target));
   BOOST_REQUIRE_EQUAL(success(), set_producer_collateral(
      fc::variants{min_bond_mvo(collateral_chain, collateral_token, base_min_bond)},
      /*prune_delay_ms=*/1));
   produce_blocks(2);
   BOOST_REQUIRE_EQUAL(success(), prune_operators());
   BOOST_REQUIRE(get_opreg_operator(target).is_null());

   BOOST_REQUIRE_EQUAL(success(), set_score_config());
   BOOST_REQUIRE(rescore_pending());
   trigger_reschedule();

   BOOST_REQUIRE(!rescore_pending());
   BOOST_REQUIRE_EQUAL(tier_demoted, tier_of(rank_score_of(target)));
   BOOST_REQUIRE(!is_scheduled(target));
} FC_LOG_AND_RETHROW()

// Termination keeps a producer's counted blocks but credits its bond to its claim, and a new
// registration starts UNKNOWN with no bond, so the blocks are paid only once it bonds again.
BOOST_FIXTURE_TEST_CASE( terminated_producer_is_paid_held_blocks_once_bonded_again,
                         terminated_producer_tester ) try {
   const auto names  = setup_paid_producers();
   const auto target = names[0];
   BOOST_REQUIRE_EQUAL( success(), terminate_operator(target) );
   BOOST_REQUIRE( OperatorStatus::OPERATOR_STATUS_TERMINATED == operator_status(target) );
   const uint32_t held = unpaid_blocks_of(target);
   BOOST_REQUIRE_GT( held, 0u );
   assert_unpaid_payout(target);

   // Pull the returned bond and register again: the new registration holds no bond.
   const asset unclaimed = get_wire_balance(target);
   BOOST_REQUIRE_EQUAL( success(), claimremit(target) );
   BOOST_REQUIRE_EQUAL( static_cast<int64_t>(base_min_bond),
                        get_wire_balance(target).get_amount() - unclaimed.get_amount() );
   BOOST_REQUIRE_EQUAL( success(), regoperator(target) );
   BOOST_REQUIRE( OperatorStatus::OPERATOR_STATUS_UNKNOWN == operator_status(target) );
   cross_epoch_boundary();
   assert_unpaid_payout(target);

   // Bond again: the next payout pays every held block at that period's rate.
   BOOST_REQUIRE_EQUAL( success(), deposit_collateral(target, base_min_bond) );
   BOOST_REQUIRE( OperatorStatus::OPERATOR_STATUS_ACTIVE == operator_status(target) );
   cross_epoch_boundary();
   assert_payout_pays_held_blocks(names, target, held);
} FC_LOG_AND_RETHROW()

// A withdrawal queued before termination outlives it, and the queue is per account: it reserves part
// of the new registration's bond until it is cancelled.
BOOST_FIXTURE_TEST_CASE( stale_withdrawal_holds_back_a_rebonded_producer_until_cancelled,
                         terminated_producer_tester ) try {
   constexpr uint64_t stale_amount = base_min_bond / 2;   // any part of the bond
   const auto names  = setup_paid_producers();
   const auto target = names[0];
   BOOST_REQUIRE_EQUAL( success(), withdraw(target, stale_amount) );
   const uint64_t stale_request = last_withdraw_request_id();
   BOOST_REQUIRE_EQUAL( success(), terminate_operator(target) );
   BOOST_REQUIRE( withdraw_request_queued(stale_request) );
   const uint32_t held = unpaid_blocks_of(target);

   // Register and post the whole required bond at once, while the request is still queued.
   BOOST_REQUIRE_EQUAL( success(), regoperator(target) );
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(target, base_min_bond) );
   BOOST_REQUIRE( OperatorStatus::OPERATOR_STATUS_UNKNOWN == operator_status(target) );

   // Cancelling it frees the bond, and the next payout pays every held block.
   BOOST_REQUIRE_EQUAL( success(), cancelwtdw(target, stale_request) );
   BOOST_REQUIRE( !withdraw_request_queued(stale_request) );
   BOOST_REQUIRE( OperatorStatus::OPERATOR_STATUS_ACTIVE == operator_status(target) );
   assert_payout_pays_held_blocks(names, target, held);
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Seniority
// ---------------------------------------------------------------------------

/// Blocks in two rotations of a full schedule, which is also whole rotations of a two-producer one.
static constexpr uint32_t accrual_window_blocks = 2 * 21 * 12;

// A served round credits the rotation it ends, so seniority is wall-clock time in the schedule: the
// window credits each producer exactly the seconds it lasted, which is a day per day. The two cases
// below run the same window at both ends of the schedule size.
BOOST_FIXTURE_TEST_CASE( seniority_accrues_wall_clock_time_on_a_two_producer_schedule, producer_score_tester ) try {
   auto names = setup_ranked_producers(2);
   BOOST_REQUIRE_EQUAL( success(), set_producer_schedule(names) );
   wait_for_active_schedule_order(names);
   produce_blocks(names.size() * slots_per_producer);   // one rotation with a settled round cursor

   require_seniority_tracks_wall_clock(names, accrual_window_blocks);
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( seniority_accrues_wall_clock_time_on_a_full_schedule, producer_score_tester ) try {
   constexpr uint32_t scheduled_count = 21;   // max_producers
   auto names = setup_ranked_producers(scheduled_count);
   trigger_reschedule();
   wait_for_active_schedule_order(names);
   produce_blocks(names.size() * slots_per_producer);

   require_seniority_tracks_wall_clock(names, accrual_window_blocks);
} FC_LOG_AND_RETHROW()

// A membership change that also reverses the retained order hands the producers late in the old
// rotation a second round early in the new one. Seniority is credited only when pay counts a round,
// for the scheduled time since the previously counted one, so no rotation is credited twice: every
// credit lands with a newly counted round and is exactly the smaller of a rotation and that gap, the
// second rounds are produced but never counted, and no retained producer gains more than the
// scheduled time since the round counted before the change.
BOOST_FIXTURE_TEST_CASE( a_reorder_never_credits_a_rotation_twice, producer_score_tester ) try {
   constexpr uint32_t scheduled_count = 21;   // max_producers
   auto names = setup_ranked_producers(scheduled_count + 1);
   const auto standby = names.back();
   const auto leaving = names[scheduled_count - 1];
   const std::vector<account_name> before(names.begin(), names.begin() + scheduled_count);
   const std::vector<account_name> retained(names.begin(), names.begin() + scheduled_count - 1);
   std::vector<account_name> after(retained.rbegin(), retained.rend());
   after.insert(after.begin(), standby);

   for (uint32_t i = 0; i < scheduled_count; ++i) {
      BOOST_REQUIRE_EQUAL( success(), set_location(names[i], static_cast<uint16_t>(i + 1)) );
   }
   BOOST_REQUIRE_EQUAL( success(), set_location(standby, 0) );
   trigger_reschedule();
   wait_for_active_schedule_order(before);
   produce_blocks(scheduled_count * slots_per_producer);   // every producer credited

   // The reversed order applies when the set changes; until then the running order stands.
   for (uint32_t i = 0; i < retained.size(); ++i) {
      BOOST_REQUIRE_EQUAL( success(), set_location(retained[i], static_cast<uint16_t>(scheduled_count - i)) );
   }

   const uint64_t rotation_sec = scheduled_count * round_sec;
   std::map<account_name, uint32_t> start_round;
   std::map<account_name, uint64_t> start_service;
   std::map<account_name, uint32_t> credit_round;
   std::map<account_name, uint64_t> service;
   for (const auto& p : retained) {
      start_round[p]   = credit_round[p] = last_paid_round_of(p);
      start_service[p] = service[p]      = service_sec_of(p);
      BOOST_REQUIRE_GT( start_round[p], 0u );
   }
   std::map<account_name, uint32_t> seen_round = credit_round;
   uint32_t uncounted_rounds = 0;
   // At most one credit per producer lands between two checks, so each is checked on its own.
   const auto check_credits = [&] {
      for (const auto& p : retained) {
         const fc::variant info     = get_producer_info(p);
         const uint32_t round       = info["last_paid_round"].as<uint32_t>();
         const uint64_t now_service = info["service_sec"].as<uint64_t>();
         if (round == credit_round[p]) {
            BOOST_REQUIRE_EQUAL( service[p], now_service );
            continue;
         }
         const uint64_t gap = uint64_t{round - credit_round[p]} * round_sec;
         BOOST_REQUIRE_MESSAGE( now_service - service[p] == std::min(rotation_sec, gap),
            p.to_string() << " was credited " << now_service - service[p] << " s after a " << gap << " s gap" );
         credit_round[p] = round;
         service[p]      = now_service;
      }
      // A retained producer opening a round that pay did not count: a second round in one rotation.
      const account_name head = control->head().header().producer;
      const uint32_t round    = head_round();
      if (seen_round.count(head) && seen_round[head] != round) {
         seen_round[head] = round;
         if (credit_round[head] != round) ++uncounted_rounds;
      }
   };

   BOOST_REQUIRE_EQUAL( success(), terminate_operator(leaving) );
   check_credits();
   constexpr uint32_t max_blocks = 400;
   for (uint32_t produced = 0; produced < max_blocks && active_schedule_names() != after; ++produced) {
      produce_block();
      check_credits();
   }
   const auto schedule = active_schedule_names();
   BOOST_REQUIRE_EQUAL_COLLECTIONS(schedule.begin(), schedule.end(), after.begin(), after.end());
   for (uint32_t i = 0; i < 2 * scheduled_count * slots_per_producer; ++i) {
      produce_block();
      check_credits();
   }

   BOOST_REQUIRE_MESSAGE( uncounted_rounds > 0, "the reorder never gave a retained producer two rounds in one rotation" );
   const uint32_t end_round = head_round();
   for (const auto& p : retained) {
      BOOST_REQUIRE_LE( service_sec_of(p) - start_service[p], uint64_t{end_round - start_round[p]} * round_sec );
      BOOST_REQUIRE_EQUAL( 0u, missed_rounds_of(p) );
   }
} FC_LOG_AND_RETHROW()

// A credit is bounded by scheduled rounds, not by when the next producer's first block lands. Here
// `successor` skips the first half of its round every other rotation and still serves it, so the
// round of `steady` before it ends late on those rotations and early on the next. Seniority is
// credited when pay counts a round, at the producer's own first block, so every producer, `steady`
// included, still gains exactly a rotation per rotation, and nobody misses.
BOOST_FIXTURE_TEST_CASE( a_late_successor_costs_no_seniority, producer_score_tester ) try {
   constexpr uint32_t scheduled_count = 21;   // max_producers
   constexpr uint32_t rotations       = 4;   // two skipped-and-on-time cycles
   constexpr uint32_t skipped_slots   = slots_per_producer / 2;   // leaves min_blocks_per_round
   auto names = setup_ranked_producers(scheduled_count);
   trigger_reschedule();
   wait_for_active_schedule_order(names);
   produce_blocks(scheduled_count * slots_per_producer);   // every producer credited
   const auto steady    = names[5];
   const auto successor = names[6];

   // Measured between the same point of two rotations: the last slot of `steady`'s round.
   advance_to_round_before(successor);
   BOOST_REQUIRE( control->head().header().producer == steady );
   const uint32_t start_slot = control->head().header().timestamp.slot;
   std::map<account_name, uint64_t> start_service;
   for (const auto& p : names) start_service[p] = service_sec_of(p);

   for (uint32_t rotation = 0; rotation < rotations; ++rotation) {
      if (rotation % 2 == 0) {
         // From `steady`'s last slot: +1 enters `successor`'s round, and the skipped slots follow.
         produce_block(fc::milliseconds(int64_t(config::block_interval_ms) * (skipped_slots + 1)));
         BOOST_REQUIRE( control->head().header().producer == successor );
      }
      produce_blocks(1);
      advance_to_round_before(successor);
   }

   const uint64_t rotation_sec = scheduled_count * round_sec;
   BOOST_REQUIRE_EQUAL( rotations * rotation_sec, elapsed_sec(start_slot, control->head().header().timestamp.slot) );
   for (const auto& p : names) {
      BOOST_REQUIRE_MESSAGE( service_sec_of(p) - start_service[p] == rotations * rotation_sec,
         p.to_string() << " gained " << service_sec_of(p) - start_service[p] << " s in "
                       << rotations * rotation_sec << " s" );
      BOOST_REQUIRE_EQUAL( 0u, missed_rounds_of(p) );
   }
} FC_LOG_AND_RETHROW()

// `onblock` keeps its round and ranking state in `prodstate`, so rounds and schedule rebuilds never
// rewrite `global` and its blockchain parameters. `setram`, one of that row's own writers, creates it
// first so there is a stored row to compare.
BOOST_FIXTURE_TEST_CASE( rounds_never_rewrite_the_global_row, producer_score_tester ) try {
   constexpr uint64_t raised_max_ram_size = 64ull * 1024 * 1024 * 1024 + 1024;   // above the default
   auto names = setup_ranked_producers(5);
   BOOST_REQUIRE_EQUAL( success(), push_system_action(config::system_account_name, "setram"_n, mvo()
      ("max_ram_size", raised_max_ram_size)) );
   const vector<char> global_before = global_row();
   BOOST_REQUIRE( !global_before.empty() );
   const fc::variant state_before = get_producer_state();
   BOOST_REQUIRE( !state_before.is_null() );

   trigger_reschedule();
   wait_for_active_schedule_order(names);
   produce_blocks(names.size() * slots_per_producer * 2);

   BOOST_REQUIRE( global_row() == global_before );
   const fc::variant state_after = get_producer_state();
   BOOST_REQUIRE_GT( state_after["round_start_block"].as<uint32_t>(), state_before["round_start_block"].as<uint32_t>() );
   BOOST_REQUIRE_GT( state_after["last_producer_schedule_update"].as<block_timestamp_type>().slot,
                     state_before["last_producer_schedule_update"].as<block_timestamp_type>().slot );
   BOOST_REQUIRE_EQUAL( names.size(), state_after["last_producer_schedule_size"].as<uint32_t>() );
   const auto& schedule = control->active_producers().producers;
   BOOST_REQUIRE( std::any_of(schedule.begin(), schedule.end(), [&](const auto& p) {
      return p.producer_name == state_after["last_producer"].as<account_name>(); }) );
} FC_LOG_AND_RETHROW()

// A standby at multiple k_s passes an incumbent at k_i with seniority S only when
// k_s x B > k_i x (S + B). With an hour each of base and incumbent seniority at 1x the standby needs
// more than 2x: 1.99x stays behind, 2.01x passes. A miss first shows the multiple scaling the penalty.
BOOST_FIXTURE_TEST_CASE( a_standby_passes_an_incumbent_only_past_the_threshold, producer_score_tester ) try {
   using sysiosystem::producer_rank::seniority_quantum_sec;
   constexpr uint32_t base_sec     = seniority_quantum_sec;
   constexpr uint32_t miss_penalty = seniority_quantum_sec;
   constexpr uint64_t percent      = 100;

   auto names = setup_collateralized_producers(6);
   const std::vector<account_name> incumbents(names.begin(), names.begin() + 5);
   const auto standby = names[5];
   BOOST_REQUIRE_EQUAL( success(), push_system_action(standby, "unregprod"_n, mvo()("producer", standby)) );
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(incumbents[1], base_min_bond) );   // 2x
   BOOST_REQUIRE_EQUAL( success(), set_time_terms(sysiosystem::producer_rank::default_snapshot_weight_sec,
                                                  miss_penalty, base_sec) );
   trigger_reschedule();
   wait_for_active_schedule_order(incumbents);

   const auto min_service = [&] {
      uint64_t lowest = std::numeric_limits<uint64_t>::max();
      for (const auto& p : incumbents) lowest = std::min(lowest, service_sec_of(p));
      return lowest;
   };
   while (min_service() < seniority_quantum_sec) produce_blocks(incumbents.size() * slots_per_producer);
   const uint64_t incumbent_composite = expected_composite(one_x, seniority_quantum_sec + base_sec);
   BOOST_REQUIRE_EQUAL( incumbent_composite, composite_of(rank_score_of(incumbents[0])) );
   BOOST_REQUIRE_EQUAL( expected_composite(2 * one_x, seniority_quantum_sec + base_sec),
                        composite_of(rank_score_of(incumbents[1])) );

   // A miss costs the multiple times the penalty: 2x one hour.
   skip_round_of(incumbents[1]);
   BOOST_REQUIRE_EQUAL( expected_composite(2 * one_x, base_sec), composite_of(rank_score_of(incumbents[1])) );

   // The standby returns with no seniority at 1.99x: short of 2x, it stays behind.
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(standby, base_min_bond * 99 / percent) );
   BOOST_REQUIRE_EQUAL( success(), push_regproducer(standby) );
   BOOST_REQUIRE_EQUAL( expected_composite(199, base_sec), composite_of(rank_score_of(standby)) );
   BOOST_REQUIRE_GT( rank_score_of(standby), rank_score_of(incumbents[0]) );

   // At 2.01x it passes.
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(standby, base_min_bond * 2 / percent) );
   BOOST_REQUIRE_EQUAL( expected_composite(201, base_sec), composite_of(rank_score_of(standby)) );
   BOOST_REQUIRE_LT( rank_score_of(standby), rank_score_of(incumbents[0]) );
} FC_LOG_AND_RETHROW()

// An unserved round subtracts the penalty exactly and floors at zero. The first miss runs with the
// penalty off, which pins the seniority the penalized misses start from.
BOOST_FIXTURE_TEST_CASE( an_unserved_round_costs_the_miss_penalty_floored_at_zero, producer_score_tester ) try {
   auto names = setup_ranked_producers(5);
   trigger_reschedule();
   wait_for_active_schedule(names[2]);
   const auto target = names[2];

   BOOST_REQUIRE_EQUAL( success(), set_miss_penalty(0) );
   produce_blocks(names.size() * slots_per_producer * 2);
   skip_round_of(target);
   const uint64_t accrued = service_sec_of(target);
   BOOST_REQUIRE_GT( accrued, 1u );
   BOOST_REQUIRE_EQUAL( 1u, missed_rounds_of(target) );

   BOOST_REQUIRE_EQUAL( success(), set_miss_penalty(static_cast<uint32_t>(accrued - 1)) );
   skip_round_of(target);
   BOOST_REQUIRE_EQUAL( 1u, service_sec_of(target) );

   skip_round_of(target);
   BOOST_REQUIRE_EQUAL( 0u, service_sec_of(target) );
   BOOST_REQUIRE_EQUAL( 3u, missed_rounds_of(target) );
   BOOST_REQUIRE( demoted(target) );
} FC_LOG_AND_RETHROW()

// Seniority scores in whole hours, so the rounds inside an hour leave the key alone, the round that
// crosses it moves the key by exactly the hour, and a miss moves it at once.
BOOST_FIXTURE_TEST_CASE( seniority_moves_the_key_only_at_whole_hours, producer_score_tester ) try {
   using sysiosystem::producer_rank::seniority_quantum_sec;
   auto names = setup_ranked_producers(5);
   trigger_reschedule();
   wait_for_active_schedule(names[2]);
   const auto target = names[2];
   const uint64_t registration_seq = registration_seq_of(target);
   const uint64_t start_key = rank_score_of(target);
   BOOST_REQUIRE_EQUAL( expected_key(tier_bootstrapped, expected_composite(one_x, default_base_sec), registration_seq),
                        start_key );

   const uint64_t rotation_sec = names.size() * round_sec;
   while (service_sec_of(target) + rotation_sec < seniority_quantum_sec) {
      produce_blocks(names.size() * slots_per_producer);
      BOOST_REQUIRE_EQUAL( start_key, rank_score_of(target) );
   }
   while (service_sec_of(target) < seniority_quantum_sec) {
      BOOST_REQUIRE_EQUAL( start_key, rank_score_of(target) );
      produce_blocks(1);
   }
   BOOST_REQUIRE_EQUAL( expected_key(tier_bootstrapped,
                                     expected_composite(one_x, seniority_quantum_sec + default_base_sec),
                                     registration_seq),
                        rank_score_of(target) );

   // The default penalty is a week, so one miss takes the hour back.
   skip_round_of(target);
   BOOST_REQUIRE_EQUAL( 0u, service_sec_of(target) );
   BOOST_REQUIRE_EQUAL( start_key, rank_score_of(target) );
} FC_LOG_AND_RETHROW()

// Equal composites order by registration, not by account name: registered in reverse name order,
// the producers rank in reverse name order. Registering again keeps the order.
BOOST_FIXTURE_TEST_CASE( equal_seniority_ranks_the_earlier_registration_first, producer_score_tester ) try {
   auto names = producer_names(5);
   create_producer_accounts(names);
   for (const auto& p : names) {
      BOOST_REQUIRE_EQUAL( success(), register_operator(p, OperatorType::OPERATOR_TYPE_PRODUCER, true) );
   }
   const std::vector<account_name> registration_order(names.rbegin(), names.rend());
   const uint64_t first_seq = last_registration_seq() + 1;
   for (const auto& p : registration_order) BOOST_REQUIRE_EQUAL( success(), push_regproducer(p) );
   register_finalizer_keys(names, names.size());
   produce_blocks(1);

   const uint64_t composite = composite_of(rank_score_of(registration_order.front()));
   for (uint32_t i = 0; i < registration_order.size(); ++i) {
      const auto& p = registration_order[i];
      BOOST_REQUIRE_EQUAL( first_seq + i, registration_seq_of(p) );
      BOOST_REQUIRE_EQUAL( composite, composite_of(rank_score_of(p)) );
      BOOST_REQUIRE_EQUAL( i + 1, producer_rank_position(p) );
   }

   BOOST_REQUIRE_EQUAL( success(), push_regproducer(registration_order.front()) );
   BOOST_REQUIRE_EQUAL( first_seq, registration_seq_of(registration_order.front()) );
   BOOST_REQUIRE_EQUAL( first_seq + names.size() - 1, last_registration_seq() );
} FC_LOG_AND_RETHROW()

// A termination or a slash ends the registration: seniority and registration order reset at once,
// and the producer accrues nothing while it still holds a slot. A terminated operator that returns
// takes a fresh order behind every producer already registered.
BOOST_FIXTURE_TEST_CASE( termination_and_slash_reset_seniority_and_registration_order,
                         terminated_producer_tester ) try {
   auto names = setup_collateralized_producers(5);
   trigger_reschedule();
   wait_for_active_schedule(names[4]);
   produce_blocks(names.size() * slots_per_producer * 2);
   std::map<account_name, uint64_t> registration_seqs;
   for (const auto& p : names) {
      BOOST_REQUIRE_GT( service_sec_of(p), 0u );
      registration_seqs[p] = registration_seq_of(p);
      BOOST_REQUIRE_GT( registration_seqs[p], 0u );
   }

   const auto terminated = names[3];
   const auto slashed    = names[4];
   BOOST_REQUIRE_EQUAL( success(), terminate_operator(terminated) );
   BOOST_REQUIRE_EQUAL( success(), slash_operator(slashed) );
   // A rotation in which both may still hold their slots.
   produce_blocks(names.size() * slots_per_producer);
   for (const auto& p : {terminated, slashed}) {
      BOOST_REQUIRE_EQUAL( 0u, service_sec_of(p) );
      BOOST_REQUIRE_EQUAL( 0u, registration_seq_of(p) );
      BOOST_REQUIRE_EQUAL( tier_demoted, tier_of(rank_score_of(p)) );
   }
   for (uint32_t i = 0; i < 3; ++i) {
      BOOST_REQUIRE_GT( service_sec_of(names[i]), 0u );
      BOOST_REQUIRE_EQUAL( registration_seqs[names[i]], registration_seq_of(names[i]) );
   }

   BOOST_REQUIRE_EQUAL( success(), regoperator(terminated) );
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(terminated, base_min_bond) );
   BOOST_REQUIRE( OperatorStatus::OPERATOR_STATUS_ACTIVE == operator_status(terminated) );
   const uint64_t next_seq = last_registration_seq() + 1;
   BOOST_REQUIRE_EQUAL( success(), push_regproducer(terminated) );
   BOOST_REQUIRE_EQUAL( next_seq, registration_seq_of(terminated) );
   BOOST_REQUIRE_EQUAL( tier_healthy, tier_of(rank_score_of(terminated)) );
   BOOST_REQUIRE_EQUAL( 4u, producer_rank_position(terminated) );
} FC_LOG_AND_RETHROW()

// Full snapshot credit separates producers of equal seniority and does not overtake one with as much
// more seniority as it is worth, and a miss costs the multiple times the penalty. Scaled down from the
// defaults (three days of credit, a week of penalty) to an hour each, so an hour of accrual shows it;
// these bootstrapped producers score at 1x.
BOOST_FIXTURE_TEST_CASE( snapshot_credit_breaks_seniority_ties_but_not_more_seniority, producer_score_tester ) try {
   using sysiosystem::producer_rank::seniority_quantum_sec;
   constexpr uint32_t snapshot_weight = seniority_quantum_sec;
   constexpr uint32_t miss_penalty    = seniority_quantum_sec;

   auto names = setup_ranked_producers(6);
   const std::vector<account_name> veterans(names.begin(), names.begin() + 5);
   const auto newcomer = names[5];
   // Parked before any schedule is published, so it accrues nothing while the veterans serve.
   BOOST_REQUIRE_EQUAL( success(), push_system_action(newcomer, "unregprod"_n, mvo()("producer", newcomer)) );
   BOOST_REQUIRE_EQUAL( success(), set_time_terms(snapshot_weight, miss_penalty, default_base_sec) );
   trigger_reschedule();
   wait_for_active_schedule_order(veterans);

   const auto min_service = [&] {
      uint64_t lowest = std::numeric_limits<uint64_t>::max();
      for (const auto& p : veterans) lowest = std::min(lowest, service_sec_of(p));
      return lowest;
   };
   while (min_service() < seniority_quantum_sec) produce_blocks(veterans.size() * slots_per_producer);
   const uint64_t veteran_composite = expected_composite(one_x, seniority_quantum_sec + default_base_sec);
   for (const auto& p : veterans) BOOST_REQUIRE_EQUAL( veteran_composite, composite_of(rank_score_of(p)) );

   // The newcomer returns with no seniority. Full credit brings it level with the veterans, who stay
   // ahead on registration order.
   BOOST_REQUIRE_EQUAL( success(), push_regproducer(newcomer) );
   credit_snapshot_attestation(newcomer);
   BOOST_REQUIRE_EQUAL( veteran_composite, composite_of(rank_score_of(newcomer)) );
   BOOST_REQUIRE_EQUAL( names.size(), producer_rank_position(newcomer) );

   // Among equal veterans, full credit moves the second registration ahead of the first.
   credit_snapshot_attestation(names[1]);
   const uint64_t credited = expected_composite(one_x, seniority_quantum_sec + snapshot_weight + default_base_sec);
   BOOST_REQUIRE_EQUAL( credited, composite_of(rank_score_of(names[1])) );
   BOOST_REQUIRE_EQUAL( 1u, producer_rank_position(names[1]) );
   BOOST_REQUIRE_EQUAL( 2u, producer_rank_position(names[0]) );

   // One miss costs 1x the hour penalty and keeps the credit.
   wait_for_active_schedule(newcomer);
   skip_round_of(names[1]);
   BOOST_REQUIRE_EQUAL( credited - expected_composite(one_x, miss_penalty), composite_of(rank_score_of(names[1])) );
   BOOST_REQUIRE_EQUAL( 2u, producer_rank_position(names[1]) );
   BOOST_REQUIRE_EQUAL( names.size(), producer_rank_position(newcomer) );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Position versus index slot
// ---------------------------------------------------------------------------

// A producer with a bond but no active finalizer key can never be scheduled -- it could not take
// part in finality -- so it must not sit in a tier the rank walks traverse. Admission is already
// collateral-gated, but a collateral-backed account can still omit its finalizer key; sinking that
// row keeps schedule rebuilds and inline epoch payouts from traversing unusable candidates.
//
// Peer discovery is deliberately NOT affected, and that ordering is load-bearing: it seeds from the
// active schedule before it ranks anything, so a producer scheduled through `setprods` without a
// finalizer key stays reachable by BP gossip. See `getpeerkeys_returns_every_scheduled_producer`.
BOOST_FIXTURE_TEST_CASE( a_bonded_producer_without_a_finalizer_key_holds_no_rank, producer_score_tester ) try {
   auto names = setup_collateralized_producers(5);

   // Bonded exactly like the others and ACTIVE before registration, but never `regfinkey`.
   const auto keyless = producer_name_at(5);
   create_producer_accounts({keyless});
   BOOST_REQUIRE_EQUAL( success(),
      register_operator(keyless, OperatorType::OPERATOR_TYPE_PRODUCER, false) );
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(keyless, base_min_bond * 10) );
   BOOST_REQUIRE_EQUAL( success(), push_system_action(keyless, "regproducer"_n, mvo()
      ("producer", keyless)("producer_key", get_public_key(keyless, "active"))("url", "")("location", 0)) );
   produce_blocks(1);

   // Ten times the bond of anyone else buys it nothing: without a key it cannot be scheduled, so
   // it sorts behind every producer that can be.
   {
      const auto op = get_opreg_operator(keyless);
      BOOST_REQUIRE_EQUAL( "OPERATOR_STATUS_ACTIVE", op["status"].as_string() );
   }
   BOOST_REQUIRE_EQUAL( tier_demoted, tier_of(rank_score_of(keyless)) );
   for (uint32_t i = 0; i < names.size(); ++i) {
      BOOST_REQUIRE_EQUAL( i + 1, producer_rank_position(names[i]) );
   }

   trigger_reschedule();
   BOOST_REQUIRE( !is_scheduled(keyless) );
   BOOST_REQUIRE(  is_scheduled(names[0]) );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( unbonded_account_cannot_allocate_a_producer_row, producer_score_tester ) try {
   auto names = setup_collateralized_producers(5);

   // A self-authorized caller that never bonded cannot consume system RAM or an index slot.
   const auto squatter = producer_name_at(5);
   create_producer_accounts({squatter});
   BOOST_REQUIRE_EQUAL(
      success(), register_operator(squatter, OperatorType::OPERATOR_TYPE_PRODUCER, false));
   BOOST_REQUIRE_EQUAL(
      "OPERATOR_STATUS_UNKNOWN", get_opreg_operator(squatter)["status"].as_string());
   BOOST_REQUIRE_EQUAL(
      wasm_assert_msg("producer operator is not eligible for admission"),
      push_system_action(squatter, "regproducer"_n, mvo()
         ("producer", squatter)("producer_key", get_public_key(squatter, "active"))("url", "")("location", 0)) );
   produce_blocks(1);

   BOOST_REQUIRE(get_producer_info(squatter).is_null());
   BOOST_REQUIRE_EQUAL( 0u, producer_rank_position(squatter) );
   for (uint32_t i = 0; i < names.size(); ++i) {
      BOOST_REQUIRE_EQUAL( i + 1, producer_rank_position(names[i]) );
   }

   trigger_reschedule();
   BOOST_REQUIRE( !is_scheduled(squatter) );
   BOOST_REQUIRE(  is_scheduled(names[0]) );
} FC_LOG_AND_RETHROW()

// setconfig does not rewrite stored operator statuses. Registration must use the live requirement,
// not accept an ACTIVE value earned under an older, lower collateral minimum.
BOOST_FIXTURE_TEST_CASE( stale_active_status_cannot_bypass_raised_collateral_minimum, producer_score_tester ) try {
   auto names = setup_collateralized_producers(5);
   const auto producer = names[0];

   BOOST_REQUIRE_EQUAL(success(),
      push_system_action(producer, "unregprod"_n, mvo()("producer", producer)));
   BOOST_REQUIRE_EQUAL(success(), set_single_pair_collateral(base_min_bond * 2));
   BOOST_REQUIRE_EQUAL(
      "OPERATOR_STATUS_ACTIVE", get_opreg_operator(producer)["status"].as_string());

   BOOST_REQUIRE_EQUAL(
      wasm_assert_msg("producer operator is not eligible for admission"),
      push_system_action(producer, "regproducer"_n, mvo()
         ("producer", producer)
         ("producer_key", get_public_key(producer, "active"))
         ("url", "")
         ("location", 0)) );
   BOOST_REQUIRE(!get_producer_info(producer)["is_active"].as<bool>());

   BOOST_REQUIRE_EQUAL(success(), credit_collateral(producer, base_min_bond));
   BOOST_REQUIRE_EQUAL(success(), push_system_action(producer, "regproducer"_n, mvo()
      ("producer", producer)
      ("producer_key", get_public_key(producer, "active"))
      ("url", "")
      ("location", 0)) );
   BOOST_REQUIRE(get_producer_info(producer)["is_active"].as<bool>());
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Collateralising a bootstrap
// ---------------------------------------------------------------------------

// A bootstrapped operator is ACTIVE by fiat and bypasses `meets_role_min` entirely, so collateral
// credited to one could never affect its eligibility -- the deposit would land in a balance that
// does nothing. `depositinle` already refused it; the WIRE-direct `deposit` now does too. There is
// deliberately no way to collateralise a bootstrap: an operator who wants one registers a new
// account.
BOOST_FIXTURE_TEST_CASE( deposit_rejects_a_bootstrapped_operator, producer_score_tester ) try {
   auto names = setup_ranked_producers(1);

   BOOST_REQUIRE_EQUAL( wasm_assert_msg("bootstrapped operators cannot deposit collateral"),
      push_opreg_action(names[0], "deposit"_n, mvo()("account", names[0])("token_code", "WIRE")
                                                     ("amount", uint64_t{1'000})) );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Saturation
// ---------------------------------------------------------------------------

// The collateral factor is UNCAPPED by policy, so a large enough bond runs it to the composite's
// bit budget; the weight multiply and the composite sum then saturate rather than wrap. A wrap
// would drop the best-bonded producer to the bottom of the index -- exactly what the uint128
// intermediate exists to prevent. Two producers past the ceiling must tie, and both must still
// outrank a producer at exactly the minimum.
BOOST_FIXTURE_TEST_CASE( collateral_factor_saturates_at_the_bit_budget, producer_score_tester ) try {
   // A minimum bond of 1 makes the ratio the raw deposit times score_scale, so a deposit of 1e15
   // is a multiple of 1e17 hundredths: times the week-long base it is far past the 2^40 composite
   // ceiling, and twice the deposit runs the ratio itself past uint64.
   constexpr uint64_t unit_min_bond   = 1;
   constexpr uint64_t saturating_bond = 1'000'000'000'000'000ULL;

   BOOST_REQUIRE_EQUAL( success(), set_single_pair_collateral(unit_min_bond) );
   produce_blocks(1);

   auto names = producer_names(3);
   create_producer_accounts(names);
   for (auto& p : names) {
      BOOST_REQUIRE_EQUAL( success(), register_operator(p, OperatorType::OPERATOR_TYPE_PRODUCER, false) );
   }
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(names[0], saturating_bond) );
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(names[1], saturating_bond * 2) );
   BOOST_REQUIRE_EQUAL( success(), credit_collateral(names[2], unit_min_bond) );
   produce_blocks(1);
   for (auto& p : names) {
      BOOST_REQUIRE_EQUAL( success(), push_system_action(p, "regproducer"_n, mvo()
         ("producer", p)("producer_key", get_public_key(p, "active"))("url", "")("location", 0)) );
   }
   register_finalizer_keys(names, 3);
   produce_blocks(1);

   for (const auto& p : names) {
      BOOST_REQUIRE_EQUAL( tier_healthy, tier_of(rank_score_of(p)) );
   }
   // Past the ceiling, twice the bond buys nothing: the two saturated composites are identical...
   BOOST_REQUIRE_EQUAL( sysiosystem::producer_rank::composite_max, composite_of(rank_score_of(names[0])) );
   BOOST_REQUIRE_EQUAL( sysiosystem::producer_rank::composite_max, composite_of(rank_score_of(names[1])) );
   // ...and neither wrapped: both still sort ahead of the producer at exactly the minimum.
   BOOST_REQUIRE_EQUAL( expected_composite(one_x, default_base_sec), composite_of(rank_score_of(names[2])) );
   BOOST_REQUIRE_LT( rank_score_of(names[0]), rank_score_of(names[2]) );
   BOOST_REQUIRE_EQUAL( 1u, producer_rank_position(names[0]) );   // equal composites: registration order
   BOOST_REQUIRE_EQUAL( 2u, producer_rank_position(names[1]) );
   BOOST_REQUIRE_EQUAL( 3u, producer_rank_position(names[2]) );

   // An extreme time term, the largest seniority base, is exact at 1x and still saturates, without
   // wrapping, at the extreme multiple.
   constexpr uint32_t extreme_base_sec = std::numeric_limits<uint32_t>::max();
   BOOST_REQUIRE_EQUAL( success(),
      set_time_terms(sysiosystem::producer_rank::default_snapshot_weight_sec,
                     sysiosystem::producer_rank::default_miss_penalty_sec, extreme_base_sec) );
   trigger_reschedule();
   BOOST_REQUIRE_EQUAL( expected_composite(one_x, extreme_base_sec), composite_of(rank_score_of(names[2])) );
   BOOST_REQUIRE_EQUAL( sysiosystem::producer_rank::composite_max, composite_of(rank_score_of(names[0])) );
   BOOST_REQUIRE_EQUAL( 1u, producer_rank_position(names[0]) );
   BOOST_REQUIRE_EQUAL( 3u, producer_rank_position(names[2]) );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Displacement at the schedule boundary
// ---------------------------------------------------------------------------

// The bootstrapped tier is a BACKSTOP: with max_producers collateralised producers ahead of it a
// bootstrap holds position 22 and no schedule slot, yet stays ACTIVE and eligible. The moment a
// collateralised producer leaves it moves into the schedule, and the moment one returns it yields
// the slot again -- with no governance action anywhere.
BOOST_FIXTURE_TEST_CASE( collateralised_producers_displace_the_bootstrap_at_the_boundary, producer_score_tester ) try {
   constexpr uint32_t collateralised_count = 21;   // max_producers
   static_assert( collateralised_count == 21, "this test pins the 21/22 schedule boundary" );

   BOOST_REQUIRE_EQUAL( success(), set_single_pair_collateral() );
   produce_blocks(1);

   // One roster: 21 collateralised producers plus the bootstrap, keyed in ONE call so the node
   // holds every finalizer key any proposed policy can carry.
   auto names = producer_names(collateralised_count + 1);
   const auto bootstrap = names.back();
   create_producer_accounts(names);
   for (uint32_t i = 0; i < collateralised_count; ++i) {
      BOOST_REQUIRE_EQUAL( success(), register_operator(names[i], OperatorType::OPERATOR_TYPE_PRODUCER, false) );
      BOOST_REQUIRE_EQUAL( success(), credit_collateral(names[i], base_min_bond) );
   }
   BOOST_REQUIRE_EQUAL( success(), register_operator(bootstrap, OperatorType::OPERATOR_TYPE_PRODUCER, true) );
   produce_blocks(1);
   for (auto& p : names) {
      BOOST_REQUIRE_EQUAL( success(), push_system_action(p, "regproducer"_n, mvo()
         ("producer", p)("producer_key", get_public_key(p, "active"))("url", "")("location", 0)) );
   }
   register_finalizer_keys(names, collateralised_count + 1);
   produce_blocks(1);

   // Position 22: outside the schedule, but ACTIVE and holding a rank position.
   trigger_reschedule();
   BOOST_REQUIRE_EQUAL( tier_bootstrapped, tier_of(rank_score_of(bootstrap)) );
   BOOST_REQUIRE_EQUAL( collateralised_count + 1, producer_rank_position(bootstrap) );
   BOOST_REQUIRE( !is_scheduled(bootstrap) );
   BOOST_REQUIRE(  is_scheduled(names[0]) );
   BOOST_REQUIRE_EQUAL( "OPERATOR_STATUS_ACTIVE", get_opreg_operator(bootstrap)["status"].as_string() );

   // A collateralised producer parks: the bootstrap moves up into the schedule.
   BOOST_REQUIRE_EQUAL( success(),
      push_system_action(names[0], "unregprod"_n, mvo()("producer", names[0])) );
   trigger_reschedule();
   BOOST_REQUIRE_EQUAL( collateralised_count, producer_rank_position(bootstrap) );
   BOOST_REQUIRE(  is_scheduled(bootstrap) );
   BOOST_REQUIRE( !is_scheduled(names[0]) );

   // It returns: the bootstrap yields the slot again, and is still ACTIVE for the next time.
   BOOST_REQUIRE_EQUAL( success(), push_system_action(names[0], "regproducer"_n, mvo()
      ("producer", names[0])("producer_key", get_public_key(names[0], "active"))("url", "")("location", 0)) );
   trigger_reschedule();
   BOOST_REQUIRE_EQUAL( collateralised_count + 1, producer_rank_position(bootstrap) );
   BOOST_REQUIRE( !is_scheduled(bootstrap) );
   BOOST_REQUIRE(  is_scheduled(names[0]) );
   BOOST_REQUIRE_EQUAL( "OPERATOR_STATUS_ACTIVE", get_opreg_operator(bootstrap)["status"].as_string() );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Schedule order
// ---------------------------------------------------------------------------

// A new set of scheduled producers takes its rounds in ascending `location`, account name breaking
// ties.
BOOST_FIXTURE_TEST_CASE( a_new_schedule_runs_in_location_order, producer_score_tester ) try {
   auto names = setup_ranked_producers(5);   // producera..producere, every one at location 0

   // producerb and producerd tie at 100; the field's full range is usable.
   const std::vector<uint16_t> locations = { std::numeric_limits<uint16_t>::max(), 100, 200, 100, 0 };
   for (uint32_t i = 0; i < names.size(); ++i) {
      BOOST_REQUIRE_EQUAL( success(), set_location(names[i], locations[i]) );
   }
   trigger_reschedule();
   wait_for_active_schedule_order({ names[4], names[1], names[3], names[2], names[0] });
} FC_LOG_AND_RETHROW()

// The set already producing keeps its order through any number of location changes: a reorder alone
// would reassign rounds at activation, handing one producer two in a row and skipping miss
// attribution. The new locations apply when the set next changes.
BOOST_FIXTURE_TEST_CASE( a_location_change_alone_never_reorders_the_schedule, producer_score_tester ) try {
   auto names = setup_ranked_producers(5);   // producera..producere, every one at location 0
   trigger_reschedule();
   wait_for_active_schedule_order(names);
   const auto version = control->active_producers().version;

   const std::vector<std::vector<uint16_t>> moves = {
      { 5, 4, 3, 2, 1 },   // reverse the order
      { 3, 4, 0, 1, 2 },   // then rotate it to start at producerc
   };
   for (const auto& locations : moves) {
      for (uint32_t i = 0; i < names.size(); ++i) {
         BOOST_REQUIRE_EQUAL( success(), set_location(names[i], locations[i]) );
      }
      trigger_reschedule();
      produce_blocks(3 * slots_per_producer);   // time for any proposal to activate
      BOOST_REQUIRE_EQUAL( version, control->active_producers().version );
      const auto schedule = active_schedule_names();
      BOOST_REQUIRE_EQUAL_COLLECTIONS(schedule.begin(), schedule.end(), names.begin(), names.end());
   }

   // Terminating producera changes the set; the four left run in their latest location order.
   BOOST_REQUIRE_EQUAL( success(), terminate_operator(names[0]) );
   trigger_reschedule();
   wait_for_active_schedule_order({ names[2], names[3], names[4], names[1] });
} FC_LOG_AND_RETHROW()

// Location orders the producers rank selected and never selects them: the producer at position 22
// takes the lowest location of all and still holds its position and no slot.
BOOST_FIXTURE_TEST_CASE( location_never_selects_a_standby_into_the_schedule, producer_score_tester ) try {
   constexpr uint32_t scheduled_count = 21;   // max_producers
   auto names = setup_ranked_producers(scheduled_count + 1);
   const auto standby = names.back();

   // Reverse the name order across the ranked 21; the standby goes to the front of the line.
   for (uint32_t i = 0; i < scheduled_count; ++i) {
      BOOST_REQUIRE_EQUAL( success(), set_location(names[i], static_cast<uint16_t>(scheduled_count - i)) );
   }
   BOOST_REQUIRE_EQUAL( success(), set_location(standby, 0) );
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL( scheduled_count + 1, producer_rank_position(standby) );

   trigger_reschedule();
   const std::vector<account_name> by_location(names.rbegin() + 1, names.rend());   // produceru..producera
   wait_for_active_schedule_order(by_location);
   BOOST_REQUIRE( !is_scheduled(standby) );
   BOOST_REQUIRE_EQUAL( scheduled_count + 1, producer_rank_position(standby) );
} FC_LOG_AND_RETHROW()

// A switch can hand a producer a second round inside one rotation; only one round per rotation is
// paid. Replacing the last producer with a standby that sorts first moves everyone one slot later,
// so the producer just before the switch point produces again right after it. The switch charges
// no retained producer a missed round either.
BOOST_FIXTURE_TEST_CASE( a_switch_never_pays_a_second_round_in_one_rotation, producer_score_tester ) try {
   constexpr uint32_t scheduled_count = 21;   // max_producers: a rotation is this many rounds
   auto names = setup_ranked_producers(scheduled_count + 1);
   const auto standby = names.back();
   const auto leaving = names[scheduled_count - 1];
   const std::vector<account_name> before(names.begin(), names.begin() + scheduled_count);
   std::vector<account_name> after(before.begin(), before.end() - 1);
   after.insert(after.begin(), standby);

   for (uint32_t i = 0; i < scheduled_count; ++i) {
      BOOST_REQUIRE_EQUAL( success(), set_location(names[i], static_cast<uint16_t>(i + 1)) );
   }
   BOOST_REQUIRE_EQUAL( success(), set_location(standby, 0) );
   trigger_reschedule();
   wait_for_active_schedule_order(before);

   // Replay the rule over every block from here on. The rows count each block once it is the head.
   std::map<account_name, uint32_t> last_paid;
   std::map<account_name, uint32_t> expected;
   for (const auto& p : names) {
      last_paid[p] = get_producer_info(p)["last_paid_round"].as<uint32_t>();
      expected[p]  = unpaid_blocks_of(p);
   }
   uint32_t uncounted = 0;
   const auto produce_and_replay = [&] {
      produce_block();
      const auto producer = control->head().header().producer;
      const uint32_t round = control->head().header().timestamp.slot / slots_per_producer;
      auto& last = last_paid[producer];
      if (last != round) {
         if (last != 0 && last / scheduled_count == round / scheduled_count) {
            ++uncounted;
            return;
         }
         last = round;
      }
      ++expected[producer];
   };

   BOOST_REQUIRE_EQUAL( success(), terminate_operator(leaving) );
   constexpr uint32_t max_blocks = 400;
   for (uint32_t produced = 0; produced < max_blocks && active_schedule_names() != after; ++produced) {
      produce_and_replay();
   }
   const auto schedule = active_schedule_names();
   BOOST_REQUIRE_EQUAL_COLLECTIONS(schedule.begin(), schedule.end(), after.begin(), after.end());
   for (uint32_t i = 0; i < scheduled_count * slots_per_producer; ++i) {
      produce_and_replay();
   }

   BOOST_REQUIRE_MESSAGE( uncounted > 0, "no producer took a second round in the switch's rotation" );
   for (const auto& p : names) {
      BOOST_REQUIRE_MESSAGE( unpaid_blocks_of(p) == expected[p],
         p.to_string() << " has " << unpaid_blocks_of(p) << " unpaid blocks, expected " << expected[p] );
   }
   for (const auto& p : after) {
      BOOST_REQUIRE_EQUAL( 0u, missed_rounds_of(p) );
   }
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END() // sysio_producer_score_tests
