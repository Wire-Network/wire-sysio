#!/usr/bin/env python3

import socket

from TestHarness import Cluster, TestHelper, Utils, WalletMgr

###############################################################
# auto_bp_peering_test
#
# This test sets up  a cluster with 21 producers nodeop, each nodeop is configured with only one producer and only connects to the bios node.
# Moreover, each producer nodeop is also configured with a list of p2p-auto-bp-peer so that each one can automatically establish p2p connections to
# other bps. Test verifies connections are established when producer schedule is active.
# The entries name IP addresses: a node recognizes a bp's inbound connections by their source address, never by the
# address its handshake names. defproducerf advertises an address no peer can dial, so only its own connections reach
# it.
#
###############################################################

Print = Utils.Print
errorExit = Utils.errorExit
cmdError = Utils.cmdError
producerNodes = 21
producerCountInEachNode = 1
totalNodes = producerNodes

# Parse command line arguments
args = TestHelper.parse_args({
    "-v",
    "--activate-if",
    "--dump-error-details",
    "--leave-running",
    "--keep-logs",
    "--unshared"
})

Utils.Debug = args.v
activateIF=args.activate_if
dumpErrorDetails = args.dump_error_details
keepLogs = args.keep_logs

# Setup cluster and its wallet manager
walletMgr = WalletMgr(True)
cluster = Cluster(unshared=args.unshared, keepRunning=args.leave_running, keepLogs=args.keep_logs)
cluster.setWalletMgr(walletMgr)

def getHostName(nodeId):
    if producer_name == 'defproducerf':
        hostname = 'ext-ip0:9999'
    else:
        hostname = cluster.getNodeP2pEndpoint(nodeId)
    return hostname

peer_names = {}

auto_bp_peer_args = ""
for nodeId in range(0, producerNodes):
    producer_name = "defproducer" + chr(ord('a') + nodeId)
    hostname = getHostName(nodeId)
    peer_names[hostname] = producer_name
    bp_endpoint = hostname if producer_name == 'defproducerf' else f"127.0.0.1:{cluster.getNodeP2pPort(nodeId)}"
    peer_names[bp_endpoint] = producer_name
    auto_bp_peer_args += (" --p2p-auto-bp-peer " + producer_name + "," + bp_endpoint)


peer_names[cluster.getBiosP2pEndpoint()] = "bios"

testSuccessful = False
try:
    specificNodeopArgs = {}
    for nodeId in range(0, producerNodes):
        specificNodeopArgs[nodeId] = auto_bp_peer_args

    specificNodeopArgs[5] = specificNodeopArgs[5] + ' --p2p-server-address ext-ip0:9999'

    TestHelper.printSystemInfo("BEGIN")
    cluster.launch(
        prodCount=producerCountInEachNode,
        totalNodes=totalNodes,
        pnodes=producerNodes,
        totalProducers=producerNodes,
        activateIF=activateIF,
        topo="./tests/auto_bp_peering_test_shape.json",
        extraNodeopArgs=" --plugin sysio::net_api_plugin ",
        specificExtraNodeopArgs=specificNodeopArgs,
    )

    # wait until produceru is seen by every node
    for nodeId in range(0, producerNodes):
        Utils.Print("Wait for node ", nodeId)
        cluster.nodes[nodeId].waitForProducer("defproduceru", exitOnError=True, timeout=300)

    # Verify LIB is advancing
    assert cluster.nodes[0].waitForLibToAdvance(), "LIB did not advance on node0"

    # retrieve the producer stable producer schedule
    scheduled_producers = []
    schedule = cluster.nodes[0].processUrllibRequest("chain", "get_producer_schedule")
    for prod in schedule["payload"]["active"]["producers"]:
        scheduled_producers.append(prod["producer_name"])
    scheduled_producers.sort()

    def verifyConnections():
        for nodeId in range(0, producerNodes):
            # retrieve the connections in each node and check if each connects to the other bps in the schedule
            connections = cluster.nodes[nodeId].processUrllibRequest("net", "connections")
            if Utils.Debug: Utils.Print(f"Node {nodeId} connections {connections}")
            peers = []
            for conn in connections["payload"]:
                if conn["is_socket_open"] is False:
                    continue
                peer_addr = conn["peer"]
                if len(peer_addr) == 0:
                    if len(conn["last_handshake"]["p2p_address"]) == 0:
                        continue
                    peer_addr = conn["last_handshake"]["p2p_address"].split()[0]
                if peer_names[peer_addr] != "bios" and peer_addr != getHostName(nodeId):
                    if conn["is_bp_peer"]:
                        peers.append(peer_names[peer_addr])

            if not peers:
                Utils.Print(f"ERROR: found no connected peers for node {nodeId}")
                return False
            name = "defproducer" + chr(ord('a') + nodeId)
            peers.append(name) # add ourselves so matches schedule_producers
            peers = list(set(peers))
            peers.sort()
            if peers != scheduled_producers:
                Utils.Print(f"ERROR: expect {name} has connections to {scheduled_producers}, got connections to {peers}")
                return False
        return True

    # Use retry loop since auto-bp-peer connections may still be establishing
    assert Utils.waitForBool(verifyConnections, timeout=60), \
        "Timed out waiting for all auto-bp-peer connections to be established"
    testSuccessful = True

finally:
    TestHelper.shutdown(
        cluster,
        walletMgr,
        testSuccessful,
        dumpErrorDetails
    )

exitCode = 0 if testSuccessful else 1
exit(exitCode)
