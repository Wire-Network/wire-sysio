#!/usr/bin/env python3
"""Exercise the duplicate suppression of relayed transactions, on raw sockets against a producing nodeop.

A transaction id does not cover the signatures, so copies of a transaction with different signatures share it. The node
tells them apart by a digest that covers both.

* ``wrong_signature``: after a copy signed by the wrong key, which the node rejects, the valid copy from another peer is
  accepted, and relayed to a peer that announced having the other copy.
* ``announced``: a transaction is not relayed to a peer that announced having that very copy.
"""

import hashlib
import json
import secrets
import shutil
import struct
import time
from pathlib import Path

from TestHarness import TestHelper, Utils
from TestHarness.TestHelper import AppArgs
from TestHarness.k1_key import K1Key
from TestHarness.raw_p2p import (INITIAL_GENERATION, K1_VARIANT_INDEX, LOOPBACK, PRODUCER_NAME,
                                 RESPONSE_TIMEOUT_SECONDS, connect, launch_nodeop, open_incoming, producer_args,
                                 run_peers_until, stop_node, wait_for_block, wait_for_chain_id, write_genesis)


PEERS = 3
PRODUCTION_TIMEOUT_SECONDS = 60
FIRST_BLOCKS = 3
# The node goes through its transaction queue in each block, so after two more it has decided every transaction.
DECIDING_BLOCKS = 2
EXPIRATION_SECONDS = 60
# The node forgets an announcement after local_txn_cache::notice_only_lifetime, 3 s, less the rest of a second.
ANNOUNCEMENT_SECONDS = 2
ANNOUNCEMENT_ATTEMPTS = 5
# K1 key pairs (clio create key --k1 --to-console): the producer's, and one that no account uses.
PRODUCER_KEY_TEXT = ("PUB_K1_83HCYssKBuwnT8KXTqKmz4nA9HoRHaKd6kJKYuWCXjg7T8eE9h",
                     "PVT_K1_2bjvK9CXFtJn548osj9jKS8gVyZNHgUh5uHSttLMcpCkXzpqRt")
OTHER_KEY_TEXT = ("PUB_K1_5hxPfNud5RfR1sLVxSHnK4qPWkLh2wRZUJKsCa8rzCqkPHvgZR",
                  "PVT_K1_Cj7pBcRkPie6xAd1Y6gFumu289XfzhVLas4ckXBX5GLgqZc7w")

NAME_SYMBOLS = ".12345abcdefghijklmnopqrstuvwxyz"
NAME_SYMBOL_BITS = 5
NAME_BITS = 64
UINT64 = struct.Struct("<Q")
# transaction_header: expiration, ref_block_num, ref_block_prefix, max_net_usage_words, max_cpu_usage_ms, delay_sec.
TRANSACTION_HEADER = struct.Struct("<IHIBBB")
BLOCK_PREFIX = struct.Struct("<I")
BLOCK_PREFIX_OFFSET = 8
ABI_BYTES = 32
EMPTY_CONTEXT_FREE_DATA_DIGEST = bytes(32)
DIGEST_BYTES = 32


def pack_name(text):
    """Return a sysio::name of at most 12 characters, packed."""
    value = 0
    for position, character in enumerate(text, start=1):
        value |= NAME_SYMBOLS.index(character) << (NAME_BITS - NAME_SYMBOL_BITS * position)
    return UINT64.pack(value)


class Transaction:
    """A sysio::setabi of a random ABI on the producer's account, which shows once the node has executed it."""

    def __init__(self, node, chain_id):
        """Build the transaction on the node's last irreversible block."""
        info = node.getInfo(exitOnError=True)
        self.chain_id = chain_id
        self.abi = secrets.token_bytes(ABI_BYTES)
        block_prefix = BLOCK_PREFIX.unpack_from(bytes.fromhex(info["last_irreversible_block_id"]),
                                                BLOCK_PREFIX_OFFSET)[0]
        header = TRANSACTION_HEADER.pack(int(time.time()) + EXPIRATION_SECONDS,
                                         info["last_irreversible_block_num"] & 0xFFFF, block_prefix, 0, 0, 0)
        account = pack_name(PRODUCER_NAME)
        data = account + bytes([ABI_BYTES]) + self.abi
        action = (account + pack_name("setabi") + bytes([1]) + account + pack_name("active") +
                  bytes([len(data)]) + data)
        # No context-free actions, one action, no extensions.
        self.packed = header + bytes([0, 1]) + action + bytes([0])

    def signed_by(self, key):
        """Return the digest and the packed_transaction of a copy signed by key."""
        signature = key.sign(hashlib.sha256(self.chain_id + self.packed + EMPTY_CONTEXT_FREE_DATA_DIGEST).digest())
        signatures = bytes([1, K1_VARIANT_INDEX]) + signature
        no_context_free_data = bytes([0])
        no_compression = bytes([0])
        digest = hashlib.sha256(signatures + no_context_free_data + hashlib.sha256(self.packed).digest()).digest()
        packed_size = len(self.packed)
        size = bytes([packed_size]) if packed_size < 0x80 else bytes([packed_size & 0x7F | 0x80, packed_size >> 7])
        return digest, signatures + no_compression + no_context_free_data + size + self.packed

    def executed(self, node):
        """Whether the node has executed the transaction."""
        reply = node.processUrllibRequest("chain", "get_raw_abi", {"account_name": PRODUCER_NAME})
        return reply["payload"]["abi_hash"] == hashlib.sha256(self.abi).hexdigest()


class Session:
    """A producing node with three peers: two that send it transactions, and an observer it relays them to."""

    def __init__(self, node, p2p_port, chain_id):
        """Connect the peers. The observer claims the node's head block, so the node does not take it to be syncing."""
        self.node = node
        self.chain_id = chain_id
        self.first = open_incoming(p2p_port, chain_id, "first sender")
        self.second = open_incoming(p2p_port, chain_id, "second sender")
        self.observer = connect(p2p_port, "observer")
        self.peers = [self.first, self.second, self.observer]
        self.observer_generation = 0

    def wait_until(self, predicate, message, seconds=RESPONSE_TIMEOUT_SECONDS):
        """Serve every peer until predicate() holds."""
        assert run_peers_until(self.peers, predicate, time.monotonic() + seconds), message
        closed = [peer.label for peer in self.peers if peer.closed]
        assert not closed, f"Node closed {closed}"

    def handshake_observer(self):
        """Have the observer handshake, claiming the node's head, and wait until the node has handled it.

        The node handles a session's messages in order, so it has then handled all the observer sent before.
        """
        self.observer_generation += 1
        head = bytes.fromhex(self.node.getInfo(exitOnError=True)["head_block_id"])
        self.observer.send(self.observer.handshake_frame(self.chain_id, self.observer_generation, head))
        port = str(self.observer.local_address[1])

        def handled():
            records = self.node.processUrllibRequest("net", "connections")["payload"]
            return any(record["remote_port"] == port and
                       record["last_handshake"]["generation"] == self.observer_generation for record in records)

        self.wait_until(handled, "Node did not handle the observer's handshake")

    def announce(self, digest):
        """Have the observer announce the transaction of digest, and wait until the node knows."""
        self.observer.send_transaction_notice(digest)
        self.handshake_observer()

    def relayed(self, digest):
        """Whether the node has sent the observer the transaction of digest."""
        return any(body[:DIGEST_BYTES] == digest for body in self.observer.node_transactions)

    def close(self):
        """Close every session."""
        for peer in self.peers:
            peer.close()


def run_wrong_signature(session, producer_key):
    """A copy with a wrong signature does not keep the valid copy out."""
    transaction = Transaction(session.node, session.chain_id)
    wrong_digest, wrong_copy = transaction.signed_by(K1Key(OTHER_KEY_TEXT))
    digest, copy = transaction.signed_by(producer_key)
    session.first.send_transaction(wrong_digest, wrong_copy)
    deciding_block = session.node.getInfo(exitOnError=True)["head_block_num"] + DECIDING_BLOCKS
    session.wait_until(lambda: session.node.getInfo(exitOnError=True)["head_block_num"] >= deciding_block,
                       "Node stopped producing")
    assert not transaction.executed(session.node), "Node executed a transaction signed by the wrong key"

    session.announce(wrong_digest)
    session.second.send_transaction(digest, copy)
    session.wait_until(lambda: transaction.executed(session.node),
                       "Node did not take the valid copy of a transaction after one with a wrong signature")
    session.wait_until(lambda: session.relayed(digest),
                       "Node did not relay the valid copy to a peer that announced the one with a wrong signature")
    assert not session.relayed(wrong_digest), "Node relayed the copy with a wrong signature"
    Utils.Print("PASS: wrong_signature, a copy with a wrong signature does not keep the valid copy out")


def run_announced(session, producer_key):
    """A transaction is not relayed to a peer that announced that copy."""
    # On a slow host the announcement may expire before the transaction arrives; then try again with another one.
    for _ in range(ANNOUNCEMENT_ATTEMPTS):
        announced = Transaction(session.node, session.chain_id)
        announced_digest, announced_copy = announced.signed_by(producer_key)
        announced_time = time.monotonic()
        session.announce(announced_digest)
        session.first.send_transaction(announced_digest, announced_copy)
        session.wait_until(lambda: announced.executed(session.node), "Node did not take the announced transaction")
        if time.monotonic() - announced_time < ANNOUNCEMENT_SECONDS:
            break
    else:
        raise AssertionError(f"Host too slow: no transaction followed its announcement in {ANNOUNCEMENT_SECONDS}s")

    # The node relays in order, so once the observer has the next transaction, the announced one is not coming.
    following = Transaction(session.node, session.chain_id)
    following_digest, following_copy = following.signed_by(producer_key)
    session.first.send_transaction(following_digest, following_copy)
    session.wait_until(lambda: session.relayed(following_digest), "Node did not relay the following transaction")
    assert not session.relayed(announced_digest), "Node relayed a transaction to a peer that announced having it"
    Utils.Print("PASS: announced, a transaction is not relayed to a peer that announced having it")


def main():
    """Run every case against one node and keep its logs on any failure."""
    args = TestHelper.parse_args({"--keep-logs", "--leave-running", "-v"}, AppArgs())
    Utils.Debug = args.v
    successful = False
    node = session = None
    try:
        genesis_path, bios_key = write_genesis(Path(Utils.DataPath))
        # K1Key does not read the format of the launcher's private key, so the producer gets another one.
        bios_key.pubkey, bios_key.privkey = PRODUCER_KEY_TEXT
        genesis = json.loads(genesis_path.read_text())
        genesis["initial_key"] = bios_key.pubkey
        genesis_path.write_text(json.dumps(genesis, indent=2))
        node, p2p_port = launch_nodeop("node", [*producer_args(bios_key), "--plugin", "sysio::net_api_plugin",
                                                "--p2p-max-nodes-per-host", str(PEERS)], genesis_path)
        chain_id = wait_for_chain_id(node)
        assert wait_for_block(node, "last_irreversible_block_num", FIRST_BLOCKS,
                              time.monotonic() + PRODUCTION_TIMEOUT_SECONDS), \
            f"Node on {LOOPBACK}:{p2p_port} did not produce; see {node.data_dir / 'stderr.txt'}"
        session = Session(node, p2p_port, chain_id)
        session.handshake_observer()
        assert session.observer_generation == INITIAL_GENERATION
        producer_key = K1Key(PRODUCER_KEY_TEXT)
        run_wrong_signature(session, producer_key)
        run_announced(session, producer_key)
        successful = True
    finally:
        if session is not None:
            session.close()
        stop_node(node, args)
        if successful and not (args.keep_logs or args.leave_running):
            shutil.rmtree(Utils.DataPath, ignore_errors=True)
        Utils.Print(f"Transaction dedup test {'passed' if successful else 'failed'}; logs: {Utils.DataPath}")


if __name__ == "__main__":
    main()
