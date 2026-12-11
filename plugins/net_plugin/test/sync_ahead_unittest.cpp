#include <sysio/net_plugin/sync_ahead.hpp>

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <limits>

using sysio::chain::block_num_type;
using sysio::sync_ahead_within_span;

namespace {

constexpr uint32_t       span    = 1'000;                                         ///< sync-fetch-span
constexpr block_num_type top_num = std::numeric_limits<block_num_type>::max(); ///< highest block number

} // namespace

BOOST_AUTO_TEST_SUITE(sync_ahead_tests)

BOOST_AUTO_TEST_CASE(whole_range_landing_before_any_of_it_is_applied_may_request_the_next) {
   // 1001..2000 has arrived and the chain head is still 1000: exactly one span waits
   BOOST_TEST(sync_ahead_within_span(2'000, 1'000, span));
}

BOOST_AUTO_TEST_CASE(more_than_a_span_waiting_holds_off) {
   // 1001..3000 has arrived with the head at 1999: 1001 blocks wait, so a request now would hold more than two spans
   BOOST_TEST(!sync_ahead_within_span(3'000, 1'999, span));
   BOOST_TEST(sync_ahead_within_span(3'000, 2'000, span)); // the older range is applied: one span left buffered
}

BOOST_AUTO_TEST_CASE(head_at_or_past_the_received_blocks_waits_for_nothing) {
   BOOST_TEST(sync_ahead_within_span(2'000, 2'000, span));
   BOOST_TEST(sync_ahead_within_span(2'000, 2'500, span));
   BOOST_TEST(sync_ahead_within_span(0, 0, 0));
}

BOOST_AUTO_TEST_CASE(span_of_zero_or_one_block) {
   BOOST_TEST(!sync_ahead_within_span(11, 10, 0));
   BOOST_TEST(sync_ahead_within_span(11, 10, 1));
   BOOST_TEST(!sync_ahead_within_span(12, 10, 1));
}

BOOST_AUTO_TEST_CASE(extreme_block_numbers_do_not_wrap) {
   BOOST_TEST(!sync_ahead_within_span(top_num, 0, span));
   BOOST_TEST(sync_ahead_within_span(top_num, top_num - span, span));
   BOOST_TEST(sync_ahead_within_span(0, top_num, span));
}

BOOST_AUTO_TEST_SUITE_END()
