#include <sysio/net_plugin/net_plugin.hpp>

#include <boost/test/unit_test.hpp>

#include <vector>

using counts_t = sysio::net_plugin::p2p_connection_counts;
using record   = sysio::net_plugin::p2p_connection_counts::record;

namespace {

/// @return the counts of one statistics pass over @p records
counts_t count(const std::vector<record>& records) {
   counts_t counts;
   for (const record& r : records)
      counts.add(r);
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
   check_counts(count({{.connected = true, .incoming = false},
                       {.connected = true, .incoming = false},
                       {.connected = true, .incoming = true}}),
                2, 1, 0);
}

// A block producer connection counts in its direction and in bp_peers: an inbound producer is a client, never a peer.
BOOST_AUTO_TEST_CASE(producers_count_by_direction_and_as_bp_peers) {
   check_counts(count({{.connected = true, .incoming = true, .block_producer = true},
                       {.connected = true, .incoming = false, .block_producer = true},
                       {.connected = true, .incoming = true}}),
                1, 2, 2);
   check_counts(count({{.connected = true, .incoming = true, .block_producer = true}}), 0, 1, 1);
}

// Records still connecting, closing or closed count nowhere, whatever their direction or producer status.
BOOST_AUTO_TEST_CASE(unconnected_records_not_counted) {
   check_counts(count({{.connected = false, .incoming = false},
                       {.connected = false, .incoming = true},
                       {.connected = false, .incoming = false, .block_producer = true},
                       {.connected = false, .incoming = true, .block_producer = true}}),
                0, 0, 0);
   check_counts(count({{.connected = false, .incoming = false}, {.connected = true, .incoming = true}}), 0, 1, 0);
}

// A connection leaves the counts when it disconnects and returns when it reconnects. Closing clears producer status,
// so a reconnected producer counts in bp_peers again only once that status is restored for the new session.
BOOST_AUTO_TEST_CASE(disconnect_and_reconnect) {
   record outbound_bp{.connected = true, .incoming = false, .block_producer = true};
   record client{.connected = true, .incoming = true};
   check_counts(count({outbound_bp, client}), 1, 1, 1);

   // both disconnect; the outbound record stays to be reconnected
   outbound_bp = {.connected = false, .incoming = false, .block_producer = false};
   client.connected = false;
   check_counts(count({outbound_bp, client}), 0, 0, 0);

   // the outbound connection completes its handshake again before its producer status is restored
   outbound_bp.connected = true;
   check_counts(count({outbound_bp}), 1, 0, 0);

   outbound_bp.block_producer = true;
   check_counts(count({outbound_bp}), 1, 0, 1);
}

BOOST_AUTO_TEST_SUITE_END()
