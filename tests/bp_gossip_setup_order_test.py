#!/usr/bin/env python3

import signal
import time

from TestHarness import Cluster, TestHelper, Utils, WalletMgr, createAccountKeys

###############################################################
# bp_gossip_setup_order_test
#
# Two bps joined by one connection learn each other's gossip entries whichever of them sets up its bp gossip last.
#
# Three producer nodes form a line: node 0 dials node 1, which dials node 2. Every connection comes from 127.0.0.1,
# but each node signs an outbound ip address of its own, so that a listener recognizes its dialer only by an entry it
# has learned. The nodes are relaunched with a p2p-bp-gossip-endpoint one at a time:
#  - node 1, then node 0: the dialer is last. It gets the listener's initial gossip message before its own gossip is
#    set up.
#  - node 2: the listener is last.
#
###############################################################

Print = Utils.Print
errorExit = Utils.errorExit

args = TestHelper.parse_args({"-v", "--dump-error-details", "--leave-running", "--keep-logs", "--unshared"})
Utils.Debug = args.v

PRODUCER_NODES = 3
PRODUCERS = ["defproducera", "defproducerb", "defproducerc"]
# Node 0 dials from the address it signs; the addresses nodes 1 and 2 sign match no connection.
OUTBOUND_IPS = ["127.0.0.1", "127.0.0.2", "127.0.0.3"]
# No peer can dial node 0, so its own connection to node 1 is the only one between the two.
UNREACHABLE_ENDPOINT = "ext-ip0:9999"
GOSSIP_TIMEOUT_SECONDS = 60

walletMgr = WalletMgr(True)
cluster = Cluster(unshared=args.unshared, keepRunning=args.leave_running, keepLogs=args.keep_logs)
cluster.setWalletMgr(walletMgr)


def heldProducers(nodeId):
    """Return the producers whose bp gossip entries the node holds."""
    entries = cluster.getNode(nodeId).processUrllibRequest("net", "bp_gossip_peers")["payload"]
    return sorted(entry["producer_name"] for entry in entries)


def enableGossip(nodeId):
    """Relaunch the node with a p2p-bp-gossip-endpoint."""
    node = cluster.getNode(nodeId)
    node.kill(signal.SIGTERM)
    endpoint = UNREACHABLE_ENDPOINT if nodeId == 0 else cluster.getNodeP2pEndpoint(nodeId)
    if not node.relaunch(chainArg=" --enable-stale-production --p2p-bp-gossip-endpoint "
                                  f"{PRODUCERS[nodeId]},{endpoint},{OUTBOUND_IPS[nodeId]}"):
        errorExit(f"Failed to relaunch node {nodeId}")


def assertHeld(nodeIds, producerIds):
    """Wait until each of the nodes holds the entries of exactly these producers."""
    expected = [PRODUCERS[producerId] for producerId in producerIds]
    deadline = time.monotonic() + GOSSIP_TIMEOUT_SECONDS
    while True:
        held = {nodeId: heldProducers(nodeId) for nodeId in nodeIds}
        if all(producers == expected for producers in held.values()):
            return
        assert time.monotonic() < deadline, f"Expected the entries of {expected}, nodes hold {held}"
        time.sleep(1)


testSuccessful = False
try:
    accounts = createAccountKeys(PRODUCER_NODES)
    if accounts is None:
        errorExit("FAILURE - create keys")
    if walletMgr.launch() is False:
        errorExit("Failed to stand up kiod.")

    TestHelper.printSystemInfo("BEGIN")
    specificNodeopArgs = {
        nodeId: f" --signature-provider wire-{nodeId},wire,wire,{account.activePublicKey},KEY:{account.activePrivateKey}"
        for nodeId, account in enumerate(accounts)}
    if not cluster.launch(pnodes=PRODUCER_NODES, totalNodes=PRODUCER_NODES, totalProducers=PRODUCER_NODES, prodCount=1,
                          topo="line", activateIF=True, maximumP2pPerHost=25,
                          extraNodeopArgs=" --plugin sysio::net_api_plugin --connection-cleanup-period 5 "
                                          "--production-pause-vote-timeout-ms 0 ",
                          specificExtraNodeopArgs=specificNodeopArgs):
        errorExit("Failed to stand up cluster.")

    Print("Register every producer's peer key before any node gossips")
    wallet = walletMgr.create("test", list(cluster.defProducerAccounts.values()))
    for producer, account in zip(PRODUCERS, accounts):
        success, trans = cluster.biosNode.pushMessage(
            "sysio", "regpeerkey",
            f'{{"proposer_finalizer_name":"{producer}","key":"{account.activePublicKey}"}}', f"-p {producer}@active")
        assert success, f"regpeerkey failed for {producer}: {trans}"
    for nodeId in range(PRODUCER_NODES):
        cluster.getNode(nodeId).waitForTransFinalization(trans["transaction_id"])

    Print("Listener first: node 1, then node 0, which dials it")
    enableGossip(1)
    assertHeld([1], [1])
    enableGossip(0)
    assertHeld([0, 1], [0, 1])

    Print("Listener last: node 2, which node 1 dials")
    enableGossip(2)
    assertHeld([0, 1, 2], [0, 1, 2])

    testSuccessful = True
finally:
    TestHelper.shutdown(cluster, walletMgr, testSuccessful, args.dump_error_details)

exit(0 if testSuccessful else 1)
