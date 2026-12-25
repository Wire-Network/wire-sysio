#!/usr/bin/env python3
"""Exercise sessions that state the same node id, on raw sockets against nodeop and between two nodeops.

A node id is only stated, so a session must not keep out another one by stating its node id. Two nodes that dial each
other still end with one session: the node with the higher node id keeps the one it dialed.

* ``claimed_id``: while a dialer states a node id lower than the node's, another dialer stating it is admitted, and so
  is a peer the node dials. That last one, which the node chose, is then the only one kept: the dialers are turned away
  as duplicates, as is a later one.
* ``higher_id``: with a node id higher than the node's, the node turns none of the same sessions away.
* ``changed_id``: a session whose later handshake states another node id is closed.
* ``mutual_dial``: two nodeops that dial each other, in either order, keep one session.
* ``simultaneous_dial`` and ``simultaneous_dial_auth``: so do two whose handshakes overlap, under ``allowed-connection``
  any and specified. Relays hold back what the nodes send until both have dialed.
"""

import shutil
import time
from pathlib import Path

from TestHarness import TestHelper, Utils
from TestHarness.TestHelper import AppArgs
from p2p_peer_auth_grace_test import NODE_KEY_TEXT, TRUSTED_KEY_TEXT, Relay, launch_node
from TestHarness.raw_p2p import (INITIAL_GENERATION, KEEPALIVE_SECONDS, LOOPBACK, NODE_ID_BYTES, POLL_SECONDS,
                                 RESPONSE_TIMEOUT_SECONDS, STARTUP_TIMEOUT_SECONDS, GoAwayReason, RawPeer,
                                 accept_connection, connect, launch_nodeop, listen, open_incoming, run_peers_until,
                                 stop_node, wait_for_chain_id, write_genesis)


NET_API_ARGS = ["--plugin", "sysio::net_api_plugin", "--p2p-max-nodes-per-host", "10"]
# Node ids are random, so these are below and above the node's.
LOWEST_NODE_ID = bytes(NODE_ID_BYTES - 1) + bytes([1])
HIGHEST_NODE_ID = bytes([0xFF] * NODE_ID_BYTES)
# Long enough for the node to act on a session it was going to close, at its next keepalive tick at the latest.
SETTLE_SECONDS = KEEPALIVE_SECONDS + 1
# Alternate-P2P slots of the relays, clear of the per-case ones.
RELAY_PORT_INDEX = 20
SIMULTANEOUS_ROUNDS = 3
CONNECTED = "added connection"
DISCONNECTED = "connection removed"


def assert_kept(peers):
    """Serve peers for SETTLE_SECONDS, then check that the node closed none of them."""
    run_peers_until(peers, lambda: False, time.monotonic() + SETTLE_SECONDS)
    closed = [f"{peer.label} (go_away {peer.describe_go_away()})" for peer in peers
              if peer.closed or peer.go_away is not None]
    assert not closed, f"Node closed {closed}"


def assert_turned_away(turned_away, peers, reason):
    """Serve peers until the node has sent each of turned_away a go-away of reason and closed it."""
    assert run_peers_until(peers, lambda: all(peer.closed for peer in turned_away),
                           time.monotonic() + RESPONSE_TIMEOUT_SECONDS), \
        f"Node kept {[peer.label for peer in turned_away if not peer.closed]}"
    for peer in turned_away:
        assert peer.go_away is reason, f"{peer.label}: node sent go_away {peer.describe_go_away()}, not {reason.name}"


def open_same_id_sessions(name, case_index, node_id):
    """Start a node with two dialers stating node_id, then have it dial a peer that states it too.

    Return the node, its P2P port, its chain id, the dialers and the dialed peer.
    """
    peer_port = Utils.getPort(Utils.PortAlternateP2P, case_index)
    node, p2p_port = launch_nodeop(name, NET_API_ARGS)
    chain_id = wait_for_chain_id(node)
    dialers = [open_incoming(p2p_port, chain_id, f"{label} dialer", node_id=node_id) for label in ("first", "second")]
    assert_kept(dialers)
    with listen(peer_port) as listener:
        connect_to(node, f"{LOOPBACK}:{peer_port}")
        connection = None
        deadline = time.monotonic() + STARTUP_TIMEOUT_SECONDS
        while connection is None:
            assert time.monotonic() < deadline, f"Node did not dial its peer; see {node.data_dir / 'stderr.txt'}"
            connection = accept_connection(listener, node, time.monotonic())
            # Meanwhile the dialers have to keep their sessions alive.
            run_peers_until(dialers, lambda: False, time.monotonic() + POLL_SECONDS)
    dialed = RawPeer(connection, "dialed peer")
    dialed.node_id = node_id
    sessions = [*dialers, dialed]
    assert run_peers_until(sessions, lambda: dialed.handshake_generations,
                           time.monotonic() + RESPONSE_TIMEOUT_SECONDS), "Node sent the peer it dialed no handshake"
    dialed.send_handshake(chain_id)
    return node, p2p_port, chain_id, dialers, dialed


def connect_to(node, address):
    """Have the node dial address."""
    reply = node.processUrllibRequest("net", "connect", address)["payload"]
    assert reply == CONNECTED, f"connect to {address}: {reply}"


def run_claimed_id(case_index, args):
    """Dialers stating a lower node id do not exclude each other, nor the peer of that id the node dials."""
    node = None
    sessions = []
    try:
        node, p2p_port, chain_id, dialers, dialed = open_same_id_sessions("claimed_id", case_index, LOWEST_NODE_ID)
        sessions = [*dialers, dialed]
        assert_turned_away(dialers, sessions, GoAwayReason.duplicate)
        late = connect(p2p_port, "late dialer")
        sessions.append(late)
        late.node_id = LOWEST_NODE_ID
        late.send_handshake(chain_id)
        assert_turned_away([late], sessions, GoAwayReason.duplicate)
        assert_kept([dialed])
        Utils.Print("PASS: claimed_id, no dialer keeps out another session by stating its node id")
    finally:
        for session in sessions:
            session.close()
        stop_node(node, args)


def run_higher_id(case_index, args):
    """The node leaves sessions of one higher node id alone, as that node decides which one to keep."""
    node = None
    sessions = []
    try:
        node, _, _, dialers, dialed = open_same_id_sessions("higher_id", case_index, HIGHEST_NODE_ID)
        sessions = [*dialers, dialed]
        assert_kept(sessions)
        Utils.Print("PASS: higher_id, the node leaves the choice to the node with the higher id")
    finally:
        for session in sessions:
            session.close()
        stop_node(node, args)


def run_changed_id(case_index, args):
    """A later handshake that states another node id closes the session."""
    node = None
    peer = None
    try:
        node, p2p_port = launch_nodeop("changed_id", NET_API_ARGS)
        chain_id = wait_for_chain_id(node)
        peer = open_incoming(p2p_port, chain_id, "dialer")
        peer.send_handshake(chain_id, generation=INITIAL_GENERATION + 1)
        assert_kept([peer])
        peer.node_id = HIGHEST_NODE_ID
        peer.send_handshake(chain_id, generation=INITIAL_GENERATION + 2)
        assert_turned_away([peer], [peer], GoAwayReason.fatal_other)
        Utils.Print("PASS: changed_id, a session cannot change its node id")
    finally:
        if peer is not None:
            peer.close()
        stop_node(node, args)


def open_sessions(node):
    """Return the node's /v1/net/connections records of open sessions that have received a handshake."""
    return [record for record in node.processUrllibRequest("net", "connections")["payload"]
            if record["is_socket_open"] and record["last_handshake"]["generation"] > 0]


def wait_for_one_session(nodes, kept_by_dialer):
    """Wait until each node has one session, of records that satisfy kept_by_dialer, and check that only it stays."""
    deadline = time.monotonic() + RESPONSE_TIMEOUT_SECONDS
    while True:
        sessions = [open_sessions(node) for node in nodes]
        if all(len(records) == 1 for records in sessions) and kept_by_dialer([records[0] for records in sessions]):
            break
        assert time.monotonic() < deadline, f"Nodes hold {sessions}"
        time.sleep(POLL_SECONDS)
    settled = time.monotonic() + SETTLE_SECONDS
    while time.monotonic() < settled:
        for node, (kept,) in zip(nodes, sessions):
            assert kept["connection_id"] in [record["connection_id"] for record in open_sessions(node)], \
                f"Node closed the session it had kept: {kept}"
        time.sleep(POLL_SECONDS)
    # A refused session may show for a moment as its dialer tries again.
    deadline = time.monotonic() + RESPONSE_TIMEOUT_SECONDS
    while any(len(open_sessions(node)) != 1 for node in nodes):
        assert time.monotonic() < deadline, f"Nodes hold {[open_sessions(node) for node in nodes]}"
        time.sleep(POLL_SECONDS)


def dialed_by_higher(records, addresses):
    """Whether the two nodes' records are of the session that the one with the higher node id dialed.

    addresses holds the address each node is dialed at.
    """
    # A node's record holds the id of the other node, and its address only when this node dialed.
    higher = 0 if records[1]["last_handshake"]["node_id"] > records[0]["last_handshake"]["node_id"] else 1
    return records[higher]["peer"] == addresses[1 - higher] and not records[1 - higher]["peer"]


def disconnect_nodes(nodes, addresses):
    """Have the two nodes give up dialing each other, and wait until neither has a session."""
    for node, address in zip(nodes, reversed(addresses)):
        reply = node.processUrllibRequest("net", "disconnect", address)["payload"]
        assert reply == DISCONNECTED, f"disconnect of {address}: {reply}"
    deadline = time.monotonic() + RESPONSE_TIMEOUT_SECONDS
    while any(open_sessions(node) for node in nodes):
        assert time.monotonic() < deadline, "Nodes kept a session they were told to disconnect"
        time.sleep(POLL_SECONDS)


def run_mutual_dial(case_index, args):
    """Two nodes that dial each other keep the session that the one with the higher node id dialed."""
    nodes = []
    addresses = []
    try:
        genesis_path, _ = write_genesis(Path(Utils.DataPath) / "mutual_dial")
        for index in range(2):
            node, p2p_port = launch_nodeop(f"mutual_dial/{index}", NET_API_ARGS, genesis_path)
            nodes.append(node)
            addresses.append(f"{LOOPBACK}:{p2p_port}")
            wait_for_chain_id(node)
        for first, second in ((0, 1), (1, 0)):
            connect_to(nodes[first], addresses[second])
            wait_for_one_session(nodes, lambda records: True)
            connect_to(nodes[second], addresses[first])
            wait_for_one_session(nodes, lambda records: dialed_by_higher(records, addresses))
            disconnect_nodes(nodes, addresses)
        Utils.Print("PASS: mutual_dial, two nodes that dial each other keep one session")
    finally:
        for node in nodes:
            stop_node(node, args)


def dial_simultaneously(nodes, p2p_ports, relay_ports):
    """Have each node dial the other through a relay, and forward nothing until both have; return the relays.

    A node starts its handshake as soon as its dial connects, so the two handshakes then overlap at both nodes.
    """
    relays = []
    with listen(relay_ports[0]) as first, listen(relay_ports[1]) as second:
        for node, relay_port in zip(nodes, reversed(relay_ports)):
            connect_to(node, f"{LOOPBACK}:{relay_port}")
        for listener, dialer, p2p_port in ((first, nodes[1], p2p_ports[0]), (second, nodes[0], p2p_ports[1])):
            connection = accept_connection(listener, dialer, time.monotonic() + RESPONSE_TIMEOUT_SECONDS)
            assert connection is not None, f"Node did not dial its relay; see {dialer.data_dir / 'stderr.txt'}"
            relays.append(Relay(connection, connect(p2p_port, "relay").connection))
    for relay in relays:
        relay.start()
    return relays


def check_simultaneous_dial(name, launch, args):
    """Two nodes whose handshakes overlap keep the session that the one with the higher node id dialed.

    launch(index, name, genesis_path) starts a node.
    """
    relay_ports = [Utils.getPort(Utils.PortAlternateP2P, RELAY_PORT_INDEX + index) for index in range(2)]
    addresses = [f"{LOOPBACK}:{port}" for port in relay_ports]
    nodes = []
    p2p_ports = []
    relays = []
    try:
        genesis_path, _ = write_genesis(Path(Utils.DataPath) / name)
        for index in range(2):
            node, p2p_port = launch(index, f"{name}/{index}", genesis_path)
            nodes.append(node)
            p2p_ports.append(p2p_port)
            wait_for_chain_id(node)
        for _ in range(SIMULTANEOUS_ROUNDS):
            relays = dial_simultaneously(nodes, p2p_ports, relay_ports)
            wait_for_one_session(nodes, lambda records: dialed_by_higher(records, addresses))
            disconnect_nodes(nodes, addresses)
            for relay in relays:
                relay.stop()
        Utils.Print(f"PASS: {name}, two nodes that dial each other at once keep one session")
    finally:
        for relay in relays:
            relay.stop()
        for node in nodes:
            stop_node(node, args)


def run_simultaneous_dial(case_index, args):
    """Overlapping handshakes under the default allowed-connection any."""
    check_simultaneous_dial("simultaneous_dial",
                            lambda index, name, genesis_path: launch_nodeop(name, NET_API_ARGS, genesis_path), args)


def run_simultaneous_dial_auth(case_index, args):
    """Overlapping handshakes under allowed-connection specified, where a session is ready once authenticated."""
    keys = (NODE_KEY_TEXT, TRUSTED_KEY_TEXT)
    check_simultaneous_dial("simultaneous_dial_auth",
                            lambda index, name, genesis_path: launch_node(name, NET_API_ARGS, genesis_path,
                                                                          identity=keys[index],
                                                                          trusted=keys[1 - index]), args)


CASES = {
    "claimed_id": run_claimed_id,
    "higher_id": run_higher_id,
    "changed_id": run_changed_id,
    "mutual_dial": run_mutual_dial,
    "simultaneous_dial": run_simultaneous_dial,
    "simultaneous_dial_auth": run_simultaneous_dial_auth,
}


def main():
    """Run the selected cases and keep node logs on any failure."""
    application_args = AppArgs()
    application_args.add("--case", str, "Node id case to exercise", default="all", choices=["all", *CASES])
    args = TestHelper.parse_args({"--keep-logs", "--leave-running", "-v"}, application_args)
    Utils.Debug = args.v
    successful = False
    try:
        for case_index, (case_name, run_case) in enumerate(CASES.items()):
            if args.case in ("all", case_name):
                run_case(case_index, args)
        successful = True
    finally:
        if successful and not (args.keep_logs or args.leave_running):
            shutil.rmtree(Utils.DataPath, ignore_errors=True)
        Utils.Print(f"Duplicate node id test {'passed' if successful else 'failed'}; logs: {Utils.DataPath}")


if __name__ == "__main__":
    main()
