#!/usr/bin/env python3

import math
import time
import random
import re

from TestHarness import Account, Cluster, ReturnType, TestHelper, Utils, WalletMgr

###############################################################
# subjective-billing-test
#
# tests to verify subjective billing behavior
#
# Nodes 0 and 1 produce. Node 2 exempts account1 and has a small subjective budget, node 3 decays in one
# minute, node 4 does not keep the charge for sysio.*-paid actions, and node 5 has a small NET allowance.
#
###############################################################

# Node 2's subjective budget: small enough that a few transfers by an account without CPU exhaust it.
SUBJECTIVE_CPU_ALLOWED_US = 2000
# Node 5's NET allowance for sysio.*-paid bytes: less than a few transfers.
SUBJECTIVE_NET_ALLOWED_BYTES = 512
# Bound on the transfers pushed to exhaust node 2's budget and land in blocks of both producers.
MAX_STICKY_TRANSFERS = 60
# Node 2's charges decay linearly to zero over this window, the default.
SUBJECTIVE_DECAY_WINDOW_SEC = 24 * 60 * 60
# A 24 h decay window loses well under 1% of a charge over the minutes this test runs.
DECAY_TOLERANCE = 0.99
# Lets node 3's one-minute decay window pass.
FAST_DECAY_WAIT_SEC = 72
# A node reloads the accounts chain state exempts every 120 irreversible blocks, which is one minute.
EXEMPT_RELOAD_TIMEOUT_SEC = 120
# Bounds the time from charging account3 to the exempt-list check: both waits, and a minute for the calls around them.
CHARGE_TO_EXEMPT_CHECK_SEC = FAST_DECAY_WAIT_SEC + EXEMPT_RELOAD_TIMEOUT_SEC + 60
# account3 is charged past node 2's budget by more than a bill of that size decays before the exempt-list check.
SUBJECTIVE_CPU_MARGIN_US = math.ceil(SUBJECTIVE_CPU_ALLOWED_US * CHARGE_TO_EXEMPT_CHECK_SEC
                                     / SUBJECTIVE_DECAY_WINDOW_SEC)

Print=Utils.Print
errorExit=Utils.errorExit

args=TestHelper.parse_args({"-p","-n","-d","-s","--nodes-file","--seed"
                            ,"--dump-error-details","-v","--leave-running"
                            ,"--keep-logs","--unshared"})

pnodes=args.p
topo=args.s
delay=args.d
total_nodes = pnodes if args.n < pnodes else args.n
debug=args.v
nodesFile=args.nodes_file
dontLaunch=nodesFile is not None
seed=args.seed
dumpErrorDetails=args.dump_error_details

Utils.Debug=debug
testSuccessful=False

random.seed(seed) # Use a fixed seed for repeatability.
cluster=Cluster(unshared=args.unshared, keepRunning=True if nodesFile is not None else args.leave_running, keepLogs=args.keep_logs)

walletMgr=WalletMgr(True, keepRunning=args.leave_running, keepLogs=args.keep_logs)
SYSIO_ACCT_PRIVATE_DEFAULT_KEY = "5KQwrPbwdL6PhXujxW37FSSQZ1JiwsST4cqQzDeyXtP79zkvFD3"
SYSIO_ACCT_PUBLIC_DEFAULT_KEY = "SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV"

try:
    if dontLaunch: # run test against remote cluster
        jsonStr=None
        with open(nodesFile, "r") as f:
            jsonStr=f.read()
        if not cluster.initializeNodesFromJson(jsonStr):
            errorExit("Failed to initilize nodes from Json string.")
        total_nodes=len(cluster.getNodes())

        print("Stand up walletd")
        if walletMgr.launch() is False:
            errorExit("Failed to stand up kiod.")
    else:
        cluster.setWalletMgr(walletMgr)

    Print ("producing nodes: %s, non-producing nodes: %d, topology: %s, delay between nodes launch(seconds): %d" % (pnodes, total_nodes-pnodes, topo, delay))

    specificArgs = {"2": f"--disable-subjective-account-billing=account1 --subjective-account-cpu-allowed-us={SUBJECTIVE_CPU_ALLOWED_US}",
                    "3": "--subjective-account-decay-time-minutes=1",
                    "4": "--disable-subjective-sysio-authorizer-billing=true",
                    "5": f"--subjective-account-net-allowed-bytes={SUBJECTIVE_NET_ALLOWED_BYTES}" }

    Print("Stand up cluster")
    # Deliberately does NOT pass --disable-subjective-api-billing: subjective billing is on by
    # default, so leaving it unset exercises the shipped configuration. If the default is ever
    # flipped back, this test fails rather than silently covering nothing.
    if cluster.launch(pnodes=pnodes, totalNodes=total_nodes, topo=topo, delay=delay, activateIF=True,
                      extraNodeopArgs=" --http-max-response-time-ms 990000 ",
                      specificExtraNodeopArgs=specificArgs ) is False:
       errorExit("Failed to stand up sys cluster.")

    Print ("Wait for Cluster stabilization")
    # wait for cluster to start producing blocks
    if not cluster.waitOnClusterBlockNumSync(3):
       errorExit("Cluster never stabilized")

    Print("Creating account1")
    account1 = Account('account1')
    account1.ownerPublicKey = SYSIO_ACCT_PUBLIC_DEFAULT_KEY
    account1.activePublicKey = SYSIO_ACCT_PUBLIC_DEFAULT_KEY
    cluster.createAccountAndVerify(account1, cluster.sysioAccount, stakedDeposit=1000)

    Print("Creating account2")
    account2 = Account('account2')
    account2.ownerPublicKey = SYSIO_ACCT_PUBLIC_DEFAULT_KEY
    account2.activePublicKey = SYSIO_ACCT_PUBLIC_DEFAULT_KEY
    cluster.createAccountAndVerify(account2, cluster.sysioAccount, stakedDeposit=1000, stakeCPU=1)

    Print("Validating accounts after bootstrap")
    cluster.validateAccounts([account1, account2], testSysAccounts=False)

    node = cluster.getNode()

    # api node configured with whitelist
    wlnode = cluster.nodes[2]

    # api node configured with decay of 1 min
    fdnode = cluster.nodes[3]

    preBalances = node.getSysBalances([account1, account2])
    Print("Starting balances:")
    Print(preBalances)

    #   Send through some failing transactions on 1 min decay node
    for x in range(5):
        memo = 'tx-{}'.format(x)
        txn = {
            "actions": [{"account": "sysio.token","name": "transfer",
                         "authorization": [{"actor": "account1","permission": "sysio.payer"},{"actor": "account1","permission": "active"}],
                         "data": {"from": "account1","to": "account2","quantity": "100000.0001 SYS","memo": memo},
                         "compression": "none"}]
        }

        results = fdnode.pushTransaction(txn)
        assert(not results[0])

    # Get subjective billing.  We'll check on this later.
    decaySubjectiveBilling = fdnode.getAccountSubjectiveInfo("account1")
    Print('Subjective billing used from fast decay node {}'.format(decaySubjectiveBilling["used"]))


    #   Send through some failing transactions on a non-whitelisted account
    Print('Verifying non-whitelisted account...')
    subjectiveBilling = wlnode.getAccountSubjectiveInfo("account2")
    Print('Initial Subjective billing used: {}'.format(subjectiveBilling["used"]))

    for x in range(5):
        memo = 'tx-{}'.format(x)
        txn = {
            "actions": [{"account": "sysio.token","name": "transfer",
                         "authorization": [{"actor": "account2","permission": "sysio.payer"},{"actor": "account2","permission": "active"}],
                         "data": {"from": "account2","to": "account1","quantity": "100000.0001 SYS","memo": memo},
                         "compression": "none"}]
        }

        results = wlnode.pushTransaction(txn)
        assert(not results[0])

    # Verify that subjective billing was charged
    subjectiveBilling = wlnode.getAccountSubjectiveInfo("account2")
    Print(subjectiveBilling)
    Print(subjectiveBilling["used"])
    assert(subjectiveBilling["used"] > 0)

    #   Send through some failing transactions on a whitelisted account
    Print("Verifying whitelisted account...")
    subjectiveBilling = wlnode.getAccountSubjectiveInfo("account1")
    Print('Initial Subjective billing used: {}'.format(subjectiveBilling["used"]))
    for x in range(5):
        memo = 'tx-{}'.format(x)
        txn = {
            "actions": [{"account": "sysio.token","name": "transfer",
                         "authorization": [{"actor": "account1","permission": "sysio.payer"},{"actor": "account1","permission": "active"}],
                         "data": {"from": "account1","to": "account2","quantity": "100000.0001 SYS","memo": memo},
                         "compression": "none"}]
        }

        results = wlnode.pushTransaction(txn)
        assert(not results[0])

    # Verify that no subjective billing was not charged
    subjectiveBilling = wlnode.getAccountSubjectiveInfo("account1")
    Print(subjectiveBilling["used"])
    assert(subjectiveBilling["used"] == 0)

    def transfer(source, destination, memo, explicitPayer=False):
        """A 0.0001 SYS sysio.token transfer, paid by sysio.token unless explicitPayer makes the source pay."""
        authorization = [{"actor": source, "permission": "active"}]
        if explicitPayer:
            authorization.insert(0, {"actor": source, "permission": "sysio.payer"})
        return {"actions": [{"account": "sysio.token", "name": "transfer", "authorization": authorization,
                             "data": {"from": source, "to": destination, "quantity": "0.0001 SYS", "memo": memo},
                             "compression": "none"}]}

    def pushAndWaitForBlock(pushNode, txn, waitNodes):
        """Push txn through pushNode and wait until every node in waitNodes has it in a block. Returns its trace."""
        results = pushNode.pushTransaction(txn)
        assert results[0], results[1]
        transId = pushNode.getTransId(results[1])
        for waitNode in waitNodes:
            assert waitNode.waitForTransactionInBlock(transId), f"{transId} never reached a block on {waitNode.nodeId}"
        return results[1]

    def subjectiveUsed(node, account):
        return node.getAccountSubjectiveInfo(account)["used"]

    def subjectiveNetUsed(node, account):
        return node.getAccountSubjectiveNetInfo(account)["used"]

    def billableNet(trace):
        """The NET billed to a trace's input actions: only those carry net_usage."""
        return sum(t["net_usage"] for t in trace["processed"]["action_traces"] if t["creator_action_ordinal"] == 0)

    def producerNames(node):
        """The producer names a node produces for, from its command line."""
        return set(re.findall(r'--producer-name ([a-z1-5.]+)', " ".join(node.cmd)))

    producers = [cluster.nodes[0], cluster.nodes[1]]
    keepOffNode = cluster.nodes[4]
    netNode = cluster.nodes[5]

    Print("Verifying an explicit sysio.payer is not charged after its transfer is in a block...")
    pushAndWaitForBlock(producers[0], transfer("account1", "account2", "payer-0", explicitPayer=True), [producers[1]])
    assert subjectiveUsed(producers[1], "account1") == 0

    Print("Verifying disable-subjective-account-billing exempts a sysio.token-paid transfer...")
    pushAndWaitForBlock(producers[0], transfer("account1", "account2", "sticky-0"), [producers[1], wlnode])
    assert subjectiveUsed(producers[1], "account1") > 0
    assert subjectiveUsed(wlnode, "account1") == 0

    Print("Creating account3 with no CPU of its own")
    account3 = Account('account3')
    account3.ownerPublicKey = SYSIO_ACCT_PUBLIC_DEFAULT_KEY
    account3.activePublicKey = SYSIO_ACCT_PUBLIC_DEFAULT_KEY
    cluster.createAccountAndVerify(account3, cluster.sysioAccount, stakedDeposit=10000, stakeCPU=0)
    # No NET of its own either, so node 5's allowance is all account3 gets for sysio.*-paid bytes.
    results = producers[0].pushMessage("sysio", "setacctnet", '{"account":"account3","net_weight":0}',
                                       "-p sysio@active")
    assert results[0], results[1]
    assert netNode.waitForTransactionInBlock(producers[0].getTransId(results[1]))
    assert netNode.getSysioAccount("account3")["net_weight"] == 0

    # Transfers pushed only to node 3 are charged on every node from the blocks that include them, in the
    # producers' own blocks and in each other's, until node 2 has seen account3 use more than its budget and margin.
    Print("Verifying sysio.token-paid transfers stay charged to their authorizer on every node...")
    allNodes = cluster.getNodes()
    totalCpu = 0
    totalNet = 0
    includingNodes = set()
    for x in range(MAX_STICKY_TRANSFERS):
        if (subjectiveUsed(wlnode, "account3") > SUBJECTIVE_CPU_ALLOWED_US + SUBJECTIVE_CPU_MARGIN_US
                and len(includingNodes) == len(producers)):
            break
        trace = pushAndWaitForBlock(fdnode, transfer("account3", "account1", f"sticky-{x}"), allNodes)
        transId = fdnode.getTransId(trace)
        totalNet += billableNet(trace)
        blockNum = producers[0].getBlockNumByTransId(transId)
        block = producers[0].getBlock(blockNum)
        includingNodes.update(p.nodeId for p in producers if block["producer"] in producerNames(p))
        receipt = next(r for r in block["transactions"] if r["trx"]["id"] == transId)
        totalCpu += sum(receipt["cpu_usage_us"])
    else:
        errorExit(f"account3 did not exceed node 2's budget by {SUBJECTIVE_CPU_MARGIN_US}us in blocks of both "
                  f"producer nodes: {includingNodes}, node 2 charged {subjectiveUsed(wlnode, 'account3')}us")
    Print(f"account3 used {totalCpu}us and {totalNet} bytes in blocks produced by nodes {sorted(includingNodes)}")

    for chargingNode in producers + [wlnode]:
        used = subjectiveUsed(chargingNode, "account3")
        Print(f"node {chargingNode.nodeId} charged account3 {used}us")
        assert totalCpu * DECAY_TOLERANCE <= used <= totalCpu, f"node {chargingNode.nodeId}: {used} vs {totalCpu}"
    assert subjectiveUsed(fdnode, "account3") > 0
    assert subjectiveUsed(keepOffNode, "account3") == 0

    # The bytes come from the same blocks, so every node charges the same NET, whatever its allowance.
    for chargingNode in producers + [wlnode, netNode]:
        usedNet = subjectiveNetUsed(chargingNode, "account3")
        Print(f"node {chargingNode.nodeId} charged account3 {usedNet} bytes")
        assert totalNet * DECAY_TOLERANCE <= usedNet <= totalNet, f"node {chargingNode.nodeId}: {usedNet} vs {totalNet}"
    assert subjectiveNetUsed(fdnode, "account3") > 0
    assert subjectiveNetUsed(keepOffNode, "account3") == 0
    assert netNode.getAccountSubjectiveNetInfo("account3")["max"] == SUBJECTIVE_NET_ALLOWED_BYTES
    assert wlnode.getAccountSubjectiveInfo("account3")["max"] == SUBJECTIVE_CPU_ALLOWED_US

    Print("Verifying an authorizer over budget is rejected, though its transfers are already in blocks...")
    results = wlnode.pushTransaction(transfer("account3", "account1", "over-budget"), silentErrors=True)
    assert not results[0]
    assert "Authorized account account3 exceeded subjective CPU limit" in str(results[1]), results[1]

    Print("Verifying an authorizer over its NET allowance is rejected...")
    assert subjectiveNetUsed(netNode, "account3") > SUBJECTIVE_NET_ALLOWED_BYTES
    results = netNode.pushTransaction(transfer("account3", "account1", "over-net"), silentErrors=True)
    assert not results[0]
    assert "Authorized account account3 exceeded subjective NET limit" in str(results[1]), results[1]

    Print("Verifying get_subjective_bills ranks node 2's bills, most CPU first...")
    ranking = wlnode.getSubjectiveBills()
    Print(ranking)
    assert ranking["disabled"] is False, ranking
    assert int(ranking["cpu_allowed_us"]) == SUBJECTIVE_CPU_ALLOWED_US, ranking
    assert int(netNode.getSubjectiveBills()["net_allowed_bytes"]) == SUBJECTIVE_NET_ALLOWED_BYTES
    # Node 2 bills only a few accounts, all within the default limit.
    assert int(ranking["total"]) == len(ranking["bills"]), ranking
    billed = {b["account"]: b for b in ranking["bills"]}
    assert len(billed) == len(ranking["bills"]), ranking
    assert "account1" not in billed, ranking # node 2 exempts account1
    cpus = [int(b["cpu_us"]) for b in ranking["bills"]]
    assert cpus == sorted(cpus, reverse=True), ranking
    # Each bill is what get_account reports for the account, give or take the decay between the two calls.
    for account in ("account2", "account3"):
        assert account in billed, ranking
        cpu, used = int(billed[account]["cpu_us"]), subjectiveUsed(wlnode, account)
        assert DECAY_TOLERANCE * cpu <= used <= cpu / DECAY_TOLERANCE, f"{account}: {cpu} vs {used}"
    net, usedNet = int(billed["account3"]["net_bytes"]), subjectiveNetUsed(wlnode, "account3")
    assert DECAY_TOLERANCE * net <= usedNet <= net / DECAY_TOLERANCE, f"account3: {net} vs {usedNet}"
    # A limit keeps the largest bills: the one bill of limit 1 is one the full ranking had in first place.
    top = wlnode.getSubjectiveBills(limit=1)
    assert int(top["total"]) == int(ranking["total"]), top
    assert len(top["bills"]) == 1, top
    assert int(billed[top["bills"][0]["account"]]["cpu_us"]) == cpus[0], f"{top} vs {ranking}"


    time.sleep(FAST_DECAY_WAIT_SEC)

    # Verify subjective decay
    acct1 = fdnode.getAccountSubjectiveInfo("account1")
    originalUsed = decaySubjectiveBilling["used"]
    finalUsed = acct1["used"]

    Print('Original Fast decay node subjective billing: {}'.format(decaySubjectiveBilling["used"]))
    Print('End decay node subjective billing: {}'.format(acct1["used"]))
    assert(finalUsed == 0)

    # The kept charge decays like any other: gone on the 1 minute node, still held on the 24 h nodes.
    assert subjectiveUsed(fdnode, "account3") == 0
    assert subjectiveUsed(producers[0], "account3") > 0
    assert subjectiveNetUsed(fdnode, "account3") == 0
    assert subjectiveNetUsed(producers[0], "account3") > 0

    Print("Verifying an account on the sysio.system exempt list is accepted over budget once nodes reload the list...")
    results = wlnode.pushTransaction(transfer("account3", "account1", "still-over-budget"), silentErrors=True)
    assert not results[0], results[1]
    trans = producers[0].pushMessage("sysio", "addsubjex", '{"account":"account3"}', "--permission sysio@active")
    assert trans[0], trans[1]
    # Node 2 reports no bill for an account it exempts; the margin keeps account3 over budget through this check.
    assert Utils.waitForBool(lambda: subjectiveUsed(wlnode, "account3") == 0, timeout=EXEMPT_RELOAD_TIMEOUT_SEC), \
        "node 2 never reloaded the exempt list"
    results = wlnode.pushTransaction(transfer("account3", "account1", "exempt"), silentErrors=True)
    assert results[0], results[1]
    assert subjectiveUsed(wlnode, "account3") == 0
    exemptRanking = wlnode.getSubjectiveBills()
    assert "account3" not in [b["account"] for b in exemptRanking["bills"]], exemptRanking

    testSuccessful = True
finally:
    TestHelper.shutdown(cluster, walletMgr, testSuccessful, dumpErrorDetails)

errorCode = 0 if testSuccessful else 1
exit(errorCode)
