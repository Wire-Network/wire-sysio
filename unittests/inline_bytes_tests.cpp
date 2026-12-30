#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/testing/tester.hpp>

#include <test_contracts.hpp>
#include <test_utils.hpp>

#include <boost/test/unit_test.hpp>

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::testing;
using namespace test_utils;
using mvo = fc::mutable_variant_object;

namespace {

/// Packed size of the one inline action test_api's `test_transaction::send_action_512k` sends.
constexpr uint32_t max_size_inline_action_bytes = 512 * 1024;

/// test_api on `testapi`, with `acc1` and `acc2` to notify, and chain_config::max_transaction_inline_bytes set through
/// sysio.bios setparams.
struct inline_bytes_tester : validating_tester {
   inline_bytes_tester() {
      create_accounts( { "testapi"_n, "acc1"_n, "acc2"_n } );
      produce_block();
      set_code( "testapi"_n, test_contracts::test_api_wasm() );
      produce_block();
   }

   void set_inline_bytes_cap( uint32_t bytes ) {
      auto cfg = control->get_global_properties().configuration;
      cfg.max_transaction_inline_bytes = bytes;
      push_action( config::system_account_name, "setparams"_n, config::system_account_name, mvo()( "params", cfg ) );
      produce_block();
   }

   /// The input action of test_api's `require_notice_list` for `recipients`, its data padded by `padding` bytes.
   static action notice_list( const std::vector<name>& recipients, size_t padding ) {
      action act( { { "testapi"_n, config::active_name } },
                  test_api_action<WASM_TEST_ACTION( "test_action", "require_notice_list" )>{} );
      act.data = fc::raw::pack( recipients );
      act.data.resize( act.data.size() + padding, 'x' );
      return act;
   }

   transaction_trace_ptr push_notice_list( const action& act ) {
      return CALL_TEST_FUNCTION( *this, "test_action", "require_notice_list", act.data );
   }
};

} // namespace

BOOST_AUTO_TEST_SUITE(inline_bytes_tests)

BOOST_FIXTURE_TEST_CASE( genesis_cap, inline_bytes_tester ) try {
   BOOST_TEST( control->get_global_properties().configuration.max_transaction_inline_bytes ==
               config::default_max_transaction_inline_bytes );
} FC_LOG_AND_RETHROW()

// An inline action fits a cap of exactly its packed size, in every transaction, and fails one byte below it.
BOOST_FIXTURE_TEST_CASE( inline_action_at_the_cap, inline_bytes_tester ) try {
   set_inline_bytes_cap( max_size_inline_action_bytes );
   for( int i = 0; i < 2; ++i ) {
      auto trace = CALL_TEST_FUNCTION( *this, "test_transaction", "send_action_512k", {} );
      BOOST_REQUIRE_EQUAL( trace->action_traces.size(), 2u );
      BOOST_TEST( fc::raw::pack_size( trace->action_traces[1].act ) == max_size_inline_action_bytes );
   }

   set_inline_bytes_cap( max_size_inline_action_bytes - 1 );
   BOOST_CHECK_EXCEPTION( CALL_TEST_FUNCTION( *this, "test_transaction", "send_action_512k", {} ),
                          inline_action_too_big,
                          fc_exception_message_contains( "carry 524288 bytes, the limit is 524287" ) );
} FC_LOG_AND_RETHROW()

// Each notification counts its copy of the action. The input action itself is not counted.
BOOST_FIXTURE_TEST_CASE( notifications_count_and_input_actions_do_not, inline_bytes_tester ) try {
   const uint32_t cap = config::min_max_transaction_inline_bytes;
   set_inline_bytes_cap( cap );

   const action unnotified = notice_list( {}, cap + 1 );
   BOOST_REQUIRE_GT( fc::raw::pack_size( unnotified ), cap );
   BOOST_TEST( push_notice_list( unnotified )->action_traces.size() == 1u );

   const size_t padding = cap / 2 + 1;
   const action one = notice_list( { "acc1"_n }, padding );
   BOOST_REQUIRE_LE( fc::raw::pack_size( one ), cap );
   auto trace = push_notice_list( one );
   BOOST_REQUIRE_EQUAL( trace->action_traces.size(), 2u );
   BOOST_TEST( trace->action_traces[1].receiver == "acc1"_n );

   const action two = notice_list( { "acc1"_n, "acc2"_n }, padding );
   const size_t copied = 2 * fc::raw::pack_size( two );
   BOOST_REQUIRE_GT( copied, cap );
   BOOST_CHECK_EXCEPTION( push_notice_list( two ), inline_action_too_big,
                          fc_exception_message_contains( "carry " + std::to_string( copied ) + " bytes, the limit is " +
                                                         std::to_string( cap ) ) );
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
