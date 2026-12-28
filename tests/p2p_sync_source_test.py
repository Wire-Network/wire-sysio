#!/usr/bin/env python3
"""Exercise which blocks move a LIB catch-up along: those the node asked a peer for, the next needed one at a time.

Each case starts a node at genesis and serves it a producer's chain over raw p2p sessions. The node asks the first
session, its sync source, for the whole chain and gets the first blocks; a second session offers the same chain.

* ``repeating_source``: the source then only repeats blocks the node has. The node replaces it with the second session
  once the response timeout passes, and finishes from there.
* ``stopped_source``: a third session sends a block, unasked, and the source stops. The node replaces the source.
* ``unasked_bad_block``: a third session sends an invalid block, unasked, with the number of a block the node has. The
  node closes that session and finishes from its source without asking for any block again.
* ``unasked_next_block``: a third session sends the next needed block, unasked. The node adds it to its chain at once
  and finishes from its source.
* ``unasked_blocks_past_range``: with a short sync-fetch-span, a third session sends the rest of the source's range and
  blocks after it, unasked. The node adds them without asking for the range again, and finishes range by range.

``overlapping_request`` is about the peer that serves: a session asks the producer for the second half of its chain and,
with that under way at a capped rate, for all of it. The producer sends the first half too.

Every port the test binds, the source ports of its raw sessions included, comes from the test's bind-registry lease
through Utils.getPort.
"""

import shutil
import struct
import time
from pathlib import Path

from TestHarness import TestHelper, Utils
from TestHarness.TestHelper import AppArgs
from TestHarness.raw_p2p import (LOOPBACK, RESPONSE_TIMEOUT_SECONDS, launch_nodeop, open_incoming, producer_args,
                                 run_peers_until, stop_node, wait_for_block, wait_for_chain_id, write_genesis)


# Every session dials from loopback, a single subnet, so the per-subnet limit must not be what refuses one.
MAX_NODES_PER_SUBNET = 100
# Long enough for the blocks served first to be 30 seconds old, as blocks have to be for the node to stage them.
CHAIN_BLOCKS = 100
PRODUCTION_TIMEOUT_SECONDS = 90
# Last block the source serves before the case proper: too few to fill a batch, so they wait staged.
SERVED_LAST = 11
# Blocks sent unasked past the end of the source's range, and the sync-fetch-span that ends the range early.
PAST_RANGE_BLOCKS = 10
SPANS = {"unasked_blocks_past_range": 20}
# block_sync_rate_limiter::sync_response_timeout is 8 seconds; the rest is for a loaded host.
REPLACE_TIMEOUT_SECONDS = 16
REPEAT_SECONDS = 1
FINISH_TIMEOUT_SECONDS = 30
# Holds the second half of the chain, more than 20 KB, to some seconds; the cap applies to a session that is behind.
CAPPED_RATE = "2KB/s"
OVERLAPPING_REQUEST = "overlapping_request"


class CatchUp:
    """A node catching up to the producer's chain from raw sessions, its source having served up to SERVED_LAST."""

    def __init__(self, name, genesis_path, chain_id, blocks, tip_id, span):
        """Start the node at genesis, and have it ask the source session for the chain and get the first blocks.

        blocks maps each block number to its packed block; tip_id is the id of the last; span is the most blocks the
        node asks for at once.
        """
        self.name = name
        self.blocks = blocks
        self.tip = max(blocks)
        self.peers = []
        self.node, self.p2p_port = launch_nodeop(name, ["--p2p-max-nodes-per-host", str(MAX_NODES_PER_SUBNET),
                                                        "--sync-fetch-span", str(span)], genesis_path)
        self.chain_id, self.tip_id = chain_id, tip_id
        wait_for_chain_id(self.node)
        self.source = self.open("source", tip_id)
        self.source.send_lib_sync_notice(tip_id)
        self.wait(lambda: self.source.sync_requests, "node did not ask the source for blocks")
        assert self.source.sync_requests == [(2, min(self.tip, span + 1))], \
            f"{name}: unexpected request {self.source.sync_requests}"
        self.other = self.open("other source", tip_id)
        self.serve(self.source, 2, SERVED_LAST)

    def open(self, label, block_id):
        """Open a session whose root and head is the block with this id."""
        peer = open_incoming(self.p2p_port, self.chain_id, f"{self.name}: {label}", fork_db_root_id=block_id)
        self.peers.append(peer)
        return peer

    def wait(self, predicate, message, timeout=RESPONSE_TIMEOUT_SECONDS):
        """Serve the sessions until predicate() holds; fail with the message at the timeout."""
        assert run_peers_until(self.peers, predicate, time.monotonic() + timeout), \
            f"{self.name}: {message}; see {self.node.data_dir / 'stderr.txt'}"

    def send_block(self, peer, packed_block):
        """Send a block and wait until the node has read it."""
        peer.send_block(packed_block)
        self.wait_read(peer)

    def wait_read(self, peer):
        """Wait until the node has read what peer sent: it answers every ping, one of them behind that."""
        peer.ping()
        pings = peer.pings
        self.wait(lambda: peer.closed or peer.ping_replies >= pings, f"node did not answer {peer.label}")

    def serve(self, peer, first, last):
        """Send blocks first to last and wait until the node has read them."""
        for block_num in range(first, last + 1):
            peer.send_block(self.blocks[block_num])
        self.wait_read(peer)

    def open_stranger(self):
        """Open a session at genesis, which the node asks for nothing."""
        return self.open("stranger", bytes.fromhex(self.node.getBlock(1, exitOnError=True)["id"]))

    def wait_replaced(self, repeated_block=None):
        """Wait until the node asks the other session for the blocks the source did not send.

        Meanwhile the source sends repeated_block, if given, every REPEAT_SECONDS.
        """
        deadline = time.monotonic() + REPLACE_TIMEOUT_SECONDS
        while not self.other.sync_requests and time.monotonic() < deadline:
            if repeated_block is not None and not self.source.closed:
                self.source.send_block(repeated_block)
            run_peers_until(self.peers, lambda: self.other.sync_requests, time.monotonic() + REPEAT_SECONDS)
        assert self.other.sync_requests, \
            f"{self.name}: node did not replace its source; see {self.node.data_dir / 'stderr.txt'}"
        assert self.other.sync_requests == [(SERVED_LAST + 1, self.tip)], \
            f"{self.name}: unexpected request {self.other.sync_requests}"

    def finish(self, peer):
        """Serve the rest of the chain from peer and wait until the node has all of it."""
        self.serve(peer, SERVED_LAST + 1, self.tip)
        assert wait_for_block(self.node, "head_block_num", self.tip, time.monotonic() + FINISH_TIMEOUT_SECONDS), \
            f"{self.name}: node did not finish; see {self.node.data_dir / 'stderr.txt'}"

    def assert_source_kept(self):
        """The node asked its source once, and the other session for nothing."""
        self.wait_read(self.source)
        self.wait_read(self.other)
        assert not self.source.closed, f"{self.name}: node closed its source"
        assert len(self.source.sync_requests) == 1 and not self.other.sync_requests, \
            f"{self.name}: node asked again: {self.source.sync_requests}, {self.other.sync_requests}"

    def close(self, args):
        """Close the sessions and stop the node."""
        for peer in self.peers:
            if not peer.closed:
                peer.close()
        stop_node(self.node, args)


def head_num(node):
    """Return the node's head block number."""
    return node.getInfo(exitOnError=True)["head_block_num"]


def run_repeating_source(case):
    """A source that only repeats blocks the node has is replaced."""
    case.wait_replaced(repeated_block=case.blocks[SERVED_LAST])
    case.finish(case.other)


def run_stopped_source(case):
    """A source that stops is replaced, also after another peer sent a block unasked."""
    case.send_block(case.open_stranger(), case.blocks[SERVED_LAST])
    case.wait_replaced()
    case.finish(case.other)


def run_unasked_bad_block(case):
    """An invalid block that was not asked for ends its sender's session and leaves the sync alone."""
    bad_block = bytearray(case.blocks[SERVED_LAST])
    slot, = struct.unpack_from("<I", bad_block)
    struct.pack_into("<I", bad_block, 0, slot + 1)
    stranger = case.open_stranger()
    case.send_block(stranger, bytes(bad_block))
    case.wait(lambda: stranger.closed, "node kept the sender of an invalid block")
    case.finish(case.source)
    case.assert_source_kept()


def run_unasked_next_block(case):
    """The next needed block, sent unasked, joins the node's chain at once."""
    case.send_block(case.open_stranger(), case.blocks[SERVED_LAST + 1])
    assert wait_for_block(case.node, "head_block_num", SERVED_LAST + 1, time.monotonic() + RESPONSE_TIMEOUT_SECONDS), \
        f"{case.name}: node did not add the block"
    case.finish(case.source)
    case.assert_source_kept()


def run_unasked_blocks_past_range(case):
    """Blocks past the source's range, sent unasked, join the chain without the node asking for its range again."""
    range_end = case.source.sync_requests[0][1]
    stranger = case.open_stranger()
    case.serve(stranger, SERVED_LAST + 1, range_end + PAST_RANGE_BLOCKS)
    assert wait_for_block(case.node, "head_block_num", range_end + PAST_RANGE_BLOCKS,
                          time.monotonic() + RESPONSE_TIMEOUT_SECONDS), f"{case.name}: node did not add the blocks"
    case.assert_source_kept()

    # the rest of the range, which the node has, lets sync go on: serve every range it asks for from there
    case.serve(case.source, SERVED_LAST + 1, range_end)
    served = {case.source: 1, case.other: 0}

    def ask():
        return next((peer for peer in served if len(peer.sync_requests) > served[peer]), None)

    while head_num(case.node) < case.tip:
        case.wait(lambda: ask() or head_num(case.node) >= case.tip, "node stopped asking for blocks")
        peer = ask()
        if peer is not None:
            case.serve(peer, *peer.sync_requests[served[peer]])
            served[peer] += 1


CASES = {
    "repeating_source": run_repeating_source,
    "stopped_source": run_stopped_source,
    "unasked_bad_block": run_unasked_bad_block,
    "unasked_next_block": run_unasked_next_block,
    "unasked_blocks_past_range": run_unasked_blocks_past_range,
}


def run_overlapping_request(producer, p2p_port, chain_id):
    """A request that starts before the range being sent is served from its own start."""
    genesis_id = bytes.fromhex(producer.getBlock(1, exitOnError=True)["id"])
    peer = open_incoming(p2p_port, chain_id, OVERLAPPING_REQUEST, fork_db_root_id=genesis_id)
    half = CHAIN_BLOCKS // 2
    peer.send_sync_request(half, CHAIN_BLOCKS)
    assert peer.run_until(lambda: peer.blocks, time.monotonic() + RESPONSE_TIMEOUT_SECONDS), \
        f"{OVERLAPPING_REQUEST}: producer did not send the first range"
    peer.send_sync_request(2, CHAIN_BLOCKS)
    peer.run_until(lambda: peer.blocks[-1][0] < half, time.monotonic() + FINISH_TIMEOUT_SECONDS)
    block_nums = [num for num, _, _ in peer.blocks]
    peer.close()
    assert 2 in block_nums, f"{OVERLAPPING_REQUEST}: producer did not send block 2: {block_nums}"
    assert block_nums.index(2) < CHAIN_BLOCKS - half, \
        f"{OVERLAPPING_REQUEST}: producer finished the first range before the second: {block_nums}"
    Utils.Print(f"PASS: {OVERLAPPING_REQUEST}")


def record_chain(genesis_path, bios_key, args):
    """Produce CHAIN_BLOCKS blocks; return the chain id, the packed blocks from 2 by number, and the last one's id.

    Runs the overlapping_request case, if selected, while the producer is up.
    """
    capped_port = Utils.getPort(Utils.PortAlternateP2P)
    producer, p2p_port = launch_nodeop("producer", [*producer_args(bios_key), "--p2p-max-nodes-per-host",
                                                    str(MAX_NODES_PER_SUBNET), "--p2p-listen-endpoint",
                                                    f"{LOOPBACK}:{capped_port}:{CAPPED_RATE}"], genesis_path)
    try:
        chain_id = wait_for_chain_id(producer)
        assert wait_for_block(producer, "last_irreversible_block_num", CHAIN_BLOCKS,
                              time.monotonic() + PRODUCTION_TIMEOUT_SECONDS), "producer did not make the chain"
        tip_id = bytes.fromhex(producer.getBlock(CHAIN_BLOCKS, exitOnError=True)["id"])
        recorder = open_incoming(p2p_port, chain_id, "recorder", fork_db_root_id=tip_id)
        recorder.send_sync_request(2, CHAIN_BLOCKS)

        def chain():
            return {num: packed for num, _, packed in recorder.blocks if num <= CHAIN_BLOCKS}

        assert recorder.run_until(lambda: len(chain()) == CHAIN_BLOCKS - 1,
                                  time.monotonic() + RESPONSE_TIMEOUT_SECONDS), "producer did not send its chain"
        recorder.close()
        if args.case in ("all", OVERLAPPING_REQUEST):
            run_overlapping_request(producer, capped_port, chain_id)
        return chain_id, chain(), tip_id
    finally:
        stop_node(producer, args)


def main():
    """Run the selected cases and keep node logs on any failure."""
    application_args = AppArgs()
    application_args.add("--case", str, "sync source case to exercise", default="all",
                         choices=["all", OVERLAPPING_REQUEST, *CASES])
    args = TestHelper.parse_args({"--keep-logs", "--leave-running", "-v"}, application_args)
    Utils.Debug = args.v
    successful = False
    try:
        genesis_path, bios_key = write_genesis(Path(Utils.DataPath))
        chain_id, blocks, tip_id = record_chain(genesis_path, bios_key, args)
        for name, run_case in CASES.items():
            if args.case in ("all", name):
                case = CatchUp(name, genesis_path, chain_id, blocks, tip_id, SPANS.get(name, CHAIN_BLOCKS))
                try:
                    run_case(case)
                finally:
                    case.close(args)
                Utils.Print(f"PASS: {name}")
        successful = True
    finally:
        if successful and not (args.keep_logs or args.leave_running):
            shutil.rmtree(Utils.DataPath, ignore_errors=True)
        Utils.Print(f"Sync source test {'passed' if successful else 'failed'}; logs: {Utils.DataPath}")


if __name__ == "__main__":
    main()
