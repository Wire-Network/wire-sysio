#include <sysio/net_plugin/sync_ahead.hpp>

#include <boost/test/unit_test.hpp>

#include <magic_enum/magic_enum.hpp>

#include <limits>
#include <ostream>

namespace sysio {

/// Prints a sync_ahead_t by name in test diagnostics.
inline std::ostream& operator<<(std::ostream& os, sync_ahead_t ahead) {
   return os << magic_enum::enum_name(ahead);
}

} // namespace sysio

using sysio::sync_ahead_check;
using sysio::sync_ahead_t;
using sysio::sync_recheck_num;
using sysio::chain::block_num_type;

namespace {

constexpr uint32_t       span      = 10;        ///< sync-fetch-span
constexpr block_num_type far_root  = 1'000'000; ///< a known root far beyond the ranges requested
constexpr block_num_type top_num   = std::numeric_limits<block_num_type>::max(); ///< highest block number

} // namespace

BOOST_AUTO_TEST_SUITE(sync_ahead_tests)

/// 111..120 has arrived whole with the head at 110: the next range waits for the first block of it to be applied.
BOOST_AUTO_TEST_CASE(whole_range_waiting_holds_off_until_its_first_block_is_applied) {
   constexpr block_num_type last_requested = 120;
   constexpr block_num_type next_expected  = 121;
   BOOST_TEST(sync_ahead_check(sync_recheck_num(110, next_expected), last_requested, far_root, next_expected, 110,
                               span) == sync_ahead_t::too_far_ahead);
   BOOST_TEST(sync_ahead_check(sync_recheck_num(111, next_expected), last_requested, far_root, next_expected, 111,
                               span) == sync_ahead_t::allowed);
}

/// Applying a block rechecks from the newest block received in order, so the next range is requested while the last
/// one is applied; judged from the applied block, it would wait until the whole range was applied.
BOOST_AUTO_TEST_CASE(applied_block_rechecks_from_the_newest_block_received) {
   constexpr block_num_type last_requested = 120;
   constexpr block_num_type next_expected  = 121;
   BOOST_TEST(sync_recheck_num(111, next_expected) == 120u);
   BOOST_TEST(sync_ahead_check(111, last_requested, far_root, next_expected, 111, span) == sync_ahead_t::not_due);
}

/// Restarting 111..120 with 111..115 buffered, a peer still serving the old request continues at 116, so 116..120
/// arrive out of order and the next expected block stays at 111: once 120 is applied the range is requested again.
BOOST_AUTO_TEST_CASE(out_of_order_range_is_requested_again_once_its_end_is_applied) {
   constexpr block_num_type known_root     = 150;
   constexpr block_num_type last_requested = 120;
   constexpr block_num_type next_expected  = 111;
   BOOST_TEST(sync_recheck_num(115, next_expected) == 115u);
   BOOST_TEST(sync_ahead_check(sync_recheck_num(115, next_expected), last_requested, known_root, next_expected, 115,
                               span) == sync_ahead_t::not_due);
   BOOST_TEST(sync_recheck_num(120, next_expected) == 120u);
   BOOST_TEST(sync_ahead_check(sync_recheck_num(120, next_expected), last_requested, known_root, next_expected, 120,
                               span) == sync_ahead_t::allowed);
}

/// Another peer delivered through the known root of 125: a request would be for 126..125, an empty range that resets
/// catch-up, so none is due and the queued blocks finish catch-up.
BOOST_AUTO_TEST_CASE(nothing_past_the_known_root_to_request) {
   constexpr block_num_type known_root     = 125;
   constexpr block_num_type last_requested = 120;
   BOOST_TEST(sync_ahead_check(125, last_requested, known_root, 126, 118, span) == sync_ahead_t::not_due);
   BOOST_TEST(sync_ahead_check(125, known_root, known_root, 126, 118, span) == sync_ahead_t::not_due);
   // the root itself is still missing
   BOOST_TEST(sync_ahead_check(124, last_requested, known_root, 125, 118, span) == sync_ahead_t::allowed);
}

/// A received block is judged by its own number: one another peer delivers past the outstanding 121..130 holds off
/// while it is a span or more ahead of the head, rather than requesting 121..130 again.
BOOST_AUTO_TEST_CASE(block_far_past_the_outstanding_range_holds_off) {
   constexpr block_num_type last_requested = 130;
   constexpr block_num_type next_expected  = 121;
   BOOST_TEST(sync_ahead_check(131, last_requested, far_root, next_expected, 110, span) == sync_ahead_t::too_far_ahead);
   BOOST_TEST(sync_ahead_check(129, last_requested, far_root, next_expected, 125, span) == sync_ahead_t::not_due);
}

BOOST_AUTO_TEST_CASE(block_numbers_at_the_ends_do_not_wrap) {
   BOOST_TEST(sync_recheck_num(0, 0) == 0u);
   BOOST_TEST(sync_recheck_num(0, 1) == 0u);
   BOOST_TEST(sync_recheck_num(top_num, top_num) == top_num);
   BOOST_TEST(sync_ahead_check(top_num - 1, top_num - 1, top_num, top_num, top_num - 5, span) == sync_ahead_t::allowed);
   BOOST_TEST(sync_ahead_check(top_num, top_num, top_num, top_num, 0, span) == sync_ahead_t::not_due);
}

BOOST_AUTO_TEST_SUITE_END()
