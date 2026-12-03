#include <boost/test/unit_test.hpp>
#include <sysio/testing/tester.hpp>
#include <sysio/chain/abi_serializer.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/chain/kv_table_objects.hpp>
#include <sysio/chain/resource_limits_private.hpp>
#include <sysio/chain/wast_to_wasm.hpp>

#include <fc/crypto/sha256.hpp>
#include <fc/variant_object.hpp>
#include "contracts.hpp"
#include "test_symbol.hpp"

#include <algorithm>
#include <cstring>

using namespace sysio::testing;
using namespace sysio;
using namespace sysio::chain;
using namespace sysio::testing;
using namespace fc;

using mvo = fc::mutable_variant_object;

class sysio_msig_tester : public tester {
public:
   sysio_msig_tester() {
      create_accounts( { "sysio.msig"_n, "alice"_n, "bob"_n, "carol"_n } );
      produce_block();

      set_code( "sysio.msig"_n, contracts::msig_wasm() );
      set_abi( "sysio.msig"_n, contracts::msig_abi().data() );
      set_privileged("sysio.msig"_n);

      produce_blocks();
      const auto* accnt = control->find_account_metadata( "sysio.msig"_n );
      BOOST_REQUIRE( accnt != nullptr );
      abi_def abi;
      BOOST_REQUIRE_EQUAL(abi_serializer::to_abi(accnt->abi, abi), true);
      abi_ser.set_abi(abi, fixture_abi_yield_function());
   }

   void create_currency( name contract, name manager, asset maxsupply ) {
      auto act =  mutable_variant_object()
         ("issuer",       manager )
         ("maximum_supply", maxsupply );

      base_tester::push_action(contract, "create"_n, contract, act );
   }
   void issue( name to, const asset& amount, name manager = config::system_account_name ) {
      base_tester::push_action( "sysio.token"_n, "issue"_n, manager, mutable_variant_object()
                                ("to",      to )
                                ("quantity", amount )
                                ("memo", "")
                                );
   }
   void transfer( name from, name to, const string& amount, name manager = config::system_account_name ) {
      base_tester::push_action( "sysio.token"_n, "transfer"_n, manager, mutable_variant_object()
                                ("from",    from)
                                ("to",      to )
                                ("quantity", asset::from_string(amount) )
                                ("memo", "")
                                );
   }
   asset get_balance( const account_name& act ) {
      //return get_currency_balance( config::system_account_name, symbol(CORE_SYMBOL), act );
      //temporary code. current get_currency_balancy uses table name "accounts"_n from currency.h
      //generic_currency table name is "account"_n.
      share_type result = 0;

      auto key = sysio::chain::make_kv_scoped_key(act, symbol(CORE_SYM).to_symbol_code());
      const auto table_id = sysio::chain::compute_table_id("accounts"_n.to_uint64_t());
      const auto row      = control->kv().find_row("sysio.token"_n, table_id, key.to_string_view());
      if (row) {
         // balance is the first field in the serialization
         fc::datastream<const char *> ds(row->value.data(), row->value.size());
         fc::raw::unpack(ds, result);
      }
      return asset( result, symbol(CORE_SYM) );
   }

   /// `{account, sysio.payer}, {account, active}`: `account` authorizes the action and pays its CPU and NET.
   static vector<permission_level> payer_auths( account_name account ) {
      return { { account, config::sysio_payer_name }, { account, config::active_name } };
   }

   /// `propose` must be paid by its signer; the other msig actions bill the contract.
   static bool requires_payer( const action_name& name ) {
      return name == "propose"_n;
   }

   transaction_trace_ptr push_action( const account_name& signer, const action_name& name, const variant_object& data, bool auth = true ) {
      vector<permission_level> auths;
      if( auth )
         auths = requires_payer( name ) ? payer_auths( signer )
                                        : vector<permission_level>{ { signer, config::active_name } };
      auto trace = base_tester::push_action( "sysio.msig"_n, name, auths, data );
      produce_block();
      BOOST_REQUIRE_EQUAL( true, chain_has_transaction(trace->id) );
      return trace;
   }

   /// CPU and NET usage accumulators of `account`.
   struct resource_usage {
      resource_limits::usage_accumulator cpu;
      resource_limits::usage_accumulator net;
   };

   resource_usage get_resource_usage( account_name account ) const {
      const auto& usage = control->db().get<resource_limits::resource_object, resource_limits::by_owner>( account );
      return { usage.cpu_usage, usage.net_usage };
   }

   /// Pushes `trx` with its CPU measured rather than the tester's fixed bill, and checks that the whole
   /// transaction's CPU and NET went to `payer` while every account in `unbilled` was left untouched.
   /// The pending block is not produced, so the expected usage is the payer's accumulator plus this
   /// transaction at the pending slot.
   transaction_trace_ptr push_and_check_billed_to( signed_transaction& trx, account_name payer,
                                                   const vector<account_name>& unbilled ) {
      const auto payer_before = get_resource_usage( payer );
      vector<resource_usage> unbilled_before;
      for( const auto& account : unbilled )
         unbilled_before.push_back( get_resource_usage( account ) );

      auto trace = base_tester::push_transaction( trx, fc::time_point::maximum(), measured_cpu );

      const auto& cfg = control->db().get<resource_limits::resource_limits_config_object>();
      const auto slot = block_timestamp_type( control->pending_block_time() ).slot;
      auto expected = payer_before;
      expected.cpu.add( trace->total_cpu_usage_us, slot, cfg.account_cpu_usage_average_window );
      expected.net.add( trace->net_usage, slot, cfg.account_net_usage_average_window );
      check_usage_equal( expected, get_resource_usage( payer ) );

      for( size_t i = 0; i < unbilled.size(); ++i )
         check_usage_equal( unbilled_before[i], get_resource_usage( unbilled[i] ) );
      return trace;
   }

   static void check_usage_equal( const resource_usage& expected, const resource_usage& actual ) {
      BOOST_CHECK_EQUAL( expected.cpu.last_ordinal, actual.cpu.last_ordinal );
      BOOST_CHECK_EQUAL( expected.cpu.value_ex,     actual.cpu.value_ex );
      BOOST_CHECK_EQUAL( expected.cpu.consumed,     actual.cpu.consumed );
      BOOST_CHECK_EQUAL( expected.net.last_ordinal, actual.net.last_ordinal );
      BOOST_CHECK_EQUAL( expected.net.value_ex,     actual.net.value_ex );
      BOOST_CHECK_EQUAL( expected.net.consumed,     actual.net.consumed );
   }

   /// `billed_cpu_time_us` of 0 makes the chain measure the transaction's CPU.
   static constexpr uint32_t measured_cpu = 0;

   /// A one-action transaction on `code`, signed with the active key of every non-payer authorizer.
   signed_transaction create_signed_trx( account_name code, action_name act, const vector<permission_level>& auths,
                                         const variant_object& data ) {
      signed_transaction trx;
      trx.actions.emplace_back( get_action( code, act, auths, data ) );
      set_transaction_headers( trx );
      for( const auto& auth : auths ) {
         if( auth.permission != config::sysio_payer_name )
            trx.sign( get_private_key( auth.actor, auth.permission.to_string() ), control->get_chain_id() );
      }
      return trx;
   }

   transaction reqauth( account_name from, const vector<permission_level>& auths, uint32_t delay_sec = 0 );

   void check_traces(transaction_trace_ptr trace, std::vector<std::map<std::string, name>> res);

   abi_serializer abi_ser;
};

transaction sysio_msig_tester::reqauth( account_name from, const vector<permission_level>& auths, uint32_t delay_sec ) {
   fc::variants v;
   for ( auto& level : auths ) {
      v.push_back(fc::mutable_variant_object()
                  ("actor", level.actor)
                  ("permission", level.permission)
      );
   }
   fc::variant pretty_trx = fc::mutable_variant_object()
      ("expiration", "2025-01-01T00:30")
      ("ref_block_num", 2)
      ("ref_block_prefix", 3)
      ("max_net_usage_words", 0)
      ("max_cpu_usage_ms", 0)
      ("delay_sec", delay_sec)
      ("actions", fc::variants({
            fc::mutable_variant_object()
               ("account", name(config::system_account_name))
               ("name", "reqauth")
               ("authorization", v)
               ("data", fc::mutable_variant_object() ("from", from) )
               })
      );
   transaction trx;
   abi_serializer::from_variant(pretty_trx, trx, get_resolver(), fixture_abi_yield_function());
   return trx;
}

void sysio_msig_tester::check_traces(transaction_trace_ptr trace, std::vector<std::map<std::string, name>> res) {

   BOOST_REQUIRE( bool(trace) );
   BOOST_REQUIRE( !!trace->receipt );
   BOOST_REQUIRE_EQUAL( res.size(), trace->action_traces.size() );

   for (size_t i = 0; i < res.size(); i++) {
      auto cur_action = trace->action_traces.at(i);
      BOOST_REQUIRE_EQUAL( res[i]["receiver"], cur_action.receiver );
      BOOST_REQUIRE_EQUAL( res[i]["act_name"], cur_action.act.name );
   }
}

BOOST_AUTO_TEST_SUITE(sysio_msig_tests)

BOOST_FIXTURE_TEST_CASE( propose_approve_execute, sysio_msig_tester ) try {
   auto trx = reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}} );

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested", vector<permission_level>{{ "alice"_n, config::active_name }})
   );

   //fail to execute before approval
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("executer",      "alice")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction authorization failed")
   );

   //approve and execute
   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );

   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, mvo()
                                             ("proposer",      "alice")
                                             ("proposal_name", "first")
                                             ("executer",      "alice")
   );

   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                        } );
} FC_LOG_AND_RETHROW()

// `propose` bills the proposer: it fails without `{proposer, sysio.payer}`, and when another account is the payer.
BOOST_FIXTURE_TEST_CASE( propose_requires_payer_auth, sysio_msig_tester ) try {
   auto trx = reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}} );
   const auto propose_data = mvo()
      ("proposer",      "alice")
      ("proposal_name", "first")
      ("trx",           trx)
      ("requested",     vector<permission_level>{{ "alice"_n, config::active_name }});

   BOOST_REQUIRE_EXCEPTION( base_tester::push_action( "sysio.msig"_n, "propose"_n, "alice"_n, propose_data ),
                            missing_auth_exception,
                            fc_exception_message_is("missing authority of alice/sysio.payer") );

   vector<permission_level> bob_pays = payer_auths( "bob"_n );
   bob_pays.push_back( { "alice"_n, config::active_name } );
   BOOST_REQUIRE_EXCEPTION( base_tester::push_action( "sysio.msig"_n, "propose"_n, bob_pays, propose_data ),
                            missing_auth_exception,
                            fc_exception_message_is("missing authority of alice/sysio.payer") );

   base_tester::push_action( "sysio.msig"_n, "propose"_n, payer_auths( "alice"_n ), propose_data );
} FC_LOG_AND_RETHROW()

// The proposer pays the CPU and NET of `propose`; msig and the proposal's requested approver are not billed.
BOOST_FIXTURE_TEST_CASE( propose_billed_to_proposer, sysio_msig_tester ) try {
   auto proposed = reqauth( "carol"_n, {permission_level{"carol"_n, config::active_name}} );
   auto propose_trx = create_signed_trx( "sysio.msig"_n, "propose"_n, payer_auths( "alice"_n ), mvo()
                                            ("proposer",      "alice")
                                            ("proposal_name", "first")
                                            ("trx",           proposed)
                                            ("requested", vector<permission_level>{{ "carol"_n, config::active_name }}) );
   push_and_check_billed_to( propose_trx, "alice"_n, { "sysio.msig"_n, "carol"_n } );
} FC_LOG_AND_RETHROW()


// propose's data must end with the proposed transaction
BOOST_FIXTURE_TEST_CASE( propose_rejects_bytes_after_transaction, sysio_msig_tester ) try {
   const auto trx = reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}} );
   const auto data = abi_ser.variant_to_binary( "propose", mvo()
      ("proposer",      "alice")
      ("proposal_name", "first")
      ("requested",     vector<permission_level>{{ "alice"_n, config::active_name }})
      ("trx",           trx), fixture_abi_yield_function() );
   const auto push_raw = [&]( bytes action_data ) {
      signed_transaction propose_trx;
      propose_trx.actions.emplace_back( payer_auths( "alice"_n ), "sysio.msig"_n, "propose"_n, std::move(action_data) );
      set_transaction_headers( propose_trx );
      propose_trx.sign( get_private_key( "alice"_n, "active" ), control->get_chain_id() );
      return push_transaction( propose_trx );
   };

   auto with_tail = data;
   with_tail.push_back( 0 );
   BOOST_REQUIRE_EXCEPTION( push_raw( with_tail ), sysio_assert_message_exception,
                            sysio_assert_message_is( "action data has bytes left after the arguments" ) );

   push_raw( data );
   produce_block();
   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );
} FC_LOG_AND_RETHROW()

// propose refuses a transaction that carries transaction extensions; the same transaction without them is accepted
BOOST_FIXTURE_TEST_CASE( propose_rejects_transaction_extensions, sysio_msig_tester ) try {
   constexpr uint16_t extension_id = 0;
   auto trx = reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}} );
   auto with_extension = trx;
   with_extension.transaction_extensions.emplace_back( extension_id, bytes{} );

   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "propose"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("trx",           with_extension)
                                          ("requested", vector<permission_level>{{ "alice"_n, config::active_name }})
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is( "not allowed to `propose` a transaction with transaction extensions" )
   );

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested", vector<permission_level>{{ "alice"_n, config::active_name }})
   );
} FC_LOG_AND_RETHROW()

// A proposal carrying a non-zero `delay_sec` executes once its delay has elapsed, and not
// before. Nothing else in this suite proposes with a delay, so without this case the whole
// delayed-execution path is unexercised.
//
// This is the end-to-end behaviour a delayed proposal is supposed to have; it holds on the
// unmodified contract too, which is what shows the delayed path was never broken.
BOOST_FIXTURE_TEST_CASE( propose_approve_execute_with_delay, sysio_msig_tester ) try {
   const uint32_t delay_sec = 60;
   auto trx = reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}}, delay_sec );

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "delayed")
                  ("trx",           trx)
                  ("requested", vector<permission_level>{{ "alice"_n, config::active_name }})
   );

   // Crossing the approval threshold starts the clock; it does not make the proposal
   // executable, which is the whole point of the delay.
   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "delayed")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );

   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "delayed")
                                          ("executer",      "alice")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("too early to execute")
   );

   produce_block( fc::seconds( delay_sec ) );

   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, mvo()
                                             ("proposer",      "alice")
                                             ("proposal_name", "delayed")
                                             ("executer",      "alice")
   );

   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                        } );
} FC_LOG_AND_RETHROW()


// Shared setup for the delayed-proposal cases below: an account whose active permission is
// satisfied by any two of alice, bob and carol. A threshold above one is what lets a THIRD
// approver restore authorization after one approval is invalidated, with no `unapprove` in
// between -- the sequence the deadline handling has to get right.
static void setup_two_of_three( sysio_msig_tester& t, name account ) {
   t.create_accounts( { account } );
   t.set_authority(
      account,
      config::active_name,
      authority( 2,
                 vector<key_weight>{},
                 vector<permission_level_weight>{ {{"alice"_n, config::active_name}, 1},
                                                  {{"bob"_n,   config::active_name}, 1},
                                                  {{"carol"_n, config::active_name}, 1} }
      ),
      config::owner_name,
      {{account, config::owner_name}},
      {t.get_private_key( account, "owner" )}
   );
}

// An approval landing on an ALREADY-authorized proposal must not move the deadline. If it
// did, any requested approver could push a delayed proposal back indefinitely simply by
// approving it, which is a liveness attack dressed up as participation.
BOOST_FIXTURE_TEST_CASE( delayed_extra_approval_does_not_restart_the_delay, sysio_msig_tester ) try {
   const uint32_t delay_sec = 120;
   setup_two_of_three( *this, "threshold"_n );

   auto trx = reqauth( "threshold"_n, {permission_level{"threshold"_n, config::active_name}}, delay_sec );
   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "delayed")
                  ("trx",           trx)
                  ("requested", vector<permission_level>{ {"alice"_n, config::active_name},
                                                          {"bob"_n,   config::active_name},
                                                          {"carol"_n, config::active_name} })
   );

   push_action( "alice"_n, "approve"_n, mvo()("proposer","alice")("proposal_name","delayed")
                  ("level", permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id()) );
   // Second approval crosses the threshold and starts the clock.
   push_action( "bob"_n, "approve"_n, mvo()("proposer","alice")("proposal_name","delayed")
                  ("level", permission_level{ "bob"_n, config::active_name })
                  ("proposal_hash", trx.id()) );

   // Halfway through the delay a third approver piles on. A restarted clock would push the
   // deadline out past the exec below.
   produce_block( fc::seconds( delay_sec / 2 ) );
   push_action( "carol"_n, "approve"_n, mvo()("proposer","alice")("proposal_name","delayed")
                  ("level", permission_level{ "carol"_n, config::active_name })
                  ("proposal_hash", trx.id()) );

   produce_block( fc::seconds( delay_sec / 2 + 1 ) );
   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, mvo()
                                             ("proposer","alice")("proposal_name","delayed")("executer","alice") );
   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                        } );
} FC_LOG_AND_RETHROW()

// Regaining the approval threshold after an invalidation must serve the delay again, rather
// than executing on the deadline the earlier, now-void approval set had earned.
//
// `invalidate` is O(1) and never visits proposals, so nothing clears the stored deadline
// when it voids an approver's approvals. Restoring authorization through a third approver
// takes no `unapprove`, so the deadline is only recomputed if `approve` notices that this
// approval is the one that carried the proposal from unauthorized back to authorized.
BOOST_FIXTURE_TEST_CASE( delayed_reapproval_after_invalidate_restarts_the_delay, sysio_msig_tester ) try {
   const uint32_t delay_sec = 120;
   setup_two_of_three( *this, "threshold"_n );

   auto trx = reqauth( "threshold"_n, {permission_level{"threshold"_n, config::active_name}}, delay_sec );
   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "delayed")
                  ("trx",           trx)
                  ("requested", vector<permission_level>{ {"alice"_n, config::active_name},
                                                          {"bob"_n,   config::active_name},
                                                          {"carol"_n, config::active_name} })
   );

   push_action( "alice"_n, "approve"_n, mvo()("proposer","alice")("proposal_name","delayed")
                  ("level", permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id()) );
   push_action( "bob"_n, "approve"_n, mvo()("proposer","alice")("proposal_name","delayed")
                  ("level", permission_level{ "bob"_n, config::active_name })
                  ("proposal_hash", trx.id()) );

   // alice voids her own approval; the proposal drops to one valid approval of the two it
   // needs. Her approval row survives, so she never touches `unapprove`.
   push_action( "alice"_n, "invalidate"_n, mvo()("account", "alice") );

   // Past the ORIGINAL deadline, and still not executable -- the proposal is not authorized.
   produce_block( fc::seconds( delay_sec + 1 ) );
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer","alice")("proposal_name","delayed")("executer","alice") ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction authorization failed")
   );

   // carol restores the threshold. The stale deadline has already elapsed, so if it were
   // reused the proposal would execute here with no delay served at all.
   push_action( "carol"_n, "approve"_n, mvo()("proposer","alice")("proposal_name","delayed")
                  ("level", permission_level{ "carol"_n, config::active_name })
                  ("proposal_hash", trx.id()) );
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer","alice")("proposal_name","delayed")("executer","alice") ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("too early to execute")
   );

   // The fresh delay runs from carol's approval.
   produce_block( fc::seconds( delay_sec + 1 ) );
   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, mvo()
                                             ("proposer","alice")("proposal_name","delayed")("executer","alice") );
   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                        } );
} FC_LOG_AND_RETHROW()


BOOST_FIXTURE_TEST_CASE( propose_approve_unapprove, sysio_msig_tester ) try {
   auto trx = reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}} );

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested", vector<permission_level>{{ "alice"_n, config::active_name }})
   );

   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );

   push_action( "alice"_n, "unapprove"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "alice"_n, config::active_name })
   );

   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("executer",      "alice")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction authorization failed")
   );

} FC_LOG_AND_RETHROW()


BOOST_FIXTURE_TEST_CASE( propose_approve_by_two, sysio_msig_tester ) try {
   auto trx = reqauth( "alice"_n, vector<permission_level>{ { "alice"_n, config::active_name }, { "bob"_n, config::active_name } } );
   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested", vector<permission_level>{ { "alice"_n, config::active_name }, { "bob"_n, config::active_name } })
   );

   //approve by alice
   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );

   //fail because approval by bob is missing

   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("executer",      "alice")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction authorization failed")
   );

   //approve by bob and execute
   push_action( "bob"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "bob"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );

   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, mvo()
                                            ("proposer",      "alice")
                                            ("proposal_name", "first")
                                            ("executer",      "alice")
   );

   check_traces( trace, {
                     {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                     {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                     } );
} FC_LOG_AND_RETHROW()


BOOST_FIXTURE_TEST_CASE( propose_with_wrong_requested_auth, sysio_msig_tester ) try {
   auto trx = reqauth( "alice"_n, vector<permission_level>{ { "alice"_n, config::active_name },  { "bob"_n, config::active_name } } );
   //try with not enough requested auth
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "propose"_n, mvo()
                                             ("proposer",      "alice")
                                             ("proposal_name", "third")
                                             ("trx",           trx)
                                             ("requested", vector<permission_level>{ { "alice"_n, config::active_name } } )
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction authorization failed")
   );

} FC_LOG_AND_RETHROW()


// `propose` rejects a `requested` list that names a permission level twice, whether or not the repeats are adjacent.
BOOST_FIXTURE_TEST_CASE( propose_rejects_repeated_requested_level, sysio_msig_tester ) try {
   const permission_level alice_active{ "alice"_n, config::active_name };
   const permission_level bob_active{ "bob"_n, config::active_name };
   auto trx = reqauth( "alice"_n, { alice_active } );

   for( const auto& requested : { vector<permission_level>{ alice_active, alice_active },
                                  vector<permission_level>{ alice_active, bob_active, alice_active } } ) {
      BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "propose"_n, mvo()
                                                ("proposer",      "alice")
                                                ("proposal_name", "first")
                                                ("trx",           trx)
                                                ("requested",     requested)
                               ),
                               sysio_assert_message_exception,
                               sysio_assert_message_is("requested approvals must not repeat a permission level")
      );
   }

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested",     vector<permission_level>{ alice_active, bob_active })
   );
} FC_LOG_AND_RETHROW()


// The duplicate check sorts its own copy: `propose` stores `requested` in the order it was given.
BOOST_FIXTURE_TEST_CASE( propose_keeps_requested_order, sysio_msig_tester ) try {
   const vector<permission_level> requested = { { "carol"_n, config::active_name },
                                                { "alice"_n, config::active_name },
                                                { "bob"_n,   config::active_name } };
   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           reqauth( "alice"_n, { { "alice"_n, config::active_name } } ))
                  ("requested",     requested)
   );

   const auto key = make_kv_scoped_key( "alice"_n, "first"_n.to_uint64_t() );
   const auto row = control->kv().find_row( "sysio.msig"_n, compute_table_id( "approvals2"_n.to_uint64_t() ),
                                            key.to_string_view() );
   BOOST_REQUIRE( row );
   const auto info = abi_ser.binary_to_variant( "approvals_info", bytes( row->value.data(), row->value.data() + row->value.size() ),
                                                fixture_abi_yield_function() );
   vector<permission_level> stored;
   for( const auto& approval : info["requested_approvals"].get_array() )
      stored.push_back( approval["level"].as<permission_level>() );
   BOOST_REQUIRE( stored == requested );
} FC_LOG_AND_RETHROW()


// Two permissions of one actor are distinct levels: both may be requested, and each is approved on its own.
BOOST_FIXTURE_TEST_CASE( propose_accepts_distinct_permissions_of_one_actor, sysio_msig_tester ) try {
   const permission_level alice_active{ "alice"_n, config::active_name };
   const permission_level alice_owner{ "alice"_n, config::owner_name };
   auto trx = reqauth( "alice"_n, { alice_owner } );

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested",     vector<permission_level>{ alice_active, alice_owner })
   );

   const auto exec = mvo()
      ("proposer",      "alice")
      ("proposal_name", "first")
      ("executer",      "alice");

   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         alice_active)
                  ("proposal_hash", trx.id())
   );
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, exec ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction authorization failed")
   );

   base_tester::push_action( "sysio.msig"_n, "approve"_n, vector<permission_level>{ alice_owner }, mvo()
                                ("proposer",      "alice")
                                ("proposal_name", "first")
                                ("level",         alice_owner)
                                ("proposal_hash", trx.id())
   );
   produce_block();

   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, exec );

   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                        } );
} FC_LOG_AND_RETHROW()


// A level approves at most once, so a single `unapprove` withdraws its consent and `exec` no longer authorizes.
BOOST_FIXTURE_TEST_CASE( single_unapprove_withdraws_the_only_approval, sysio_msig_tester ) try {
   const permission_level alice_active{ "alice"_n, config::active_name };
   auto trx = reqauth( "alice"_n, { alice_active } );

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested",     vector<permission_level>{ alice_active })
   );

   const auto withdrawal = mvo()
      ("proposer",      "alice")
      ("proposal_name", "first")
      ("level",         alice_active);
   const auto approval = mvo( withdrawal )
      ("proposal_hash", trx.id());

   push_action( "alice"_n, "approve"_n, approval );
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "approve"_n, approval ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("approval is not on the list of requested approvals")
   );

   push_action( "alice"_n, "unapprove"_n, withdrawal );
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "unapprove"_n, withdrawal ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("no approval previously granted")
   );

   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("executer",      "alice")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction authorization failed")
   );
} FC_LOG_AND_RETHROW()


BOOST_FIXTURE_TEST_CASE( big_transaction, sysio_msig_tester ) try {
   //change `default_max_inline_action_size` to 512 KB
   sysio::chain::chain_config params = control->get_global_properties().configuration;
   params.max_inline_action_size = 512 * 1024;
   base_tester::push_action( config::system_account_name, "setparams"_n, config::system_account_name, mutable_variant_object()
                              ("params", params) );

   produce_blocks();

   vector<permission_level> perm = { { "alice"_n, config::active_name }, { "bob"_n, config::active_name } };
   auto wasm = contracts::system_wasm();

   fc::variant pretty_trx = fc::mutable_variant_object()
      ("expiration", "2025-01-01T00:30")
      ("ref_block_num", 2)
      ("ref_block_prefix", 3)
      ("max_net_usage_words", 0)
      ("max_cpu_usage_ms", 0)
      ("delay_sec", 0)
      ("actions", fc::variants({
            fc::mutable_variant_object()
               ("account", name(config::system_account_name))
               ("name", "setcode")
               ("authorization", perm)
               ("data", fc::mutable_variant_object()
                ("account", "alice")
                ("vmtype", 0)
                ("vmversion", 0)
                ("code", bytes( wasm.begin(), wasm.end() ))
               )
               })
      );

   transaction trx;
   abi_serializer::from_variant(pretty_trx, trx, get_resolver(), fixture_abi_yield_function());

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested", perm)
   );

   //approve by alice
   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );
   //approve by bob and execute
   push_action( "bob"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "bob"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );

   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, mvo()
                                            ("proposer",      "alice")
                                            ("proposal_name", "first")
                                            ("executer",      "alice")
   );

   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "setcode"_n}}
                        } );
} FC_LOG_AND_RETHROW()



namespace {

/// Deterministic K1 public key from raw bytes. The authority walk only orders and compares keys, so no curve point
/// is needed.
public_key_type make_raw_test_key( uint64_t seed ) {
   const fc::sha256 digest = fc::sha256::hash( seed );
   fc::ecc::public_key_data data{};
   data[0] = 0x02; // compressed-point prefix
   std::memcpy( data.data() + 1, digest.data(), sizeof(digest) );
   return public_key_type( public_key_type::storage_type( fc::ecc::public_key_shim( data ) ) );
}

} // namespace

// `exec` rechecks the proposal against its declared authority. That authority fills an updateauth transaction with
// keys whose weights ascend in declaration order, and the requested approver carries the lowest weight, so every
// entry is visited; exec still runs within the transaction CPU limit.
BOOST_FIXTURE_TEST_CASE( exec_with_large_declared_authority, sysio_msig_tester ) try {
   const permission_level approver{ "bob"_n, config::active_name };

   constexpr size_t header_margin  = 4096;
   const size_t     key_entry_size = fc::raw::pack_size( key_weight{ make_raw_test_key( 0 ), 1 } );
   const uint32_t   max_trx_net    = control->get_global_properties().configuration.max_transaction_net_usage;
   const size_t     key_count      = ( max_trx_net - header_margin ) / key_entry_size;

   authority large( 1, {}, { { approver, 1 } } );
   large.keys.reserve( key_count );
   for( size_t i = 0; i < key_count; ++i )
      large.keys.push_back( { make_raw_test_key( i ), 0 } );
   std::sort( large.keys.begin(), large.keys.end() );
   for( size_t i = 0; i < key_count; ++i )
      large.keys[i].weight = static_cast<weight_type>( i + 2 );
   BOOST_REQUIRE( sysio::chain::validate( large ) );
   set_authority( "alice"_n, config::active_name, std::move( large ) );
   produce_block();

   const transaction proposed = reqauth( "alice"_n, { permission_level{ "alice"_n, config::active_name } } );
   push_action( "carol"_n, "propose"_n, mvo()
                  ("proposer",      "carol")
                  ("proposal_name", "large")
                  ("trx",           proposed)
                  ("requested",     vector<permission_level>{ approver })
   );
   push_action( "bob"_n, "approve"_n, mvo()
                  ("proposer",      "carol")
                  ("proposal_name", "large")
                  ("level",         approver)
                  ("proposal_hash", proposed.id())
   );

   signed_transaction exec_trx = create_signed_trx( "sysio.msig"_n, "exec"_n, { { "carol"_n, config::active_name } },
                                                    mvo()
                                                       ("proposer",      "carol")
                                                       ("proposal_name", "large")
                                                       ("executer",      "carol") );
   const transaction_trace_ptr trace =
      base_tester::push_transaction( exec_trx, fc::time_point::maximum(), measured_cpu );
   produce_block();
   BOOST_REQUIRE( chain_has_transaction( trace->id ) );
   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                        } );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( update_system_contract_all_approve, sysio_msig_tester ) try {

   // required to set up the link between (sysio active) and (sysio.prods active)
   //
   //                  sysio active
   //                       |
   //             sysio.prods active (2/3 threshold)
   //             /         |        \             <--- implicitly updated in onblock action
   // alice active     bob active   carol active

   set_authority(
      config::system_account_name,
      config::active_name,
      authority( 1,
                 vector<key_weight>{{get_private_key(config::system_account_name, "active").get_public_key(), 1}},
                 vector<permission_level_weight>{{{"sysio.prods"_n, config::active_name}, 1}}
      ),
      config::owner_name,
      {{config::system_account_name, config::active_name}},
      {get_private_key(config::system_account_name, "active")}
   );

   set_producers( {"alice"_n,"bob"_n,"carol"_n} );
   produce_blocks(50);

   create_accounts( { "sysio.token"_n } );
   set_code( "sysio.token"_n, contracts::token_wasm() );
   set_abi( "sysio.token"_n, contracts::token_abi().data() );
   set_privileged("sysio.token"_n);

   create_currency( "sysio.token"_n, config::system_account_name, core_sym::from_string("10000000000.0000") );
   issue(config::system_account_name, core_sym::from_string("1000000000.0000"));
   BOOST_REQUIRE_EQUAL( core_sym::from_string("1000000000.0000"),
                        get_balance(config::system_account_name) + get_balance("sysio.ramfee"_n) + get_balance("sysio.stake"_n) + get_balance("sysio.ram"_n) );

   set_code( config::system_account_name, contracts::system_wasm() );
   set_abi( config::system_account_name, contracts::system_abi().data() );
   base_tester::push_action( config::system_account_name, "init"_n,
                             config::system_account_name,  mutable_variant_object()
                              ("version", 0)
                              ("core", CORE_SYM_STR)
   );
   produce_blocks();
   create_account( "alice1111111"_n, "sysio"_n );
   create_account( "bob111111111"_n, "sysio"_n );
   create_account( "carol1111111"_n, "sysio"_n );

   BOOST_REQUIRE_EQUAL( core_sym::from_string("1000000000.0000"),
                        get_balance(config::system_account_name) + get_balance("sysio.ramfee"_n) + get_balance("sysio.stake"_n) + get_balance("sysio.ram"_n) );

   vector<permission_level> perm = { { "alice"_n, config::active_name }, { "bob"_n, config::active_name },
      {"carol"_n, config::active_name} };

   vector<permission_level> action_perm = {{"sysio"_n, config::active_name}};

   auto wasm = contracts::util::reject_all_wasm();

   fc::variant pretty_trx = fc::mutable_variant_object()
      ("expiration", "2025-01-01T00:30")
      ("ref_block_num", 2)
      ("ref_block_prefix", 3)
      ("max_net_usage_words", 0)
      ("max_cpu_usage_ms", 0)
      ("delay_sec", 0)
      ("actions", fc::variants({
            fc::mutable_variant_object()
               ("account", name(config::system_account_name))
               ("name", "setcode")
               ("authorization", action_perm)
               ("data", fc::mutable_variant_object()
                ("account", name(config::system_account_name))
                ("vmtype", 0)
                ("vmversion", 0)
                ("code", bytes( wasm.begin(), wasm.end() ))
               )
               })
      );

   transaction trx;
   abi_serializer::from_variant(pretty_trx, trx, get_resolver(), fixture_abi_yield_function());

   // propose action
   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested", perm)
   );

   //approve by alice
   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );
   //approve by bob
   push_action( "bob"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "bob"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );
   //approve by carol
   push_action( "carol"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "carol"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );

   // execute by alice to replace the sysio system contract
   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, mvo()
                                             ("proposer",      "alice")
                                             ("proposal_name", "first")
                                             ("executer",      "alice")
   );

   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "setcode"_n}}
                        } );

   // can't create account because system contract was replaced by the reject_all contract
   BOOST_REQUIRE_EXCEPTION( create_account( "alice1111112"_n, "sysio"_n ),
                            sysio_assert_message_exception, sysio_assert_message_is("rejecting all actions")

   );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( update_system_contract_major_approve, sysio_msig_tester ) try {

   // set up the link between (sysio active) and (sysio.prods active)
   set_authority(
      config::system_account_name,
      config::active_name,
      authority( 1,
                 vector<key_weight>{{get_private_key(config::system_account_name, "active").get_public_key(), 1}},
                 vector<permission_level_weight>{{{"sysio.prods"_n, config::active_name}, 1}}
      ),
      config::owner_name,
      {{config::system_account_name, config::active_name}},
      {get_private_key(config::system_account_name, "active")}
   );

   create_accounts( { "apple"_n } );
   set_producers( {"alice"_n,"bob"_n,"carol"_n, "apple"_n} );
   produce_blocks(50);

   create_accounts( { "sysio.token"_n } );
   set_code( "sysio.token"_n, contracts::token_wasm() );
   set_abi( "sysio.token"_n, contracts::token_abi().data() );
   set_privileged("sysio.token"_n);

   create_currency( "sysio.token"_n, config::system_account_name, core_sym::from_string("10000000000.0000") );
   issue(config::system_account_name, core_sym::from_string("1000000000.0000"));
   BOOST_REQUIRE_EQUAL( core_sym::from_string("1000000000.0000"), get_balance( config::system_account_name ) );

   set_code( config::system_account_name, contracts::system_wasm() );
   set_abi( config::system_account_name, contracts::system_abi().data() );
   base_tester::push_action( config::system_account_name, "init"_n,
                             config::system_account_name,  mutable_variant_object()
                                 ("version", 0)
                                 ("core", CORE_SYM_STR)
   );
   produce_blocks();

   create_account( "alice1111111"_n, "sysio"_n );
   create_account( "bob111111111"_n, "sysio"_n );
   create_account( "carol1111111"_n, "sysio"_n );

   BOOST_REQUIRE_EQUAL( core_sym::from_string("1000000000.0000"),
                        get_balance(config::system_account_name) + get_balance("sysio.ramfee"_n) + get_balance("sysio.stake"_n) + get_balance("sysio.ram"_n) );

   vector<permission_level> perm = { { "alice"_n, config::active_name }, { "bob"_n, config::active_name },
      {"carol"_n, config::active_name}, {"apple"_n, config::active_name}};

   vector<permission_level> action_perm = {{"sysio"_n, config::active_name}};

   auto wasm = contracts::util::reject_all_wasm();

   fc::variant pretty_trx = fc::mutable_variant_object()
      ("expiration", "2025-01-01T00:30")
      ("ref_block_num", 2)
      ("ref_block_prefix", 3)
      ("max_net_usage_words", 0)
      ("max_cpu_usage_ms", 0)
      ("delay_sec", 0)
      ("actions", fc::variants({
            fc::mutable_variant_object()
               ("account", name(config::system_account_name))
               ("name", "setcode")
               ("authorization", action_perm)
               ("data", fc::mutable_variant_object()
                ("account", name(config::system_account_name))
                ("vmtype", 0)
                ("vmversion", 0)
                ("code", bytes( wasm.begin(), wasm.end() ))
               )
               })
      );

   transaction trx;
   abi_serializer::from_variant(pretty_trx, trx, get_resolver(), fixture_abi_yield_function());

   // propose action
   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested", perm)
   );

   //approve by alice
   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );
   //approve by bob
   push_action( "bob"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "bob"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );

   // not enough approvers
   BOOST_REQUIRE_EXCEPTION(
      push_action( "alice"_n, "exec"_n, mvo()
                     ("proposer",      "alice")
                     ("proposal_name", "first")
                     ("executer",      "alice")
      ),
      sysio_assert_message_exception, sysio_assert_message_is("transaction authorization failed")
   );

   //approve by apple
   push_action( "apple"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "apple"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );
   // execute by another producer different from proposer
   transaction_trace_ptr trace = push_action( "apple"_n, "exec"_n, mvo()
                                             ("proposer",      "alice")
                                             ("proposal_name", "first")
                                             ("executer",      "apple")
   );

   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "setcode"_n}}
                        } );

   // can't create account because system contract was replaced by the reject_all contract
   BOOST_REQUIRE_EXCEPTION( create_account( "alice1111112"_n, "sysio"_n ),
                            sysio_assert_message_exception, sysio_assert_message_is("rejecting all actions")

   );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( propose_approve_invalidate, sysio_msig_tester ) try {
   auto trx = reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}} );

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested", vector<permission_level>{{ "alice"_n, config::active_name }})
   );

   //fail to execute before approval
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("executer",      "alice")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction authorization failed")
   );

   //approve
   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );

   //invalidate
   push_action( "alice"_n, "invalidate"_n, mvo()
                  ("account",      "alice")
   );

   //fail to execute after invalidation
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("executer",      "alice")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction authorization failed")
   );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( propose_invalidate_approve, sysio_msig_tester ) try {
   auto trx = reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}} );

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested", vector<permission_level>{{ "alice"_n, config::active_name }})
   );

   //fail to execute before approval
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("executer",      "alice")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction authorization failed")
   );

   //invalidate
   push_action( "alice"_n, "invalidate"_n, mvo()
                  ("account",      "alice")
   );

   //approve
   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );

   transaction_trace_ptr trace = push_action( "bob"_n, "exec"_n, mvo()
                                            ("proposer",      "alice")
                                            ("proposal_name", "first")
                                            ("executer",      "bob")
   );

   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                        } );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( approve_with_hash, sysio_msig_tester ) try {
   auto trx = reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}} );
   auto trx_hash = fc::sha256::hash( trx );
   auto not_trx_hash = fc::sha256::hash( trx_hash );

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested", vector<permission_level>{{ "alice"_n, config::active_name }})
   );

   //fail to approve with incorrect hash
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "approve"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("level",         permission_level{ "alice"_n, config::active_name })
                                          ("proposal_hash", not_trx_hash)
                            ),
                            sysio::chain::crypto_api_exception,
                            fc_exception_message_is("hash mismatch")
   );

   //approve and execute
   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx_hash)
   );

   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, mvo()
                                            ("proposer",      "alice")
                                            ("proposal_name", "first")
                                            ("executer",      "alice")
   );
   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                        } );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( switch_proposal_and_fail_approve_with_hash, sysio_msig_tester ) try {
   auto trx1 = reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}} );
   auto trx1_hash = fc::sha256::hash( trx1 );

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx1)
                  ("requested", vector<permission_level>{{ "alice"_n, config::active_name }})
   );

   auto trx2 = reqauth( "alice"_n,
                       { permission_level{"alice"_n, config::active_name},
                         permission_level{"alice"_n, config::owner_name}  } );

   push_action( "alice"_n, "cancel"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("canceler",       "alice")
   );

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx2)
                  ("requested", vector<permission_level>{ { "alice"_n, config::active_name },
                                                          { "alice"_n, config::owner_name } })
   );

   //fail to approve with hash meant for old proposal
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "approve"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("level",         permission_level{ "alice"_n, config::active_name })
                                          ("proposal_hash", trx1_hash)
                            ),
                            sysio::chain::crypto_api_exception,
                            fc_exception_message_is("hash mismatch")
   );
} FC_LOG_AND_RETHROW()

// `approve` has no form without a hash: the ABI refuses to pack one, and action data that ends before the hash is
// refused by the contract, recording nothing.
BOOST_FIXTURE_TEST_CASE( approve_without_hash_is_refused, sysio_msig_tester ) try {
   const auto trx = reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}} );
   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested", vector<permission_level>{{ "alice"_n, config::active_name }})
   );

   const permission_level alice_active{ "alice"_n, config::active_name };
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "approve"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("level",         alice_active)
                            ),
                            pack_exception,
                            fc_exception_message_starts_with("Missing field 'proposal_hash'")
   );

   // The same approval with its trailing hash cut off.
   action approve_act = get_action( "sysio.msig"_n, "approve"_n, { alice_active }, mvo()
                                      ("proposer",      "alice")
                                      ("proposal_name", "first")
                                      ("level",         alice_active)
                                      ("proposal_hash", trx.id())
   );
   approve_act.data.resize( approve_act.data.size() - sizeof(checksum256_type) );
   signed_transaction hashless;
   hashless.actions.push_back( approve_act );
   set_transaction_headers( hashless );
   hashless.sign( get_private_key( "alice"_n, "active" ), control->get_chain_id() );
   BOOST_REQUIRE_EXCEPTION( push_transaction( hashless ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("datastream attempted to read past the end")
   );

   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("executer",      "alice")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction authorization failed")
   );
} FC_LOG_AND_RETHROW()

// An approval signed for one set of contents does not transfer to a replacement: the proposer cancels and re-proposes
// the same name before the signed approval reaches the chain, and the approval is then refused. Here the replacement
// drops the delay the approver agreed to.
BOOST_FIXTURE_TEST_CASE( approval_signed_before_replacement_is_refused, sysio_msig_tester ) try {
   const uint32_t agreed_delay_sec = 3600;
   const permission_level bob_active{ "bob"_n, config::active_name };
   const auto original    = reqauth( "bob"_n, { bob_active }, agreed_delay_sec );
   const auto replacement = reqauth( "bob"_n, { bob_active } );
   const auto propose_data = [&]( const transaction& trx ) {
      return mvo()
         ("proposer",      "alice")
         ("proposal_name", "first")
         ("trx",           trx)
         ("requested",     vector<permission_level>{ bob_active });
   };
   const auto approve_data = [&]( const transaction& trx ) {
      return mvo()
         ("proposer",      "alice")
         ("proposal_name", "first")
         ("level",         bob_active)
         ("proposal_hash", trx.id());
   };

   push_action( "alice"_n, "propose"_n, propose_data( original ) );
   signed_transaction signed_approval = create_signed_trx( "sysio.msig"_n, "approve"_n, { bob_active },
                                                           approve_data( original ) );

   push_action( "alice"_n, "cancel"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("canceler",      "alice")
   );
   push_action( "alice"_n, "propose"_n, propose_data( replacement ) );

   BOOST_REQUIRE_EXCEPTION( push_transaction( signed_approval ),
                            crypto_api_exception,
                            fc_exception_message_is("hash mismatch")
   );
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("executer",      "alice")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction authorization failed")
   );

   // Approving the replacement takes an approval that names it.
   push_action( "bob"_n, "approve"_n, approve_data( replacement ) );
   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, mvo()
                                             ("proposer",      "alice")
                                             ("proposal_name", "first")
                                             ("executer",      "alice")
   );
   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                        } );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( sendinline, sysio_msig_tester ) try {
   create_accounts( {"sendinline"_n} );
   set_code( "sendinline"_n, system_contracts::testing::test_contracts::sendinline_wasm() );
   set_abi( "sendinline"_n, system_contracts::testing::test_contracts::sendinline_abi().data() );

   create_accounts( {"wrongcon"_n} );
   set_code( "wrongcon"_n, system_contracts::testing::test_contracts::sendinline_wasm() );
   set_abi( "wrongcon"_n, system_contracts::testing::test_contracts::sendinline_abi().data() );
   produce_blocks();

   action act = get_action( config::system_account_name, "reqauth"_n, {}, mvo()("from", "alice"));

   BOOST_REQUIRE_EXCEPTION( base_tester::push_action( "sendinline"_n, "send"_n, "bob"_n, mvo()
                                                       ("contract", "sysio")
                                                       ("action_name", "reqauth")
                                                       ("auths", std::vector<permission_level>{ {"alice"_n, config::active_name} })
                                                       ("payload", act.data)
                          ),
                          unsatisfied_authorization,
                          fc_exception_message_starts_with("transaction declares authority")
   );

   base_tester::push_action(config::system_account_name, "updateauth"_n, "alice"_n, mvo()
                              ("account", "alice")
                              ("permission", "perm")
                              ("parent", "active")
                              ("auth",  authority{ 1, {}, {permission_level_weight{ {"sendinline"_n, config::active_name}, 1}} })
   );
   produce_blocks();

   base_tester::push_action( config::system_account_name, "linkauth"_n, "alice"_n, mvo()
                              ("account", "alice")
                              ("code", "sysio")
                              ("type", "reqauth")
                              ("requirement", "perm")
   );
   produce_blocks();

   transaction_trace_ptr trace = base_tester::push_action( "sendinline"_n, "send"_n, "bob"_n, mvo()
                                                            ("contract", "sysio")
                                                            ("action_name", "reqauth")
                                                            ("auths", std::vector<permission_level>{ {"alice"_n, "perm"_n} })
                                                            ("payload", act.data)
   );
   check_traces( trace, {
                        {{"receiver", "sendinline"_n}, {"act_name", "send"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                        } );

   produce_blocks();

   transaction trx = reqauth( "alice"_n, {permission_level{"alice"_n, "perm"_n}} );

   action approve_act = get_action("sysio.msig"_n, "approve"_n, {}, mvo()
                                    ("proposer", "bob")
                                    ("proposal_name", "first")
                                    ("level", permission_level{"sendinline"_n, config::active_name})
                                    ("proposal_hash", trx.id())
   );

   base_tester::push_action( "sysio.msig"_n, "propose"_n, payer_auths( "bob"_n ), mvo()
                              ("proposer", "bob")
                              ("proposal_name", "first")
                              ("trx", trx)
                              ("requested", std::vector<permission_level>{{ "sendinline"_n, config::active_name}})
   );
   produce_blocks();

   base_tester::push_action( "sendinline"_n, "send"_n, "bob"_n, mvo()
                              ("contract", "sysio.msig")
                              ("action_name", "approve")
                              ("auths", std::vector<permission_level>{{"sendinline"_n, config::active_name}})
                              ("payload", approve_act.data)
   );
   produce_blocks();

   trace = base_tester::push_action( "sysio.msig"_n, "exec"_n, "bob"_n, mvo()
                                          ("proposer", "bob")
                                          ("proposal_name", "first")
                                          ("executer", "bob")
   );

   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                        } );

} FC_LOG_AND_RETHROW()


// ---------------------------------------------------------------------------
// Chunked-storage tests for sysio.msig
//
// These exercise the path where a proposal's serialized inner transaction
// exceeds the per-row KV value limit (default 256 KiB) and the contract
// internally splits it across rows of the `propchunks` table. The chunk
// threshold inside the contract is `proposal_chunk_size = 200 * 1024`, so
// every test below builds an inner trx larger than that.
//
// Two setcode actions carry a minimal valid WASM with bounded custom-section
// padding. This tests chunking independently of production sysio.system's size:
// two current system WASMs can exceed the outer transaction's NET limit.
// ---------------------------------------------------------------------------

namespace {
   // Build an inner transaction whose serialized form is larger than the contract's
   // chunk threshold. Two setcode actions total approximately 280 KiB, above
   // the KV row limit but below the outer transaction NET limit.
   //
   // `expiration_iso` controls the wrapped trx's expiration; defaults to far-future so
   // the common happy-path tests don't have to reason about block time. Tests that
   // need the proposal to actually expire (e.g. cancel-by-non-proposer) override it
   // with a near-future value computed from `control->head_block_time()`.
   transaction build_chunking_trx(const vector<permission_level>& perm,
                                  sysio_msig_tester& t,
                                  const std::string& expiration_iso = "2025-01-01T00:30")
   {
      constexpr uint32_t PaddingBytes = 140 * 1024;
      constexpr size_t ChunkThreshold = 200 * 1024;
      constexpr size_t FixtureTransactionLimit = 320 * 1024;
      auto wasm = wast_to_wasm(R"((module (func (export "apply") (param i64 i64 i64))))");
      wasm.push_back(0); // WASM custom section.
      const auto section_size = fc::raw::pack(fc::unsigned_int(PaddingBytes + 1));
      wasm.insert(wasm.end(), section_size.begin(), section_size.end());
      wasm.push_back(0); // Empty section name; the remaining bytes are padding.
      wasm.resize(wasm.size() + PaddingBytes, 0);

      auto make_setcode = [&](const char* account_name) {
         return fc::mutable_variant_object()
            ("account", name(config::system_account_name))
            ("name",    "setcode")
            ("authorization", perm)
            ("data", fc::mutable_variant_object()
               ("account",   account_name)
               ("vmtype",    0)
               ("vmversion", 0)
               ("code",      bytes( wasm.begin(), wasm.end() )));
      };

      fc::variant pretty_trx = fc::mutable_variant_object()
         ("expiration", expiration_iso)
         ("ref_block_num", 2)
         ("ref_block_prefix", 3)
         ("max_net_usage_words", 0)
         ("max_cpu_usage_ms", 0)
         ("delay_sec", 0)
         ("actions", fc::variants({ make_setcode("alice"), make_setcode("bob") }));

      transaction trx;
      abi_serializer::from_variant(pretty_trx, trx, t.get_resolver(),
                                   base_tester::fixture_abi_yield_function());
      BOOST_REQUIRE_GT(fc::raw::pack_size(trx), ChunkThreshold);
      BOOST_REQUIRE_LT(fc::raw::pack_size(trx), FixtureTransactionLimit);
      return trx;
   }
}

// End-to-end: propose a >200 KiB inner trx, approve from both signers (after a
// mismatched `proposal_hash` is refused), then exec. This implicitly
// tests three load-bearing paths in one: (1) propose chunks the blob, (2)
// approve verifies the precomputed `trx_hash` for a chunked proposal — there
// is no inline `packed_transaction` to re-hash from, so this is the only path
// where the stored hash is load-bearing, (3) exec reassembles the chunks
// before parsing and dispatching the inline actions.
BOOST_FIXTURE_TEST_CASE( big_transaction_chunked, sysio_msig_tester ) try {
   vector<permission_level> perm = { { "alice"_n, config::active_name },
                                     { "bob"_n,   config::active_name } };
   transaction trx = build_chunking_trx(perm, *this);
   const auto trx_hash     = fc::sha256::hash( trx );
   const auto not_trx_hash = fc::sha256::hash( trx_hash );

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("trx",           trx)
                  ("requested",     perm)
   );

   // Wrong hash must be rejected against the contract's stored `trx_hash` —
   // exercises the chunked-path branch in approve.
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "approve"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "chunkprop")
                                          ("level",         permission_level{ "alice"_n, config::active_name })
                                          ("proposal_hash", not_trx_hash)
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("hash provided does not match stored proposal trx_hash")
   );

   // Correct hash must succeed — proves the precomputed trx_hash is being
   // stored on the proposal row and read back equal to fc::sha256::hash(trx).
   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx_hash)
   );
   push_action( "bob"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("level",         permission_level{ "bob"_n,   config::active_name })
                  ("proposal_hash", trx.id())
   );

   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, mvo()
                                               ("proposer",      "alice")
                                               ("proposal_name", "chunkprop")
                                               ("executer",      "alice")
   );

   // exec must dispatch both setcode actions in order — proves the contract
   // assembled the chunks back into a single buffer before parsing.
   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n},                  {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name},     {"act_name", "setcode"_n}},
                        {{"receiver", config::system_account_name},     {"act_name", "setcode"_n}}
                        } );
} FC_LOG_AND_RETHROW()

// Chunked counterpart of `approval_signed_before_replacement_is_refused`: the approval is checked against the
// `trx_hash` stored by the replacing `propose`.
BOOST_FIXTURE_TEST_CASE( chunked_approval_signed_before_replacement_is_refused, sysio_msig_tester ) try {
   const vector<permission_level> perm = { { "alice"_n, config::active_name },
                                           { "bob"_n,   config::active_name } };
   const permission_level bob_active{ "bob"_n, config::active_name };
   const transaction original    = build_chunking_trx( perm, *this );
   const transaction replacement = build_chunking_trx( perm, *this, "2025-01-01T00:31" );
   const auto propose_data = [&]( const transaction& trx ) {
      return mvo()
         ("proposer",      "alice")
         ("proposal_name", "chunkprop")
         ("trx",           trx)
         ("requested",     perm);
   };

   push_action( "alice"_n, "propose"_n, propose_data( original ) );
   signed_transaction signed_approval = create_signed_trx( "sysio.msig"_n, "approve"_n, { bob_active }, mvo()
                                                              ("proposer",      "alice")
                                                              ("proposal_name", "chunkprop")
                                                              ("level",         bob_active)
                                                              ("proposal_hash", original.id())
   );

   push_action( "alice"_n, "cancel"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("canceler",      "alice")
   );
   push_action( "alice"_n, "propose"_n, propose_data( replacement ) );

   BOOST_REQUIRE_EXCEPTION( push_transaction( signed_approval ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("hash provided does not match stored proposal trx_hash")
   );
} FC_LOG_AND_RETHROW()

// Verifies the read-only `getproposal` action: it must reassemble the chunked
// blob and return a `proposal` struct whose `packed_transaction` byte-equals
// the original serialized inner trx the user passed to `propose`. The trace's
// `action_traces[0].return_value` is the packed `proposal` struct returned by
// the action; we ABI-decode it via the cached msig abi_serializer and pull
// out the `packed_transaction` field for the byte-level equality check.
BOOST_FIXTURE_TEST_CASE( getproposal_read_only_returns_assembled, sysio_msig_tester ) try {
   vector<permission_level> perm = { { "alice"_n, config::active_name },
                                     { "bob"_n,   config::active_name } };
   transaction trx = build_chunking_trx(perm, *this);
   const bytes original_packed = fc::raw::pack(trx);

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("trx",           trx)
                  ("requested",     perm)
   );

   // Build and push a read-only transaction that calls sysio.msig::getproposal.
   action getproposal_act;
   getproposal_act.account = "sysio.msig"_n;
   getproposal_act.name    = "getproposal"_n;
   getproposal_act.authorization = {};
   getproposal_act.data = abi_ser.variant_to_binary(
      "getproposal",
      mvo()("proposer", "alice")("proposal_name", "chunkprop"),
      fixture_abi_yield_function());

   signed_transaction ro_trx;
   ro_trx.actions.push_back(getproposal_act);
   set_transaction_headers(ro_trx);
   auto trace = push_transaction( ro_trx, fc::time_point::maximum(),
                                  DEFAULT_BILLED_CPU_TIME_US, false,
                                  transaction_metadata::trx_type::read_only );

   BOOST_REQUIRE( bool(trace) );
   BOOST_REQUIRE_EQUAL( trace->action_traces.size(), 1u );
   const auto& return_value = trace->action_traces[0].return_value;
   BOOST_REQUIRE( !return_value.empty() );

   // Decode the action_results entry "proposal" and pull out packed_transaction.
   fc::variant decoded = abi_ser.binary_to_variant(
      "proposal", return_value,
      fixture_abi_yield_function());

   const auto& obj = decoded.get_object();
   const auto& packed_var = obj["packed_transaction"];
   const bytes returned_packed = packed_var.as<bytes>();

   // The reassembled blob must byte-equal what we originally passed to propose.
   // BOOST_REQUIRE_EQUAL_COLLECTIONS reports the first mismatching index on
   // failure, which is invaluable for debugging a broken chunk-reassembly path.
   BOOST_REQUIRE_EQUAL_COLLECTIONS( returned_packed.begin(), returned_packed.end(),
                                    original_packed.begin(), original_packed.end() );

   // chunk_count should be > 0 since the proposal exceeded the threshold.
   const uint32_t chunk_count = obj["chunk_count"].as<uint32_t>();
   BOOST_REQUIRE_GT( chunk_count, 0u );

   // total_size should match the original blob length.
   const uint32_t total_size = obj["total_size"].as<uint32_t>();
   BOOST_REQUIRE_EQUAL( total_size, original_packed.size() );
} FC_LOG_AND_RETHROW()

// Sibling of `getproposal_read_only_returns_assembled` for the *inline* path —
// proves the read-only `getproposal` action also works for proposals small
// enough to live in a single `proposal` row (chunk_count == 0). The contract
// branch under test (`getproposal` line ~395 — the "not is_chunked" leg that
// returns `prop` directly without touching `read_proposal_chunks`) had no
// direct coverage in the chunked-only sibling test.
BOOST_FIXTURE_TEST_CASE( getproposal_read_only_inline, sysio_msig_tester ) try {
   // A reqauth-based trx is well under the chunk threshold (200 KiB), so this
   // exercises the inline storage path.
   auto trx = reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}} );
   const bytes original_packed = fc::raw::pack(trx);
   BOOST_REQUIRE_LT( original_packed.size(), 200u * 1024u );  // sanity: must be inline

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "smallprop")
                  ("trx",           trx)
                  ("requested",     vector<permission_level>{{ "alice"_n, config::active_name }})
   );

   action getproposal_act;
   getproposal_act.account = "sysio.msig"_n;
   getproposal_act.name    = "getproposal"_n;
   getproposal_act.authorization = {};
   getproposal_act.data = abi_ser.variant_to_binary(
      "getproposal",
      mvo()("proposer", "alice")("proposal_name", "smallprop"),
      fixture_abi_yield_function());

   signed_transaction ro_trx;
   ro_trx.actions.push_back(getproposal_act);
   set_transaction_headers(ro_trx);
   auto trace = push_transaction( ro_trx, fc::time_point::maximum(),
                                  DEFAULT_BILLED_CPU_TIME_US, false,
                                  transaction_metadata::trx_type::read_only );

   BOOST_REQUIRE( bool(trace) );
   BOOST_REQUIRE_EQUAL( trace->action_traces.size(), 1u );
   const auto& return_value = trace->action_traces[0].return_value;
   BOOST_REQUIRE( !return_value.empty() );

   fc::variant decoded = abi_ser.binary_to_variant(
      "proposal", return_value,
      fixture_abi_yield_function());

   const auto& obj = decoded.get_object();
   const bytes returned_packed = obj["packed_transaction"].as<bytes>();

   // The returned blob must byte-equal what we originally passed to propose.
   BOOST_REQUIRE_EQUAL_COLLECTIONS( returned_packed.begin(), returned_packed.end(),
                                    original_packed.begin(), original_packed.end() );

   // chunk_count must be 0 (or absent) on the inline path.
   const uint32_t chunk_count = obj["chunk_count"].as<uint32_t>();
   BOOST_REQUIRE_EQUAL( chunk_count, 0u );

   // total_size is still populated by propose for inline proposals — verify it.
   const uint32_t total_size = obj["total_size"].as<uint32_t>();
   BOOST_REQUIRE_EQUAL( total_size, original_packed.size() );

   // trx_hash is also populated for inline proposals — verify it round-trips.
   BOOST_REQUIRE( obj.contains("trx_hash") );
} FC_LOG_AND_RETHROW()

// Exercises the chunked-trx-recheck path in `unapprove` (sysio.msig.cpp:297 —
// the `const auto packed = assemble_packed_trx(std::move(prop), ...)` call).
// That branch fires only when the proposal's earliest_exec_time inner optional
// has a value, which happens after the proposal has been fully authorized once
// via approve. For chunked proposals that reassembly path is not exercised
// by the existing `big_transaction_chunked` test, which only walks the
// approve + exec path.
//
// Sequence: propose chunked -> approve1 -> approve2 (sets earliest_exec_time
// via the approve-side recheck) -> unapprove2 (triggers the unapprove-side
// recheck, which reassembles chunks and clears earliest_exec_time because
// the proposal is no longer fully authorized) -> exec (must fail because
// the proposal lost an approval).
BOOST_FIXTURE_TEST_CASE( unapprove_chunked_past_threshold, sysio_msig_tester ) try {
   vector<permission_level> perm = { { "alice"_n, config::active_name },
                                     { "bob"_n,   config::active_name } };
   transaction trx = build_chunking_trx(perm, *this);

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("trx",           trx)
                  ("requested",     perm)
   );

   // First approve: not yet fully authorized; earliest_exec_time inner optional stays empty.
   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );

   // Second approve: the approve-side recheck reassembles the chunked blob and
   // sets earliest_exec_time on the proposal row because the 2-of-2 threshold
   // is now met.
   push_action( "bob"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("level",         permission_level{ "bob"_n,   config::active_name })
                  ("proposal_hash", trx.id())
   );

   // Unapprove by bob: the unapprove-side recheck reassembles the chunked blob
   // (the path under test), observes that authorization is no longer satisfied,
   // and clears the earliest_exec_time inner optional back to empty. If the
   // reassembly were broken, this action would either throw or leave stale
   // state that the follow-up exec would silently accept.
   push_action( "bob"_n, "unapprove"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("level",         permission_level{ "bob"_n,   config::active_name })
   );

   // exec must now reject — bob's approval was removed, so the auth check fails.
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "chunkprop")
                                          ("executer",      "alice")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction authorization failed")
   );

   // Re-approving bob and then exec'ing should succeed — proves the proposal
   // wasn't corrupted by the unapprove path.
   push_action( "bob"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("level",         permission_level{ "bob"_n,   config::active_name })
                  ("proposal_hash", trx.id())
   );
   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, mvo()
                                               ("proposer",      "alice")
                                               ("proposal_name", "chunkprop")
                                               ("executer",      "alice")
   );
   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n},                  {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name},     {"act_name", "setcode"_n}},
                        {{"receiver", config::system_account_name},     {"act_name", "setcode"_n}}
                        } );
} FC_LOG_AND_RETHROW()

// Cancel must erase every `propchunks` row associated with the proposal so
// the proposer is not billed for orphaned RAM and the same proposal_name can
// be reused. We verify by re-proposing under the same name after cancel: this
// would fail with "proposal with the same name exists" if the parent row was
// not removed, and would silently leave dead chunks if the chunk-cleanup were
// missing — exec on the second proposal would then read stale chunk data.
BOOST_FIXTURE_TEST_CASE( cancel_chunked_proposal_cleans_chunks, sysio_msig_tester ) try {
   vector<permission_level> perm = { { "alice"_n, config::active_name },
                                     { "bob"_n,   config::active_name } };
   transaction trx = build_chunking_trx(perm, *this);

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("trx",           trx)
                  ("requested",     perm)
   );

   // Proposer can cancel their own proposal at any time without waiting for expiration.
   push_action( "alice"_n, "cancel"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("canceler",      "alice")
   );

   // Re-propose under the same name. Succeeds only if the parent proposal row
   // and all of its chunk rows were erased by cancel.
   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("trx",           trx)
                  ("requested",     perm)
   );

   // And the new proposal must be exec-able end-to-end with no contamination
   // from the prior chunks. If chunk cleanup left orphans, the chunktable.emplace
   // calls inside the second propose would have asserted "key already exists".
   push_action( "alice"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("level",         permission_level{ "alice"_n, config::active_name })
                  ("proposal_hash", trx.id())
   );
   push_action( "bob"_n, "approve"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("level",         permission_level{ "bob"_n,   config::active_name })
                  ("proposal_hash", trx.id())
   );
   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, mvo()
                                               ("proposer",      "alice")
                                               ("proposal_name", "chunkprop")
                                               ("executer",      "alice")
   );
   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n},                  {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name},     {"act_name", "setcode"_n}},
                        {{"receiver", config::system_account_name},     {"act_name", "setcode"_n}}
                        } );
} FC_LOG_AND_RETHROW()

// Exercises the chunked-proposal expiration-check path in `cancel`:
// sysio.msig.cpp:319 — the `if (canceler != proposer)` branch that calls
// `read_trx_header(prop, ...)` to compare the proposal's expiration against
// the current time. For chunked proposals `read_trx_header` takes its chunk-0
// fast path (sysio.msig.cpp:63-65), which is not exercised by the other
// chunked tests: `big_transaction_chunked` and the unapprove variant only
// cancel via the proposer path, and `cancel_chunked_proposal_cleans_chunks`
// cancels as the proposer so it never enters the expiration check.
//
// Sequence: propose chunked with a near-future expiration -> try to cancel
// as bob (non-proposer) before expiration (must fail with "cannot cancel
// until expiration") -> advance chain past expiration -> cancel as bob
// (must succeed and exercise the chunk-0 read path) -> re-propose under the
// same name (would fail if cancel did not also clean up the chunks).
BOOST_FIXTURE_TEST_CASE( cancel_chunked_by_non_proposer_past_expiration, sysio_msig_tester ) try {
   vector<permission_level> perm = { { "alice"_n, config::active_name },
                                     { "bob"_n,   config::active_name } };

   // Compute a near-future expiration so we can advance the chain past it in
   // a handful of blocks. head_block_time() + 5 seconds gives the propose
   // action plenty of room and lets us expire in ~10 blocks of produce_blocks.
   const fc::time_point_sec near_future_exp(
      control->head().block_time() + fc::seconds(5) );
   transaction trx = build_chunking_trx(perm, *this, near_future_exp.to_iso_string());

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("trx",           trx)
                  ("requested",     perm)
   );

   // Non-proposer cancel attempt before expiration must be rejected. This
   // enters `read_trx_header` on the chunked proposal (chunk-0 fast path)
   // and compares the parsed expiration against `current_time_point()`.
   BOOST_REQUIRE_EXCEPTION( push_action( "bob"_n, "cancel"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "chunkprop")
                                          ("canceler",      "bob")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("cannot cancel until expiration")
   );

   // Advance the chain past the proposal's expiration. 20 * 500ms = 10s > 5s.
   produce_blocks(20);

   // Same cancel now succeeds. Exercises the chunk-0 read_trx_header path AND
   // the chunk cleanup path (the proposal is chunked, so `erase_proposal_chunks`
   // has work to do).
   push_action( "bob"_n, "cancel"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("canceler",      "bob")
   );

   // Re-propose under the same name to prove the chunks were erased: the
   // `propchunks` emplace inside `propose` would assert "key already exists"
   // if any of the prior chunk rows were still in the table.
   const fc::time_point_sec fresh_exp(
      control->head().block_time() + fc::seconds(60) );
   auto fresh_trx = build_chunking_trx(perm, *this, fresh_exp.to_iso_string());
   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "chunkprop")
                  ("trx",           fresh_trx)
                  ("requested",     perm)
   );
} FC_LOG_AND_RETHROW()

namespace {
   /// A whole-second expiration far enough past the pending block to propose and approve before it.
   fc::time_point_sec whole_second_expiration( sysio_msig_tester& t ) {
      return fc::time_point_sec( t.control->pending_block_time() + fc::seconds(10) );
   }

   /// Produces one block so that the next pending block is the one at `block_time`.
   void produce_until_pending_block_at( sysio_msig_tester& t, fc::time_point block_time ) {
      BOOST_REQUIRE( block_time > t.control->pending_block_time() );
      t.produce_block( block_time - t.control->pending_block_time() );
      BOOST_REQUIRE_EQUAL( block_time.time_since_epoch().count(),
                           t.control->pending_block_time().time_since_epoch().count() );
   }

   /// `reqauth` by `from`, expiring at `expiration`, pushed as an ordinary transaction.
   transaction_trace_ptr push_reqauth_expiring_at( sysio_msig_tester& t, account_name from,
                                                   fc::time_point_sec expiration ) {
      signed_transaction trx;
      trx.actions.emplace_back( t.get_action( config::system_account_name, "reqauth"_n,
                                              { { from, config::active_name } }, mvo()("from", from) ) );
      t.set_transaction_headers( trx );
      trx.expiration = expiration;
      trx.sign( t.get_private_key( from, "active" ), t.control->get_chain_id() );
      return t.push_transaction( trx );
   }
}

// `exec` treats a proposal as expired exactly when the chain treats a transaction with the same expiration as
// expired: still valid in the block at the expiration second, expired in the block 500 ms later.
BOOST_FIXTURE_TEST_CASE( exec_expiration_matches_chain_expiration, sysio_msig_tester ) try {
   const vector<permission_level> perm = { { "alice"_n, config::active_name } };
   const fc::time_point_sec expiration = whole_second_expiration( *this );
   transaction trx = reqauth( "alice"_n, perm );
   trx.expiration = expiration;
   const fc::sha256 trx_hash = fc::sha256::hash( trx );

   for( const char* proposal : { "atexpiry", "afterexpiry" } ) {
      push_action( "alice"_n, "propose"_n, mvo()
                     ("proposer",      "alice")
                     ("proposal_name", proposal)
                     ("trx",           trx)
                     ("requested",     perm)
      );
      push_action( "alice"_n, "approve"_n, mvo()
                     ("proposer",      "alice")
                     ("proposal_name", proposal)
                     ("level",         perm[0])
                     ("proposal_hash", trx_hash)
      );
   }

   // The block at the expiration second accepts a transaction with that expiration, and executes the proposal.
   produce_until_pending_block_at( *this, expiration.to_time_point() );
   push_reqauth_expiring_at( *this, "alice"_n, expiration );
   transaction_trace_ptr trace = push_action( "alice"_n, "exec"_n, mvo()
                                             ("proposer",      "alice")
                                             ("proposal_name", "atexpiry")
                                             ("executer",      "alice")
   );
   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                        } );

   // The next block, 500 ms past the expiration, rejects both.
   BOOST_REQUIRE_EQUAL( ( expiration.to_time_point() + fc::milliseconds(config::block_interval_ms) )
                           .time_since_epoch().count(),
                        control->pending_block_time().time_since_epoch().count() );
   BOOST_REQUIRE_THROW( push_reqauth_expiring_at( *this, "bob"_n, expiration ), expired_tx_exception );
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "afterexpiry")
                                          ("executer",      "alice")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction expired")
   );
} FC_LOG_AND_RETHROW()

// `propose` accepts a transaction in the block at its expiration second and rejects it 500 ms later.
BOOST_FIXTURE_TEST_CASE( propose_expiration_matches_chain_expiration, sysio_msig_tester ) try {
   const vector<permission_level> perm = { { "alice"_n, config::active_name } };
   const fc::time_point_sec expiration = whole_second_expiration( *this );
   transaction trx = reqauth( "alice"_n, perm );
   trx.expiration = expiration;

   produce_until_pending_block_at( *this, expiration.to_time_point() );
   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "atexpiry")
                  ("trx",           trx)
                  ("requested",     perm)
   );

   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "propose"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "afterexpiry")
                                          ("trx",           trx)
                                          ("requested",     perm)
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("transaction expired")
   );
} FC_LOG_AND_RETHROW()

// A non-proposer cannot cancel in the block at the expiration second, while the proposal can still execute, and
// can cancel in the block 500 ms later, once it cannot.
BOOST_FIXTURE_TEST_CASE( cancel_by_non_proposer_from_first_expired_block, sysio_msig_tester ) try {
   const vector<permission_level> perm = { { "alice"_n, config::active_name } };
   const fc::time_point_sec expiration = whole_second_expiration( *this );
   transaction trx = reqauth( "alice"_n, perm );
   trx.expiration = expiration;

   push_action( "alice"_n, "propose"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("trx",           trx)
                  ("requested",     perm)
   );

   produce_until_pending_block_at( *this, expiration.to_time_point() );
   BOOST_REQUIRE_EXCEPTION( push_action( "bob"_n, "cancel"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("canceler",      "bob")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("cannot cancel until expiration")
   );

   produce_block();
   push_action( "bob"_n, "cancel"_n, mvo()
                  ("proposer",      "alice")
                  ("proposal_name", "first")
                  ("canceler",      "bob")
   );
   BOOST_REQUIRE_EXCEPTION( push_action( "alice"_n, "exec"_n, mvo()
                                          ("proposer",      "alice")
                                          ("proposal_name", "first")
                                          ("executer",      "alice")
                            ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("proposal not found")
   );
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
