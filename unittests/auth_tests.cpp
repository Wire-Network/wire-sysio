#include <contracts.hpp>
#include <boost/test/unit_test.hpp>
#include <sysio/testing/tester.hpp>
#include <sysio/chain/abi_serializer.hpp>
#include <sysio/chain/permission_object.hpp>
#include <sysio/chain/authorization_manager.hpp>

#include <sysio/chain/resource_limits.hpp>
#include <sysio/chain/resource_limits_private.hpp>

#include <sysio/testing/tester_network.hpp>

#include <test_contracts.hpp>

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::testing;

BOOST_AUTO_TEST_SUITE(auth_tests)

BOOST_AUTO_TEST_CASE_TEMPLATE( missing_sigs, TESTER, validating_testers ) { try {
   TESTER chain;

   chain.create_accounts( {"alice"_n} );
   chain.produce_block();

   BOOST_REQUIRE_THROW( chain.push_reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}}, {} ), unsatisfied_authorization );
   auto trace = chain.push_reqauth("alice"_n, "owner");

   chain.produce_block();
   BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trace->id));

} FC_LOG_AND_RETHROW() } /// missing_sigs

BOOST_AUTO_TEST_CASE( no_auth ) { try {
   validating_tester chain;

   chain.create_accounts( {"alice"_n} );
   chain.produce_block();

   BOOST_REQUIRE_THROW( chain.push_reqauth( "alice"_n, vector<permission_level>{}, {} ), tx_no_auths );
   auto trace = chain.push_reqauth("alice"_n, "owner");

   chain.produce_block();
   BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trace->id));

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( bls_key_not_allowed_for_trx ) { try {
   validating_tester chain;

   chain.create_accounts( {"alice"_n} );
   chain.produce_block();
   private_key_type bls_active_priv_key = private_key_type::generate(private_key_type::key_type::bls); // bls sigs not allowed
   public_key_type bls_active_pub_key = bls_active_priv_key.get_public_key();
   BOOST_REQUIRE_THROW( chain.set_authority(name("alice"), name("active"), authority(bls_active_pub_key), name("owner"),
                       { permission_level{name("alice"), name("active")} }, { chain.get_private_key(name("alice"), "active") }),
                       unactivated_key_type );

   {
      signed_transaction trx;
      authority active_auth( bls_active_pub_key );
      authority owner_auth( chain.get_public_key( "test1"_n, "owner" ) );
      trx.actions.emplace_back( vector<permission_level>{{config::system_account_name,config::active_name}},
                                newaccount{
                                      .creator  = config::system_account_name,
                                      .name     = "test1"_n,
                                      .owner    = owner_auth,
                                      .active   = active_auth,
                                });
      chain.set_transaction_headers(trx);
      trx.sign( chain.get_private_key( config::system_account_name, "active" ), chain.get_chain_id()  );
      BOOST_REQUIRE_THROW(chain.push_transaction( trx ), unactivated_key_type);
   }

   BOOST_REQUIRE_THROW( chain.push_reqauth( "alice"_n, {permission_level{"alice"_n, config::active_name}}, {bls_active_priv_key} ), fc::unsupported_exception );
   auto trace = chain.push_reqauth("alice"_n, "owner");

   chain.produce_block();
   BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trace->id));

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE( missing_multi_sigs, TESTER, validating_testers ) { try {
    TESTER chain;

    chain.produce_block();
    chain.create_account("alice"_n, config::system_account_name, true);
    chain.produce_block();

    BOOST_REQUIRE_THROW(chain.push_reqauth("alice"_n, "owner"), unsatisfied_authorization); // without multisig
    auto trace = chain.push_reqauth("alice"_n, "owner", true); // with multisig

    chain.produce_block();
    BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trace->id));

 } FC_LOG_AND_RETHROW() } /// missing_multi_sigs

BOOST_AUTO_TEST_CASE_TEMPLATE( missing_auths, TESTER, validating_testers ) { try {
   TESTER chain;

   chain.create_accounts( {"alice"_n, "bob"_n} );
   chain.produce_block();

   /// action not provided from authority
   BOOST_REQUIRE_THROW( chain.push_reqauth( "alice"_n, {permission_level{"bob"_n, config::active_name}}, { chain.get_private_key("bob"_n, "active") } ), missing_auth_exception);

} FC_LOG_AND_RETHROW() } /// transfer_test

/**
 *  This test case will attempt to allow one account to transfer on behalf
 *  of another account by updating the active authority.
 */
BOOST_AUTO_TEST_CASE_TEMPLATE( delegate_auth, TESTER, validating_testers ) { try {
   TESTER chain;

   chain.create_accounts( {"alice"_n,"bob"_n});
   chain.produce_block();

   auto delegated_auth = authority( 1, {},
                          {
                            { .permission = {"bob"_n,config::active_name}, .weight = 1}
                          });

   auto original_auth = chain.control->get_authorization_manager().get_permission({"alice"_n, config::active_name}).auth.to_authority();

   int64_t ram; int64_t net; int64_t cpu;
   chain.control->get_resource_limits_manager().get_account_limits( "alice"_n, ram, net, cpu );
   wlog("cpu {}, net {}, ram {}", cpu, net, ram);
   BOOST_TEST(cpu == 10);
   BOOST_TEST(net == 10);
   BOOST_TEST(ram == 100000*104+base_tester::newaccount_ram); // provided by policy in create_account
   int64_t ram_usage = chain.control->get_resource_limits_manager().get_account_ram_usage( "alice"_n );
   BOOST_TEST(ram_usage < base_tester::newaccount_ram); // ram used to create account

   chain.set_authority( "alice"_n, config::active_name,  delegated_auth );
   int64_t ram_usage_after = chain.control->get_resource_limits_manager().get_account_ram_usage( "alice"_n );
   BOOST_TEST(ram_usage_after < ram_usage); // ram for delegated auth is less than a public key

   auto new_auth = chain.control->get_authorization_manager().get_permission({"alice"_n, config::active_name}).auth.to_authority();
   BOOST_CHECK_EQUAL((new_auth == delegated_auth), true);

   chain.produce_block();
   chain.produce_block();

   auto auth = chain.control->get_authorization_manager().get_permission({"alice"_n, config::active_name}).auth.to_authority();
   BOOST_CHECK_EQUAL((new_auth == auth), true);

   /// execute nonce from alice signed by bob
   auto trace = chain.push_reqauth("alice"_n, {permission_level{"alice"_n, config::active_name}}, { chain.get_private_key("bob"_n, "active") } );

   chain.produce_block();

} FC_LOG_AND_RETHROW() }


BOOST_AUTO_TEST_CASE_TEMPLATE( update_auths, TESTER, validating_testers ) { try {
   TESTER chain;

   chain.create_account(name("alice"));
   chain.create_account(name("bob"));

   // Deleting active or owner should fail
   BOOST_CHECK_THROW(chain.delete_authority(name("alice"), name("active")), action_validate_exception);
   BOOST_CHECK_THROW(chain.delete_authority(name("alice"), name("owner")), action_validate_exception);

   // Change owner permission
   const auto new_owner_priv_key = chain.get_private_key(name("alice"), "new_owner");
   const auto new_owner_pub_key = new_owner_priv_key.get_public_key();
   chain.set_authority(name("alice"), name("owner"), authority(new_owner_pub_key), {});
   chain.produce_block();

   // Ensure the permission is updated
   permission_object::id_type owner_id;
   {
      auto obj = chain.template find<permission_object, by_owner>(boost::make_tuple(name("alice"), name("owner")));
      BOOST_TEST(obj != nullptr);
      BOOST_TEST(obj->owner == name("alice"));
      BOOST_TEST(obj->name == name("owner"));
      BOOST_TEST(obj->parent == 0);
      owner_id = obj->id;
      auto auth = obj->auth.to_authority();
      BOOST_TEST(auth.threshold == 1u);
      BOOST_TEST(auth.keys.size() == 1u);
      BOOST_TEST(auth.accounts.size() == 0u);
      BOOST_TEST(auth.keys[0].key.to_string({}) == new_owner_pub_key.to_string({}));
      BOOST_TEST(auth.keys[0].key == new_owner_pub_key);
      BOOST_TEST(auth.keys[0].weight == 1);
   }

   // Change active permission, remember that the owner key has been changed
   const auto new_active_priv_key = chain.get_private_key(name("alice"), "new_active");
   const auto new_active_pub_key = new_active_priv_key.get_public_key();
   chain.set_authority(name("alice"), name("active"), authority(new_active_pub_key), name("owner"),
                       { permission_level{name("alice"), name("active")} }, { chain.get_private_key(name("alice"), "active") });
   chain.produce_block();

   {
      auto obj = chain.template find<permission_object, by_owner>(boost::make_tuple(name("alice"), name("active")));
      BOOST_TEST(obj != nullptr);
      BOOST_TEST(obj->owner == name("alice"));
      BOOST_TEST(obj->name == name("active"));
      BOOST_TEST(obj->parent == owner_id);
      auto auth = obj->auth.to_authority();
      BOOST_TEST(auth.threshold == 1u);
      BOOST_TEST(auth.keys.size() == 1u);
      BOOST_TEST(auth.accounts.size() == 0u);
      BOOST_TEST(auth.keys[0].key == new_active_pub_key);
      BOOST_TEST(auth.keys[0].weight == 1u);
   }

   auto spending_priv_key = chain.get_private_key(name("alice"), "spending");
   auto spending_pub_key = spending_priv_key.get_public_key();
   auto trading_priv_key = chain.get_private_key(name("alice"), "trading");
   auto trading_pub_key = trading_priv_key.get_public_key();

   // Bob attempts to create new spending auth for Alice
   BOOST_CHECK_THROW( chain.set_authority( name("alice"), name("spending"), authority(spending_pub_key), name("active"),
                                           { permission_level{name("bob"), name("active")} },
                                           { chain.get_private_key(name("bob"), "active") } ),
                      irrelevant_auth_exception );

   // Create new spending auth
   chain.set_authority(name("alice"), name("spending"), authority(spending_pub_key), name("active"),
                       { permission_level{name("alice"), name("active")} }, { new_active_priv_key });
   chain.produce_block();
   {
      auto obj = chain.template find<permission_object, by_owner>(boost::make_tuple(name("alice"), name("spending")));
      BOOST_TEST(obj != nullptr);
      BOOST_TEST(obj->owner == name("alice"));
      BOOST_TEST(obj->name == name("spending"));
      BOOST_TEST(chain.template get<permission_object>(obj->parent).owner == name("alice"));
      BOOST_TEST(chain.template get<permission_object>(obj->parent).name == name("active"));
   }

   // Update spending auth parent to be its own, should fail
   BOOST_CHECK_THROW(chain.set_authority(name("alice"), name("spending"), authority{spending_pub_key}, name("spending"),
                                         { permission_level{name("alice"), name("spending")} }, { spending_priv_key }), action_validate_exception);
   // Update spending auth parent to be owner, should fail
   BOOST_CHECK_THROW(chain.set_authority(name("alice"), name("spending"), authority{spending_pub_key}, name("owner"),
                                         { permission_level{name("alice"), name("spending")} }, { spending_priv_key }), action_validate_exception);

   // Remove spending auth
   chain.delete_authority(name("alice"), name("spending"), { permission_level{name("alice"), name("active")} }, { new_active_priv_key });
   {
      auto obj = chain.template find<permission_object, by_owner>(boost::make_tuple(name("alice"), name("spending")));
      BOOST_TEST(obj == nullptr);
   }
   chain.produce_block();

   // Create new trading auth
   chain.set_authority(name("alice"), name("trading"), authority{trading_pub_key}, name("active"),
                       { permission_level{name("alice"), name("active")} }, { new_active_priv_key });
   // Recreate spending auth again, however this time, it's under trading instead of owner
   chain.set_authority(name("alice"), name("spending"), authority{spending_pub_key}, name("trading"),
                       { permission_level{name("alice"), name("trading")} }, { trading_priv_key });
   chain.produce_block();

   // Verify correctness of trading and spending
   {
      const auto* trading = chain.template find<permission_object, by_owner>(boost::make_tuple(name("alice"), name("trading")));
      const auto* spending = chain.template find<permission_object, by_owner>(boost::make_tuple(name("alice"), name("spending")));
      BOOST_TEST(trading != nullptr);
      BOOST_TEST(spending != nullptr);
      BOOST_TEST(trading->owner == name("alice"));
      BOOST_TEST(spending->owner == name("alice"));
      BOOST_TEST(trading->name == name("trading"));
      BOOST_TEST(spending->name == name("spending"));
      BOOST_TEST(spending->parent == trading->id);
      BOOST_TEST(chain.get(trading->parent).owner == name("alice"));
      BOOST_TEST(chain.get(trading->parent).name == name("active"));

   }

   // Delete trading, should fail since it has children (spending)
   BOOST_CHECK_THROW(chain.delete_authority(name("alice"), name("trading"),
                                            { permission_level{name("alice"), name("active")} }, { new_active_priv_key }), action_validate_exception);
   // Update trading parent to be spending, should fail since changing parent authority is not supported
   BOOST_CHECK_THROW(chain.set_authority(name("alice"), name("trading"), authority{trading_pub_key}, name("spending"),
                                         { permission_level{name("alice"), name("trading")} }, { trading_priv_key }), action_validate_exception);

   // Delete spending auth
   chain.delete_authority(name("alice"), name("spending"), { permission_level{name("alice"), name("active")} }, { new_active_priv_key });
   BOOST_TEST((chain.template find<permission_object, by_owner>(boost::make_tuple(name("alice"), name("spending")))) == nullptr);
   // Delete trading auth, now it should succeed since it doesn't have any children anymore
   chain.delete_authority(name("alice"), name("trading"), { permission_level{name("alice"), name("active")} }, { new_active_priv_key });
   BOOST_TEST((chain.template find<permission_object, by_owner>(boost::make_tuple(name("alice"), name("trading")))) == nullptr);

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE( update_auth_unknown_private_key, TESTER, validating_testers ) { try {
      TESTER  chain;
      chain.create_account(name("alice"));

      // public key with no corresponding private key
      fc::ecc::public_key_data data;
      data[0] = 0x80; // not necessary, 0 also works
      fc::sha256 hash = fc::sha256::hash("unknown key");
      std::memcpy(&data[1], hash.data(), hash.data_size() );
      fc::ecc::public_key_shim shim(data);
      fc::crypto::public_key new_owner_pub_key(std::move(shim));

      chain.set_authority(name("alice"), name("owner"), authority(new_owner_pub_key), {});
      chain.produce_block();

      // Ensure the permission is updated
      permission_object::id_type owner_id;
      {
         auto obj = chain.template find<permission_object, by_owner>(boost::make_tuple(name("alice"), name("owner")));
         BOOST_TEST(obj != nullptr);
         BOOST_TEST(obj->owner == name("alice"));
         BOOST_TEST(obj->name == name("owner"));
         BOOST_TEST(obj->parent == 0);
         owner_id = obj->id;
         auto auth = obj->auth.to_authority();
         BOOST_TEST(auth.threshold == 1u);
         BOOST_TEST(auth.keys.size() == 1u);
         BOOST_TEST(auth.accounts.size() == 0u);
         BOOST_TEST(auth.keys[0].key == new_owner_pub_key);
         BOOST_TEST(auth.keys[0].weight == 1);
      }
   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE_TEMPLATE( link_auths, TESTER, validating_testers ) { try {
   TESTER chain;

   chain.create_accounts({name("alice"),name("bob")});

   const auto spending_priv_key = chain.get_private_key(name("alice"), "spending");
   const auto spending_pub_key = spending_priv_key.get_public_key();
   const auto scud_priv_key = chain.get_private_key(name("alice"), "scud");
   const auto scud_pub_key = scud_priv_key.get_public_key();

   chain.set_authority(name("alice"), name("spending"), authority{spending_pub_key}, name("active"));
   chain.set_authority(name("alice"), name("scud"), authority{scud_pub_key}, name("spending"));

   // Send req auth action with alice's spending key, it should fail
   BOOST_CHECK_THROW(chain.push_reqauth(name("alice"), { permission_level{"alice"_n, name("spending")} }, { spending_priv_key }), irrelevant_auth_exception);
   // Link authority for sysio reqauth action with alice's spending key
   chain.link_authority(name("alice"), name("sysio"), name("spending"), name("reqauth"));
   // Now, req auth action with alice's spending key should succeed
   chain.push_reqauth(name("alice"), { permission_level{"alice"_n, name("spending")} }, { spending_priv_key });

   chain.produce_block();

   // Relink the same auth should fail
   BOOST_CHECK_THROW( chain.link_authority(name("alice"), name("sysio"), name("spending"), name("reqauth")), action_validate_exception);

   // Unlink alice with sysio reqauth
   chain.unlink_authority(name("alice"), name("sysio"), name("reqauth"));
   // Now, req auth action with alice's spending key should fail
   BOOST_CHECK_THROW(chain.push_reqauth(name("alice"), { permission_level{"alice"_n, name("spending")} }, { spending_priv_key }), irrelevant_auth_exception);

   chain.produce_block();

   // Send req auth action with scud key, it should fail
   BOOST_CHECK_THROW(chain.push_reqauth(name("alice"), { permission_level{"alice"_n, name("scud")} }, { scud_priv_key }), irrelevant_auth_exception);
   // Link authority for any sysio action with alice's scud key
   chain.link_authority(name("alice"), name("sysio"), name("scud"));
   // Now, req auth action with alice's scud key should succeed
   chain.push_reqauth(name("alice"), { permission_level{"alice"_n, name("scud")} }, { scud_priv_key });
   // req auth action with alice's spending key should also be fine, since it is the parent of alice's scud key
   chain.push_reqauth(name("alice"), { permission_level{"alice"_n, name("spending")} }, { spending_priv_key });

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE( link_then_update_auth, TESTER, validating_testers ) { try {
   TESTER chain;

   chain.create_account(name("alice"));

   const auto first_priv_key = chain.get_private_key(name("alice"), "first");
   const auto first_pub_key = first_priv_key.get_public_key();
   const auto second_priv_key = chain.get_private_key(name("alice"), "second");
   const auto second_pub_key = second_priv_key.get_public_key();

   chain.set_authority(name("alice"), name("first"), authority{first_pub_key}, name("active"));

   chain.link_authority(name("alice"), name("sysio"), name("first"), name("reqauth"));
   chain.push_reqauth(name("alice"), { permission_level{"alice"_n, name("first")} }, { first_priv_key });

   chain.produce_block();
   chain.produce_block(fc::seconds(6)); // Wait at least 6 seconds for first push_reqauth transaction to expire.

   // Update "first" auth public key
   chain.set_authority(name("alice"), name("first"), authority{second_pub_key}, name("active"));
   // Authority updated, using previous "first" auth should fail on linked auth
   BOOST_CHECK_THROW(chain.push_reqauth(name("alice"), { permission_level{"alice"_n, name("first")} }, { first_priv_key }), unsatisfied_authorization);
   // Using updated authority, should succeed
   chain.push_reqauth(name("alice"), { permission_level{"alice"_n, name("first")} }, { second_priv_key });

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE( create_account, TESTER, validating_testers ) { try {
   TESTER chain;
   chain.create_account(name("joe"));
   chain.produce_block();

   // Verify account created properly
   const auto& joe_owner_authority = chain.template get<permission_object, by_owner>(boost::make_tuple(name("joe"), name("owner")));
   BOOST_TEST(joe_owner_authority.auth.threshold == 1u);
   BOOST_TEST(joe_owner_authority.auth.accounts.size() == 1u);
   BOOST_TEST(joe_owner_authority.auth.keys.size() == 1u);
   BOOST_TEST(joe_owner_authority.auth.keys[0].key.to_string({}) == chain.get_public_key(name("joe"), "owner").to_string({}));
   BOOST_TEST(joe_owner_authority.auth.keys[0].weight == 1u);

   const auto& joe_active_authority = chain.template get<permission_object, by_owner>(boost::make_tuple(name("joe"), name("active")));
   BOOST_TEST(joe_active_authority.auth.threshold == 1u);
   BOOST_TEST(joe_active_authority.auth.accounts.size() == 1u);
   BOOST_TEST(joe_active_authority.auth.keys.size() == 1u);
   BOOST_TEST(joe_active_authority.auth.keys[0].key.to_string({}) == chain.get_public_key(name("joe"), "active").to_string({}));
   BOOST_TEST(joe_active_authority.auth.keys[0].weight == 1u);

   // Create duplicate name
   BOOST_CHECK_EXCEPTION(chain.create_account(name("joe")), action_validate_exception,
                         fc_exception_message_is("Cannot create account named joe, as that name is already taken"));

   // Creating account with name more than 12 chars
   BOOST_CHECK_EXCEPTION(chain.create_account(name("aaaaaaaaaaaaa")), action_validate_exception,
                         fc_exception_message_is("account names can only be 12 chars long"));

   // Creating a new account with non-privileged account, should fail
   BOOST_CHECK_EXCEPTION(chain.create_account(name("dandy.joe"), name("joe"), false, false, false, false), action_validate_exception,
                         fc_exception_message_is("Only privileged accounts can create new accounts"));

   // Creating the same new account, this time with privileged account
   chain.set_code("joe"_n, vector<uint8_t>{});
   chain.set_privileged("joe"_n);
   chain.produce_block();

   // Creating account with sysio. prefix with privileged account
   chain.create_account(name("sysio.test1"), name("joe"));

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE( any_auth, TESTER, validating_testers ) { try {
   TESTER chain;
   chain.create_accounts( {name("alice"), name("bob")} );
   chain.produce_block();

   const auto spending_priv_key = chain.get_private_key(name("alice"), "spending");
   const auto spending_pub_key = spending_priv_key.get_public_key();
   const auto bob_spending_pub_key = spending_priv_key.get_public_key();

   chain.set_authority(name("alice"), name("spending"), authority{spending_pub_key}, name("active"));
   chain.set_authority(name("bob"), name("spending"), authority{bob_spending_pub_key}, name("active"));

   /// this should fail because spending is not active which is default for reqauth
   BOOST_REQUIRE_THROW( chain.push_reqauth(name("alice"), { permission_level{"alice"_n, name("spending")} }, { spending_priv_key }),
                        irrelevant_auth_exception );

   chain.produce_block();

   //test.push_reqauth( "alice"_n, { permission_level{"alice"_n,"spending"} }, { spending_priv_key });

   chain.link_authority( name("alice"), name("sysio"), name("sysio.any"), name("reqauth") );
   chain.link_authority( name("bob"), name("sysio"), name("sysio.any"), name("reqauth") );

   /// this should succeed because sysio::reqauth is linked to any permission
   chain.push_reqauth(name("alice"), { permission_level{"alice"_n, name("spending")} }, { spending_priv_key });

   /// this should fail because bob cannot authorize for alice, the permission given must be one-of alices
   BOOST_REQUIRE_THROW( chain.push_reqauth(name("alice"), { permission_level{"bob"_n, name("spending")} }, { spending_priv_key }),
                        missing_auth_exception );


   chain.produce_block();

} FC_LOG_AND_RETHROW() }

// This test does not apply to Savanna testing for now, as setup_policy::preactivate_feature_and_new_bios
// does not load up bios contract for setfinalizer
BOOST_AUTO_TEST_CASE( no_double_billing ) {
try {
   fc::temp_directory tempdir;
   validating_tester chain( tempdir, true );
   chain.execute_setup_policy( setup_policy::preactivate_feature_and_new_bios );

   chain.produce_block();

   account_name acc1 = "bill1"_n;
   account_name acc2 = "bill2"_n;
   account_name acc1a = "bill1a"_n;

   chain.create_account(acc1, config::system_account_name, false, false, false, false);
   chain.create_account(acc1a, config::system_account_name, false, false, false, false);
   chain.control->get_mutable_resource_limits_manager().set_account_limits(acc1, 1844, 50, 50, false); // just enough ram
   chain.control->get_mutable_resource_limits_manager().set_account_limits(acc1a, 50, 50, 50, false);
   chain.set_code(acc1, vector<uint8_t>{});
   chain.set_privileged(acc1);
   chain.produce_block();

   const chainbase::database &db = chain.control->db();

   using resource_object = sysio::chain::resource_limits::resource_object;
   using by_owner = sysio::chain::resource_limits::by_owner;

   auto create_acc = [&](account_name a) {

      signed_transaction trx;
      chain.set_transaction_headers(trx);

      authority owner_auth =  authority( chain.get_public_key( a, "owner" ) );

      vector<permission_level> pls = {};
      pls.push_back({acc1, config::sysio_payer_name});
      pls.push_back({acc1, name("active")});
      pls.push_back({acc1, name("owner")}); // same account but different permission names
      pls.push_back({acc1a, name("owner")});
      trx.actions.emplace_back( pls,
                                newaccount{
                                   .creator  = acc1,
                                   .name     = a,
                                   .owner    = owner_auth,
                                   .active   = authority( chain.get_public_key( a, "active" ) )
                                });

      chain.set_transaction_headers(trx);
      trx.sign( chain.get_private_key( acc1, "active" ), chain.get_chain_id()  );
      trx.sign( chain.get_private_key( acc1, "owner" ), chain.get_chain_id()  );
      trx.sign( chain.get_private_key( acc1a, "owner" ), chain.get_chain_id()  );
      return chain.push_transaction( trx );
   };

   create_acc(acc2);

   const auto &usage = db.get<resource_object,by_owner>(acc1);

   const auto &usage2 = db.get<resource_object,by_owner>(acc1a);

   BOOST_TEST(usage.cpu_usage.average() > 0U);
   BOOST_TEST(usage.net_usage.average() > 0U);
   // explicit payer only bills the one payer
   BOOST_TEST(usage2.cpu_usage.average() == 0U);
   BOOST_TEST(usage2.net_usage.average() == 0U);
   chain.produce_block();

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE( stricter_auth, TESTER, validating_testers ) {
try {
   TESTER chain;

   chain.produce_block();

   account_name acc1 = "acc1"_n;
   account_name acc2 = "acc2"_n;
   account_name acc3 = "acc3"_n;
   account_name acc4 = "acc4"_n;

   chain.create_account(acc1);
   chain.set_code(acc1, vector<uint8_t>{});
   chain.set_privileged(acc1);
   chain.produce_block();

   auto create_acc = [&](account_name a, account_name creator, int threshold) {

      signed_transaction trx;
      chain.set_transaction_headers(trx);

      authority invalid_auth = authority(threshold, {key_weight{chain.get_public_key( a, "owner" ), 1}}, {permission_level_weight{{creator, config::active_name}, 1}});

      vector<permission_level> pls;
      pls.push_back({creator, name("active")});
      trx.actions.emplace_back( pls,
                                newaccount{
                                   .creator  = creator,
                                   .name     = a,
                                   .owner    = authority( chain.get_public_key( a, "owner" ) ),
                                   .active   = invalid_auth//authority( chain.get_public_key( a, "active" ) ),
                                });

      chain.set_transaction_headers(trx);
      trx.sign( chain.get_private_key( creator, "active" ), chain.get_chain_id()  );
      return chain.push_transaction( trx );
   };

   try {
     create_acc(acc2, acc1, 0);
     BOOST_FAIL("threshold can't be zero");
   } catch (...) { }

   try {
     create_acc(acc4, acc1, 3);
     BOOST_FAIL("threshold can't be more than total weight");
   } catch (...) { }

   create_acc(acc3, acc1, 1);

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE( linkauth_special, TESTER, validating_testers ) { try {
   TESTER chain;

   const auto& tester_account = "tester"_n;
   std::vector<transaction_id_type> ids;

   chain.produce_block();
   chain.create_account("currency"_n);

   chain.produce_block();
   chain.create_account("tester"_n);
   chain.create_account("tester2"_n);
   chain.produce_block();

   chain.push_action(config::system_account_name, updateauth::get_name(), tester_account, fc::mutable_variant_object()
           ("account", "tester")
           ("permission", "first")
           ("parent", "active")
           ("auth",  authority(chain.get_public_key(tester_account, "first")))
   );

   auto validate_disallow = [&] (const char *type) {
      BOOST_REQUIRE_EXCEPTION(
         chain.push_action(config::system_account_name, linkauth::get_name(), tester_account, fc::mutable_variant_object()
               ("account", "tester")
               ("code", "sysio")
               ("type", type)
               ("requirement", "first")),
         action_validate_exception,
         fc_exception_message_is(std::string("Cannot link sysio::") + std::string(type) + std::string(" to a minimum permission"))
      );
   };

   validate_disallow("linkauth");
   validate_disallow("unlinkauth");
   validate_disallow("deleteauth");
   validate_disallow("updateauth");

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE( delete_auth, TESTER, validating_testers ) { try {
   TESTER chain;

   const auto& tester_account = "tester"_n;

   chain.produce_block();
   chain.create_account("sysio.token"_n);
   chain.produce_block();

   chain.set_code("sysio.token"_n, test_contracts::sysio_token_wasm());
   chain.set_abi("sysio.token"_n, test_contracts::sysio_token_abi());
   chain.set_privileged("sysio.token"_n);

   chain.produce_block();
   chain.create_account("tester"_n);
   chain.create_account("tester2"_n);
   chain.produce_block();

   transaction_trace_ptr trace;

   // can't delete auth because it doesn't exist
   BOOST_REQUIRE_EXCEPTION(
   trace = chain.push_action(config::system_account_name, deleteauth::get_name(), tester_account, fc::mutable_variant_object()
           ("account", "tester")
           ("permission", "first")),
   permission_query_exception,
   [] (const permission_query_exception &e)->bool {
      expect_assert_message(e, "permission_query_exception: Permission Query Exception\nFailed to retrieve permission");
      return true;
   });

   // update auth
   chain.push_action(config::system_account_name, updateauth::get_name(), tester_account, fc::mutable_variant_object()
           ("account", "tester")
           ("permission", "first")
           ("parent", "active")
           ("auth",  authority(chain.get_public_key(tester_account, "first")))
   );

   // link auth
   chain.push_action(config::system_account_name, linkauth::get_name(), tester_account, fc::mutable_variant_object()
           ("account", "tester")
           ("code", "sysio.token")
           ("type", "transfer")
           ("requirement", "first"));

   // create CUR token
   chain.produce_block();
   chain.push_action("sysio.token"_n, "create"_n, "sysio.token"_n, mutable_variant_object()
           ("issuer", "sysio.token" )
           ("maximum_supply", "9000000.0000 CUR" )
   );

   // issue to account "sysio.token"
   chain.push_action("sysio.token"_n, name("issue"), "sysio.token"_n, fc::mutable_variant_object()
           ("to",       "sysio.token")
           ("quantity", "1000000.0000 CUR")
           ("memo", "for stuff")
   );

   // transfer from sysio.token to tester
   trace = chain.push_action("sysio.token"_n, name("transfer"), "sysio.token"_n, fc::mutable_variant_object()
       ("from", "sysio.token")
       ("to", "tester")
       ("quantity", "100.0000 CUR")
       ("memo", "hi" )
   );

   chain.produce_block();

   auto liquid_balance = chain.get_currency_balance("sysio.token"_n, symbol(SY(4,CUR)), "sysio.token"_n);
   BOOST_REQUIRE_EQUAL(asset::from_string("999900.0000 CUR"), liquid_balance);
   liquid_balance = chain.get_currency_balance("sysio.token"_n, symbol(SY(4,CUR)), "tester"_n);
   BOOST_REQUIRE_EQUAL(asset::from_string("100.0000 CUR"), liquid_balance);

   trace = chain.push_action("sysio.token"_n, name("transfer"),
      vector<permission_level>{{"tester"_n, config::sysio_payer_name},{"tester"_n, config::active_name}},
      fc::mutable_variant_object()
       ("from", "tester")
       ("to", "tester2")
       ("quantity", "1.0000 CUR")
       ("memo", "hi" )
   );

   liquid_balance = chain.get_currency_balance("sysio.token"_n, symbol(SY(4,CUR)), "sysio.token"_n);
   BOOST_REQUIRE_EQUAL(asset::from_string("999900.0000 CUR"), liquid_balance);
   liquid_balance = chain.get_currency_balance("sysio.token"_n, symbol(SY(4,CUR)), "tester"_n);
   BOOST_REQUIRE_EQUAL(asset::from_string("99.0000 CUR"), liquid_balance);
   liquid_balance = chain.get_currency_balance("sysio.token"_n, symbol(SY(4,CUR)), "tester2"_n);
   BOOST_REQUIRE_EQUAL(asset::from_string("1.0000 CUR"), liquid_balance);

   // can't delete auth because it's linked
   BOOST_REQUIRE_EXCEPTION(
   trace = chain.push_action(config::system_account_name, deleteauth::get_name(), tester_account, fc::mutable_variant_object()
           ("account", "tester")
           ("permission", "first")),
   action_validate_exception,
   [] (const action_validate_exception &e)->bool {
      expect_assert_message(e, "action_validate_exception: message validation exception\nCannot delete a linked authority");
      return true;
   });

   // unlink auth
   trace = chain.push_action(config::system_account_name, unlinkauth::get_name(), tester_account, fc::mutable_variant_object()
           ("account", "tester")
           ("code", "sysio.token")
           ("type", "transfer"));

   // delete auth
   trace = chain.push_action(config::system_account_name, deleteauth::get_name(), tester_account, fc::mutable_variant_object()
           ("account", "tester")
           ("permission", "first"));

   chain.produce_block();;

   trace = chain.push_action("sysio.token"_n, name("transfer"), "tester"_n, fc::mutable_variant_object()
       ("from", "tester")
       ("to", "tester2")
       ("quantity", "3.0000 CUR")
       ("memo", "hi" )
   );

   chain.produce_block();

   liquid_balance = chain.get_currency_balance("sysio.token"_n, symbol(SY(4,CUR)), "tester"_n);
   BOOST_REQUIRE_EQUAL(asset::from_string("96.0000 CUR"), liquid_balance);
   liquid_balance = chain.get_currency_balance("sysio.token"_n, symbol(SY(4,CUR)), "tester2"_n);
   BOOST_REQUIRE_EQUAL(asset::from_string("4.0000 CUR"), liquid_balance);

} FC_LOG_AND_RETHROW() }/// delete_auth

// heap_size drives the per-key RAM charge, and one of its branches cannot be reached through any
// consensus path: BLS keys are rejected wherever a permission is created, so no authority can ever
// hold one. Exercise the helper directly so every alternative is covered anyway -- a regression
// returning zero for a heap-backed payload would otherwise leave every account-level test green.
BOOST_AUTO_TEST_CASE( key_heap_size_covers_every_alternative ) { try {
   using kt = private_key_type::key_type;

   auto heap_of = []( const public_key_type& pk ) {
      return heap_size( shared_key_weight( key_weight{ pk, 1 } ).key );
   };

   // The fixed-size alternatives keep their bytes inside the variant and add nothing.
   for( auto type : { kt::k1, kt::r1, kt::em, kt::ed } ) {
      BOOST_TEST( heap_of( private_key_type::generate( type ).get_public_key() ) == 0u );
   }

   // Exact sizes from the wire formats, not from the constants under test: shared_cow_string::impl
   // is a reference count and a size ahead of the data, so 8, and a BLS key serializes to 96.
   constexpr size_t string_header = 8;
   constexpr size_t bls_serialized_size = 96;

   const auto bls_pub = private_key_type::generate( kt::bls ).get_public_key();
   BOOST_TEST( bls_pub.get<fc::crypto::bls::public_key_shim>().serialize().size() == bls_serialized_size );
   BOOST_TEST( heap_of( bls_pub ) == string_header + bls_serialized_size );

   // WebAuthn stores its packed form the same way: 33 key + 1 user_presence + 1 varint + rpid.
   fc::crypto::r1::public_key_data kd{};
   kd[0] = 0x02;
   constexpr size_t rpid_len = 20; // one varint byte covers any length below 128
   const std::string rpid( rpid_len, 'a' );
   const public_key_type wa( public_key_type::storage_type(
      fc::crypto::webauthn::public_key(
         kd, fc::crypto::webauthn::public_key::user_presence_t::USER_PRESENCE_PRESENT, rpid ) ) );
   BOOST_TEST( heap_of( wa ) == string_header + 33u + 1u + 1u + rpid_len );

   // Pins the constant the two branches above share, rather than letting it cancel out.
   static_assert( shared_string_header_billable_size == string_header,
                  "shared_string_header_billable_size changed; this alters RAM billing for every "
                  "authority holding a WebAuthn or BLS key" );
} FC_LOG_AND_RETHROW() }

// check_deleteauth_authorization reports its own action name. The assert text was copied from
// check_updateauth_authorization and named updateauth, which misidentifies the failing action --
// especially in a transaction carrying both. Reaching this path needs a same-account authority
// that does not satisfy the permission being deleted, which no other delete_auth case produces:
// the existing ones cover a missing permission, a linked permission, and success.
BOOST_AUTO_TEST_CASE( deleteauth_error_names_deleteauth ) { try {
   validating_tester chain;
   chain.create_accounts( {"alice"_n} );
   chain.produce_block();

   // Two siblings under active. Neither is an ancestor of the other, so neither satisfies the other.
   chain.set_authority( "alice"_n, "perma"_n, authority( chain.get_public_key( "alice"_n, "perma" ) ),
                        config::active_name );
   chain.set_authority( "alice"_n, "permb"_n, authority( chain.get_public_key( "alice"_n, "permb" ) ),
                        config::active_name );
   chain.produce_block();

   BOOST_CHECK_EXCEPTION(
      chain.delete_authority( "alice"_n, "permb"_n,
                              { permission_level{"alice"_n, "perma"_n} },
                              { chain.get_private_key( "alice"_n, "perma" ) } ),
      irrelevant_auth_exception,
      fc_exception_message_starts_with( "deleteauth action declares irrelevant authority" ) );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( authority_without_waits ) { try {
   // Verify that authority without waits validates and works correctly
   validating_tester chain;
   auto key = chain.get_public_key("test"_n, "active");
   authority auth(key);
   BOOST_REQUIRE_EQUAL(auth.threshold, 1u);
   BOOST_REQUIRE_EQUAL(auth.keys.size(), 1u);
   BOOST_REQUIRE_EQUAL(auth.accounts.size(), 0u);
   BOOST_REQUIRE(validate(auth));

   // Multi-key authority
   auto key2 = chain.get_public_key("test"_n, "owner");
   authority multi_auth(2, {{key, 1}, {key2, 1}});
   multi_auth.sort_fields();
   BOOST_REQUIRE(validate(multi_auth));

   // Authority with accounts
   authority acct_auth(permission_level{"test"_n, "active"_n});
   BOOST_REQUIRE(validate(acct_auth));
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( authority_threshold_not_lowered ) { try {
   // Verify that authority threshold is not silently lowered.
   // With wait_weight removed, an authority with threshold 2
   // cannot be satisfied by a single key of weight 1.
   validating_tester chain;
   chain.create_accounts( {"alice"_n} );
   chain.produce_block();

   auto key = chain.get_public_key("alice"_n, "test");
   // Set an authority with threshold 2 but only one key with weight 1
   // This should fail validation since total weight (1) < threshold (2)
   BOOST_REQUIRE_THROW(
      chain.push_action(config::system_account_name, updateauth::get_name(), "alice"_n, fc::mutable_variant_object()
              ("account", "alice")
              ("permission", "test1")
              ("parent", "active")
              ("auth", authority(2, {{key, 1}}))
      ),
      action_validate_exception
   );

   // With threshold matching available weight, it should succeed
   chain.push_action(config::system_account_name, updateauth::get_name(), "alice"_n, fc::mutable_variant_object()
           ("account", "alice")
           ("permission", "test1")
           ("parent", "active")
           ("auth", authority(1, {{key, 1}}))
   );
} FC_LOG_AND_RETHROW() }

/// Session-key topology: a code-only parent permission over a key-only child.
///
///   alice@sessgate  (parent active) -- threshold 1, accounts [{sessmgr, sysio.code}], NO keys
///   alice@session   (parent sessgate) -- threshold 1, keys [session key], NO code entry
///
/// The contract's seat sits in the parent, so the session key cannot evict it: updateauth on a
/// permission requires satisfying that permission, and a child never satisfies its parent. The
/// reaper meanwhile satisfies every descendant of sessgate, because permission_object::satisfies
/// walks up the target's ancestry.
///
/// Putting the key and the code seat in the SAME permission instead is unsafe -- a permission
/// satisfies itself, so the key could rewrite that authority and drop the code seat while the
/// linkauth survived, leaving the contract unable to clean up.
///
/// These cases drive the native auth actions, which take the `special_case` branch of
/// authorization_manager::check_authorization rather than the linked-permission lookup that every
/// other sysio.code test in the tree exercises. `provided_permissions` is passed exactly as
/// apply_context::execute_inline builds it: `{{receiver, sysio.code}}`.
namespace {

constexpr auto code_parent = "sessgate"_n;
constexpr auto key_child   = "session"_n;

/// Build the code-only parent and key-only child on alice, returning the child's public key.
public_key_type setup_session_topology( validating_tester& chain, account_name grantee ) {
   const authority gate_auth( 1, {}, {{{grantee, config::sysio_code_name}, 1}} );
   chain.set_authority( "alice"_n, code_parent, gate_auth, config::active_name );

   const auto session_pub_key = chain.get_public_key( "alice"_n, "session" );
   const authority session_auth( 1, {{session_pub_key, 1}}, {} );
   chain.set_authority( "alice"_n, key_child, session_auth, code_parent );
   chain.produce_block();
   return session_pub_key;
}

} // anonymous namespace

BOOST_AUTO_TEST_CASE( code_parent_satisfies_child_deleteauth ) { try {
   validating_tester chain;
   chain.create_accounts( {"alice"_n, "sessmgr"_n, "mallory"_n} );
   chain.produce_block();
   setup_session_topology( chain, "sessmgr"_n );

   const auto& authmgr = chain.control->get_authorization_manager();
   // The reaper declares the parent, which satisfies the child being deleted.
   const action del{ {{"alice"_n, code_parent}}, deleteauth{"alice"_n, key_child} };

   // sessmgr's sysio.code seat is the only weight in the parent, so the delete authorizes with no
   // signing key at all.
   BOOST_CHECK_NO_THROW( authmgr.check_authorization( {del}, {}, {{"sessmgr"_n, config::sysio_code_name}} ) );

   // Without that seat presented, nothing reaches the parent's threshold.
   BOOST_CHECK_THROW( authmgr.check_authorization( {del}, {}, {} ), unsatisfied_authorization );

   // A different contract's sysio.code is not the seat alice granted.
   BOOST_CHECK_THROW( authmgr.check_authorization( {del}, {}, {{"mallory"_n, config::sysio_code_name}} ),
                      unsatisfied_authorization );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( code_parent_satisfies_child_updateauth ) { try {
   validating_tester chain;
   chain.create_accounts( {"alice"_n, "sessmgr"_n} );
   chain.produce_block();
   setup_session_topology( chain, "sessmgr"_n );

   const auto& authmgr = chain.control->get_authorization_manager();

   // Rotating the child's key is the positive updateauth path: the parent satisfies the child, and
   // the sysio.code seat carries the parent.
   const action rotate{ {{"alice"_n, code_parent}},
                        updateauth{ .account    = "alice"_n,
                                    .permission = key_child,
                                    .parent     = code_parent,
                                    .auth       = authority( chain.get_public_key( "alice"_n, "rotated" ) ) } };
   BOOST_CHECK_NO_THROW( authmgr.check_authorization( {rotate}, {}, {{"sessmgr"_n, config::sysio_code_name}} ) );
   BOOST_CHECK_THROW( authmgr.check_authorization( {rotate}, {}, {} ), unsatisfied_authorization );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( session_key_cannot_reach_code_parent ) { try {
   validating_tester chain;
   chain.create_accounts( {"alice"_n, "sessmgr"_n} );
   chain.produce_block();
   setup_session_topology( chain, "sessmgr"_n );

   const auto& authmgr = chain.control->get_authorization_manager();
   const flat_set<public_key_type> session_key{ chain.get_public_key( "alice"_n, "session" ) };

   // The whole point of the split: the child cannot rewrite the parent, so it cannot evict the
   // contract's seat and strand its own cleanup.
   const action evict{ {{"alice"_n, key_child}},
                       updateauth{ .account    = "alice"_n,
                                   .permission = code_parent,
                                   .parent     = config::active_name,
                                   .auth       = authority( chain.get_public_key( "alice"_n, "attacker" ) ) } };
   BOOST_CHECK_THROW( authmgr.check_authorization( {evict}, session_key ), irrelevant_auth_exception );

   // Nor delete it outright.
   const action drop{ {{"alice"_n, key_child}}, deleteauth{"alice"_n, code_parent} };
   BOOST_CHECK_THROW( authmgr.check_authorization( {drop}, session_key ), irrelevant_auth_exception );

   // And still nothing reaching active, which is the parent of the gate.
   const action to_active{ {{"alice"_n, key_child}}, deleteauth{"alice"_n, config::active_name} };
   BOOST_CHECK_THROW( authmgr.check_authorization( {to_active}, session_key ), irrelevant_auth_exception );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( code_parent_satisfies_child_unlinkauth ) { try {
   validating_tester chain;
   chain.create_accounts( {"alice"_n, "sessmgr"_n} );
   chain.produce_block();
   setup_session_topology( chain, "sessmgr"_n );

   chain.link_authority( "alice"_n, "sysio"_n, key_child, "reqauth"_n );
   chain.produce_block();

   const auto& authmgr = chain.control->get_authorization_manager();

   // deleteauth refuses while a link survives, so cleanup must unlink first -- and that action has
   // to authorize by the same route.
   const action unlink{ {{"alice"_n, code_parent}}, unlinkauth{"alice"_n, "sysio"_n, "reqauth"_n} };
   BOOST_CHECK_NO_THROW( authmgr.check_authorization( {unlink}, {}, {{"sessmgr"_n, config::sysio_code_name}} ) );
   BOOST_CHECK_THROW( authmgr.check_authorization( {unlink}, {}, {} ), unsatisfied_authorization );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( unlinked_child_cannot_authorize_linked_actions ) { try {
   validating_tester chain;
   chain.create_accounts( {"alice"_n, "sessmgr"_n} );
   chain.produce_block();
   setup_session_topology( chain, "sessmgr"_n );

   const auto session_priv_key = chain.get_private_key( "alice"_n, "session" );

   // Narrow property: with no link, the minimum permission for an ordinary action defaults to
   // active, and a child of active does not satisfy active. This is NOT a claim that the child is
   // inert -- the native auth actions are special-cased and reach it with no link at all, which
   // is why it can still rotate its own key below.
   BOOST_CHECK_THROW( chain.push_reqauth( "alice"_n, {permission_level{"alice"_n, key_child}}, {session_priv_key} ),
                      irrelevant_auth_exception );

   // Unlinked, and still able to act on itself.
   const auto& authmgr = chain.control->get_authorization_manager();
   const action self_rotate{ {{"alice"_n, key_child}},
                             updateauth{ .account    = "alice"_n,
                                         .permission = key_child,
                                         .parent     = code_parent,
                                         .auth       = authority( chain.get_public_key( "alice"_n, "rotated" ) ) } };
   BOOST_CHECK_NO_THROW( authmgr.check_authorization( {self_rotate},
                                                      {chain.get_public_key( "alice"_n, "session" )} ) );

   // linkauth is what lets it authorize the action it names.
   chain.link_authority( "alice"_n, "sysio"_n, key_child, "reqauth"_n );
   chain.produce_block();
   chain.push_reqauth( "alice"_n, {permission_level{"alice"_n, key_child}}, {session_priv_key} );
} FC_LOG_AND_RETHROW() }

// producer_plugin blames the accounts a failed trx names only when auth_verified says the chain
// confirmed they authorized it. Otherwise naming a victim on a trx one cannot sign throttles the
// victim, since the authorization list is attacker-chosen up to that point.
BOOST_FIXTURE_TEST_CASE( auth_verified_tracks_authorization, validating_tester ) { try {
   create_accounts( {"alice"_n} );
   produce_block();
   set_authority( "alice"_n, "perma"_n, authority( get_public_key( "alice"_n, "perma" ) ), config::active_name );
   set_authority( "alice"_n, "permb"_n, authority( get_public_key( "alice"_n, "permb" ) ), config::active_name );
   set_authority( "alice"_n, "permc"_n, authority( get_public_key( "alice"_n, "permc" ) ), "perma"_n );
   produce_block();
   // Linked, so deleting permc fails in apply rather than in check_authorization.
   push_action( config::system_account_name, "linkauth"_n, "alice"_n, fc::mutable_variant_object()
                   ("account", "alice")("code", "sysio")("type", "reqauth")("requirement", "permc") );
   produce_block();

   // Mirrors base_tester::push_transaction but keeps the metadata so the flag can be read, and can
   // re-push the same metadata to model a retry out of the unapplied queue.
   auto push = [&]( const transaction_metadata_ptr& meta ) {
      if( !control->is_building_block() )
         _start_block( control->head().block_time() + fc::microseconds(config::block_interval_us) );
      return control->push_transaction( meta, fc::time_point::maximum(), fc::microseconds::maximum() );
   };
   auto deleteauth_trx = [&]( permission_name declared, permission_name target, bool sign ) {
      signed_transaction trx;
      trx.actions.emplace_back( vector<permission_level>{{"alice"_n, declared}}, deleteauth{ "alice"_n, target } );
      set_transaction_headers( trx );
      if( sign )
         trx.sign( get_private_key( "alice"_n, declared.to_string() ), control->get_chain_id() );
      auto ptrx = std::make_shared<packed_transaction>( trx, packed_transaction::compression_type::none );
      return transaction_metadata::start_recover_keys( ptrx, control->get_thread_pool(), control->get_chain_id(),
                                                       fc::microseconds::maximum(),
                                                       transaction_metadata::trx_type::input ).get();
   };

   // Declares alice@active but carries no signature: authorization fails, so alice is not blamed.
   {
      auto meta  = deleteauth_trx( config::active_name, "permb"_n, false );
      auto trace = push( meta );
      BOOST_REQUIRE( trace->except );
      BOOST_TEST( trace->except->code() == unsatisfied_authorization::code_value );
      BOOST_TEST( !meta->auth_verified );
   }

   // Properly signed and successful.
   {
      auto meta  = deleteauth_trx( config::active_name, "permb"_n, true );
      auto trace = push( meta );
      BOOST_REQUIRE( !trace->except );
      BOOST_TEST( meta->auth_verified );
   }

   // Authorization passes and execution then fails. This is what the failure limiter is for, so the
   // flag must stay set.
   auto meta = deleteauth_trx( "perma"_n, "permc"_n, true );
   {
      auto trace = push( meta );
      BOOST_REQUIRE( trace->except );
      BOOST_TEST( trace->except->code() == action_validate_exception::code_value );
      BOOST_TEST( meta->auth_verified );
   }

   // Retried out of the unapplied queue after perma was re-keyed: the recovered key no longer
   // satisfies the permission, so the earlier verdict must not carry over. A failed trx leaves no
   // dedup record, so the same metadata can be pushed again.
   produce_block();
   set_authority( "alice"_n, "perma"_n, authority( get_public_key( "alice"_n, "rekeyed" ) ), config::active_name );
   produce_block();
   {
      auto trace = push( meta );
      BOOST_REQUIRE( trace->except );
      BOOST_TEST( trace->except->code() == unsatisfied_authorization::code_value );
      BOOST_TEST( !meta->auth_verified );
   }
} FC_LOG_AND_RETHROW() }

namespace {
/// Enough keys that an error message does not list them all.
constexpr uint32_t many_keys = 64;

/// Longest error text for a failure that involves two lists of many_keys keys, with everything a transaction push adds
/// to it.
constexpr size_t max_error_size = 6000;

flat_set<public_key_type> make_key_set( uint32_t count ) {
   flat_set<public_key_type> keys;
   for( uint32_t i = 0; i < count; ++i )
      keys.insert( base_tester::get_public_key( "manykeys"_n, std::to_string(i) ) );
   return keys;
}

/// An authority that holds @p count keys of weight 1.
authority make_key_authority( uint32_t threshold, uint32_t count ) {
   authority auth( threshold, {} );
   for( const public_key_type& key : make_key_set( count ) )
      auth.keys.push_back( key_weight{key, 1} );
   return auth;
}

/// Accepts an exception whose text has each of @p expected and at most max_error_size characters.
auto has_text( std::vector<std::string> expected ) {
   return [expected = std::move(expected)]( const fc::exception& e ) {
      const std::string text = e.to_detail_string();
      BOOST_TEST_CONTEXT( text ) {
         for( const std::string& part : expected )
            BOOST_TEST( text.find( part ) != std::string::npos, "missing: " << part );
         BOOST_TEST( text.size() <= max_error_size );
      }
      return true;
   };
}
} // anonymous namespace

// A failed authorization check lists the keys and permissions provided, and counts those past the limit of a list.
BOOST_FIXTURE_TEST_CASE( authorization_errors_limit_lists, validating_tester ) { try {
   create_accounts( {"alice"_n, "bob"_n} );
   produce_block();

   const authorization_manager& manager = control->get_authorization_manager();
   const vector<action> actions{ action( {{"alice"_n, config::active_name}}, "alice"_n, "act"_n, bytes{} ) };
   const flat_set<permission_level> permissions{ {"bob"_n, config::active_name}, {"bob"_n, config::owner_name} };

   for( const uint32_t count : {2u, many_keys} ) {
      BOOST_TEST_CONTEXT( count << " keys" ) {
         const flat_set<public_key_type> others = make_key_set( count );
         flat_set<public_key_type> with_alice = others;
         with_alice.insert( get_public_key( "alice"_n, "active" ) );

         // Neither list of two has more than the message shows.
         const std::string keys = fc::json::to_limited_log_string( others );
         BOOST_TEST( keys.ends_with( " more" ) == ( count == many_keys ) );
         const std::string provided = R"(provided permissions ["bob@active","bob@owner"], provided keys )" + keys;

         BOOST_CHECK_EXCEPTION( manager.check_authorization( actions, others, permissions ), unsatisfied_authorization,
                                has_text( {"but does not have signatures for it, " + provided} ) );
         BOOST_CHECK_EXCEPTION( manager.check_authorization( actions, with_alice ), tx_irrelevant_sig,
                                has_text( {"transaction bears irrelevant signatures from these keys: " + keys} ) );
         BOOST_CHECK_EXCEPTION( manager.check_authorization( "alice"_n, config::active_name, others, permissions ),
                                unsatisfied_authorization, has_text( {"was not satisfied, " + provided} ) );
         BOOST_CHECK_EXCEPTION( manager.check_authorization( "alice"_n, config::active_name, with_alice ),
                                tx_irrelevant_sig, has_text( {"irrelevant keys provided: " + keys} ) );
      }
   }
} FC_LOG_AND_RETHROW() }

// A rejected updateauth and a failed newaccount show the authorities as JSON, and count the keys past the limit of a
// list.
BOOST_FIXTURE_TEST_CASE( authority_errors_limit_lists, validating_tester ) { try {
   create_account( "alice"_n );
   produce_block();

   for( const uint32_t count : {2u, many_keys} ) {
      BOOST_TEST_CONTEXT( count << " keys" ) {
         const authority reachable   = make_key_authority( 1, count );
         const authority unreachable = make_key_authority( count + 1, count );
         const auto shown = []( const authority& auth ) {
            return fmt::format( R"({{"threshold":{},"keys":{},"accounts":[]}})", auth.threshold,
                                fc::json::to_limited_log_string( auth.keys ) );
         };
         // An authority within the limit reads as its own JSON does.
         if( count < many_keys )
            BOOST_TEST( shown( reachable ) == fc::json::to_string( reachable, fc::time_point::maximum() ) );

         BOOST_CHECK_EXCEPTION( set_authority( "alice"_n, config::active_name, unreachable, config::owner_name ),
                                action_validate_exception, has_text( {"Invalid authority: " + shown( unreachable )} ) );

         signed_transaction trx;
         trx.actions.emplace_back( vector<permission_level>{{config::system_account_name, config::active_name}},
                                   newaccount{ .creator = config::system_account_name,
                                               .name    = "alice"_n,
                                               .owner   = reachable,
                                               .active  = reachable } );
         set_transaction_headers( trx );
         trx.sign( get_private_key( config::system_account_name, "active" ), control->get_chain_id() );
         BOOST_CHECK_EXCEPTION( push_transaction( trx ), account_name_exists_exception,
                                has_text( {R"(create {"creator":"sysio","name":"alice","owner":)" + shown( reachable ) +
                                           R"(,"active":)" + shown( reachable ) + "}"} ) );
         produce_block();
      }
   }
} FC_LOG_AND_RETHROW() }

// An authority takes WebAuthn keys in ascending order of their bytes.
BOOST_FIXTURE_TEST_CASE( webauthn_keys_sort_by_byte_value, validating_tester ) { try {
   create_account( "alice"_n );
   produce_block();

   const auto make_key = []( uint8_t byte ) {
      fc::crypto::r1::public_key_data point{};
      point[0] = 0x02;
      point[1] = static_cast<char>(byte);
      return public_key_type( public_key_type::storage_type( fc::crypto::webauthn::public_key(
         point, fc::crypto::webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "wire.network" ) ) );
   };
   const key_weight low{ make_key( 0x7f ), 1 };
   const key_weight high{ make_key( 0x80 ), 1 };

   BOOST_CHECK_THROW( set_authority( "alice"_n, "session"_n, authority( 1, {high, low} ), config::active_name ),
                      action_validate_exception );
   set_authority( "alice"_n, "session"_n, authority( 1, {low, high} ), config::active_name );
   produce_block();
   const permission_object& stored = control->get_authorization_manager().get_permission( {"alice"_n, "session"_n} );
   BOOST_CHECK( stored.auth.to_authority() == authority( 1, {low, high} ) );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_SUITE_END()
