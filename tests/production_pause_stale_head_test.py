#!/usr/bin/env python3
import datetime
import signal
import time

from TestHarness import Cluster, TestHelper, Utils, WalletMgr, ReturnType

####################################################################################
# production_pause_stale_head_test
#
# Test that production paused for missing votes recovers on its own once the head is
# too old for finalizers to vote on.
#
# Setup: node0 produces for defproducera, whose only finalizer runs on node1.
#
# 1. Shut down node1. node0 pauses production because no votes arrive.
# 2. node0's next block is a single block, timestamped once its head was too old for
#    finalizers to vote on (30 seconds), and the block after it waits as long.
# 3. Relaunch node1. It votes on the new block, and LIB advances again.
####################################################################################

Print=Utils.Print
errorExit=Utils.errorExit

args=TestHelper.parse_args({"-d","--keep-logs","--dump-error-details","-v","--leave-running","--unshared"})
delay=args.d
debug=args.v
dumpErrorDetails=args.dump_error_details
pnodes=1 # node0 produces for defproducera
totalNodes=pnodes + 1 # plus node1, the finalizer for defproducera

# Finalizers vote only on blocks younger than this (block_state::recent_block_max_age).
recent_block_max_age_s=30

Utils.Debug=debug
testSuccessful=False

def head_of(node):
    """The node's head block number and timestamp."""
    info=node.getInfo(exitOnError=True)
    return info["head_block_num"], datetime.datetime.fromisoformat(info["head_block_time"]).replace(tzinfo=datetime.timezone.utc)

def check_successor(head, head_time, prev, prev_time):
    """A block that follows `prev` is exactly one block later, made once `prev` was too old to vote on."""
    waited=(head_time - prev_time).total_seconds()
    assert head == prev + 1, f"node0 head is {head}, expected one block after {prev}"
    assert waited >= recent_block_max_age_s, f"node0 made block {head} only {waited:.1f}s after block {prev}"

cluster=Cluster(unshared=args.unshared, keepRunning=args.leave_running, keepLogs=args.keep_logs)
walletMgr=WalletMgr(True, keepRunning=args.leave_running, keepLogs=args.keep_logs)

try:
    TestHelper.printSystemInfo("BEGIN")

    cluster.setWalletMgr(walletMgr)

    specificExtraNodeopArgs={}
    specificExtraNodeopArgs[0]="--production-pause-vote-timeout-ms 1000"

    Print("Stand up cluster")
    # activateIF assumes each producer node runs a finalizer; here the finalizer runs on node1, so the
    # finalizer policy is set below.
    if cluster.launch(pnodes=pnodes, totalNodes=totalNodes, totalProducers=pnodes, prodCount=1, delay=delay,
                      loadSystemContract=False, specificExtraNodeopArgs=specificExtraNodeopArgs,
                      activateIF=False, signatureProviderForNonProducer=True) is False:
        errorExit("Failed to stand up sys cluster.")

    node0=cluster.getNode(0) # producer node for defproducera
    node1=cluster.getNode(1) # finalizer node for defproducera

    Print("Set finalizer policy with node1 as the finalizer for defproducera")
    transId=cluster.setFinalizers(nodes=[node1], finalizerNames=["defproducera"])
    assert transId is not None, "setfinalizers failed"
    assert cluster.biosNode.waitForTransFinalization(transId), f"setfinalizers transaction {transId} was not rolled into a LIB block"
    assert cluster.biosNode.waitForLibToAdvance(), "LIB did not advance after setFinalizers"

    cluster.biosNode.kill(signal.SIGTERM)
    assert node0.waitForLibToAdvance(), "node0 did not advance LIB"

    Print("Shutdown node1")
    node1.kill(signal.SIGTERM)
    assert not node1.verifyAlive(), "node1 did not shutdown"

    paused=False
    for i in range(0, 15):
        time.sleep(1)
        paused=node0.processUrllibRequest("producer", "paused", returnType=ReturnType.raw) == b'true'
        if paused:
            Print(f'paused after {i} seconds after node1 was shutdown')
            break
    assert paused, "node0 still producing after node1 was shutdown"

    # A block node0 started before it paused may still complete; take the head once it has.
    time.sleep(1)

    Print("Verify node0's next block is a single block, made once its head is too old to vote on")
    paused_head, paused_time=head_of(node0)
    head, head_time=paused_head, paused_time
    deadline=time.time() + recent_block_max_age_s + 15
    while head == paused_head and time.time() < deadline:
        time.sleep(0.5)
        head, head_time=head_of(node0)
    check_successor(head, head_time, paused_head, paused_time)

    Print("Verify node0 makes no further block while that block is young enough to vote on")
    recovery_head, recovery_time=head, head_time
    time.sleep(recent_block_max_age_s - 10)
    head, head_time=head_of(node0)
    if head != recovery_head:
        check_successor(head, head_time, recovery_head, recovery_time)

    Print("Relaunch node1")
    node1.relaunch()

    Print("Verify LIB advances again without an explicit resume")
    assert node0.waitForLibToAdvance(timeout=2 * recent_block_max_age_s + 30), "node0 did not advance LIB after node1 restarted"
    assert node0.findInLog("Producing block despite no recent votes"), "node0 did not produce on its old head"
    assert node0.processUrllibRequest("producer", "paused", returnType=ReturnType.raw) == b'false', "node0 still paused after LIB advanced"

    testSuccessful=True
finally:
    TestHelper.shutdown(cluster, walletMgr, testSuccessful=testSuccessful, dumpErrorDetails=dumpErrorDetails)

exitCode = 0 if testSuccessful else 1
exit(exitCode)
