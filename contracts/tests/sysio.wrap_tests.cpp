#include <boost/test/unit_test.hpp>
#include <sysio/testing/tester.hpp>
#include <sysio/chain/abi_serializer.hpp>

#include <fc/variant_object.hpp>

#include "contracts.hpp"

using namespace sysio::testing;
using namespace sysio;
using namespace sysio::chain;
using namespace sysio::testing;
using namespace fc;

using mvo = fc::mutable_variant_object;

class sysio_wrap_tester : public tester {
public:

   sysio_wrap_tester() {
      create_accounts( { "sysio.msig"_n, "prod1"_n, "prod2"_n, "prod3"_n, "prod4"_n, "prod5"_n, "alice"_n, "bob"_n, "carol"_n } );
      produce_block();


      set_code( "sysio.msig"_n, contracts::msig_wasm() );
      set_abi( "sysio.msig"_n, contracts::msig_abi().data() );

      base_tester::push_action(config::system_account_name, "setpriv"_n,
                                 config::system_account_name,  mutable_variant_object()
                                 ("account", "sysio.msig")
                                 ("is_priv", 1)
      );

      produce_blocks();

      signed_transaction trx;
      set_transaction_headers(trx);
      authority auth( 1, {}, {{{config::system_account_name, config::active_name}, 1}} );
      trx.actions.emplace_back( vector<permission_level>{{config::system_account_name, config::active_name}},
                                newaccount{
                                   .creator  = config::system_account_name,
                                   .name     = "sysio.wrap"_n,
                                   .owner    = auth,
                                   .active   = auth,
                                });

      set_transaction_headers(trx);
      trx.sign( get_private_key( config::system_account_name, "active" ), control->get_chain_id()  );
      push_transaction( trx );

      auto system_private_key = get_private_key( config::system_account_name, "active" );
      set_code( "sysio.wrap"_n, contracts::wrap_wasm(), &system_private_key );
      set_abi( "sysio.wrap"_n, contracts::wrap_abi().data(), &system_private_key );

      base_tester::push_action(config::system_account_name, "setpriv"_n,
                                 config::system_account_name,  mutable_variant_object()
                                 ("account", "sysio.wrap")
                                 ("is_priv", 1)
      );

      produce_blocks();

      set_authority( config::system_account_name, config::active_name,
                     authority( 1, {{get_public_key( config::system_account_name, "active" ), 1}},
                                   {{{config::producers_account_name, config::active_name}, 1}} ),
                     config::owner_name,
                     { { config::system_account_name, config::owner_name } },
                     { get_private_key( config::system_account_name, "active" ) }
                   );

      set_producers( {"prod1"_n, "prod2"_n, "prod3"_n, "prod4"_n, "prod5"_n} );

      produce_blocks();

      while( control->pending_block_producer().to_string() == "sysio" ) {
         produce_block();
      }
   }

   void propose( name proposer, name proposal_name, vector<permission_level> requested_permissions, const transaction& trx ) {
      push_action( "sysio.msig"_n, "propose"_n, {{proposer, config::sysio_payer_name},{proposer, config::active_name}}, mvo()
                     ("proposer",      proposer)
                     ("proposal_name", proposal_name)
                     ("requested",     requested_permissions)
                     ("trx",           trx)
      );
   }

   /// `approver@active` approves the proposal, naming `trx`, the transaction it was proposed with.
   void approve( name proposer, name proposal_name, name approver, const transaction& trx ) {
      push_action( "sysio.msig"_n, "approve"_n,  vector<permission_level>{{approver, config::active_name}}, mvo()
                     ("proposer",      proposer)
                     ("proposal_name", proposal_name)
                     ("level",         permission_level{approver, config::active_name} )
                     ("proposal_hash", trx.id())
      );
   }

   void unapprove( name proposer, name proposal_name, name unapprover ) {
      push_action( "sysio.msig"_n, "unapprove"_n, vector<permission_level>{{unapprover, config::active_name}}, mvo()
                     ("proposer",      proposer)
                     ("proposal_name", proposal_name)
                     ("level",         permission_level{unapprover, config::active_name})
      );
   }

   transaction wrap_exec( account_name executer, const transaction& trx, uint32_t expiration = base_tester::DEFAULT_EXPIRATION_DELTA );

   transaction reqauth( account_name from, const vector<permission_level>& auths, uint32_t expiration = base_tester::DEFAULT_EXPIRATION_DELTA );

   void check_traces(transaction_trace_ptr trace, std::vector<std::map<std::string, name>> res);
};

transaction sysio_wrap_tester::wrap_exec( account_name executer, const transaction& trx, uint32_t expiration ) {
   fc::variants v;
   v.push_back( fc::mutable_variant_object()
                  ("actor", executer)
                  ("permission", name{config::sysio_payer_name} )
              );
   v.push_back( fc::mutable_variant_object()
                  ("actor", executer)
                  ("permission", name{config::active_name})
              );
  v.push_back( fc::mutable_variant_object()
                 ("actor", "sysio.wrap")
                 ("permission", name{config::active_name})
             );
   auto act_obj = fc::mutable_variant_object()
                     ("account", "sysio.wrap")
                     ("name", "exec")
                     ("authorization", v)
                     ("data", fc::mutable_variant_object()("executer", executer)("trx", trx) );
   transaction trx2;
   set_transaction_headers(trx2, expiration);
   action act;
   abi_serializer::from_variant( act_obj, act, get_resolver(), fixture_abi_yield_function() );
   trx2.actions.push_back( std::move(act) );
   return trx2;
}

transaction sysio_wrap_tester::reqauth( account_name from, const vector<permission_level>& auths, uint32_t expiration ) {
   fc::variants v;
   for ( auto& level : auths ) {
      v.push_back(fc::mutable_variant_object()
                  ("actor", level.actor)
                  ("permission", level.permission)
      );
   }
   auto act_obj = fc::mutable_variant_object()
                     ("account", name{config::system_account_name})
                     ("name", "reqauth")
                     ("authorization", v)
                     ("data", fc::mutable_variant_object() ("from", from) );
   transaction trx;
   set_transaction_headers(trx, expiration);
   action act;
   abi_serializer::from_variant( act_obj, act, get_resolver(), fixture_abi_yield_function() );
   trx.actions.push_back( std::move(act) );
   return trx;
}

void sysio_wrap_tester::check_traces(transaction_trace_ptr trace, std::vector<std::map<std::string, name>> res) {

   BOOST_REQUIRE( bool(trace) );
   BOOST_REQUIRE( !!trace->receipt );
   BOOST_REQUIRE_EQUAL( res.size(), trace->action_traces.size() );

   for (size_t i = 0; i < res.size(); i++) {
      auto cur_action = trace->action_traces.at(i);
      BOOST_REQUIRE_EQUAL( res[i]["receiver"], cur_action.receiver );
      BOOST_REQUIRE_EQUAL( res[i]["act_name"], cur_action.act.name );
   }
}

BOOST_AUTO_TEST_SUITE(sysio_wrap_tests)

BOOST_FIXTURE_TEST_CASE( wrap_exec_direct, sysio_wrap_tester ) try {
   auto trx = reqauth( "bob"_n, {permission_level{"bob"_n, config::active_name}} );

   signed_transaction wrap_trx( wrap_exec( "alice"_n, trx ), {}, {} );
   wrap_trx.sign( get_private_key( "alice"_n, "active" ), control->get_chain_id() );
   for( const auto& actor : {"prod1"_n, "prod2"_n, "prod3"_n, "prod4"_n} ) {
      wrap_trx.sign( get_private_key( actor, "active" ), control->get_chain_id() );
   }
   transaction_trace_ptr trace = push_transaction( wrap_trx );

   check_traces( trace, {
                           {{"receiver", "sysio.wrap"_n}, {"act_name", "exec"_n}},
                           {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                         } );
} FC_LOG_AND_RETHROW()

// exec reads the whole wrapped transaction: bytes after it, transaction extensions, or an encoding other than the
// canonical one fail the action
BOOST_FIXTURE_TEST_CASE( wrap_exec_reads_whole_transaction, sysio_wrap_tester ) try {
   const auto sign = [&]( signed_transaction& trx ) {
      trx.sign( get_private_key( "alice"_n, "active" ), control->get_chain_id() );
      for( const auto& actor : {"prod1"_n, "prod2"_n, "prod3"_n, "prod4"_n} ) {
         trx.sign( get_private_key( actor, "active" ), control->get_chain_id() );
      }
   };
   auto trx = reqauth( "bob"_n, {permission_level{"bob"_n, config::active_name}} );

   signed_transaction with_tail( wrap_exec( "alice"_n, trx ), {}, {} );
   with_tail.actions[0].data.push_back( 0 );
   sign( with_tail );
   BOOST_REQUIRE_EXCEPTION( push_transaction( with_tail ), sysio_assert_message_exception,
                            sysio_assert_message_is( "action data has bytes left after the arguments" ) );

   auto extended = trx;
   extended.transaction_extensions.emplace_back( uint16_t{0}, bytes{} );
   signed_transaction with_extension( wrap_exec( "alice"_n, extended ), {}, {} );
   sign( with_extension );
   BOOST_REQUIRE_EXCEPTION(
      push_transaction( with_extension ), sysio_assert_message_exception,
      sysio_assert_message_is( "not allowed to `exec` a transaction with transaction extensions" ) );

   // max_net_usage_words is zero and packs as one byte; write the same zero in two bytes
   constexpr char continuation = '\x80';
   const size_t max_net_usage_words_pos = fc::raw::pack_size( "alice"_n ) + fc::raw::pack_size( trx.expiration ) +
                                          fc::raw::pack_size( trx.ref_block_num ) +
                                          fc::raw::pack_size( trx.ref_block_prefix );
   signed_transaction two_byte_zero( wrap_exec( "alice"_n, trx ), {}, {} );
   auto& two_byte_zero_data = two_byte_zero.actions[0].data;
   BOOST_REQUIRE( two_byte_zero_data.at( max_net_usage_words_pos ) == 0 );
   two_byte_zero_data[max_net_usage_words_pos] = continuation;
   two_byte_zero_data.insert( two_byte_zero_data.begin() + max_net_usage_words_pos + 1, 0 );
   sign( two_byte_zero );
   BOOST_REQUIRE_EXCEPTION( push_transaction( two_byte_zero ), sysio_assert_message_exception,
                            sysio_assert_message_is( "transaction is not canonically serialized" ) );

   signed_transaction exact( wrap_exec( "alice"_n, trx ), {}, {} );
   sign( exact );
   check_traces( push_transaction( exact ), {
                           {{"receiver", "sysio.wrap"_n}, {"act_name", "exec"_n}},
                           {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                         } );
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( wrap_with_msig, sysio_wrap_tester ) try {
   auto trx = reqauth( "bob"_n, {permission_level{"bob"_n, config::active_name}} );
   auto wrap_trx = wrap_exec( "alice"_n, trx );

   propose( "carol"_n, "first"_n,
            { {"alice"_n, "active"_n},
              {"prod1"_n, "active"_n}, {"prod2"_n, "active"_n}, {"prod3"_n, "active"_n}, {"prod4"_n, "active"_n}, {"prod5"_n, "active"_n} },
            wrap_trx );

   approve( "carol"_n, "first"_n, "alice"_n, wrap_trx ); // alice must approve since she is the executer of the wrap::exec action

   // More than 2/3 of block producers approve
   approve( "carol"_n, "first"_n, "prod1"_n, wrap_trx );
   approve( "carol"_n, "first"_n, "prod2"_n, wrap_trx );
   approve( "carol"_n, "first"_n, "prod3"_n, wrap_trx );
   approve( "carol"_n, "first"_n, "prod4"_n, wrap_trx );

   // Now the proposal should be ready to execute
   transaction_trace_ptr trace = push_action( "sysio.msig"_n, "exec"_n, "alice"_n, mvo()
                                                ("proposer",      "carol")
                                                ("proposal_name", "first")
                                                ("executer",      "alice")
   );

   check_traces( trace, {
                        {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                        {{"receiver", "sysio.wrap"_n}, {"act_name", "exec"_n}},
                        {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                        } );

} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( wrap_with_msig_unapprove, sysio_wrap_tester ) try {
   auto trx = reqauth( "bob"_n, {permission_level{"bob"_n, config::active_name}} );
   auto wrap_trx = wrap_exec( "alice"_n, trx );

   propose( "carol"_n, "first"_n,
            { {"alice"_n, "active"_n},
              {"prod1"_n, "active"_n}, {"prod2"_n, "active"_n}, {"prod3"_n, "active"_n}, {"prod4"_n, "active"_n}, {"prod5"_n, "active"_n} },
            wrap_trx );

   approve( "carol"_n, "first"_n, "alice"_n, wrap_trx ); // alice must approve since she is the executer of the wrap::exec action

   // 3 of the 4 needed producers approve
   approve( "carol"_n, "first"_n, "prod1"_n, wrap_trx );
   approve( "carol"_n, "first"_n, "prod2"_n, wrap_trx );
   approve( "carol"_n, "first"_n, "prod3"_n, wrap_trx );

   // first producer takes back approval
   unapprove( "carol"_n, "first"_n, "prod1"_n );

   // fourth producer approves but the total number of approving producers is still 3 which is less than two-thirds of producers
   approve( "carol"_n, "first"_n, "prod4"_n, wrap_trx );

   produce_block();

   // The proposal should not have sufficient approvals to pass the authorization checks of sysio.wrap::exec.
   BOOST_REQUIRE_EXCEPTION( push_action( "sysio.msig"_n, "exec"_n, "alice"_n, mvo()
                                          ("proposer",      "carol")
                                          ("proposal_name", "first")
                                          ("executer",      "alice")
                                       ), sysio_assert_message_exception,
                                          sysio_assert_message_is("transaction authorization failed")
   );

} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE( wrap_with_msig_producers_change, sysio_wrap_tester ) try {
   create_accounts( { "newprod1"_n } );

   auto trx = reqauth( "bob"_n, {permission_level{"bob"_n, config::active_name}}, 120 );
   auto wrap_trx = wrap_exec( "alice"_n, trx, 36000 );

   propose( "carol"_n, "first"_n,
            { {"alice"_n, "active"_n},
              {"prod1"_n, "active"_n}, {"prod2"_n, "active"_n}, {"prod3"_n, "active"_n}, {"prod4"_n, "active"_n}, {"prod5"_n, "active"_n} },
            wrap_trx );

   approve( "carol"_n, "first"_n, "alice"_n, wrap_trx ); // alice must approve since she is the executer of the wrap::exec action

   // 2 of the 4 needed producers approve
   approve( "carol"_n, "first"_n, "prod1"_n, wrap_trx );
   approve( "carol"_n, "first"_n, "prod2"_n, wrap_trx );

   produce_block();

   set_producers( {"prod1"_n, "prod2"_n, "prod3"_n, "prod4"_n, "prod5"_n, "newprod1"_n} ); // With 6 producers, the 2/3+1 threshold becomes 5

   while( control->active_producers().producers.size() != 6 ) {
      produce_block();
   }

   // Now two more block producers approve which would have been sufficient under the old schedule but not the new one.
   approve( "carol"_n, "first"_n, "prod3"_n, wrap_trx );
   approve( "carol"_n, "first"_n, "prod4"_n, wrap_trx );

   produce_block();

   // The proposal has four of the five requested approvals but they are not sufficient to satisfy the authorization checks of sysio.wrap::exec.
   BOOST_REQUIRE_EXCEPTION( push_action( "sysio.msig"_n, "exec"_n, "alice"_n, mvo()
                                          ("proposer",      "carol")
                                          ("proposal_name", "first")
                                          ("executer",      "alice")
                                       ), sysio_assert_message_exception,
                                          sysio_assert_message_is("transaction authorization failed")
   );

   // Unfortunately the new producer cannot approve because they were not in the original requested approvals.
   BOOST_REQUIRE_EXCEPTION( approve( "carol"_n, "first"_n, "newprod1"_n, wrap_trx ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is("approval is not on the list of requested approvals")
   );

   // But prod5 still can provide the fifth approval necessary to satisfy the 2/3+1 threshold of the new producer set
   approve( "carol"_n, "first"_n, "prod5"_n, wrap_trx );

   // Now the proposal should be ready to execute
   transaction_trace_ptr trace = push_action( "sysio.msig"_n, "exec"_n, "alice"_n, mvo()
                                             ("proposal_name", "first")
                                             ("proposer",      "carol")
                                             ("executer",      "alice")
   );


   check_traces( trace, {
                     {{"receiver", "sysio.msig"_n}, {"act_name", "exec"_n}},
                     {{"receiver", "sysio.wrap"_n}, {"act_name", "exec"_n}},
                     {{"receiver", config::system_account_name}, {"act_name", "reqauth"_n}}
                     } );

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
