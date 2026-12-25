#!/usr/bin/env python3
"""Exercise what a node does with the block numbers its peers claim, and what it sends while it syncs.

A producer, which also finalizes, and a relay without producer or finalizer keys share a chain. Raw p2p sessions make
the claims, and a raw session in good standing, the witness, records what the node sends.

* ``late_relay``: a relay started once the chain is more than 30 seconds old syncs from the producer, and sends its
  witness only the blocks that were less than 30 seconds old when it synced them.

* ``unasked_blocks``: a node catching up to LIB keeps a peer that sends it blocks it did not ask for and cannot link
  yet, as many as the peer's limit, and closes it when it goes on past the limit.

Then, on the producer and on the relay:

* ``refused_claims``: a handshake or status notice claiming a block above the highest the chain can have reached, or a
  notice whose root is above its head, ends the session, and none starts LIB catch-up; nor does a notice on a session
  that carries only transactions, or one for a root the node has reached.
* ``sends_while_syncing``: a notice for a block a little above the head, which the chain can have reached by a clock
  within the tolerated skew, starts LIB catch-up. Until it ends the node sends the witness every block and votes, and
  takes transactions from peers.

Every port the test binds, the source ports of its raw sessions included, comes from the test's bind-registry lease
through Utils.getPort.
"""

import secrets
import shutil
import time
from pathlib import Path

from TestHarness import TestHelper, Utils
from TestHarness.raw_p2p import (BLOCK_ID_BYTES, LOOPBACK, RESPONSE_TIMEOUT_SECONDS, STATUS_NOTICE_FIELDS, GoAwayReason,
                                 MessageTag, connect, frame, launch_nodeop, node_log, open_incoming, producer_args,
                                 run_peers_until, stop_node, wait_for_chain_id, wait_for_log, write_genesis)


# Every session dials from loopback, a single subnet, so the per-subnet limit must not be what refuses one.
MAX_NODES_PER_SUBNET = 100
# A relay drops votes unless it has vote threads.
VOTE_THREADS = 4
# A block id starts with its block number, big-endian.
BLOCK_NUM_BYTES = 4
# block_timestamp_type: slots of half a second since the start of 2025.
SLOTS_PER_SECOND = 2
SLOT_EPOCH_SECONDS = 1735689600
# block_state::recent_block_max_age, the age from which a syncing node does not send a block on.
RECENT_BLOCK_SECONDS = 30
# Age of the chain when the relay joins: blocks on both sides of RECENT_BLOCK_SECONDS.
LATE_RELAY_BLOCKS = (RECENT_BLOCK_SECONDS + 10) * SLOTS_PER_SECOND
PRODUCTION_TIMEOUT_SECONDS = 90
# Blocks a peer may send unasked: those of RECENT_BLOCK_SECONDS. As many again are more than the 13 rejected blocks,
# 2 ms or more apart, that block_status_monitor allows.
UNASKED_BLOCKS = RECENT_BLOCK_SECONDS * SLOTS_PER_SECOND
UNASKED_BLOCK_GAP_SECONDS = 0.005
# Long enough for the node to act on a session it was going to close.
SETTLE_SECONDS = 2
SYNC_TIMEOUT_SECONDS = 30
# Blocks above the head: far past the tolerated clock skew of 15 seconds, or 30 blocks, and well within it.
UNREACHABLE_LEAD_BLOCKS = 1000
REACHABLE_LEAD_BLOCKS = 12

LIB_CATCHUP_STARTED_LOG = "becoming lib catchup"
LIB_CATCHUP_ENDED_LOG = "old state lib catchup becoming"
CLOCK_LOG = "If this happens with every peer, check this node's clock"


def claimed_id(block_num):
    """Return an id for block block_num that no block has."""
    return block_num.to_bytes(BLOCK_NUM_BYTES, "big") + secrets.token_bytes(BLOCK_ID_BYTES - BLOCK_NUM_BYTES)


def irreversible_id(node):
    """Return the id of the node's last irreversible block."""
    return bytes.fromhex(node.getInfo(exitOnError=True)["last_irreversible_block_id"])


def empty_transaction_frame():
    """Return a transaction_message for a transaction without actions: a node that reads it ends the session."""
    # packed_transaction: no signatures, no compression, no context-free data, then the packed transaction, all zero:
    # expiration, ref_block_num, ref_block_prefix, three limits, and empty lists of context-free actions, actions and
    # extensions.
    packed_trx = bytes(4 + 2 + 4 + 3 + 3)
    return frame(MessageTag.transaction, bytes(32) + bytes([0, 0, 0, len(packed_trx)]) + packed_trx)


def wait_for_go_away(peer, reason):
    """Wait for the node to end peer's session with the reason."""
    peer.run_until(lambda: peer.go_away is not None, time.monotonic() + RESPONSE_TIMEOUT_SECONDS)
    assert peer.go_away == reason, f"{peer.label}: go_away {peer.describe_go_away()}, expected {reason.name}"
    peer.close()


def send_ignored_notice(peer, block_num):
    """Send a notice for block block_num, which the node ignores, and wait until it has read past the notice."""
    peer.send_lib_sync_notice(claimed_id(block_num))
    peer.send(empty_transaction_frame())
    assert peer.run_until(lambda: peer.closed, time.monotonic() + RESPONSE_TIMEOUT_SECONDS), \
        f"{peer.label}: node did not read the transaction behind the notice"


def run_refused_claims(name, node, p2p_port, chain_id):
    """Claims of an unreachable block, or of a root above the head, end the session without starting LIB catch-up."""
    root_id = irreversible_id(node)
    catchups = node_log(node).count(LIB_CATCHUP_STARTED_LOG)
    unreachable_num = node.getHeadBlockNum() + UNREACHABLE_LEAD_BLOCKS

    handshaker = connect(p2p_port, f"{name}: unreachable handshake")
    handshaker.send_handshake(chain_id, fork_db_root_id=claimed_id(unreachable_num))
    wait_for_go_away(handshaker, GoAwayReason.benign_other)

    notifier = open_incoming(p2p_port, chain_id, f"{name}: unreachable notice", fork_db_root_id=root_id)
    notifier.send_lib_sync_notice(claimed_id(unreachable_num))
    wait_for_go_away(notifier, GoAwayReason.benign_other)

    wait_for_log(node, f"peer claims block {unreachable_num}, above ", 2)
    wait_for_log(node, CLOCK_LOG, 2)

    inverted = open_incoming(p2p_port, chain_id, f"{name}: root above head", fork_db_root_id=root_id)
    head_num = node.getHeadBlockNum()
    inverted.send(frame(MessageTag.peer_status_notice,
                        STATUS_NOTICE_FIELDS.pack(True, claimed_id(head_num + 2), claimed_id(head_num + 1), 1)))
    wait_for_go_away(inverted, GoAwayReason.fatal_other)

    reached = open_incoming(p2p_port, chain_id, f"{name}: reached root", fork_db_root_id=root_id)
    send_ignored_notice(reached, node.getHeadBlockNum())

    transactions_only = connect(p2p_port, f"{name}: transactions only")
    transactions_only.connection_type = ":trx"
    transactions_only.send_handshake(chain_id, fork_db_root_id=root_id)
    assert transactions_only.run_until(lambda: transactions_only.handshake_generations,
                                       time.monotonic() + RESPONSE_TIMEOUT_SECONDS), \
        f"{transactions_only.label}: node did not answer the handshake"
    send_ignored_notice(transactions_only, node.getHeadBlockNum() + REACHABLE_LEAD_BLOCKS)

    assert node_log(node).count(LIB_CATCHUP_STARTED_LOG) == catchups, f"{name}: one of the claims started LIB catch-up"
    Utils.Print(f"PASS: refused_claims, {name}")


def run_sends_while_syncing(name, node, p2p_port, chain_id):
    """The node keeps sending blocks and votes, and taking transactions, during LIB catch-up."""
    log = node_log(node)
    started, ended = log.count(LIB_CATCHUP_STARTED_LOG), log.count(LIB_CATCHUP_ENDED_LOG)
    root_id = irreversible_id(node)
    peers = [open_incoming(p2p_port, chain_id, f"{name}: {label}", fork_db_root_id=root_id)
             for label in ("witness", "claimant", "transaction sender")]
    witness, claimant, sender = peers

    def wait_until(predicate, message, timeout=RESPONSE_TIMEOUT_SECONDS):
        assert run_peers_until(peers, predicate, time.monotonic() + timeout), f"{name}: {message}"

    def last_block():
        return witness.blocks[-1][0] if witness.blocks else 0

    joined_num = node.getHeadBlockNum()
    wait_until(lambda: last_block() > joined_num, "node did not send the witness new blocks")
    claimed_num = node.getHeadBlockNum() + REACHABLE_LEAD_BLOCKS
    claimant.send_lib_sync_notice(claimed_id(claimed_num))
    wait_until(lambda: claimant.sync_requests, "node did not ask the claimant for blocks")
    start_num = node.getHeadBlockNum()
    assert node_log(node).count(LIB_CATCHUP_STARTED_LOG) == started + 1, f"{name}: node did not start LIB catch-up"
    sender.send(empty_transaction_frame())

    wait_until(lambda: node_log(node).count(LIB_CATCHUP_ENDED_LOG) > ended, "node did not end LIB catch-up",
               SYNC_TIMEOUT_SECONDS)
    transaction_read = sender.closed
    end_num = node.getHeadBlockNum()
    assert end_num > start_num, f"{name}: LIB catch-up ended before the node had a new block"
    wait_until(lambda: last_block() >= end_num, f"node did not send the witness block {end_num}")

    block_nums = [num for num, _, _ in witness.blocks]
    assert block_nums == list(range(block_nums[0], block_nums[-1] + 1)), \
        f"{name}: node did not send the witness every block of {start_num} to {end_num}: {block_nums}"
    assert any(start_num < num <= end_num for num in witness.vote_block_nums), \
        f"{name}: node sent the witness no vote for blocks {start_num + 1} to {end_num}: {witness.vote_block_nums}"
    assert transaction_read, f"{name}: node did not read the transaction before LIB catch-up ended"
    for peer in peers:
        if not peer.closed:
            peer.close()
    Utils.Print(f"PASS: sends_while_syncing, {name}, blocks {start_num} to {end_num}")


def run_unasked_blocks(node, p2p_port, chain_id, blocks):
    """The node, waiting for the peer it syncs from, keeps another peer that sends it blocks, the last of blocks, up to
    the limit, and closes it past the limit."""
    root_id = irreversible_id(node)
    source = open_incoming(p2p_port, chain_id, "behind: sync source", fork_db_root_id=root_id)
    sender = open_incoming(p2p_port, chain_id, "behind: block sender", fork_db_root_id=root_id)
    peers = [source, sender]
    source.send_lib_sync_notice(claimed_id(blocks[-1][0]))
    assert run_peers_until(peers, lambda: source.sync_requests, time.monotonic() + RESPONSE_TIMEOUT_SECONDS), \
        "behind: node did not start syncing"

    def send_blocks():
        for _, _, packed_block in blocks[-UNASKED_BLOCKS:]:
            sender.send_block(packed_block)
            time.sleep(UNASKED_BLOCK_GAP_SECONDS)
        run_peers_until(peers, lambda: sender.closed, time.monotonic() + SETTLE_SECONDS)

    send_blocks()
    assert not sender.closed, "behind: node closed a peer within the limit of blocks it did not ask for"
    send_blocks()
    assert sender.closed, "behind: node kept a peer past the limit of blocks it did not ask for"
    for peer in peers:
        if not peer.closed:
            peer.close()
    Utils.Print(f"PASS: unasked_blocks, {UNASKED_BLOCKS} blocks up to {blocks[-1][0]}")


def record_history(producer, p2p_port, chain_id):
    """Wait until the producer's chain is old enough for the relay to join; return the blocks sent on the way."""
    recorder = open_incoming(p2p_port, chain_id, "producer: recorder", fork_db_root_id=irreversible_id(producer))
    assert recorder.run_until(lambda: recorder.blocks and recorder.blocks[-1][0] >= LATE_RELAY_BLOCKS,
                              time.monotonic() + PRODUCTION_TIMEOUT_SECONDS), "producer did not make the history"
    recorder.close()
    return recorder.blocks


def run_late_relay(producer, producer_port, relay, relay_port, chain_id):
    """The relay syncs the producer's chain and sends its witness only blocks that were recent when it synced them."""
    witness = open_incoming(relay_port, chain_id, "relay: witness", fork_db_root_id=irreversible_id(relay))
    oldest_recent_slot = (time.time() - RECENT_BLOCK_SECONDS - SLOT_EPOCH_SECONDS) * SLOTS_PER_SECOND
    target = producer.getHeadBlockNum()
    relay.processUrllibRequest("net", "connect", payload=f"{LOOPBACK}:{producer_port}", exitOnError=True)
    assert witness.run_until(lambda: witness.blocks and witness.blocks[-1][0] > target,
                             time.monotonic() + SYNC_TIMEOUT_SECONDS), \
        f"relay did not sync past block {target} and send it on; see {relay.data_dir / 'stderr.txt'}"
    wait_for_log(relay, LIB_CATCHUP_STARTED_LOG)
    wait_for_log(relay, LIB_CATCHUP_ENDED_LOG)
    first_num, first_slot, _ = witness.blocks[0]
    assert first_slot >= oldest_recent_slot, \
        f"relay sent on block {first_num}, {oldest_recent_slot - first_slot} slots too old, while syncing"
    witness.close()
    Utils.Print(f"PASS: late_relay, synced to block {target}, sent on from block {first_num}")


def main():
    """Run the cases on one chain and keep node logs on any failure."""
    args = TestHelper.parse_args({"--keep-logs", "--leave-running", "-v"})
    Utils.Debug = args.v
    successful = False
    producer = relay = behind = None
    try:
        genesis_path, bios_key = write_genesis(Path(Utils.DataPath))
        common_args = ["--plugin", "sysio::net_api_plugin", "--p2p-max-nodes-per-host", str(MAX_NODES_PER_SUBNET)]
        producer, producer_port = launch_nodeop("producer", [*producer_args(bios_key), *common_args], genesis_path)
        relay, relay_port = launch_nodeop("relay", ["--vote-threads", str(VOTE_THREADS), *common_args], genesis_path)
        behind, behind_port = launch_nodeop("behind", common_args, genesis_path)
        chain_id = wait_for_chain_id(producer)
        for node in (relay, behind):
            wait_for_chain_id(node)
        blocks = record_history(producer, producer_port, chain_id)
        run_unasked_blocks(behind, behind_port, chain_id, blocks)
        stop_node(behind, args)
        behind = None
        run_late_relay(producer, producer_port, relay, relay_port, chain_id)
        for name, node, port in (("producer", producer, producer_port), ("relay", relay, relay_port)):
            run_refused_claims(name, node, port, chain_id)
            run_sends_while_syncing(name, node, port, chain_id)
        successful = True
    finally:
        for node in (producer, relay, behind):
            stop_node(node, args)
        if successful and not (args.keep_logs or args.leave_running):
            shutil.rmtree(Utils.DataPath, ignore_errors=True)
        Utils.Print(f"Sync claims test {'passed' if successful else 'failed'}; logs: {Utils.DataPath}")


if __name__ == "__main__":
    main()
