#include <sysio/chain/abi_serializer.hpp>
#include <sysio/chain/account_object.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <sysio/testing/tester.hpp>

#include <fc/variant_object.hpp>

#include <boost/test/unit_test.hpp>

#include <contracts.hpp>
#include <test_contracts.hpp>

#include "fork_test_utilities.hpp"
#include "kv_write_driver.hpp"
#include "test_utils.hpp"

#include <fmt/format.h>

using namespace sysio::chain;
using namespace sysio::testing;
using namespace std::literals;

BOOST_AUTO_TEST_SUITE(protocol_feature_tests)

/// Default feature specifications are complete JSON files, reusable on restart without leftover siblings.
BOOST_AUTO_TEST_CASE(default_feature_files_round_trip) {
   fc::temp_directory directory;
   const auto path = directory.path() / "features";
   const auto initial = initialize_protocol_features(path);
   BOOST_REQUIRE_GT(initial.size(), 0u);
   BOOST_CHECK_EQUAL(std::distance(std::filesystem::directory_iterator(path),
                                   std::filesystem::directory_iterator()), initial.size());
   for (const auto& entry : std::filesystem::directory_iterator(path)) {
      BOOST_CHECK(entry.path().filename().string().starts_with("BUILTIN-"));
      BOOST_CHECK(entry.path().extension() == ".json");
      BOOST_CHECK_NO_THROW(fc::json::from_file(entry.path()));
   }
   const auto restored = initialize_protocol_features(path, false);
   BOOST_CHECK_EQUAL(restored.size(), initial.size());
   for (const auto& [codename, spec] : builtin_protocol_feature_codenames)
      BOOST_CHECK(restored.get_builtin_digest(codename) == initial.get_builtin_digest(codename));
}

namespace {

constexpr std::string_view default_roa_net_cpu_weight = "1.0000 SYS";
constexpr std::string_view zero_roa_weight            = "0.0000 SYS";
/// ROA RAM weight that covers deploying the ram_restrictions_test contract.
constexpr std::string_view ram_restrictions_contract_ram_weight = "0.1200 SYS";
constexpr int64_t          temporary_contract_roa_ram_units = 10000; // 1.0000 SYS
constexpr uint32_t         ram_limit_probe_data_len = base_tester::bytes_per_unit + 1;

/**
 * Return the smallest ROA RAM asset that covers a concrete byte count.
 */
asset roa_ram_weight_for_bytes(uint64_t ram_bytes) {
   const auto units = (ram_bytes + base_tester::bytes_per_unit - 1) / base_tester::bytes_per_unit;
   return asset(static_cast<int64_t>(units), symbol(CORE_SYMBOL));
}

/**
 * Return the temporary ROA RAM asset used while loading test contracts.
 */
asset temporary_contract_roa_ram_weight() {
   return asset(temporary_contract_roa_ram_units, symbol(CORE_SYMBOL));
}

/**
 * Trim the temporary contract-load RAM grant down to the account's current usage above its base RAM gift.
 */
void reduce_contract_roa_ram_to_current_usage(tester& c, account_name owner) {
   const auto current_ram_usage = c.control->get_resource_limits_manager().get_account_ram_usage(owner);
   BOOST_REQUIRE_GT(current_ram_usage, base_tester::newaccount_ram);

   const auto target_ram_weight = roa_ram_weight_for_bytes(current_ram_usage - base_tester::newaccount_ram);
   const auto temporary_ram_weight = temporary_contract_roa_ram_weight();
   BOOST_REQUIRE_GT(temporary_ram_weight.get_amount(), target_ram_weight.get_amount());

   c.reduce_roa_policy(c.NODE_DADDY, owner, std::string(zero_roa_weight), std::string(zero_roa_weight),
                       (temporary_ram_weight - target_ram_weight).to_string(), 0);
}

} // namespace

BOOST_AUTO_TEST_CASE( activate_protocol_feature ) try {
   tester c( setup_policy::none );
   const auto& pfm = c.control->get_protocol_feature_manager();

   auto d = pfm.get_builtin_digest( builtin_protocol_feature_t::reserved_first_protocol_feature );
   BOOST_REQUIRE( d );

   c.produce_block();

   BOOST_CHECK( !c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_first_protocol_feature ) );

   // The latest bios contract can be set in WIRE without any preactivation steps
   c.set_bios_contract();
   c.produce_block();

   BOOST_CHECK_EXCEPTION( c.push_action( config::system_account_name, "reqactivated"_n, config::system_account_name,
                                          mutable_variant_object()("feature_digest",  *d) ),
                           sysio_assert_message_exception,
                           sysio_assert_message_is( "protocol feature is not activated" )
   );

   c.preactivate_protocol_features( {*d} );
   c.produce_blocks(2);

   BOOST_CHECK( c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_first_protocol_feature ) );

   c.push_action( config::system_account_name, "reqactivated"_n, config::system_account_name, mutable_variant_object()
      ("feature_digest",  *d )
   );

   c.produce_block();

   // Ensure validator node accepts the blockchain

   tester c2(setup_policy::none, db_read_mode::HEAD);
   push_blocks( c, c2 );

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE( activate_and_restart ) try {
   tester c( setup_policy::none );
   const auto& pfm = c.control->get_protocol_feature_manager();

   auto pfs = pfm.get_protocol_feature_set(); // make copy of protocol feature set

   auto d = pfm.get_builtin_digest( builtin_protocol_feature_t::reserved_first_protocol_feature );
   BOOST_REQUIRE( d );

   BOOST_CHECK( !c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_first_protocol_feature ) );

   // Activate
   c.schedule_protocol_features_wo_preactivation({ *d });
   c.produce_block();

   auto head_block_num = c.head().block_num();

   BOOST_CHECK( c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_first_protocol_feature ) );

   c.close();
   c.open( std::move( pfs ) );

   BOOST_CHECK_EQUAL( head_block_num, c.head().block_num() );

   BOOST_CHECK( c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_first_protocol_feature ) );

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE( double_preactivation ) try {
   tester c( setup_policy::preactivate_feature_and_new_bios );
   const auto& pfm = c.control->get_protocol_feature_manager();

   auto d = pfm.get_builtin_digest( builtin_protocol_feature_t::reserved_first_protocol_feature );
   BOOST_REQUIRE( d );

   c.push_action( config::system_account_name, "activate"_n, config::system_account_name,
                  fc::mutable_variant_object()("feature_digest", *d), 10 );

   std::string expected_error_msg("protocol feature with digest '");
   {
      fc::variant v;
      to_variant( *d, v );
      expected_error_msg += v.get_string();
      expected_error_msg += "' is already pre-activated";
   }

   BOOST_CHECK_EXCEPTION(  c.push_action( config::system_account_name, "activate"_n, config::system_account_name,
                                          fc::mutable_variant_object()("feature_digest", *d), 20 ),
                           protocol_feature_exception,
                           fc_exception_message_is( expected_error_msg )
   );

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE( double_activation ) try {
   tester c( setup_policy::preactivate_feature_and_new_bios );
   const auto& pfm = c.control->get_protocol_feature_manager();

   auto d = pfm.get_builtin_digest( builtin_protocol_feature_t::reserved_first_protocol_feature );
   BOOST_REQUIRE( d );

   BOOST_CHECK( !c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_first_protocol_feature ) );

   c.preactivate_protocol_features( {*d} );

   BOOST_CHECK( !c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_first_protocol_feature ) );

   c.schedule_protocol_features_wo_preactivation( {*d} );

   // _start_block concatenates the wo-preactivation list onto the preactivated list,
   // producing a duplicate digest. check_protocol_features now detects the duplicate
   // earlier (by dedup on its own activation-list scan) rather than at start_block's
   // preactivation-map check. Both paths reject; this one is just earlier and more specific.
   BOOST_CHECK_EXCEPTION(  c.produce_block();,
                           protocol_feature_exception,
                           fc_exception_message_contains( "appears more than once in the activation list" )
   );

   c.protocol_features_to_be_activated_wo_preactivation.clear();

   BOOST_CHECK( !c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_first_protocol_feature ) );

   c.produce_block();

   BOOST_CHECK( c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_first_protocol_feature ) );

   c.produce_block();

   BOOST_CHECK( c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_first_protocol_feature ) );

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE( require_preactivation_test ) try {
   tester c( setup_policy::preactivate_feature_and_new_bios );
   const auto& pfm = c.control->get_protocol_feature_manager();

   auto d = pfm.get_builtin_digest( builtin_protocol_feature_t::reserved_second_protocol_feature );
   BOOST_REQUIRE( d );

   BOOST_CHECK( !c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_second_protocol_feature ) );

   c.schedule_protocol_features_wo_preactivation( {*d} );
   BOOST_CHECK_EXCEPTION( c.produce_block(),
                          protocol_feature_exception,
                          fc_exception_message_starts_with( "attempted to activate protocol feature without prior required preactivation:" )
   );

   c.protocol_features_to_be_activated_wo_preactivation.clear();

   BOOST_CHECK( !c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_second_protocol_feature ) );

   c.preactivate_protocol_features( {*d} );
   c.finish_block();

   BOOST_CHECK( !c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_second_protocol_feature ) );

   BOOST_CHECK_EXCEPTION( c.control->start_block(
                              c.head().block_time() + fc::milliseconds(config::block_interval_ms),
                              {},
                              controller::block_status::incomplete
                          ),
                          block_validate_exception,
                          fc_exception_message_is( "There are pre-activated protocol features that were not activated at the start of this block" )
   );

   BOOST_CHECK( !c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_second_protocol_feature ) );

   c.produce_block();

   BOOST_CHECK( c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_second_protocol_feature ) );

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE( only_link_to_existing_permission_test ) try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   c.create_accounts( {"alice"_n, "bob"_n, "charlie"_n} );

   c.push_action( config::system_account_name, "updateauth"_n, "alice"_n, fc::mutable_variant_object()
      ("account", "alice")
      ("permission", "test")
      ("parent", "active")
      ("auth", authority(get_public_key(name("testapi"), "test")))
   );

   c.produce_block();

   // Verify the correct behavior after ONLY_LINK_TO_EXISTING_PERMISSION activation.
   BOOST_CHECK_EXCEPTION(  c.push_action( config::system_account_name, "linkauth"_n, "charlie"_n, fc::mutable_variant_object()
                              ("account", "charlie")
                              ("code", name(config::system_account_name))
                              ("type", "")
                              ("requirement", "test" )
                           ), permission_query_exception,
                           fc_exception_message_is( "Failed to retrieve permission: test" )
   );

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE( subjective_restrictions_test ) try {
   tester c( setup_policy::none );
   const auto& pfm = c.control->get_protocol_feature_manager();

   auto restart_with_new_pfs = [&c]( protocol_feature_set&& pfs ) {
      c.close();
      c.open(std::move(pfs));
   };

   auto get_builtin_digest = [&pfm]( builtin_protocol_feature_t codename ) -> digest_type {
      auto res = pfm.get_builtin_digest( codename );
      BOOST_REQUIRE( res );
      return *res;
   };

   auto reversed_first_protocol_feature_digest = get_builtin_digest( builtin_protocol_feature_t::reserved_first_protocol_feature );
   auto reversed_second_protocol_feature_digest = get_builtin_digest( builtin_protocol_feature_t::reserved_second_protocol_feature );

   auto invalid_act_time = fc::time_point::from_iso_string( "2200-01-01T00:00:00" );
   auto valid_act_time = fc::time_point{};

   // First, test subjective_restrictions on feature that can be activated WITHOUT preactivation (PREACTIVATE_FEATURE)

   c.schedule_protocol_features_wo_preactivation({ reversed_first_protocol_feature_digest });
   // schedule PREACTIVATE_FEATURE activation (persists until next successful start_block)

   subjective_restriction_map custom_subjective_restrictions = {
      { builtin_protocol_feature_t::reserved_first_protocol_feature, {invalid_act_time, false, true} }
   };
   restart_with_new_pfs( make_protocol_feature_set(custom_subjective_restrictions) );
   // When a block is produced, the protocol feature activation should fail and throw an error
   BOOST_CHECK_EXCEPTION(  c.produce_block(),
                           protocol_feature_exception,
                           fc_exception_message_starts_with(
                              c.head().block_time().to_iso_string() +
                              " is too early for the earliest allowed activation time of the protocol feature"
                           )
   );
   BOOST_CHECK_EQUAL( c.protocol_features_to_be_activated_wo_preactivation.size(), 1u );

   // Revert to the valid earliest allowed activation time, however with enabled == false
   custom_subjective_restrictions = {
      { builtin_protocol_feature_t::reserved_first_protocol_feature, {valid_act_time, false, false} }
   };
   restart_with_new_pfs( make_protocol_feature_set(custom_subjective_restrictions) );
   // This should also fail, but with different exception
   BOOST_CHECK_EXCEPTION(  c.produce_block(),
                           protocol_feature_exception,
                           fc_exception_message_is(
                              std::string("protocol feature with digest '") +
                              reversed_first_protocol_feature_digest.str() +
                              "' is disabled"
                           )
   );
   BOOST_CHECK_EQUAL( c.protocol_features_to_be_activated_wo_preactivation.size(), 1u );

   // Revert to the valid earliest allowed activation time, however with subjective_restrictions enabled == true
   custom_subjective_restrictions = {
      { builtin_protocol_feature_t::reserved_first_protocol_feature, {valid_act_time, false, true} }
   };
   restart_with_new_pfs( make_protocol_feature_set(custom_subjective_restrictions) );
   // Now it should be fine, the feature should be activated after the block is produced
   BOOST_CHECK_NO_THROW( c.produce_block() );
   BOOST_CHECK( c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_first_protocol_feature ) );
   BOOST_CHECK_EQUAL( c.protocol_features_to_be_activated_wo_preactivation.size(), 0u );

   // Second, test subjective_restrictions on feature that need to be activated WITH preactivation (RESERVED_SECOND_PROTOCOL_FEATURE)

   c.set_bios_contract();
   c.produce_block();

   custom_subjective_restrictions = {
      { builtin_protocol_feature_t::reserved_second_protocol_feature, {invalid_act_time, true, true} }
   };
   restart_with_new_pfs( make_protocol_feature_set(custom_subjective_restrictions) );
   // It should fail
   BOOST_CHECK_EXCEPTION(  c.preactivate_protocol_features({reversed_second_protocol_feature_digest}),
                           subjective_block_production_exception,
                           fc_exception_message_starts_with(
                              (c.head().block_time() + fc::milliseconds(config::block_interval_ms)).to_iso_string() +
                              " is too early for the earliest allowed activation time of the protocol feature"
                           )
   );

   // Revert with valid time and subjective_restrictions enabled == false
   custom_subjective_restrictions = {
      { builtin_protocol_feature_t::reserved_second_protocol_feature, {valid_act_time, true, false} }
   };
   restart_with_new_pfs( make_protocol_feature_set(custom_subjective_restrictions) );
   // It should fail but with different exception
   BOOST_CHECK_EXCEPTION(  c.preactivate_protocol_features({reversed_second_protocol_feature_digest}),
                           subjective_block_production_exception,
                           fc_exception_message_is(
                              std::string("protocol feature with digest '") +
                              reversed_second_protocol_feature_digest.str() +
                              "' is disabled"
                           )
   );

   // Revert with valid time and subjective_restrictions enabled == true
   custom_subjective_restrictions = {
      { builtin_protocol_feature_t::reserved_second_protocol_feature, {valid_act_time, true, true} }
   };
   restart_with_new_pfs( make_protocol_feature_set(custom_subjective_restrictions) );
   // Should be fine now, and activated in the next block
   BOOST_CHECK_NO_THROW( c.preactivate_protocol_features({reversed_second_protocol_feature_digest}) );
   c.produce_block();
   BOOST_CHECK( c.control->is_builtin_activated( builtin_protocol_feature_t::reserved_second_protocol_feature ) );
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE( fix_linkauth_restriction ) { try {
   tester chain( setup_policy::preactivate_feature_and_new_bios );

   const auto& tester_account = "tester"_n;

   chain.produce_block();
   chain.create_account("currency"_n);
   chain.create_account(tester_account);
   chain.produce_block();

   chain.push_action(config::system_account_name, updateauth::get_name(), tester_account, fc::mutable_variant_object()
           ("account", name(tester_account).to_string())
           ("permission", "first")
           ("parent", "active")
           ("auth",  authority(chain.get_public_key(tester_account, "first")))
   );

   auto validate_disallow = [&] (const char *code, const char *type) {
      BOOST_REQUIRE_EXCEPTION(
         chain.push_action(config::system_account_name, linkauth::get_name(), tester_account, fc::mutable_variant_object()
               ("account", name(tester_account).to_string())
               ("code", code)
               ("type", type)
               ("requirement", "first")),
         action_validate_exception,
         fc_exception_message_is(std::string("Cannot link sysio::") + std::string(type) + std::string(" to a minimum permission"))
      );
   };

   chain.produce_block();

   auto validate_allowed = [&] (const char *code, const char *type) {
     chain.push_action(config::system_account_name, linkauth::get_name(), tester_account, fc::mutable_variant_object()
            ("account", name(tester_account).to_string())
            ("code", code)
            ("type", type)
            ("requirement", "first"));
   };

   validate_disallow("sysio", "linkauth");
   validate_disallow("sysio", "unlinkauth");
   validate_disallow("sysio", "deleteauth");
   validate_disallow("sysio", "updateauth");

   validate_allowed("currency", "linkauth");
   validate_allowed("currency", "unlinkauth");
   validate_allowed("currency", "deleteauth");
   validate_allowed("currency", "updateauth");

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( disallow_empty_producer_schedule_test ) { try {
   savanna_tester c;

   c.produce_block();
   BOOST_REQUIRE_EXCEPTION( c.set_producers_legacy( {} ),
                            wasm_execution_error,
                            fc_exception_message_contains( "producer schedule must not be empty" ) );

   // Setting non empty producer schedule should still be fine
   vector<name> producer_names = {"alice"_n,"bob"_n,"carol"_n};
   c.create_accounts( producer_names );
   c.set_producers_legacy( producer_names );
   c.produce_blocks(24);
   const auto& schedule = c.get_producer_authorities( producer_names );
   BOOST_CHECK( std::equal( schedule.begin(), schedule.end(), c.control->active_producers().producers.begin()) );

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( restrict_action_to_self_test ) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   c.create_accounts( {"testacc"_n, "acctonotify"_n, "alice"_n} );
   c.set_code( "testacc"_n, test_contracts::restrict_action_test_wasm() );
   c.set_abi( "testacc"_n, test_contracts::restrict_action_test_abi() );

   c.set_code( "acctonotify"_n, test_contracts::restrict_action_test_wasm() );
   c.set_abi( "acctonotify"_n, test_contracts::restrict_action_test_abi() );

   c.produce_block();

   // After the protocol feature is preactivated, all the 4 cases will throw an objective unsatisfied_authorization exception
   BOOST_REQUIRE_EXCEPTION( c.push_action( "testacc"_n, "sendinline"_n, "alice"_n, mutable_variant_object()("authorizer", "alice") ),
                            unsatisfied_authorization,
                            fc_exception_message_starts_with( "transaction declares authority" ) );

   BOOST_REQUIRE_EXCEPTION( c.push_action( "testacc"_n, "notifyinline"_n, "alice"_n,
                                           mutable_variant_object()("acctonotify", "acctonotify")("authorizer", "alice") ),
                            unsatisfied_authorization,
                            fc_exception_message_starts_with( "transaction declares authority" ) );

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( only_bill_to_first_authorizer ) { try {
   tester chain( setup_policy::preactivate_feature_and_new_bios );

   // Wire uses an explicit payer (if present) or if no explicit payer then the contract.

   const auto& tester_account = "tester"_n;
   const auto& tester_account2 = "tester2"_n;

   chain.produce_block();
   chain.create_account(tester_account);
   chain.create_account(tester_account2);
   chain.set_contract(tester_account, test_contracts::noop_wasm(), test_contracts::noop_abi());

   chain.push_action(config::system_account_name, "setalimits"_n, config::system_account_name, fc::mutable_variant_object()
      ("account", name(tester_account).to_string())
      ("ram_bytes", 20000)
      ("net_weight", 1000)
      ("cpu_weight", 1000));

   chain.push_action(config::system_account_name, "setalimits"_n, config::system_account_name, fc::mutable_variant_object()
      ("account", name(tester_account2).to_string())
      ("ram_bytes", 10000)
      ("net_weight", 1000)
      ("cpu_weight", 1000));

   const resource_limits_manager& mgr = chain.control->get_resource_limits_manager();

   chain.produce_block();

   {
      auto auths = vector<permission_level>{
         {tester_account, config::active_name},
         {tester_account2, config::active_name}
      };

      signed_transaction trx;
      trx.actions.emplace_back( chain.get_action( tester_account, "anyaction"_n, auths,
         fc::mutable_variant_object()("from", tester_account)("type", "")("data", "") ) );
      chain.set_transaction_headers(trx);

      trx.sign(get_private_key(tester_account, "active"), chain.get_chain_id());
      trx.sign(get_private_key(tester_account2, "active"), chain.get_chain_id());

      auto tester_cpu_limit0  = mgr.get_account_cpu_limit_ex(tester_account).first;
      auto tester2_cpu_limit0 = mgr.get_account_cpu_limit_ex(tester_account2).first;
      auto tester_net_limit0  = mgr.get_account_net_limit_ex(tester_account).first;
      auto tester2_net_limit0 = mgr.get_account_net_limit_ex(tester_account2).first;

      chain.push_transaction(trx);

      // no explicit payer so bills only the contract (tester_account)
      auto tester_cpu_limit1  = mgr.get_account_cpu_limit_ex(tester_account).first;
      auto tester2_cpu_limit1 = mgr.get_account_cpu_limit_ex(tester_account2).first;
      auto tester_net_limit1  = mgr.get_account_net_limit_ex(tester_account).first;
      auto tester2_net_limit1 = mgr.get_account_net_limit_ex(tester_account2).first;

      BOOST_CHECK(tester_cpu_limit1.used > tester_cpu_limit0.used);
      BOOST_CHECK(tester2_cpu_limit1.used == tester2_cpu_limit0.used);
      BOOST_CHECK(tester_net_limit1.used > tester_net_limit0.used);
      BOOST_CHECK(tester2_net_limit1.used == tester2_net_limit0.used);
   }

   chain.produce_blocks();

   {
      auto auths = vector<permission_level>{
            {tester_account2, config::sysio_payer_name},
            {tester_account, config::active_name},
            {tester_account2, config::active_name}
      };

      signed_transaction trx;
      trx.actions.emplace_back( chain.get_action( tester_account, "anyaction"_n, auths,
         fc::mutable_variant_object()("from", tester_account)("type", "")("data", "") ) );
      chain.set_transaction_headers(trx);

      trx.sign(get_private_key(tester_account, "active"), chain.control->get_chain_id());
      trx.sign(get_private_key(tester_account2, "active"), chain.control->get_chain_id());

      auto tester_cpu_limit0  = mgr.get_account_cpu_limit_ex(tester_account).first;
      auto tester2_cpu_limit0 = mgr.get_account_cpu_limit_ex(tester_account2).first;
      auto tester_net_limit0  = mgr.get_account_net_limit_ex(tester_account).first;
      auto tester2_net_limit0 = mgr.get_account_net_limit_ex(tester_account2).first;

      chain.push_transaction(trx);

      // explicit payer so only bill the explicit payer
      auto tester_cpu_limit1  = mgr.get_account_cpu_limit_ex(tester_account).first;
      auto tester2_cpu_limit1 = mgr.get_account_cpu_limit_ex(tester_account2).first;
      auto tester_net_limit1  = mgr.get_account_net_limit_ex(tester_account).first;
      auto tester2_net_limit1 = mgr.get_account_net_limit_ex(tester_account2).first;

      BOOST_CHECK(tester_cpu_limit1.used == tester_cpu_limit0.used);
      BOOST_CHECK(tester2_cpu_limit1.used > tester2_cpu_limit0.used);
      BOOST_CHECK(tester_net_limit1.used == tester_net_limit0.used);
      BOOST_CHECK(tester2_net_limit1.used > tester2_net_limit0.used);
   }

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( forward_setcode_test ) { try {
   tester c( setup_policy::preactivate_feature_only );

   const auto& tester1_account = "tester1"_n;
   const auto& tester2_account = "tester2"_n;
   c.create_accounts( {tester1_account, tester2_account} );

   // Deploy contract that rejects all actions dispatched to it with the following exceptions:
   //   * sysio::setcode to set code on the sysio is allowed (unless the rejectall account exists)
   //   * sysio::newaccount is allowed only if it creates the rejectall account.
   c.set_code( config::system_account_name, test_contracts::reject_all_wasm() );
   c.produce_block();
   c.set_bios_contract();

   c.produce_block();
   c.init_roa();
   c.produce_block();

   // Before reject_all_wasm code, deploying a contract should work since setcode is forwarded to the WASM on sysio but it doesn't reject it.
   // We do, however, still need to set the ROA policy...
   c.add_roa_policy( c.NODE_DADDY, tester1_account, "0.0001 SYS", "0.0001 SYS", "0.2001 SYS", 0, 0 );
   c.set_code( tester1_account, test_contracts::noop_wasm() );
   c.produce_block();

   c.set_code( config::system_account_name, test_contracts::reject_all_wasm() );
   c.produce_block();

   // After reject_all_wasm, deploying a contract causes setcode to be dispatched to the WASM on sysio,
   // and in this case the contract is configured to reject the setcode action.
   BOOST_REQUIRE_EXCEPTION( c.set_code( tester2_account, test_contracts::noop_wasm() ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is( "rejecting all actions" ) );


   tester c2(setup_policy::none);
   push_blocks( c, c2 ); // make a backup of the chain to enable testing further conditions.

   c.set_bios_contract(); // To allow pushing further actions for setting up the other part of the test.
   c.create_account( "rejectall"_n );
   c.produce_block();
   // The existence of the rejectall account will make the reject_all contract reject all actions with no exception.

   // It will now not be possible to deploy the reject_all contract to the sysio account,
   // because after it is set by the native function, it is called immediately after which will reject the transaction.
   BOOST_REQUIRE_EXCEPTION( c.set_code( config::system_account_name, test_contracts::reject_all_wasm() ),
                            sysio_assert_message_exception,
                            sysio_assert_message_is( "rejecting all actions" ) );


   // Going back to the backup chain, we can create the rejectall account while the reject_all contract is
   // already deployed on sysio.
   c2.create_account( "rejectall"_n );
   c2.produce_block();
   // Now all actions dispatched to the sysio account should be rejected.

   // However, it should still be possible to set the bios contract because the WASM on sysio is called after the
   // native setcode function completes.
   c2.set_bios_contract();
   c2.produce_block();
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( get_sender_test ) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   const auto& tester1_account = account_name("tester1");
   const auto& tester2_account = account_name("tester2");
   c.create_accounts( {tester1_account, tester2_account} );
   c.produce_block();

   c.set_code( tester1_account, test_contracts::get_sender_test_wasm() );
   c.set_abi( tester1_account, test_contracts::get_sender_test_abi() );
   c.set_code( tester2_account, test_contracts::get_sender_test_wasm() );
   c.set_abi( tester2_account, test_contracts::get_sender_test_abi() );
   c.produce_block();

   BOOST_CHECK_EXCEPTION(  c.push_action( tester1_account, "sendinline"_n, tester1_account, mutable_variant_object()
                                             ("to", tester2_account.to_string())
                                             ("expected_sender", account_name{}) ),
                           sysio_assert_message_exception,
                           sysio_assert_message_is( "sender did not match" ) );

   c.push_action( tester1_account, "sendinline"_n, tester1_account, mutable_variant_object()
      ("to", tester2_account.to_string())
      ("expected_sender", tester1_account.to_string())
   );

   c.push_action( tester1_account, "notify"_n, tester1_account, mutable_variant_object()
      ("to", tester2_account.to_string())
      ("expected_sender", tester1_account.to_string())
      ("send_inline", false)
   );

   c.push_action( tester1_account, "notify"_n, tester1_account, mutable_variant_object()
      ("to", tester2_account.to_string())
      ("expected_sender", tester2_account.to_string())
      ("send_inline", true)
   );

   c.push_action( tester1_account, "assertsender"_n, tester1_account, mutable_variant_object()
      ("expected_sender", account_name{})
   );
} FC_LOG_AND_RETHROW() }

// KV billing: kv_multi_index passes its payer argument through to the host, which bills that account.
// This test verifies data can be moved between tables with RAM billed to the contract.
BOOST_AUTO_TEST_CASE(move_my_ram) {
   try {
      tester c(setup_policy::full);

      // Use a sysio.* account so the contract is privileged and can bill other accounts.
      const auto &tester1_account = account_name("sysio.ramtst");
      const auto &alice_account = account_name("alice");
      const auto &bob_account = account_name("bob");
      const auto &carl_account = account_name("carl");

      c.create_accounts({tester1_account, alice_account, bob_account, carl_account});
      c.produce_block();

      c.set_code(tester1_account, test_contracts::ram_restrictions_test_wasm());
      c.set_abi(tester1_account, test_contracts::ram_restrictions_test_abi());
      c.set_privileged(tester1_account);
      c.produce_block();

      auto alice_ram_before = c.control->get_resource_limits_manager().get_account_ram_usage(alice_account);
      auto contract_ram_before = c.control->get_resource_limits_manager().get_account_ram_usage(tester1_account);

      // Store data with alice as payer (privileged contract can bill other accounts)
      vector<permission_level> levels = {{alice_account, config::sysio_payer_name}, {alice_account, config::active_name}};
      c.push_action(tester1_account, "setdata"_n, levels, mutable_variant_object()
                    ("len1", 10)("len2", 0)("payer", alice_account));
      c.produce_block();

      // Verify alice was billed (not the contract) since contract is privileged
      BOOST_REQUIRE_GT(c.control->get_resource_limits_manager().get_account_ram_usage(alice_account), alice_ram_before);
      BOOST_REQUIRE_EQUAL(c.control->get_resource_limits_manager().get_account_ram_usage(tester1_account), contract_ram_before);

      // Privileged contract can increase alice's RAM usage even without her auth
      c.push_action(tester1_account, "setdata"_n, bob_account, mutable_variant_object()
                    ("len1", 0)("len2", 11)("payer", alice_account));
      c.produce_block();

      // Move some RAM back
      c.push_action(tester1_account, "setdata"_n, bob_account, mutable_variant_object()
                    ("len1", 5)("len2", 1)("payer", alice_account));
      c.produce_block();

      // Remove all data — alice's RAM is refunded
      auto alice_ram_with_data = c.control->get_resource_limits_manager().get_account_ram_usage(alice_account);
      c.push_action(tester1_account, "setdata"_n, bob_account, mutable_variant_object()
                    ("len1", 0)("len2", 0)("payer", alice_account));
      c.produce_block();

      BOOST_REQUIRE_LT(c.control->get_resource_limits_manager().get_account_ram_usage(alice_account), alice_ram_with_data);
   } FC_LOG_AND_RETHROW()
}

// Non-privileged contracts billing another account requires payer authorization.
// The unauthorized_ram_usage_increase check at the transaction level prevents
// contracts from increasing another account's RAM without their authorization.
BOOST_AUTO_TEST_CASE(nonpriv_payer_requires_auth) {
   try {
      tester c(setup_policy::full);

      const auto &tester1_account = account_name("tester1");
      const auto &alice_account = account_name("alice");

      c.create_accounts({tester1_account, alice_account});
      c.produce_block();

      c.set_code(tester1_account, test_contracts::ram_restrictions_test_wasm());
      c.set_abi(tester1_account, test_contracts::ram_restrictions_test_abi());
      c.produce_block();

      // Without alice's payer authorization, increasing her RAM usage fails.
      BOOST_REQUIRE_EXCEPTION(
         c.push_action(tester1_account, "setdata"_n, tester1_account, mutable_variant_object()
                       ("len1", 10)("len2", 0)("payer", alice_account)),
         unauthorized_ram_usage_increase,
         fc_exception_message_is("unprivileged contract cannot increase RAM usage of another account that has not authorized the action: alice")
      );

      // With alice's payer authorization, it succeeds.
      auto alice_ram_before = c.control->get_resource_limits_manager().get_account_ram_usage(alice_account);
      vector<permission_level> levels = {{alice_account, config::sysio_payer_name}, {alice_account, config::active_name}};
      c.push_action(tester1_account, "setdata"_n, levels, mutable_variant_object()
                    ("len1", 10)("len2", 0)("payer", alice_account));
      c.produce_block();

      // Alice was billed.
      BOOST_REQUIRE_GT(c.control->get_resource_limits_manager().get_account_ram_usage(alice_account), alice_ram_before);
   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(steal_contract_ram) {
   try {
      tester c(setup_policy::full);
      wlog("Starting STEAL CONTRACT RAM TEST");

      const auto &tester1_account = account_name("tester1");
      const auto &tester2_account = account_name("tester2");
      const auto &alice_account = account_name("alice");
      const auto &bob_account = account_name("bob");

      c.create_accounts({tester1_account, tester2_account, alice_account, bob_account}, false, true, false, true);
      c.add_roa_policy(c.NODE_DADDY, tester1_account, std::string(default_roa_net_cpu_weight),
                       std::string(default_roa_net_cpu_weight), temporary_contract_roa_ram_weight().to_string(), 0, 0);
      c.add_roa_policy(c.NODE_DADDY, tester2_account, std::string(default_roa_net_cpu_weight),
                       std::string(default_roa_net_cpu_weight), temporary_contract_roa_ram_weight().to_string(), 0, 0);
      c.produce_block();
      c.set_code(tester1_account, test_contracts::ram_restrictions_test_wasm());
      c.set_abi(tester1_account, test_contracts::ram_restrictions_test_abi());
      c.set_code(tester2_account, test_contracts::ram_restrictions_test_wasm());
      c.set_abi(tester2_account, test_contracts::ram_restrictions_test_abi());
      c.produce_block();
      reduce_contract_roa_ram_to_current_usage(c, tester1_account);
      reduce_contract_roa_ram_to_current_usage(c, tester2_account);

      c.register_node_owner(alice_account, 1);
      c.produce_block();

      // verify bob cannot add data to either tester1 or tester2
      BOOST_REQUIRE_EXCEPTION(
         c.push_action(tester1_account, "setdata"_n, bob_account, mutable_variant_object()
            ("len1", 0)
            ("len2", ram_limit_probe_data_len)
            ("payer", tester1_account)
         ),
         ram_usage_exceeded,
         fc_exception_message_starts_with("account tester1 has insufficient ram; needs")
      );
      BOOST_REQUIRE_EXCEPTION(
         c.push_action(tester2_account, "setdata"_n, bob_account, mutable_variant_object()
            ("len1", 0)
            ("len2", ram_limit_probe_data_len)
            ("payer", tester2_account)
         ),
         ram_usage_exceeded,
         fc_exception_message_starts_with("account tester2 has insufficient ram; needs")
      );

      wlog("Afer Alice grants a roa policy to tester1, Bob should be able to add data to tester1 but not tester2");
      // Now, Alice will add a ROA policy for tester1
      c.add_roa_policy(alice_account, tester1_account, "100.0000 SYS", "100.0000 SYS", "100.0000 SYS", 0, 0);
      c.produce_block();

      // Verify bob can add data to tester1, but not tester2
      c.push_action(tester1_account, "setdata"_n, bob_account, mutable_variant_object()
                    ("len1", 0)
                    ("len2", ram_limit_probe_data_len)
                    ("payer", tester1_account)
      );
      BOOST_REQUIRE_EXCEPTION(
         c.push_action(tester2_account, "setdata"_n, bob_account, mutable_variant_object()
            ("len1", 0)
            ("len2", ram_limit_probe_data_len)
            ("payer", tester2_account)
         ),
         ram_usage_exceeded,
         fc_exception_message_starts_with("account tester2 has insufficient ram; needs")
      );
      c.produce_block();

      // However, if we bundle these two actions in a single transaction...
      wlog("Repeating the above, only in a transaction...");

      signed_transaction trx;
      c.set_transaction_headers(trx);
      trx.actions.emplace_back( c.get_action( tester1_account, "setdata"_n,
         vector<permission_level>{{bob_account, config::active_name}},
         mutable_variant_object()
           ("len1", 0)
           ("len2", ram_limit_probe_data_len)
           ("payer", tester1_account)
      ) );
      trx.actions.emplace_back( c.get_action( tester2_account, "setdata"_n,
         vector<permission_level>{{bob_account, config::active_name}},
         mutable_variant_object()
           ("len1", 0)
           ("len2", ram_limit_probe_data_len)
           ("payer", tester2_account)
      ) );

      c.set_transaction_headers(trx);
      trx.sign(get_private_key(bob_account, "active"), c.control->get_chain_id());

      BOOST_REQUIRE_EXCEPTION(
         c.push_transaction(trx),
         ram_usage_exceeded,
         // The second action still exceeds tester2's tight RAM quota when transaction costs are shared.
         fc_exception_message_starts_with("account tester2 has insufficient ram; needs")
      );

   } FC_LOG_AND_RETHROW()
}

/***
 * Test that ram resource limits are enforced under KV billing with ROA.
 *
 * KV bills the payer the contract names, and validate_account_ram_deltas decides who it may name.
 * This test verifies:
 *  - A contract cannot grow the RAM of an account that has not authorized the action.
 *  - A notified contract cannot grow another account's RAM, even one that authorized the action.
 *  - An account that authorizes the action can pay for new data itself.
 *  - The receiver can take over payment, even within a notification, if it has the RAM.
 */
BOOST_AUTO_TEST_CASE( ram_restrictions_with_roa_test ) { try {
   tester c( setup_policy::full );

   const auto& tester1_account = account_name("tester1");
   const auto& tester2_account = account_name("tester2");
   const auto& alice_account = account_name("alice");
   const auto& bob_account = account_name("bob");
   const auto &carl_account = account_name("carl");

   c.create_accounts( {tester1_account, tester2_account, alice_account, bob_account, carl_account}, false, true, false);
   c.add_roa_policy(c.NODE_DADDY, tester1_account, std::string(default_roa_net_cpu_weight),
                    std::string(default_roa_net_cpu_weight), temporary_contract_roa_ram_weight().to_string(), 0, 0);
   c.add_roa_policy(c.NODE_DADDY, tester2_account, std::string(default_roa_net_cpu_weight),
                    std::string(default_roa_net_cpu_weight), temporary_contract_roa_ram_weight().to_string(), 0, 0);
   c.produce_block();
   c.set_code( tester1_account, test_contracts::ram_restrictions_test_wasm() );
   c.set_abi( tester1_account, test_contracts::ram_restrictions_test_abi() );
   c.produce_block();
   c.set_code( tester2_account, test_contracts::ram_restrictions_test_wasm() );
   c.set_abi( tester2_account, test_contracts::ram_restrictions_test_abi() );
   c.produce_block();
   reduce_contract_roa_ram_to_current_usage(c, tester1_account);
   reduce_contract_roa_ram_to_current_usage(c, tester2_account);

   // Make Alice and Carl Tier 1 Node Owners
   c.register_node_owner(alice_account, 1);
   c.register_node_owner(carl_account, 1);

   // Expand alice's policy to ensure sufficient net/cpu
   c.expand_roa_policy(alice_account, alice_account, "32.0000 SYS", "32.0000 SYS", "32.0000 SYS", 0);

   // Add policy grant to bob from carl
   c.add_roa_policy(carl_account, bob_account, "32.0000 SYS", "32.0000 SYS", "32.0000 SYS", 0, 0);

   c.produce_block();

   // Basic setup
   auto alice_payer = vector<permission_level>{{alice_account, config::sysio_payer_name}, {alice_account, config::active_name}};
   c.push_action( tester1_account, "setdata"_n, alice_payer, mutable_variant_object()
      ("len1", 10)
      ("len2", 0)
      ("payer", alice_account)
   );
   wlog("A");

   // Cannot bill more RAM to another account that has not authorized the action.
   auto bob_payer = vector<permission_level>{{bob_account, config::sysio_payer_name}, {bob_account, config::active_name}};
   BOOST_REQUIRE_EXCEPTION(
      c.push_action( tester1_account, "setdata"_n, bob_payer, mutable_variant_object()
         ("len1", 20)
         ("len2", 0)
         ("payer", alice_account)
      ),
      unauthorized_ram_usage_increase,
      fc_exception_message_is( "unprivileged contract cannot increase RAM usage of another account that has not authorized the action: alice" )
   );

   // If you pay for the new data, you can remove the old data, but only if you are willing to pay for it...
   c.push_action( tester1_account, "setdata"_n, bob_payer, mutable_variant_object()
      ("len1", 0)
      ("len2", 10)
      ("payer", bob_account)
   );
   c.produce_block();
   wlog("B^");

   wlog("C");

   // Cannot bill more RAM to another account within a notification
   // even if the account authorized the original action.
   BOOST_REQUIRE_EXCEPTION(
      c.push_action( tester2_account, "notifysetdat"_n, alice_payer, mutable_variant_object()
         ("acctonotify", tester1_account)
         ("len1", 20)
         ("len2", 0)
         ("payer", alice_account)
      ),
      unauthorized_ram_usage_increase,
      fc_exception_message_is( "unprivileged contract cannot increase RAM usage of another account within a notify context: alice" )
   );
   wlog("D");

   // Cannot migrate data from table1 to table2 paid by another account
   // in a RAM usage neutral way within a notification.
   // This is due to the subjective mitigation in place.
   BOOST_REQUIRE_EXCEPTION(
      c.push_action( tester2_account, "notifysetdat"_n, alice_payer, mutable_variant_object()
         ("acctonotify", tester1_account)
         ("len1", 0)
         ("len2", 10)
         ("payer", alice_account)
      ),
      unauthorized_ram_usage_increase,
      fc_exception_message_is( "unprivileged contract cannot increase RAM usage of another account within a notify context: alice" )
   );
   wlog("E");

   c.produce_block();

   // Still cannot bill more RAM to another account within a notification
   // even if the account authorized the original action.
   BOOST_REQUIRE_EXCEPTION(
      c.push_action( tester2_account, "notifysetdat"_n, alice_payer, mutable_variant_object()
         ("acctonotify", tester1_account)
         ("len1", 10)
         ("len2", 10)
         ("payer", alice_account)
      ),
      unauthorized_ram_usage_increase,
      fc_exception_message_is( "unprivileged contract cannot increase RAM usage of another account within a notify context: alice" )
   );
   wlog("I");

   // Cannot bill more RAM to another account within a notification
   // even if the account authorized the original action.
   // This now fails with an objective error.
   BOOST_REQUIRE_EXCEPTION(
      c.push_action( tester2_account, "notifysetdat"_n, alice_payer, mutable_variant_object()
         ("acctonotify", tester1_account)
         ("len1", 20)
         ("len2", 0)
         ("payer", alice_account)
      ),
      unauthorized_ram_usage_increase,
      fc_exception_message_starts_with( "unprivileged contract cannot increase RAM usage of another account within a notify context" )
   );
   wlog("L");

   // Cannot bill more RAM to another account that has not authorized the action.
   // This still fails objectively
   BOOST_REQUIRE_EXCEPTION(
      c.push_action( tester1_account, "setdata"_n, bob_payer, mutable_variant_object()
         ("len1", 20)
         ("len2", 0)
         ("payer", alice_account)
      ),
      unauthorized_ram_usage_increase,
      fc_exception_message_is( "unprivileged contract cannot increase RAM usage of another account that has not authorized the action: alice" )
   );
   wlog("M");

   // Now also cannot migrate data from table2 to table1 paid by another account
   // in a RAM usage neutral way within a notification .
   BOOST_REQUIRE_EXCEPTION(
   c.push_action( tester2_account, "notifysetdat"_n, bob_payer, mutable_variant_object()
      ("acctonotify", "tester1")
      ("len1", 10)
      ("len2", 0)
      ("payer", "alice")
      ),
      unauthorized_ram_usage_increase,
      fc_exception_message_is( "unprivileged contract cannot increase RAM usage of another account within a notify context: alice" )
   );

   wlog("OO");
   // Of course it should not be possible to migrate data from table1 to table2 paid by another account
   // in a way that reduces RAM usage as well, within a notification.
   BOOST_REQUIRE_EXCEPTION(
   c.push_action( tester2_account, "notifysetdat"_n, bob_payer, mutable_variant_object()
      ("acctonotify", "tester1")
      ("len1", 0)
      ("len2", 5)
      ("payer", "alice")
      ),
      unauthorized_ram_usage_increase,
      fc_exception_message_is( "unprivileged contract cannot increase RAM usage of another account within a notify context: alice" )
   );
   wlog("PP");

   // It should also still be possible for the receiver to take over payment of the RAM
   // if it is necessary to increase RAM usage without the authorization of the original payer.
   // This should all be possible to do even within a notification.
   // But only if we can afford it...
   BOOST_REQUIRE_EXCEPTION(
   c.push_action( tester2_account, "notifysetdat"_n, bob_payer, mutable_variant_object()
      ("acctonotify", "tester1")
      ("len1", ram_limit_probe_data_len)
      ("len2", ram_limit_probe_data_len)
      ("payer", "tester1")
      ),
      ram_usage_exceeded,
      fc_exception_message_starts_with( "account tester1 has insufficient ram; needs" )
   );

   c.expand_roa_policy(c.NODE_DADDY, tester1_account, "100.0000 SYS", "100.0000 SYS", "100.0000 SYS", 0);
   c.push_action( tester2_account, "notifysetdat"_n, bob_payer, mutable_variant_object()
      ("acctonotify", "tester1")
      ("len1", ram_limit_probe_data_len)
      ("len2", ram_limit_probe_data_len)
      ("payer", "tester1")
   );

   c.produce_block();

} FC_LOG_AND_RETHROW() }

// ROA limit enforcement on KV storage operations.
// All multi_index operations route through kv_set/kv_idx_store internally,
// so this tests the KV billing path hitting the ROA RAM ceiling.
BOOST_AUTO_TEST_CASE( kv_roa_limit_enforcement ) { try {
   tester c( setup_policy::full );
   c.produce_block();

   const auto& tester1_account = account_name("tester1");
   const auto& alice_account = account_name("alice");

   c.create_accounts( {tester1_account, alice_account}, false, true, false );
   c.add_roa_policy(c.NODE_DADDY, tester1_account, "1.0000 SYS", "1.0000 SYS",
                    std::string(ram_restrictions_contract_ram_weight), 0, 0);
   // Give alice a small RAM quota — enough for small data but not large
   c.add_roa_policy(c.NODE_DADDY, alice_account, "1.0000 SYS", "1.0000 SYS", "0.0100 SYS", 0, 0);
   c.produce_block();

   c.set_code( tester1_account, test_contracts::ram_restrictions_test_wasm() );
   c.set_abi( tester1_account, test_contracts::ram_restrictions_test_abi() );
   c.produce_block();

   // Small store works (within quota)
   auto alice_payer = vector<permission_level>{
      {alice_account, config::sysio_payer_name}, {alice_account, config::active_name}};
   c.push_action( tester1_account, "setdata"_n, alice_payer, mutable_variant_object()
      ("len1", 10)("len2", 0)("payer", alice_account) );
   c.produce_block();

   // Large store exceeds alice's ROA RAM quota (kv_set -> update_db_usage -> ram limit)
   BOOST_REQUIRE_EXCEPTION(
      c.push_action( tester1_account, "setdata"_n, alice_payer, mutable_variant_object()
         ("len1", 100000)("len2", 0)("payer", alice_account) ),
      ram_usage_exceeded,
      fc_exception_message_contains("has insufficient ram")
   );

} FC_LOG_AND_RETHROW() }

// The RAM limit on the two index writes that can grow a payer. The check runs at the end of the transaction, on what the
// account then holds, so filling the quota to the byte passes and one byte more does not.
BOOST_AUTO_TEST_CASE( kv_roa_limit_on_index_writes ) { try {
   using namespace kv_write_driver;
   constexpr uint16_t table = 1;
   const account_name writer = "kvwriter"_n;
   const account_name payer  = "kvpayer"_n;

   tester c( setup_policy::full );
   c.produce_block();
   c.create_accounts( {writer, payer}, false, true, false );
   c.add_roa_policy(c.NODE_DADDY, writer, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   c.add_roa_policy(c.NODE_DADDY, payer, "1.0000 SYS", "1.0000 SYS", "0.0100 SYS", 0, 0);
   c.produce_block();
   c.set_code( writer, kv_write_wast );
   c.produce_block();

   const auto room = [&] {
      int64_t ram_limit = 0, net_limit = 0, cpu_limit = 0;
      const auto& limits = c.control->get_resource_limits_manager();
      limits.get_account_limits(payer, ram_limit, net_limit, cpu_limit);
      return ram_limit - limits.get_account_ram_usage(payer);
   };

   // Entries of a known size, up to a last one that leaves 10 bytes.
   constexpr int64_t entry_overhead = config::kv_index_entry_overhead_ram_bytes;
   constexpr int64_t pri_size = 8, fill_sec_size = 80, spare = 10;
   uint32_t filled = 0;
   const auto pri_key = [](uint32_t i) { return std::to_string(10'000'000 + i); }; // 8 digits
   for (; room() > 340; ++filled) {
      push_kv_writes(c, writer, {store_entry(table, payer, pri_key(filled), std::string(fill_sec_size, 'a'))});
   }
   const auto last_sec_size = room() - pri_size - entry_overhead - spare;
   const std::string last_sec(last_sec_size, 'b');
   push_kv_writes(c, writer, {store_entry(table, payer, pri_key(filled), last_sec)});
   c.produce_block();
   BOOST_REQUIRE_EQUAL(room(), spare);

   // Past the quota, by an update that grows and by a new entry.
   const std::string one_too_many(last_sec_size + spare + 1, 'b');
   BOOST_REQUIRE_EXCEPTION(push_kv_writes(c, writer, {update_entry(table, payer, pri_key(filled), last_sec, one_too_many)}),
                           ram_usage_exceeded, fc_exception_message_contains("has insufficient ram"));
   BOOST_REQUIRE_EXCEPTION(push_kv_writes(c, writer, {store_entry(table, payer, pri_key(filled + 1), "s")}),
                           ram_usage_exceeded, fc_exception_message_contains("has insufficient ram"));
   BOOST_REQUIRE_EQUAL(room(), spare);

   // The quota itself is allowed.
   push_kv_writes(c, writer, {update_entry(table, payer, pri_key(filled), last_sec, one_too_many.substr(1))});
   BOOST_REQUIRE_EQUAL(room(), 0);
} FC_LOG_AND_RETHROW() }

// A payer has to be an account, or there is nothing to bill. Payer 0 is a separate case, refused by the call.
BOOST_AUTO_TEST_CASE( kv_payer_with_no_account_aborts ) { try {
   using namespace kv_write_driver;
   constexpr uint16_t table = 1;
   const account_name writer = "kvwriter"_n;
   const account_name nobody = "nobody"_n;

   tester c( setup_policy::full );
   c.produce_block();
   c.create_accounts( {writer}, false, true, false );
   c.add_roa_policy(c.NODE_DADDY, writer, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   c.produce_block();
   c.set_code( writer, kv_write_wast );
   c.produce_block();
   const auto* account = c.control->db().find<account_object,by_name>(nobody);
   BOOST_REQUIRE(account == nullptr);

   // The check on a new row or entry runs after the write, so the abort has to undo it.
   const auto before = kv_state_of(c, {writer});
   BOOST_CHECK_EXCEPTION(push_kv_writes(c, writer, {set_row(table, nobody, "key", "value")}, payers::do_not_authorize),
                         invalid_table_payer, fc_exception_message_contains("is not an account"));
   BOOST_CHECK_EXCEPTION(push_kv_writes(c, writer, {store_entry(table, nobody, "pk", "sec")}, payers::do_not_authorize),
                         invalid_table_payer, fc_exception_message_contains("is not an account"));
   check_same_kv_state(kv_state_of(c, {writer}), before);
} FC_LOG_AND_RETHROW() }

// Privileged sysio.* contract bypasses payer authorization.
// validate_account_ram_deltas allows sysio.* privileged contracts to bill
// any account's RAM without sysio.payer permission.
BOOST_AUTO_TEST_CASE( privileged_kv_payer_bypass ) { try {
   tester c( setup_policy::full );
   c.produce_block();

   const auto& priv_account = account_name("sysio.test");
   const auto& alice_account = account_name("alice");

   c.create_account( priv_account, config::system_account_name, false, true, false, false );
   c.create_accounts( {alice_account}, false, true, false );
   c.add_roa_policy(c.NODE_DADDY, alice_account, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   c.produce_block();

   c.set_code( priv_account, test_contracts::ram_restrictions_test_wasm() );
   c.set_abi( priv_account, test_contracts::ram_restrictions_test_abi() );
   c.set_privileged( priv_account );
   c.produce_block();

   // Privileged sysio.* contract billing alice WITHOUT sysio.payer auth succeeds
   auto alice_ram_before = c.control->get_resource_limits_manager().get_account_ram_usage(alice_account);
   c.push_action( priv_account, "setdata"_n, priv_account, mutable_variant_object()
      ("len1", 10)("len2", 0)("payer", alice_account) );
   c.produce_block();

   // alice's RAM increased even though she didn't authorize
   auto alice_ram_after = c.control->get_resource_limits_manager().get_account_ram_usage(alice_account);
   BOOST_REQUIRE_GT(alice_ram_after, alice_ram_before);

   // Non-sysio privileged contract still requires sysio.payer auth
   const auto& priv2_account = account_name("privtest");
   c.create_accounts( {priv2_account}, false, true, false );
   c.add_roa_policy(c.NODE_DADDY, priv2_account, "1.0000 SYS", "1.0000 SYS",
                    std::string(ram_restrictions_contract_ram_weight), 0, 0);
   c.produce_block();
   c.set_code( priv2_account, test_contracts::ram_restrictions_test_wasm() );
   c.set_abi( priv2_account, test_contracts::ram_restrictions_test_abi() );
   c.set_privileged( priv2_account );
   c.produce_block();

   // Privileged but NOT sysio.* — skips the unprivileged has_authorization check
   // (Path 1 in validate_account_ram_deltas) but still fails the sysio.payer
   // permission check (Path 2) -> unsatisfied_authorization.
   BOOST_REQUIRE_EXCEPTION(
      c.push_action( priv2_account, "setdata"_n, priv2_account, mutable_variant_object()
         ("len1", 10)("len2", 0)("payer", alice_account) ),
      unsatisfied_authorization,
      fc_exception_message_contains("Missing")
   );

} FC_LOG_AND_RETHROW() }

// `sysio` among an action's authorizers waives sysio.payer for the account billed. The receiver here is unprivileged, so
// neither of the privileged exemptions applies, and the payer still has to authorize the action.
BOOST_AUTO_TEST_CASE( kv_sysio_actor_waives_sysio_payer_permission ) { try {
   using namespace kv_write_driver;
   constexpr uint16_t table = 1;
   constexpr uint32_t row_overhead = 112;
   const account_name writer = "kvwriter"_n;
   const account_name alice = "alice"_n;
   const std::string key = "key", second_key = "yek", value = "value";
   const permission_level alice_active{alice, config::active_name};
   const permission_level sysio_active{config::system_account_name, config::active_name};

   tester c( setup_policy::full );
   c.produce_block();
   c.create_accounts( {writer, alice}, false, true, false );
   c.add_roa_policy(c.NODE_DADDY, writer, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   c.add_roa_policy(c.NODE_DADDY, alice, "1.0000 SYS", "1.0000 SYS", "1.0000 SYS", 0, 0);
   c.produce_block();
   c.set_code( writer, kv_write_wast );
   c.produce_block();

   const auto bill_alice = [&](const std::string& row_key, const std::vector<permission_level>& auths) {
      signed_transaction trx;
      trx.actions.emplace_back(auths, writer, "write"_n, pack_kv_write(set_row(table, alice, row_key, value)));
      c.set_transaction_headers(trx);
      for (const auto& auth : auths) trx.sign(c.get_private_key(auth.actor, "active"), c.get_chain_id());
      c.push_transaction(trx);
   };

   // Her active permission lets the receiver grow her RAM, and on its own it does not stand in for sysio.payer.
   const auto before = kv_state_of(c, {alice});
   BOOST_CHECK_EXCEPTION(bill_alice(key, {alice_active}), unsatisfied_authorization,
                         fc_exception_message_contains("Requested payer alice did not authorize payment"));
   check_same_kv_state(kv_state_of(c, {alice}), before);

   // With sysio authorizing as well, in either position, the same write goes through and bills her.
   bill_alice(key, {alice_active, sysio_active});
   bill_alice(second_key, {sysio_active, alice_active});
   const auto after = kv_state_of(c, {writer, alice});
   BOOST_REQUIRE_EQUAL(after.rows.size(), 2u);
   BOOST_CHECK_EQUAL(after.rows[0].payer, alice);
   BOOST_CHECK_EQUAL(after.rows[1].payer, alice);
   BOOST_CHECK_EQUAL(after.usage[1].usage, before.usage[0].usage + 2 * (key.size() + value.size() + row_overhead));
} FC_LOG_AND_RETHROW() }

/***
 * Test KV RAM billing without ROA (unlimited RAM).
 *
 * KV bills the payer the contract names, and validate_account_ram_deltas decides who it may name.
 * Without ROA no account runs out of RAM, so this test pins that check alone. It verifies that
 * growing another account's RAM is refused without its authorization and within a notification,
 * that moving data without growing the payer's RAM is allowed, and that the receiver can take
 * over payment.
 */
BOOST_AUTO_TEST_CASE( ram_restrictions_test ) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   const auto& tester1_account = account_name("tester1");
   const auto& tester2_account = account_name("tester2");
   const auto& alice_account = account_name("alice");
   const auto& bob_account = account_name("bob");
   c.create_accounts( {tester1_account, tester2_account, alice_account, bob_account} );
   c.produce_block();
   c.set_code( tester1_account, test_contracts::ram_restrictions_test_wasm() );
   c.set_abi( tester1_account, test_contracts::ram_restrictions_test_abi() );
   c.produce_block();
   c.set_code( tester2_account, test_contracts::ram_restrictions_test_wasm() );
   c.set_abi( tester2_account, test_contracts::ram_restrictions_test_abi() );
   c.produce_block();

   // Basic setup
   vector<permission_level> alice_auths;
   alice_auths.push_back( permission_level{alice_account, config::sysio_payer_name} );
   alice_auths.push_back( permission_level{alice_account, config::active_name} );
   c.push_action( tester1_account, "setdata"_n, alice_auths, mutable_variant_object()
      ("len1", 10)
      ("len2", 0)
      ("payer", alice_account)
   );

   // Cannot bill more RAM to another account that has not authorized the action.
   vector<permission_level> bob_auths;
   bob_auths.push_back( permission_level{bob_account, config::sysio_payer_name} );
   bob_auths.push_back( permission_level{bob_account, config::active_name} );
   BOOST_REQUIRE_EXCEPTION(
      c.push_action( tester1_account, "setdata"_n, bob_auths, mutable_variant_object()
         ("len1", 20)
         ("len2", 0)
         ("payer", alice_account)
      ),
      unauthorized_ram_usage_increase,
      fc_exception_message_is( "unprivileged contract cannot increase RAM usage of another account that has not authorized the action: alice" )
   );

   // Cannot bill more RAM to another account within a notification
   // even if the account authorized the original action.
   BOOST_REQUIRE_EXCEPTION(
      c.push_action( tester2_account, "notifysetdat"_n, alice_auths, mutable_variant_object()
         ("acctonotify", tester1_account)
         ("len1", 20)
         ("len2", 0)
         ("payer", alice_account)
      ),
      unauthorized_ram_usage_increase,
      fc_exception_message_is( "unprivileged contract cannot increase RAM usage of another account within a notify context: alice" )
   );

   // Can migrate data from table1 to table2 paid by another account
   // in a RAM usage neutral way with the authority of that account.
   c.push_action( tester1_account, "setdata"_n, alice_auths, mutable_variant_object()
      ("len1", 0)
      ("len2", 10)
      ("payer", alice_account)
   );

   c.produce_block();

   // Reset back to the original state.
   c.push_action( tester1_account, "setdata"_n, alice_auths, mutable_variant_object()
      ("len1", 10)
      ("len2", 0)
      ("payer", alice_account)
   );
   c.produce_block();

   // Still cannot bill more RAM to another account within a notification
   // even if the account authorized the original action.
   // This is due to the subjective mitigation in place.
   BOOST_REQUIRE_EXCEPTION(
      c.push_action( tester2_account, "notifysetdat"_n, alice_auths, mutable_variant_object()
         ("acctonotify", tester1_account)
         ("len1", 10)
         ("len2", 10)
         ("payer", alice_account)
      ),
      unauthorized_ram_usage_increase,
      fc_exception_message_is( "unprivileged contract cannot increase RAM usage of another account within a notify context: alice" )
   );

   c.produce_block();

   // Cannot bill more RAM to another account within a notification
   // even if the account authorized the original action.
   // This now fails with an objective error.
   BOOST_REQUIRE_EXCEPTION(
      c.push_action( tester2_account, "notifysetdat"_n, alice_auths, mutable_variant_object()
         ("acctonotify", tester1_account)
         ("len1", 20)
         ("len2", 0)
         ("payer", alice_account)
      ),
      unauthorized_ram_usage_increase,
      fc_exception_message_starts_with( "unprivileged contract cannot increase RAM usage of another account within a notify context" )
   );

   // Cannot bill more RAM to another account that has not authorized the action.
   // This still fails objectively, but now with another error message.
   BOOST_REQUIRE_EXCEPTION(
      c.push_action( tester1_account, "setdata"_n, bob_auths, mutable_variant_object()
         ("len1", 20)
         ("len2", 0)
         ("payer", alice_account)
      ),
      unauthorized_ram_usage_increase,
      fc_exception_message_starts_with( "unprivileged contract cannot increase RAM usage of another account that has not authorized the action" )
   );

   // Now can migrate data from table1 to table2 paid by another account
   // in a RAM usage neutral way without the authority of that account.
   c.push_action( tester1_account, "setdata"_n, bob_auths, mutable_variant_object()
      ("len1", 0)
      ("len2", 10)
      ("payer", alice_account)
   );

   // Now can also migrate data from table2 to table1 paid by another account
   // in a RAM usage neutral way even within a notification .
   c.push_action( tester2_account, "notifysetdat"_n, bob_auths, mutable_variant_object()
      ("acctonotify", "tester1")
      ("len1", 10)
      ("len2", 0)
      ("payer", "alice")
   );

   // Of course it should also be possible to migrate data from table1 to table2 paid by another account
   // in a way that reduces RAM usage as well, even within a notification.
   c.push_action( tester2_account, "notifysetdat"_n, bob_auths, mutable_variant_object()
      ("acctonotify", "tester1")
      ("len1", 0)
      ("len2", 5)
      ("payer", "alice")
   );

   // It should also still be possible for the receiver to take over payment of the RAM
   // if it is necessary to increase RAM usage without the authorization of the original payer.
   // This should all be possible to do even within a notification.
   c.push_action( tester2_account, "notifysetdat"_n, bob_auths, mutable_variant_object()
      ("acctonotify", "tester1")
      ("len1", 10)
      ("len2", 10)
      ("payer", "tester1")
   );

   c.produce_block();

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( producer_keys ) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   c.create_account("prod"_n);
   c.produce_block();

   // A proposed schedule no longer screens key types. The rule lives on the signing side, where
   // every key recovered from a block signature must be K1 or R1, so a producer holding one of
   // these can be scheduled and simply never signs -- see producer_schedule_tests.
   const std::vector<public_key_type> unsignable_keys = {
      public_key_type::from_string("PUB_WA_WdCPfafVNxVMiW5ybdNs83oWjenQXvSt1F49fg9mv7qrCiRwHj5b38U3ponCFWxQTkDsMC"s),
      public_key_type::from_string("0x04e68acfc0253a10620dff706b0a1b1f1f5833ea3beb3bde2250d5f271f3563606672ebc45e0b7ea2e816ecb70ca03137b1c9476eec63d4632e990020b7b6fba39"s, public_key::key_type::em),
      public_key_type::from_string("PUB_ED_7mHKCLbBMeMF7ew5C7teVeCrk8HvZafdAvmzfoecosrk"s),
      public_key_type::from_string("PUB_BLS_sGOyYNtpmmjfsNbQaiGJrPxeSg9sdx0nRtfhI_KnWoACXLL53FIf1HjpcN8wX0cYQyOE60NLSI9iPY8mIlT4GkiFMT3ez7j2IbBBzR0D1MthC0B_fYlgYWwjcbqCOowSaH48KA"s)
   };

   for( const auto& key : unsignable_keys ) {
      vector<legacy::producer_key> prodsched = {{"prod"_n, key}};
      BOOST_CHECK_NO_THROW(
         c.push_action(config::system_account_name, "setprodkeys"_n, config::system_account_name,
                       fc::mutable_variant_object()("schedule", prodsched))
      );
   }

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( webauthn_create_account ) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   signed_transaction trx;
   c.set_transaction_headers(trx);
   authority auth = authority(public_key_type::from_string("PUB_WA_WdCPfafVNxVMiW5ybdNs83oWjenQXvSt1F49fg9mv7qrCiRwHj5b38U3ponCFWxQTkDsMC"s));

   trx.actions.emplace_back(vector<permission_level>{{config::system_account_name,config::active_name}},
                              newaccount{
                                 .creator  = config::system_account_name,
                                 .name     = "waaccount"_n,
                                 .owner    = auth,
                                 .active   = auth,
                              });

   c.set_transaction_headers(trx);
   trx.sign(get_private_key(config::system_account_name, "active"), c.control->get_chain_id());

   c.produce_block();
   c.push_transaction(trx);
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( webauthn_update_account_auth ) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   c.create_account("billy"_n);
   c.produce_block();

   c.set_authority("billy"_n, config::active_name, authority(public_key_type::from_string("PUB_WA_WdCPfafVNxVMiW5ybdNs83oWjenQXvSt1F49fg9mv7qrCiRwHj5b38U3ponCFWxQTkDsMC"s)));
} FC_LOG_AND_RETHROW() }

/*
   For the following two recover_key wasm tests:
   Given digest a2256be721c7d090ba13d6c37eee2a06c663473a40950d4f64f0a762dbe13d49
   And signature SIG_WA_2AAAuLJS3pLPgkQQPqLsehL6VeRBaAZS7NYM91UYRUrSAEfUvzKN7DCSwhjsDqe74cZNWKUU
                 GAHGG8ddSA7cvUxChbfKxLSrDCpwe6MVUqz4PDdyCt5tXhEJmKekxG1o1ucY3LVj8Vi9rRbzAkKPCzW
                 qC8cPcUtpLHNG8qUKkQrN4Xuwa9W8rsBiUKwZv1ToLyVhLrJe42pvHYBXicp4E8qec5E4m6SX11KuXE
                 RFcV48Mhiie2NyaxdtNtNzQ5XZ5hjBkxRujqejpF4SNHvdAGKRBbvhkiPLA25FD3xoCbrN26z72
   Should recover to pubkey PUB_WA_WdCPfafVNxVMiW5ybdNs83oWjenQXvSt1F49fg9mv7qrCiRwHj5b38U3ponCFWxQTkDsMC
*/

static const char webauthn_recover_key_wast[] = R"=====(
(module
 (import "env" "recover_key" (func $recover_key (param i32 i32 i32 i32 i32 i32) (result i32)))
 (memory $0 1)
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
   (if (i32.lt_s
      (call $recover_key
         (i32.const 8)
         (i32.const 32)
         (i32.const 40)
         (i32.const 220)
         (i32.const 1024)
         (i32.const 1024)
      )
      (i32.const 0)) (then (unreachable))
   )
 )
 (data (i32.const 8) "\a2\25\6b\e7\21\c7\d0\90\ba\13\d6\c3\7e\ee\2a\06\c6\63\47\3a\40\95\0d\4f\64\f0\a7\62\db\e1\3d\49")
 (data (i32.const 40) "\02\20\D9\13\2B\BD\B2\19\E4\E2\D9\9A\F9\C5\07\E3\59\7F\86\B6\15\81\4F\36\67\2D\50\10\34\86\17\92\BB\CF\21\A4\6D\1A\2E\B1\2B\AC\E4\A2\91\00\B9\42\F9\87\49\4F\3A\EF\C8\EF\B2\D5\AF\4D\4D\8D\E3\E0\87\15\25\AA\14\90\5A\F6\0C\A1\7A\1B\B8\0E\0C\F9\C3\B4\69\08\A0\F1\4F\72\56\7A\2F\14\0C\3A\3B\D2\EF\07\4C\01\00\00\00\6D\73\7B\22\6F\72\69\67\69\6E\22\3A\22\68\74\74\70\73\3A\2F\2F\6B\65\6F\73\64\2E\69\6E\76\61\6C\69\64\22\2C\22\74\79\70\65\22\3A\22\77\65\62\61\75\74\68\6E\2E\67\65\74\22\2C\22\63\68\61\6C\6C\65\6E\67\65\22\3A\22\6F\69\56\72\35\79\48\48\30\4A\43\36\45\39\62\44\66\75\34\71\42\73\5A\6A\52\7A\70\41\6C\51\31\50\5A\50\43\6E\59\74\76\68\50\55\6B\3D\22\7D")
)
)=====";

BOOST_AUTO_TEST_CASE( webauthn_recover_key ) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   c.create_account("bob"_n);
   c.set_code("bob"_n, webauthn_recover_key_wast);
   c.produce_block();

   signed_transaction trx;
   action act;
   act.account = "bob"_n;
   act.name = ""_n;
   act.authorization = vector<permission_level>{{"bob"_n,config::active_name}};
   trx.actions.push_back(act);

   c.set_transaction_headers(trx);
   trx.sign(c.get_private_key( "bob"_n, "active" ), c.get_chain_id());
   c.push_transaction(trx);

} FC_LOG_AND_RETHROW() }

static const char webauthn_assert_recover_key_wast[] = R"=====(
(module
 (import "env" "assert_recover_key" (func $assert_recover_key (param i32 i32 i32 i32 i32 i32)))
 (memory $0 1)
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
   (call $assert_recover_key
      (i32.const 8)
      (i32.const 32)
      (i32.const 40)
      (i32.const 220)
      (i32.const 1024)
      (i32.const 49)
   )
 )
 (data (i32.const 8) "\a2\25\6b\e7\21\c7\d0\90\ba\13\d6\c3\7e\ee\2a\06\c6\63\47\3a\40\95\0d\4f\64\f0\a7\62\db\e1\3d\49")
 (data (i32.const 40) "\02\20\D9\13\2B\BD\B2\19\E4\E2\D9\9A\F9\C5\07\E3\59\7F\86\B6\15\81\4F\36\67\2D\50\10\34\86\17\92\BB\CF\21\A4\6D\1A\2E\B1\2B\AC\E4\A2\91\00\B9\42\F9\87\49\4F\3A\EF\C8\EF\B2\D5\AF\4D\4D\8D\E3\E0\87\15\25\AA\14\90\5A\F6\0C\A1\7A\1B\B8\0E\0C\F9\C3\B4\69\08\A0\F1\4F\72\56\7A\2F\14\0C\3A\3B\D2\EF\07\4C\01\00\00\00\6D\73\7B\22\6F\72\69\67\69\6E\22\3A\22\68\74\74\70\73\3A\2F\2F\6B\65\6F\73\64\2E\69\6E\76\61\6C\69\64\22\2C\22\74\79\70\65\22\3A\22\77\65\62\61\75\74\68\6E\2E\67\65\74\22\2C\22\63\68\61\6C\6C\65\6E\67\65\22\3A\22\6F\69\56\72\35\79\48\48\30\4A\43\36\45\39\62\44\66\75\34\71\42\73\5A\6A\52\7A\70\41\6C\51\31\50\5A\50\43\6E\59\74\76\68\50\55\6B\3D\22\7D")
 (data (i32.const 1024) "\02\02\20\B9\DA\B5\12\E8\92\39\2A\44\A9\F4\1F\94\33\C9\FB\D8\0D\B8\64\E9\DF\58\89\C2\40\7D\B3\AC\BB\9F\01\0D\6B\65\6F\73\64\2E\69\6E\76\61\6C\69\64")
)
)=====";

BOOST_AUTO_TEST_CASE( webauthn_assert_recover_key ) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   c.create_account("bob"_n);
   c.set_code("bob"_n, webauthn_assert_recover_key_wast);
   c.produce_block();

   signed_transaction trx;
   action act;
   act.account = "bob"_n;
   act.name = ""_n;
   act.authorization = vector<permission_level>{{"bob"_n,config::active_name}};
   trx.actions.push_back(act);

   c.set_transaction_headers(trx);
   trx.sign(c.get_private_key( "bob"_n, "active" ), c.get_chain_id());
   c.push_transaction(trx);

} FC_LOG_AND_RETHROW() }

/// Calls set_proposed_producers with a packed vector<producer_authority> placed at address 8.
static std::string set_proposed_producers_wast(const bytes& packed_producers) {
   return fmt::format(R"=====(
(module
 (import "env" "set_proposed_producers" (func $set_proposed_producers (param i32 i32)))
 (memory $0 1)
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
   (call $set_proposed_producers (i32.const 8) (i32.const {}))
 )
 (data (i32.const 8) "{}")
)
)=====", packed_producers.size(), sysio::test_utils::to_wast_string(packed_producers));
}

BOOST_AUTO_TEST_CASE( set_proposed_producers_test ) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   const auto& alice_account = account_name("alice");
   c.create_accounts( {alice_account} );
   c.produce_block();

   const std::vector<producer_authority> producers{
      producer_authority{alice_account, block_signing_authority_v0{1, {{c.get_public_key(alice_account, "active"), 1}}}}};
   const std::string wast = set_proposed_producers_wast(fc::raw::pack(producers));

   // ensure set_proposed_producers resolves
   c.set_code( alice_account, wast.c_str() );

   // ensure it requires privilege
   BOOST_REQUIRE_EQUAL(
           c.push_action(action({{ alice_account, permission_name("active") }}, alice_account, action_name(), {} ), alice_account.to_uint64_t()),
           "alice does not have permission to call this API"
   );

   c.set_privileged(alice_account);

   //ensure it can be called w/ privilege
   BOOST_REQUIRE_EQUAL(c.push_action(action({{ alice_account, permission_name("active") }}, alice_account, action_name(), {} ), alice_account.to_uint64_t()), c.success());

   c.produce_block();
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( producer_schedule_change_extension_test ) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   c.produce_blocks(2);

   // sync a remote node into this chain
   tester remote( setup_policy::none );
   push_blocks(c, remote);

   remote.push_block(c.produce_block());

   auto last_legacy_block = c.produce_block();
   remote.push_block(last_legacy_block);

   // propagate header awareness of the activation.
   auto first_new_block = c.produce_block();

   remote.push_block(first_new_block);
   remote.push_block(c.produce_block());
} FC_LOG_AND_RETHROW() }

static const char import_set_action_return_value_wast[] = R"=====(
(module
 (import "env" "set_action_return_value" (func $set_action_return_value (param i32 i32)))
 (memory $0 1)
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
   (call $set_action_return_value
     (i32.const 0)
     (i32.const 43)
   )
 )
 (data (i32.const 8) "\01\00\00\00\00\00\85\5C\34\00\03\EB\CF\44\B4\5A\71\D4\F2\25\76\8F\60\2D\1E\2E\2B\25\EF\77\9E\E9\89\7F\E7\44\BF\1A\16\E8\54\23\D5")
)
)=====";

BOOST_AUTO_TEST_CASE( set_action_return_value_test ) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   const auto& alice_account = account_name("alice");
   c.create_accounts( {alice_account} );
   c.produce_block();

   // ensure resolves
   c.set_code( alice_account, import_set_action_return_value_wast );

   // ensure it can be called
   BOOST_REQUIRE_EQUAL(c.push_action(action({{ alice_account, permission_name("active") }}, alice_account, action_name(), {} ), alice_account.to_uint64_t()), c.success());

   c.produce_block();
} FC_LOG_AND_RETHROW() }

static const char import_get_parameters_packed_wast[] = R"=====(
(module
 (import "env" "get_parameters_packed" (func $get_parameters_packed (param i32 i32 i32 i32)(result i32)))
 (memory $0 1)
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
   (drop
      (call $get_parameters_packed
         (i32.const 0)
         (i32.const 1)
         (i32.const 4)
         (i32.const 0)
      )
   )
 )
 (data (i32.const 0) "\00\00\00\00\00\00\00\00")
)
)=====";

BOOST_AUTO_TEST_CASE( get_parameters_packed_test ) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   c.produce_block();

   // created while sysio still runs the bios, which gives it the finite limits its ROA policy needs
   const auto alice_account = account_name("alice");
   c.create_accounts( {alice_account} );
   c.produce_block();

   // ensure get_parameters_packed resolves
   c.set_code( config::system_account_name, import_get_parameters_packed_wast );

   // ensure get_parameters_packed can be called
   auto action_priv = action( {//vector of permission_level
                                 { config::system_account_name,
                                    permission_name("active") }
                              },
                              config::system_account_name,
                              action_name(),
                              {} );
   BOOST_REQUIRE_EQUAL(c.push_action(std::move(action_priv), config::system_account_name.to_uint64_t()), c.success());

   c.produce_block();

   c.set_code( alice_account, import_get_parameters_packed_wast );
   auto action_non_priv = action( {//vector of permission_level
                                    { alice_account,
                                      permission_name("active") }
                                  },
                                  alice_account,
                                  action_name(),
                                  {} );
   //ensure priviledged intrinsic cannot be called by regular account
   BOOST_REQUIRE_EQUAL(c.push_action(std::move(action_non_priv), alice_account.to_uint64_t()),
                       c.error("alice does not have permission to call this API"));

} FC_LOG_AND_RETHROW() }

static const char import_set_parameters_packed_wast[] = R"=====(
(module
 (import "env" "set_parameters_packed" (func $set_parameters_packed (param i32 i32)))
 (memory $0 1)
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
   (call $set_parameters_packed
         (i32.const 0)
         (i32.const 1)
   )
 )
 (data (i32.const 0) "\00\00\00\00")
)
)=====";

BOOST_AUTO_TEST_CASE( set_parameters_packed_test ) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   // created while sysio still runs the bios, which gives it the finite limits its ROA policy needs
   const auto alice_account = account_name("alice");
   c.create_accounts( {alice_account} );
   c.produce_block();

   // ensure set_parameters_packed resolves
   c.set_code( config::system_account_name, import_set_parameters_packed_wast );

   // ensure set_parameters_packed can be called
   auto action_priv = action( {//vector of permission_level
                                 { config::system_account_name,
                                    permission_name("active") }
                              },
                              config::system_account_name,
                              action_name(),
                              {} );
   BOOST_REQUIRE_EQUAL(c.push_action(std::move(action_priv), config::system_account_name.to_uint64_t()), c.success());

   c.produce_block();

   c.set_code( alice_account, import_set_parameters_packed_wast );
   auto action_non_priv = action( {//vector of permission_level
                                    { alice_account,
                                      permission_name("active") }
                                  },
                                  alice_account,
                                  action_name(),
                                  {} );
   //ensure priviledged intrinsic cannot be called by regular account
   BOOST_REQUIRE_EQUAL(c.push_action(std::move(action_non_priv), alice_account.to_uint64_t()),
                       c.error("alice does not have permission to call this API"));
} FC_LOG_AND_RETHROW() }


static const char import_set_finalizers_wast[] = R"=====(
(module
 (import "env" "set_finalizers" (func $set_finalizers (param i64 i32 i32)))
 (memory $0 1)
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
   (call $set_finalizers
         (i64.const 0)
         (i32.const 0)
         (i32.const 4)
   )
 )
 (data (i32.const 0) "\00\00\00\00")
)
)=====";

BOOST_AUTO_TEST_CASE(set_finalizers_test) { try {
   tester c( setup_policy::preactivate_feature_and_new_bios );

   const auto alice_account = account_name("alice");
   c.create_accounts( {alice_account} );
   c.produce_block();

   // ensure set_finalizers resolves, forward setcode enabled so will call automatically
   // if able to call then will get error on unpacking field `threshold`, top message of: 'read datastream of length 4 over by -3'
   BOOST_CHECK_EXCEPTION( c.set_code( config::system_account_name, import_set_finalizers_wast ),
                          fc::out_of_range_exception,
                          fc_exception_message_contains( "read datastream of length 4 over by -3" ) );

   c.produce_block();


   c.set_code( alice_account, import_set_finalizers_wast );
   auto action_non_priv = action( {//vector of permission_level
                                    { alice_account,
                                      permission_name("active") }
                                  },
                                  alice_account,
                                  action_name(),
                                  {} );
   //ensure privileged host function cannot be called by regular account
   BOOST_REQUIRE_EQUAL(c.push_action(std::move(action_non_priv), alice_account.to_uint64_t()),
                       c.error("alice does not have permission to call this API"));
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_SUITE_END()
