#include <sysio/net_plugin/net_plugin.hpp>

#include <boost/test/unit_test.hpp>

#include <vector>

using counts_t = sysio::net_plugin::p2p_connection_counts;

namespace {

/// The connection members p2p_connection_counts reads
struct mock_connection {
   enum class bp_connection_type { non_bp, bp_config, bp_gossip, bp_gossip_validating };

   bool               is_connected  = false;
   bool               is_incoming   = false;
   bp_connection_type bp_connection = bp_connection_type::non_bp;

   bool connected() const { return is_connected; }
   bool incoming() const { return is_incoming; }
};

using bp_type = mock_connection::bp_connection_type;

/// @return the counts of one statistics pass over @p conns
counts_t count(const std::vector<mock_connection>& conns) {
   counts_t counts;
   for (const mock_connection& c : conns)
      counts.add(c);
   return counts;
}

void check_counts(const counts_t& counts, size_t peers, size_t clients, size_t bp_peers) {
   BOOST_CHECK_EQUAL(counts.peers, peers);
   BOOST_CHECK_EQUAL(counts.clients, clients);
   BOOST_CHECK_EQUAL(counts.bp_peers, bp_peers);
}

} // namespace

BOOST_AUTO_TEST_SUITE(p2p_connection_counts_tests)

// Connected ordinary connections count by direction: outgoing as peers, incoming as clients.
BOOST_AUTO_TEST_CASE(ordinary_connections_count_by_direction) {
   check_counts(count({{.is_connected = true, .is_incoming = false},
                       {.is_connected = true, .is_incoming = false},
                       {.is_connected = true, .is_incoming = true}}),
                2, 1, 0);
}

// A block producer connection counts in its direction and in bp_peers: an inbound producer is a client, never a peer.
BOOST_AUTO_TEST_CASE(producers_count_by_direction_and_as_bp_peers) {
   check_counts(count({{.is_connected = true, .is_incoming = true, .bp_connection = bp_type::bp_gossip},
                       {.is_connected = true, .is_incoming = false, .bp_connection = bp_type::bp_config},
                       {.is_connected = true, .is_incoming = true}}),
                1, 2, 2);
   check_counts(count({{.is_connected = true, .is_incoming = true, .bp_connection = bp_type::bp_gossip}}), 0, 1, 1);
}

// A connection whose gossip is still validating counts in its direction but not as a block producer until validated.
BOOST_AUTO_TEST_CASE(validating_gossip_connection_not_a_bp_peer) {
   mock_connection inbound{.is_connected = true, .is_incoming = true, .bp_connection = bp_type::bp_gossip_validating};
   check_counts(count({inbound}), 0, 1, 0);

   inbound.bp_connection = bp_type::bp_gossip;
   check_counts(count({inbound}), 0, 1, 1);
}

// Records still connecting, closing or closed count nowhere, whatever their direction or producer status.
BOOST_AUTO_TEST_CASE(unconnected_records_not_counted) {
   check_counts(count({{.is_connected = false, .is_incoming = false},
                       {.is_connected = false, .is_incoming = true},
                       {.is_connected = false, .is_incoming = false, .bp_connection = bp_type::bp_config},
                       {.is_connected = false, .is_incoming = true, .bp_connection = bp_type::bp_gossip}}),
                0, 0, 0);
   check_counts(count({{.is_connected = false, .is_incoming = false}, {.is_connected = true, .is_incoming = true}}),
                0, 1, 0);
}

// A connection leaves the counts when it disconnects and returns when it reconnects. Closing clears producer status,
// so a reconnected producer counts in bp_peers again only once that status is restored for the new session.
BOOST_AUTO_TEST_CASE(disconnect_and_reconnect) {
   mock_connection outbound_bp{.is_connected = true, .is_incoming = false, .bp_connection = bp_type::bp_config};
   mock_connection client{.is_connected = true, .is_incoming = true};
   check_counts(count({outbound_bp, client}), 1, 1, 1);

   // both disconnect; the outbound record stays to be reconnected
   outbound_bp = {.is_connected = false, .is_incoming = false, .bp_connection = bp_type::non_bp};
   client.is_connected = false;
   check_counts(count({outbound_bp, client}), 0, 0, 0);

   // the outbound connection completes its handshake again before its producer status is restored
   outbound_bp.is_connected = true;
   check_counts(count({outbound_bp}), 1, 0, 0);

   outbound_bp.bp_connection = bp_type::bp_config;
   check_counts(count({outbound_bp}), 1, 0, 1);
}

BOOST_AUTO_TEST_SUITE_END()
