#include <boost/test/unit_test.hpp>       /* BOOST_AUTO_TEST_SUITE, etc. */

#include <sysio/testing/tester.hpp>       /* tester */
#include <sysio/chain/exceptions.hpp>     /* config_parse_error */

#include <test_contracts.hpp>             /* params_test_wasm, params_test_abi */

using namespace sysio;
using namespace sysio::testing;
using mvo = mutable_variant_object;

/**
 * sets params_test contract and activates all protocol features in default constructor
 */
class params_tester : public tester {
public:
   params_tester() : tester(){}
   params_tester(setup_policy policy) : tester(policy){}

   void setup(){
      //set parameters intrinsics are priviledged so we need system account here
      set_code(config::system_account_name, sysio::testing::test_contracts::params_test_wasm());
      set_abi(config::system_account_name, sysio::testing::test_contracts::params_test_abi());
      produce_block();
   }

   void action(name action_name, mvo mvo){
      push_action( config::system_account_name, action_name, config::system_account_name, mvo );
      produce_block();
   }
};

/**
 * this class is to setup protocol feature `blockchain_parameters` but not `action_return_value`
 */
class params_tester2 : public params_tester{
public:
   params_tester2() : params_tester(setup_policy::preactivate_feature_and_new_bios){
      produce_block();
   }

   void setup(){
      params_tester::setup();
   }
};

BOOST_AUTO_TEST_SUITE(params_tests)

BOOST_FIXTURE_TEST_CASE(main_test, params_tester){
   //no throw = success
   action("maintest"_n, mvo());
   //doesn't throw as we have all protocol features activated
   action("throwrvia1"_n, mvo());
   action("throwrvia2"_n, mvo());
}

BOOST_FIXTURE_TEST_CASE(throw_test, params_tester){
   BOOST_CHECK_THROW( [&]{action("setthrow1"_n, mvo());}(), chain::config_parse_error);
   BOOST_CHECK_THROW( [&]{action("setthrow2"_n, mvo());}(), fc::out_of_range_exception);
   BOOST_CHECK_THROW( [&]{action("setthrow3"_n, mvo());}(), chain::action_validate_exception);
   BOOST_CHECK_EXCEPTION( [&]{action("setthrow4"_n, mvo());}(), chain::action_validate_exception,
                          fc_exception_message_contains("max KV key size must be between") );
   BOOST_CHECK_EXCEPTION( [&]{action("setthrow5"_n, mvo());}(), chain::action_validate_exception,
                          fc_exception_message_contains("max KV secondary key size must be between") );
   BOOST_CHECK_EXCEPTION( [&]{action("throwstipend"_n, mvo());}(), chain::action_validate_exception,
                          fc_exception_message_contains("notify cpu stipend cannot exceed max transaction cpu usage") );
   BOOST_CHECK_EXCEPTION( [&]{action("throwinline"_n, mvo());}(), chain::action_validate_exception,
                          fc_exception_message_contains("max transaction inline bytes must be at least") );
   BOOST_CHECK_THROW( [&]{action("getthrow1"_n, mvo());}(), chain::config_parse_error);
   BOOST_CHECK_THROW( [&]{action("getthrow2"_n, mvo());}(), fc::out_of_range_exception);
   action("getshort"_n, mvo());
}

BOOST_FIXTURE_TEST_CASE(throw_test2, params_tester2){
   // these are supported at genesis for wire, so verify they don't throw
   [&]{action("throwrvia1"_n, mvo());}();
   [&]{action("throwrvia2"_n, mvo());}();
}

BOOST_AUTO_TEST_SUITE_END()
