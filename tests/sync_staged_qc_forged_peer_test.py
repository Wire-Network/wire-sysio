#!/usr/bin/env python3

import re
import shutil
import signal
import struct
import time
from pathlib import Path

from TestHarness import Cluster, TestHelper, Utils, WalletMgr
from TestHarness.TestHelper import AppArgs
from TestHarness.raw_p2p import RESPONSE_TIMEOUT_SECONDS, open_incoming, run_peers_until, wait_for_chain_id

###############################################################################################################
# sync_staged_qc_forged_peer_test
#
# A peer serving a block with a forged QC to a node syncing with staged QC checks is dropped, the forged block never
# enters the node's fork database, and the node finishes syncing from an honest peer.
#
# A block's QC proof (signed_block::qc) is covered by neither the block id nor the producer signature, so a peer
# can serve an honest block with another block's QC signature in its place. Replaying a block log checks no QC
# signatures, so a node replaying a doctored copy of an honest block log serves the forged block.
#
# Network, a line: bios -> node 0 (producer and finalizer) -> node 1 (relay) -> node 2 -> node 3.
#   node 2, the dishonest peer: started late on a copy of node 1's block log with one QC signature swapped for
#           another block's; it serves the forged block from its block log.
#   node 3, the syncing node: it stages blocks at least 30 seconds old, which covers the history, and checks their QCs
#           together; its only peer at first is node 2, which connects to it.
#
# Steps:
#   1. Produce history; stop node 1 and copy its block log to node 2, swapping the QC signature of a block well
#      below the head for that of the next block.
#   2. Start node 2 (it replays the doctored log) and node 3, which syncs from node 2, fails the staged check of the
#      forged QC, adds the blocks staged before it, drops it and the rest, and rejects node 2.
#   3. Stop node 2 and restart node 1 with node 3 as a peer: node 3 syncs the honest blocks to the head, with the
#      honest QC in the formerly forged block.
#
# With --handoff, node 2 leaves before the forged QC fails: node 3 connects to node 2, which serves sync blocks at
# about one a second; node 1 restarts with node 3 as a peer while node 2 still serves the range; and node 2 is stopped,
# and its connection removed, as soon as node 3 receives the forged block, which then waits staged, its QC unchecked or
# its failure not yet acted on. Node 3 asks node 1 for the blocks after the staged ones, and node 1's first block has
# the staged blocks checked and added: the forged QC fails with its sender gone, and node 3 must still start sync over
# and finish it from node 1, rejecting none of the history node 1 serves.
#
# With --third-peer, node 2 stays down and three raw sessions serve node 3 its doctored block log, so the block that has
# the staged blocks checked comes from a peer that is not the sync source:
#   the first serves the range before the forged block's;
#   the second serves the range with the forged QC, which waits staged;
#   the third is asked for the next range, making it the sync source, and serves nothing.
# The first then sends another version of a block it served. The forged QC fails, node 3 closes the second and third
# sessions, and it finishes syncing from node 1.
###############################################################################################################

Print = Utils.Print
errorExit = Utils.errorExit

appArgs = AppArgs()
appArgs.add_bool(flag="--handoff", help="stop the dishonest peer before the forged QC fails, so a block from the "
                                         "honest peer finds the failure with its sender gone")
appArgs.add_bool(flag="--third-peer", help="have a peer that is not the sync source send the block that finds the "
                                             "forged QC")
args = TestHelper.parse_args({"-v", "--dump-error-details", "--leave-running", "--keep-logs", "--unshared"},
                             applicationSpecificArgs=appArgs)
Utils.Debug = args.v
dumpErrorDetails = args.dump_error_details
handoff = args.handoff
thirdPeer = args.third_peer
assert not (handoff and thirdPeer), "--handoff and --third-peer are separate variants"

relayNodeId = 1
dishonestNodeId = 2
totalNodes = 4
producerNodes = 1
# blocks the chain produces before node 1 stops; the forged block lies in the middle
historyBlocks = 240
# --third-peer: blocks on either side of the forged one in its range, too few to fill a batch, so that they wait staged
thirdPeerMargin = 5
syncTimeout = 180
# --handoff: node 2's sync rate cap, about a block a second, so node 2 can be stopped with the forged block staged
handoffRateCap = "500B/s"
handoffPollSeconds = 0.1
# --handoff: seconds between node 1's reconnect attempts (connection-cleanup-period), after node 3 restarts its sync
handoffReconnectSeconds = 2
# node 3's log lines for: a received sync block, a failed staged QC, staged blocks failing as another peer's block
# arrives, a peer closed for a rejected block, and a block rejected, with its number
receivedBlockLog = "got block {}:"
receivedAnyBlockLog = r"got block \d+:"
forgedQcFailedLog = "QC of staged block {} .*failed its signature check"
handoffFailedLog = "blocks staged from connection .* failed their checks"
peerClosedLog = "not accepted, closing connection"
blockRejectedLog = r"rejected block (\d+)"

# Byte layout of the end of a packed signed_block whose QC has no pending-policy signature: the active policy's
# aggregate signature (varint length 192, then 192 bytes), the absent pending_policy_sig (one zero byte) and the empty
# block_extensions (one zero byte). A block log entry is the packed block followed by its 8-byte position.
signatureBytes = 192
signatureLengthVarint = bytes([0xc0, 0x01])
qcTrailerBytes = 2                 # absent pending_policy_sig, empty block_extensions
positionBytes = 8
blockLogPreambleFormat = "<II"     # block log version, first block number
previousIdOffset = 4 + 8           # timestamp and producer precede the previous block id in a block header


def stripOptions(cmd, names):
    """The command line without the options in names, each followed by its value."""
    result = []
    skip = False
    for arg in cmd:
        if skip:
            skip = False
            continue
        if arg in names:
            skip = True
            continue
        result.append(arg)
    return result


def p2pEndpoint(node):
    """The address a peer connects to node's p2p listener at."""
    listen = node.cmd[node.cmd.index("--p2p-listen-endpoint") + 1]
    return "localhost:" + listen.rsplit(":", 1)[1]


def readBlockLog(blocksDir):
    """The block log in blocksDir, the position of each block in it, and its first block's number."""
    log = (blocksDir / "blocks.log").read_bytes()
    index = (blocksDir / "blocks.index").read_bytes()
    _, firstBlockNum = struct.unpack_from(blockLogPreambleFormat, log)
    return log, struct.unpack(f"<{len(index) // positionBytes}Q", index), firstBlockNum


def blockRange(positions, firstBlockNum, blockNum):
    """Byte range of packed block blockNum, which is not the last, in a block log."""
    return positions[blockNum - firstBlockNum], positions[blockNum + 1 - firstBlockNum] - positionBytes


def signatureRange(log, positions, firstBlockNum, blockNum):
    """Byte range of the QC signature of block blockNum in a block log, after checking the bytes around it."""
    start, end = blockRange(positions, firstBlockNum, blockNum)
    previousNum = int.from_bytes(log[start + previousIdOffset:start + previousIdOffset + 4], "big")
    assert previousNum == blockNum - 1, f"block log entry at {start} is not block {blockNum}"
    sigEnd = end - qcTrailerBytes
    sigStart = sigEnd - signatureBytes
    assert log[sigEnd:end] == bytes(qcTrailerBytes), f"block {blockNum} has extensions or a pending-policy QC"
    assert log[sigStart - len(signatureLengthVarint):sigStart] == signatureLengthVarint, \
        f"block {blockNum} carries no QC signature where expected"
    return sigStart, sigEnd


def forgeQc(blocksDir, blockNum):
    """Swaps the QC signature of block blockNum in the block log in blocksDir for that of block blockNum + 1."""
    contents, positions, firstBlockNum = readBlockLog(blocksDir)
    log = bytearray(contents)
    forgedStart, forgedEnd = signatureRange(log, positions, firstBlockNum, blockNum)
    donorStart, donorEnd = signatureRange(log, positions, firstBlockNum, blockNum + 1)
    assert log[forgedStart:forgedEnd] != log[donorStart:donorEnd]
    log[forgedStart:forgedEnd] = log[donorStart:donorEnd]
    (blocksDir / "blocks.log").write_bytes(log)


def serveFromThirdPeer(syncing, blocksDir, forgedBlockNum, lastBlockNum, blockId):
    """Serves the syncing node the block log in blocksDir over raw sessions, up to past the block with the forged QC,
    and has a block of a session that is not the sync source follow the staged ones. Returns once the node closes the
    sync source.

    blockId maps a block number to its id; lastBlockNum is the head the sync source claims.
    """
    log, positions, firstBlockNum = readBlockLog(blocksDir)
    def packedBlock(blockNum):
        start, end = blockRange(positions, firstBlockNum, blockNum)
        return log[start:end]

    chainId = wait_for_chain_id(syncing)
    p2pPort = int(p2pEndpoint(syncing).rsplit(":", 1)[1])
    peers = []
    def openPeer(label, headNum):
        peers.append(open_incoming(p2pPort, chainId, label, fork_db_root_id=blockId(headNum)))
        return peers[-1]
    def waitFor(predicate, message):
        assert run_peers_until(peers, predicate, time.monotonic() + RESPONSE_TIMEOUT_SECONDS), message
    def serve(peer):
        first, last = peer.sync_requests[-1]
        for blockNum in range(first, last + 1):
            peer.send_block(packedBlock(blockNum))

    # each peer connects once the one before it is asked for blocks, so each range ends at its peer's head
    firstHead = forgedBlockNum - thirdPeerMargin - 1
    first = openPeer("first peer", firstHead)
    first.send_lib_sync_notice(blockId(firstHead))
    waitFor(lambda: first.sync_requests, "node 3 did not sync from the first peer")
    second = openPeer("second peer", forgedBlockNum + thirdPeerMargin)
    serve(first)
    waitFor(lambda: second.sync_requests, "node 3 did not sync from the second peer")
    source = openPeer("sync source", lastBlockNum)
    serve(second)
    waitFor(lambda: source.sync_requests, "node 3 did not make the third peer its sync source")
    assert syncing.findInLog(forgedQcFailedLog.format(forgedBlockNum)) is None, "the forged QC was checked too early"

    # a block above node 3's root and inside the range the first peer was asked for, with another timestamp: node 3 does
    # not have it, and leaves the sync source in place when it arrives
    otherBlock = bytearray(packedBlock(firstHead - 1))
    slot, = struct.unpack_from("<I", otherBlock)
    struct.pack_into("<I", otherBlock, 0, slot + 1)
    first.send_block(bytes(otherBlock))
    waitFor(lambda: source.closed, "node 3 did not close its sync source")
    for peer in peers:
        if not peer.closed:
            peer.close()


walletMgr = WalletMgr(True)
cluster = Cluster(unshared=args.unshared, keepRunning=args.leave_running, keepLogs=args.keep_logs)
cluster.setWalletMgr(walletMgr)

testSuccessful = False
try:
    TestHelper.printSystemInfo("BEGIN")
    if cluster.launch(pnodes=producerNodes, prodCount=1, totalProducers=producerNodes, totalNodes=totalNodes,
                      unstartedNodes=2, loadSystemContract=False, activateIF=True, topo="line") is False:
        errorExit("Failed to stand up cluster.")

    node0 = cluster.getNode(0)
    relay = cluster.getNode(relayNodeId)

    Print("Produce history")
    assert relay.waitForBlock(historyBlocks, timeout=historyBlocks), "node 1 did not sync the history"
    relayLib = relay.getIrreversibleBlockNum()
    # at a block a second, an earlier forged block keeps the handoff variant short
    forgedBlockNum = relayLib // 4 if handoff else relayLib // 2
    honestBlock = node0.getBlock(forgedBlockNum, exitOnError=True)
    assert honestBlock.get("qc"), f"block {forgedBlockNum} carries no QC"

    Print(f"Stop node 1 and copy its block log to node 2 with the QC of block {forgedBlockNum} forged")
    relay.kill(signal.SIGTERM)
    assert not relay.verifyAlive(), "node 1 did not stop"
    dishonestBlocks = Path(Utils.getNodeDataDir(dishonestNodeId, "blocks"))
    dishonestBlocks.mkdir(parents=True, exist_ok=True)
    for name in ("blocks.log", "blocks.index"):
        shutil.copyfile(Path(Utils.getNodeDataDir(relayNodeId, "blocks")) / name, dishonestBlocks / name)
    forgeQc(dishonestBlocks, forgedBlockNum)

    Print("Start node 3, which syncs the doctored block log, and node 2, which replays it, unless --third-peer")
    dishonest = cluster.unstartedNodes[0]
    syncing = cluster.unstartedNodes[1]
    # node 2 takes its genesis from the block log it replays
    dishonest.cmd = stripOptions(dishonest.cmd, {"--genesis-json", "--genesis-timestamp"})
    syncing.cmd = stripOptions(syncing.cmd, {"--p2p-peer-address"})
    if handoff:
        # node 3 connects to node 2, whose listener caps the sync blocks it sends; node 2 connects to no one
        dishonestEndpoint = p2pEndpoint(dishonest)
        dishonest.cmd = stripOptions(dishonest.cmd, {"--p2p-peer-address"})
        listen = dishonest.cmd.index("--p2p-listen-endpoint") + 1
        dishonest.cmd[listen] = f"{dishonest.cmd[listen]}:{handoffRateCap}"
        # net_api_plugin lets the test remove node 2's connection once node 2 stops
        syncing.cmd += ["--p2p-peer-address", dishonestEndpoint, "--plugin", "sysio::net_api_plugin"]
    # otherwise node 2, if started, connects to node 3; nothing else does
    if thirdPeer:
        cluster.unstartedNodes.remove(dishonest)
    cluster.launchUnstarted(numToLaunch=len(cluster.unstartedNodes))

    forgedQcFailed = forgedQcFailedLog.format(forgedBlockNum)
    # the cluster sets connection-cleanup-period already: replace its value
    reconnectFlags = {"--connection-cleanup-period": str(handoffReconnectSeconds)} if handoff else None
    def restartRelay():
        assert relay.relaunch(chainArg=f"--p2p-peer-address {p2pEndpoint(syncing)}", addSwapFlags=reconnectFlags), \
            "node 1 did not restart"
    if handoff:
        def syncingFromDishonest():
            return syncing.findInLog(receivedAnyBlockLog) is not None
        assert Utils.waitForBool(syncingFromDishonest, timeout=syncTimeout), "node 3 did not sync from node 2"
        Print("Restart node 1 as node 3's second peer while node 2 serves the range")
        restartRelay()
        def forgedBlockReceived():
            return syncing.findInLog(receivedBlockLog.format(forgedBlockNum)) is not None
        assert Utils.waitForBool(forgedBlockReceived, timeout=syncTimeout, sleepTime=handoffPollSeconds), \
            "node 3 did not receive the forged block"
        dishonest.kill(signal.SIGKILL)
        assert syncing.findInLog(forgedQcFailed) is None, \
            "the forged QC failed before node 2 stopped; slow node 2 further (handoffRateCap)"
        # node 3 dialled node 2, so it keeps node 2's connection to reconnect: remove it, as for a peer that left
        syncing.processUrllibRequest("net", "disconnect", payload=dishonestEndpoint, exitOnError=True)
        Print("Stopped node 2 with the forged block staged on node 3, and removed its connection")
    elif thirdPeer:
        serveFromThirdPeer(syncing, dishonestBlocks, forgedBlockNum, relayLib,
                           lambda blockNum: bytes.fromhex(node0.getBlock(blockNum, exitOnError=True)["id"]))
    else:
        def forgedQcRejected():
            return syncing.findInLog(forgedQcFailed) is not None and \
                   syncing.findInLog(f"{peerClosedLog} immediately") is not None
        assert Utils.waitForBool(forgedQcRejected, timeout=syncTimeout), \
            "node 3 did not reject the block with the forged QC and drop the peer that served it"
        Print("Stop node 2")
        dishonest.kill(signal.SIGKILL)
    assert syncing.getHeadBlockNum() < forgedBlockNum, "node 3 applied blocks past the forged one"

    if not handoff:
        Print("Restart node 1 as node 3's honest peer")
        restartRelay()

    target = node0.getIrreversibleBlockNum()
    def syncedPastForgedBlock():
        return syncing.getIrreversibleBlockNum() >= target
    assert Utils.waitForBool(syncedPastForgedBlock, timeout=syncTimeout), "node 3 did not sync from the honest peer"

    if handoff or thirdPeer:
        assert syncing.findInLog(handoffFailedLog) is not None, \
            "the forged QC did not fail as another peer's block arrived"
    if handoff:
        # node 2's connection was gone before the forgery failed, and node 1 serves no block of the history (up to
        # relayLib) that node 3 should reject. A newer block node 1 relays as it catches up from node 0 can reach node 3
        # before node 3 syncs from node 1; it does not link, and node 3 rejects it.
        rejectedNums = {int(re.search(blockRejectedLog, line).group(1))
                        for line in syncing.linesInLog(blockRejectedLog)}
        rejectedHistory = sorted(num for num in rejectedNums if num <= relayLib)
        assert not rejectedHistory, f"node 3 rejected blocks {rejectedHistory} from node 1, the honest peer"
        assert syncing.findInLog(peerClosedLog) is None, "node 3 closed a peer for a rejected block"

    syncedBlock = syncing.getBlock(forgedBlockNum, exitOnError=True)
    assert syncedBlock["id"] == honestBlock["id"], f"node 3 holds another block {forgedBlockNum}"
    assert syncedBlock["qc"] == honestBlock["qc"], f"node 3 holds a QC for block {forgedBlockNum} that is not honest"

    testSuccessful = True
finally:
    TestHelper.shutdown(cluster, walletMgr, testSuccessful, dumpErrorDetails)

exit(0 if testSuccessful else 1)
