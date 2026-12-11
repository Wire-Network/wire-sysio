#include <sysio/net_plugin/sync_ahead.hpp>

#include <boost/test/unit_test.hpp>

#include <cstdint>
#include <limits>

using sysio::chain::block_num_type;
using sysio::sync_next_range_fits;

namespace {

constexpr uint32_t       span      = 1'000;                                         ///< sync-fetch-span
constexpr block_num_type peer_root = 1'000'000; ///< a fork database root far beyond the requested ranges
constexpr block_num_type top_num   = std::numeric_limits<block_num_type>::max(); ///< highest block number

} // namespace

BOOST_AUTO_TEST_SUITE(sync_ahead_tests)

BOOST_AUTO_TEST_CASE(whole_range_landing_before_any_of_it_is_applied_may_request_the_next) {
   // 1001..2000 has arrived and the chain head is still 1000: 2001..3000 ends exactly two spans past the head
   BOOST_TEST(sync_next_range_fits(2'001, peer_root, 1'000, span));
}

BOOST_AUTO_TEST_CASE(more_than_a_span_waiting_holds_off) {
   // 1001..3000 has arrived with the head at 1999: 3001..4000 would end more than two spans past the head
   BOOST_TEST(!sync_next_range_fits(3'001, peer_root, 1'999, span));
   BOOST_TEST(sync_next_range_fits(3'001, peer_root, 2'000, span)); // the older range is applied: one span buffered
}

BOOST_AUTO_TEST_CASE(blocks_from_other_peers_count_against_the_limit) {
   // span 10, head 110, last request ending at 120, and another peer carried the next expected block to 126: a delayed
   // duplicate of 120 must not request 126..135, 25 blocks past the head against a limit of 20
   BOOST_TEST(!sync_next_range_fits(126, peer_root, 110, 10));
   BOOST_TEST(sync_next_range_fits(126, peer_root, 115, 10)); // 126..135 ends exactly 20 past the head
   BOOST_TEST(sync_next_range_fits(126, 130, 110, 10));       // a range capped at the known root fits
}

BOOST_AUTO_TEST_CASE(nothing_past_the_known_root_to_request) {
   // span 10, head 115, another peer delivered through the known root of 125: a request would be 126..125, so catch-up
   // must finish applying the queued blocks instead of resetting on an empty range
   BOOST_TEST(!sync_next_range_fits(126, 125, 115, 10));
   BOOST_TEST(sync_next_range_fits(125, 125, 115, 10)); // the root itself is still missing
}

BOOST_AUTO_TEST_CASE(head_at_or_past_the_received_blocks) {
   BOOST_TEST(sync_next_range_fits(2'001, peer_root, 2'000, span));
   BOOST_TEST(sync_next_range_fits(2'001, peer_root, 2'500, span));
}

BOOST_AUTO_TEST_CASE(span_of_zero_or_one_block) {
   BOOST_TEST(sync_next_range_fits(11, peer_root, 10, 1));  // 11..11 ends 1 past the head
   BOOST_TEST(sync_next_range_fits(12, peer_root, 10, 1));  // 12..12 ends 2 past the head
   BOOST_TEST(!sync_next_range_fits(13, peer_root, 10, 1)); // 13..13 ends 3 past the head
   BOOST_TEST(sync_next_range_fits(11, peer_root, 10, 0));  // a zero span asks for nothing beyond the head
   BOOST_TEST(sync_next_range_fits(0, 0, 0, 0));
}

BOOST_AUTO_TEST_CASE(extreme_block_numbers_do_not_wrap) {
   // near the top the end is capped at the known root rather than wrapped
   BOOST_TEST(sync_next_range_fits(top_num - 9, top_num, top_num - 20, span));
   BOOST_TEST(!sync_next_range_fits(top_num - 9, top_num, 0, span));
   BOOST_TEST(sync_next_range_fits(top_num, top_num, top_num, span));
}

BOOST_AUTO_TEST_SUITE_END()
