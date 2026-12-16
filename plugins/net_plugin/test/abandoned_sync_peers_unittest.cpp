#include <sysio/net_plugin/abandoned_sync_peers.hpp>

#include <boost/test/unit_test.hpp>

#include <optional>

using sysio::abandoned_sync_peers;
using sysio::connection_id_t;

namespace {

constexpr connection_id_t trigger = 7;  ///< the peer whose block had the staged blocks checked
constexpr connection_id_t source  = 9;  ///< the sync source closed by the failed handoff
constexpr connection_id_t other   = 11; ///< a peer with no part in the failed handoff

} // namespace

BOOST_AUTO_TEST_SUITE(abandoned_sync_peers_tests)

/// The trigger's range ended just before the handoff failed, clearing the sync source, so no source was closed: the
/// trigger is still marked, and its next queued block, which does not link, is dropped without penalty.
BOOST_AUTO_TEST_CASE(trigger_is_abandoned_with_no_sync_source) {
   abandoned_sync_peers peers;
   BOOST_TEST(!peers.is_abandoned(trigger));
   peers.abandon(trigger, std::nullopt);
   BOOST_TEST(peers.is_abandoned(trigger));
   BOOST_TEST(!peers.is_abandoned(other));
}

BOOST_AUTO_TEST_CASE(trigger_and_closed_source_are_both_abandoned) {
   abandoned_sync_peers peers;
   peers.abandon(trigger, source);
   BOOST_TEST(peers.is_abandoned(trigger));
   BOOST_TEST(peers.is_abandoned(source));
   BOOST_TEST(!peers.is_abandoned(other));
}

/// A block of the peer's that links ends its exemption: its later unlinkable blocks are rejected as any other peer's.
BOOST_AUTO_TEST_CASE(a_block_that_links_ends_the_exemption) {
   abandoned_sync_peers peers;
   peers.abandon(trigger, source);
   peers.linked(trigger);
   BOOST_TEST(!peers.is_abandoned(trigger));
   BOOST_TEST(peers.is_abandoned(source));
   peers.linked(other); // no effect
   BOOST_TEST(peers.is_abandoned(source));
   peers.linked(source);
   BOOST_TEST(!peers.is_abandoned(source));
}

/// Sync starts over from the root at each failed handoff, so a later one replaces the peers of an earlier one.
BOOST_AUTO_TEST_CASE(a_later_failed_handoff_replaces_the_peers) {
   abandoned_sync_peers peers;
   peers.abandon(trigger, source);
   peers.abandon(other, std::nullopt);
   BOOST_TEST(peers.is_abandoned(other));
   BOOST_TEST(!peers.is_abandoned(trigger));
   BOOST_TEST(!peers.is_abandoned(source));
}

BOOST_AUTO_TEST_CASE(trigger_that_was_also_the_source) {
   abandoned_sync_peers peers;
   peers.abandon(trigger, trigger);
   BOOST_TEST(peers.is_abandoned(trigger));
   peers.linked(trigger);
   BOOST_TEST(!peers.is_abandoned(trigger));
}

BOOST_AUTO_TEST_SUITE_END()
