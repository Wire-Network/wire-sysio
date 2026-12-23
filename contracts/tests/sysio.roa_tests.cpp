#include <sysio/opp/attestations/attestations.pb.h>
#include <test_contracts.hpp>
#include <sysio/testing/tester.hpp>
#include <sysio/chain/abi_serializer.hpp>
#include <sysio/chain/kv_table_objects.hpp>
#include <sysio/chain/authorization_manager.hpp>
#include <sysio/chain/permission_object.hpp>
#include <sysio/chain/subjective_billing.hpp>
#include "sysio.system_tester.hpp"
#include "contract_test_support.hpp"
#include <contracts.hpp>
#include <sysio/opp/opp.hpp>
#include <fc/variant_object.hpp>
#include <fc/crypto/keccak256.hpp>
#include <fc/crypto/elliptic_em.hpp>
#include <fc/crypto/private_key.hpp>
#include <fc/crypto/ethereum/ethereum_types.hpp>
#include <boost/test/unit_test.hpp>
#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>

using namespace sysio::testing;
using namespace sysio;
using namespace sysio::chain;
using namespace sysio::testing;
using namespace fc;
using namespace std;

using mvo = fc::mutable_variant_object;

using sysio::chain::make_kv_scoped_key;
using sysio::chain::compute_table_id;

constexpr account_name ROA = "sysio.roa"_n;
namespace andon_cord = sysio_system::test_support::andon;
namespace support = sysio_system::test_support;
constexpr uint64_t NETWORK_GEN = 0;

/// Weight fields of a `policies` row.
namespace policy_field {
constexpr char net_weight[] = "net_weight";
constexpr char cpu_weight[] = "cpu_weight";
constexpr char ram_weight[] = "ram_weight";
} // namespace policy_field

/// RAM one `policies` row bills its payer: the chain's per-row overhead (112), a 16-byte key (issuer scope, owner)
/// and a 76-byte value.
constexpr int64_t POLICY_ROW_BYTES = 204;

/// Generated sub-account names newuser checks before giving up.
constexpr size_t NEWUSER_MAX_NAME_ATTEMPTS = 100;
/// newuser's abort when the nonce was already used by the same creator.
constexpr auto NEWUSER_DUPLICATE_NONCE = "Sponsor entry for this nonce already exists";
/// Every character newuser can place in a generated sub-account name: the name alphabet without '.'.
constexpr std::string_view GENERATED_NAME_CHARS = "12345abcdefghijklmnopqrstuvwxyz";
/// Longest account name supported by the contract.
constexpr size_t MAX_ACCOUNT_NAME_LENGTH = 12;

/// Returns newuser's error after its bounded generated-name search is exhausted.
static std::string newuser_names_exhausted_message() {
   return "Failed to generate a unique account name after " +
          std::to_string(NEWUSER_MAX_NAME_ATTEMPTS) + " attempts";
}

/// Account limit every tier-1 owner starts with before governance calls setacctlim.
constexpr uint64_t DEFAULT_ACCOUNT_LIMIT = 1000;
/// Largest factor one raiseacctlim may multiply a limit by before governance calls setacctlim (1.5x).
constexpr uint32_t DEFAULT_MAX_RAISE_MULTIPLIER_BPS = 15000;
/// Basis points in 1x.
constexpr uint32_t BPS_DENOMINATOR = 10000;
/// Buckets newuser's account-creation rate window is divided into (sysio.roa ACCOUNT_RATE_BUCKETS).
constexpr uint32_t ACCOUNT_RATE_BUCKETS = 60;
/// The account-creation rate window before governance calls setacctrate, in seconds.
constexpr uint32_t DEFAULT_ACCOUNT_RATE_WINDOW_SEC = 3600;
/// A raise multiplier of 2x, in basis points.
constexpr uint32_t DOUBLE_BPS = 2 * BPS_DENOMINATOR;
/// setacctlim's abort for a multiplier that could not grow a limit.
static const std::string RAISE_MULTIPLIER_TOO_SMALL =
   "assertion failure with message: max_raise_multiplier_bps must exceed " + std::to_string(BPS_DENOMINATOR);
/// raiseacctlim's abort for a caller that is not a registered tier-1 node owner.
constexpr auto RAISE_NOT_TIER1_OWNER = "Owner is not a registered tier-1 node owner";

/// Returns newuser's error once the creator has sponsored `limit` accounts.
static std::string account_limit_reached_message( uint64_t limit ) {
   return "Creator has reached its account limit of " + std::to_string(limit) + "; raise it with raiseacctlim";
}

/// Returns raiseacctlim's error for a new limit that does not exceed `current_limit`.
static std::string raise_not_above_current_message( uint64_t current_limit ) {
   return "New account limit must exceed the current limit of " + std::to_string(current_limit);
}

/// Returns raiseacctlim's error for a new limit above `max_new_limit`, the multiplier bound on `current_limit`.
static std::string raise_above_multiplier_message( uint64_t max_new_limit, uint64_t current_limit ) {
   return "New account limit may be at most " + std::to_string(max_new_limit) + " for a current limit of " +
          std::to_string(current_limit);
}

class sysio_roa_tester : public tester {
public:

   sysio_roa_tester() {
      produce_blocks( 2 );

      create_accounts( { "alice"_n, "bob"_n, "carol"_n, "darcy"_n }, false, false, false, false );
      produce_blocks( 2 );

      produce_blocks();

      const auto* accnt = control->find_account_metadata( ROA );
      BOOST_REQUIRE( accnt != nullptr );
      abi_def abi;
      BOOST_REQUIRE_EQUAL(abi_serializer::to_abi(accnt->abi, abi), true);
      abi_ser.set_abi(abi, fixture_abi_yield_function());

      // Deploy sysio.system, init, and set default emission config
      set_code( config::system_account_name, test_contracts::sysio_system_wasm() );
      set_abi ( config::system_account_name, test_contracts::sysio_system_abi() );
      produce_blocks(1);

      base_tester::push_action(config::system_account_name, "init"_n,
                               config::system_account_name, mutable_variant_object()
                               ("version", 0)
                               ("core", symbol(CORE_SYMBOL).to_string()));
      produce_blocks(1);

      // Load system ABI serializer for setemitcfg
      {
         const auto* sys_accnt = control->find_account_metadata( config::system_account_name );
         BOOST_REQUIRE( sys_accnt != nullptr );
         abi_def sys_abi;
         BOOST_REQUIRE_EQUAL(abi_serializer::to_abi(sys_accnt->abi, sys_abi), true);
         sys_abi_ser.set_abi(sys_abi, fixture_abi_yield_function());
      }

      setup_emission_config();
   }

   void setup_emission_config() {
      auto cfg = mvo()
         ("t1_allocation",          int64_t(7500000000000000))
         ("t2_allocation",          int64_t(1000000000000000))
         ("t3_allocation",          int64_t(100000000000000))
         ("t1_duration",            uint32_t(12u * 30u * 24u * 3600u))
         ("t2_duration",            uint32_t(24u * 30u * 24u * 3600u))
         ("t3_duration",            uint32_t(36u * 30u * 24u * 3600u))
         ("min_claimable",          int64_t(10000000000))
         ("t5_distributable",       int64_t(375000000000000000LL))
         ("t5_floor",               int64_t(125000000000000000LL))
         ("target_annual_decay_bps", uint16_t(6940))
         ("annual_initial_emission", int64_t(563150000000000LL * 365))
         ("annual_max_emission",     int64_t(3000000000000000LL * 365))
         ("annual_min_emission",     int64_t(100000000000000LL * 365))
         ("compute_bps",            uint16_t(4000))
         ("capex_bps",              uint16_t(2000))
         ("governance_bps",         uint16_t(1000))
         ("producer_bps",           uint16_t(7000))
         ("batch_op_bps",           uint16_t(3000))
         ("standby_end_rank",       uint32_t(28))("standby_bps", uint16_t(800))
         ("epoch_log_retention_count", uint32_t(8640))("pay_cadence_epochs", uint16_t(1));

      auto act_type = sys_abi_ser.get_action_type("setemitcfg"_n);
      action act;
      act.account = config::system_account_name;
      act.name = "setemitcfg"_n;
      act.authorization = {{config::system_account_name, config::active_name}};
      act.data = sys_abi_ser.variant_to_binary(act_type, mvo()("cfg", cfg),
         fixture_abi_yield_function());

      signed_transaction trx;
      trx.actions.push_back(std::move(act));
      set_transaction_headers(trx);
      trx.sign(get_private_key(config::system_account_name, "active"), control->get_chain_id());
      push_transaction(trx);
      produce_blocks(1);
   }

   action_result push_action( const account_name& signer, const action_name &name, const variant_object &data ) {
      string action_type_name = abi_ser.get_action_type(name);

      action act;
      act.account = ROA;
      act.name    = name;
      act.data    = abi_ser.variant_to_binary( action_type_name, data, fixture_abi_yield_function() );

      return base_tester::push_action( std::move(act), signer.to_uint64_t() );
   }

   transaction_trace_ptr push_paid_action( const account_name& signer, const action_name &name, const variant_object &data ) {
      return base_tester::push_action( ROA, name,
         vector<permission_level>{{signer, "sysio.payer"_n},{signer, "active"_n}},
         data);
   }

   /// Push a sysio.roa action WITHOUT an explicit billed CPU time, so
   /// transaction_context::verify_init_subjective_billing() actually runs. The ordinary tester
   /// helpers pass DEFAULT_BILLED_CPU_TIME_US, which sets explicit_billed_cpu_time and makes that
   /// check return on its first line -- meaning the subjective admission path is invisible to them.
   transaction_trace_ptr push_subjective_action( const account_name& signer, const action_name& name,
                                                 const variant_object& data ) {
      signed_transaction trx;
      trx.actions.emplace_back( get_action( ROA, name,
                                            vector<permission_level>{{signer, config::active_name}},
                                            data ) );
      set_transaction_headers( trx );
      trx.sign( get_private_key( signer, "active" ), control->get_chain_id() );
      return push_transaction( trx, fc::time_point::maximum(), 0 /* no explicit billed cpu */ );
   }

   fc::variant get_nodeowner( account_name acc )
   {
      auto key = make_kv_scoped_key(static_cast<uint64_t>(NETWORK_GEN), acc.to_uint64_t());
      const auto row =
         control->kv().find_row(ROA, compute_table_id(name("nodeowners").to_uint64_t()), key.to_string_view());
      if (row) {
         const vector<char> data(row->value.begin(), row->value.end());
         if (!data.empty()) {
            return abi_ser.binary_to_variant( "nodeowners", data, fixture_abi_yield_function() );
         }
      }
      return fc::variant();
   }

   // Read the nodeownerreg audit row (status/reason/tier) written by nodeownreg's soft-fail path.
   fc::variant get_nodeownerreg( account_name acc )
   {
      auto key = make_kv_scoped_key(static_cast<uint64_t>(NETWORK_GEN), acc.to_uint64_t());
      const auto row =
         control->kv().find_row(ROA, compute_table_id(name("nodeownerreg").to_uint64_t()), key.to_string_view());
      if (row) {
         const vector<char> data(row->value.begin(), row->value.end());
         if (!data.empty()) {
            return abi_ser.binary_to_variant( "nodeownerreg", data, fixture_abi_yield_function() );
         }
      }
      return fc::variant();
   }

   fc::variant get_sponsorship( account_name acc, account_name nonce)
   {
      auto key = make_kv_scoped_key(acc, nonce.to_uint64_t());
      const auto row = control->kv().find_row(ROA, compute_table_id("sponsors"_n.to_uint64_t()), key.to_string_view());
      if (row) {
         const vector<char> data(row->value.begin(), row->value.end());
         if (!data.empty()) {
            return abi_ser.binary_to_variant( "sponsor", data, fixture_abi_yield_function() );
         }
      }
      return fc::variant();
   }

   /// The owner's `sponsorcount` row (count and raised limit), or null when it has none.
   fc::variant get_sponsorcount( account_name acc )
   {
      auto key = make_kv_scoped_key(static_cast<uint64_t>(NETWORK_GEN), acc.to_uint64_t());
      const auto row =
         control->kv().find_row(ROA, compute_table_id(name("sponsorcount").to_uint64_t()), key.to_string_view());
      if (row) {
         const vector<char> data(row->value.begin(), row->value.end());
         if (!data.empty()) {
            return abi_ser.binary_to_variant("sponsorcount", data, fixture_abi_yield_function());
         }
      }
      return fc::variant();
   }

   /// The owner's sponsored-account count, or zero when it has no `sponsorcount` row.
   uint64_t get_sponsor_count( account_name acc )
   {
      const auto row = get_sponsorcount(acc);
      return row.is_null() ? 0 : row["count"].as<uint64_t>();
   }

   /// Governance sets the default account limit and the raise multiplier.
   action_result set_account_limit( uint64_t default_limit, uint32_t max_raise_multiplier_bps )
   {
      return push_action(ROA, "setacctlim"_n, mvo()
           ("default_limit", default_limit)
           ("max_raise_multiplier_bps", max_raise_multiplier_bps)
      );
   }

   /// A tier-1 owner raises its own account limit, paying for its sponsorcount row like newuser.
   transaction_trace_ptr raise_account_limit( account_name owner, uint64_t new_limit )
   {
      return push_paid_action(owner, "raiseacctlim"_n, mvo()
           ("owner", owner)
           ("new_limit", new_limit)
      );
   }

   /// An account's chain resource limits.
   struct account_limits {
      int64_t ram = 0;
      int64_t net = 0;
      int64_t cpu = 0;

      bool operator==(const account_limits&) const = default;
   };

   account_limits get_limits( account_name acc )
   {
      account_limits limits;
      control->get_resource_limits_manager().get_account_limits( acc, limits.ram, limits.net, limits.cpu );
      return limits;
   }

   /// An account's chain RAM limit. For `sysio` it is the pool account creation and deploy gifts draw from.
   int64_t get_ram_limit( account_name acc ) { return get_limits(acc).ram; }

   /// Sets an account's chain resource limits directly, as governance can outside sysio.roa.
   void set_limits( account_name acc, const account_limits& limits )
   {
      base_tester::push_action(config::system_account_name, "setalimits"_n, config::system_account_name, mvo()
         ("account", acc)
         ("ram_bytes", limits.ram)
         ("net_weight", limits.net)
         ("cpu_weight", limits.cpu));
   }

   /// Sets sysio's RAM pool to `ram` bytes in chain state. A transaction cannot: sysio already uses more RAM
   /// than a nearly empty pool leaves it, and a transaction that bills sysio has its usage checked.
   void set_sysio_pool( int64_t ram )
   {
      const account_limits limits = get_limits(config::system_account_name);
      control->get_mutable_resource_limits_manager().set_account_limits(config::system_account_name, ram,
                                                                        limits.net, limits.cpu, false);
   }

   fc::variant get_policy( account_name acc, account_name owner )
   {
      auto key = make_kv_scoped_key(owner, acc.to_uint64_t());
      const auto row = control->kv().find_row(ROA, compute_table_id("policies"_n.to_uint64_t()), key.to_string_view());
      if (row) {
         const vector<char> data(row->value.begin(), row->value.end());
         if (!data.empty()) {
            return abi_ser.binary_to_variant( "policies", data, fixture_abi_yield_function() );
         }
      }
      return fc::variant();
   }

   /// The account billed for the sysio.roa `table` row at `key`; the test fails without one.
   account_name row_payer( name table, const kv_scoped_key_t& key )
   {
      const auto row = control->kv().find_row(ROA, compute_table_id(table.to_uint64_t()), key.to_string_view());
      BOOST_REQUIRE_MESSAGE(row.has_value(), "no " << table << " row");
      return row->payer;
   }

   /// The account billed for the policy `issuer` issued to `owner`.
   account_name policy_payer( account_name owner, account_name issuer )
   {
      return row_payer("policies"_n, make_kv_scoped_key(issuer, owner.to_uint64_t()));
   }

   /// The RAM `account` uses, in bytes.
   int64_t ram_usage( account_name account )
   {
      return control->get_resource_limits_manager().get_account_ram_usage(account);
   }

   /// `units` of 0.0001 SYS, as an asset string.
   static std::string sys_units( int64_t units ) { return asset(units, symbol(CORE_SYMBOL)).to_string(); }

   transaction_trace_ptr newuser( account_name creator, name nonce, fc::crypto::public_key pubkey)
   {
      return push_paid_action( creator, "newuser"_n, mvo()
           ( "creator", creator)
           ( "nonce", nonce )
           ( "pubkey", pubkey )
      );
   }

   account_name create_newuser(account_name creator) {
      static name nonce{1u};
      nonce = name{nonce.to_uint64_t() + 1};

      auto newuser_result = newuser(creator, nonce, get_public_key(creator, "active"));
      BOOST_REQUIRE(newuser_result && newuser_result->action_traces.size() > 0);
      auto newuser_action_trace = newuser_result->action_traces[0];
      auto new_name = fc::raw::unpack<name>(newuser_action_trace.return_value);
      return new_name;
   }

   /// Runs newuser with every account in `occupied` created first, committing nothing.
   /// A second call with the same nonce aborts the transaction after the first call returns its
   /// generated name, so every probe observes identical state in the same pending block.
   transaction_trace_ptr push_newuser_probe( account_name creator, name nonce,
                                             const vector<account_name>& occupied )
   {
      signed_transaction trx;
      for (const auto& account : occupied) {
         trx.actions.emplace_back( vector<permission_level>{{config::system_account_name,
                                                             config::active_name}},
                                   newaccount{
                                      .creator = config::system_account_name,
                                      .name    = account,
                                      .owner   = authority( get_public_key( account, "owner" ) ),
                                      .active  = authority( get_public_key( account, "active" ) ),
                                   });
      }
      const auto call = get_action( ROA, "newuser"_n,
                                    vector<permission_level>{{creator, config::sysio_payer_name},
                                                             {creator, config::active_name}},
                                    mvo()("creator", creator)("nonce", nonce)
                                         ("pubkey", get_public_key(creator, "active")) );
      trx.actions.push_back( call );
      trx.actions.push_back( call );
      set_transaction_headers( trx );
      if (!occupied.empty())
         trx.sign( get_private_key( config::system_account_name, "active" ), control->get_chain_id() );
      trx.sign( get_private_key( creator, "active" ), control->get_chain_id() );
      return push_transaction( trx, fc::time_point::maximum(), DEFAULT_BILLED_CPU_TIME_US,
                               true /* no_throw */ );
   }

   /// Returns the first newuser call's generated name from a rolled-back probe transaction.
   static account_name newuser_probe_name( const transaction_trace& trace )
   {
      BOOST_REQUIRE( trace.except_ptr );
      BOOST_REQUIRE_EXCEPTION( std::rethrow_exception( trace.except_ptr ),
                               sysio_assert_message_exception,
                               sysio_assert_message_is( NEWUSER_DUPLICATE_NONCE ) );
      const auto it = std::find_if( trace.action_traces.begin(), trace.action_traces.end(),
                                    []( const auto& at ) {
                                       return at.receiver == ROA && at.act.name == "newuser"_n;
                                    });
      BOOST_REQUIRE( it != trace.action_traces.end() );
      return fc::raw::unpack<name>( it->return_value );
   }

   action_result regnodeowner( account_name owner, uint8_t tier )
   {
      return push_action(ROA, "forcereg"_n, mvo()
           ("owner", owner)
           ("tier", tier)
      );
   }

   action_result extend_policy( account_name owner, account_name issuer, uint32_t new_time_block ) {
       return push_action(issuer, "extendpolicy"_n, mvo()
            ("owner", owner)
            ("issuer", issuer)
            ("new_time_block", new_time_block)
       );
   }

   /// Push addpolicy as is: add_roa_policy first gives an owner with an unlimited limit finite limits.
   action_result push_addpolicy( account_name issuer, account_name owner, const string& net, const string& cpu,
                                 const string& ram ) {
      return push_action(issuer, "addpolicy"_n, mvo()
           ("owner", owner)
           ("issuer", issuer)
           ("net_weight", net)
           ("cpu_weight", cpu)
           ("ram_weight", ram)
           ("time_block", 0)
           ("network_gen", 0)
      );
   }

   /// Push expandpolicy on network generation 0.
   action_result push_expandpolicy( account_name issuer, account_name owner, const string& net, const string& cpu,
                                    const string& ram ) {
      return push_action(issuer, "expandpolicy"_n, mvo()
           ("owner", owner)
           ("issuer", issuer)
           ("net_weight", net)
           ("cpu_weight", cpu)
           ("ram_weight", ram)
           ("network_gen", 0)
      );
   }

   /// Policy weights in units of 0.0001 SYS, in NET, CPU, RAM order.
   using weight_units = std::array<int64_t, 3>;

   /// Push addpolicy, expandpolicy or reducepolicy on network generation 0 with its weights packed as raw amounts,
   /// which unlike an asset may exceed asset::max_amount.
   action_result push_raw_policy( action_name policy_action, account_name issuer, account_name owner,
                                  const weight_units& units ) {
      const symbol sys(CORE_SYMBOL);
      const auto weights = std::make_tuple(units[0], sys, units[1], sys, units[2], sys);
      const auto parties = std::make_tuple(owner, issuer);
      constexpr uint32_t time_block = 0;
      constexpr uint8_t network_gen = NETWORK_GEN;

      action act;
      act.account = ROA;
      act.name    = policy_action;
      act.data    = policy_action == "addpolicy"_n
                       ? fc::raw::pack(std::tuple_cat(parties, weights, std::make_tuple(time_block, network_gen)))
                       : fc::raw::pack(std::tuple_cat(parties, weights, std::make_tuple(network_gen)));
      return base_tester::push_action(std::move(act), issuer.to_uint64_t());
   }

   /// The SYS units `issuer` has not allocated yet.
   int64_t unallocated_units( account_name issuer ) {
      const fc::variant node = get_nodeowner(issuer);
      return (node["total_sys"].as<asset>() - node["allocated_sys"].as<asset>()).get_amount();
   }

   /// Requires `policy_action` to refuse every combination of out-of-range weights, naming the first of them, and to
   /// change nothing.
   void require_out_of_range_weights_refused( action_name policy_action, account_name issuer, account_name owner ) {
      constexpr std::array weight_names = {"NET", "CPU", "RAM"};
      constexpr std::array out_of_range = {asset::max_amount + 1, std::numeric_limits<int64_t>::max(),
                                           -asset::max_amount - 1, std::numeric_limits<int64_t>::min()};
      constexpr uint32_t combinations = 1u << weight_names.size();
      const auto to_json = [](const fc::variant& row) { return fc::json::to_string(row, fc::time_point::maximum()); };
      const string         node_before   = to_json(get_nodeowner(issuer));
      const string         policy_before = to_json(get_policy(owner, issuer));
      const account_limits limits_before = get_limits(owner);

      for (const int64_t amount : out_of_range) {
         for (uint32_t selected = 1; selected < combinations; ++selected) {
            weight_units units{};
            for (size_t i = 0; i < units.size(); ++i) {
               if (selected & (1u << i)) units[i] = amount;
            }
            const string first = weight_names[std::countr_zero(selected)];
            BOOST_TEST_CONTEXT(policy_action << " NET " << units[0] << " CPU " << units[1] << " RAM " << units[2]) {
               BOOST_CHECK_EQUAL(wasm_assert_msg("invalid " + first + " weight"),
                                 push_raw_policy(policy_action, issuer, owner, units));
               BOOST_CHECK_EQUAL(node_before, to_json(get_nodeowner(issuer)));
               BOOST_CHECK_EQUAL(policy_before, to_json(get_policy(owner, issuer)));
               BOOST_CHECK(get_limits(owner) == limits_before);
            }
         }
      }
   }

   /// Requires `policy_action` to answer `message` when any single weight is asset::max_amount.
   void require_max_amount_reaches( action_name policy_action, account_name issuer, account_name owner,
                                    const std::array<string, 3>& messages ) {
      for (size_t i = 0; i < messages.size(); ++i) {
         weight_units units{};
         units[i] = asset::max_amount;
         BOOST_CHECK_EQUAL(wasm_assert_msg(messages[i]), push_raw_policy(policy_action, issuer, owner, units));
      }
   }

   abi_serializer abi_ser;
   abi_serializer sys_abi_ser;
};

BOOST_AUTO_TEST_SUITE(sysio_roa_tests)

BOOST_FIXTURE_TEST_CASE( newuser_happycase_test, sysio_roa_tester ) try {

   auto result = regnodeowner("alice"_n, 1);
   BOOST_REQUIRE_EQUAL(success(), result);
   produce_blocks(1);

   auto alice_owner = get_nodeowner("alice"_n);
   BOOST_REQUIRE_EQUAL(alice_owner.is_null(), false);
   BOOST_REQUIRE_EQUAL(alice_owner["tier"].as<uint32_t>(), 1);

   auto empty = get_sponsorship("alice"_n, "nonce1"_n);
   BOOST_REQUIRE_EQUAL(empty.is_null(), true);
   BOOST_REQUIRE_EQUAL(0, get_sponsor_count("alice"_n));

   auto newuser_result = newuser("alice"_n, "nonce1"_n, get_public_key("alice"_n, "active"));
   BOOST_REQUIRE_EQUAL(2, newuser_result->action_traces.size());
   auto newuser_action_trace = newuser_result->action_traces[0];
   BOOST_REQUIRE_EQUAL(newuser_action_trace.act.name, "newuser"_n);
   BOOST_REQUIRE_EQUAL(newuser_action_trace.receiver, ROA);
   BOOST_REQUIRE_EQUAL(newuser_action_trace.act.account, ROA);
   auto new_name = fc::raw::unpack<name>(newuser_action_trace.return_value);
   BOOST_REQUIRE_NE(""_n, new_name);

   auto newaccount_action_trace = newuser_result->action_traces[1];
   BOOST_REQUIRE_EQUAL(newaccount_action_trace.act.name, "newaccount"_n);
   BOOST_REQUIRE_EQUAL(newaccount_action_trace.receiver, "sysio"_n);
   BOOST_REQUIRE_EQUAL(newaccount_action_trace.act.account, "sysio"_n);
   produce_blocks(1);

   BOOST_REQUIRE_EQUAL(1, get_sponsor_count("alice"_n));
   auto sponsorship = get_sponsorship("alice"_n, "nonce1"_n);
   BOOST_REQUIRE_EQUAL(sponsorship.is_null(), false);
   BOOST_REQUIRE_NE(""_n, sponsorship["username"].as<name>());
   BOOST_REQUIRE_EQUAL(sponsorship["username"].as<name>(), new_name);

} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( newuser_twice_test, sysio_roa_tester ) try {
   auto result = regnodeowner("alice"_n, 1);
   BOOST_REQUIRE_EQUAL(success(), result);
   produce_blocks(1);

   auto alice_owner = get_nodeowner("alice"_n);
   BOOST_REQUIRE_EQUAL(alice_owner.is_null(), false);
   BOOST_REQUIRE_EQUAL(alice_owner["tier"].as<uint32_t>(), 1);
   BOOST_REQUIRE_EQUAL(0, get_sponsor_count("alice"_n));

   auto newuser_result = newuser("alice"_n, "nonce1"_n, get_public_key("alice"_n, "active"));
   BOOST_REQUIRE_EQUAL(2, newuser_result->action_traces.size());
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(1, get_sponsor_count("alice"_n));

   // second attempt with same nonce should fail
   BOOST_REQUIRE_EXCEPTION(
      newuser("alice"_n, "nonce1"_n, get_public_key("alice"_n, "active")),
      sysio_assert_message_exception, sysio_assert_message_is("Sponsor entry for this nonce already exists"));

   // but with a different nonce, it creates a new unique account
   auto newuser_result2 = newuser("alice"_n, "nonce2"_n, get_public_key("alice"_n, "active"));
   produce_blocks(1);

   BOOST_REQUIRE_EQUAL(2, get_sponsor_count("alice"_n));

   auto newuser_action_trace = newuser_result->action_traces[0];
   auto newuser_action_trace2 = newuser_result2->action_traces[0];
   auto new_name = fc::raw::unpack<name>(newuser_action_trace.return_value);
   auto new_name2 = fc::raw::unpack<name>(newuser_action_trace2.return_value);
   BOOST_REQUIRE_NE(new_name, new_name2);

} FC_LOG_AND_RETHROW()

/// Verifies newuser continues past the former three-attempt limit when generated names collide.
/// Each isolated tester starts from the same chain state and block number. Names returned by the
/// earlier testers are pre-created in the next tester, deterministically forcing one additional
/// collision without duplicating the contract's name-generation algorithm in test code.
BOOST_AUTO_TEST_CASE( newuser_retries_after_three_name_collisions ) try {
   std::vector<account_name> occupied_names;
   std::optional<uint32_t> newuser_block_num;

   for (size_t collision_count = 0; collision_count <= 3; ++collision_count) {
      auto chain = std::make_unique<sysio_roa_tester>();
      BOOST_REQUIRE_EQUAL(chain->success(), chain->regnodeowner("alice"_n, 1));
      chain->produce_blocks(1);

      for (const auto occupied_name : occupied_names)
         chain->create_account(occupied_name, config::system_account_name, false, false, false, false);

      auto result = chain->newuser("alice"_n, "retrynonce"_n,
                                   chain->get_public_key("alice"_n, "active"));
      BOOST_REQUIRE(result && !result->action_traces.empty());

      // A different block draws an unrelated sequence, so pin the generator input that makes the
      // accounts collected from earlier fixtures collide in later fixtures.
      if (!newuser_block_num)
         newuser_block_num = result->block_num;
      BOOST_REQUIRE_EQUAL(*newuser_block_num, result->block_num);

      const auto generated_name = fc::raw::unpack<name>(result->action_traces[0].return_value);
      BOOST_REQUIRE(std::find(occupied_names.begin(), occupied_names.end(), generated_name)
                    == occupied_names.end());
      occupied_names.push_back(generated_name);
   }

   BOOST_REQUIRE_EQUAL(occupied_names.size(), 4u);
} FC_LOG_AND_RETHROW()

/// Verifies mixing the block number prevents related name nonces in different blocks from aliasing.
BOOST_AUTO_TEST_CASE( newuser_mixes_block_number_before_combining_nonce ) try {
   // In Antelope name encoding, user1 ^ user2 equals this block delta shifted left 32 bits.
   // The former linear seed therefore gave both calls the same candidate sequence.
   constexpr uint32_t aliasing_block_distance = 384;
   auto first = std::make_unique<sysio_roa_tester>();
   auto second = std::make_unique<sysio_roa_tester>();
   BOOST_REQUIRE_EQUAL(first->success(), first->regnodeowner("alice"_n, 1));
   BOOST_REQUIRE_EQUAL(second->success(), second->regnodeowner("alice"_n, 1));
   first->produce_blocks(1);
   second->produce_blocks(1 + aliasing_block_distance);

   const auto first_result = first->newuser("alice"_n, "user1"_n,
                                            first->get_public_key("alice"_n, "active"));
   const auto second_result = second->newuser("alice"_n, "user2"_n,
                                              second->get_public_key("alice"_n, "active"));
   BOOST_REQUIRE_EQUAL(first_result->block_num + aliasing_block_distance, second_result->block_num);

   const auto first_name = fc::raw::unpack<name>(first_result->action_traces[0].return_value);
   const auto second_name = fc::raw::unpack<name>(second_result->action_traces[0].return_value);
   BOOST_REQUIRE_NE(first_name, second_name);
} FC_LOG_AND_RETHROW()

/// Pins newuser's generated-name search at exactly NEWUSER_MAX_NAME_ATTEMPTS attempts.
/// Probes roll back in one pending block. Occupying each returned candidate moves the next probe
/// one step farther through the deterministic sequence without duplicating the generator in test code.
BOOST_FIXTURE_TEST_CASE( newuser_tries_exactly_max_name_attempts, sysio_roa_tester ) try {
   constexpr account_name creator = "alice"_n;
   constexpr name nonce = "boundnonce"_n;
   BOOST_REQUIRE_EQUAL(success(), regnodeowner(creator, 1));
   produce_blocks(1);

   std::vector<account_name> occupied;
   std::optional<uint32_t> probe_block_num;
   for (size_t attempt = 0; attempt < NEWUSER_MAX_NAME_ATTEMPTS; ++attempt) {
      BOOST_TEST_CONTEXT("probe " << attempt) {
         const auto trace = push_newuser_probe(creator, nonce, occupied);
         if (!probe_block_num)
            probe_block_num = trace->block_num;
         BOOST_REQUIRE_EQUAL(*probe_block_num, trace->block_num);

         const auto generated = newuser_probe_name(*trace);
         BOOST_REQUIRE(std::find(occupied.begin(), occupied.end(), generated) == occupied.end());
         occupied.push_back(generated);
      }
   }

   const auto trace = push_newuser_probe(creator, nonce, occupied);
   BOOST_REQUIRE_EQUAL(*probe_block_num, trace->block_num);
   BOOST_REQUIRE(trace->except_ptr);
   BOOST_REQUIRE_EXCEPTION(std::rethrow_exception(trace->except_ptr),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(newuser_names_exhausted_message()));
   BOOST_REQUIRE(get_sponsorship(creator, nonce).is_null());
   BOOST_REQUIRE_EQUAL(0, get_sponsor_count(creator));
} FC_LOG_AND_RETHROW()

/// Verifies newuser records no sponsorship when the creator's entire generated namespace is occupied.
BOOST_FIXTURE_TEST_CASE( newuser_fails_when_generated_names_exhausted, sysio_roa_tester ) try {
   constexpr account_name creator = "nodeowner1"_n;
   constexpr name nonce = "fullspace"_n;
   const std::string prefix = creator.to_string() + '.';
   BOOST_REQUIRE_EQUAL(prefix.size() + 1, MAX_ACCOUNT_NAME_LENGTH);

   create_account(creator, config::system_account_name, false, false, false, false);
   BOOST_REQUIRE_EQUAL(success(), regnodeowner(creator, 1));

   for (const char c : GENERATED_NAME_CHARS)
      create_account(name(prefix + c), config::system_account_name, false, false, false, false);
   produce_blocks(1);

   BOOST_REQUIRE_EXCEPTION(newuser(creator, nonce, get_public_key(creator, "active")),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(newuser_names_exhausted_message()));
   BOOST_REQUIRE(get_sponsorship(creator, nonce).is_null());
   BOOST_REQUIRE_EQUAL(0, get_sponsor_count(creator));
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( newuser_creator_permission_test, sysio_roa_tester ) try {
   auto result = regnodeowner("alice"_n, 2);
   BOOST_REQUIRE_EQUAL(success(), result);
   produce_blocks(1);

   // bob is not a node owner, so he cannot create users
   BOOST_REQUIRE_EXCEPTION(
           newuser("bob"_n, "nonce1"_n, get_public_key("alice"_n, "active")),
           sysio_assert_message_exception, sysio_assert_message_is("Creator is not a registered tier-1 node owner"));

   // alice is only a tier 2 owner, so she cannot create users
   BOOST_REQUIRE_EXCEPTION(
           newuser("alice"_n, "nonce1"_n, get_public_key("alice"_n, "active")),
           sysio_assert_message_exception, sysio_assert_message_is("Creator is not a registered tier-1 node owner"));

   BOOST_REQUIRE_EQUAL(0, get_sponsor_count("alice"_n));
   BOOST_REQUIRE_EQUAL(0, get_sponsor_count("bob"_n));

} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( newuser_multiple_creators_test, sysio_roa_tester ) try {
   auto result = regnodeowner("alice"_n, 1);
   BOOST_REQUIRE_EQUAL(success(), result);
   produce_blocks(1);

   result = regnodeowner("bob"_n, 1);
   BOOST_REQUIRE_EQUAL(success(), result);
   produce_blocks(1);

   auto alice_owner = get_nodeowner("alice"_n);
   BOOST_REQUIRE_EQUAL(alice_owner.is_null(), false);
   BOOST_REQUIRE_EQUAL(alice_owner["tier"].as<uint32_t>(), 1);

   auto bob_owner = get_nodeowner("bob"_n);
   BOOST_REQUIRE_EQUAL(bob_owner.is_null(), false);
   BOOST_REQUIRE_EQUAL(bob_owner["tier"].as<uint32_t>(), 1);

   auto same_nonce = "anynonce"_n;
   auto newuser_result = newuser("alice"_n, same_nonce, get_public_key("alice"_n, "active"));
   auto newuser_result2 = newuser("bob"_n, same_nonce, get_public_key("bob"_n, "active"));
   produce_blocks(1);

   BOOST_REQUIRE_EQUAL(1, get_sponsor_count("alice"_n));
   BOOST_REQUIRE_EQUAL(1, get_sponsor_count("bob"_n));

   auto newuser_action_trace = newuser_result->action_traces[0];
   auto newuser_action_trace2 = newuser_result2->action_traces[0];
   auto new_name = fc::raw::unpack<name>(newuser_action_trace.return_value);
   auto new_name2 = fc::raw::unpack<name>(newuser_action_trace2.return_value);
   BOOST_REQUIRE_NE(new_name, new_name2);

} FC_LOG_AND_RETHROW()

// With the <prefix>.<random> model the prefix is the creator, so the same nonce across DIFFERENT
// creators no longer collides — each name differs by prefix. All four succeed with distinct names.
BOOST_FIXTURE_TEST_CASE( newuser_same_nonce_distinct_creators, sysio_roa_tester ) try {
   for (auto owner : {"alice"_n, "bob"_n, "carol"_n, "darcy"_n})
      BOOST_REQUIRE_EQUAL(success(), regnodeowner(owner, 1));
   produce_blocks(1);

   auto same_nonce = "inauspicious"_n;
   auto ra = newuser("alice"_n, same_nonce, get_public_key("alice"_n, "active"));
   auto rb = newuser("bob"_n,   same_nonce, get_public_key("bob"_n,   "active"));
   auto rc = newuser("carol"_n, same_nonce, get_public_key("carol"_n, "active"));
   auto rd = newuser("darcy"_n, same_nonce, get_public_key("darcy"_n, "active"));
   produce_blocks(1);

   auto na = fc::raw::unpack<name>(ra->action_traces[0].return_value);
   auto nb = fc::raw::unpack<name>(rb->action_traces[0].return_value);
   auto nc = fc::raw::unpack<name>(rc->action_traces[0].return_value);
   auto nd = fc::raw::unpack<name>(rd->action_traces[0].return_value);

   // names carry the creator prefix and are all distinct
   BOOST_REQUIRE_EQUAL(na.to_string().substr(0, 6), std::string("alice."));
   BOOST_REQUIRE_NE(na, nb); BOOST_REQUIRE_NE(na, nc); BOOST_REQUIRE_NE(na, nd);
   BOOST_REQUIRE_NE(nb, nc); BOOST_REQUIRE_NE(nb, nd); BOOST_REQUIRE_NE(nc, nd);

   BOOST_REQUIRE_EQUAL(1, get_sponsor_count("alice"_n));
   BOOST_REQUIRE_EQUAL(1, get_sponsor_count("bob"_n));
   BOOST_REQUIRE_EQUAL(1, get_sponsor_count("carol"_n));
   BOOST_REQUIRE_EQUAL(1, get_sponsor_count("darcy"_n));
} FC_LOG_AND_RETHROW()

// ===== Tier-1 account limit (setacctlim / raiseacctlim) =====

/// Before governance calls setacctlim, every tier-1 owner starts at DEFAULT_ACCOUNT_LIMIT and one
/// raise may at most multiply it by DEFAULT_MAX_RAISE_MULTIPLIER_BPS. Probed through raiseacctlim's
/// bounds rather than by minting a thousand accounts.
BOOST_FIXTURE_TEST_CASE( account_limit_defaults_before_setacctlim, sysio_roa_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   const uint64_t max_raise = DEFAULT_ACCOUNT_LIMIT * DEFAULT_MAX_RAISE_MULTIPLIER_BPS / BPS_DENOMINATOR;   // 1500
   BOOST_REQUIRE_EXCEPTION(raise_account_limit("alice"_n, DEFAULT_ACCOUNT_LIMIT),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(raise_not_above_current_message(DEFAULT_ACCOUNT_LIMIT)));
   BOOST_REQUIRE_EXCEPTION(raise_account_limit("alice"_n, max_raise + 1),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(raise_above_multiplier_message(max_raise, DEFAULT_ACCOUNT_LIMIT)));
   BOOST_REQUIRE(get_sponsorcount("alice"_n).is_null());

   raise_account_limit("alice"_n, max_raise);
   produce_blocks(1);

   const auto row = get_sponsorcount("alice"_n);
   BOOST_REQUIRE(!row.is_null());
   BOOST_REQUIRE_EQUAL(0, row["count"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(max_raise, row["raised_limit"].as<uint64_t>());
} FC_LOG_AND_RETHROW()

/// newuser refuses once the creator has sponsored as many accounts as its limit allows, and the
/// refused call creates nothing and draws no RAM from sysio's pool.
BOOST_FIXTURE_TEST_CASE( newuser_stops_at_account_limit, sysio_roa_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_limit(2, DOUBLE_BPS));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   create_newuser("alice"_n);
   create_newuser("alice"_n);
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(2, get_sponsor_count("alice"_n));

   const int64_t sysio_ram = get_ram_limit("sysio"_n);
   BOOST_REQUIRE_EXCEPTION(newuser("alice"_n, "overlimit"_n, get_public_key("alice"_n, "active")),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(account_limit_reached_message(2)));
   produce_blocks(1);

   BOOST_REQUIRE(get_sponsorship("alice"_n, "overlimit"_n).is_null());
   BOOST_REQUIRE_EQUAL(2, get_sponsor_count("alice"_n));
   BOOST_REQUIRE_EQUAL(sysio_ram, get_ram_limit("sysio"_n));
} FC_LOG_AND_RETHROW()

/// Limits are per owner: one owner at its limit does not hold back another.
BOOST_FIXTURE_TEST_CASE( account_limit_is_per_owner, sysio_roa_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_limit(1, DOUBLE_BPS));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("bob"_n, 1));
   produce_blocks(1);

   create_newuser("alice"_n);
   produce_blocks(1);
   BOOST_REQUIRE_EXCEPTION(newuser("alice"_n, "second"_n, get_public_key("alice"_n, "active")),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(account_limit_reached_message(1)));

   create_newuser("bob"_n);
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(1, get_sponsor_count("alice"_n));
   BOOST_REQUIRE_EQUAL(1, get_sponsor_count("bob"_n));
} FC_LOG_AND_RETHROW()

/// A raise needs no usage and no waiting: an owner can raise before sponsoring anything and raise
/// again in the same block, each call within the multiplier. Any value up to the bound is accepted, and
/// newuser then honors the raised limit.
BOOST_FIXTURE_TEST_CASE( raiseacctlim_raises_without_usage_or_time_gate, sysio_roa_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_limit(1, DOUBLE_BPS));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   raise_account_limit("alice"_n, 2);
   raise_account_limit("alice"_n, 4);
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(4, get_sponsorcount("alice"_n)["raised_limit"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(0, get_sponsor_count("alice"_n));

   for (int i = 0; i < 4; ++i)
      create_newuser("alice"_n);
   produce_blocks(1);
   BOOST_REQUIRE_EXCEPTION(newuser("alice"_n, "fifth"_n, get_public_key("alice"_n, "active")),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(account_limit_reached_message(4)));

   // Raising by less than the full multiple is allowed.
   raise_account_limit("alice"_n, 5);
   create_newuser("alice"_n);
   produce_blocks(1);
   BOOST_REQUIRE_EXCEPTION(newuser("alice"_n, "sixth"_n, get_public_key("alice"_n, "active")),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(account_limit_reached_message(5)));

   const auto row = get_sponsorcount("alice"_n);
   BOOST_REQUIRE_EQUAL(5, row["count"].as<uint64_t>());
   BOOST_REQUIRE_EQUAL(5, row["raised_limit"].as<uint64_t>());
} FC_LOG_AND_RETHROW()

/// A raise must strictly exceed the current limit and stay within the multiplier bound.
BOOST_FIXTURE_TEST_CASE( raiseacctlim_enforces_bounds, sysio_roa_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_limit(4, DOUBLE_BPS));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   for (uint64_t not_above : {uint64_t{0}, uint64_t{3}, uint64_t{4}})
      BOOST_REQUIRE_EXCEPTION(raise_account_limit("alice"_n, not_above),
                              sysio_assert_message_exception,
                              sysio_assert_message_is(raise_not_above_current_message(4)));
   BOOST_REQUIRE_EXCEPTION(raise_account_limit("alice"_n, 9),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(raise_above_multiplier_message(8, 4)));
   BOOST_REQUIRE(get_sponsorcount("alice"_n).is_null());

   raise_account_limit("alice"_n, 8);
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(8, get_sponsorcount("alice"_n)["raised_limit"].as<uint64_t>());
} FC_LOG_AND_RETHROW()

/// The multiplier is governance-configurable.
BOOST_FIXTURE_TEST_CASE( raiseacctlim_uses_configured_multiplier, sysio_roa_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_limit(2, 3 * BPS_DENOMINATOR));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   raise_account_limit("alice"_n, 6);
   produce_blocks(1);
   BOOST_REQUIRE_EXCEPTION(raise_account_limit("alice"_n, 19),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(raise_above_multiplier_message(18, 6)));
   raise_account_limit("alice"_n, 18);
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(18, get_sponsorcount("alice"_n)["raised_limit"].as<uint64_t>());
} FC_LOG_AND_RETHROW()

/// A fractional multiplier rounds the bound up, so every raise can add at least one account even from a
/// limit of 1: at 1.5x the bounds run 1 -> 2 -> 3 -> 5.
BOOST_FIXTURE_TEST_CASE( raiseacctlim_rounds_fractional_bound_up, sysio_roa_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_limit(1, DEFAULT_MAX_RAISE_MULTIPLIER_BPS));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   BOOST_REQUIRE_EXCEPTION(raise_account_limit("alice"_n, 3),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(raise_above_multiplier_message(2, 1)));
   raise_account_limit("alice"_n, 2);
   raise_account_limit("alice"_n, 3);
   produce_blocks(1);
   BOOST_REQUIRE_EXCEPTION(raise_account_limit("alice"_n, 6),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(raise_above_multiplier_message(5, 3)));
   raise_account_limit("alice"_n, 5);
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(5, get_sponsorcount("alice"_n)["raised_limit"].as<uint64_t>());
} FC_LOG_AND_RETHROW()

// ===== Account-creation Andon cord (setacctrate / sysio.andon acctcord) =====

/// A sysio_roa_tester with sysio.andon deployed as the depot deploys it, so newuser can pull and read the
/// account-creation cord.
class sysio_roa_andon_tester : public sysio_roa_tester {
public:
   sysio_roa_andon_tester() {
      // Under sysio.system a new account gets only newaccount's RAM; give sysio.andon room for its code, as the
      // depot's setsyscode gift does.
      create_accounts({andon_cord::account});
      set_limits(andon_cord::account, {.ram = -1, .net = -1, .cpu = -1});
      produce_blocks();
      andon_cord::deploy(*this, andon_ser, contracts::andon_wasm(), contracts::andon_abi());
   }

   /// Governance sets the newuser rate that pulls the account-creation cord.
   action_result set_account_rate( uint64_t threshold, uint32_t window_sec )
   {
      return push_action(ROA, "setacctrate"_n, mvo()("threshold", threshold)("window_sec", window_sec));
   }

   /// The account-creation cord row, or null before it is first pulled.
   fc::variant account_cord()
   {
      const auto bytes = get_row_by_account(andon_cord::account, andon_cord::account, "acctcord"_n, "acctcord"_n);
      if (bytes.empty()) return fc::variant();
      return andon_ser.binary_to_variant("account_cord_state", bytes, fixture_abi_yield_function());
   }

   /// Whether the account-creation cord is pulled.
   bool account_cord_pulled()
   {
      const auto cord = account_cord();
      return !cord.is_null() && cord["pulled"].as_bool();
   }

   /// Whether the custody cord is pulled.
   bool custody_cord_pulled()
   {
      const auto bytes = get_row_by_account(andon_cord::account, andon_cord::account, "cord"_n, "cord"_n);
      return !bytes.empty() &&
             andon_ser.binary_to_variant("cord_state", bytes, fixture_abi_yield_function())["pulled"].as_bool();
   }

   /// Runs newuser for `creator` and requires the account-creation refusal; nothing is recorded for `nonce`.
   void require_newuser_frozen( account_name creator, name nonce )
   {
      const uint64_t count = get_sponsor_count(creator);
      BOOST_REQUIRE_EXCEPTION(newuser(creator, nonce, get_public_key(creator, "active")),
                              sysio_assert_message_exception,
                              sysio_assert_message_is(andon_cord::account_creation_frozen_message));
      BOOST_REQUIRE(get_sponsorship(creator, nonce).is_null());
      BOOST_REQUIRE_EQUAL(count, get_sponsor_count(creator));
   }

   /// Clears the account-creation cord without producing a block, so later actions share the clear's block. Two
   /// clears in one block need distinct notes, or the second is a duplicate transaction.
   void clear_account_creation_in_pending_block( const std::string& note = "test" )
   {
      support::push_contract_action_trace(*this, andon_cord::account, andon_ser, config::system_account_name,
                                                     "clearacct"_n, mvo()("note", note),
                                                     {{andon_cord::account, config::active_name}});
   }

   /// Produces blocks so the next pending block, and a newuser pushed into it, falls `buckets` one-second buckets
   /// after the head block's. Block times are multiples of the block interval, so the target is exact.
   void advance_pending_block_by_buckets( uint32_t buckets )
   {
      const fc::microseconds interval = fc::milliseconds(config::block_interval_ms);
      const int64_t head_us = control->head().block_time().time_since_epoch().count();
      const int64_t second_us = fc::seconds(1).count();
      const int64_t target_us = (head_us / second_us + buckets) * second_us;
      // produce_block(skip) lands the produced block at head + skip; the pending block opens one interval later.
      produce_block(fc::microseconds(target_us - head_us - interval.count()));
      BOOST_REQUIRE_EQUAL((control->head().block_time().time_since_epoch().count() + interval.count()) / second_us,
                          target_us / second_us);
   }

   abi_serializer andon_ser;
};

/// A window of one-second buckets.
constexpr uint32_t ACCOUNT_RATE_TEST_WINDOW_SEC = ACCOUNT_RATE_BUCKETS;

/// setacctrate is governance-only and refuses a zero threshold or a window that does not divide into the buckets.
BOOST_FIXTURE_TEST_CASE( setacctrate_requires_governance_and_valid_values, sysio_roa_andon_tester ) try {
   BOOST_REQUIRE_EQUAL(error("missing authority of sysio.roa"),
                       push_action("alice"_n, "setacctrate"_n, mvo()("threshold", uint64_t{5})
                                                                     ("window_sec", ACCOUNT_RATE_TEST_WINDOW_SEC)));
   BOOST_REQUIRE_EQUAL(error("assertion failure with message: threshold must be positive"),
                       set_account_rate(0, ACCOUNT_RATE_TEST_WINDOW_SEC));
   for (uint32_t window_sec : {uint32_t{0}, ACCOUNT_RATE_BUCKETS - 1, ACCOUNT_RATE_BUCKETS + 1})
      BOOST_REQUIRE_EQUAL(error("assertion failure with message: window_sec must be a positive multiple of " +
                                std::to_string(ACCOUNT_RATE_BUCKETS)),
                          set_account_rate(5, window_sec));
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(5, 2 * ACCOUNT_RATE_BUCKETS));
} FC_LOG_AND_RETHROW()

/// The newuser that brings every tier-1 owner's count in the window to the threshold creates its account and
/// pulls the account-creation cord; every later newuser is refused, and the custody cord is untouched.
BOOST_FIXTURE_TEST_CASE( newuser_pulls_account_cord_at_threshold, sysio_roa_andon_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(3, ACCOUNT_RATE_TEST_WINDOW_SEC));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("bob"_n, 1));
   produce_blocks(1);

   create_newuser("alice"_n);
   create_newuser("bob"_n);
   BOOST_REQUIRE(!account_cord_pulled());

   const auto trace = newuser("alice"_n, "third"_n, get_public_key("alice"_n, "active"));
   produce_blocks(1);
   BOOST_REQUIRE(!get_sponsorship("alice"_n, "third"_n).is_null());
   BOOST_REQUIRE(std::any_of(trace->action_traces.begin(), trace->action_traces.end(), [](const auto& at) {
      return at.receiver == andon_cord::account && at.act.name == "pullacct"_n;
   }));
   BOOST_REQUIRE(account_cord_pulled());
   BOOST_REQUIRE_EQUAL("account creation rate reached 3 newuser accounts in " +
                          std::to_string(ACCOUNT_RATE_TEST_WINDOW_SEC) + " s (threshold 3)",
                       account_cord()["reason"].as_string());
   BOOST_REQUIRE(!custody_cord_pulled());

   const int64_t sysio_ram = get_ram_limit("sysio"_n);
   require_newuser_frozen("alice"_n, "fourth"_n);
   require_newuser_frozen("bob"_n, "fourth"_n);
   BOOST_REQUIRE_EQUAL(sysio_ram, get_ram_limit("sysio"_n));
} FC_LOG_AND_RETHROW()

/// Governance pulls and clears the account-creation cord by hand, and a clear starts a new window: the accounts
/// counted before it never count toward the next pull.
BOOST_FIXTURE_TEST_CASE( clearing_account_cord_restarts_the_window, sysio_roa_andon_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(3, ACCOUNT_RATE_TEST_WINDOW_SEC));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   BOOST_REQUIRE_EQUAL(success(), andon_cord::pull_account_creation(*this, andon_ser));
   require_newuser_frozen("alice"_n, "frozen"_n);
   BOOST_REQUIRE_EQUAL(success(), andon_cord::clear_account_creation(*this, andon_ser));

   create_newuser("alice"_n);
   create_newuser("alice"_n);
   create_newuser("alice"_n);
   BOOST_REQUIRE(account_cord_pulled());
   BOOST_REQUIRE_EQUAL(success(), andon_cord::clear_account_creation(*this, andon_ser));

   // All three accounts that pulled the cord are still inside the window, yet two more do not pull it again.
   create_newuser("alice"_n);
   create_newuser("alice"_n);
   BOOST_REQUIRE(!account_cord_pulled());
   create_newuser("alice"_n);
   BOOST_REQUIRE(account_cord_pulled());
} FC_LOG_AND_RETHROW()

/// The window slides one bucket at a time: an account leaves the count once its bucket is a full window old.
BOOST_FIXTURE_TEST_CASE( account_rate_window_slides, sysio_roa_andon_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(3, ACCOUNT_RATE_TEST_WINDOW_SEC));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   create_newuser("alice"_n);
   produce_blocks(1);  // commit before skipping time, or the pending newuser expires
   produce_block(fc::seconds(ACCOUNT_RATE_TEST_WINDOW_SEC / 2));
   create_newuser("alice"_n);
   // The first account's bucket is now a full window old; the second is not.
   produce_blocks(1);  // commit before skipping time, or the pending newuser expires
   produce_block(fc::seconds(ACCOUNT_RATE_TEST_WINDOW_SEC / 2 + 1));
   create_newuser("alice"_n);
   BOOST_REQUIRE(!account_cord_pulled());
   create_newuser("alice"_n);
   BOOST_REQUIRE(account_cord_pulled());
} FC_LOG_AND_RETHROW()

/// After a quiet stretch longer than the window, the count starts from zero.
BOOST_FIXTURE_TEST_CASE( account_rate_window_expires_after_a_quiet_window, sysio_roa_andon_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(3, ACCOUNT_RATE_TEST_WINDOW_SEC));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   create_newuser("alice"_n);
   create_newuser("alice"_n);
   produce_blocks(1);  // commit before skipping time, or the pending newuser expires
   produce_block(fc::seconds(3 * ACCOUNT_RATE_TEST_WINDOW_SEC));
   create_newuser("alice"_n);
   create_newuser("alice"_n);
   BOOST_REQUIRE(!account_cord_pulled());
   create_newuser("alice"_n);
   BOOST_REQUIRE(account_cord_pulled());
} FC_LOG_AND_RETHROW()

/// Changing the window's length restarts the count; changing only the threshold applies it to the live count.
BOOST_FIXTURE_TEST_CASE( setacctrate_applies_to_the_next_newuser, sysio_roa_andon_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(3, ACCOUNT_RATE_TEST_WINDOW_SEC));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   create_newuser("alice"_n);
   create_newuser("alice"_n);
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(3, 2 * ACCOUNT_RATE_TEST_WINDOW_SEC));
   create_newuser("alice"_n);
   create_newuser("alice"_n);
   BOOST_REQUIRE(!account_cord_pulled());

   // Two accounts in the new window; a threshold lowered below that count pulls the cord on the next newuser.
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(2, 2 * ACCOUNT_RATE_TEST_WINDOW_SEC));
   create_newuser("alice"_n);
   BOOST_REQUIRE(account_cord_pulled());
} FC_LOG_AND_RETHROW()

/// Restoring a previous window length before another newuser must not restore its counts.
BOOST_FIXTURE_TEST_CASE( restoring_account_rate_window_length_discards_old_count, sysio_roa_andon_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(3, ACCOUNT_RATE_TEST_WINDOW_SEC));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   create_newuser("alice"_n);
   create_newuser("alice"_n);
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(3, 2 * ACCOUNT_RATE_TEST_WINDOW_SEC));
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(3, ACCOUNT_RATE_TEST_WINDOW_SEC));

   create_newuser("alice"_n);
   create_newuser("alice"_n);
   BOOST_REQUIRE(!account_cord_pulled());
   create_newuser("alice"_n);
   BOOST_REQUIRE(account_cord_pulled());
} FC_LOG_AND_RETHROW()

/// Every newuser after a clear counts, also those in the clear's own block: each clear restarts the window once,
/// even two clears in one block.
BOOST_FIXTURE_TEST_CASE( every_newuser_after_a_clear_counts_in_its_block, sysio_roa_andon_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(3, ACCOUNT_RATE_TEST_WINDOW_SEC));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(success(), andon_cord::pull_account_creation(*this, andon_ser));

   clear_account_creation_in_pending_block();
   create_newuser("alice"_n);
   create_newuser("alice"_n);
   BOOST_REQUIRE(!account_cord_pulled());
   create_newuser("alice"_n);
   BOOST_REQUIRE(account_cord_pulled());

   // A second clear in the same block restarts the window again: the three accounts that pulled the cord do not
   // count, so the next two do not pull it, and the third after it does.
   clear_account_creation_in_pending_block("second clear");
   create_newuser("alice"_n);
   create_newuser("alice"_n);
   BOOST_REQUIRE(!account_cord_pulled());
   create_newuser("alice"_n);
   BOOST_REQUIRE(account_cord_pulled());
} FC_LOG_AND_RETHROW()

/// A clear that lands together with a window-length change restarts the window once, not again on the next newuser.
BOOST_FIXTURE_TEST_CASE( clear_with_window_change_restarts_once, sysio_roa_andon_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(3, ACCOUNT_RATE_TEST_WINDOW_SEC));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(success(), andon_cord::pull_account_creation(*this, andon_ser));
   BOOST_REQUIRE_EQUAL(success(), andon_cord::clear_account_creation(*this, andon_ser));
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(3, 2 * ACCOUNT_RATE_TEST_WINDOW_SEC));

   create_newuser("alice"_n);
   create_newuser("alice"_n);
   BOOST_REQUIRE(!account_cord_pulled());
   create_newuser("alice"_n);
   BOOST_REQUIRE(account_cord_pulled());
} FC_LOG_AND_RETHROW()

/// An account still counts in the window's last bucket, 59 buckets on, and is gone a bucket later.
BOOST_AUTO_TEST_CASE( account_rate_window_edge ) try {
   for (const auto& [buckets_later, pulls] : {std::pair{ACCOUNT_RATE_BUCKETS - 1, true},
                                              std::pair{ACCOUNT_RATE_BUCKETS, false}}) {
      BOOST_TEST_CONTEXT("second newuser " << buckets_later << " buckets after the first") {
         sysio_roa_andon_tester t;
         BOOST_REQUIRE_EQUAL(t.success(), t.set_account_rate(2, ACCOUNT_RATE_TEST_WINDOW_SEC));
         BOOST_REQUIRE_EQUAL(t.success(), t.regnodeowner("alice"_n, 1));
         t.produce_blocks(1);
         t.create_newuser("alice"_n);
         t.produce_blocks(1);  // the head block now holds the first newuser
         t.advance_pending_block_by_buckets(buckets_later);
         t.create_newuser("alice"_n);
         BOOST_REQUIRE_EQUAL(pulls, t.account_cord_pulled());
      }
   }
} FC_LOG_AND_RETHROW()

/// Without setacctrate, newuser counts against DEFAULT_ACCOUNT_RATE_THRESHOLD over DEFAULT_ACCOUNT_RATE_WINDOW_SEC:
/// governance setting exactly the defaults changes nothing, so the live count reaches the threshold on the same
/// newuser either way. Probed by setting the default window with a threshold of the count already made plus one.
BOOST_FIXTURE_TEST_CASE( account_rate_defaults_before_setacctrate, sysio_roa_andon_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);
   for (int i = 0; i < 5; ++i) create_newuser("alice"_n);
   BOOST_REQUIRE(!account_cord_pulled());
   // Same window as the default, so the five accounts stay counted; the sixth reaches a threshold of six. The
   // default threshold's value itself is not exercised here: reaching it takes 90,000 accounts.
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(6, DEFAULT_ACCOUNT_RATE_WINDOW_SEC));
   create_newuser("alice"_n);
   BOOST_REQUIRE(account_cord_pulled());
} FC_LOG_AND_RETHROW()

/// Node-owner registration's account creation (newnameduser) is exempt: it neither counts toward the rate nor
/// stops while the account-creation cord is pulled.
BOOST_FIXTURE_TEST_CASE( newnameduser_is_exempt_from_account_cord, sysio_roa_andon_tester ) try {
   auto& rlm = control->get_resource_limits_manager();
   int64_t n, cpu;
   BOOST_REQUIRE_EQUAL(success(), set_account_rate(1, ACCOUNT_RATE_TEST_WINDOW_SEC));
   BOOST_REQUIRE_EQUAL(success(), andon_cord::pull_account_creation(*this, andon_ser));

   int64_t sysio_q0;  rlm.get_account_limits("sysio"_n, sysio_q0, n, cpu);
   const auto pub = get_public_key("alice"_n, "owner");
   BOOST_REQUIRE_EQUAL(success(),
      push_action(ROA, "newnameduser"_n, mvo()("account", "vanityname")("pubkey", pub)("tier", 2)));
   produce_blocks();
   int64_t sysio_q1;  rlm.get_account_limits("sysio"_n, sysio_q1, n, cpu);
   BOOST_REQUIRE_EQUAL(sysio_q0 - sysio_q1, (int64_t)newaccount_ram);

   // Cleared, a threshold of one still lets newnameduser through without pulling: it is not counted.
   BOOST_REQUIRE_EQUAL(success(), andon_cord::clear_account_creation(*this, andon_ser));
   BOOST_REQUIRE_EQUAL(success(),
      push_action(ROA, "newnameduser"_n, mvo()("account", "othervanity")("pubkey", pub)("tier", 2)));
   produce_blocks();
   BOOST_REQUIRE(!account_cord_pulled());
} FC_LOG_AND_RETHROW()

/// Near the top of uint64 the multiplier bound saturates: from 2^63 a doubling exceeds uint64, so the
/// bound is uint64 max rather than a wrapped value that would refuse every raise.
BOOST_FIXTURE_TEST_CASE( raiseacctlim_bound_saturates_at_uint64_max, sysio_roa_tester ) try {
   constexpr uint64_t max_limit = std::numeric_limits<uint64_t>::max();
   constexpr uint64_t half_max  = max_limit / 2 + 1;
   BOOST_REQUIRE_EQUAL(success(), set_account_limit(half_max, DOUBLE_BPS));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   raise_account_limit("alice"_n, max_limit);
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(max_limit, get_sponsorcount("alice"_n)["raised_limit"].as<uint64_t>());
   BOOST_REQUIRE_EXCEPTION(raise_account_limit("alice"_n, max_limit),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(raise_not_above_current_message(max_limit)));
} FC_LOG_AND_RETHROW()

/// An owner's limit is the larger of the default and the limit it raised to: raising the default
/// lifts every owner below it, lowering it leaves raised limits alone, and an owner already past a
/// lowered default cannot sponsor until it raises above its count again.
BOOST_FIXTURE_TEST_CASE( account_limit_follows_default_changes, sysio_roa_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), set_account_limit(2, DOUBLE_BPS));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("bob"_n, 1));
   produce_blocks(1);

   raise_account_limit("alice"_n, 3);
   create_newuser("bob"_n);
   create_newuser("bob"_n);
   produce_blocks(1);

   // Raised default: alice's raised 3 is now below the default, so 5 is her limit.
   BOOST_REQUIRE_EQUAL(success(), set_account_limit(5, DOUBLE_BPS));
   BOOST_REQUIRE_EXCEPTION(raise_account_limit("alice"_n, 5),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(raise_not_above_current_message(5)));

   // Lowered default: alice keeps her raised 3; bob, never raised, drops to 1 below his count of 2.
   BOOST_REQUIRE_EQUAL(success(), set_account_limit(1, DOUBLE_BPS));
   BOOST_REQUIRE_EXCEPTION(raise_account_limit("alice"_n, 3),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(raise_not_above_current_message(3)));
   BOOST_REQUIRE_EXCEPTION(newuser("bob"_n, "lowered"_n, get_public_key("bob"_n, "active")),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(account_limit_reached_message(1)));

   // Bob climbs back past his count one raise at a time.
   raise_account_limit("bob"_n, 2);
   produce_blocks(1);
   BOOST_REQUIRE_EXCEPTION(newuser("bob"_n, "atcount"_n, get_public_key("bob"_n, "active")),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(account_limit_reached_message(2)));
   raise_account_limit("bob"_n, 4);
   create_newuser("bob"_n);
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(3, get_sponsor_count("bob"_n));
} FC_LOG_AND_RETHROW()

/// Only a registered tier-1 owner has an account limit to raise.
BOOST_FIXTURE_TEST_CASE( raiseacctlim_is_tier1_only, sysio_roa_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("bob"_n, 2));
   produce_blocks(1);

   BOOST_REQUIRE_EXCEPTION(raise_account_limit("bob"_n, DEFAULT_ACCOUNT_LIMIT + 1),
                           sysio_assert_message_exception, sysio_assert_message_is(RAISE_NOT_TIER1_OWNER));
   BOOST_REQUIRE_EXCEPTION(raise_account_limit("carol"_n, DEFAULT_ACCOUNT_LIMIT + 1),
                           sysio_assert_message_exception, sysio_assert_message_is(RAISE_NOT_TIER1_OWNER));
   BOOST_REQUIRE(get_sponsorcount("bob"_n).is_null());
   BOOST_REQUIRE(get_sponsorcount("carol"_n).is_null());
} FC_LOG_AND_RETHROW()

/// Only the owner can raise its own limit.
BOOST_FIXTURE_TEST_CASE( raiseacctlim_requires_owner_authority, sysio_roa_tester ) try {
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   BOOST_REQUIRE_THROW(base_tester::push_action(ROA, "raiseacctlim"_n,
                                                vector<permission_level>{{"bob"_n, config::sysio_payer_name},
                                                                         {"bob"_n, config::active_name}},
                                                mvo()("owner", "alice"_n)("new_limit", DEFAULT_ACCOUNT_LIMIT + 1)),
                       missing_auth_exception);
   BOOST_REQUIRE(get_sponsorcount("alice"_n).is_null());
} FC_LOG_AND_RETHROW()

/// The first raise creates the owner's sponsorcount row and bills it to the owner: a 24-byte value
/// and a 16-byte (scope, owner) key over the 112-byte kv_object overhead. Later raises only rewrite it.
BOOST_FIXTURE_TEST_CASE( raiseacctlim_bills_sponsorcount_row_to_owner, sysio_roa_tester ) try {
   constexpr int64_t sponsorcount_row_bytes = 152;
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks(1);

   const auto& rlm = control->get_resource_limits_manager();
   const int64_t alice_before = rlm.get_account_ram_usage("alice"_n);
   const int64_t roa_before   = rlm.get_account_ram_usage(ROA);
   raise_account_limit("alice"_n, DEFAULT_ACCOUNT_LIMIT + 1);
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(sponsorcount_row_bytes, rlm.get_account_ram_usage("alice"_n) - alice_before);
   BOOST_REQUIRE_EQUAL(roa_before, rlm.get_account_ram_usage(ROA));

   const int64_t alice_after_first = rlm.get_account_ram_usage("alice"_n);
   raise_account_limit("alice"_n, DEFAULT_ACCOUNT_LIMIT + 2);
   produce_blocks(1);
   BOOST_REQUIRE_EQUAL(alice_after_first, rlm.get_account_ram_usage("alice"_n));
} FC_LOG_AND_RETHROW()

/// setacctlim is governance-only and refuses a zero default or a multiplier that could not grow a limit.
BOOST_FIXTURE_TEST_CASE( setacctlim_requires_governance_and_valid_values, sysio_roa_tester ) try {
   BOOST_REQUIRE_EQUAL(error("missing authority of sysio.roa"),
                       push_action("alice"_n, "setacctlim"_n, mvo()
                          ("default_limit", uint64_t{5})
                          ("max_raise_multiplier_bps", DOUBLE_BPS)));
   BOOST_REQUIRE_EQUAL(error("assertion failure with message: default_limit must be positive"),
                       set_account_limit(0, DOUBLE_BPS));
   BOOST_REQUIRE_EQUAL(error(RAISE_MULTIPLIER_TOO_SMALL), set_account_limit(5, BPS_DENOMINATOR));
   BOOST_REQUIRE_EQUAL(error(RAISE_MULTIPLIER_TOO_SMALL), set_account_limit(5, 0));

   // None of the refused calls changed the defaults.
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   BOOST_REQUIRE_EXCEPTION(raise_account_limit("alice"_n, DEFAULT_ACCOUNT_LIMIT),
                           sysio_assert_message_exception,
                           sysio_assert_message_is(raise_not_above_current_message(DEFAULT_ACCOUNT_LIMIT)));
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( verify_ram, sysio_roa_tester ) try {
   // system contract + init + emission config already done in base constructor

   // roa has been activated with NODE_DADDY as a node owner
   // Accounts already created with ROA policy { "alice"_n, "bob"_n, "carol"_n, "darcy"_n }
   int64_t ram; int64_t net; int64_t cpu;
   control->get_resource_limits_manager().get_account_limits( "sysio"_n, ram, net, cpu );
   const int64_t initial_sysio_ram = ram;
   control->get_resource_limits_manager().get_account_limits( "sysio.acct"_n, ram, net, cpu );
   BOOST_TEST(ram == newaccount_ram); // just itself

   // create all node owners
   std::array<account_name, 21> node_owners = { NODE_DADDY };
   for (size_t i = 1 ; i < node_owners.size() ; i++) {
      std::string n = std::string("nodeowner").append(1, 'a' + i);
      node_owners[i] = account_name(n);
      create_accounts({node_owners[i]}, false, false, false, false);
      register_node_owner(node_owners[i], 1);
      control->get_resource_limits_manager().get_account_limits( node_owners[i], ram, net, cpu );
      BOOST_TEST(ram == newaccount_ram + 80l*104); // creation gift (newaccount_ram) kept + personal (80 units * 104 bytes_per_unit)
      BOOST_TEST(net == 500);
      BOOST_TEST(cpu == 500);
   }
   produce_block();

   // verify initial conditions of ROA accounts
   control->get_resource_limits_manager().get_account_limits( "sysio"_n, ram, net, cpu );
   // Registration grants sysio nothing (activateroa carved its share out up front). The quota is lower by
   // the gift each plain newaccount above drew from it.
   const int64_t roa_sysio_ram = initial_sysio_ram - (int64_t)(node_owners.size() - 1) * (int64_t)newaccount_ram;
   BOOST_TEST(ram == roa_sysio_ram);
   BOOST_TEST(get_ram_limit(ROA) == ram_usage(ROA)); // sysio.roa holds no pool, and registration billed it nothing
   control->get_resource_limits_manager().get_account_limits( "sysio.acct"_n, ram, net, cpu );
   BOOST_TEST(ram == newaccount_ram); // just itself

   // create a roa::newuser and verify resources
   auto newuser = create_newuser(node_owners[2]);
   produce_block();
   control->get_resource_limits_manager().get_account_limits( "sysio.acct"_n, ram, net, cpu );
   BOOST_TEST(ram == newaccount_ram); // resource_limits of sysio.acct is the same, ram is gifted to new account
   control->get_resource_limits_manager().get_account_limits( newuser, ram, net, cpu );
   BOOST_TEST(ram == newaccount_ram); // newuser has gifted amount of ram
   BOOST_TEST(net == 0);
   BOOST_TEST(cpu == 0);
   auto p = get_policy("sysio"_n, "sysio"_n);
   BOOST_TEST(p.is_null()); // no policy for sysio
   p = get_policy(newuser, "sysio"_n);
   BOOST_TEST(p.is_null()); // no policy for newuser
   p = get_policy(newuser, node_owners[2]);
   BOOST_TEST(p.is_null()); // no policy for newuser
   BOOST_TEST(get_ram_limit("sysio"_n) == roa_sysio_ram-newaccount_ram); // sysio ram gifted to newuser; recorded on the sysio.acct policy
   p = get_policy("sysio.acct"_n, "sysio"_n);
   BOOST_TEST(p["net_weight"].as_string() == "0.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "0.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "0.0011 SYS");  // (newaccount_ram=1144 / bytes_per_unit=104) == 11

   // create another roa::newuser and verify resources
   auto newuser2 = create_newuser(node_owners[2]);
   produce_block();
   control->get_resource_limits_manager().get_account_limits( "sysio.acct"_n, ram, net, cpu );
   BOOST_TEST(ram == newaccount_ram); // resource_limits of sysio.acct is the same, ram is gifted to new account
   control->get_resource_limits_manager().get_account_limits( newuser2, ram, net, cpu );
   BOOST_TEST(ram == newaccount_ram); // newuser has gifted amount of ram
   BOOST_TEST(net == 0);
   BOOST_TEST(cpu == 0);
   p = get_policy("sysio"_n, "sysio"_n);
   BOOST_TEST(p.is_null()); // no policy for sysio
   p = get_policy(newuser2, "sysio"_n);
   BOOST_TEST(p.is_null()); // no policy for newuser
   p = get_policy(newuser2, node_owners[2]);
   BOOST_TEST(p.is_null()); // no policy for newuser
   BOOST_TEST(get_ram_limit("sysio"_n) == roa_sysio_ram-2*newaccount_ram); // sysio ram gifted to newuser & newuser2; recorded on the sysio.acct policy
   p = get_policy("sysio.acct"_n, "sysio"_n);
   BOOST_TEST(p["net_weight"].as_string() == "0.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "0.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "0.0022 SYS");  // 2*(newaccount_ram=1144 / bytes_per_unit=104) == 22

   // Provide newuser a policy and verify resources
   add_roa_policy(node_owners[2], newuser, "32.0000 SYS", "32.0000 SYS", "32.0000 SYS", 0, 0);
   produce_block();
   control->get_resource_limits_manager().get_account_limits( "sysio.acct"_n, ram, net, cpu );
   BOOST_TEST(ram == newaccount_ram); // resource_limits of sysio.acct is the same, ram is gifted to new account
   control->get_resource_limits_manager().get_account_limits( newuser, ram, net, cpu );
   BOOST_TEST(ram == newaccount_ram+(320000l*104)); // gifted ram plus the policy ram
   BOOST_TEST(net == 320000l);
   BOOST_TEST(cpu == 320000l);
   p = get_policy("sysio"_n, "sysio"_n);
   BOOST_TEST(p.is_null()); // no policy for sysio
   p = get_policy(newuser, "sysio"_n);
   BOOST_TEST(p.is_null()); // policy provided by node_owners[2], not sysio
   p = get_policy(newuser, node_owners[2]);
   BOOST_TEST(p["net_weight"].as_string() == "32.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "32.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "32.0000 SYS"); // new policy does not include the gifted RAM from sysio
   BOOST_TEST(get_ram_limit("sysio"_n) == roa_sysio_ram-2*newaccount_ram); // sysio ram not changed for a policy, same as before
   p = get_policy("sysio.acct"_n, "sysio"_n); // sysio.acct policy not changed for a user policy
   BOOST_TEST(p["net_weight"].as_string() == "0.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "0.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "0.0022 SYS"); // 2*(newaccount_ram=1144 / bytes_per_unit=104) == 22 (nothing for policy)

   // Expand policy and verify resources:     net           cpu            ram
   expand_roa_policy(node_owners[2], newuser, "5.0000 SYS", "10.0000 SYS", "15.0000 SYS", 0);
   produce_block();
   control->get_resource_limits_manager().get_account_limits( "sysio.acct"_n, ram, net, cpu );
   BOOST_TEST(ram == newaccount_ram); // resource_limits of sysio.acct is the same, ram is gifted to new account
   control->get_resource_limits_manager().get_account_limits( newuser, ram, net, cpu );
   BOOST_TEST(ram == newaccount_ram+(320000l*104)+(150000l*104)); // gifted ram plus the policy ram
   BOOST_TEST(net == 320000+50000);
   BOOST_TEST(cpu == 320000+100000);
   p = get_policy("sysio"_n, "sysio"_n);
   BOOST_TEST(p.is_null()); // no policy for sysio
   p = get_policy(newuser, "sysio"_n);
   BOOST_TEST(p.is_null()); // policy provided by node_owners[2], not sysio
   p = get_policy(newuser, node_owners[2]);
   BOOST_TEST(p["net_weight"].as_string() == "37.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "42.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "47.0000 SYS"); // policy does not include the gifted RAM from sysio
   BOOST_TEST(get_ram_limit("sysio"_n) == roa_sysio_ram-2*newaccount_ram); // sysio ram not changed for a policy, same as before
   p = get_policy("sysio.acct"_n, "sysio"_n); // sysio.acct policy not changed for a user policy
   BOOST_TEST(p["net_weight"].as_string() == "0.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "0.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "0.0022 SYS"); // 2*(newaccount_ram=1144 / bytes_per_unit=104) == 22 (nothing for policy)

   // Add policy from another node owner:     net           cpu            ram
   add_roa_policy(node_owners[3], newuser, "1.0000 SYS", "2.0000 SYS", "3.0000 SYS", 0, 0);
   produce_block();
   control->get_resource_limits_manager().get_account_limits( "sysio.acct"_n, ram, net, cpu );
   BOOST_TEST(ram == newaccount_ram); // resource_limits of sysio.acct is the same, ram is gifted to new account
   control->get_resource_limits_manager().get_account_limits( newuser, ram, net, cpu );
   BOOST_TEST(ram == newaccount_ram+(320000l*104)+(150000l*104)+(30000l*104)); // gifted ram plus the policy ram
   BOOST_TEST(net == 320000l+50000l+10000l);
   BOOST_TEST(cpu == 320000l+100000l+20000l);
   p = get_policy("sysio"_n, "sysio"_n);
   BOOST_TEST(p.is_null()); // no policy for sysio
   p = get_policy(newuser, "sysio"_n);
   BOOST_TEST(p.is_null()); // policy provided by node_owners[2], not sysio
   p = get_policy(newuser, node_owners[2]); // node owner 2
   BOOST_TEST(p["net_weight"].as_string() == "37.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "42.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "47.0000 SYS");
   p = get_policy(newuser, node_owners[3]); // node owner 3
   BOOST_TEST(p["net_weight"].as_string() == "1.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "2.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "3.0000 SYS");
   BOOST_TEST(get_ram_limit("sysio"_n) == roa_sysio_ram-2*newaccount_ram); // sysio ram not changed for a policy, same as before
   p = get_policy("sysio.acct"_n, "sysio"_n); // sysio.acct policy not changed for a user policy
   BOOST_TEST(p["net_weight"].as_string() == "0.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "0.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "0.0022 SYS"); // 2*(newaccount_ram=1144 / bytes_per_unit=104) == 22 (nothing for policy)

   produce_block();

} FC_LOG_AND_RETHROW()

// The byte price must keep newaccount_ram evenly divisible: newuser/newnameduser convert the fixed
// newaccount_ram seed to policy units by integer division while moving the full newaccount_ram bytes,
// so an indivisible price under-records the sysio.acct policy. activateroa and setbyteprice share
// check_divisible_byte_price; exercise it here through setbyteprice (roa is already active, activated
// by the bootstrap with the divisible default 104).
BOOST_FIXTURE_TEST_CASE( byteprice_divisibility_guard, sysio_roa_tester ) try {
   BOOST_REQUIRE_EXCEPTION(
      base_tester::push_action(ROA, "setbyteprice"_n, ROA, mvo()("bytes_per_unit", newaccount_ram + 1)),
      sysio_assert_message_exception,
      sysio_assert_message_is("newaccount_ram needs to be evenly divisible to avoid dust"));

   // zero would divide-by-zero in the unit conversion; rejected up front.
   BOOST_REQUIRE_EXCEPTION(
      base_tester::push_action(ROA, "setbyteprice"_n, ROA, mvo()("bytes_per_unit", 0)),
      sysio_assert_message_exception,
      sysio_assert_message_is("bytes_per_unit must be positive"));

   // a divisible price is accepted (newaccount_ram % 104 == 0).
   base_tester::push_action(ROA, "setbyteprice"_n, ROA, mvo()("bytes_per_unit", 104));
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( extend_policy_test, sysio_roa_tester ) try {
    auto result = regnodeowner("alice"_n, 1);
    BOOST_REQUIRE_EQUAL(success(), result);
    produce_blocks(1);

    result = regnodeowner("bob"_n, 1);
    BOOST_REQUIRE_EQUAL(success(), result);
    produce_blocks(1);

    auto p = get_policy("alice"_n, "alice"_n);
    BOOST_TEST(p["owner"].as_string() == "alice");
    BOOST_TEST(p["issuer"].as_string() == "alice");
    BOOST_TEST(p["bytes_per_unit"].as_string() == "104");
    BOOST_TEST(p["time_block"].as_string() == "1");
    // Registration writes no sysio grant policy; activateroa funded sysio's pool up front.
    BOOST_TEST(get_policy("sysio"_n, "alice"_n).is_null());

    // extend policy
    extend_policy("alice"_n, "alice"_n, 42);

    p = get_policy("alice"_n, "alice"_n);
    BOOST_TEST(p["owner"].as_string() == "alice");
    BOOST_TEST(p["issuer"].as_string() == "alice");
    BOOST_TEST(p["time_block"].as_string() == "42");

    result = extend_policy("alice"_n, "alice"_n, 42);
    BOOST_REQUIRE_EQUAL(error("assertion failure with message: Cannot reduce a policies existing time_block"), result);

    result = extend_policy("sysio"_n, "alice"_n, 42);
    BOOST_REQUIRE_EQUAL(error("assertion failure with message: Policy does not exist under this issuer for this owner"), result);

    // A node owner may still grant sysio extra RAM voluntarily, as an ordinary RAM-only policy.
    add_roa_policy("alice"_n, "sysio"_n, "0.0000 SYS", "0.0000 SYS", "500.0000 SYS", 0, 0);
    expand_roa_policy("alice"_n, "sysio"_n, "0.0000 SYS", "0.0000 SYS", "1.0000 SYS", 0);

    p = get_policy("sysio"_n, "alice"_n);
    BOOST_TEST(p["cpu_weight"].as_string() == "0.0000 SYS");
    BOOST_TEST(p["ram_weight"].as_string() == "501.0000 SYS");
    BOOST_TEST(p["time_block"].as_string() == "0");

} FC_LOG_AND_RETHROW()

// Verifies that reducepolicy decreases the owner's chain RAM limit by exactly the reclaimed bytes.
BOOST_FIXTURE_TEST_CASE( reducepolicy_ram_accounting, sysio_roa_tester ) try {
   // system contract + init + emission config already done in base constructor

   // Register node owners (need 21 for ROA activation)
   std::array<account_name, 21> node_owners = { NODE_DADDY };
   for (size_t i = 1; i < node_owners.size(); i++) {
      std::string n = std::string("nodeowner").append(1, 'a' + i);
      node_owners[i] = account_name(n);
      create_accounts({node_owners[i]}, false, false, false, false);
      register_node_owner(node_owners[i], 1);
   }
   produce_block();

   // Create a user and add a policy with time_block=0 (immediately reducible)
   auto user = create_newuser(node_owners[2]);
   produce_block();

   add_roa_policy(node_owners[2], user, "32.0000 SYS", "32.0000 SYS", "32.0000 SYS", 0, 0);
   produce_block();

   // Record pre-reduce state
   int64_t ram, net, cpu;
   control->get_resource_limits_manager().get_account_limits(user, ram, net, cpu);
   const int64_t pre_ram = ram;

   // Verify initial state: newaccount_ram + policy RAM (320000 * 104 = 33,280,000)
   BOOST_TEST(ram == (int64_t)(newaccount_ram + 320000l * 104));
   BOOST_TEST(net == 320000);
   BOOST_TEST(cpu == 320000);

   // Reduce the policy by half
   reduce_roa_policy(node_owners[2], user, "16.0000 SYS", "16.0000 SYS", "16.0000 SYS", 0);
   produce_block();

   // Verify post-reduce state
   control->get_resource_limits_manager().get_account_limits(user, ram, net, cpu);

   // The RAM limit decreases by the reclaimed bytes (160000 * 104)
   BOOST_TEST(ram == pre_ram - 160000l * 104);

   // Verify NET/CPU decreased correctly
   BOOST_TEST(net == 160000);
   BOOST_TEST(cpu == 160000);

   // Verify policy updated
   auto p = get_policy(user, node_owners[2]);
   BOOST_TEST(p["net_weight"].as_string() == "16.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "16.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "16.0000 SYS");

} FC_LOG_AND_RETHROW()

// Verifies that reducing an entire policy to zero correctly removes it and
// that a second reducepolicy on a different policy also works correctly.
BOOST_FIXTURE_TEST_CASE( reducepolicy_full_then_second, sysio_roa_tester ) try {
   // system contract + init + emission config already done in base constructor

   std::array<account_name, 21> node_owners = { NODE_DADDY };
   for (size_t i = 1; i < node_owners.size(); i++) {
      std::string n = std::string("nodeowner").append(1, 'a' + i);
      node_owners[i] = account_name(n);
      create_accounts({node_owners[i]}, false, false, false, false);
      register_node_owner(node_owners[i], 1);
   }
   produce_block();

   auto user = create_newuser(node_owners[2]);
   produce_block();

   // Add two policies from different node owners
   add_roa_policy(node_owners[2], user, "10.0000 SYS", "10.0000 SYS", "10.0000 SYS", 0, 0);
   add_roa_policy(node_owners[3], user, "20.0000 SYS", "20.0000 SYS", "20.0000 SYS", 0, 0);
   produce_block();

   int64_t ram, net, cpu;
   control->get_resource_limits_manager().get_account_limits(user, ram, net, cpu);
   // newaccount_ram + (100000+200000)*104
   BOOST_TEST(ram == (int64_t)(newaccount_ram + 100000l * 104 + 200000l * 104));
   BOOST_TEST(net == 100000 + 200000);
   BOOST_TEST(cpu == 100000 + 200000);

   // Fully reduce the first policy
   reduce_roa_policy(node_owners[2], user, "10.0000 SYS", "10.0000 SYS", "10.0000 SYS", 0);
   produce_block();

   control->get_resource_limits_manager().get_account_limits(user, ram, net, cpu);

   // Only the second policy's RAM remains plus newaccount_ram
   BOOST_TEST(ram == (int64_t)(newaccount_ram + 200000l * 104));
   BOOST_TEST(net == 200000);
   BOOST_TEST(cpu == 200000);

   // First policy should be removed
   auto p = get_policy(user, node_owners[2]);
   BOOST_TEST(p.is_null());

   // Second policy still intact
   p = get_policy(user, node_owners[3]);
   BOOST_TEST(p["net_weight"].as_string() == "20.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "20.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "20.0000 SYS");

   // Now reduce the second policy partially
   reduce_roa_policy(node_owners[3], user, "5.0000 SYS", "5.0000 SYS", "5.0000 SYS", 0);
   produce_block();

   control->get_resource_limits_manager().get_account_limits(user, ram, net, cpu);

   BOOST_TEST(ram == (int64_t)(newaccount_ram + 150000l * 104));
   BOOST_TEST(net == 150000);
   BOOST_TEST(cpu == 150000);

} FC_LOG_AND_RETHROW()

// Verifies that creating multiple users draws exactly their account RAM from sysio's pool.
BOOST_FIXTURE_TEST_CASE( newuser_sysio_ram_decreases, sysio_roa_tester ) try {
   // system contract + init + emission config already done in base constructor

   std::array<account_name, 21> node_owners = { NODE_DADDY };
   for (size_t i = 1; i < node_owners.size(); i++) {
      std::string n = std::string("nodeowner").append(1, 'a' + i);
      node_owners[i] = account_name(n);
      create_accounts({node_owners[i]}, false, false, false, false);
      register_node_owner(node_owners[i], 1);
   }
   produce_block();

   // Record sysio's initial RAM and the RAM recorded as gifted for account creation
   int64_t sysio_ram_before = get_ram_limit("sysio"_n);
   BOOST_TEST(sysio_ram_before > 0);
   const int64_t gifted_before = get_policy("sysio.acct"_n, "sysio"_n)["ram_weight"].as<asset>().get_amount();

   // Create 5 users - each should subtract newaccount_ram from sysio
   for (int i = 0; i < 5; i++) {
      create_newuser(node_owners[2]);
      produce_block();
   }

   int64_t sysio_ram_after = get_ram_limit("sysio"_n);

   // Sysio's pool should have decreased by exactly 5 * newaccount_ram
   BOOST_TEST(sysio_ram_after == sysio_ram_before - 5 * (int64_t)newaccount_ram);
   BOOST_TEST(sysio_ram_after > 0);  // should still be positive

   // The sysio.acct policy records the same 5 * newaccount_ram, in units of bytes_per_unit (104)
   const int64_t gifted_after = get_policy("sysio.acct"_n, "sysio"_n)["ram_weight"].as<asset>().get_amount();
   BOOST_TEST((gifted_after - gifted_before) * 104 == 5 * (int64_t)newaccount_ram);

} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// Helper fixture: sysio_roa_tester with system contract + 21 node owners
// ---------------------------------------------------------------------------
class sysio_roa_full_tester : public sysio_roa_tester {
public:
   std::array<account_name, 21> node_owners;

   sysio_roa_full_tester() {
      // system contract + init + emission config already done in base constructor

      node_owners[0] = NODE_DADDY;
      for (size_t i = 1; i < node_owners.size(); i++) {
         std::string n = std::string("nodeowner").append(1, 'a' + i);
         node_owners[i] = account_name(n);
         create_accounts({node_owners[i]}, false, false, false, false);
         register_node_owner(node_owners[i], 1);
      }
      produce_block();
   }

   /// Assert an onboarded session is actually usable: the linkauth resolves sysio::reqauth to
   /// exactly the session permission, and the session key alone satisfies the resulting
   /// authorization. Without this the onboarding cases would pass on a linkauth that had become a
   /// no-op or named the wrong requirement, since permission existence and hierarchy say nothing
   /// about the link.
   ///
   /// Built as a bare action rather than push_reqauth because sysio carries the system contract in
   /// this fixture, so reqauth is absent from its ABI; reqauth's payload is just the account name.
   void check_session_is_live( account_name user, account_name issuer ) {
      const auto& authmgr = control->get_authorization_manager();

      // Resolve the requirement explicitly. check_authorization alone is not sufficient: a link to
      // sysio.any makes lookup_minimum_permission return empty, which skips the relevance check
      // entirely, so the key check below would bless an overbroad requirement. Only a link naming a
      // permission the child does not satisfy -- active, say -- would throw on its own.
      const auto minimum = authmgr.lookup_minimum_permission( user, config::system_account_name,
                                                              "reqauth"_n );
      BOOST_REQUIRE( minimum.has_value() );
      BOOST_REQUIRE( *minimum == "session"_n );

      action reqauth_act;
      reqauth_act.account       = config::system_account_name;
      reqauth_act.name          = "reqauth"_n;
      reqauth_act.authorization = { permission_level{user, "session"_n} };
      reqauth_act.data          = fc::raw::pack( user );

      BOOST_CHECK_NO_THROW( authmgr.check_authorization(
         { reqauth_act }, { get_public_key( issuer, "session" ) } ) );
   }
};

// Session-key onboarding paid for by a ROA grant: what can and cannot share a transaction. sysio's sponsorship of
// permissions and links is switched off here, so the account pays for them as it would past the sponsorship caps.
//
// RAM is verified once at transaction finalize rather than per action, so a ROA grant and the
// spending of that grant may ride in the same transaction -- nothing can land in between and
// consume it.
//
// Authorization, by contrast, is decided for every TOP-LEVEL action before any of them executes
// (controller checks the whole action list, then calls trx_context.exec()). Two top-level
// updateauth actions therefore cannot create a permission and its child together: the child's
// parent lookup runs while the parent does not yet exist.
//
// That restriction is specific to the top-level path. An INLINE action is authorized during
// execution, by which time the parent exists -- see session_onboarding_single_transaction_via_inline
// for the one-transaction shape a contract-managed onboarding can actually use.
BOOST_FIXTURE_TEST_CASE( session_onboarding_grant_and_setup, sysio_roa_full_tester ) try {
   const auto issuer = node_owners[2];
   const auto sessmgr = "sessmgr"_n;   // stands in for the dapp's reaper contract
   create_accounts( {sessmgr}, false, false, false, false );
   const auto user   = create_newuser( issuer );
   base_tester::push_action( config::system_account_name, "setauthspon"_n, config::system_account_name,
                             mvo()( "max_account_bytes", 0 ) );
   produce_block();

   // create_newuser seeds the account with the creator's active key, so one signature satisfies
   // both the issuer and the user authorizations below.
   const auto signing_key = get_private_key( issuer, "active" );
   const vector<permission_level> as_user{{user, config::active_name}};

   const authority gate_auth( 1, {}, {{{sessmgr, config::sysio_code_name}, 1}} );
   const authority session_auth( 1, {{get_public_key( issuer, "session" ), 1}}, {} );

   auto make_gate = [&]{ return updateauth{ .account = user, .permission = "sessgate"_n,
                                            .parent  = config::active_name, .auth = gate_auth }; };
   auto make_child = [&]{ return updateauth{ .account = user, .permission = "session"_n,
                                             .parent  = "sessgate"_n, .auth = session_auth }; };
   auto addpolicy_action = [&]{
      return get_action( config::roa_account_name, "addpolicy"_n,
                         vector<permission_level>{{issuer, config::active_name}},
                         mvo()( "owner", user )( "issuer", issuer )
                              ( "net_weight", "0.0000 SYS" )( "cpu_weight", "0.0000 SYS" )
                              ( "ram_weight", "0.0010 SYS" )   // 10 units of RAM
                              ( "time_block", 0 )( "network_gen", 0 ) );
   };
   auto sign_and_push = [&]( signed_transaction& trx ) {
      set_transaction_headers( trx );
      trx.sign( signing_key, control->get_chain_id() );
      return push_transaction( trx );
   };

   const auto& authmgr = control->get_authorization_manager();

   // Without a grant, even the code-only parent alone exceeds the creation gift.
   {
      signed_transaction trx;
      trx.actions.emplace_back( as_user, make_gate() );
      BOOST_CHECK_THROW( sign_and_push( trx ), ram_usage_exceeded );
   }
   produce_block();
   BOOST_REQUIRE( authmgr.find_permission( {user, "sessgate"_n} ) == nullptr );

   // Parent and child cannot be created together, even with the grant present: the child's
   // authorization check resolves its parent before the parent's action has run.
   {
      signed_transaction trx;
      trx.actions.emplace_back( addpolicy_action() );
      trx.actions.emplace_back( as_user, make_gate() );
      trx.actions.emplace_back( as_user, make_child() );
      BOOST_CHECK_THROW( sign_and_push( trx ), permission_query_exception );
   }
   produce_block();
   BOOST_REQUIRE( authmgr.find_permission( {user, "sessgate"_n} ) == nullptr ); // whole trx reverted

   // Grant and parent together: atomic, so the grant cannot be intercepted and spent elsewhere.
   {
      signed_transaction trx;
      trx.actions.emplace_back( addpolicy_action() );
      trx.actions.emplace_back( as_user, make_gate() );
      sign_and_push( trx );
   }
   produce_block();
   BOOST_REQUIRE( authmgr.find_permission( {user, "sessgate"_n} ) != nullptr );

   // Child and its link follow in a second transaction, paid for out of the same grant.
   {
      signed_transaction trx;
      trx.actions.emplace_back( as_user, make_child() );
      trx.actions.emplace_back( as_user, linkauth{ user, "sysio"_n, "reqauth"_n, "session"_n } );
      sign_and_push( trx );
   }
   produce_block();
   BOOST_REQUIRE( authmgr.find_permission( {user, "session"_n} ) != nullptr );

   // The permissions existing is not the onboarding result -- the point is a session key that can
   // actually act. Resolve the link and check the session key satisfies it, so a linkauth that
   // became a no-op or named the wrong requirement fails here rather than passing silently.
   // (push_reqauth is unavailable: sysio carries the system contract here, not bios.)
   check_session_is_live( user, issuer );
} FC_LOG_AND_RETHROW()

// The top-level restriction above is not a property of transactions, only of top-level actions.
// Inline actions are authorized during execution, after earlier actions have applied, so a contract
// holding a seat in the gate can create the child in the same transaction that creates the gate.
// The trailing top-level linkauth is fine too: its precheck resolves the currently linked
// permission (none), and only apply_sysio_linkauth requires the requirement to exist, by which
// point the inline has created it.
//
// This is the shape a contract-managed onboarding should use -- it never leaves an unspent grant
// exposed between transactions.
BOOST_FIXTURE_TEST_CASE( session_onboarding_single_transaction_via_inline, sysio_roa_full_tester ) try {
   const auto issuer  = node_owners[3];
   const auto sessmgr = "sessmgr2"_n;
   create_accounts( {sessmgr}, false, false, false, false );
   // the forwarder needs RAM to hold its code, and NET/CPU because in Wire the contract account
   // is billed for its own execution rather than the caller
   add_roa_policy( issuer, sessmgr, "8.0000 SYS", "8.0000 SYS", "8.0000 SYS", 0, 0 );
   produce_block();
   set_code( sessmgr, system_contracts::testing::test_contracts::sendinline_wasm() );
   set_abi( sessmgr, system_contracts::testing::test_contracts::sendinline_abi().data() );
   const auto user = create_newuser( issuer );
   produce_block();

   const auto signing_key = get_private_key( issuer, "active" );
   const authority gate_auth( 1, {}, {{{sessmgr, config::sysio_code_name}, 1}} );
   const authority session_auth( 1, {{get_public_key( issuer, "session" ), 1}}, {} );

   signed_transaction trx;
   // 1. grant
   trx.actions.emplace_back( get_action( config::roa_account_name, "addpolicy"_n,
                                         vector<permission_level>{{issuer, config::active_name}},
                                         mvo()( "owner", user )( "issuer", issuer )
                                              ( "net_weight", "0.0000 SYS" )( "cpu_weight", "0.0000 SYS" )
                                              ( "ram_weight", "0.0010 SYS" )
                                              ( "time_block", 0 )( "network_gen", 0 ) ) );
   // 2. top-level: the code-only gate
   trx.actions.emplace_back( vector<permission_level>{{user, config::active_name}},
                             updateauth{ .account = user, .permission = "sessgate"_n,
                                         .parent  = config::active_name, .auth = gate_auth } );
   // 3. inline: the contract creates the child under the gate, authorized at execution time
   trx.actions.emplace_back( get_action( sessmgr, "send"_n,
                                         vector<permission_level>{{issuer, config::active_name}},
                                         mvo()( "contract", config::system_account_name )
                                              ( "action_name", "updateauth" )
                                              ( "auths", std::vector<permission_level>{{user, "sessgate"_n}} )
                                              ( "payload", fc::raw::pack(
                                                   updateauth{ .account = user, .permission = "session"_n,
                                                               .parent  = "sessgate"_n, .auth = session_auth } ) ) ) );
   // 4. top-level: link the child that step 3 will have created
   trx.actions.emplace_back( vector<permission_level>{{user, config::active_name}},
                             linkauth{ user, "sysio"_n, "reqauth"_n, "session"_n } );

   set_transaction_headers( trx );
   trx.sign( signing_key, control->get_chain_id() );
   push_transaction( trx );
   produce_block();

   const auto& authmgr = control->get_authorization_manager();
   const auto* gate  = authmgr.find_permission( {user, "sessgate"_n} );
   const auto* child = authmgr.find_permission( {user, "session"_n} );
   BOOST_REQUIRE( gate != nullptr );
   BOOST_REQUIRE( child != nullptr );
   BOOST_REQUIRE( child->parent == gate->id );

   // As above, the onboarding result is a usable session key, not merely two permissions and a
   // hierarchy. The trailing linkauth is the part most easily broken without any of the structural
   // assertions noticing, so resolve it and check the session key satisfies it.
   check_session_is_live( user, issuer );
} FC_LOG_AND_RETHROW()

// The contract cannot pay for a user's permission RAM, in either of the two ways one might try.
//
// apply_sysio_updateauth and its siblings call add_ram_usage against the permission's OWNER with no
// payer parameter, so a well-funded contract driving the change via an inline action still leaves
// the charge on the user. And the sysio.payer mechanism cannot be pointed at these actions at all:
// the native auth actions require exactly one declared authorization, so a payer role cannot even
// be attached.
BOOST_FIXTURE_TEST_CASE( contract_cannot_pay_for_permission_ram, sysio_roa_full_tester ) try {
   const auto issuer  = node_owners[4];
   const auto sessmgr = "sessmgr3"_n;
   create_accounts( {sessmgr}, false, false, false, false );
   add_roa_policy( issuer, sessmgr, "8.0000 SYS", "8.0000 SYS", "8.0000 SYS", 0, 0 );
   produce_block();
   set_code( sessmgr, system_contracts::testing::test_contracts::sendinline_wasm() );
   set_abi( sessmgr, system_contracts::testing::test_contracts::sendinline_abi().data() );

   const auto user = create_newuser( issuer );
   // Room to spare, so any failure below is about who pays rather than affordability.
   add_roa_policy( issuer, user, "0.0000 SYS", "0.0000 SYS", "0.0100 SYS", 0, 0 );
   produce_block();

   const auto signing_key = get_private_key( issuer, "active" );
   const authority gate_auth( 1, {}, {{{sessmgr, config::sysio_code_name}, 1}} );

   // The gate, so the contract has a seat to act through.
   set_authority( user, "sessgate"_n, gate_auth, config::active_name,
                  { permission_level{user, config::active_name} }, { signing_key } );
   produce_block();

   auto& rm = control->get_mutable_resource_limits_manager();
   const int64_t user_before = rm.get_account_ram_usage( user );
   const int64_t mgr_before  = rm.get_account_ram_usage( sessmgr );

   // A richly funded contract creates the child through its seat. The charge still lands on the user.
   const authority session_auth( 1, {{get_public_key( issuer, "session" ), 1}}, {} );
   base_tester::push_action( sessmgr, "send"_n, issuer, mvo()
                   ( "contract", config::system_account_name )
                   ( "action_name", "updateauth" )
                   ( "auths", std::vector<permission_level>{{user, "sessgate"_n}} )
                   ( "payload", fc::raw::pack( updateauth{ .account = user, .permission = "session"_n,
                                                           .parent  = "sessgate"_n, .auth = session_auth } ) ) );
   produce_block();

   BOOST_TEST( rm.get_account_ram_usage( user ) > user_before );      // the owner pays
   BOOST_TEST( rm.get_account_ram_usage( sessmgr ) == mgr_before );   // the contract does not

   // Nor can a payer role be attached. Each of the four native auth actions carries its own
   // auths.size() == 1 guard, so exercising only updateauth would leave a regression in any of the
   // other three invisible while making sysio.payer attachable on that path. Two independent
   // barriers, checked across all four.
   const authority spare_auth( 1, {{get_public_key( issuer, "spare" ), 1}}, {} );

   // Pre-state, so each action below is otherwise valid and the rejection is about the payer rather
   // than about a missing permission or link.
   set_authority( user, "paydel"_n, spare_auth, config::active_name,
                  { permission_level{user, config::active_name} }, { signing_key } );
   set_authority( user, "payperm"_n, spare_auth, config::active_name,
                  { permission_level{user, config::active_name} }, { signing_key } );
   {
      // link_authority() takes no keys and would sign as get_private_key(user, "active");
      // create_newuser seeded this account with the creator's key, so sign explicitly.
      signed_transaction link_trx;
      link_trx.actions.emplace_back( vector<permission_level>{{user, config::active_name}},
                                     linkauth{ user, config::system_account_name,
                                               "reqauth"_n, "payperm"_n } );
      set_transaction_headers( link_trx );
      link_trx.sign( signing_key, control->get_chain_id() );
      push_transaction( link_trx );
   }
   produce_block();

   using add_action_fn = std::function<void( signed_transaction&, const vector<permission_level>& )>;
   const std::vector<std::pair<std::string, add_action_fn>> cases = {
      { "updateauth action should only have one declared authorization",
        [&]( signed_transaction& t, const vector<permission_level>& a ) {
           t.actions.emplace_back( a, updateauth{ .account = user, .permission = "paynew"_n,
                                                  .parent = config::active_name, .auth = spare_auth } ); } },
      { "deleteauth action should only have one declared authorization",
        [&]( signed_transaction& t, const vector<permission_level>& a ) {
           t.actions.emplace_back( a, deleteauth{ user, "paydel"_n } ); } },
      { "link action should only have one declared authorization",
        [&]( signed_transaction& t, const vector<permission_level>& a ) {
           t.actions.emplace_back( a, linkauth{ user, config::system_account_name,
                                                "reqauth2"_n, "payperm"_n } ); } },
      { "unlink action should only have one declared authorization",
        [&]( signed_transaction& t, const vector<permission_level>& a ) {
           t.actions.emplace_back( a, unlinkauth{ user, config::system_account_name, "reqauth"_n } ); } },
   };

   for( const auto& entry : cases ) {
      const std::string& expected   = entry.first;
      const add_action_fn& add_action = entry.second;

      // 1. validate_referenced_accounts requires the payer to also carry a real authorization on the
      //    same action, so naming the contract as payer alone is rejected outright.
      {
         signed_transaction trx;
         add_action( trx, { {sessmgr, config::sysio_payer_name}, {user, config::active_name} } );
         set_transaction_headers( trx );
         trx.sign( signing_key, control->get_chain_id() );
         trx.sign( get_private_key( sessmgr, "active" ), control->get_chain_id() );
         BOOST_CHECK_EXCEPTION( push_transaction( trx ), transaction_exception,
                                fc_exception_message_starts_with(
                                   "Payer 'sessmgr3' did not authorize this action" ) );
      }

      // 2. Giving the payer that real authorization pushes the action past the single declared
      //    authorization each of these accepts, so no arrangement satisfies both barriers.
      {
         signed_transaction trx;
         add_action( trx, { {sessmgr, config::sysio_payer_name},
                            {sessmgr, config::active_name},
                            {user, config::active_name} } );
         set_transaction_headers( trx );
         trx.sign( signing_key, control->get_chain_id() );
         trx.sign( get_private_key( sessmgr, "active" ), control->get_chain_id() );
         BOOST_CHECK_EXCEPTION( push_transaction( trx ), irrelevant_auth_exception,
                                fc_exception_message_starts_with( expected ) );
      }
   }
} FC_LOG_AND_RETHROW()

// ===== 1. addpolicy validation =====

// Non-node-owner cannot issue a policy
BOOST_FIXTURE_TEST_CASE( addpolicy_non_nodeowner, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   // bob is not a node owner, so addpolicy should fail
   BOOST_CHECK_EXCEPTION(
      add_roa_policy("bob"_n, user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("Only Node Owners can issue policies for this generation."));
} FC_LOG_AND_RETHROW()

// Duplicate policy from same issuer should fail
BOOST_FIXTURE_TEST_CASE( addpolicy_duplicate, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   add_roa_policy(node_owners[2], user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   produce_block();

   BOOST_CHECK_EXCEPTION(
      add_roa_policy(node_owners[2], user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("A policy for this owner already exists from this issuer. Use expandpolicy instead."));
} FC_LOG_AND_RETHROW()

// All-zero allocation should fail
BOOST_FIXTURE_TEST_CASE( addpolicy_all_zero, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   BOOST_CHECK_EXCEPTION(
      add_roa_policy(node_owners[2], user, "0.0000 SYS", "0.0000 SYS", "0.0000 SYS", 0, 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("At least one of NET, CPU, or RAM must be allocated."));
} FC_LOG_AND_RETHROW()

// Exceeding available SYS should fail
BOOST_FIXTURE_TEST_CASE( addpolicy_insufficient_sys, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   // Each T1 node owner gets ~4% of total SYS. Try to allocate way more than that.
   BOOST_CHECK_EXCEPTION(
      add_roa_policy(node_owners[2], user, "900000000.0000 SYS", "0.0000 SYS", "0.0000 SYS", 0, 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("Not enough unallocated SYS for this policy."));
} FC_LOG_AND_RETHROW()

// Cannot allocate CPU/NET to sysio.* accounts
BOOST_FIXTURE_TEST_CASE( addpolicy_sysio_no_bw, sysio_roa_full_tester ) try {
   create_accounts({"sysio.test1"_n}, false, false, false, false);
   produce_block();

   BOOST_CHECK_EXCEPTION(
      add_roa_policy(node_owners[2], "sysio.test1"_n, "1.0000 SYS", "0.0000 SYS", "1.0000 SYS", 0, 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("Cannot allocate CPU/NET to sysio accounts."));
} FC_LOG_AND_RETHROW()

// RAM-only policy for sysio.* accounts should succeed
BOOST_FIXTURE_TEST_CASE( addpolicy_sysio_ram_only, sysio_roa_full_tester ) try {
   create_accounts({"sysio.test2"_n}, false, false, false, false);
   produce_block();

   add_roa_policy(node_owners[2], "sysio.test2"_n, "0.0000 SYS", "0.0000 SYS", "1.0000 SYS", 0, 0);
   produce_block();

   auto p = get_policy("sysio.test2"_n, node_owners[2]);
   BOOST_TEST(!p.is_null());
   BOOST_TEST(p["ram_weight"].as_string() == "1.0000 SYS");
   BOOST_TEST(p["net_weight"].as_string() == "0.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "0.0000 SYS");
} FC_LOG_AND_RETHROW()

// ===== 1b. shared boundary guards: core-SYS symbol + owner existence =====
// These lock in the validation added across addpolicy/expandpolicy/reducepolicy. The symbol guard
// matters specifically for the same-but-wrong-symbol case (all three weights in one non-SYS symbol):
// asset::operator+ only checks operands share a symbol and the affordability gate compares raw
// amounts, so without check_policy_weights such a weight is silently accepted and mis-scales reserve
// accounting. Mixed symbols already fail at the asset addition; this is the case that did not.

// addpolicy rejects a wrong-symbol (here TST) set of weights.
BOOST_FIXTURE_TEST_CASE( addpolicy_wrong_symbol, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   BOOST_CHECK_EXCEPTION(
      add_roa_policy(node_owners[2], user, "1.0000 TST", "1.0000 TST", "1.0000 TST", 0, 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("policy weights must be denominated in the core SYS symbol"));
} FC_LOG_AND_RETHROW()

// addpolicy rejects an owner account that does not exist (guards the system-resource
// writes that follow -- they would otherwise run against a non-account).
BOOST_FIXTURE_TEST_CASE( addpolicy_nonexistent_owner, sysio_roa_full_tester ) try {
   BOOST_CHECK_EXCEPTION(
      add_roa_policy(node_owners[2], "ghostacct"_n, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("owner account does not exist"));
} FC_LOG_AND_RETHROW()

// expandpolicy rejects a wrong-symbol increment on an existing (SYS) policy.
BOOST_FIXTURE_TEST_CASE( expandpolicy_wrong_symbol, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();
   add_roa_policy(node_owners[2], user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   produce_block();

   BOOST_CHECK_EXCEPTION(
      expand_roa_policy(node_owners[2], user, "1.0000 TST", "1.0000 TST", "1.0000 TST", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("policy weights must be denominated in the core SYS symbol"));
} FC_LOG_AND_RETHROW()

// reducepolicy rejects a wrong-symbol reduction on an existing (SYS) policy. The symbol guard fires
// before the time_block / below-zero checks, so a time_block of 0 is enough to reach it.
BOOST_FIXTURE_TEST_CASE( reducepolicy_wrong_symbol, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();
   add_roa_policy(node_owners[2], user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   produce_block();

   BOOST_CHECK_EXCEPTION(
      reduce_roa_policy(node_owners[2], user, "1.0000 TST", "1.0000 TST", "1.0000 TST", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("policy weights must be denominated in the core SYS symbol"));
} FC_LOG_AND_RETHROW()

// addpolicy takes weights up to the issuer's exact remaining budget and refuses one that is not a valid asset.
BOOST_FIXTURE_TEST_CASE( addpolicy_weight_range, sysio_roa_full_tester ) try {
   const account_name issuer = node_owners[2];
   const account_name user   = create_newuser(issuer);
   produce_block();
   const string over_budget = "Not enough unallocated SYS for this policy.";

   require_out_of_range_weights_refused("addpolicy"_n, issuer, user);
   require_max_amount_reaches("addpolicy"_n, issuer, user, {over_budget, over_budget, over_budget});

   const int64_t budget = unallocated_units(issuer);
   BOOST_REQUIRE_GT(budget, 2);
   BOOST_REQUIRE_EQUAL(wasm_assert_msg(over_budget), push_raw_policy("addpolicy"_n, issuer, user, {budget - 1, 1, 1}));
   BOOST_REQUIRE_EQUAL(success(), push_raw_policy("addpolicy"_n, issuer, user, {budget - 2, 1, 1}));
   BOOST_REQUIRE_EQUAL(0, unallocated_units(issuer));
} FC_LOG_AND_RETHROW()

// expandpolicy holds its increments to the same range and budget.
BOOST_FIXTURE_TEST_CASE( expandpolicy_weight_range, sysio_roa_full_tester ) try {
   const account_name issuer = node_owners[2];
   const account_name user   = create_newuser(issuer);
   produce_block();
   const string over_budget = "Issuer does not have enough unallocated SYS for this policy expansion.";
   BOOST_REQUIRE_EQUAL(success(), push_raw_policy("addpolicy"_n, issuer, user, {1, 1, 1}));

   require_out_of_range_weights_refused("expandpolicy"_n, issuer, user);
   require_max_amount_reaches("expandpolicy"_n, issuer, user, {over_budget, over_budget, over_budget});

   const int64_t budget = unallocated_units(issuer);
   BOOST_REQUIRE_GT(budget, 2);
   BOOST_REQUIRE_EQUAL(wasm_assert_msg(over_budget),
                       push_raw_policy("expandpolicy"_n, issuer, user, {budget - 1, 1, 1}));
   BOOST_REQUIRE_EQUAL(success(), push_raw_policy("expandpolicy"_n, issuer, user, {budget - 2, 1, 1}));
   BOOST_REQUIRE_EQUAL(0, unallocated_units(issuer));
} FC_LOG_AND_RETHROW()

// reducepolicy refuses a weight that is not a valid asset and takes the whole stored policy.
BOOST_FIXTURE_TEST_CASE( reducepolicy_weight_range, sysio_roa_full_tester ) try {
   const account_name issuer = node_owners[2];
   const account_name user   = create_newuser(issuer);
   produce_block();
   const int64_t budget = unallocated_units(issuer);
   BOOST_REQUIRE_EQUAL(success(), push_raw_policy("addpolicy"_n, issuer, user, {3, 2, 1}));

   require_out_of_range_weights_refused("reducepolicy"_n, issuer, user);
   require_max_amount_reaches("reducepolicy"_n, issuer, user,
                              {"Cannot reduce NET below zero", "Cannot reduce CPU below zero",
                               "Cannot reduce RAM below zero"});

   BOOST_REQUIRE_EQUAL(success(), push_raw_policy("reducepolicy"_n, issuer, user, {3, 2, 1}));
   BOOST_REQUIRE(get_policy(user, issuer).is_null());
   BOOST_REQUIRE_EQUAL(budget, unallocated_units(issuer));
} FC_LOG_AND_RETHROW()

// ===== 1c. shared network_gen guard =====

// activateroa fixes the generation at 0 and no action advances it, so each policy action rejects
// generation 1 while the same call at the current generation goes through.
BOOST_FIXTURE_TEST_CASE( policy_actions_reject_future_network_gen, sysio_roa_full_tester ) try {
   constexpr auto future_gen  = NETWORK_GEN + 1;
   constexpr auto invalid_gen = "Invalid network generation.";
   constexpr auto granted     = "2.0000 SYS";   // per resource, by addpolicy
   constexpr auto step        = "1.0000 SYS";   // per resource, added by expandpolicy and taken back by reducepolicy
   constexpr uint32_t unlocked_time_block = 0;  // lets reducepolicy run at once
   const auto issuer = node_owners[2];
   const auto user   = create_newuser(issuer);
   produce_block();

   BOOST_CHECK_EXCEPTION(
      add_roa_policy(issuer, user, granted, granted, granted, unlocked_time_block, future_gen),
      sysio_assert_message_exception, sysio_assert_message_is(invalid_gen));
   add_roa_policy(issuer, user, granted, granted, granted, unlocked_time_block, NETWORK_GEN);

   BOOST_CHECK_EXCEPTION(
      expand_roa_policy(issuer, user, step, step, step, future_gen),
      sysio_assert_message_exception, sysio_assert_message_is(invalid_gen));
   expand_roa_policy(issuer, user, step, step, step, NETWORK_GEN);

   BOOST_CHECK_EXCEPTION(
      reduce_roa_policy(issuer, user, step, step, step, future_gen),
      sysio_assert_message_exception, sysio_assert_message_is(invalid_gen));
   reduce_roa_policy(issuer, user, step, step, step, NETWORK_GEN);
   produce_block();

   // Only the current-generation calls moved the policy, and their expand and reduce cancel out.
   const auto p = get_policy(user, issuer);
   for (const char* field : {policy_field::net_weight, policy_field::cpu_weight, policy_field::ram_weight}) {
      BOOST_TEST(p[field].as_string() == granted);
   }
} FC_LOG_AND_RETHROW()

// ===== 2. expandpolicy validation =====

// Expand non-existent policy should fail
BOOST_FIXTURE_TEST_CASE( expandpolicy_no_policy, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   // No policy exists from node_owners[3] for this user
   BOOST_CHECK_EXCEPTION(
      expand_roa_policy(node_owners[3], user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("You have no policy for this owner."));
} FC_LOG_AND_RETHROW()

// Non-node-owner cannot expand
BOOST_FIXTURE_TEST_CASE( expandpolicy_non_nodeowner, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   BOOST_CHECK_EXCEPTION(
      expand_roa_policy("bob"_n, user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("Only Node Owners can manage policies."));
} FC_LOG_AND_RETHROW()

// All-zero expand should fail
BOOST_FIXTURE_TEST_CASE( expandpolicy_all_zero, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   add_roa_policy(node_owners[2], user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   produce_block();

   BOOST_CHECK_EXCEPTION(
      expand_roa_policy(node_owners[2], user, "0.0000 SYS", "0.0000 SYS", "0.0000 SYS", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("At least one of NET, CPU, or RAM must be increased."));
} FC_LOG_AND_RETHROW()

// Expanding beyond available SYS should fail
BOOST_FIXTURE_TEST_CASE( expandpolicy_insufficient_sys, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   add_roa_policy(node_owners[2], user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   produce_block();

   BOOST_CHECK_EXCEPTION(
      expand_roa_policy(node_owners[2], user, "900000000.0000 SYS", "0.0000 SYS", "0.0000 SYS", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("Issuer does not have enough unallocated SYS for this policy expansion."));
} FC_LOG_AND_RETHROW()

// Cannot expand CPU/NET for sysio.* accounts
BOOST_FIXTURE_TEST_CASE( expandpolicy_sysio_no_bw, sysio_roa_full_tester ) try {
   create_accounts({"sysio.test3"_n}, false, false, false, false);
   produce_block();

   // First add a RAM-only policy
   add_roa_policy(node_owners[2], "sysio.test3"_n, "0.0000 SYS", "0.0000 SYS", "1.0000 SYS", 0, 0);
   produce_block();

   BOOST_CHECK_EXCEPTION(
      expand_roa_policy(node_owners[2], "sysio.test3"_n, "1.0000 SYS", "0.0000 SYS", "0.0000 SYS", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("Cannot allocate CPU/NET to sysio accounts."));
} FC_LOG_AND_RETHROW()

// ===== 2b. owners with an unlimited limit =====

// addpolicy refuses an owner holding any unlimited limit, including one for a resource the grant leaves out, and
// leaves its limits as they were.
BOOST_FIXTURE_TEST_CASE( addpolicy_rejects_unlimited_owner, sysio_roa_full_tester ) try {
   const auto issuer = node_owners[2];
   const auto user = create_newuser(issuer);
   produce_block();
   const account_limits finite = get_limits(user);
   BOOST_REQUIRE(finite.ram >= 0 && finite.net >= 0 && finite.cpu >= 0);

   struct unlimited_case {
      account_limits limits;
      string         net, cpu, ram;
      string         message;
   };
   const account_limits net_unlimited{.ram = finite.ram, .net = -1, .cpu = finite.cpu};
   const account_limits cpu_unlimited{.ram = finite.ram, .net = finite.net, .cpu = -1};
   const account_limits ram_unlimited{.ram = -1, .net = finite.net, .cpu = finite.cpu};
   const std::vector<unlimited_case> cases = {
      // the grant leaves the unlimited resource out
      {net_unlimited, "0.0000 SYS", "0.0000 SYS", "1.0000 SYS", "owner has unlimited NET"},
      {cpu_unlimited, "0.0000 SYS", "0.0000 SYS", "1.0000 SYS", "owner has unlimited CPU"},
      {ram_unlimited, "1.0000 SYS", "1.0000 SYS", "0.0000 SYS", "owner has unlimited RAM"},
      // the grant includes it
      {net_unlimited, "1.0000 SYS", "0.0000 SYS", "0.0000 SYS", "owner has unlimited NET"},
      {cpu_unlimited, "0.0000 SYS", "1.0000 SYS", "0.0000 SYS", "owner has unlimited CPU"},
      {ram_unlimited, "0.0000 SYS", "0.0000 SYS", "1.0000 SYS", "owner has unlimited RAM"},
   };
   for (const auto& c : cases) {
      BOOST_TEST_CONTEXT(c.message) {
         set_limits(user, c.limits);
         BOOST_REQUIRE_EQUAL(wasm_assert_msg(c.message), push_addpolicy(issuer, user, c.net, c.cpu, c.ram));
         BOOST_REQUIRE(get_limits(user) == c.limits);
         BOOST_REQUIRE(get_policy(user, issuer).is_null());
      }
      produce_block(); // cases repeat the same set_limits transaction
   }

   // Back to finite limits, the same grant is accepted.
   set_limits(user, finite);
   BOOST_REQUIRE_EQUAL(success(), push_addpolicy(issuer, user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS"));
} FC_LOG_AND_RETHROW()

// expandpolicy refuses an owner that became unlimited after its policy was issued, and leaves the policy as it was.
BOOST_FIXTURE_TEST_CASE( expandpolicy_rejects_unlimited_owner, sysio_roa_full_tester ) try {
   const auto issuer = node_owners[2];
   const auto user = create_newuser(issuer);
   produce_block();
   BOOST_REQUIRE_EQUAL(success(), push_addpolicy(issuer, user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS"));
   const account_limits granted = get_limits(user);
   const auto weights = [&] {
      const fc::variant p = get_policy(user, issuer);
      return std::array{p["net_weight"].as_string(), p["cpu_weight"].as_string(), p["ram_weight"].as_string()};
   };
   const auto policy = weights();

   set_limits(user, {.ram = granted.ram, .net = -1, .cpu = granted.cpu});
   BOOST_REQUIRE_EQUAL(wasm_assert_msg("owner has unlimited NET"),
                       push_expandpolicy(issuer, user, "0.0000 SYS", "0.0000 SYS", "1.0000 SYS"));

   set_limits(user, {.ram = granted.ram, .net = granted.net, .cpu = -1});
   BOOST_REQUIRE_EQUAL(wasm_assert_msg("owner has unlimited CPU"),
                       push_expandpolicy(issuer, user, "0.0000 SYS", "1.0000 SYS", "0.0000 SYS"));

   set_limits(user, {.ram = -1, .net = granted.net, .cpu = granted.cpu});
   BOOST_REQUIRE_EQUAL(wasm_assert_msg("owner has unlimited RAM"),
                       push_expandpolicy(issuer, user, "1.0000 SYS", "0.0000 SYS", "0.0000 SYS"));
   BOOST_REQUIRE(weights() == policy);
} FC_LOG_AND_RETHROW()

// A sysio account keeps unlimited NET and CPU and still takes a RAM-only policy; an unlimited RAM limit is refused
// there too, as on the genesis account sysio.null.
BOOST_FIXTURE_TEST_CASE( sysio_owner_unlimited_limits, sysio_roa_full_tester ) try {
   const auto issuer = node_owners[2];
   const auto sysio_owner = "sysio.test4"_n;
   create_accounts({sysio_owner}, false, false, false, false);
   produce_block();
   const int64_t ram = get_limits(sysio_owner).ram;
   BOOST_REQUIRE(ram >= 0);

   set_limits(sysio_owner, {.ram = ram, .net = -1, .cpu = -1});
   BOOST_REQUIRE_EQUAL(success(), push_addpolicy(issuer, sysio_owner, "0.0000 SYS", "0.0000 SYS", "1.0000 SYS"));
   BOOST_REQUIRE(get_limits(sysio_owner) == (account_limits{.ram = ram + 10000 * 104, .net = -1, .cpu = -1}));

   BOOST_REQUIRE_LT(get_limits(config::null_account_name).ram, 0);
   BOOST_REQUIRE_EQUAL(wasm_assert_msg("owner has unlimited RAM"),
                       push_addpolicy(issuer, config::null_account_name, "0.0000 SYS", "0.0000 SYS", "1.0000 SYS"));
} FC_LOG_AND_RETHROW()

// The tester's add_roa_policy gives an unlimited owner finite limits in the policy's transaction: each unlimited limit
// counts from 0, and a sysio account keeps unlimited NET and CPU.
BOOST_FIXTURE_TEST_CASE( add_roa_policy_makes_unlimited_owner_finite, sysio_roa_full_tester ) try {
   const auto issuer = node_owners[2];
   const auto user = create_newuser(issuer);
   const auto sysio_owner = "sysio.test5"_n;
   create_accounts({sysio_owner}, false, false, false, false);
   produce_block();

   set_limits(user, {.ram = -1, .net = -1, .cpu = -1});
   add_roa_policy(issuer, user, "1.0000 SYS", "2.0000 SYS", "3.0000 SYS", 0, 0);
   BOOST_REQUIRE(get_limits(user) == (account_limits{.ram = 30000 * 104, .net = 10000, .cpu = 20000}));

   set_limits(sysio_owner, {.ram = -1, .net = -1, .cpu = -1});
   add_roa_policy(issuer, sysio_owner, "0.0000 SYS", "0.0000 SYS", "1.0000 SYS", 0, 0);
   BOOST_REQUIRE(get_limits(sysio_owner) == (account_limits{.ram = 10000 * 104, .net = -1, .cpu = -1}));
} FC_LOG_AND_RETHROW()

// ===== 3. reducepolicy validation =====

// Reduce non-existent policy should fail
BOOST_FIXTURE_TEST_CASE( reducepolicy_no_policy, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   BOOST_CHECK_EXCEPTION(
      reduce_roa_policy(node_owners[3], user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("You have no policy for this owner."));
} FC_LOG_AND_RETHROW()

// Non-node-owner cannot reduce
BOOST_FIXTURE_TEST_CASE( reducepolicy_non_nodeowner, sysio_roa_full_tester ) try {
   BOOST_CHECK_EXCEPTION(
      reduce_roa_policy("bob"_n, "alice"_n, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("Only Node Owners can manage policies."));
} FC_LOG_AND_RETHROW()

// Cannot reduce NET below zero
BOOST_FIXTURE_TEST_CASE( reducepolicy_below_zero, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   add_roa_policy(node_owners[2], user, "10.0000 SYS", "10.0000 SYS", "10.0000 SYS", 0, 0);
   produce_block();

   // Try to reduce more NET than allocated
   BOOST_CHECK_EXCEPTION(
      reduce_roa_policy(node_owners[2], user, "11.0000 SYS", "0.0000 SYS", "0.0000 SYS", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("Cannot reduce NET below zero"));
} FC_LOG_AND_RETHROW()

// A negative reduction weight is rejected outright, per NET/CPU/RAM independently.
// reducepolicy applies each weight as a SUBTRACTION, so a negative amount ADDS quota while
// still satisfying the reduce-below-zero upper bounds (`w <= stored`, true for any negative
// w whenever the stored weight is positive). Left unguarded it inflates the account's
// resource limits past the issuer's ROA budget -- bypassing expandpolicy's free-allocation
// check -- and desynchronises the nodeowners accounting from the policy.
// The NET case is CertiK WNS-03's PoC verbatim: a 10.0000 SYS policy reduced by -5.0000 SYS
// used to end at 15.0000 SYS.
BOOST_FIXTURE_TEST_CASE( reducepolicy_negative_weight_rejected, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   add_roa_policy(node_owners[2], user, "10.0000 SYS", "10.0000 SYS", "10.0000 SYS", 0, 0);
   produce_block();

   int64_t ram_before, net_before, cpu_before;
   control->get_resource_limits_manager().get_account_limits(user, ram_before, net_before, cpu_before);

   BOOST_CHECK_EXCEPTION(
      reduce_roa_policy(node_owners[2], user, "-5.0000 SYS", "0.0000 SYS", "0.0000 SYS", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("NET weight cannot be negative"));
   BOOST_CHECK_EXCEPTION(
      reduce_roa_policy(node_owners[2], user, "0.0000 SYS", "-5.0000 SYS", "0.0000 SYS", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("CPU weight cannot be negative"));
   BOOST_CHECK_EXCEPTION(
      reduce_roa_policy(node_owners[2], user, "0.0000 SYS", "0.0000 SYS", "-5.0000 SYS", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("RAM weight cannot be negative"));
   produce_block();

   // The policy is untouched by the rejected attempts...
   auto p = get_policy(user, node_owners[2]);
   BOOST_TEST(p["net_weight"].as_string() == "10.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "10.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "10.0000 SYS");

   // ...and no quota was minted onto the account.
   int64_t ram_after, net_after, cpu_after;
   control->get_resource_limits_manager().get_account_limits(user, ram_after, net_after, cpu_after);
   BOOST_TEST(net_after == net_before);
   BOOST_TEST(cpu_after == cpu_before);
   BOOST_TEST(ram_after == ram_before);
} FC_LOG_AND_RETHROW()

// Cannot reduce before time_block
BOOST_FIXTURE_TEST_CASE( reducepolicy_before_timeblock, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   // Set time_block far in the future
   add_roa_policy(node_owners[2], user, "10.0000 SYS", "10.0000 SYS", "10.0000 SYS", 999999999, 0);
   produce_block();

   BOOST_CHECK_EXCEPTION(
      reduce_roa_policy(node_owners[2], user, "5.0000 SYS", "5.0000 SYS", "5.0000 SYS", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("Cannot reduce policy before time_block"));
} FC_LOG_AND_RETHROW()

// ===== 8. Multi-node-owner policy interactions =====

// Expand after reduce on the same policy
BOOST_FIXTURE_TEST_CASE( expand_after_reduce, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   add_roa_policy(node_owners[2], user, "20.0000 SYS", "20.0000 SYS", "20.0000 SYS", 0, 0);
   produce_block();

   int64_t ram, net, cpu;
   control->get_resource_limits_manager().get_account_limits(user, ram, net, cpu);
   int64_t ram_after_add = ram;

   // Reduce by half
   reduce_roa_policy(node_owners[2], user, "10.0000 SYS", "10.0000 SYS", "10.0000 SYS", 0);
   produce_block();

   control->get_resource_limits_manager().get_account_limits(user, ram, net, cpu);
   BOOST_TEST(net == 100000);
   BOOST_TEST(cpu == 100000);

   // Expand back
   expand_roa_policy(node_owners[2], user, "10.0000 SYS", "10.0000 SYS", "10.0000 SYS", 0);
   produce_block();

   control->get_resource_limits_manager().get_account_limits(user, ram, net, cpu);
   BOOST_TEST(ram == ram_after_add);
   BOOST_TEST(net == 200000);
   BOOST_TEST(cpu == 200000);

   auto p = get_policy(user, node_owners[2]);
   BOOST_TEST(p["net_weight"].as_string() == "20.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "20.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "20.0000 SYS");
} FC_LOG_AND_RETHROW()

// Reduce one issuer's policy doesn't affect another issuer's policy
BOOST_FIXTURE_TEST_CASE( reduce_one_issuer_isolates_other, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   // Two policies from different issuers
   add_roa_policy(node_owners[2], user, "10.0000 SYS", "10.0000 SYS", "10.0000 SYS", 0, 0);
   add_roa_policy(node_owners[3], user, "10.0000 SYS", "10.0000 SYS", "10.0000 SYS", 0, 0);
   produce_block();

   int64_t ram, net, cpu;
   control->get_resource_limits_manager().get_account_limits(user, ram, net, cpu);
   BOOST_TEST(net == 200000);
   BOOST_TEST(cpu == 200000);

   // Reduce only node_owners[2]'s policy completely
   reduce_roa_policy(node_owners[2], user, "10.0000 SYS", "10.0000 SYS", "10.0000 SYS", 0);
   produce_block();

   // node_owners[3]'s policy should be unchanged
   auto p = get_policy(user, node_owners[3]);
   BOOST_TEST(p["net_weight"].as_string() == "10.0000 SYS");
   BOOST_TEST(p["cpu_weight"].as_string() == "10.0000 SYS");
   BOOST_TEST(p["ram_weight"].as_string() == "10.0000 SYS");

   control->get_resource_limits_manager().get_account_limits(user, ram, net, cpu);
   BOOST_TEST(net == 100000);
   BOOST_TEST(cpu == 100000);

   // Can still expand node_owners[3]'s policy
   expand_roa_policy(node_owners[3], user, "5.0000 SYS", "5.0000 SYS", "5.0000 SYS", 0);
   produce_block();

   control->get_resource_limits_manager().get_account_limits(user, ram, net, cpu);
   BOOST_TEST(net == 150000);
   BOOST_TEST(cpu == 150000);
} FC_LOG_AND_RETHROW()

// ===== 9. newuser edge cases =====

// Creating many users depletes sysio RAM predictably
BOOST_FIXTURE_TEST_CASE( newuser_ram_depletion_tracking, sysio_roa_full_tester ) try {
   int64_t sysio_ram_start = get_ram_limit("sysio"_n);
   const int64_t gifted_start = get_policy("sysio.acct"_n, "sysio"_n)["ram_weight"].as<asset>().get_amount();

   // Create users from multiple node owners and verify accounting
   auto user1 = create_newuser(node_owners[2]);
   auto user2 = create_newuser(node_owners[3]);
   auto user3 = create_newuser(node_owners[4]);
   produce_block();

   BOOST_TEST(get_ram_limit("sysio"_n) == sysio_ram_start - 3 * (int64_t)newaccount_ram);

   // Each new user should have exactly newaccount_ram
   int64_t ram, net, cpu;
   control->get_resource_limits_manager().get_account_limits(user1, ram, net, cpu);
   BOOST_TEST(ram == (int64_t)newaccount_ram);
   control->get_resource_limits_manager().get_account_limits(user2, ram, net, cpu);
   BOOST_TEST(ram == (int64_t)newaccount_ram);
   control->get_resource_limits_manager().get_account_limits(user3, ram, net, cpu);
   BOOST_TEST(ram == (int64_t)newaccount_ram);

   // The sysio.acct policy records the RAM gifted for account creation, in units of bytes_per_unit (104)
   const int64_t gifted_end = get_policy("sysio.acct"_n, "sysio"_n)["ram_weight"].as<asset>().get_amount();
   BOOST_TEST((gifted_end - gifted_start) * 104 == 3 * (int64_t)newaccount_ram);
} FC_LOG_AND_RETHROW()

/// Account creation draws on sysio's chain RAM quota alone. With less than one account's RAM left in the pool,
/// newuser fails in the native newaccount it sends and records nothing.
BOOST_FIXTURE_TEST_CASE( newuser_refused_when_sysio_pool_is_short, sysio_roa_full_tester ) try {
   const account_name creator = node_owners[2];
   const asset gifted_before = get_policy("sysio.acct"_n, "sysio"_n)["ram_weight"].as<asset>();
   const uint64_t count_before = get_sponsor_count(creator);

   const int64_t short_pool = static_cast<int64_t>(newaccount_ram) - 1;
   set_sysio_pool(short_pool);

   BOOST_REQUIRE_EXCEPTION(newuser(creator, "poolshort"_n, get_public_key(creator, "active")),
                           sysio_assert_message_exception, sysio_assert_message_is("insufficient ram"));
   BOOST_REQUIRE(get_sponsorship(creator, "poolshort"_n).is_null());
   BOOST_REQUIRE_EQUAL(count_before, get_sponsor_count(creator));
   BOOST_REQUIRE_EQUAL(short_pool, get_ram_limit(config::system_account_name));
   BOOST_REQUIRE_EQUAL(gifted_before, get_policy("sysio.acct"_n, "sysio"_n)["ram_weight"].as<asset>());
} FC_LOG_AND_RETHROW()

/// expandpolicy and reducepolicy work from the owner's chain limits, including a part set outside sysio.roa.
BOOST_FIXTURE_TEST_CASE( policy_changes_apply_to_limits_set_outside_roa, sysio_roa_full_tester ) try {
   const account_name issuer = node_owners[2];
   const account_name user = create_newuser(issuer);
   produce_block();
   add_roa_policy(issuer, user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   produce_block();

   // Governance adds limits of its own on top of the policy's.
   account_limits limits = get_limits(user);
   limits.ram += 5'000;
   limits.net += 7;
   limits.cpu += 9;
   set_limits(user, limits);
   produce_block();

   expand_roa_policy(issuer, user, "0.5000 SYS", "0.5000 SYS", "0.5000 SYS", 0);
   produce_block();
   limits.ram += 5'000 * 104;
   limits.net += 5'000;
   limits.cpu += 5'000;
   BOOST_REQUIRE(get_limits(user) == limits);

   reduce_roa_policy(issuer, user, "1.5000 SYS", "1.5000 SYS", "1.5000 SYS", 0);
   produce_block();
   limits.ram -= 15'000 * 104;
   limits.net -= 15'000;
   limits.cpu -= 15'000;
   BOOST_REQUIRE(get_limits(user) == limits);
   BOOST_REQUIRE(get_policy(user, issuer).is_null());
} FC_LOG_AND_RETHROW()

/// forcereg of an account that was never under ROA (unlimited limits) starts it from the account-creation
/// RAM: a tier-1 owner ends with that plus its personal allocation, a tier-2 owner with that alone.
BOOST_FIXTURE_TEST_CASE( forcereg_starts_an_unlimited_account_from_the_account_gift, sysio_roa_tester ) try {
   for (const account_name owner : {"alice"_n, "bob"_n})
      BOOST_REQUIRE_LT(get_ram_limit(owner), 0);

   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("bob"_n, 2));

   const int64_t gift = newaccount_ram;
   BOOST_REQUIRE(get_limits("alice"_n) == (account_limits{.ram = gift + 80 * 104, .net = 500, .cpu = 500}));
   BOOST_REQUIRE(get_limits("bob"_n) == (account_limits{.ram = gift, .net = 0, .cpu = 0}));
} FC_LOG_AND_RETHROW()

// Non-tier-1 node owner cannot create users
BOOST_FIXTURE_TEST_CASE( newuser_tier2_fails, sysio_roa_full_tester ) try {
   create_accounts({"tier2owner"_n}, false, false, false, false);
   register_node_owner("tier2owner"_n, 2);
   produce_block();

   BOOST_REQUIRE_EXCEPTION(
      newuser("tier2owner"_n, "nonce1"_n, get_public_key("tier2owner"_n, "active")),
      sysio_assert_message_exception,
      sysio_assert_message_is("Creator is not a registered tier-1 node owner"));
} FC_LOG_AND_RETHROW()

// Only tier 1 is provisioned a personal policy at registration. Tiers 2 and 3 get the nodeowners budget
// but no allocation of their own, and self-issue afterwards with a RAM weight that covers the row.
BOOST_FIXTURE_TEST_CASE( regnodeowner_personal_policy_is_tier1_only, sysio_roa_full_tester ) try {
   // The fixture already fills all 21 tier-1 slots, so reuse one rather than registering another.
   const auto t1owner = node_owners[1];
   create_accounts({"t2owner"_n, "t3owner"_n}, false, false, false, false);
   register_node_owner("t2owner"_n, 2);
   register_node_owner("t3owner"_n, 3);
   produce_block();

   // Tier 1 keeps its self-issued personal policy: 0.0500 SYS each of NET/CPU, 0.0080 SYS of RAM.
   auto t1_personal = get_policy(t1owner, t1owner);
   BOOST_REQUIRE(!t1_personal.is_null());
   BOOST_TEST(t1_personal["net_weight"].as<asset>().get_amount() == 500);
   BOOST_TEST(t1_personal["cpu_weight"].as<asset>().get_amount() == 500);
   BOOST_TEST(t1_personal["ram_weight"].as<asset>().get_amount() == 80);

   // Tiers 2 and 3 get none.
   BOOST_TEST(get_policy("t2owner"_n, "t2owner"_n).is_null());
   BOOST_TEST(get_policy("t3owner"_n, "t3owner"_n).is_null());

   // No tier writes a sysio grant policy. Tier 1's budget is net of sysio's 1/10 share; tiers 2 and 3
   // contribute nothing and keep their whole allocation. Launch fixture: 75,496 SYS supply.
   const std::array<std::pair<account_name, int64_t>, 3> budgets{{
      {t1owner, 30'198'400 - 3'019'840}, // T1: 4% of supply, less sysio's share
      {"t2owner"_n, 1'132'440},          // T2: 0.15%
      {"t3owner"_n, 22'649},             // T3: 0.003%
   }};
   for (const auto& [owner, budget] : budgets) {
      BOOST_TEST(get_policy("sysio"_n, owner).is_null());
      auto node = get_nodeowner(owner);
      BOOST_REQUIRE(!node.is_null());
      BOOST_TEST(node["total_sys"].as<asset>().get_amount() == budget);
   }

   // Tier 2/3 hold no bandwidth and have allocated nothing, so their whole budget stays issuable.
   for (auto owner : {"t2owner"_n, "t3owner"_n}) {
      int64_t ram, net, cpu;
      control->get_resource_limits_manager().get_account_limits(owner, ram, net, cpu);
      BOOST_TEST(net == 0);
      BOOST_TEST(cpu == 0);

      auto node = get_nodeowner(owner);
      BOOST_TEST(node["allocated_bw"].as<asset>().get_amount() == 0);
      BOOST_TEST(node["allocated_ram"].as<asset>().get_amount() == 0);
      BOOST_TEST(node["allocated_sys"].as<asset>().get_amount() == 0);
   }

   // A tier-3 owner can issue to itself; sysio.roa pays the CPU/NET and the policy's own RAM weight covers its row.
   add_roa_policy("t3owner"_n, "t3owner"_n, "0.0100 SYS", "0.0100 SYS", "0.0100 SYS", 0, 0);
   produce_block();

   auto t3_self = get_policy("t3owner"_n, "t3owner"_n);
   BOOST_REQUIRE(!t3_self.is_null());
   BOOST_TEST(t3_self["net_weight"].as<asset>().get_amount() == 100);
   BOOST_TEST(t3_self["cpu_weight"].as<asset>().get_amount() == 100);

   int64_t ram, net, cpu;
   control->get_resource_limits_manager().get_account_limits("t3owner"_n, ram, net, cpu);
   BOOST_TEST(net == 100);
   BOOST_TEST(cpu == 100);
} FC_LOG_AND_RETHROW()

// newuser records the RAM it gifts on the sysio.acct policy
BOOST_FIXTURE_TEST_CASE( newuser_sysio_acct_policy_tracking, sysio_roa_full_tester ) try {
   auto p = get_policy("sysio.acct"_n, "sysio"_n);
   int64_t initial_ram_weight = p["ram_weight"].as<asset>().get_amount();

   create_newuser(node_owners[2]);
   create_newuser(node_owners[2]);
   produce_block();

   p = get_policy("sysio.acct"_n, "sysio"_n);
   int64_t updated_ram_weight = p["ram_weight"].as<asset>().get_amount();

   // Each newuser adds newaccount_ram / bytes_per_unit to the sysio.acct policy ram_weight
   int64_t ram_weight_per_user = (int64_t)newaccount_ram / 104;  // bytes_per_unit = 104
   BOOST_TEST(updated_ram_weight == initial_ram_weight + 2 * ram_weight_per_user);
} FC_LOG_AND_RETHROW()

// setbyteprice after activation must not skew the sysio.acct bucket: newuser converts newaccount_ram
// at the bucket's frozen creation price (104), not the live one, so it still records
// newaccount_ram/104 units after a price change -- otherwise the policy ram_weight would no longer
// map to the bytes actually moved. (Comment-2 drift guard.)
BOOST_FIXTURE_TEST_CASE( sysio_acct_bucket_uses_frozen_price, sysio_roa_full_tester ) try {
   auto p = get_policy("sysio.acct"_n, "sysio"_n);
   int64_t initial_ram_weight = p["ram_weight"].as<asset>().get_amount();

   // Move the global price to another valid divisor of newaccount_ram (1144 = 2^3*11*13); 8 != 104.
   base_tester::push_action(ROA, "setbyteprice"_n, ROA, mvo()("bytes_per_unit", 8));
   produce_block();

   create_newuser(node_owners[2]);
   produce_block();

   p = get_policy("sysio.acct"_n, "sysio"_n);
   int64_t updated_ram_weight = p["ram_weight"].as<asset>().get_amount();

   // Frozen price (104) is used: +newaccount_ram/104 = +11, NOT the live-price +newaccount_ram/8 = +143.
   BOOST_TEST(updated_ram_weight == initial_ram_weight + (int64_t)newaccount_ram / 104);
} FC_LOG_AND_RETHROW()

// ===== 10. extendpolicy validation =====

// Extend non-existent policy should fail
BOOST_FIXTURE_TEST_CASE( extendpolicy_no_policy, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   // No policy from node_owners[3] for this user
   auto result = extend_policy(user, node_owners[3], 100);
   BOOST_REQUIRE_EQUAL(error("assertion failure with message: Policy does not exist under this issuer for this owner"), result);
} FC_LOG_AND_RETHROW()

// Cannot reduce a policy's time_block via extend
BOOST_FIXTURE_TEST_CASE( extendpolicy_cannot_reduce_timeblock, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   add_roa_policy(node_owners[2], user, "10.0000 SYS", "10.0000 SYS", "10.0000 SYS", 1000, 0);
   produce_block();

   // Try to set a lower time_block
   auto result = extend_policy(user, node_owners[2], 500);
   BOOST_REQUIRE_EQUAL(error("assertion failure with message: Cannot reduce a policies existing time_block"), result);
} FC_LOG_AND_RETHROW()

// Cannot set time_block lower than current block
BOOST_FIXTURE_TEST_CASE( extendpolicy_past_timeblock, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   // time_block=0 means already expired
   add_roa_policy(node_owners[2], user, "10.0000 SYS", "10.0000 SYS", "10.0000 SYS", 0, 0);
   produce_block();

   // Try to extend to block 1 which is in the past
   auto result = extend_policy(user, node_owners[2], 1);
   BOOST_REQUIRE_EQUAL(error("assertion failure with message: You cannot set a time_block lower than the current block"), result);
} FC_LOG_AND_RETHROW()

// Successful extend followed by reduce respects new time_block
BOOST_FIXTURE_TEST_CASE( extendpolicy_blocks_reduce, sysio_roa_full_tester ) try {
   auto user = create_newuser(node_owners[2]);
   produce_block();

   add_roa_policy(node_owners[2], user, "10.0000 SYS", "10.0000 SYS", "10.0000 SYS", 0, 0);
   produce_block();

   // Extend to far future
   extend_policy(user, node_owners[2], 999999999);

   // Now reduce should fail because of the new time_block
   BOOST_CHECK_EXCEPTION(
      reduce_roa_policy(node_owners[2], user, "5.0000 SYS", "5.0000 SYS", "5.0000 SYS", 0),
      sysio_assert_message_exception,
      sysio_assert_message_is("Cannot reduce policy before time_block"));

   // But expand should still work
   BOOST_REQUIRE_NO_THROW(
      expand_roa_policy(node_owners[2], user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0));
} FC_LOG_AND_RETHROW()

// ---- setsyscode / setsysabi: exact, conserving, bidirectional RAM from sysio ----

// setsyscode deploys code, makes the account privileged, and gifts exactly the RAM the code
// consumes out of sysio's pool (a conserving transfer, not a mint).
BOOST_FIXTURE_TEST_CASE( setsyscode_gifts_exact_from_sysio, sysio_roa_tester ) try {
   // System-contract targets always have a finite ROA quota in prod; give alice one.
   BOOST_REQUIRE_EQUAL( success(), regnodeowner("alice"_n, 1) );
   produce_blocks();

   auto& rlm = control->get_resource_limits_manager();
   int64_t n, cpu;
   int64_t sysio_q0;  rlm.get_account_limits("sysio"_n, sysio_q0, n, cpu);
   int64_t alice_q0;  rlm.get_account_limits("alice"_n, alice_q0, n, cpu);
   int64_t alice_u0 = rlm.get_account_ram_usage("alice"_n);

   auto wasm = test_contracts::sysio_token_wasm();
   BOOST_REQUIRE_EQUAL( success(),
      push_action(config::system_account_name, "setsyscode"_n, mvo()
         ("account","alice")("vmtype",0)("vmversion",0)("code", bytes(wasm.begin(), wasm.end()))) );
   produce_blocks();

   int64_t delta = rlm.get_account_ram_usage("alice"_n) - alice_u0;
   BOOST_REQUIRE_GT( delta, 0 );

   // account is now privileged
   const auto* meta = control->find_account_metadata("alice"_n);
   BOOST_REQUIRE( meta != nullptr && meta->is_privileged() );

   // exact gift to alice
   int64_t alice_q1;  rlm.get_account_limits("alice"_n, alice_q1, n, cpu);
   BOOST_REQUIRE_EQUAL( alice_q1 - alice_q0, delta );

   // conserving transfer out of sysio: its chain quota drops by delta
   int64_t sysio_q1;  rlm.get_account_limits("sysio"_n, sysio_q1, n, cpu);
   BOOST_REQUIRE_EQUAL( sysio_q0 - sysio_q1, delta );
} FC_LOG_AND_RETHROW()

// Re-deploying a smaller contract reclaims the freed RAM back to sysio's pool (delta < 0).
BOOST_FIXTURE_TEST_CASE( setsyscode_redeploy_reclaims_to_sysio, sysio_roa_tester ) try {
   BOOST_REQUIRE_EQUAL( success(), regnodeowner("alice"_n, 1) );
   produce_blocks();
   auto& rlm = control->get_resource_limits_manager();
   int64_t n, cpu;

   auto big = test_contracts::sysio_system_wasm();
   BOOST_REQUIRE_EQUAL( success(),
      push_action(config::system_account_name, "setsyscode"_n, mvo()
         ("account","alice")("vmtype",0)("vmversion",0)("code", bytes(big.begin(), big.end()))) );
   produce_blocks();
   int64_t sysio_q_mid;  rlm.get_account_limits("sysio"_n, sysio_q_mid, n, cpu);
   int64_t alice_u_mid = rlm.get_account_ram_usage("alice"_n);

   auto small = test_contracts::noop_wasm();
   BOOST_REQUIRE_EQUAL( success(),
      push_action(config::system_account_name, "setsyscode"_n, mvo()
         ("account","alice")("vmtype",0)("vmversion",0)("code", bytes(small.begin(), small.end()))) );
   produce_blocks();

   int64_t reclaimed = alice_u_mid - rlm.get_account_ram_usage("alice"_n);
   BOOST_REQUIRE_GT( reclaimed, 0 );  // usage dropped
   int64_t sysio_q_end;  rlm.get_account_limits("sysio"_n, sysio_q_end, n, cpu);
   BOOST_REQUIRE_EQUAL( sysio_q_end - sysio_q_mid, reclaimed );  // sysio pool recovered exactly the freed bytes
} FC_LOG_AND_RETHROW()

// setsysabi gifts the exact abi RAM out of sysio's pool too.
BOOST_FIXTURE_TEST_CASE( setsysabi_gifts_exact_from_sysio, sysio_roa_tester ) try {
   BOOST_REQUIRE_EQUAL( success(), regnodeowner("alice"_n, 1) );
   produce_blocks();
   auto& rlm = control->get_resource_limits_manager();
   int64_t n, cpu;
   int64_t sysio_q0;  rlm.get_account_limits("sysio"_n, sysio_q0, n, cpu);
   int64_t alice_u0 = rlm.get_account_ram_usage("alice"_n);

   // setabi expects a packed abi_def, not the json text.
   abi_def def = fc::json::from_string(test_contracts::sysio_token_abi()).as<abi_def>();
   auto packed = fc::raw::pack(def);
   BOOST_REQUIRE_EQUAL( success(),
      push_action(config::system_account_name, "setsysabi"_n, mvo()
         ("account","alice")("abi", packed)) );
   produce_blocks();

   int64_t delta = rlm.get_account_ram_usage("alice"_n) - alice_u0;
   BOOST_REQUIRE_GT( delta, 0 );
   int64_t sysio_q1;  rlm.get_account_limits("sysio"_n, sysio_q1, n, cpu);
   BOOST_REQUIRE_EQUAL( sysio_q0 - sysio_q1, delta );  // conserving: gift came out of sysio's pool
} FC_LOG_AND_RETHROW()

// A target that was never brought under ROA management still has an unlimited (-1) RAM limit.
// setsyscode must reject it -- giftram cannot account an exact byte transfer against an unlimited
// limit -- rather than deploy the code and silently skip the funding. Prod avoids this by creating
// the account with a finite (0) quota first; this covers the raw system-account path.
BOOST_FIXTURE_TEST_CASE( setsyscode_rejects_unlimited_ram_target, sysio_roa_tester ) try {
   auto& rlm = control->get_resource_limits_manager();
   int64_t r, n, cpu;
   rlm.get_account_limits("alice"_n, r, n, cpu);
   BOOST_REQUIRE_LT( r, 0 );  // precondition: alice has unlimited RAM (no ROA quota yet)

   auto wasm = test_contracts::sysio_token_wasm();
   BOOST_REQUIRE_EQUAL(
      error("assertion failure with message: giftram target must have a finite RAM limit"),
      push_action(config::system_account_name, "setsyscode"_n, mvo()
         ("account","alice")("vmtype",0)("vmversion",0)("code", bytes(wasm.begin(), wasm.end()))) );
} FC_LOG_AND_RETHROW()

// The chain checks an account's RAM quota when native setcode / setabi run, so setsyscode and setsysabi gift an upper
// bound before deploying and settle it to the exact change afterwards. These tests start from an account whose quota
// equals its usage, as a new system account's does.
namespace {

/// The RAM books setsyscode / setsysabi move bytes between: the target's quota and usage, and sysio's chain quota.
struct deploy_ram_books {
   int64_t account_quota  = 0;
   int64_t account_usage  = 0;
   int64_t sysio_quota    = 0;
};

struct sysdeploy_ram_tester : sysio_roa_tester {
   deploy_ram_books books(account_name account) {
      const auto& rlm = control->get_resource_limits_manager();
      deploy_ram_books b;
      int64_t net = 0, cpu = 0;
      rlm.get_account_limits(account, b.account_quota, net, cpu);
      rlm.get_account_limits(config::system_account_name, b.sysio_quota, net, cpu);
      b.account_usage  = rlm.get_account_ram_usage(account);
      return b;
   }

   /// Sets `account`'s RAM quota to its usage plus `free_bytes`, in the pending block. sysio's usage grows with each
   /// block's `onblock`, so a test that sets sysio's free RAM acts on it before producing another block.
   void set_free_ram(account_name account, int64_t free_bytes) {
      int64_t ram = 0, net = 0, cpu = 0;
      control->get_resource_limits_manager().get_account_limits(account, ram, net, cpu);
      base_tester::push_action(config::system_account_name, "setalimits"_n, config::system_account_name, mvo()
         ("account", account)
         ("ram_bytes", control->get_resource_limits_manager().get_account_ram_usage(account) + free_bytes)
         ("net_weight", net)
         ("cpu_weight", cpu));
   }

   action_result setsyscode(account_name account, const std::vector<uint8_t>& wasm) {
      return push_action(config::system_account_name, "setsyscode"_n, mvo()
         ("account", account)("vmtype", 0)("vmversion", 0)("code", bytes(wasm.begin(), wasm.end())));
   }

   action_result setsysabi(account_name account, const bytes& abi) {
      return push_action(config::system_account_name, "setsysabi"_n, mvo()("account", account)("abi", abi));
   }

   /// `wasm` (the no-op contract by default) with a `padding`-byte custom section appended, so a test can choose its
   /// code size or deploy a contract's code under a new hash.
   static std::vector<uint8_t> padded_wasm(uint32_t padding, std::vector<uint8_t> wasm = test_contracts::noop_wasm()) {
      constexpr uint8_t custom_section_id = 0;
      constexpr std::string_view section_name = "padding";
      const auto append_leb128 = [](std::vector<uint8_t>& out, uint32_t value) {
         constexpr uint8_t low_bits = 0x7f;
         constexpr uint8_t continuation = 0x80;
         constexpr uint32_t bits_per_byte = 7;
         do {
            uint8_t byte = value & low_bits;
            value >>= bits_per_byte;
            if (value != 0)
               byte |= continuation;
            out.push_back(byte);
         } while (value != 0);
      };
      std::vector<uint8_t> payload;
      append_leb128(payload, static_cast<uint32_t>(section_name.size()));
      payload.insert(payload.end(), section_name.begin(), section_name.end());
      payload.resize(payload.size() + padding, 0);

      wasm.push_back(custom_section_id);
      append_leb128(wasm, static_cast<uint32_t>(payload.size()));
      wasm.insert(wasm.end(), payload.begin(), payload.end());
      return wasm;
   }

   /// Requires `account` to be funded exactly (quota equal to usage) and every byte it gained or returned to have
   /// moved through sysio's pool, against the books taken before the first deploy.
   void require_exact_funding(account_name account, const deploy_ram_books& start) {
      const auto now = books(account);
      BOOST_REQUIRE_EQUAL(now.account_quota, now.account_usage);
      BOOST_REQUIRE_EQUAL(now.account_quota + now.sysio_quota, start.account_quota + start.sysio_quota);
   }
};

} // anonymous namespace

BOOST_FIXTURE_TEST_CASE( setsyscode_and_setsysabi_fund_an_account_without_ram_headroom, sysdeploy_ram_tester ) try {
   set_free_ram("alice"_n, 0);
   produce_blocks();
   const auto start = books("alice"_n);
   const auto small = test_contracts::noop_wasm();
   const auto large = test_contracts::sysio_token_wasm();
   BOOST_REQUIRE_GT(large.size(), small.size());

   // First deploy, then a larger contract, then a smaller one (which returns RAM).
   BOOST_REQUIRE_EQUAL(success(), setsyscode("alice"_n, small));
   produce_blocks();
   require_exact_funding("alice"_n, start);

   BOOST_REQUIRE_EQUAL(success(), setsyscode("alice"_n, large));
   produce_blocks();
   require_exact_funding("alice"_n, start);
   const auto with_large = books("alice"_n);

   BOOST_REQUIRE_EQUAL(success(), setsyscode("alice"_n, small));
   produce_blocks();
   require_exact_funding("alice"_n, start);
   BOOST_REQUIRE_LT(books("alice"_n).account_quota, with_large.account_quota);

   const auto* meta = control->find_account_metadata("alice"_n);
   BOOST_REQUIRE(meta != nullptr && meta->is_privileged());
   BOOST_REQUIRE(meta->code_hash == fc::sha256::hash(reinterpret_cast<const char*>(small.data()),
                                                     static_cast<uint32_t>(small.size())));

   // Set an ABI, then clear it (which returns RAM).
   const auto abi = fc::raw::pack(fc::json::from_string(test_contracts::sysio_token_abi()).as<abi_def>());
   BOOST_REQUIRE_EQUAL(success(), setsysabi("alice"_n, abi));
   produce_blocks();
   require_exact_funding("alice"_n, start);
   const auto with_abi = books("alice"_n);

   BOOST_REQUIRE_EQUAL(success(), setsysabi("alice"_n, bytes{}));
   produce_blocks();
   require_exact_funding("alice"_n, start);
   BOOST_REQUIRE_LT(books("alice"_n).account_quota, with_abi.account_quota);
   BOOST_REQUIRE_EQUAL(control->find_account_metadata("alice"_n)->abi.size(), 0u);
} FC_LOG_AND_RETHROW()

// The gift ahead of the deploy may briefly exceed sysio's free RAM: only the settled change has to fit.
BOOST_FIXTURE_TEST_CASE( setsyscode_settles_within_sysio_pool_after_gifting_ahead, sysdeploy_ram_tester ) try {
   set_free_ram("alice"_n, 0);
   produce_blocks();
   BOOST_REQUIRE_EQUAL(success(), setsyscode("alice"_n, test_contracts::sysio_system_wasm()));
   produce_blocks();
   const auto with_large = books("alice"_n);

   // No free RAM left in sysio's pool: a smaller re-deploy still succeeds, and the pool gets back what it freed.
   set_free_ram(config::system_account_name, 0);
   const auto before = books("alice"_n);
   BOOST_REQUIRE_EQUAL(before.sysio_quota,
                       control->get_resource_limits_manager().get_account_ram_usage(config::system_account_name));
   BOOST_REQUIRE_EQUAL(success(), setsyscode("alice"_n, test_contracts::noop_wasm()));
   require_exact_funding("alice"_n, before);

   const auto now = books("alice"_n);
   BOOST_REQUIRE_LT(now.account_quota, with_large.account_quota);
   BOOST_REQUIRE_EQUAL(now.sysio_quota - before.sysio_quota, with_large.account_quota - now.account_quota);
} FC_LOG_AND_RETHROW()

// The code being replaced is already funded, so the gift ahead is capped at sysio's pool: a smaller re-deploy succeeds
// even when the full RAM of the new code exceeds sysio's whole quota.
BOOST_FIXTURE_TEST_CASE( setsyscode_replacement_larger_than_sysio_quota_succeeds, sysdeploy_ram_tester ) try {
   constexpr uint32_t large_padding = 300'000;
   constexpr uint32_t smaller_padding = 250'000;
   set_free_ram("alice"_n, 0);
   produce_blocks();
   BOOST_REQUIRE_EQUAL(success(), setsyscode("alice"_n, padded_wasm(large_padding)));
   produce_blocks();
   const auto with_large = books("alice"_n);

   // sysio's whole quota is now its usage, less than the full RAM of the replacement code.
   set_free_ram(config::system_account_name, 0);
   const auto before = books("alice"_n);
   const auto replacement = padded_wasm(smaller_padding);
   BOOST_REQUIRE_GT(static_cast<int64_t>(replacement.size()) * static_cast<int64_t>(config::setcode_ram_bytes_multiplier),
                    before.sysio_quota);

   BOOST_REQUIRE_EQUAL(success(), setsyscode("alice"_n, replacement));
   require_exact_funding("alice"_n, before);
   const auto now = books("alice"_n);
   BOOST_REQUIRE_EQUAL(with_large.account_quota - now.account_quota,
                       static_cast<int64_t>(large_padding - smaller_padding) *
                          static_cast<int64_t>(config::setcode_ram_bytes_multiplier));
   BOOST_REQUIRE_EQUAL(now.sysio_quota - before.sysio_quota, with_large.account_quota - now.account_quota);
} FC_LOG_AND_RETHROW()

// When sysio's pool cannot cover the change, the deploy fails as a whole and nothing moves.
BOOST_FIXTURE_TEST_CASE( setsyscode_fails_when_sysio_pool_cannot_cover_the_change, sysdeploy_ram_tester ) try {
   set_free_ram("alice"_n, 0);
   produce_blocks();
   set_free_ram(config::system_account_name, 0);
   const auto before = books("alice"_n);

   const auto result = setsyscode("alice"_n, test_contracts::noop_wasm());
   BOOST_REQUIRE_MESSAGE(result.find("account sysio has insufficient ram") != std::string::npos, result);

   const auto after = books("alice"_n);
   BOOST_REQUIRE_EQUAL(after.account_quota, before.account_quota);
   BOOST_REQUIRE_EQUAL(after.account_usage, before.account_usage);
   BOOST_REQUIRE_EQUAL(after.sysio_quota, before.sysio_quota);
   const auto* meta = control->find_account_metadata("alice"_n);
   BOOST_REQUIRE(meta == nullptr || meta->code_hash == digest_type());
} FC_LOG_AND_RETHROW()

// sysio.roa holds no pool: activation pins its quota to its usage, and a redeploy is funded from sysio's pool like any
// other system contract's. The redeployed contract keeps working.
BOOST_FIXTURE_TEST_CASE( setsyscode_redeploys_roa_from_sysio_pool, sysdeploy_ram_tester ) try {
   constexpr uint32_t padding = 1'000;
   const auto start = books(ROA);
   BOOST_REQUIRE_EQUAL(start.account_quota, start.account_usage);

   BOOST_REQUIRE_EQUAL(success(), setsyscode(ROA, padded_wasm(padding, contracts::roa_wasm())));
   produce_blocks();
   require_exact_funding(ROA, start);
   BOOST_REQUIRE_GT(books(ROA).account_quota, start.account_quota);

   const auto roa_after_deploy = books(ROA);
   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, 1));
   produce_blocks();
   BOOST_REQUIRE(!get_nodeowner("alice"_n).is_null());
   BOOST_REQUIRE_EQUAL(books(ROA).account_usage, roa_after_deploy.account_usage);
} FC_LOG_AND_RETHROW()

// ---- newnameduser: depot-created vanity-named account, funded from sysio ----

BOOST_FIXTURE_TEST_CASE( newnameduser_creates_funds_idempotent, sysio_roa_tester ) try {
   auto& rlm = control->get_resource_limits_manager();
   int64_t n, cpu;
   int64_t sysio_q0;  rlm.get_account_limits("sysio"_n, sysio_q0, n, cpu);

   auto pub = get_public_key("alice"_n, "owner");  // stand-in for the holder's K1 key
   BOOST_REQUIRE_EQUAL( success(),
      push_action(ROA, "newnameduser"_n, mvo()("account","vanityname")("pubkey",pub)("tier",2)) );
   produce_blocks();

   // account exists and was funded the fixed newaccount_ram out of sysio's pool (chain quota)
   BOOST_REQUIRE( rlm.get_account_ram_usage("vanityname"_n) >= 0 );
   int64_t sysio_q1;  rlm.get_account_limits("sysio"_n, sysio_q1, n, cpu);
   BOOST_REQUIRE_EQUAL( sysio_q0 - sysio_q1, (int64_t)newaccount_ram );

   // idempotent: re-calling on the existing account is a no-op (no error, no double-fund)
   BOOST_REQUIRE_EQUAL( success(),
      push_action(ROA, "newnameduser"_n, mvo()("account","vanityname")("pubkey",pub)("tier",2)) );
   produce_blocks();
   int64_t sysio_q2;  rlm.get_account_limits("sysio"_n, sysio_q2, n, cpu);
   BOOST_REQUIRE_EQUAL( sysio_q1, sysio_q2 );
} FC_LOG_AND_RETHROW()

// tier-1 owner names must be a 2-6 char prefix; an out-of-range name is soft-skipped (non-throwing,
// so the depot dispatch never aborts) -- the account is simply not created. Verified via sysio's RAM
// pool: a creation draws exactly newaccount_ram from sysio, a soft-skip draws nothing. (We avoid
// find_account_metadata here -- that host query lags an inline-created account by a block.)
BOOST_FIXTURE_TEST_CASE( newnameduser_tier_name_rules, sysio_roa_tester ) try {
   auto& rlm = control->get_resource_limits_manager();
   int64_t n, cpu, q0, q1, q2;
   auto pub = get_public_key("alice"_n, "owner");

   // tier-1 name longer than 6 chars: soft-skipped -> no account, nothing drawn from sysio.
   rlm.get_account_limits("sysio"_n, q0, n, cpu);
   BOOST_REQUIRE_EQUAL( success(),
      push_action(ROA, "newnameduser"_n, mvo()("account","toolongt1")("pubkey",pub)("tier",1)) );
   produce_blocks();
   rlm.get_account_limits("sysio"_n, q1, n, cpu);
   BOOST_REQUIRE_EQUAL( q0, q1 );

   // tier-1 short prefix accepted -> account created, funded newaccount_ram from sysio's pool.
   BOOST_REQUIRE_EQUAL( success(),
      push_action(ROA, "newnameduser"_n, mvo()("account","acme")("pubkey",pub)("tier",1)) );
   produce_blocks();
   rlm.get_account_limits("sysio"_n, q2, n, cpu);
   BOOST_REQUIRE_EQUAL( q1 - q2, (int64_t)newaccount_ram );
} FC_LOG_AND_RETHROW()

// ---------------------------------------------------------------------------
// nodeownreg tests (OPP Node Owner NFT claim: create-in-flow + register + record ETH link)
//
// The depot dispatches nodeownreg once. It creates a fresh account, allocates the owner and
// records its ETH link atomically. Existing names must soft-reject even with a matching public
// key. Privileged standalone account creation and allocation remain separate administrative paths.
// ---------------------------------------------------------------------------

/// Shared mirrors of sysio.roa's node-owner registration audit values.
namespace nodeownerreg_audit = sysio_system::test_support::nodeownerreg;

class sysio_roa_nodeownreg_tester : public sysio_roa_tester {
public:
   static constexpr auto AUTHEX = "sysio.authex"_n;
   static constexpr auto DCLAIM = "sysio.dclaim"_n;

   sysio_roa_nodeownreg_tester() {
      create_accounts({DCLAIM});

      // Deploy authex -- the node-owner flow inline-records the depositor's ETH link there.
      set_code( AUTHEX, contracts::authex_wasm() );
      set_abi( AUTHEX, contracts::authex_abi().data() );
      set_privileged( AUTHEX );
      produce_blocks();

      const auto* accnt = control->find_account_metadata( AUTHEX );
      BOOST_REQUIRE( accnt != nullptr );
      abi_def abi;
      BOOST_REQUIRE_EQUAL(abi_serializer::to_abi(accnt->abi, abi), true);
      authex_abi_ser.set_abi(abi, fixture_abi_yield_function());

      // Production marks sysio.roa privileged and deliberately installs no cross-contract
      // active-permission delegation. Privilege lets nodeownreg declare sysio.authex.active on its
      // inline recordlink; keeping the fixture identical guards that authorization boundary.
      set_privileged( ROA );
      produce_blocks();
   }

   // Push nodeownreg the way the depot does: signed by ROA (which carries sysio.roa.active).
   action_result nodeownreg(const name& owner, uint8_t tier,
                            const fc::crypto::public_key& eth_pub_key,
                            const fc::crypto::public_key& wire_pub_key) {
      std::vector<char> eth_address(20, '\0');
      if (eth_pub_key.contains<fc::em::public_key_shim>()) {
         const auto address_bytes = fc::crypto::ethereum::address_to_bytes(eth_pub_key);
         eth_address.assign(address_bytes.begin(), address_bytes.end());
      }
      return nodeownreg_with_address(owner, tier, eth_pub_key, wire_pub_key, eth_address);
   }

   // Push nodeownreg with an explicit address to exercise its hard system-envelope boundary.
   action_result nodeownreg_with_address(const name& owner, uint8_t tier,
                                         const fc::crypto::public_key& eth_pub_key,
                                         const fc::crypto::public_key& wire_pub_key,
                                         const std::vector<char>& eth_address) {
      return push_action(ROA, "nodeownreg"_n, mvo()
         ("owner", owner)
         ("tier", tier)
         ("eth_pub_key", eth_pub_key)
         ("wire_pub_key", wire_pub_key)
         ("eth_address", eth_address));
   }

   // Read an authex link by row id so hard-rejection tests can prove no inline link was recorded.
   fc::variant get_authex_link(uint64_t id) {
      auto data = get_row_by_id(AUTHEX, AUTHEX, "links"_n, id);
      return data.empty() ? fc::variant()
         : authex_abi_ser.binary_to_variant(
              "links_s", data, fixture_abi_yield_function());
   }

   // Create a pre-existing account fixture with `wire_pub_key` as owner/active.
   action_result newnameduser(const name& account, const fc::crypto::public_key& wire_pub_key, uint8_t tier) {
      return push_action(ROA, "newnameduser"_n, mvo()
         ("account", account)("pubkey", wire_pub_key)("tier", tier));
   }

   // Seed an EVM link directly via the depot-only recordlink, signed as sysio.authex. Used to set up
   // a pre-existing link with a chosen key before a (mismatched) claim.
   action_result recordlink(const fc::crypto::public_key& pub_key, const name& account) {
      const auto address_bytes = fc::crypto::ethereum::address_to_bytes(pub_key);
      const std::vector<char> native_address(address_bytes.begin(), address_bytes.end());
      action act;
      act.account       = AUTHEX;
      act.name          = "recordlink"_n;
      act.authorization = {{AUTHEX, config::active_name}};
      act.data          = authex_abi_ser.variant_to_binary("recordlink",
         mvo()("account", account)("chain_kind", opp::types::ChainKind::CHAIN_KIND_EVM)
              ("pub_key", pub_key)("native_address", native_address),
         fixture_abi_yield_function());
      return base_tester::push_action(std::move(act), AUTHEX.to_uint64_t());
   }

   static fc::crypto::public_key gen_em_key() {
      return fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em).get_public_key();
   }
   static fc::crypto::public_key gen_k1_key() {
      return fc::crypto::private_key::generate(fc::crypto::private_key::key_type::k1).get_public_key();
   }

   // nodeownerreg reg_status + reject_reason values, shared with the depot dispatch tests.
   static constexpr uint64_t CONFIRMED              = nodeownerreg_audit::status_confirmed;
   static constexpr uint64_t REJECTED               = nodeownerreg_audit::status_rejected;
   static constexpr auto R_NAME_INVALID         = sysio::opp::attestations::NODE_OWNER_REJECT_REASON_NAME_INVALID;
   static constexpr auto R_ACCOUNT_EXISTS       = sysio::opp::attestations::NODE_OWNER_REJECT_REASON_ACCOUNT_EXISTS;
   static constexpr auto R_DUPLICATE            = sysio::opp::attestations::NODE_OWNER_REJECT_REASON_DUPLICATE;
   static constexpr auto R_LINK_KEY_MISMATCH    = sysio::opp::attestations::NODE_OWNER_REJECT_REASON_LINK_KEY_MISMATCH;
   static constexpr auto R_TIER_CAP_REACHED     = sysio::opp::attestations::NODE_OWNER_REJECT_REASON_TIER_CAP_REACHED;

   abi_serializer authex_abi_ser;
};

/// Fresh claims create the chosen authority, membership and Ethereum link for all tiers.
BOOST_FIXTURE_TEST_CASE( nodeownreg_happy_path, sysio_roa_nodeownreg_tester ) try {
   const auto wire_pub = gen_k1_key();
   const auto eth_pub = gen_em_key();
   for (const auto& [owner, tier] : {std::pair{"freshone"_n, uint8_t{2}},
                                   std::pair{"fresh"_n, uint8_t{1}},
                                   std::pair{"freshthree"_n, uint8_t{3}}}) {
      BOOST_REQUIRE((control->db().find<account_object, by_name>(owner) == nullptr));
      BOOST_REQUIRE_EQUAL(success(), nodeownreg(owner, tier, eth_pub, wire_pub));
      produce_blocks();
      const auto reg = get_nodeowner(owner);
      BOOST_REQUIRE(!reg.is_null());
      BOOST_CHECK_EQUAL(reg["tier"].as<uint32_t>(), tier);
      BOOST_CHECK_EQUAL(get_nodeownerreg(owner)["status"].as<uint64_t>(), CONFIRMED);
      const auto& active = control->get_authorization_manager().get_permission({owner, config::active_name});
      BOOST_REQUIRE_EQUAL(active.auth.keys.size(), 1u);
      BOOST_CHECK(active.auth.keys[0].key == wire_pub);
   }
} FC_LOG_AND_RETHROW()

/// ROA authority alone cannot invoke the claim-only allocation continuation.
BOOST_FIXTURE_TEST_CASE( nodeownfin_rejects_top_level_call, sysio_roa_nodeownreg_tester ) try {
   constexpr auto owner = "alice"_n;
   BOOST_REQUIRE((control->db().find<account_object, by_name>(owner) != nullptr));
   BOOST_REQUIRE_EQUAL(
      error("assertion failure with message: nodeownfin must be sent inline by sysio.roa"),
      push_action(ROA, "nodeownfin"_n, mvo()("owner", owner)("tier", 2)));
   BOOST_CHECK(get_nodeowner(owner).is_null());
   BOOST_CHECK(get_nodeownerreg(owner).is_null());
} FC_LOG_AND_RETHROW()

/// Public-key equality never authorizes registration into an existing account.
BOOST_FIXTURE_TEST_CASE( nodeownreg_rejects_existing_account_with_matching_key, sysio_roa_nodeownreg_tester ) try {
   const auto owner = "claimacct"_n;
   const auto wire_pub = gen_k1_key();
   BOOST_REQUIRE_EQUAL(success(), newnameduser(owner, wire_pub, 2));
   produce_blocks();
   const int64_t pool_before = get_ram_limit(config::system_account_name);
   int64_t ram_before = 0, net_before = 0, cpu_before = 0;
   auto& limits = control->get_resource_limits_manager();
   limits.get_account_limits(owner, ram_before, net_before, cpu_before);
   BOOST_REQUIRE_EQUAL(success(), nodeownreg(owner, 2, gen_em_key(), wire_pub));
   produce_blocks();
   BOOST_CHECK(get_nodeowner(owner).is_null());
   BOOST_CHECK(get_authex_link(0).is_null());
   const auto audit = get_nodeownerreg(owner);
   BOOST_CHECK_EQUAL(audit["status"].as<uint64_t>(), REJECTED);
   BOOST_CHECK_EQUAL(audit["reason"].as_string(), sysio::opp::attestations::NodeOwnerRejectReason_Name(R_ACCOUNT_EXISTS));
   const auto& active = control->get_authorization_manager().get_permission({owner, config::active_name});
   BOOST_REQUIRE_EQUAL(active.auth.keys.size(), 1u);
   BOOST_CHECK(active.auth.keys[0].key == wire_pub);
   int64_t ram_after = 0, net_after = 0, cpu_after = 0;
   limits.get_account_limits(owner, ram_after, net_after, cpu_after);
   BOOST_CHECK_EQUAL(ram_after, ram_before);
   BOOST_CHECK_EQUAL(net_after, net_before);
   BOOST_CHECK_EQUAL(cpu_after, cpu_before);
   BOOST_CHECK_EQUAL(get_ram_limit(config::system_account_name), pool_before);
} FC_LOG_AND_RETHROW()

// The depot envelope carries a raw EVM address. Anything other than exactly 20 bytes is a hard
// system invariant failure and must leave registration, audit, and authex state untouched.
BOOST_FIXTURE_TEST_CASE( nodeownreg_rejects_malformed_eth_address_lengths,
                         sysio_roa_nodeownreg_tester ) try {
   const auto owner    = "claimacct"_n;
   const auto wire_pub = gen_k1_key();
   const auto eth_pub  = gen_em_key();


   for (const auto size : {size_t{19}, size_t{21}}) {
      const std::vector<char> malformed_address(size, char{0x01});
      BOOST_REQUIRE_EQUAL(
         wasm_assert_msg("eth_address must be exactly 20 bytes"),
         nodeownreg_with_address(owner, 2, eth_pub, wire_pub, malformed_address));
      BOOST_REQUIRE(get_nodeowner(owner).is_null());
      BOOST_REQUIRE(get_nodeownerreg(owner).is_null());
      BOOST_REQUIRE(get_authex_link(0).is_null());
   }
} FC_LOG_AND_RETHROW()

// A different submitted key cannot bypass the existing-account rejection either.
BOOST_FIXTURE_TEST_CASE( nodeownreg_rejects_existing_account_with_different_key, sysio_roa_nodeownreg_tester ) try {
   const auto owner   = "claimacct"_n;
   const auto real_k  = gen_k1_key();   // key the account is actually created with
   const auto claimed = gen_k1_key();   // a different key in the claim
   const auto eth_pub = gen_em_key();

   BOOST_REQUIRE_EQUAL(success(), newnameduser(owner, real_k, 2));
   produce_blocks();

   BOOST_REQUIRE_EQUAL(success(), nodeownreg(owner, 2, eth_pub, claimed));
   produce_blocks();

   BOOST_REQUIRE(get_nodeowner(owner).is_null());
   auto audit = get_nodeownerreg(owner);
   BOOST_REQUIRE_EQUAL(audit["status"].as<uint64_t>(), REJECTED);
   BOOST_REQUIRE_EQUAL(audit["reason"].as_string(), sysio::opp::attestations::NodeOwnerRejectReason_Name(R_ACCOUNT_EXISTS));
} FC_LOG_AND_RETHROW()

// Privileged forcereg of an account that already holds a policy keeps the limits the policy granted.
// Public NFT claims reject existing accounts.
BOOST_FIXTURE_TEST_CASE( forcereg_keeps_existing_policy_limits, sysio_roa_nodeownreg_tester ) try {
   const auto owner    = "claimacct"_n;
   const auto wire_pub = gen_k1_key();

   // Create an account and add a policy before privileged registration (NODE_DADDY is the
   // tier-1 issuer seeded by the fixture).
   BOOST_REQUIRE_EQUAL(success(), newnameduser(owner, wire_pub, 2));
   produce_blocks();
   add_roa_policy(NODE_DADDY, owner, "0.0000 SYS", "0.0000 SYS", "1.0000 SYS", 0, 0);
   produce_blocks();

   // bytes_per_unit is a fixture constant (cf. verify_ram): the activation price is 104. The claim
   // registers at TIER 2, which regnodeowner provisions with no personal allocation -- the personal
   // policy is tier-1 only -- so registration stacks nothing on top of the planted policy.
   const int64_t bytes_per_unit    = 104;
   const int64_t planted_ram_bytes = 10000 * bytes_per_unit;   // 1.0000 SYS RAM-only policy

   // Pre-state: the account's creation gift plus the planted policy's RAM, and net/cpu still zero.
   const int64_t expected_ram = planted_ram_bytes + newaccount_ram;
   BOOST_REQUIRE(get_limits(owner) == (account_limits{.ram = expected_ram, .net = 0, .cpu = 0}));
   const auto daddy_before = get_nodeowner(NODE_DADDY);

   // Privileged allocation must preserve the existing policy.
   BOOST_REQUIRE_EQUAL(success(), push_action(ROA, "forcereg"_n, mvo()("owner", owner)("tier", 2)));
   produce_blocks();

   // Registration completed.
   auto reg = get_nodeowner(owner);
   BOOST_REQUIRE_EQUAL(reg.is_null(), false);
   BOOST_REQUIRE_EQUAL(reg["tier"].as<uint32_t>(), 2);
   BOOST_REQUIRE(get_nodeownerreg(owner).is_null());

   // A tier-2 registration adds no personal weight, so the limits are exactly what addpolicy left: the
   // creation gift is not added a second time.
   int64_t ram = 0, net = 0, cpu = 0;
   control->get_resource_limits_manager().get_account_limits(owner, ram, net, cpu);
   BOOST_REQUIRE_EQUAL(ram, expected_ram);
   BOOST_REQUIRE_EQUAL(net, 0);
   BOOST_REQUIRE_EQUAL(cpu, 0);

   // The planted policy is untouched: still issued by NODE_DADDY, still reclaimable via reducepolicy.
   auto pol = get_policy(owner, NODE_DADDY);
   BOOST_REQUIRE_EQUAL(pol.is_null(), false);
   BOOST_REQUIRE_EQUAL(pol["net_weight"].as_string(), "0.0000 SYS");
   BOOST_REQUIRE_EQUAL(pol["cpu_weight"].as_string(), "0.0000 SYS");
   BOOST_REQUIRE_EQUAL(pol["ram_weight"].as_string(), "1.0000 SYS");

   // Conservation: forcereg does not touch the planted-policy issuer's allocations (the planted
   // resources stay backed by NODE_DADDY's reserve; the node-owner allocation is independently backed).
   auto daddy_after = get_nodeowner(NODE_DADDY);
   BOOST_REQUIRE_EQUAL(daddy_after["allocated_sys"].as_string(), daddy_before["allocated_sys"].as_string());
   BOOST_REQUIRE_EQUAL(daddy_after["allocated_bw"].as_string(),  daddy_before["allocated_bw"].as_string());
   BOOST_REQUIRE_EQUAL(daddy_after["allocated_ram"].as_string(), daddy_before["allocated_ram"].as_string());
} FC_LOG_AND_RETHROW()

// Companion: a planted policy can carry NET/CPU as well as RAM. Privileged registration leaves them
// intact.
BOOST_FIXTURE_TEST_CASE( forcereg_keeps_existing_policy_net_cpu, sysio_roa_nodeownreg_tester ) try {
   const auto owner    = "claimacct"_n;
   const auto wire_pub = gen_k1_key();

   BOOST_REQUIRE_EQUAL(success(), newnameduser(owner, wire_pub, 2));
   produce_blocks();
   add_roa_policy(NODE_DADDY, owner, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   produce_blocks();

   const int64_t bytes_per_unit    = 104;
   const int64_t planted_ram_bytes = 10000 * bytes_per_unit;

   BOOST_REQUIRE_EQUAL(success(), push_action(ROA, "forcereg"_n, mvo()("owner", owner)("tier", 2)));
   produce_blocks();

   BOOST_REQUIRE_EQUAL(get_nodeowner(owner).is_null(), false);
   BOOST_REQUIRE(get_nodeownerreg(owner).is_null());

   // A tier-2 registration adds no personal weight, so the planted 1.0000 SYS of net/cpu and the
   // planted RAM (plus the one-time gift) survive registration unchanged.
   const int64_t expected_ram = planted_ram_bytes + newaccount_ram;
   int64_t ram = 0, net = 0, cpu = 0;
   control->get_resource_limits_manager().get_account_limits(owner, ram, net, cpu);
   BOOST_REQUIRE_EQUAL(ram, expected_ram);
   BOOST_REQUIRE_EQUAL(net, 10000); // 1.0000 SYS at precision 4
   BOOST_REQUIRE_EQUAL(cpu, 10000);
} FC_LOG_AND_RETHROW()

// TIER 1 is the only tier regnodeowner provisions a personal allocation for. The two tier-2 companions
// above add nothing, so this is the case with non-zero deltas: the planted policy's weights and the
// node-owner personal weights must stack, and the one-time newaccount_ram gift must be counted once
// rather than re-added.
BOOST_FIXTURE_TEST_CASE( forcereg_tier1_stacks_personal_weights_on_policy_limits, sysio_roa_nodeownreg_tester ) try {
   const auto owner    = "t1own"_n;   // tier-1 name rule: 2-6 characters
   const auto wire_pub = gen_k1_key();

   BOOST_REQUIRE_EQUAL(success(), newnameduser(owner, wire_pub, 1));
   produce_blocks();
   add_roa_policy(NODE_DADDY, owner, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   produce_blocks();

   const int64_t bytes_per_unit     = 104;
   const int64_t planted_ram_bytes  = 10000 * bytes_per_unit;   // 1.0000 SYS policy
   const int64_t personal_ram_bytes = 80    * bytes_per_unit;   // tier-1 personal RAM (0.0080 SYS)

   // Pre-state: the creation gift plus the planted policy only.
   const int64_t planted_ram = planted_ram_bytes + newaccount_ram;
   BOOST_REQUIRE(get_limits(owner) == (account_limits{.ram = planted_ram, .net = 10000, .cpu = 10000}));

   BOOST_REQUIRE_EQUAL(success(), push_action(ROA, "forcereg"_n, mvo()("owner", owner)("tier", 1)));
   produce_blocks();

   BOOST_REQUIRE_EQUAL(get_nodeowner(owner)["tier"].as<uint32_t>(), 1);
   BOOST_REQUIRE(get_nodeownerreg(owner).is_null());

   // Planted 1.0000 + personal 0.0500 = 1.0500 SYS of net/cpu, ram = planted + gift + personal, with the
   // gift NOT re-added.
   const int64_t expected_ram = planted_ram_bytes + newaccount_ram + personal_ram_bytes;
   int64_t ram = 0, net = 0, cpu = 0;
   control->get_resource_limits_manager().get_account_limits(owner, ram, net, cpu);
   BOOST_REQUIRE_EQUAL(ram, expected_ram);
   BOOST_REQUIRE_EQUAL(net, 10500);
   BOOST_REQUIRE_EQUAL(cpu, 10500);

   // Planted policy untouched; the tier-1 personal policy now sits alongside it.
   auto planted = get_policy(owner, NODE_DADDY);
   BOOST_REQUIRE_EQUAL(planted.is_null(), false);
   BOOST_REQUIRE_EQUAL(planted["net_weight"].as_string(), "1.0000 SYS");
   auto personal = get_policy(owner, owner);
   BOOST_REQUIRE_EQUAL(personal.is_null(), false);
   BOOST_REQUIRE_EQUAL(personal["net_weight"].as_string(), "0.0500 SYS");
   BOOST_REQUIRE_EQUAL(personal["ram_weight"].as_string(), "0.0080 SYS");
} FC_LOG_AND_RETHROW()

/// Registration adds the personal allocation to the limits the account holds, including ones set outside
/// sysio.roa.
BOOST_FIXTURE_TEST_CASE( forcereg_adds_to_limits_set_outside_roa, sysio_roa_nodeownreg_tester ) try {
   const auto owner = "t1own"_n;   // tier-1 name rule: 2-6 characters
   BOOST_REQUIRE_EQUAL(success(), newnameduser(owner, gen_k1_key(), 1));
   produce_blocks();
   const account_limits outside{.ram = 50'000, .net = 7, .cpu = 9};
   set_limits(owner, outside);
   produce_blocks();

   BOOST_REQUIRE_EQUAL(success(), push_action(ROA, "forcereg"_n, mvo()("owner", owner)("tier", 1)));
   produce_blocks();

   BOOST_REQUIRE(get_limits(owner) ==
                 (account_limits{.ram = outside.ram + 80 * 104, .net = outside.net + 500, .cpu = outside.cpu + 500}));
} FC_LOG_AND_RETHROW()

/// A claim's account is funded from sysio's pool like any other. With the pool short, the native newaccount
/// that nodeownreg sends fails and the whole claim rolls back, audit row included.
BOOST_FIXTURE_TEST_CASE( nodeownreg_fails_whole_when_sysio_pool_is_short, sysio_roa_nodeownreg_tester ) try {
   const auto owner = "claimacct"_n;

   const int64_t short_pool = static_cast<int64_t>(newaccount_ram) - 1;
   set_sysio_pool(short_pool);

   BOOST_REQUIRE_EQUAL(wasm_assert_msg("insufficient ram"), nodeownreg(owner, 2, gen_em_key(), gen_k1_key()));
   BOOST_REQUIRE(get_nodeowner(owner).is_null());
   BOOST_REQUIRE(get_nodeownerreg(owner).is_null());
   BOOST_REQUIRE(get_authex_link(0).is_null());
   BOOST_REQUIRE((control->db().find<account_object, by_name>(owner) == nullptr));
   BOOST_REQUIRE_EQUAL(short_pool, get_ram_limit(config::system_account_name));
} FC_LOG_AND_RETHROW()

// A tier-2 owner holds no CPU after this change, so it reaches
// transaction_context::verify_init_subjective_billing() with an objective limit of zero and is
// admitted purely on the subjective allowance. Objective billing is not the whole story here:
// addpolicy's payer is sysio.roa, but the subjective check looks at first-authorizers that are NOT
// payers, which is the issuer. Pushed without an explicit billed CPU so that check actually runs.
BOOST_FIXTURE_TEST_CASE( zero_cpu_owner_issues_under_subjective_billing, sysio_roa_full_tester ) try {
   create_accounts({"t2owner"_n, "targetacct"_n}, false, false, false, false);
   register_node_owner("t2owner"_n, 2);
   // The issuer pays for the policy rows, so it funds them first with RAM only, keeping CPU at zero.
   add_roa_policy("t2owner"_n, "t2owner"_n, "0.0000 SYS", "0.0000 SYS", "0.0010 SYS", 0, 0);
   produce_block();

   auto& rlm = control->get_resource_limits_manager();
   int64_t ram = 0, net = 0, cpu = 0;
   rlm.get_account_limits("t2owner"_n, ram, net, cpu);
   BOOST_REQUIRE_EQUAL(net, 0);
   BOOST_REQUIRE_EQUAL(cpu, 0);

   auto& sub_bill = control->get_mutable_subjective_billing();
   sub_bill.set_disabled(false);
   BOOST_REQUIRE_GT(sub_bill.get_subjective_account_cpu_allowed().count(), 0);

   auto trace = push_subjective_action("t2owner"_n, "addpolicy"_n, mvo()
      ("owner", "targetacct")("issuer", "t2owner")
      ("net_weight", "0.0100 SYS")("cpu_weight", "0.0100 SYS")("ram_weight", "0.0100 SYS")
      ("time_block", 0)("network_gen", 0));
   BOOST_REQUIRE(!trace->except);
   produce_block();

   // The grant landed, and the issuer still holds nothing of its own.
   rlm.get_account_limits("targetacct"_n, ram, net, cpu);
   BOOST_REQUIRE_EQUAL(net, 100);
   BOOST_REQUIRE_EQUAL(cpu, 100);
   rlm.get_account_limits("t2owner"_n, ram, net, cpu);
   BOOST_REQUIRE_EQUAL(cpu, 0);

   // Prove the admission gate was actually reached rather than skipped: with the allowance driven
   // to zero the identical push is rejected by it. Without this, the assertions above would pass
   // just as happily if explicit_billed_cpu_time had short-circuited the check.
   sub_bill.set_subjective_account_cpu_allowed(fc::microseconds(0));
   BOOST_REQUIRE_EXCEPTION(
      push_subjective_action("t2owner"_n, "addpolicy"_n, mvo()
         ("owner", "targetacct")("issuer", "t2owner")
         ("net_weight", "0.0100 SYS")("cpu_weight", "0.0000 SYS")("ram_weight", "0.0000 SYS")
         ("time_block", 0)("network_gen", 0)),
      tx_cpu_usage_exceeded,
      fc_exception_message_contains("Subjectively terminated trx"));
} FC_LOG_AND_RETHROW()

// Account already carries a DIFFERENT EVM link (e.g. an operator createlink or an earlier deposit
// key) -> nodeownreg soft-fails LINK_KEY_MISMATCH rather than recording CONFIRMED against a stale
// link or silently keeping the old key.
BOOST_FIXTURE_TEST_CASE( nodeownreg_link_key_mismatch, sysio_roa_nodeownreg_tester ) try {
   const auto owner    = "claimacct"_n;
   const auto wire_pub = gen_k1_key();
   const auto eth_a    = gen_em_key();   // key already linked to the account
   const auto eth_b    = gen_em_key();   // depositor key in the new claim

   // Pre-existing EVM link with eth_a; the account is not yet a node owner.
   BOOST_REQUIRE_EQUAL(success(), recordlink(eth_a, owner));
   produce_blocks();

   // Claim with a different depositor key -> soft-fail, not registered, link untouched.
   BOOST_REQUIRE_EQUAL(success(), nodeownreg(owner, 2, eth_b, wire_pub));
   produce_blocks();

   BOOST_REQUIRE(get_nodeowner(owner).is_null());
   auto audit = get_nodeownerreg(owner);
   BOOST_REQUIRE_EQUAL(audit["status"].as<uint64_t>(), REJECTED);
   BOOST_REQUIRE_EQUAL(audit["reason"].as_string(), sysio::opp::attestations::NodeOwnerRejectReason_Name(R_LINK_KEY_MISMATCH));
} FC_LOG_AND_RETHROW()

// Name invalid for the tier (tier-1 name > 6 chars) -> REJECTED/NAME_INVALID (account need not exist).
BOOST_FIXTURE_TEST_CASE( nodeownreg_name_invalid, sysio_roa_nodeownreg_tester ) try {
   const auto owner = "toolongname"_n;   // 11 chars: valid charset, too long for tier 1
   BOOST_REQUIRE_EQUAL(success(), nodeownreg(owner, 1, gen_em_key(), gen_k1_key()));
   produce_blocks();

   BOOST_REQUIRE(get_nodeowner(owner).is_null());
   auto audit = get_nodeownerreg(owner);
   BOOST_REQUIRE_EQUAL(audit["status"].as<uint64_t>(), REJECTED);
   BOOST_REQUIRE_EQUAL(audit["reason"].as_string(), sysio::opp::attestations::NodeOwnerRejectReason_Name(R_NAME_INVALID));
} FC_LOG_AND_RETHROW()

// No tier may claim a name under the reserved sysio. prefix, however deep: newnameduser creates nothing (sysio's RAM
// pool is untouched) and nodeownreg records REJECTED/NAME_INVALID.
BOOST_FIXTURE_TEST_CASE( nodeownreg_rejects_reserved_system_names, sysio_roa_nodeownreg_tester ) try {
   constexpr auto    tier2_name  = "sysio.pwn"_n;
   constexpr auto    nested_name = "sysio.a.b"_n;   // prefix() is "sysio.a": the rule must match the leading segment
   constexpr uint8_t tier2 = 2, tier3 = 3;
   auto& rlm = control->get_resource_limits_manager();
   const auto wire_pub = gen_k1_key();

   for (const auto& [owner, tier] : {std::pair{tier2_name, tier2}, std::pair{nested_name, tier3}}) {
      int64_t net = 0, cpu = 0, pool_before = 0, pool_after = 0;
      rlm.get_account_limits(config::system_account_name, pool_before, net, cpu);
      BOOST_REQUIRE_EQUAL(success(), newnameduser(owner, wire_pub, tier));
      produce_blocks();
      rlm.get_account_limits(config::system_account_name, pool_after, net, cpu);
      BOOST_CHECK_EQUAL(pool_before, pool_after);

      BOOST_REQUIRE_EQUAL(success(), nodeownreg(owner, tier, gen_em_key(), wire_pub));
      produce_blocks();
      BOOST_CHECK(get_nodeowner(owner).is_null());
      const auto audit = get_nodeownerreg(owner);
      BOOST_REQUIRE(!audit.is_null());
      BOOST_CHECK_EQUAL(audit["status"].as<uint64_t>(), REJECTED);
      BOOST_CHECK_EQUAL(audit["reason"].as_string(), sysio::opp::attestations::NodeOwnerRejectReason_Name(R_NAME_INVALID));
   }
} FC_LOG_AND_RETHROW()

// No tier may claim a name containing a `.`, even one inside the tier's length range: nothing is created (sysio's RAM
// pool is untouched) and nodeownreg records REJECTED/NAME_INVALID. The name without its dot registers.
BOOST_FIXTURE_TEST_CASE( nodeownreg_rejects_dotted_names, sysio_roa_nodeownreg_tester ) try {
   constexpr uint8_t tier1 = 1, tier2 = 2, tier3 = 3;
   auto& rlm = control->get_resource_limits_manager();
   const auto sysio_pool = [&] {
      int64_t ram = 0, net = 0, cpu = 0;
      rlm.get_account_limits(config::system_account_name, ram, net, cpu);
      return ram;
   };
   const auto account_exists = [&](name account) {
      return control->db().find<account_object, by_name>(account) != nullptr;
   };

   for (const auto& [dotted, dot_free, tier] : {std::tuple{"ab.cd"_n, "abcd"_n, tier1},
                                                std::tuple{"acme.ceo"_n, "acmeceo"_n, tier2},
                                                std::tuple{".lead"_n, "lead"_n, tier2},
                                                std::tuple{"bond.judge"_n, "bondjudge"_n, tier3}}) {
      const auto wire_pub = gen_k1_key();
      const auto pool_before = sysio_pool();
      BOOST_REQUIRE_EQUAL(success(), newnameduser(dotted, wire_pub, tier));
      produce_blocks();
      BOOST_REQUIRE_EQUAL(success(), nodeownreg(dotted, tier, gen_em_key(), wire_pub));
      produce_blocks();
      BOOST_CHECK_EQUAL(sysio_pool(), pool_before);
      BOOST_CHECK(!account_exists(dotted));
      BOOST_CHECK(get_nodeowner(dotted).is_null());
      const auto rejected = get_nodeownerreg(dotted);
      BOOST_REQUIRE(!rejected.is_null());
      BOOST_CHECK_EQUAL(rejected["status"].as<uint64_t>(), REJECTED);
      BOOST_CHECK_EQUAL(rejected["reason"].as_string(), sysio::opp::attestations::NodeOwnerRejectReason_Name(R_NAME_INVALID));

      BOOST_REQUIRE_EQUAL(success(), nodeownreg(dot_free, tier, gen_em_key(), wire_pub));
      produce_blocks();
      BOOST_CHECK(account_exists(dot_free));
      BOOST_CHECK(!get_nodeowner(dot_free).is_null());
      const auto confirmed = get_nodeownerreg(dot_free);
      BOOST_REQUIRE(!confirmed.is_null());
      BOOST_CHECK_EQUAL(confirmed["status"].as<uint64_t>(), CONFIRMED);
   }
} FC_LOG_AND_RETHROW()

// Replay after a successful claim -> REJECTED/DUPLICATE, no abort.
BOOST_FIXTURE_TEST_CASE( nodeownreg_already_registered, sysio_roa_nodeownreg_tester ) try {
   const auto owner    = "claimacct"_n;
   const auto wire_pub = gen_k1_key();
   const auto eth_pub  = gen_em_key();

   BOOST_REQUIRE_EQUAL(success(), nodeownreg(owner, 2, eth_pub, wire_pub));
   produce_blocks();

   BOOST_REQUIRE_EQUAL(success(), nodeownreg(owner, 2, eth_pub, wire_pub));
   produce_blocks();
   auto audit = get_nodeownerreg(owner);
   BOOST_REQUIRE_EQUAL(audit["status"].as<uint64_t>(), REJECTED);
   BOOST_REQUIRE_EQUAL(audit["reason"].as_string(), sysio::opp::attestations::NodeOwnerRejectReason_Name(R_DUPLICATE));
} FC_LOG_AND_RETHROW()

/// At capacity, both existing and fresh accounts reject without allocating resources or an ETH link.
BOOST_FIXTURE_TEST_CASE( nodeownreg_full_tier_has_no_registration_side_effects,
                         sysio_roa_nodeownreg_tester ) try {
   namespace owners = sysio_system::test_support::nodeowners;
   owners::fill_tier1(*this, abi_ser);
   const auto eth_pub = gen_em_key();
   const auto fresh = "fresh"_n;
   auto& limits = control->get_resource_limits_manager();
   int64_t ram_before = 0, ram_after = 0, net = 0, cpu = 0;
   limits.get_account_limits(config::system_account_name, ram_before, net, cpu);
   const account_limits alice_before = get_limits("alice"_n);
   const auto bucket_before = get_policy("sysio.acct"_n, config::system_account_name);

   for (const auto owner : {"alice"_n, fresh}) {
      const auto wire_pub = get_public_key(owner, "active");
      BOOST_REQUIRE_EQUAL(success(), newnameduser(owner, wire_pub, owners::tier1));
      produce_block();
      BOOST_REQUIRE_EQUAL(success(), nodeownreg(owner, owners::tier1, eth_pub, wire_pub));
      produce_block();
      const auto audit = get_nodeownerreg(owner);
      BOOST_REQUIRE(!audit.is_null());
      BOOST_CHECK_EQUAL(audit["status"].as<uint64_t>(), REJECTED);
      BOOST_CHECK_EQUAL(audit["reason"].as_string(), sysio::opp::attestations::NodeOwnerRejectReason_Name(owner == fresh ? R_TIER_CAP_REACHED : R_ACCOUNT_EXISTS));
      BOOST_CHECK(get_nodeowner(owner).is_null());
      BOOST_CHECK(get_authex_link(0).is_null());
      BOOST_CHECK_EQUAL(owners::count(*this, abi_ser, owners::tier1), owners::tier1_cap);
   }
   BOOST_CHECK((control->db().find<account_object, by_name>(fresh) == nullptr));
   limits.get_account_limits(config::system_account_name, ram_after, net, cpu);
   BOOST_CHECK_EQUAL(ram_after, ram_before);
   BOOST_CHECK(get_limits("alice"_n) == alice_before);
   BOOST_CHECK_EQUAL(get_policy("sysio.acct"_n, config::system_account_name)["ram_weight"].as<asset>(),
                     bucket_before["ram_weight"].as<asset>());
} FC_LOG_AND_RETHROW()

/// Capacity is checked after the existing claim-payload rejection reasons.
BOOST_FIXTURE_TEST_CASE( nodeownreg_full_tier_preserves_rejection_precedence,
                         sysio_roa_nodeownreg_tester ) try {
   namespace owners = sysio_system::test_support::nodeowners;
   const auto eth_pub = gen_em_key();
   BOOST_REQUIRE_EQUAL(success(), push_action(ROA, "forcereg"_n, mvo()("owner", "alice")("tier", owners::tier1)));
   produce_block();
   const auto linked_key = gen_em_key();
   constexpr auto linked_name = "linked"_n;
   BOOST_REQUIRE((control->db().find<account_object, by_name>(linked_name) == nullptr));
   BOOST_REQUIRE_EQUAL(success(), recordlink(linked_key, linked_name));
   produce_block();
   owners::fill_tier1(*this, abi_ser);

   for (const auto& [owner, key, reason] : {
           std::tuple{"alice"_n, get_public_key("alice"_n, "active"), R_DUPLICATE},
           std::tuple{"carol"_n, gen_k1_key(), R_ACCOUNT_EXISTS},
           std::tuple{linked_name, gen_k1_key(), R_LINK_KEY_MISMATCH},
           std::tuple{"toolong"_n, gen_k1_key(), R_NAME_INVALID}}) {
      BOOST_REQUIRE_EQUAL(success(), newnameduser(owner, key, owners::tier1));
      produce_block();
      BOOST_REQUIRE_EQUAL(success(), nodeownreg(owner, owners::tier1, eth_pub, key));
      produce_block();
      const auto audit = get_nodeownerreg(owner);
      BOOST_REQUIRE(!audit.is_null());
      BOOST_CHECK_EQUAL(audit["status"].as<uint64_t>(), REJECTED);
      BOOST_CHECK_EQUAL(audit["reason"].as_string(), sysio::opp::attestations::NodeOwnerRejectReason_Name(reason));
      BOOST_CHECK_EQUAL(owners::count(*this, abi_ser, owners::tier1), owners::tier1_cap);
   }
   BOOST_CHECK(!get_nodeowner("alice"_n).is_null());
   BOOST_CHECK(get_nodeowner(linked_name).is_null());
   BOOST_CHECK((control->db().find<account_object, by_name>(linked_name) == nullptr));
   BOOST_CHECK(get_nodeowner("carol"_n).is_null());
   BOOST_CHECK((control->db().find<account_object, by_name>("toolong"_n) == nullptr));
   BOOST_CHECK_EQUAL(get_authex_link(0)["pub_key"].as<fc::crypto::public_key>(), linked_key);
   BOOST_CHECK(get_authex_link(1).is_null());
} FC_LOG_AND_RETHROW()

// Invalid tier is a depot/system invariant -> hard abort (not a soft-fail).
BOOST_FIXTURE_TEST_CASE( nodeownreg_invalid_tier, sysio_roa_nodeownreg_tester ) try {
   const auto wire_pub = gen_k1_key();
   const auto eth_pub  = gen_em_key();
   BOOST_REQUIRE_EQUAL(
      error("assertion failure with message: Tier level must be between 1 and 3"),
      nodeownreg("someacct"_n, 0, eth_pub, wire_pub));
   BOOST_REQUIRE_EQUAL(
      error("assertion failure with message: Tier level must be between 1 and 3"),
      nodeownreg("someacct"_n, 4, eth_pub, wire_pub));
} FC_LOG_AND_RETHROW()

// An EM depositor key that is not a secp256k1 point is a depot invariant -> hard abort. msgch drops
// such keys before dispatch; one that arrived anyway would make recordlink skip the link while this
// action recorded CONFIRMED, so nothing may be registered, audited or linked.
BOOST_FIXTURE_TEST_CASE( nodeownreg_rejects_em_key_off_the_curve, sysio_roa_nodeownreg_tester ) try {
   const auto owner    = "claimacct"_n;
   const auto wire_pub = gen_k1_key();

   // x = 0 has no point (7 is not a square mod p); the all-zero bytes have no valid prefix either.
   fc::em::public_key_data zero_x{};
   zero_x[0] = 0x02;
   for (const auto& key_bytes : {fc::em::public_key_data{}, zero_x}) {
      const fc::crypto::public_key eth_pub{fc::crypto::public_key::storage_type{fc::em::public_key_shim{key_bytes}}};
      action act;
      act.account = ROA;
      act.name    = "nodeownreg"_n;
      // Packed raw: the ABI serializer's key rendering refuses some of these encodings.
      act.data    = fc::raw::pack(std::make_tuple(owner, uint8_t{2}, eth_pub, wire_pub,
                                                  std::vector<char>(20, char{0x01})));
      BOOST_REQUIRE_EQUAL(error("assertion failure with message: eth_pub_key must be a secp256k1 curve point"),
                          base_tester::push_action(std::move(act), ROA.to_uint64_t()));
      BOOST_REQUIRE(get_nodeowner(owner).is_null());
      BOOST_REQUIRE(get_nodeownerreg(owner).is_null());
      BOOST_REQUIRE(get_authex_link(0).is_null());
   }
} FC_LOG_AND_RETHROW()

// Non-EM depositor key is a depot invariant -> hard abort.
BOOST_FIXTURE_TEST_CASE( nodeownreg_non_em_key, sysio_roa_nodeownreg_tester ) try {
   const auto wire_pub = gen_k1_key();
   BOOST_REQUIRE_EQUAL(
      error("assertion failure with message: eth_pub_key must be an EM (secp256k1) public key"),
      nodeownreg("someacct"_n, 1, gen_k1_key(), wire_pub));   // K1 depositor key -> reject
} FC_LOG_AND_RETHROW()

// ---- RAM billing: policy rows bill the issuer, every other row bills sysio ----

// Each dust addpolicy bills its row to the issuer and leaves sysio.roa's and sysio's RAM untouched.
BOOST_FIXTURE_TEST_CASE( dust_policies_bill_the_issuer, sysio_roa_full_tester ) try {
   const account_name issuer = node_owners[2];
   const std::vector<account_name> users{create_newuser(issuer), create_newuser(issuer), create_newuser(issuer)};
   produce_block();

   // onblock bills sysio once per block, so the measurements share one block.
   const int64_t issuer_before = ram_usage(issuer);
   const int64_t roa_before    = ram_usage(ROA);
   const int64_t sysio_before  = ram_usage(config::system_account_name);
   for (const account_name user : users)
      add_roa_policy(issuer, user, "0.0000 SYS", "0.0000 SYS", "0.0001 SYS", 0, 0);

   BOOST_REQUIRE_EQUAL(ram_usage(issuer) - issuer_before, POLICY_ROW_BYTES * static_cast<int64_t>(users.size()));
   BOOST_REQUIRE_EQUAL(ram_usage(ROA), roa_before);
   BOOST_REQUIRE_EQUAL(ram_usage(config::system_account_name), sysio_before);
   for (const account_name user : users)
      BOOST_REQUIRE_EQUAL(policy_payer(user, issuer), issuer);

   // newuser's update of the account-creation bucket keeps it billed to its issuer, sysio.
   BOOST_REQUIRE_EQUAL(policy_payer("sysio.acct"_n, config::system_account_name), config::system_account_name);
} FC_LOG_AND_RETHROW()

// An issuer with no spare RAM cannot issue a policy: the chain refuses the row the issuer would pay for.
BOOST_FIXTURE_TEST_CASE( addpolicy_needs_issuer_ram, sysio_roa_full_tester ) try {
   const account_name issuer = node_owners[2];
   const account_name user   = create_newuser(issuer);
   produce_block();
   account_limits limits = get_limits(issuer);
   limits.ram = ram_usage(issuer);
   set_limits(issuer, limits);
   produce_block();

   BOOST_REQUIRE_EXCEPTION(add_roa_policy(issuer, user, "0.0000 SYS", "0.0000 SYS", "0.0001 SYS", 0, 0),
                           ram_usage_exceeded,
                           fc_exception_message_starts_with("account " + issuer.to_string() + " has insufficient ram"));
   BOOST_REQUIRE(get_policy(user, issuer).is_null());
} FC_LOG_AND_RETHROW()

// expandpolicy, extendpolicy and a partial reducepolicy keep the row billed to its issuer; the reducepolicy that erases
// it refunds the issuer.
BOOST_FIXTURE_TEST_CASE( policy_row_stays_with_issuer_until_erased, sysio_roa_full_tester ) try {
   const account_name issuer = node_owners[2];
   const account_name user   = create_newuser(issuer);
   produce_block();
   const int64_t issuer_before = ram_usage(issuer);
   const int64_t roa_before    = ram_usage(ROA);

   add_roa_policy(issuer, user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   expand_roa_policy(issuer, user, "0.5000 SYS", "0.5000 SYS", "0.5000 SYS", 0);
   const uint32_t unlock_block = control->head().block_num() + 2;
   BOOST_REQUIRE_EQUAL(success(), extend_policy(user, issuer, unlock_block));
   produce_blocks(2);
   reduce_roa_policy(issuer, user, "0.5000 SYS", "0.5000 SYS", "0.5000 SYS", 0);
   BOOST_REQUIRE_EQUAL(policy_payer(user, issuer), issuer);
   BOOST_REQUIRE_EQUAL(ram_usage(issuer) - issuer_before, POLICY_ROW_BYTES);

   reduce_roa_policy(issuer, user, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0);
   BOOST_REQUIRE(get_policy(user, issuer).is_null());
   BOOST_REQUIRE_EQUAL(ram_usage(issuer), issuer_before);
   BOOST_REQUIRE_EQUAL(ram_usage(ROA), roa_before);
} FC_LOG_AND_RETHROW()

// A fresh tier-1 owner issues from its personal RAM until it runs out; the next policy is refused.
BOOST_FIXTURE_TEST_CASE( tier1_owner_issues_until_personal_ram_runs_out, sysio_roa_nodeownreg_tester ) try {
   constexpr int64_t policies_per_fresh_tier1_owner = 40;
   constexpr uint8_t tier1 = 1, tier2 = 2;
   const account_name owner = "fullt1"_n;
   BOOST_REQUIRE_EQUAL(success(), nodeownreg(owner, tier1, gen_em_key(), get_public_key(owner, "active")));
   produce_block();
   BOOST_REQUIRE_EQUAL(policy_payer(owner, owner), owner);

   const int64_t spare = get_ram_limit(owner) - ram_usage(owner);
   const int64_t fits  = spare / POLICY_ROW_BYTES;
   BOOST_TEST_MESSAGE("fresh tier-1 owner: " << spare << " spare bytes, " << fits << " policy rows");
   BOOST_REQUIRE_EQUAL(fits, policies_per_fresh_tier1_owner);

   std::vector<account_name> users;
   for (int64_t i = 0; i <= fits; ++i) {
      const account_name user{std::string("tgt") + static_cast<char>('a' + i / 26) + static_cast<char>('a' + i % 26)};
      BOOST_REQUIRE_EQUAL(success(), newnameduser(user, gen_k1_key(), tier2));
      users.push_back(user);
   }
   produce_block();

   for (int64_t i = 0; i < fits; ++i)
      add_roa_policy(owner, users[i], "0.0000 SYS", "0.0000 SYS", "0.0001 SYS", 0, 0);
   BOOST_REQUIRE_EXCEPTION(add_roa_policy(owner, users.back(), "0.0000 SYS", "0.0000 SYS", "0.0001 SYS", 0, 0),
                           ram_usage_exceeded,
                           fc_exception_message_starts_with("account " + owner.to_string() + " has insufficient ram"));
   BOOST_REQUIRE_LT(get_ram_limit(owner) - ram_usage(owner), POLICY_ROW_BYTES);
} FC_LOG_AND_RETHROW()

// A tier-2 or tier-3 owner holds only its account gift, short of one policy row. A self-issued addpolicy funds its own
// row in one action once the RAM weight covers the shortfall; one unit less is refused.
BOOST_FIXTURE_TEST_CASE( tier2_tier3_owner_funds_its_first_policy_itself, sysio_roa_nodeownreg_tester ) try {
   constexpr int64_t min_self_funding_units = 1;
   for (const auto& [owner, tier] : {std::pair{"selftwo"_n, uint8_t{2}}, std::pair{"selfthree"_n, uint8_t{3}}}) {
      BOOST_REQUIRE_EQUAL(success(), nodeownreg(owner, tier, gen_em_key(), get_public_key(owner, "active")));
      produce_block();
      BOOST_REQUIRE_EQUAL(get_ram_limit(owner), static_cast<int64_t>(newaccount_ram));

      const int64_t spare = get_ram_limit(owner) - ram_usage(owner);
      BOOST_REQUIRE_LT(spare, POLICY_ROW_BYTES);
      const int64_t unit_bytes = static_cast<int64_t>(bytes_per_unit);
      const int64_t min_units  = (POLICY_ROW_BYTES - spare + unit_bytes - 1) / unit_bytes;
      BOOST_TEST_MESSAGE("tier-" << int(tier) << " owner: " << spare << " spare bytes, needs " << min_units
                                  << " units");
      BOOST_REQUIRE_EQUAL(min_units, min_self_funding_units);

      // NET keeps one weight non-zero when the RAM weight is zero.
      const std::string no_ram = "account " + owner.to_string() + " has insufficient ram";
      BOOST_REQUIRE_EXCEPTION(add_roa_policy(owner, owner, "0.0001 SYS", "0.0000 SYS", sys_units(min_units - 1), 0, 0),
                              ram_usage_exceeded, fc_exception_message_starts_with(no_ram));
      add_roa_policy(owner, owner, "0.0000 SYS", "0.0000 SYS", sys_units(min_units), 0, 0);
      BOOST_REQUIRE_EQUAL(policy_payer(owner, owner), owner);
      BOOST_REQUIRE_LE(ram_usage(owner), get_ram_limit(owner));
   }
} FC_LOG_AND_RETHROW()

// Registration bills nodeowners and the claim audit row to sysio and the tier-1 personal policy to its owner, for every
// tier, for forcereg and for a rejected claim; sysio.roa's RAM is untouched.
BOOST_FIXTURE_TEST_CASE( registration_bills_sysio_and_the_owner, sysio_roa_nodeownreg_tester ) try {
   constexpr uint8_t tier1 = 1, tier2 = 2, tier3 = 3;
   const int64_t roa_before = ram_usage(ROA);
   BOOST_REQUIRE_EQUAL(get_ram_limit(ROA), roa_before);
   const auto audit_payer = [&](account_name owner) {
      return row_payer("nodeownerreg"_n, make_kv_scoped_key(NETWORK_GEN, owner.to_uint64_t()));
   };
   const auto owner_payer = [&](account_name owner) {
      return row_payer("nodeowners"_n, make_kv_scoped_key(NETWORK_GEN, owner.to_uint64_t()));
   };

   for (const auto& [owner, tier] : {std::pair{"regone"_n, tier1}, std::pair{"regtwo"_n, tier2},
                                     std::pair{"regthree"_n, tier3}}) {
      BOOST_REQUIRE_EQUAL(success(), nodeownreg(owner, tier, gen_em_key(), gen_k1_key()));
      produce_block();
      BOOST_REQUIRE_EQUAL(get_nodeownerreg(owner)["status"].as<uint64_t>(), CONFIRMED);
      BOOST_REQUIRE_EQUAL(owner_payer(owner), config::system_account_name);
      BOOST_REQUIRE_EQUAL(audit_payer(owner), config::system_account_name);
      if (tier == tier1)
         BOOST_REQUIRE_EQUAL(policy_payer(owner, owner), owner);
      else
         BOOST_REQUIRE(get_policy(owner, owner).is_null());
   }

   const account_name rejected = "ab.cd"_n;
   BOOST_REQUIRE_EQUAL(success(), nodeownreg(rejected, tier1, gen_em_key(), gen_k1_key()));
   produce_block();
   BOOST_REQUIRE_EQUAL(get_nodeownerreg(rejected)["status"].as<uint64_t>(), REJECTED);
   BOOST_REQUIRE_EQUAL(audit_payer(rejected), config::system_account_name);

   BOOST_REQUIRE_EQUAL(success(), regnodeowner("alice"_n, tier2));
   produce_block();
   BOOST_REQUIRE_EQUAL(owner_payer("alice"_n), config::system_account_name);

   BOOST_REQUIRE_EQUAL(ram_usage(ROA), roa_before);
} FC_LOG_AND_RETHROW()

// ---- activateroa supply validation ----

// Deploys sysio.roa privileged but does NOT call activateroa (the standard fixtures auto-activate via
// init_roa with a fixed 75496 SYS supply), so activateroa's own input validation can be exercised
// directly with arbitrary supplies.
class roa_unactivated_tester : public tester {
public:
   roa_unactivated_tester() : tester(setup_policy::full_except_do_not_set_finalizers) {
      create_account(ROA,              config::system_account_name, false, true,  false, false);
      create_account("sysio.acct"_n,   config::system_account_name, false, false, false, false);
      create_account("sysio.authex"_n, config::system_account_name, false, false, false, false);
      set_contract(ROA, contracts::roa_wasm(), contracts::roa_abi().data());
      push_action(config::system_account_name, "setpriv"_n, config::system_account_name,
                  mvo()("account", ROA)("is_priv", 1));
      produce_block();
   }

   transaction_trace_ptr activate(const std::string& total_sys, uint64_t bytes_per_unit) {
      return base_tester::push_action(ROA, "activateroa"_n, ROA,
                                      mvo()("total_sys", total_sys)("bytes_per_unit", bytes_per_unit));
   }
};

// A supply so small that tier rounding makes the node-owner reserve exceed it (total 13 -> reserve 21,
// leftover -8) must be rejected, not silently underflow the signed->unsigned byte conversion and
// activate ROA with garbage RAM quotas.
BOOST_FIXTURE_TEST_CASE( activateroa_rejects_tiny_supply, roa_unactivated_tester ) try {
   BOOST_REQUIRE_EXCEPTION(
      activate("0.0013 SYS", 104),  // 13 smallest units; reserve rounds to 21 > 13
      sysio_assert_message_exception,
      sysio_assert_message_is("Total SYS too small: node-owner reserve exceeds supply"));
} FC_LOG_AND_RETHROW()

// A normal supply still activates cleanly through the same guards.
BOOST_FIXTURE_TEST_CASE( activateroa_accepts_normal_supply, roa_unactivated_tester ) try {
   BOOST_REQUIRE_NO_THROW( activate("75496.0000 SYS", 104) );
} FC_LOG_AND_RETHROW()

// activateroa carves sysio's 1/10 share of every tier-1 slot into its pool up front and gives it the whole leftover.
// sysio.roa gets no pool: its quota is pinned to what it already uses. sysio.roa's usage, the pools and every
// node-owner budget partition the supply exactly -- no bytes minted or lost.
BOOST_FIXTURE_TEST_CASE( activateroa_carves_sysio_pool, roa_unactivated_tester ) try {
   constexpr int64_t total_units    = 754'960'000; // 75,496.0000 SYS
   constexpr int64_t bytes_per_unit = 104;
   // Before sysio.roa stopped keeping half the leftover: its pool, and sysio's.
   constexpr int64_t former_roa_pool   = 157'021'280;
   constexpr int64_t former_sysio_pool = 6'752'350'696;

   auto quota = [&](account_name a) {
      int64_t ram, net, cpu;
      control->get_resource_limits_manager().get_account_limits(a, ram, net, cpu);
      return ram;
   };
   const int64_t roa_usage = control->get_resource_limits_manager().get_account_ram_usage(ROA);
   BOOST_REQUIRE_LT(quota(ROA), 0); // created without a system contract: unlimited until activation

   activate("75496.0000 SYS", bytes_per_unit);

   const int64_t roa_ram   = quota(ROA);
   const int64_t sysio_ram = quota(config::system_account_name);
   const int64_t acct_ram  = quota("sysio.acct"_n);

   // Per-slot allocation and sysio's share, by tier: {count, allocation, share}. Only tier 1 contributes.
   constexpr std::array<std::array<int64_t, 3>, 3> tiers{{
      {21,   30'198'400, 3'019'840},
      {84,    1'132'440,         0},
      {1000,     22'649,         0},
   }};
   int64_t carve = 0, budgets = 0;
   for (const auto& [count, alloc, share] : tiers) {
      carve   += count * share;
      budgets += count * (alloc - share);
   }

   const int64_t leftover = total_units - carve - budgets;
   BOOST_TEST_MESSAGE("sysio.roa quota " << roa_ram << ", sysio pool " << sysio_ram);

   BOOST_TEST(roa_ram == roa_usage);
   BOOST_TEST(roa_ram == control->get_resource_limits_manager().get_account_ram_usage(ROA));
   BOOST_TEST(acct_ram == (int64_t)newaccount_ram);
   BOOST_TEST(sysio_ram == (leftover + carve) * bytes_per_unit - roa_ram - acct_ram); // ~6.9 GB
   BOOST_TEST(sysio_ram == former_sysio_pool + former_roa_pool - roa_ram);
   BOOST_TEST(roa_ram + sysio_ram + acct_ram + budgets * bytes_per_unit == total_units * bytes_per_unit);
} FC_LOG_AND_RETHROW()

// A supply above the bound is rejected before the tier math (total_amount * 15, leftover *
// bytes_per_unit) could overflow int64. Defense in depth -- activateroa is a one-time governance call
// and real supplies are ~1e6x smaller.
BOOST_FIXTURE_TEST_CASE( activateroa_rejects_oversized_supply, roa_unactivated_tester ) try {
   BOOST_REQUIRE_EXCEPTION(
      activate("200000000000.0000 SYS", 104),  // 2e15 units, above the 1e15 bound
      sysio_assert_message_exception,
      sysio_assert_message_is("Total SYS out of range"));
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
