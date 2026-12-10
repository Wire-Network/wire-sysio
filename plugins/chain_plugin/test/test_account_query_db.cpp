#include <boost/test/unit_test.hpp>
#include <sysio/chain/permission_object.hpp>
#include <sysio/testing/tester.hpp>
#include <sysio/chain/types.hpp>
#include <sysio/chain_plugin/account_query_db.hpp>
#include <fc/thread_utils.hpp>
#include <fc/variant_object.hpp>
#include <test_contracts.hpp>

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::testing;
using namespace sysio::chain_apis;

using params  = account_query_db::get_accounts_by_authorizers_params;
using results = account_query_db::get_accounts_by_authorizers_result;

bool find_account_name(results rst, account_name name){
    for (const auto& acc : rst.accounts){
        if (acc.account_name == name){
            return true;
        }
    }
    return false;
}
bool find_account_auth(results rst, account_name name, permission_name perm){
    for (const auto& acc : rst.accounts){
        if (acc.account_name == name && acc.permission_name == perm)
            return true;
    }
    return false;
}

// Tests assume no permissions are modified before account_query_db is created.
// Use preactivate_feature_only so that init_roa() is not called
struct account_query_db_tester : validating_tester {
    account_query_db_tester()
        : validating_tester(flat_set<account_name>(), nullptr, setup_policy::preactivate_feature_only)
    {
    }
};

BOOST_AUTO_TEST_SUITE(account_query_db_tests)

BOOST_FIXTURE_TEST_CASE(newaccount_test, account_query_db_tester) { try {

   // instantiate an account_query_db
   auto aq_db = account_query_db(*control);

    //link aq_db to the `accepted_block` signal on the controller
   auto c2 = control->accepted_block().connect([&](const block_signal_params& t) {
        const auto& [ block, id ] = t;
        aq_db.commit_block( block );
   });

   produce_block();

   account_name tester_account = "tester"_n;
   const auto trace_ptr =  create_account(tester_account);
   aq_db.cache_transaction_trace(trace_ptr);
   produce_block();

   params pars;
   pars.keys.emplace_back(get_public_key(tester_account, "owner"));
   const auto results = aq_db.get_accounts_by_authorizers(pars);

   BOOST_TEST_REQUIRE(find_account_name(results, tester_account) == true);

} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(retireacct_test, account_query_db_tester) { try {
   auto aq_db = account_query_db(*control);
   auto c = control->accepted_block().connect([&](const block_signal_params& t) {
      const auto& [ block, id ] = t;
      aq_db.commit_block( block );
   });

   auto found = [&](account_name account) {
      params pars;
      pars.keys.emplace_back(get_public_key(account, "owner"));
      pars.keys.emplace_back(get_public_key(account, "active"));
      return find_account_name(aq_db.get_accounts_by_authorizers(pars), account);
   };

   const auto alice = "alice"_n;
   aq_db.cache_transaction_trace(create_account(alice));
   produce_block();
   BOOST_TEST_REQUIRE(found(alice));

   aq_db.cache_transaction_trace(retire_account(alice));
   produce_block();
   BOOST_TEST_REQUIRE(!found(alice));

   // Created and retired in one block, ahead of an account that stays.
   const auto bob   = "bob"_n;
   const auto carol = "carol"_n;
   aq_db.cache_transaction_trace(create_account(bob));
   aq_db.cache_transaction_trace(create_account(carol));
   aq_db.cache_transaction_trace(retire_account(bob));
   produce_block();
   BOOST_TEST_REQUIRE(!found(bob));
   BOOST_TEST_REQUIRE(found(carol));

} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(updateauth_test, account_query_db_tester) { try {

    // instantiate an account_query_db
    auto aq_db = account_query_db(*control);

    //link aq_db to the `accepted_block` signal on the controller
    auto c = control->accepted_block().connect([&](const block_signal_params& t) {
        const auto& [ block, id ] = t;
        aq_db.commit_block( block );
    });

    produce_block();

   const auto& tester_account = "tester"_n;
   const string role = "first";
   produce_block();
   create_account(tester_account);

   const auto trace_ptr = push_action(chain::config::system_account_name, updateauth::get_name(), tester_account, fc::mutable_variant_object()
         ("account", tester_account)
         ("permission", "role"_n)
         ("parent", "active")
         ("auth",  authority(get_public_key(tester_account, role)))
   );
   aq_db.cache_transaction_trace(trace_ptr);
   produce_block();

   params pars;
   pars.keys.emplace_back(get_public_key(tester_account, role));
   const auto results = aq_db.get_accounts_by_authorizers(pars);

   BOOST_TEST_REQUIRE(find_account_auth(results, tester_account, "role"_n) == true);

} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(updateauth_test_multi_threaded, account_query_db_tester) { try {

   // instantiate an account_query_db
   auto aq_db = account_query_db(*control);

   //link aq_db to the `accepted_block` signal on the controller
   auto c = control->accepted_block().connect([&](const block_signal_params& t) {
      const auto& [ block, id ] = t;
      aq_db.commit_block( block );
   });

   produce_block();

   const auto tester_account = "tester"_n;
   const string role = "first";
   produce_block();
   create_account(tester_account);

   named_thread_pool<struct test> thread_pool;
   thread_pool.start( 5, {} );

   for( size_t i = 0; i < 100; ++i ) {
      boost::asio::post( thread_pool.get_executor(), [&aq_db, tester_account, role]() {
         params pars;
         pars.keys.emplace_back( get_public_key( tester_account, role ) );
         const auto results = aq_db.get_accounts_by_authorizers( pars );
      } );
   }

   for( size_t i = 0; i < 50; ++i ) {
      const auto trace_ptr = push_action( sysio::chain::config::system_account_name, updateauth::get_name(), tester_account,
                                          fc::mutable_variant_object()
                                                ( "account", tester_account )
                                                ( "permission", "role"_n )
                                                ( "parent", "active" )
                                                ( "auth", authority( get_public_key( tester_account, role ) ) )
      );
      aq_db.cache_transaction_trace( trace_ptr );
      produce_block();
   }

   thread_pool.stop();

   params pars;
   pars.keys.emplace_back( get_public_key( tester_account, role ) );
   const auto results = aq_db.get_accounts_by_authorizers( pars );
   BOOST_TEST_REQUIRE(find_account_auth(results, tester_account, "role"_n) == true);

   thread_pool.stop();

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(future_fork_test) { try {
   tester node_a(setup_policy::preactivate_feature_only);
   tester node_b(setup_policy::preactivate_feature_only);

   // instantiate an account_query_db
   auto aq_db = account_query_db(*node_a.control);

   //link aq_db to the `accepted_block` signal on the controller
   auto c = node_a.control->accepted_block().connect([&](const block_signal_params& t) {
      const auto& [ block, id ] = t;
      aq_db.commit_block( block );
   });

   // create 10 blocks synced
   for (int i = 0; i < 10; i++) {
      node_b.push_block(node_a.produce_block());
   }

   // produce a block on node A with a new account and permission
   const auto& tester_account = "tester"_n;
   const string role = "first";
   node_a.create_account(tester_account);

   const auto trace_ptr = node_a.push_action(sysio::chain::config::system_account_name, updateauth::get_name(), tester_account, fc::mutable_variant_object()
         ("account", tester_account)
         ("permission", "role"_n)
         ("parent", "active")
         ("auth",  authority(node_a.get_public_key(tester_account, role)))
   );
   aq_db.cache_transaction_trace(trace_ptr);
   node_a.produce_block();

   params pars;
   pars.keys.emplace_back(node_a.get_public_key(tester_account, role));

   const auto pre_results = aq_db.get_accounts_by_authorizers(pars);
   BOOST_TEST_REQUIRE(find_account_auth(pre_results, tester_account, "role"_n) == true);

   // have node B take over from head-1 and produce "future" blocks to overtake
   node_a.push_block(node_b.produce_block(fc::milliseconds(chain::config::block_interval_ms * 100)));
   node_a.push_block(node_b.produce_block());

   // ensure the account was forked away
   const auto post_results = aq_db.get_accounts_by_authorizers(pars);
   BOOST_TEST_REQUIRE(post_results.accounts.size() == 0u);

} FC_LOG_AND_RETHROW() }

// A deleteauth in a block the chain then switches away from leaves the permission in chain state.
BOOST_AUTO_TEST_CASE(fork_restores_deleted_permission_test) { try {
   tester node_a(setup_policy::preactivate_feature_only);
   tester node_b(setup_policy::preactivate_feature_only);

   auto aq_db = account_query_db(*node_a.control);
   auto c = node_a.control->accepted_block().connect([&](const block_signal_params& t) {
      const auto& [ block, id ] = t;
      aq_db.commit_block( block );
   });

   // Both nodes have an account with a `role` permission.
   const auto tester_account = "tester"_n;
   const string role = "first";
   aq_db.cache_transaction_trace(node_a.create_account(tester_account));
   aq_db.cache_transaction_trace(node_a.push_action(sysio::chain::config::system_account_name, updateauth::get_name(),
                                                    tester_account, fc::mutable_variant_object()
         ("account", tester_account)
         ("permission", "role"_n)
         ("parent", "active")
         ("auth",  authority(node_a.get_public_key(tester_account, role)))
   ));
   for (int i = 0; i < 10; i++) {
      node_b.push_block(node_a.produce_block());
   }

   params pars;
   pars.keys.emplace_back(node_a.get_public_key(tester_account, role));
   BOOST_TEST_REQUIRE(find_account_auth(aq_db.get_accounts_by_authorizers(pars), tester_account, "role"_n) == true);

   // Node A deletes the permission in a block node B never sees.
   aq_db.cache_transaction_trace(node_a.push_action(sysio::chain::config::system_account_name, deleteauth::get_name(),
                                                    tester_account, fc::mutable_variant_object()
         ("account", tester_account)
         ("permission", "role"_n)
   ));
   node_a.produce_block();
   BOOST_TEST_REQUIRE(find_account_auth(aq_db.get_accounts_by_authorizers(pars), tester_account, "role"_n) == false);

   // Node B overtakes from the common head, so node A switches to the branch where the permission still exists.
   node_a.push_block(node_b.produce_block(fc::milliseconds(chain::config::block_interval_ms * 100)));
   node_a.push_block(node_b.produce_block());
   BOOST_TEST_REQUIRE(find_account_auth(aq_db.get_accounts_by_authorizers(pars), tester_account, "role"_n) == true);

} FC_LOG_AND_RETHROW() }

namespace {
   /// The account the fork tests below give a `role` permission.
   constexpr auto role_account = "tester"_n;
   constexpr auto role_name    = "role"_n;
   /// The key name `role` is created with.
   const std::string role_key = "first";

   /// Creates `role_account` with a `role` permission on `node`.
   void add_role(tester& node) {
      node.create_account(role_account);
      node.push_action(sysio::chain::config::system_account_name, updateauth::get_name(), role_account,
                       fc::mutable_variant_object()
         ("account", role_account)
         ("permission", role_name)
         ("parent", "active")
         ("auth",  authority(node.get_public_key(role_account, role_key))));
   }

   /// Deletes the `role` permission on `node`.
   void delete_role(tester& node) {
      node.push_action(sysio::chain::config::system_account_name, deleteauth::get_name(), role_account,
                       fc::mutable_variant_object()
         ("account", role_account)
         ("permission", role_name));
   }

   /// Feeds `aq_db` every trace and block `node` applies, as the chain plugin does.
   struct aq_db_feed {
      aq_db_feed(base_tester& node, account_query_db& aq_db)
      : traces(node.control->applied_transaction().connect(
           [&aq_db](std::tuple<const transaction_trace_ptr&, const packed_transaction_ptr&> t) {
              aq_db.cache_transaction_trace(std::get<0>(t));
           }))
      , blocks(node.control->accepted_block().connect([&aq_db](const block_signal_params& t) {
           const auto& [ block, id ] = t;
           aq_db.commit_block( block );
        }))
      {}

      boost::signals2::scoped_connection traces;
      boost::signals2::scoped_connection blocks;
   };

   /// Whether `aq_db` finds the `role` permission by its key.
   bool role_found(tester& node, const account_query_db& aq_db) {
      params pars;
      pars.keys.emplace_back(node.get_public_key(role_account, role_key));
      return find_account_auth(aq_db.get_accounts_by_authorizers(pars), role_account, role_name);
   }
}

// The branch the chain switches to deletes the permission again, then a third branch that keeps it wins.
BOOST_AUTO_TEST_CASE(fork_restores_permission_deleted_on_two_branches_test) { try {
   tester node_a(setup_policy::preactivate_feature_only);
   tester node_b(setup_policy::preactivate_feature_only);
   tester node_c(setup_policy::preactivate_feature_only);

   auto aq_db = account_query_db(*node_a.control);
   aq_db_feed feed(node_a, aq_db);

   add_role(node_a);
   for (int i = 0; i < 10; i++) {
      const auto block = node_a.produce_block();
      node_b.push_block(block);
      node_c.push_block(block);
   }
   BOOST_TEST_REQUIRE(role_found(node_a, aq_db));

   delete_role(node_a);
   node_a.produce_block();
   BOOST_TEST_REQUIRE(!role_found(node_a, aq_db));

   // Node B deletes it too, in a block of its own, and overtakes.
   delete_role(node_b);
   node_a.push_block(node_b.produce_block(fc::milliseconds(chain::config::block_interval_ms * 4)));
   node_a.push_block(node_b.produce_block());
   BOOST_TEST_REQUIRE(node_a.head().id() == node_b.head().id());
   BOOST_TEST_REQUIRE(!role_found(node_a, aq_db));

   // Node C keeps it, and overtakes both.
   node_a.push_block(node_c.produce_block(fc::milliseconds(chain::config::block_interval_ms * 200)));
   node_a.push_block(node_c.produce_block());
   node_a.push_block(node_c.produce_block());
   BOOST_TEST_REQUIRE(node_a.head().id() == node_c.head().id());
   BOOST_TEST_REQUIRE(role_found(node_a, aq_db));

} FC_LOG_AND_RETHROW() }

// The index loads at a later head while the block that deleted the permission is still reversible, so it has no
// trace of the deletion, as after a restart. A fork after that block keeps the deletion, and a second fork that
// replaces the block brings the permission back.
BOOST_AUTO_TEST_CASE(fork_restores_permission_deleted_before_load_test) { try {
   tester node_a(setup_policy::preactivate_feature_only);
   tester node_b(setup_policy::preactivate_feature_only);
   tester node_c(setup_policy::preactivate_feature_only);

   add_role(node_a);
   for (int i = 0; i < 10; i++) {
      const auto block = node_a.produce_block();
      node_b.push_block(block);
      node_c.push_block(block);
   }

   // Node A deletes it in a block node B sees and node C does not, then moves on alone.
   delete_role(node_a);
   node_b.push_block(node_a.produce_block());
   node_a.produce_block();
   node_a.produce_block();
   BOOST_TEST_REQUIRE(node_a.control->fork_db_root().block_num() < node_b.head().block_num());

   auto aq_db = account_query_db(*node_a.control);
   aq_db_feed feed(node_a, aq_db);
   BOOST_TEST_REQUIRE(!role_found(node_a, aq_db));

   // Node B overtakes from the deleting block, which stays on the chain.
   node_a.push_block(node_b.produce_block(fc::milliseconds(chain::config::block_interval_ms * 100)));
   node_a.push_block(node_b.produce_block());
   node_a.push_block(node_b.produce_block());
   BOOST_TEST_REQUIRE(node_a.head().id() == node_b.head().id());
   BOOST_TEST_REQUIRE(!role_found(node_a, aq_db));

   // Node C overtakes from before the deleting block.
   node_a.push_block(node_c.produce_block(fc::milliseconds(chain::config::block_interval_ms * 200)));
   for (int i = 0; i < 4; i++) {
      node_a.push_block(node_c.produce_block());
   }
   BOOST_TEST_REQUIRE(node_a.head().id() == node_c.head().id());
   BOOST_TEST_REQUIRE(role_found(node_a, aq_db));

} FC_LOG_AND_RETHROW() }

// Traces list an inline action after the top-level actions that follow the one that sent it, so an inline
// newaccount reads as coming after a top-level retireacct that ran later.
BOOST_FIXTURE_TEST_CASE(inline_create_then_retire_test, validating_tester) { try {
   const auto contract = "sysio.dtest"_n;
   create_account(contract);
   set_code(contract, test_contracts::retire_account_test_wasm());
   set_abi(contract, test_contracts::retire_account_test_abi());
   set_privileged(contract);
   // The system contract refuses the actions it does not declare, which includes retireacct.
   set_code(config::system_account_name, std::vector<uint8_t>{});
   produce_block();

   // Built after the setup, from the chain's current permissions.
   auto aq_db = account_query_db(*control);
   aq_db_feed feed(*this, aq_db);

   // bob is created and retired in one transaction; zed, created later in the block, comes after bob in the index.
   const auto bob = "bob"_n;
   const auto zed = "zed"_n;
   signed_transaction trx;
   trx.actions.emplace_back(get_action(contract, "mkaccount"_n, {{contract, config::active_name}},
                                       fc::mutable_variant_object()("account", bob)));
   trx.actions.emplace_back(std::vector<permission_level>{{config::system_account_name, config::active_name}},
                            retireacct{.account = bob});
   set_transaction_headers(trx);
   trx.sign(get_private_key(contract, "active"), control->get_chain_id());
   trx.sign(get_private_key(config::system_account_name, "active"), control->get_chain_id());
   push_transaction(trx);
   create_account(zed, config::system_account_name, false, true, false, false);
   produce_block();

   params by_contract;
   by_contract.accounts.push_back({{contract, config::active_name}});
   BOOST_TEST_REQUIRE(!find_account_name(aq_db.get_accounts_by_authorizers(by_contract), bob));

   params by_key;
   by_key.keys.emplace_back(get_public_key(zed, "owner"));
   BOOST_TEST_REQUIRE(find_account_name(aq_db.get_accounts_by_authorizers(by_key), zed));

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(fork_test) { try {
      tester node_a(setup_policy::preactivate_feature_only);
      tester node_b(setup_policy::preactivate_feature_only);

      // instantiate an account_query_db
      auto aq_db = account_query_db(*node_a.control);

      //link aq_db to the `accepted_block` signal on the controller
      auto c = node_a.control->accepted_block().connect([&](const block_signal_params& t) {
         const auto& [ block, id ] = t;
         aq_db.commit_block( block );
      });

    // const auto& pfm = node_a.control->get_protocol_feature_manager();
    // const auto& d = pfm.get_builtin_digest( builtin_protocol_feature_t::get_block_num );
    // BOOST_REQUIRE( d );
    // node_a.preactivate_protocol_features( {*d} );

    // create 10 blocks synced
      for (int i = 0; i < 10; i++) {
         node_b.push_block(node_a.produce_block());
      }

      // We need to do full setup to enable ROA policy allocation
      // node_a.execute_setup_policy(setup_policy::full);

      // produce a block on node A with a new account and permission
      const auto& tester_account = "testeroonie"_n;
      const auto& tester_account2 = "tester2"_n;
      const string role = "first";


      node_a.create_account(tester_account);
      node_a.create_account(tester_account2);

      const auto trace_ptr = node_a.push_action(sysio::chain::config::system_account_name, updateauth::get_name(), tester_account, fc::mutable_variant_object()
            ("account", tester_account)
            ("permission", "role"_n)
            ("parent", "active")
            ("auth",  authority(node_a.get_public_key(tester_account, role))), 1
      );
      aq_db.cache_transaction_trace(trace_ptr);
      const auto trace_ptr2 = node_a.push_action(sysio::chain::config::system_account_name, updateauth::get_name(), tester_account2, fc::mutable_variant_object()
            ("account", tester_account2)
            ("permission", "role"_n)
            ("parent", "active")
            ("auth",  authority(node_a.get_public_key(tester_account2, role))), 2
      );
      aq_db.cache_transaction_trace(trace_ptr2);
      node_a.produce_block();

      params pars;
      pars.keys.emplace_back(node_a.get_public_key(tester_account, role));

      const auto pre_results = aq_db.get_accounts_by_authorizers(pars);
      BOOST_TEST_REQUIRE(find_account_auth(pre_results, tester_account, "role"_n) == true);

      // have node B take over from head-1 and also update permissions
      node_b.create_account(tester_account);
      node_b.create_account(tester_account2);

      const auto trace_ptr3 = node_b.push_action(sysio::chain::config::system_account_name, updateauth::get_name(), tester_account, fc::mutable_variant_object()
            ("account", tester_account)
            ("permission", "role"_n)
            ("parent", "active")
            ("auth",  authority(node_b.get_public_key(tester_account, role))), 1
      );
      aq_db.cache_transaction_trace(trace_ptr3);
      const auto trace_ptr4 = node_b.push_action(sysio::chain::config::system_account_name, updateauth::get_name(), tester_account2, fc::mutable_variant_object()
            ("account", tester_account2)
            ("permission", "role"_n)
            ("parent", "active")
            ("auth",  authority(node_b.get_public_key(tester_account2, role))), 2
      );
      aq_db.cache_transaction_trace(trace_ptr4);

      // push b's onto a
      node_a.push_block(node_b.produce_block());

      const auto trace_ptr5 = node_b.push_action(sysio::chain::config::system_account_name, updateauth::get_name(), tester_account, fc::mutable_variant_object()
            ("account", tester_account)
            ("permission", "role"_n)
            ("parent", "active")
            ("auth",  authority(node_b.get_public_key(tester_account, role))), 3
      );
      aq_db.cache_transaction_trace(trace_ptr5);
      const auto trace_ptr6 = node_b.push_action(sysio::chain::config::system_account_name, updateauth::get_name(), tester_account2, fc::mutable_variant_object()
            ("account", tester_account2)
            ("permission", "role"_n)
            ("parent", "active")
            ("auth",  authority(node_b.get_public_key(tester_account2, role))), 4
      );
      aq_db.cache_transaction_trace(trace_ptr6);

      node_a.push_block(node_b.produce_block());

      // ensure the account was forked away
      const auto post_results = aq_db.get_accounts_by_authorizers(pars);

      // verify correct account is in results
      BOOST_TEST_REQUIRE(post_results.accounts.size() == 1u);

   } FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_SUITE_END()

