#!/usr/bin/env python3

import shutil
import signal
import struct
from pathlib import Path

from TestHarness import Cluster, TestHelper, Utils, WalletMgr

###############################################################################################################
# sync_deferred_qc_forged_peer_test
#
# A peer serving a block with a forged QC to a node syncing with deferred QC checks is dropped, and the node
# finishes syncing from an honest peer.
#
# A block's QC proof (signed_block::qc) is covered by neither the block id nor the producer signature, so a peer
# can serve an honest block with another block's QC signature in its place. Replaying a block log checks no QC
# signatures, so a node replaying a doctored copy of an honest block log serves the forged block.
#
# Network, a line: bios -> node 0 (producer and finalizer) -> node 1 (relay) -> node 2 -> node 3.
#   node 2, the dishonest peer: started late on a copy of node 1's block log with one QC signature swapped for
#           another block's; it serves the forged block from its block log.
#   node 3, the syncing node: it defers the QC checks of blocks at least 30 seconds old, which covers the history;
#           its only peer at first is node 2, which connects to it.
#
# Steps:
#   1. Produce history; stop node 1 and copy its block log to node 2, swapping the QC signature of a block well
#      below the head for that of the next block.
#   2. Start node 2 (it replays the doctored log) and node 3, which syncs from node 2, fails the deferred check of
#      the forged QC, removes that block and its descendants, and rejects node 2.
#   3. Stop node 2 and restart node 1 with node 3 as a peer: node 3 syncs the honest blocks to the head, with the
#      honest QC in the formerly forged block.
###############################################################################################################

Print = Utils.Print
errorExit = Utils.errorExit

args = TestHelper.parse_args({"-v", "--dump-error-details", "--leave-running", "--keep-logs", "--unshared"})
Utils.Debug = args.v
dumpErrorDetails = args.dump_error_details

relayNodeId = 1
dishonestNodeId = 2
totalNodes = 4
producerNodes = 1
# blocks the chain produces before node 1 stops; the forged block lies in the middle
historyBlocks = 240
syncTimeout = 180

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


def signatureRange(log, positions, firstBlockNum, blockNum):
    """Byte range of the QC signature of block blockNum in a block log, after checking the bytes around it."""
    end = positions[blockNum + 1 - firstBlockNum] - positionBytes
    start = positions[blockNum - firstBlockNum]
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
    logPath = blocksDir / "blocks.log"
    log = bytearray(logPath.read_bytes())
    index = (blocksDir / "blocks.index").read_bytes()
    positions = struct.unpack(f"<{len(index) // positionBytes}Q", index)
    _, firstBlockNum = struct.unpack_from(blockLogPreambleFormat, log)
    forgedStart, forgedEnd = signatureRange(log, positions, firstBlockNum, blockNum)
    donorStart, donorEnd = signatureRange(log, positions, firstBlockNum, blockNum + 1)
    assert log[forgedStart:forgedEnd] != log[donorStart:donorEnd]
    log[forgedStart:forgedEnd] = log[donorStart:donorEnd]
    logPath.write_bytes(log)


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
    forgedBlockNum = relayLib // 2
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

    Print("Start node 2, which replays the doctored block log, and node 3, which syncs from it")
    dishonest = cluster.unstartedNodes[0]
    syncing = cluster.unstartedNodes[1]
    # node 2 takes its genesis from the block log it replays
    dishonest.cmd = stripOptions(dishonest.cmd, {"--genesis-json", "--genesis-timestamp"})
    syncing.cmd = stripOptions(syncing.cmd, {"--p2p-peer-address"}) # node 2 connects to it; nothing else does
    cluster.launchUnstarted(numToLaunch=2)

    rejectedPattern = f"rejecting block {forgedBlockNum} .*which failed its deferred QC check"
    def forgedQcRejected():
        return syncing.findInLog(f"block {forgedBlockNum} .*failed its deferred QC check") is not None and \
               syncing.findInLog(rejectedPattern) is not None
    assert Utils.waitForBool(forgedQcRejected, timeout=syncTimeout), \
        "node 3 did not reject the block with the forged QC"
    assert syncing.findInLog(f"block {forgedBlockNum} not accepted, closing connection immediately") is not None, \
        "node 3 did not drop the peer that served the forged QC"
    assert syncing.findInLog(f"removed block {forgedBlockNum} .*which failed its deferred QC check") is not None, \
        "node 3 did not remove the block with the forged QC"

    Print("Stop node 2 and restart node 1 as node 3's honest peer")
    dishonest.kill(signal.SIGKILL)
    assert relay.relaunch(chainArg=f"--p2p-peer-address {p2pEndpoint(syncing)}"), "node 1 did not restart"

    target = node0.getIrreversibleBlockNum()
    def syncedPastForgedBlock():
        return syncing.getIrreversibleBlockNum() >= target
    assert Utils.waitForBool(syncedPastForgedBlock, timeout=syncTimeout), "node 3 did not sync from the honest peer"

    syncedBlock = syncing.getBlock(forgedBlockNum, exitOnError=True)
    assert syncedBlock["id"] == honestBlock["id"], f"node 3 holds another block {forgedBlockNum}"
    assert syncedBlock["qc"] == honestBlock["qc"], f"node 3 holds a QC for block {forgedBlockNum} that is not honest"

    testSuccessful = True
finally:
    TestHelper.shutdown(cluster, walletMgr, testSuccessful, dumpErrorDetails)

exit(0 if testSuccessful else 1)
