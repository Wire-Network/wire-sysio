#!/usr/bin/env python3

import re
import signal

from TestHarness import Cluster, TestHelper, Utils, WalletMgr

###############################################################################################################
# sync_staged_qc_test
#
# Honest sync with staged QC signature checks: a node that syncs from genesis, staging blocks too old to vote on and
# checking their QCs together before adding them, ends with the same state as a producer that checked every QC as it
# accepted its block.
#
# Network: two producers, each a finalizer, plus a late node started only once the chain has history. Blocks at
# least 30 seconds old are staged while sync blocks keep coming, so the late node stages the history it syncs and
# checks the blocks near the head as it accepts them.
#
# Steps:
#   1. Produce history, then change the finalizer policy (two finalizers to one) and wait until the new policy is
#      active, so the history the late node syncs holds QCs under two policies and the QCs made while the change was
#      pending.
#   2. Start the late node and let it follow the head.
#   3. Pause both producers at the same block. Once every node's head is that block, the late node's state integrity
#      hash must equal a producer's. On stop it must report staged QC checks that passed, and none that failed.
###############################################################################################################

Print = Utils.Print
errorExit = Utils.errorExit

args = TestHelper.parse_args({"-v", "--dump-error-details", "--leave-running", "--keep-logs", "--unshared"})
Utils.Debug = args.v
dumpErrorDetails = args.dump_error_details

producerNodes = 2
lateNodeId = 2
totalNodes = 3
# blocks the chain produces before the late node starts, beyond what the policy change takes; half of them are well
# past the 30 seconds after which a block may be staged
historyBlocks = 180
# blocks the late node follows the head for before production pauses
followBlocks = 20
# blocks past node0's head at which both producers pause
pauseLead = 5
syncTimeout = 180
summaryPattern = re.compile(r"staged QC verification: (\d+) QCs passed, (\d+) failed")

walletMgr = WalletMgr(True)
cluster = Cluster(unshared=args.unshared, keepRunning=args.leave_running, keepLogs=args.keep_logs)
cluster.setWalletMgr(walletMgr)

testSuccessful = False
try:
    TestHelper.printSystemInfo("BEGIN")
    if cluster.launch(pnodes=producerNodes, prodCount=1, totalProducers=producerNodes, totalNodes=totalNodes,
                      unstartedNodes=totalNodes - producerNodes, loadSystemContract=False,
                      activateIF=True) is False:
        errorExit("Failed to stand up cluster.")

    node0 = cluster.getNode(0)
    node1 = cluster.getNode(1)

    Print("Produce history")
    node0.waitForBlock(node0.getHeadBlockNum() + historyBlocks // 2, timeout=historyBlocks)

    Print("Change the finalizer policy from two finalizers to one")
    generationBefore = node0.getFinalizerInfo()["payload"]["active_finalizer_policy"]["generation"]
    transId = cluster.setFinalizers(nodes=[node0])
    assert transId is not None, "setfinalizer failed"
    assert node0.waitForTransFinalization(transId), f"setfinalizer transaction {transId} did not become final"

    def newPolicyActive():
        return node0.getFinalizerInfo()["payload"]["active_finalizer_policy"]["generation"] > generationBefore
    assert Utils.waitForBool(newPolicyActive, timeout=120), "the new finalizer policy did not become active"
    assert node0.waitForLibToAdvance(), "LIB did not advance under the new finalizer policy"

    Print("Produce more history under the new policy")
    node0.waitForBlock(node0.getHeadBlockNum() + historyBlocks // 2, timeout=historyBlocks)

    Print("Start the late node")
    cluster.launchUnstarted(numToLaunch=totalNodes - producerNodes)
    lateNode = cluster.getNode(lateNodeId)
    followTo = node0.getHeadBlockNum() + followBlocks
    assert lateNode.waitForBlock(followTo, timeout=syncTimeout), "the late node did not catch up to the head"

    # both producers stop at pauseBlock, so no later block can reach the late node once the hashes are read
    pauseBlock = node0.getHeadBlockNum() + pauseLead
    Print(f"Pause production at block {pauseBlock} and compare states there")
    for producer in (node0, node1):
        producer.processUrllibRequest("producer", "pause_at_block", {"block_num": pauseBlock}, exitOnError=True)
    for node in (node0, node1, lateNode):
        assert node.waitForBlock(pauseBlock, timeout=30), \
            f"node {node.nodeId} did not reach the pause block {pauseBlock}"

    # a producer paused on a block it built does not switch to a competing block at that height, so compare with
    # the producer whose head is the late node's
    def hashesAtLateHead():
        lateHash = lateNode.processUrllibRequest("producer", "get_integrity_hash")["payload"]
        for producer in (node0, node1):
            producerHash = producer.processUrllibRequest("producer", "get_integrity_hash")["payload"]
            if producerHash["head_block_id"] == lateHash["head_block_id"]:
                return producerHash, lateHash
        return None
    hashes = Utils.waitForObj(hashesAtLateHead, timeout=30)
    assert hashes is not None, "no producer reached the late node's head"
    producerHash, lateHash = hashes
    Print(f"Integrity hash at {lateHash['head_block_id']}: producer {producerHash['integrity_hash']}, "
          f"late node {lateHash['integrity_hash']}")
    assert lateHash["integrity_hash"] == producerHash["integrity_hash"], "the late node's state differs from the producer's"

    Print("Stop the late node and check its staged QC checks")
    lateNode.kill(signal.SIGTERM)
    assert not lateNode.verifyAlive(), "the late node did not stop"
    summaries = lateNode.linesInLog(summaryPattern.pattern)
    assert summaries, "the late node logged no staged QC verification summary"
    passed, failed = (int(g) for g in summaryPattern.search(summaries[-1]).groups())
    Print(f"Late node: {passed} QCs passed their staged checks, {failed} failed")
    assert passed > 0, "the late node staged no blocks"
    assert failed == 0, "staged QC checks failed on an honest chain"
    assert not lateNode.linesInLog("failed its signature check"), "the late node reported a failed QC"

    testSuccessful = True
finally:
    TestHelper.shutdown(cluster, walletMgr, testSuccessful, dumpErrorDetails)

exit(0 if testSuccessful else 1)
