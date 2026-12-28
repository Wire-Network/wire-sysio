"""Raw-socket P2P sessions with a standalone nodeop, for tests that need exact control of what crosses the wire.

A RawPeer speaks just enough of the net_plugin protocol to hold a session open and serve blocks: framing, the handshake,
time messages, status notices, blocks, transactions and their notices, block nacks, peer_auth_message and an unsigned bp
gossip message. It records the node's handshakes, pings, sync requests, blocks, votes, transactions, peer_auth_messages,
bp gossip and go-away. The module also launches a single nodeop on loopback, outside any Cluster, and waits on what that
node logs and reports.
"""

import collections
import errno
import hashlib
import itertools
import json
import secrets
import select
import signal
import socket
import struct
import time
from enum import IntEnum
from pathlib import Path

from .Node import Node
from .launcher import cluster_generator
from .testUtils import Utils


LOOPBACK = "127.0.0.1"
AGENT_NAME = "raw-p2p-test"
# The launched node's keepalive, short enough that heartbeats tick within a test.
KEEPALIVE_MS = 2_000
MILLISECONDS_PER_SECOND = 1_000
KEEPALIVE_SECONDS = KEEPALIVE_MS / MILLISECONDS_PER_SECOND
PING_INTERVAL_SECONDS = KEEPALIVE_SECONDS / 2
CONNECTION_CLEANUP_PERIOD_SECONDS = 1
STARTUP_TIMEOUT_SECONDS = 30
RESPONSE_TIMEOUT_SECONDS = 5
POLL_SECONDS = 0.1
RECV_BYTES = 64 * 1024
MAX_FRAME_BYTES = 1024 * 1024
PRODUCER_NAME = "sysio"
# Each launched nodeop takes the next index for its HTTP and P2P ports.
NODE_INDEXES = itertools.count()
# raw_client lease slots free for connect() to bind. A closed session's slot goes to the back, so it is reused as
# late as possible.
FREE_CLIENT_PORT_INDEXES = collections.deque(range(Utils.RawClientPortCount))
# struct linger {l_onoff, l_linger} that makes close() reset the connection, leaving no TIME_WAIT on its port. It is set
# when a socket is made: macOS refuses socket options once the node has reset the connection.
LINGER_RESET = struct.pack("ii", 1, 0)

FRAME_LENGTH = struct.Struct("<I")
TIME_FIELDS = struct.Struct("<qqqq")
GO_AWAY_REASON = struct.Struct("<i")
# peer_status_notice: lib_sync, fork_db_root_id, fork_db_head_id, earliest_available_block_num.
STATUS_NOTICE_FIELDS = struct.Struct("<?32s32sI")
# sync_request_message: start_block, end_block; both zero cancel the request before it.
SYNC_REQUEST_FIELDS = struct.Struct("<II")
# signed_block fields read here: timestamp (a slot number), producer, and the previous block's number, which its id
# starts with, big-endian.
BLOCK_TIMESTAMP = struct.Struct("<I")
BLOCK_PREVIOUS_NUM_OFFSET = 4 + 8
BLOCK_NUM = struct.Struct(">I")
# A vote message is its vote id, then the vote, which starts with the id of the block voted on.
VOTE_BLOCK_NUM_OFFSET = 32
# handshake_message fields ahead of its two strings: network_version, chain_id, node_id, auth_nonce,
# fork_db_root_id, fork_db_head_id, chain_head_id, generation.
HANDSHAKE_FIELDS = struct.Struct("<H32s32s32s32s32s32sh")
NETWORK_VERSION = 1
INITIAL_GENERATION = 1
NODE_ID_BYTES = 32
AUTH_NONCE_BYTES = 32
# The node's log prefix names a session by these bytes of its peer's node id, in hex (fc::sha256::short_id).
SHORT_ID_START = 4
SHORT_ID_END = 12
BLOCK_ID_BYTES = 32
ZERO_BLOCK_ID = bytes(BLOCK_ID_BYTES)
VARINT_CONTINUATION_BIT = 0x80
# fc::crypto key and signature variants pack their index first; K1 is index 0.
K1_VARIANT_INDEX = 0
K1_COMPACT_SIGNATURE_BYTES = 65
# gossip_bp_peers_message::bp_peer::version
BP_PEER_VERSION = 1


class MessageTag(IntEnum):
    """net_message variant indices a RawPeer sends or reads (net_plugin protocol.hpp)."""
    handshake = 0
    go_away = 1
    time = 2
    peer_status_notice = 3
    block_request = 4
    sync_request = 5
    signed_block = 6
    transaction = 7
    vote = 8
    block_nack = 9
    gossip_bp_peers = 12
    transaction_notice = 13
    peer_auth = 14


class GoAwayReason(IntEnum):
    """sysio::go_away_reason, which fc::raw packs as a little-endian int32."""
    no_reason = 0
    self = 1
    duplicate = 2
    wrong_chain = 3
    wrong_version = 4
    forked = 5
    validation = 6
    benign_other = 7
    fatal_other = 8
    authentication = 9


def frame(tag, body=b""):
    """Serialize a net_message: little-endian length, then its variant index and fields."""
    payload = bytes([tag]) + body
    return FRAME_LENGTH.pack(len(payload)) + payload


def pack_string(text):
    """Pack a short string as fc::raw does: one varint length byte, then the bytes."""
    data = text.encode()
    assert len(data) < VARINT_CONTINUATION_BIT, f"String needs a multi-byte length: {text}"
    return bytes([len(data)]) + data


class RawPeer:
    """One P2P session with nodeop over a raw socket, recording what the node sends."""

    def __init__(self, connection, label, client_port_index=None):
        """Own a connected socket and pick this session's random node id.

        client_port_index is the raw_client lease slot the socket is bound to, given back when the session closes.
        """
        self.connection = connection
        self.label = label
        self.client_port_index = client_port_index
        # Appended to the address our handshake gives: ":trx" or ":blk" limits what the session carries.
        self.connection_type = ""
        # (host, port) of our end, which the node reports as the session's remote address; kept past a close.
        self.local_address = connection.getsockname()[:2]
        self.node_id = secrets.token_bytes(NODE_ID_BYTES)
        self.auth_nonce = secrets.token_bytes(AUTH_NONCE_BYTES)
        self.buffer = bytearray()
        self.closed = False
        self.last_ping = None
        self.chain_id = None
        self.remote_node_id = None
        self.remote_auth_nonce = None
        self.handshake_generations = []
        # Bodies of the node's peer_auth_messages: its public key, then its signature.
        self.node_peer_auths = []
        self.node_pings = 0
        # Every gossip_bp_peers_message frame the node sends, as it came: length prefix and payload.
        self.gossip_frames = []
        # (first, last) block numbers of each range the node asked this session for.
        self.sync_requests = []
        # (block number, slot, packed block) of each block the node sent, and the block number of each vote it sent.
        self.blocks = []
        self.vote_block_nums = []
        # Bodies of the node's transaction_messages: a transaction digest, then the packed_transaction.
        self.node_transactions = []
        self.go_away = None
        self.go_away_time = None

    def send(self, data):
        """Write to the node. When the node has closed the session, first read what it sent, then close ours."""
        try:
            self.connection.sendall(data)
        except OSError:
            while not self.closed and select.select([self.connection], [], [], 0)[0]:
                self.receive()
            self.close()

    def close(self):
        """Close the connection, which its SO_LINGER resets, and give back its raw_client port."""
        self.closed = True
        self.connection.close()
        if self.client_port_index is not None:
            FREE_CLIENT_PORT_INDEXES.append(self.client_port_index)
            self.client_port_index = None

    @property
    def short_node_id(self):
        """Return the name the node's log prefix gives this session once it has read the session's handshake."""
        return self.node_id[SHORT_ID_START:SHORT_ID_END].hex()

    def handshake_frame(self, chain_id, generation=INITIAL_GENERATION, fork_db_root_id=ZERO_BLOCK_ID,
                        p2p_address=None):
        """Return a handshake frame for an empty chain, or for one whose root, and head, is fork_db_root_id.

        The handshake names p2p_address, by default our own end of the session.
        """
        fields = HANDSHAKE_FIELDS.pack(NETWORK_VERSION, chain_id, self.node_id, self.auth_nonce, fork_db_root_id,
                                       fork_db_root_id, ZERO_BLOCK_ID, generation)
        address = p2p_address or f"{LOOPBACK}:{self.local_address[1]}{self.connection_type}"
        return frame(MessageTag.handshake, fields + pack_string(address) + pack_string(AGENT_NAME))

    def send_handshake(self, chain_id, generation=INITIAL_GENERATION, fork_db_root_id=ZERO_BLOCK_ID, p2p_address=None):
        """Send a handshake_frame(); a first one of generation 1 is what the node accepts."""
        self.send(self.handshake_frame(chain_id, generation, fork_db_root_id, p2p_address))

    def send_lib_sync_notice(self, block_id):
        """Tell the node to sync up to the block with this 32-byte id, our root and head, from a log starting at 1."""
        assert len(block_id) == BLOCK_ID_BYTES, f"Block id must be {BLOCK_ID_BYTES} bytes, got {len(block_id)}"
        self.send(frame(MessageTag.peer_status_notice, STATUS_NOTICE_FIELDS.pack(True, block_id, block_id, 1)))

    def send_block(self, packed_block):
        """Send a packed signed_block."""
        self.send(frame(MessageTag.signed_block, packed_block))

    @staticmethod
    def block_request_frame(head_id):
        """Return a block_request_message frame asking for the blocks after head_id."""
        assert len(head_id) == BLOCK_ID_BYTES, f"Block id must be {BLOCK_ID_BYTES} bytes, got {len(head_id)}"
        return frame(MessageTag.block_request, head_id)

    def auth_digest(self):
        """Return the digest the node verifies: sha256(node id, our node id, chain id, node's auth nonce), see
        peer_auth.hpp."""
        return hashlib.sha256(self.remote_node_id + self.node_id + self.chain_id + self.remote_auth_nonce).digest()

    @staticmethod
    def peer_auth_body(public_key, signature):
        """Return a peer_auth_message body claiming a K1 public key with a K1 signature."""
        return bytes([K1_VARIANT_INDEX]) + public_key + bytes([K1_VARIANT_INDEX]) + signature

    def send_peer_auth_body(self, body):
        """Send a peer_auth_message with this body."""
        self.send(frame(MessageTag.peer_auth, body))

    def send_peer_auth(self, public_key, signature):
        """Send a peer_auth_message claiming a K1 public key with a K1 signature."""
        self.send_peer_auth_body(self.peer_auth_body(public_key, signature))

    def send_unsigned_initial_gossip(self):
        """Send a gossip_bp_peers_message shaped as an initial one: one entry, of no producer, with no peer info and
        an all-zero K1 signature, which a node with bp gossip of its own rejects once it validates it."""
        entry = (bytes([BP_PEER_VERSION]) + struct.pack("<Q", 0) + bytes([0]) +
                 bytes([K1_VARIANT_INDEX]) + bytes(K1_COMPACT_SIGNATURE_BYTES))
        self.send(frame(MessageTag.gossip_bp_peers, bytes([1]) + entry))

    def send_block_nack(self, block_id):
        """Send a block_nack_message: tell the node we already have the block with this 32-byte id."""
        assert len(block_id) == BLOCK_ID_BYTES, f"Block id must be {BLOCK_ID_BYTES} bytes, got {len(block_id)}"
        self.send(frame(MessageTag.block_nack, block_id))

    def send_transaction(self, digest, packed_transaction):
        """Send a transaction_message: a packed_transaction and its digest, which covers its signatures."""
        self.send(frame(MessageTag.transaction, digest + packed_transaction))

    def send_transaction_notice(self, digest):
        """Send a transaction_notice_message: tell the node we have the transaction of this digest."""
        self.send(frame(MessageTag.transaction_notice, digest))

    def ping(self):
        """Send a time message, keeping the node's heartbeat timeout away from the session."""
        self.last_ping = time.monotonic()
        self.send(frame(MessageTag.time, TIME_FIELDS.pack(0, 0, time.time_ns(), 0)))

    def receive(self):
        """Drain available bytes and record the node's handshakes, pings, sync requests, blocks, votes, transactions,
        peer_auth_messages, bp gossip and go-away."""
        try:
            data = self.connection.recv(RECV_BYTES)
        except ConnectionResetError:
            data = b""
        if not data:
            self.close()
            return
        self.buffer.extend(data)
        while len(self.buffer) >= FRAME_LENGTH.size:
            length = FRAME_LENGTH.unpack_from(self.buffer)[0]
            assert 0 < length <= MAX_FRAME_BYTES, f"Invalid P2P frame length: {length}"
            frame_end = FRAME_LENGTH.size + length
            if len(self.buffer) < frame_end:
                return
            payload = bytes(self.buffer[FRAME_LENGTH.size:frame_end])
            del self.buffer[:frame_end]
            tag = payload[0]
            if tag == MessageTag.handshake:
                (_, self.chain_id, self.remote_node_id, self.remote_auth_nonce, _, _, _,
                 generation) = HANDSHAKE_FIELDS.unpack_from(payload, 1)
                self.handshake_generations.append(generation)
            elif tag == MessageTag.peer_auth:
                self.node_peer_auths.append(payload[1:])
            elif tag == MessageTag.transaction:
                self.node_transactions.append(payload[1:])
            elif tag == MessageTag.time:
                # An origin of zero marks a ping the node started, not a reply to ours.
                if TIME_FIELDS.unpack_from(payload, 1)[0] == 0:
                    self.node_pings += 1
            elif tag == MessageTag.gossip_bp_peers:
                self.gossip_frames.append(FRAME_LENGTH.pack(length) + payload)
            elif tag == MessageTag.sync_request:
                first, last = SYNC_REQUEST_FIELDS.unpack_from(payload, 1)
                if last != 0:
                    self.sync_requests.append((first, last))
            elif tag == MessageTag.signed_block:
                slot, = BLOCK_TIMESTAMP.unpack_from(payload, 1)
                previous_num, = BLOCK_NUM.unpack_from(payload, 1 + BLOCK_PREVIOUS_NUM_OFFSET)
                self.blocks.append((previous_num + 1, slot, payload[1:]))
            elif tag == MessageTag.vote:
                self.vote_block_nums.append(BLOCK_NUM.unpack_from(payload, 1 + VOTE_BLOCK_NUM_OFFSET)[0])
            elif tag == MessageTag.go_away and self.go_away is None:
                self.go_away = GoAwayReason(GO_AWAY_REASON.unpack_from(payload, 1)[0])
                self.go_away_time = time.monotonic()

    def run_until(self, predicate, deadline, keepalive=True):
        """Read, pinging unless keepalive is off, until predicate() holds, the node closes, or the deadline.

        Returns predicate().
        """
        while not predicate():
            now = time.monotonic()
            if self.closed:
                return predicate()
            if now >= deadline:
                # Read what already arrived first: a stalled host can wake this loop late.
                if select.select([self.connection], [], [], 0)[0]:
                    self.receive()
                return predicate()
            if keepalive and (self.last_ping is None or now - self.last_ping >= PING_INTERVAL_SECONDS):
                self.ping()
                if self.closed:
                    continue
            readable, _, _ = select.select([self.connection], [], [], min(POLL_SECONDS, deadline - now))
            if readable:
                self.receive()
        return True

    def describe_go_away(self):
        """Name the node's go-away reason for assertion messages."""
        return "none" if self.go_away is None else self.go_away.name


def run_peers_until(peers, predicate, deadline):
    """Serve several sessions at once, reading and pinging each open one, until predicate() holds, the deadline,
    or every session is closed.

    Returns predicate().
    """
    while not predicate():
        now = time.monotonic()
        open_peers = [peer for peer in peers if not peer.closed]
        if not open_peers:
            return predicate()
        # At the deadline, read only what already arrived: a stalled host can wake this loop late.
        at_deadline = now >= deadline
        if not at_deadline:
            for peer in open_peers:
                if peer.last_ping is None or now - peer.last_ping >= PING_INTERVAL_SECONDS:
                    peer.ping()
            # A ping the node no longer takes closes its session.
            open_peers = [peer for peer in open_peers if not peer.closed]
        readable, _, _ = select.select([peer.connection for peer in open_peers], [], [],
                                       0 if at_deadline else min(POLL_SECONDS, deadline - now))
        for peer in open_peers:
            if peer.connection in readable:
                peer.receive()
        if at_deadline:
            return predicate()
    return True


def write_genesis(directory):
    """Write the launcher's genesis into directory; return its path and the BIOS key pair it names."""
    directory.mkdir(parents=True, exist_ok=True)
    genesis_path = directory / "genesis.json"
    launcher = cluster_generator(["--nodes", "1", "--pnodes", "1", "--producers", "1",
                                  "--genesis", str(genesis_path)])
    launcher.define_network()
    launcher.bind_nodes()
    genesis_path.write_text(json.dumps(launcher.init_genesis(), indent=2))
    return genesis_path, launcher.network.nodes["bios"].keys[0]


def producer_args(bios_key):
    """Options that produce and finalize alone as the genesis producer, as the launcher configures BIOS."""
    return ["--plugin", "sysio::producer_plugin", "--enable-stale-production", "--producer-name", PRODUCER_NAME,
            "--signature-provider", f"wire-{bios_key.pubkey},wire,wire,{bios_key.pubkey},KEY:{bios_key.privkey}",
            "--signature-provider",
            f"wire-bls-{bios_key.blspubkey},wire,wire_bls,{bios_key.blspubkey},KEY:{bios_key.blsprivkey}"]


def launch_nodeop(name, extra_args, genesis_path=None):
    """Start nodeop on loopback with the chain API and a P2P listener; return it with its P2P port.

    The node gets a genesis of its own unless given the genesis_path of a chain it shares.
    """
    node_index = next(NODE_INDEXES)
    node_dir = Path(Utils.DataPath) / name
    node_dir.mkdir(parents=True, exist_ok=True)
    if genesis_path is None:
        genesis_path, _ = write_genesis(node_dir)
    http_port = Utils.getPort(Utils.PortNodeHttp, node_index)
    p2p_port = Utils.getPort(Utils.PortP2P, node_index)
    command = [
        Utils.SysServerPath,
        "--config-dir", str(node_dir),
        "--data-dir", str(node_dir),
        "--genesis-json", str(genesis_path),
        "--plugin", "sysio::chain_api_plugin",
        "--plugin", "sysio::net_plugin",
        "--http-server-address", f"{LOOPBACK}:{http_port}",
        "--p2p-listen-endpoint", f"{LOOPBACK}:{p2p_port}",
        "--p2p-keepalive-interval-ms", str(KEEPALIVE_MS),
        "--connection-cleanup-period", str(CONNECTION_CLEANUP_PERIOD_SECONDS),
        *extra_args,
    ]
    return Node(LOOPBACK, http_port, node_index, node_dir, node_dir, command), p2p_port


def stop_node(node, args):
    """Stop the node unless the run asked to leave it running."""
    if node is not None and not args.leave_running:
        node.kill(signal.SIGTERM)


def node_log(node):
    """Return the node's stderr log."""
    return (node.data_dir / "stderr.txt").read_text()


def wait_for_log(node, text, count=1):
    """Wait for the node to log text at least count times."""
    deadline = time.monotonic() + RESPONSE_TIMEOUT_SECONDS
    while node_log(node).count(text) < count:
        assert time.monotonic() < deadline, \
            f"Node did not log '{text}' {count} time(s); see {node.data_dir / 'stderr.txt'}"
        time.sleep(POLL_SECONDS)


def wait_for_block(node, field, block_num, deadline):
    """Poll get_info until its field (a block number) reaches block_num; return False at the deadline."""
    while True:
        assert node.verifyAlive(silent=True), f"Node exited; see {node.data_dir / 'stderr.txt'}"
        info = node.getInfo(silentErrors=True)
        if info is not None and info[field] >= block_num:
            return True
        if time.monotonic() >= deadline:
            return False
        time.sleep(POLL_SECONDS)


def wait_for_chain_id(node):
    """Return the node's chain id once its HTTP API answers."""
    deadline = time.monotonic() + STARTUP_TIMEOUT_SECONDS
    while time.monotonic() < deadline:
        assert node.verifyAlive(silent=True), f"Node exited during startup; see {node.data_dir / 'stderr.txt'}"
        info = node.getInfo(silentErrors=True)
        if info is not None:
            return bytes.fromhex(info["chain_id"])
        time.sleep(POLL_SECONDS)
    raise AssertionError(f"Node HTTP API did not start; see {node.data_dir / 'stderr.txt'}")


def connect(p2p_port, label, source_address=None):
    """Open an incoming session to the node's P2P listener, retrying until it listens.

    The local end binds source_address, a (host, port), or else a free raw_client port of the test's lease on
    LOOPBACK, which the session gives back when it closes. SO_REUSEADDR lets a rerun bind a port again while an earlier
    session's TIME_WAIT lasts, and whatever closes the socket resets the connection, so its port is left no TIME_WAIT.
    Nagle is off, so each message reaches the node when it is sent.
    """
    client_port_index = None
    if source_address is None:
        assert FREE_CLIENT_PORT_INDEXES, \
            f"{label}: all {Utils.RawClientPortCount} raw_client ports are in open sessions"
        client_port_index = FREE_CLIENT_PORT_INDEXES.popleft()
        source_address = (LOOPBACK, Utils.getPort(Utils.PortRawClient, client_port_index))
    deadline = time.monotonic() + STARTUP_TIMEOUT_SECONDS
    while True:
        connection = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            connection.settimeout(STARTUP_TIMEOUT_SECONDS)
            connection.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, LINGER_RESET)
            connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            connection.bind(source_address)
            connection.connect((LOOPBACK, p2p_port))
        except ConnectionRefusedError:
            connection.close()
            assert time.monotonic() < deadline, f"Node is not listening on P2P port {p2p_port}"
            time.sleep(POLL_SECONDS)
            continue
        except OSError:
            connection.close()
            raise
        return RawPeer(connection, label, client_port_index)


def can_bind(source_address):
    """Whether a socket can bind source_address; macOS configures only 127.0.0.1 on its loopback interface.

    Any other bind failure is raised rather than taken as a reason to skip.
    """
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
            probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            probe.bind(source_address)
        return True
    except OSError as error:
        if error.errno == errno.EADDRNOTAVAIL:
            return False
        raise


def listen(port):
    """Return a socket listening on LOOPBACK:port for the node to dial.

    The sessions it accepts inherit its SO_LINGER, so closing one resets the connection, as for a session connect()
    opened.
    """
    listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, LINGER_RESET)
        listener.bind((LOOPBACK, port))
        listener.listen()
    except OSError:
        listener.close()
        raise
    return listener


def accept_connection(listener, node, deadline):
    """Wait for the node to dial the listener; return the socket, or None if none arrived by the deadline."""
    listener.settimeout(POLL_SECONDS)
    while True:
        assert node.verifyAlive(silent=True), f"Node exited; see {node.data_dir / 'stderr.txt'}"
        try:
            connection, _ = listener.accept()
            return connection
        except socket.timeout:
            if time.monotonic() >= deadline:
                return None


def answer_handshake(peer):
    """Wait for the node's handshake on its outgoing session, then answer with ours."""
    assert peer.run_until(lambda: peer.handshake_generations, time.monotonic() + RESPONSE_TIMEOUT_SECONDS), \
        f"{peer.label}: node sent no handshake"
    peer.send_handshake(peer.chain_id)


def open_incoming(p2p_port, chain_id, label, node_id=None, fork_db_root_id=ZERO_BLOCK_ID):
    """Dial the node, handshake, and wait for its handshake in reply.

    The session claims node_id, if given, instead of a random one, and fork_db_root_id as its root and head.
    """
    peer = connect(p2p_port, label)
    if node_id is not None:
        peer.node_id = node_id
    peer.send_handshake(chain_id, fork_db_root_id=fork_db_root_id)
    assert peer.run_until(lambda: peer.handshake_generations, time.monotonic() + RESPONSE_TIMEOUT_SECONDS), \
        f"{label}: node did not answer the handshake (go_away {peer.describe_go_away()})"
    return peer
