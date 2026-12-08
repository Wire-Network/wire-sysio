#!/usr/bin/env python3

"""clio_chain_commands_test.py -- integration test for the clio commands that read the system contracts, the account
query index and the trace API, or send claims and sponsored account creation.

Node 0 produces with sysio.system loaded. Node 1, the API node the commands run against, has enable-account-queries
on, the trace API, and transaction retry (which producing nodes refuse); node 0 has no account queries. The test
checks:
  - `system listproducers`: registered producers in rank order, as text, as JSON, one page at a time with the
    printed continuation split as a shell would, and a parked producer shown inactive.
  - `system claimpay` / `system claimnodedis`: the action each builds, and that the contract runs it.
  - `system newuser`: carl, a tier-1 node owner, creates carl.<generated>; the name is printed, as provisional for a
    speculative trace; a nonce is single use.
  - `get accounts`: lookups by public key, by account and by account@permission, and the hint on a node without
    account queries.
  - `get actions` / `get token_transfers`: a transfer found in the trace API, with and without notifications, the
    most recent window paged to the latest block when no start block is given, and each command's own bounds when
    both run in one invocation.
  - `get schedule` as JSON and text, `get block --header-state` and `get activated_protocol_features`.
"""

import json
import re
import shlex
import subprocess

from TestHarness import Cluster, TestHelper, Utils, WalletMgr, createAccountKeys
from TestHarness.core_symbol import CORE_SYMBOL

Print = Utils.Print

NODE_OWNER = "carl"
SPONSORED_PREFIX = NODE_OWNER + "."
DELEGATED_PERMISSION = "clioperm"
TRANSFER_MEMO = "clio trace query"
# The API node's trace-max-block-range: below clio's default trace window of 1000 blocks.
TRACE_MAX_BLOCK_RANGE = 30
# The window clio scans when no --block-num-start is given.
CLIO_TRACE_WINDOW = 1000
NEW_ACCOUNT_LINE = re.compile(r"^new account: (\S+)$", re.MULTILINE)
PROVISIONAL_ACCOUNT_LINE = re.compile(r"^provisional account name: (\S+) ", re.MULTILINE)


# ---------------------------------------------------------------------------
#  helpers
# ---------------------------------------------------------------------------

def run_clio(node, args):
    """Run clio against `node` with `args`; return the CompletedProcess with text stdout and stderr."""
    cmd = [Utils.SysClientPath, *shlex.split(node.sysClientArgs()), *args]
    if Utils.Debug:
        Print("cmd: %s" % " ".join(cmd))
    return subprocess.run(cmd, capture_output=True, text=True)


def clio_ok(node, args):
    """Run clio, assert it succeeded, return its stdout."""
    res = run_clio(node, args)
    assert res.returncode == 0, "clio %s failed (%d)\nstdout: %s\nstderr: %s" % (args, res.returncode, res.stdout, res.stderr)
    return res.stdout


def clio_json(node, args):
    """Run clio, assert it succeeded, return its stdout parsed as JSON."""
    return json.loads(clio_ok(node, args))


def clio_fails_with(node, args, message):
    """Run clio, assert it failed and that `message` appears in its output."""
    res = run_clio(node, args)
    assert res.returncode != 0, "clio %s should have failed\nstdout: %s" % (args, res.stdout)
    assert message in res.stdout + res.stderr, "clio %s did not report %r\nstdout: %s\nstderr: %s" % (
        args, message, res.stdout, res.stderr)


def json_documents(text):
    """The JSON documents printed one after another in `text`."""
    decoder = json.JSONDecoder()
    documents = []
    position = 0
    text = text.strip()
    while position < len(text):
        document, position = decoder.raw_decode(text, position)
        documents.append(document)
        while position < len(text) and text[position].isspace():
            position += 1
    return documents


def unsent_action(node, args):
    """The single action of the transaction clio builds for `args` without signing or sending it."""
    trx = clio_json(node, [*args, "--skip-sign", "--dont-broadcast", "--json", "--unpack-action-data"])
    assert len(trx["actions"]) == 1, trx
    return trx["actions"][0]


def newuser_return_value(result):
    """The account name sysio.roa::newuser returned in a pushed transaction's JSON result."""
    for trace in result["processed"]["action_traces"]:
        if trace["receiver"] == "sysio.roa" and trace["act"]["name"] == "newuser":
            return trace["return_value_data"]
    raise AssertionError("no sysio.roa::newuser trace in %s" % result)


def permission_rows(result):
    """`get accounts` rows as (account_name, permission_name) pairs."""
    return {(row["account_name"], row["permission_name"]) for row in result["accounts"]}


# ---------------------------------------------------------------------------
#  checks
# ---------------------------------------------------------------------------

def check_listproducers(node, producers):
    Print("=== system listproducers ===")
    for producer in producers:
        trans = node.regproducer(producer, "https://%s.example" % producer.name, 0, waitForTransBlock=True, silentErrors=False)
        assert trans is not None, "regproducer %s failed" % producer.name

    listing = clio_json(node, ["system", "listproducers", "--json"])
    rows = listing["rows"]
    assert [row["owner"] for row in rows] == [p.name for p in producers], rows
    assert not listing["more"], listing
    for row, producer in zip(rows, producers):
        assert row["url"] == "https://%s.example" % producer.name, row
        assert row["is_active"] and not row["is_demoted"], row

    lines = clio_ok(node, ["system", "listproducers"]).splitlines()
    assert lines[0].split() == ["Producer", "Status", "Location", "Producer", "key", "Url"], lines[0]
    assert [line.split() for line in lines[1:]] == [
        [row["owner"], "active", str(row["location"]), row["producer_key"], row["url"]] for row in rows], lines

    first_page = clio_ok(node, ["system", "listproducers", "--limit", "1"]).splitlines()
    assert [line.split()[0] for line in first_page[1:-1]] == [producers[0].name], first_page
    # The continuation line is meant to be pasted into a shell: split it as one would.
    continuation = shlex.split(first_page[-1])
    assert continuation[0] == "-L" and continuation[2:] == ["for", "more"], first_page[-1]
    second_page = clio_ok(node, ["system", "listproducers", "--limit", "1", "--lower", continuation[1]]).splitlines()
    assert [line.split()[0] for line in second_page[1:]] == [producers[1].name], second_page

    parked = producers[1]
    assert node.unregprod(parked, waitForTransBlock=True, silentErrors=False) is not None, "unregprod failed"
    statuses = {line.split()[0]: line.split()[1] for line in clio_ok(node, ["system", "listproducers"]).splitlines()[1:]}
    assert statuses == {producers[0].name: "active", parked.name: "inactive"}, statuses


def check_claims(node):
    Print("=== system claimpay / claimnodedis ===")
    for action, error in (("claimpay", "no epoch pay to claim"), ("claimnodedis", "emission state not initialized")):
        act = unsent_action(node, ["system", action, NODE_OWNER])
        assert act["account"] == "sysio" and act["name"] == action, act
        assert act["authorization"] == [{"actor": NODE_OWNER, "permission": "active"}], act
        assert act["data"] == {"account_name": NODE_OWNER}, act
        # carl has no epoch pay, and the harness never starts node owner distribution: the contract's own checks.
        clio_fails_with(node, ["system", action, NODE_OWNER], error)


def check_newuser(node, key_account):
    Print("=== system newuser ===")
    public_key = key_account.ownerPublicKey

    act = unsent_action(node, ["system", "newuser", NODE_OWNER, public_key, "--nonce", "cliononce1"])
    assert act["account"] == "sysio.roa" and act["name"] == "newuser", act
    assert act["data"]["creator"] == NODE_OWNER and act["data"]["nonce"] == "cliononce1", act
    random_nonces = {unsent_action(node, ["system", "newuser", NODE_OWNER, public_key])["data"]["nonce"]
                     for _ in range(2)}
    assert len(random_nonces) == 2, random_nonces

    # In a block before the account is read: the API node does not produce, so speculative state is not its head.
    in_block = ["--retry-num-blocks", "1"]
    created = newuser_return_value(clio_json(node, ["system", "newuser", NODE_OWNER, public_key, "--json", *in_block]))
    assert created.startswith(SPONSORED_PREFIX), created
    account = clio_json(node, ["get", "account", created, "--json"])
    assert {perm["perm_name"] for perm in account["permissions"]} == {"owner", "active"}, account

    # A plain send returns a speculative trace: the name is provisional until a block includes the transaction.
    provisional = clio_ok(node, ["system", "newuser", NODE_OWNER, public_key])
    assert PROVISIONAL_ACCOUNT_LINE.search(provisional) and not NEW_ACCOUNT_LINE.search(provisional), provisional

    printed = NEW_ACCOUNT_LINE.search(
        clio_ok(node, ["system", "newuser", NODE_OWNER, public_key, "--nonce", "cliononce2", *in_block]))
    assert printed is not None and printed.group(1).startswith(SPONSORED_PREFIX), printed
    # A different expiration keeps the retry from being the same transaction, which the node would reject as a
    # duplicate before the contract saw the nonce.
    clio_fails_with(node, ["system", "newuser", NODE_OWNER, public_key, "--nonce", "cliononce2", "--expiration", "60"],
                    "Sponsor entry for this nonce already exists")
    return created


def check_get_accounts(node, node_without_queries, sponsored, key_account):
    Print("=== get accounts ===")
    authority = {"threshold": 1, "keys": [],
                 "accounts": [{"permission": {"actor": NODE_OWNER, "permission": "active"}, "weight": 1}]}
    clio_ok(node, ["set", "account", "permission", "sysio", DELEGATED_PERMISSION, json.dumps(authority), "active",
                   "--permission", "sysio@active", "--retry-num-blocks", "1"])

    def lookup(*authorizers):
        return permission_rows(clio_json(node, ["get", "accounts", *authorizers]))

    def lookup_including(expected, *authorizers):
        """`get accounts` rows once they include `expected`: the index takes a change when its block commits."""
        def rows_once_indexed():
            rows = lookup(*authorizers)
            return rows if expected <= rows else None
        rows = Utils.waitForObj(rows_once_indexed)
        assert rows is not None, "get accounts %s never returned %s; last: %s" % (authorizers, expected, lookup(*authorizers))
        return rows

    by_key = lookup_including({(sponsored, "owner"), (sponsored, "active")}, key_account.ownerPublicKey)
    delegated = ("sysio", DELEGATED_PERMISSION)
    lookup_including({delegated}, NODE_OWNER)
    assert delegated in lookup(NODE_OWNER + "@active")
    assert delegated not in lookup(NODE_OWNER + "@owner")
    both = lookup(key_account.ownerPublicKey, NODE_OWNER)
    assert by_key | {delegated} <= both, both

    clio_fails_with(node_without_queries, ["get", "accounts", NODE_OWNER], "enable-account-queries = true")


def check_trace_queries(node, cluster):
    Print("=== get actions / get token_transfers ===")
    trans = node.transferFunds(cluster.sysioAccount, cluster.carlAccount, "1.0000 %s" % CORE_SYMBOL, TRANSFER_MEMO,
                               waitForTransBlock=True)
    trx_id = trans["transaction_id"]
    block_num = trans["processed"]["block_num"]
    window = ["--block-num-start", str(block_num), "--block-num-end", str(block_num)]

    def scanned(command, *filters):
        result = clio_json(node, ["get", command, *filters, *window])
        return result if result["block_num_end"] == block_num else None

    actions = Utils.waitForObj(lambda: scanned("actions", "--account", "sysio.token", "--action", "transfer"))
    assert actions["block_num_start"] == block_num, actions
    matched = [a for a in actions["actions"] if a["trx_id"] == trx_id]
    assert [(a["receiver"], a["account"], a["name"]) for a in matched] == [("sysio.token", "sysio.token", "transfer")], matched

    canonical_only = scanned("actions", "--receiver", NODE_OWNER)
    assert not [a for a in canonical_only["actions"] if a["trx_id"] == trx_id], canonical_only
    notified = scanned("actions", "--receiver", NODE_OWNER, "--include-notifications")
    assert [(a["receiver"], a["account"]) for a in notified["actions"] if a["trx_id"] == trx_id] == \
        [(NODE_OWNER, "sysio.token")], notified

    transfers = scanned("token_transfers")["transfers"]
    assert [t["trx_id"] for t in transfers].count(trx_id) == 1, transfers
    assert not [t for t in scanned("token_transfers", "--contract", "sysio.roa")["transfers"] if t["trx_id"] == trx_id]

    # Without --block-num-start clio scans the most recent CLIO_TRACE_WINDOW blocks. The API node's
    # trace-max-block-range is far smaller, so each of these scans takes many pages.
    ending_at_transfer = clio_json(node, ["get", "actions", "--account", "sysio.token", "--action", "transfer",
                                          "--block-num-end", str(block_num)])
    assert (ending_at_transfer["block_num_start"], ending_at_transfer["block_num_end"]) == \
        (max(0, block_num - CLIO_TRACE_WINDOW + 1), block_num), ending_at_transfer
    assert block_num + 1 - ending_at_transfer["block_num_start"] > TRACE_MAX_BLOCK_RANGE, ending_at_transfer
    assert [a["trx_id"] for a in ending_at_transfer["actions"]].count(trx_id) == 1, ending_at_transfer

    recorded_head = node.getHeadBlockNum()
    latest = clio_json(node, ["get", "token_transfers"])
    assert latest["block_num_end"] >= recorded_head, (recorded_head, latest)
    assert latest["block_num_start"] <= block_num, latest
    assert latest["block_num_end"] - latest["block_num_start"] + 1 <= CLIO_TRACE_WINDOW, latest
    assert [t["trx_id"] for t in latest["transfers"]].count(trx_id) == 1, latest

    # Both trace commands in one invocation keep their own block bounds.
    both = json_documents(clio_ok(node, [
        "get", "actions", "--block-num-start", str(block_num), "--block-num-end", str(block_num),
        "token_transfers", "--block-num-start", str(block_num - 1), "--block-num-end", str(block_num - 1)]))
    assert [(d["block_num_start"], d["block_num_end"]) for d in both] == \
        [(block_num, block_num), (block_num - 1, block_num - 1)], both


def check_get_schedule(node, producers):
    Print("=== get schedule ===")
    schedule = clio_json(node, ["get", "schedule", "--json"])
    active = [p["producer_name"] for p in schedule["active"]["producers"]]
    assert active and set(active) <= {p.name for p in producers}, schedule
    text = clio_ok(node, ["get", "schedule"])
    assert text.startswith("active schedule version %s" % schedule["active"]["version"]), text
    assert all(name in text for name in active), text


def check_block_header_state(node):
    Print("=== get block --header-state ===")
    head = node.getHeadBlockNum()
    block = clio_json(node, ["get", "block", str(head)])
    by_num = clio_json(node, ["get", "block", str(head), "--header-state"])
    assert by_num["block_num"] == head and by_num["id"] == block["id"], by_num
    assert by_num["header"]["producer"] == block["producer"], by_num
    by_id = clio_json(node, ["get", "block", block["id"], "--header-state"])
    assert by_id == by_num, (by_id, by_num)
    early = clio_json(node, ["get", "block", "2", "--header-state"])
    assert early["block_num"] == 2, early


def check_activated_protocol_features(node):
    Print("=== get activated_protocol_features ===")
    features = clio_json(node, ["get", "activated_protocol_features"])["activated_protocol_features"]
    assert len(features) > 1, features
    ordinals = [f["activation_ordinal"] for f in features]
    assert ordinals == sorted(ordinals), ordinals

    reverse = clio_json(node, ["get", "activated_protocol_features", "--reverse"])["activated_protocol_features"]
    assert reverse == list(reversed(features))

    second = ordinals[1]
    bounded = clio_json(node, ["get", "activated_protocol_features", "--lower", str(second), "--upper", str(second)])
    assert [f["activation_ordinal"] for f in bounded["activated_protocol_features"]] == [second], bounded

    block_num = features[-1]["activation_block_num"]
    by_block = clio_json(node, ["get", "activated_protocol_features", "--search-by-block-num",
                                "--lower", str(block_num), "--upper", str(block_num)])["activated_protocol_features"]
    assert by_block == [f for f in features if f["activation_block_num"] == block_num], by_block


# ---------------------------------------------------------------------------
#  test
# ---------------------------------------------------------------------------

args = TestHelper.parse_args({"-v", "--dump-error-details", "--leave-running", "--keep-logs", "--unshared"})
Utils.Debug = args.v

cluster = Cluster(unshared=args.unshared, keepRunning=args.leave_running, keepLogs=args.keep_logs)
walletMgr = WalletMgr(True)
cluster.setWalletMgr(walletMgr)

testSuccessful = False
try:
    TestHelper.printSystemInfo("BEGIN")
    assert cluster.launch(pnodes=1, totalNodes=2, prodCount=2, activateIF=True,
                          specificExtraNodeopArgs={1: "--enable-account-queries true --trace-max-block-range %d"
                                                      % TRACE_MAX_BLOCK_RANGE}), "Failed to launch cluster"

    node = cluster.getNode(1)
    producers = [cluster.defproduceraAccount, cluster.defproducerbAccount]
    key_account = createAccountKeys(1)[0]
    walletMgr.create("clio_chain_commands", [cluster.sysioAccount, *producers, key_account])

    check_listproducers(node, producers)
    check_claims(node)
    sponsored = check_newuser(node, key_account)
    check_get_accounts(node, cluster.getNode(0), sponsored, key_account)
    check_trace_queries(node, cluster)
    check_get_schedule(node, producers)
    check_block_header_state(node)
    check_activated_protocol_features(node)

    testSuccessful = True
finally:
    TestHelper.shutdown(cluster, walletMgr, testSuccessful, args.dump_error_details)

exitCode = 0 if testSuccessful else 1
exit(exitCode)
