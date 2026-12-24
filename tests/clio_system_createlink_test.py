#!/usr/bin/env python3

"""Test for ``clio system createlink``, which links an Ethereum or Solana key to an account: it signs the
sysio.authex::createlink ownership proof with that key the way the key's wallet would, then sends createlink.

On a one-node chain bootstrapped with an initialized sysio.chains proof domain:

  * The proof clio puts in the action (built with ``-s -d -u`` and a fixed ``--nonce``, so nothing is sent) matches
    the signatures for a reference message constructed with the live WIRE chain ID. For Solana, Python computes
    the printable-mapped SHA-256 payload and the wallet message command signs its "WIRE message" text. For Ethereum,
    the signature recovers the key over the Keccak-256 digest of that message. The offline signing tests and
    OPP host tests cover the fixed external reference vectors.
  * The proof binds the account and the nonce, and the nonce defaults to the head block time.
  * Sent, an ED link (key given as an option) and an EM link (raw hex typed at the prompt) each add the links row.
  * Refused before anything is sent: a K1 key, an invalid account name, and a key that does not parse, reported as
    "Invalid private key" with no part of it printed, also with ``-v``. Refused by the contract: a second link on a
    chain the account already linked, and a nonce older than 10 minutes.

Whether the contract accepts every proof shape is covered by contracts/tests/sysio.authex_tests.cpp, which signs
through the same host helper (sysio::opp::depot::authex_link) as this command.

Reference inputs:
    account "alice", nonce 1767225600000 (2026-01-01T00:00:00Z)
    ED key: the ed25519 seed 0x01..0x20
    EM key: the secret 0x46 * 32 (the EIP-155 example key)
"""

import datetime
import hashlib
import json
import re
import subprocess
from copy import copy

from TestHarness import Cluster, Node, TestHelper, Utils, WalletMgr, createAccountKeys

Print = Utils.Print
errorExit = Utils.errorExit

ACCOUNT = "alice"
OTHER_ACCOUNT = "bob"
NONCE = 1767225600000

AUTHEX = "sysio.authex"
CHAINS = "sysio.chains"
CREATELINK = "createlink"
LINKS_TABLE = "links"
CHAIN_KIND_EVM = "CHAIN_KIND_EVM"
CHAIN_KIND_SVM = "CHAIN_KIND_SVM"

ED_PRIVATE = "PVT_ED_2Ana1pUpv2ZbMVkwF5FXapYeBEjdxDatLn7nvJkhgTSdZd8hbDHTd21as7EAsg7ypityqfsw2pMQKJcVDVcAEsd"
ED_PUBLIC = "PUB_ED_9C6hybhQ6Aycep9jaUnP6uL9ZYvDjUp1aSkFWPUFJtpj"

EM_SECRET = "0x4646464646464646464646464646464646464646464646464646464646464646"
EM_PRIVATE = "PVT_EM_" + EM_SECRET
EM_COMPRESSED_PUBLIC = "PUB_EM_024bc2a31265153f07e70e0bab08724e6b85e217f8cd628ceb62974247bb493382"

K1_PRIVATE = "PVT_K1_Xx4wsMynSZ39WiwEn8wzRL9trcKK33ZzwaZKJmymYx5UTjKvv"

# The reference ED secret with its last character replaced by '0', which base58 cannot hold.
BAD_ED_SECRET = ED_PRIVATE[len("PVT_ED_"):-1] + "0"
INVALID_KEY = "Invalid private key"
SECRET_CHUNK = 12                      # long enough that a match can only be the secret
VERBOSE = "-v"
MS_PER_SECOND = 1000

args = TestHelper.parse_args({"-v", "--dump-error-details", "--leave-running", "--keep-logs", "--unshared"})
Utils.Debug = args.v

cluster = Cluster(unshared=args.unshared, keepRunning=args.leave_running, keepLogs=args.keep_logs)
walletMgr = WalletMgr(True, keepRunning=args.leave_running, keepLogs=args.keep_logs)
testSuccessful = False


def run_clio(node, *cmd, stdin=None):
    """Run clio against ``node`` and its wallet; return the ``subprocess.CompletedProcess``."""
    full = [Utils.SysClientPath, *node.sysClientArgs().split(), *cmd]
    if Utils.Debug:
        Print("cmd: %s" % " ".join(a if not a.startswith("PVT_") else "PVT_(hidden)" for a in full))
    return subprocess.run(full, capture_output=True, text=True, input=stdin)


def initialize_depot_identity(node):
    registry = copy(cluster.sysioAccount)
    registry.name = CHAINS
    trans = node.createAccount(registry, cluster.sysioAccount, stakedDeposit=0)
    assert trans is not None and node.waitForTransactionInBlock(Node.getTransId(trans))
    contract_dir = cluster.contractsPath / CHAINS
    for action, extension in (("setcode", "wasm"), ("setabi", "abi")):
        result = run_clio(node, "system", action, CHAINS, str(contract_dir / f"{CHAINS}.{extension}"), "-j")
        assert_sent(node, result, f"{action} {CHAINS}")

    launch_args = cluster.biosNode.cmd
    genesis = launch_args[launch_args.index("--genesis-json") + 1]
    timestamp = launch_args[launch_args.index("--genesis-timestamp") + 1]
    expected = subprocess.run([Utils.SysioClientPath, "chain-state", "genesis-id", genesis,
                               "--genesis-timestamp", timestamp],
                              capture_output=True, text=True, check=True).stdout.strip()
    assert expected == node.getInfo()["chain_id"], "Connected WIRE chain does not match the fixture genesis"
    result = run_clio(node, "push", "action", CHAINS, "setdepotid", json.dumps({"chain_id": expected}),
                      "-p", f"{CHAINS}@active", "-j")
    assert_sent(node, result, "setdepotid")
    rows = node.getTableRows(CHAINS, CHAINS, "depotid")
    assert [row.get("value", row)["chain_id"] for row in rows] == [expected], rows


def createlink(node, account, private_key, *options, via_prompt=False):
    """Run ``system createlink`` for ``account``; ``via_prompt`` types the key at the prompt."""
    cmd = ["system", CREATELINK, account, *options]
    if via_prompt:
        return run_clio(node, *cmd, stdin=private_key + "\n")
    return run_clio(node, *cmd, "--private-key", private_key)


def proof(node, private_key, account=ACCOUNT, nonce=NONCE):
    """The createlink action clio builds, unsigned and unsent (``-s -d -u -j``). ``nonce=None`` takes the default."""
    options = ["-s", "-d", "-u", "-j"] + ([] if nonce is None else ["--nonce", str(nonce)])
    res = createlink(node, account, private_key, *options)
    assert res.returncode == 0, "createlink -d failed: stderr: %s\nstdout: %s" % (res.stderr, res.stdout)
    actions = json.loads(res.stdout)["actions"]
    assert len(actions) == 1, actions
    action = actions[0]
    assert action["account"] == AUTHEX and action["name"] == CREATELINK, action
    assert action["authorization"] == [{"actor": account, "permission": "active"}], action
    data = action["data"]
    data["nonce"] = int(data["nonce"])   # the ABI serializer prints a uint64 as a string
    return data


def links(node):
    """Every sysio.authex links row, unwrapped from the KV {"value": row} wrapper."""
    rows = node.getTableRows(AUTHEX, AUTHEX, LINKS_TABLE)
    assert rows is not None, "could not read %s %s" % (AUTHEX, LINKS_TABLE)
    return [row["value"] if "value" in row else row for row in rows]


def links_of(node, account):
    """The chain kinds and public keys ``account`` has linked."""
    return sorted((row["chain_kind"], row["pub_key"]) for row in links(node) if row["username"] == account)


def assert_sent(node, res, operation=CREATELINK):
    """Assert the action was accepted and wait until its transaction is in a block."""
    assert res.returncode == 0, f"{operation} failed: stderr: {res.stderr}\nstdout: {res.stdout}"
    trans_id = Node.getTransId(json.loads(res.stdout))
    assert node.waitForTransactionInBlock(trans_id), f"{operation} {trans_id} never reached a block"


def assert_refused(res, reason, by_contract=False):
    """Assert createlink failed with ``reason`` in its output. A refusal by clio itself sends nothing; one by the
    contract comes back as the failed transaction's trace."""
    output = res.stdout + res.stderr
    assert res.returncode != 0, "expected a refusal: %s" % output
    assert reason in output, "expected %r in: %s" % (reason, output)
    assert ("transaction_id" in res.stdout) == by_contract, res.stdout


def head_block_time_ms(node):
    """The node's head block time, in milliseconds since the Unix epoch (the chain prints it in UTC)."""
    head = datetime.datetime.fromisoformat(node.getInfo()["head_block_time"]).replace(tzinfo=datetime.timezone.utc)
    return int(head.timestamp() * MS_PER_SECOND)


def new_ed_key():
    """A fresh Solana key from clio: (private, public)."""
    out = subprocess.run([Utils.SysClientPath, "--no-auto-kiod", "create", "key", "--sol", "--to-console"],
                         capture_output=True, text=True, check=True).stdout
    return re.search(r"Private key: (\S+)", out).group(1), re.search(r"Public key: (\S+)", out).group(1)


def reference_message(node, public_key, chain_kind):
    chain_id = node.getInfo()["chain_id"]
    return f"{public_key}|{ACCOUNT}|{chain_kind}|{NONCE}|{chain_id}|createlink auth v2"


def test_ed_proof_matches_reference(node):
    """The CLI signs the Solana proof for the ID reported by its target node."""
    digest = hashlib.sha256(reference_message(node, ED_PUBLIC, 3).encode()).digest()
    payload = "WIRE message\n" + bytes(byte % 94 + 33 for byte in digest).hex()
    signed = run_clio(node, "sign", "ed_message", "--message", payload, stdin=ED_PRIVATE + "\n")
    assert signed.returncode == 0, signed.stderr
    data = proof(node, ED_PRIVATE)
    assert data == {"chain_kind": CHAIN_KIND_SVM, "account": ACCOUNT, "sig": json.loads(signed.stdout)["sig"],
                    "pub_key": ED_PUBLIC, "nonce": NONCE}, data


def test_em_proof_matches_reference(node):
    """An Ethereum key, as PVT_EM_ or raw hex, signs the reference message, recoverable over its keccak digest."""
    datas = [proof(node, EM_PRIVATE), proof(node, EM_SECRET)]
    assert datas[0] == datas[1], datas
    data = datas[0]
    assert data["chain_kind"] == CHAIN_KIND_EVM and data["nonce"] == NONCE, data
    assert data["sig"].startswith("SIG_EM_"), data

    hashed = run_clio(node, "convert", "keccak256", reference_message(node, EM_COMPRESSED_PUBLIC, 2))
    assert hashed.returncode == 0, hashed.stderr
    res = run_clio(node, "sign", "em_digest_recover", data["sig"], hashed.stdout.strip(), "--purpose", "message")
    assert res.returncode == 0, res.stderr
    assert re.search(r"Public key: (\S+)", res.stdout).group(1) == data["pub_key"], res.stdout


def test_proof_binds_account_and_nonce(node):
    """A different account or nonce gives a different signature, and the nonce defaults to the head block time."""
    base = proof(node, ED_PRIVATE)
    for other in (proof(node, ED_PRIVATE, account=OTHER_ACCOUNT), proof(node, ED_PRIVATE, nonce=NONCE + 1)):
        assert other["sig"] != base["sig"], other

    before_ms = head_block_time_ms(node)
    nonce = proof(node, ED_PRIVATE, nonce=None)["nonce"]
    after_ms = head_block_time_ms(node)
    assert before_ms <= nonce <= after_ms, (before_ms, nonce, after_ms)


def test_links_are_sent(node):
    """An ED link with the key as an option and an EM link with the key at the prompt both land."""
    assert_sent(node, createlink(node, ACCOUNT, ED_PRIVATE, "-j"))
    assert links_of(node, ACCOUNT) == [(CHAIN_KIND_SVM, ED_PUBLIC)], links_of(node, ACCOUNT)

    assert_sent(node, createlink(node, OTHER_ACCOUNT, EM_SECRET, "-j", via_prompt=True))
    kinds = [kind for kind, _ in links_of(node, OTHER_ACCOUNT)]
    assert kinds == [CHAIN_KIND_EVM], links_of(node, OTHER_ACCOUNT)


def test_refusals(node):
    """clio refuses a K1 key and an invalid account before sending; the contract refuses a second link on one chain
    and a stale nonce."""
    assert_refused(createlink(node, ACCOUNT, K1_PRIVATE, "-j"), "createlink links only")
    assert_refused(createlink(node, "Not_A_Name", ED_PRIVATE, "-j"), "Not_A_Name")
    for verbosity in ([], [VERBOSE]):
        res = run_clio(node, *verbosity, "system", CREATELINK, ACCOUNT, "--private-key", "PVT_ED_" + BAD_ED_SECRET,
                       "-j")
        assert_refused(res, INVALID_KEY)
        output = res.stdout + res.stderr
        leaked = [BAD_ED_SECRET[i:i + SECRET_CHUNK] for i in range(len(BAD_ED_SECRET) - SECRET_CHUNK + 1)
                  if BAD_ED_SECRET[i:i + SECRET_CHUNK] in output]
        assert not leaked, "createlink %s printed part of the key: %s" % (verbosity, leaked[0])

    other_ed_private, _ = new_ed_key()
    assert_refused(createlink(node, ACCOUNT, other_ed_private, "-j"), "Account already has a link for this chain",
                   by_contract=True)
    assert_refused(createlink(node, OTHER_ACCOUNT, other_ed_private, "--nonce", str(NONCE), "-j"), "Invalid nonce",
                   by_contract=True)
    assert links_of(node, ACCOUNT) == [(CHAIN_KIND_SVM, ED_PUBLIC)], links_of(node, ACCOUNT)
    assert [kind for kind, _ in links_of(node, OTHER_ACCOUNT)] == [CHAIN_KIND_EVM], links_of(node, OTHER_ACCOUNT)


try:
    TestHelper.printSystemInfo("BEGIN")
    cluster.setWalletMgr(walletMgr)
    if cluster.launch(pnodes=1, totalNodes=1, totalProducers=1, activateIF=True) is False:
        errorExit("Failed to stand up cluster.")
    node = cluster.getNode(0)

    accounts = createAccountKeys(2)
    accounts[0].name, accounts[1].name = ACCOUNT, OTHER_ACCOUNT
    wallet = walletMgr.create("ignition", [cluster.sysioAccount])
    initialize_depot_identity(node)
    for account in accounts:
        walletMgr.importKey(account, wallet, ignoreDupKeyWarning=True)
        # Not waitForTransBlock: it asks for --retry-num-blocks, which this node does not enable.
        trans = node.createAccount(account, cluster.sysioAccount, stakedDeposit=0)
        if trans is None or not node.waitForTransactionInBlock(Node.getTransId(trans)):
            errorExit("Failed to create account %s" % account.name)

    test_ed_proof_matches_reference(node)
    test_em_proof_matches_reference(node)
    test_proof_binds_account_and_nonce(node)
    test_links_are_sent(node)
    test_refusals(node)
    testSuccessful = True
finally:
    TestHelper.shutdown(cluster, walletMgr, testSuccessful=testSuccessful, dumpErrorDetails=args.dump_error_details)

exit(0 if testSuccessful else 1)
