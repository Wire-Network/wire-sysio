#include <boost/test/unit_test.hpp>
#include <sysio/net_plugin/net_utils.hpp>

using namespace sysio;
using namespace sysio::net_utils;

namespace {

/// Timestamp and number of this node's irreversible block.
const fc::time_point root_time = fc::time_point::from_iso_string("2026-01-01T00:00:00.000");
constexpr chain::block_num_type root_num = 1000;

/// Duration of one block slot, and the slots within the tolerated clock skew.
constexpr fc::microseconds block_interval = fc::milliseconds(chain::config::block_interval_ms);
constexpr uint64_t skew_slots = chain::config::allowed_clock_skew.count() / chain::config::block_interval_us;

} // namespace

BOOST_AUTO_TEST_SUITE(highest_reachable_block)

// At the irreversible block's own time, only the tolerated clock skew leaves room for later blocks.
BOOST_AUTO_TEST_CASE(clock_skew_only) {
   BOOST_TEST(highest_reachable_block_num(root_num, root_time, root_time) == root_num + skew_slots);
}

// The number rises by one for each whole slot that passes.
BOOST_AUTO_TEST_CASE(one_block_per_slot) {
   const fc::time_point next_slot = root_time + block_interval;
   BOOST_TEST(highest_reachable_block_num(root_num, root_time, next_slot - fc::microseconds(1)) ==
              root_num + skew_slots);
   BOOST_TEST(highest_reachable_block_num(root_num, root_time, next_slot) == root_num + skew_slots + 1);
   BOOST_TEST(highest_reachable_block_num(root_num, root_time, root_time + fc::days(1)) ==
              root_num + skew_slots + 24 * 60 * 60 * 2);
}

// The block with the highest number is the latest one that is not from the future.
BOOST_AUTO_TEST_CASE(matches_block_from_the_future) {
   const fc::time_point now = root_time + fc::milliseconds(12'345);
   chain::block_header header;
   header.timestamp = chain::block_timestamp_type{root_time};
   header.timestamp.slot += highest_reachable_block_num(root_num, root_time, now) - root_num;
   BOOST_TEST(!header.is_from_the_future(now));
   ++header.timestamp.slot;
   BOOST_TEST(header.is_from_the_future(now));
}

// An irreversible block timestamped after the clock, past the tolerated skew, is still reached.
BOOST_AUTO_TEST_CASE(clock_behind_irreversible_block) {
   BOOST_TEST(highest_reachable_block_num(root_num, root_time, root_time - fc::minutes(1)) == root_num);
}

// The sum does not wrap at the largest block number.
BOOST_AUTO_TEST_CASE(largest_block_num) {
   constexpr chain::block_num_type max_num = std::numeric_limits<chain::block_num_type>::max();
   BOOST_TEST(highest_reachable_block_num(max_num, root_time, root_time) == uint64_t{max_num} + skew_slots);
}

BOOST_AUTO_TEST_SUITE_END()
