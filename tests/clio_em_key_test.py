#!/usr/bin/env python3

"""Offline test for clio's EM (Ethereum-style secp256k1) and SOL (ed25519) key support.

Exercises, with no running node:

  * ``clio create key --em``  -> PVT_EM_/PUB_EM_ keypair, round-tripped through
    ``clio convert em_private_key`` / ``clio sign em_digest`` / ``em_digest_recover``.
  * ``clio create key --sol`` -> PVT_ED_/PUB_ED_ (Solana ed25519) keypair.
  * Frozen known-answer vectors proving libfc's EM path is byte-for-byte
    identical to the Ethereum ecosystem reference (ethers / MetaMask
    ``personal_sign``). This is the cross-implementation anchor: a regression in
    Wire's signing text, EIP-191 envelope, low-s normalization, or recovery-id
    handling fails here, hermetically, with no pip/apt/browser dependency.
  * A signature made for one ``--purpose`` does not recover the key for the other.
  * Flag mutual-exclusion and input-validation error paths.
  * ``clio wallet import`` of every key form (raw Ethereum secret with or without
    0x, WIF, PVT_K1_/PVT_R1_/PVT_EM_/PVT_ED_/PVT_BLS_) into a private kiod on a
    unix socket, and the refusal of malformed or out-of-range secrets.
  * kiod's ``/v1/wallet/sign_digest``: it signs for the purpose it is given, and
    refuses a request without one.

Known-answer vector provenance, shared with libfc's test_signing_text.cpp (regenerate
only by a deliberate, reviewed act):

    Reference implementation : ethers 6.15 ``Wallet.signMessage``, byte-identical
                               to MetaMask personal_sign for the same key and
                               message.
    Ethereum private key     : 0x46 * 32   (the well-known EIP-155 example key)
    Message / digest         : sha256(b"wire-sysio metamask external-signer KAT v1")
                               = 7358248b67726c147e6b100d188dec3b5be0bdc08735378b6146ec0207cf58c4
    Recipe                   : personal_sign over the text "WIRE transaction" or
                               "WIRE message", a line feed and the digest as 64
                               lowercase hex characters (EIP-191), deterministic
                               RFC-6979 secp256k1, low-s.

The expected PUB_EM_/SIG_EM_ below were produced by that reference and MUST NOT
be edited to match a code change -- a mismatch means clio/libfc diverged from
the Ethereum ecosystem, which is a bug in libfc, not in this vector.
"""

import contextlib
import http.client
import json
import os
import re
import socket
import stat
import subprocess
import tempfile
import time

from TestHarness import Utils

Print = Utils.Print

# --- frozen known-answer vectors (see module docstring for provenance) ---
KAT_ETH_SECRET = "0x4646464646464646464646464646464646464646464646464646464646464646"
KAT_PVT_EM     = "PVT_EM_0x4646464646464646464646464646464646464646464646464646464646464646"
KAT_DIGEST     = "7358248b67726c147e6b100d188dec3b5be0bdc08735378b6146ec0207cf58c4"
KAT_PUB_EM     = ("PUB_EM_044bc2a31265153f07e70e0bab08724e6b85e217f8cd628ceb629742"
                  "47bb493382ce28cab79ad7119ee1ad3ebcdb98a16805211530ecc6cfefa1b88e6dff99232a")
# The reference signature for each value of --purpose.
KAT_SIG_EM = {
    "transaction": ("SIG_EM_0xd962b9cf1af63191b44224bb555cd6d973361648e247ebf2a9bdcad4170dc45e"
                    "5d6958e0ecc6cc790ee54dbd57afbf26ccf9a99eb8580460669dfce61ff6122f1c"),
    "message": ("SIG_EM_0xef4e7f26570668c7d6fd922c877b7047bcc7f485d9b4a0e75056a01739dc2992"
                "1e92eca8cf378b35cda2b775f715c6325de003bb38bcdf8ed06cad17faad97181c"),
}
# KAT_DIGEST with the last hex nibble flipped: a valid but different 32-byte
# digest. Recovering KAT_SIG_EM against this must yield a *different* key --
# proving recovery is digest-bound (the property the stale-signature pre-flight
# in the metamask harness relies on).
KAT_WRONG_DIGEST = KAT_DIGEST[:-1] + ("5" if KAT_DIGEST[-1] != "5" else "6")

# --- eth_to_k1 known-answer vector (same EIP-155 0x46*32 key as KAT_ETH_SECRET) ---
# External anchor: 0x46*32 is EIP-155's worked example and its sender address is
# published in the spec. PVT_K1_/PUB_K1_ are Wire's own encoding of that same
# secp256k1 secret (compressed point); PUB_K1_ is the compression of the very
# uncompressed point the eth_account-generated KAT_PUB_EM encodes, so it stays
# anchored to that external vector, not to the code under test.
KAT_ETH_ADDRESS = "0x9d8a62f656a8d1615c1294fd71e9cfb3e4855a4f"   # EIP-155 example sender
KAT_PVT_K1      = "PVT_K1_Xx4wsMynSZ39WiwEn8wzRL9trcKK33ZzwaZKJmymYx5UTjKvv"
KAT_PUB_K1      = "PUB_K1_5TrYnZP1RkDSUMzBY4GanCy6AP68kCMdkAb5EACkAwkdc8tm4t"

# --- secp256k1 secrets that are 64 valid hex digits and still no key ---
# A secret must lie in [1, n-1]; zero and the curve order n itself are the two edges just outside that range.
ZERO_ETH_SECRET = "0x" + "00" * 32
SECP256K1_ORDER_ETH_SECRET = "0xfffffffffffffffffffffffffffffffebaaedce6af48a03bbfd25e8cd0364141"
INVALID_PRIVATE_KEY_MESSAGE = "Invalid private key"

# A ``Label: value`` line, as clio and sys-util print keys.
LABELLED_LINE_PATTERN = re.compile(r'(\w[^:\n]*): ([^\n]+)')

# --- the private kiod test_wallet_import_key_forms imports into ---
# kiod listens only on a unix socket in its own temporary directory, so the test takes no TCP port.
KIOD_DIRECTORY_PREFIX = "kiod-"
KIOD_SOCKET_NAME = "kiod.sock"
KIOD_UNLOCK_TIMEOUT_SEC = 999999
KIOD_READY_TIMEOUT_SEC = 30
KIOD_POLL_INTERVAL_SEC = 0.2
# A readiness probe that hangs is cut off after this long, so the probes cannot outlast KIOD_READY_TIMEOUT_SEC.
KIOD_PROBE_TIMEOUT_SEC = 5
# Every other clio call to the test's kiod (create, import, keys, lock) is cut off after this long.
KIOD_COMMAND_TIMEOUT_SEC = 30
# After a terminate, how long kiod has to exit before it is killed.
KIOD_STOP_TIMEOUT_SEC = 30

testSuccessful = False
PERMISSIVE_UMASK = stat.S_IWGRP | stat.S_IWOTH
SECRET_FILE_MODE = stat.S_IRUSR | stat.S_IWUSR


def run_with_umask(mask, callback):
    """Run ``callback`` while the process umask is temporarily set to ``mask``."""
    old_umask = os.umask(mask)
    try:
        return callback()
    finally:
        os.umask(old_umask)


def assert_owner_only_secret_file(path):
    """Assert that a generated secret file is readable and writable only by its owner."""
    mode = stat.S_IMODE(os.stat(path).st_mode)
    assert mode == SECRET_FILE_MODE, "expected %s to have mode 0o600, got 0o%03o" % (path, mode)


def clio(*args, expect_fail=False, raw=False, timeout=None):
    """Run the clio binary offline with `args`.

    Default: assert exit 0 and return a dict of the ``Label: value`` lines clio
    prints. `expect_fail=True`: assert a non-zero exit (CLI11 parse error or a
    thrown libfc exception) and return None. `raw=True`: return the
    ``subprocess.CompletedProcess`` for callers that assert on stderr / exit code
    directly (used for clio's soft-validation paths, which by long-standing
    convention print ``ERROR:`` and emit nothing but still exit 0). `timeout`:
    seconds before clio is killed and ``subprocess.TimeoutExpired`` raised.
    """
    cmd = [Utils.SysClientPath, *args]
    if Utils.Debug:
        Print("cmd: %s" % " ".join(cmd))
    res = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    if raw:
        return res
    if expect_fail:
        assert res.returncode != 0, "expected failure but clio succeeded: %s\n%s" % (cmd, res.stdout)
        return None
    assert res.returncode == 0, "clio failed: %s\nstderr: %s\nstdout: %s" % (cmd, res.stderr, res.stdout)
    return dict(LABELLED_LINE_PATTERN.findall(res.stdout))


def sign_em_digest(digest, private_key, purpose):
    """``clio sign em_digest``: the SIG_EM_ over `digest` for `purpose`."""
    return clio("sign", "em_digest", digest, "--purpose", purpose, "--private-key", private_key)["Signature"]


def recover_em_digest(signature, digest, purpose):
    """``clio sign em_digest_recover``: the PUB_EM_ that made `signature` over `digest` for `purpose`."""
    return clio("sign", "em_digest_recover", signature, digest, "--purpose", purpose)["Public key"]


def create_bls_key():
    """A new BLS key from ``sys-util bls create key``, as a dict of the ``Label: value`` lines it prints."""
    res = subprocess.run([Utils.SysioClientPath, "bls", "create", "key", "--to-console"], capture_output=True,
                         text=True)
    assert res.returncode == 0, "sys-util bls create key failed: %s" % res.stderr
    return dict(LABELLED_LINE_PATTERN.findall(res.stdout))


def test_create_key_em_roundtrip():
    """create key --em yields a PVT_EM_/PUB_EM_ pair that round-trips through convert."""
    r = clio("create", "key", "--em", "--to-console")
    priv, pub = r["Private key"], r["Public key"]
    assert priv.startswith("PVT_EM_"), priv
    assert pub.startswith("PUB_EM_"), pub

    # PVT_EM_ -> same PUB_EM_ via convert em_private_key
    assert clio("convert", "em_private_key", "--private-key", priv, "--to-console")["Public key"] == pub

    # sign an arbitrary digest with it, then recover -> must yield the same PUB_EM_
    for purpose in KAT_SIG_EM:
        sig = sign_em_digest(KAT_DIGEST, priv, purpose)
        assert sig.startswith("SIG_EM_"), sig
        assert recover_em_digest(sig, KAT_DIGEST, purpose) == pub

    # two fresh keys must differ (sanity that generation is not fixed)
    assert clio("create", "key", "--em", "--to-console")["Private key"] != priv


def test_create_key_sol():
    """create key --sol yields a Solana ed25519 PVT_ED_/PUB_ED_ pair."""
    r = clio("create", "key", "--sol", "--to-console")
    assert r["Private key"].startswith("PVT_ED_"), r["Private key"]
    assert r["Public key"].startswith("PUB_ED_"), r["Public key"]
    assert clio("create", "key", "--sol", "--to-console")["Private key"] != r["Private key"]


def test_secret_key_output_files_are_owner_only():
    """Secret-bearing ``--file`` outputs are owner-only even under a permissive umask."""
    with tempfile.TemporaryDirectory() as temp_dir:
        def create_secret_files():
            """Create representative clio secret-output files in ``temp_dir``."""
            create_path = os.path.join(temp_dir, "created-em-key.txt")
            clio("create", "key", "--em", "--file", create_path)
            assert_owner_only_secret_file(create_path)
            with open(create_path, encoding="utf-8") as f:
                body = f.read()
            assert "PVT_EM_" in body and "PUB_EM_" in body, body

            k1_convert_path = os.path.join(temp_dir, "converted-k1-key.txt")
            clio("convert", "k1_private_key", "--private-key", KAT_PVT_K1, "--file", k1_convert_path)
            assert_owner_only_secret_file(k1_convert_path)

            em_convert_path = os.path.join(temp_dir, "converted-em-key.txt")
            clio("convert", "em_private_key", "--private-key", KAT_ETH_SECRET, "--file", em_convert_path)
            assert_owner_only_secret_file(em_convert_path)

            eth_to_k1_path = os.path.join(temp_dir, "eth-to-k1-key.txt")
            clio("convert", "eth_to_k1_private", "--private-key", KAT_ETH_SECRET, "--file", eth_to_k1_path)
            assert_owner_only_secret_file(eth_to_k1_path)

        run_with_umask(PERMISSIVE_UMASK, create_secret_files)


def test_known_answer_vector():
    """libfc's EM path is byte-for-byte identical to ethers / MetaMask.

    Both the raw-Ethereum-secret import path and the PVT_EM_ path must derive
    the reference public key; em_digest must reproduce the reference signature
    of each purpose (RFC-6979 deterministic, so this is exact); em_digest_recover
    must invert it.
    """
    # raw Ethereum secret import -> reference PUB_EM_
    assert clio("convert", "em_private_key", "--private-key", KAT_ETH_SECRET,
                "--to-console")["Public key"] == KAT_PUB_EM
    # PVT_EM_ import -> same
    assert clio("convert", "em_private_key", "--private-key", KAT_PVT_EM,
                "--to-console")["Public key"] == KAT_PUB_EM

    for purpose, signature in KAT_SIG_EM.items():
        # signature is deterministic and must match the reference, from either key form
        assert sign_em_digest(KAT_DIGEST, KAT_ETH_SECRET, purpose) == signature
        assert sign_em_digest(KAT_DIGEST, KAT_PVT_EM, purpose) == signature
        # 0x-prefixed digest is accepted and equivalent
        assert sign_em_digest("0x" + KAT_DIGEST, KAT_PVT_EM, purpose) == signature

        # recover the reference signature back to the reference public key
        assert recover_em_digest(signature, KAT_DIGEST, purpose) == KAT_PUB_EM


def test_purposes_are_separate():
    """A signature recovers its key only for its own purpose, and --purpose requires a name."""
    assert recover_em_digest(KAT_SIG_EM["message"], KAT_DIGEST, "transaction") != KAT_PUB_EM
    assert recover_em_digest(KAT_SIG_EM["transaction"], KAT_DIGEST, "message") != KAT_PUB_EM

    clio("sign", "em_digest", KAT_DIGEST, "--private-key", KAT_PVT_EM, expect_fail=True)
    clio("sign", "em_digest_recover", KAT_SIG_EM["message"], KAT_DIGEST, expect_fail=True)
    for purpose in ("block", "0", "1"):
        clio("sign", "em_digest", KAT_DIGEST, "--purpose", purpose, "--private-key", KAT_PVT_EM, expect_fail=True)
        clio("sign", "em_digest_recover", KAT_SIG_EM["message"], KAT_DIGEST, "--purpose", purpose, expect_fail=True)


def test_recover_is_digest_bound():
    """Recovery is bound to the exact digest signed.

    Recovering the reference signature against a *different* (but well-formed)
    digest still succeeds -- ECDSA recovery yields some point for almost any
    digest -- but must yield a DIFFERENT public key, never the reference one.
    This is precisely what lets the metamask harness reject a stale or
    wrong-digest paste offline instead of as an opaque unsatisfied_authorization.
    """
    recovered = recover_em_digest(KAT_SIG_EM["transaction"], KAT_WRONG_DIGEST, "transaction")
    assert recovered.startswith("PUB_EM_"), recovered
    assert recovered != KAT_PUB_EM, "recovery is not digest-bound: wrong digest recovered the reference key"


def test_error_handling():
    """Mutually exclusive curve flags and malformed crypto inputs are hard errors.

    The missing-output-sink case is clio's long-standing soft-validation
    convention (shared by ``create key`` / ``convert k1_private_key``): print
    ``ERROR:`` and emit no key, exit 0. Assert that contract rather than an exit
    code so this test does not silently encode a behavior change to it.
    """
    # mutually exclusive curve flags -> CLI11 parse error (non-zero); all of
    # --k1/--r1/--em/--sol exclude each other
    clio("create", "key", "--em", "--sol", "--to-console", expect_fail=True)
    clio("create", "key", "--em", "--r1", "--to-console", expect_fail=True)
    clio("create", "key", "--k1", "--em", "--to-console", expect_fail=True)
    clio("create", "key", "--k1", "--r1", "--to-console", expect_fail=True)

    # neither --file nor --to-console: soft validation -> ERROR, no key, exit 0
    res = clio("create", "key", "--em", raw=True)
    assert "ERROR" in res.stderr, res.stderr
    assert "PVT_EM_" not in res.stdout, res.stdout

    # malformed crypto inputs throw in libfc -> non-zero
    purpose = ("--purpose", "message")
    clio("sign", "em_digest", "deadbeef", *purpose, "--private-key", KAT_PVT_EM, expect_fail=True)  # 8 hex != 64
    clio("sign", "em_digest", "z" * 64, *purpose, "--private-key", KAT_PVT_EM, expect_fail=True)    # not hex
    clio("sign", "em_digest_recover", "SIG_EM_0xdeadbeef", KAT_DIGEST, *purpose, expect_fail=True)  # malformed sig

    # a secret outside [1, n-1] decodes but is no key: refused as an invalid key, not an internal assertion
    for secret in (ZERO_ETH_SECRET, SECP256K1_ORDER_ETH_SECRET):
        res = clio("convert", "em_private_key", "--private-key", secret, "--to-console", raw=True)
        assert res.returncode != 0, "convert em_private_key accepted %s" % secret
        assert INVALID_PRIVATE_KEY_MESSAGE in res.stderr, res.stderr


def test_eth_to_k1():
    """Reuse an Ethereum keypair as a Wire K1 signing key (same secp256k1 secret).

    Anchored on the EIP-155 example address (external truth). The private and
    public conversion paths must agree, and the public path is fed the very
    uncompressed pubkey the eth_account-generated KAT_PUB_EM encodes -- tying
    K1 back to the cross-impl EM vector above.
    """
    # raw Ethereum secret -> PVT_K1_/PUB_K1_ + the EIP-155 address
    r = clio("convert", "eth_to_k1_private", "--private-key", KAT_ETH_SECRET, "--to-console")
    assert r["Private key"] == KAT_PVT_K1, r["Private key"]
    assert r["Public key"] == KAT_PUB_K1, r["Public key"]
    assert r["Ethereum address"].lower() == KAT_ETH_ADDRESS, r["Ethereum address"]

    # public path: the EIP-155 uncompressed pubkey (== KAT_PUB_EM minus its prefix)
    # -> the SAME PUB_K1_ + address. Proves the two paths agree and binds the K1
    # point to the eth_account EM vector.
    uncompressed = KAT_PUB_EM[len("PUB_EM_"):]
    rp = clio("convert", "eth_to_k1_public", uncompressed)
    assert rp["Public key"] == KAT_PUB_K1, rp["Public key"]
    assert rp["Ethereum address"].lower() == KAT_ETH_ADDRESS, rp["Ethereum address"]
    # the 0x-prefixed form is accepted identically
    assert clio("convert", "eth_to_k1_public", "0x" + uncompressed)["Public key"] == KAT_PUB_K1

    # the same secret imported as EM (existing path) must give the reference PUB_EM_:
    # i.e. the K1 and EM import paths agree on the underlying curve point.
    assert clio("convert", "em_private_key", "--private-key", KAT_ETH_SECRET,
                "--to-console")["Public key"] == KAT_PUB_EM

    # error paths for the public command's length/prefix validation (the private
    # command shares em_private_key's lenient raw-secret parse, so it is not retested here).
    clio("convert", "eth_to_k1_public", "04abcd", expect_fail=True)                 # too short
    clio("convert", "eth_to_k1_public", "05" + uncompressed[2:], expect_fail=True)  # 65-byte, wrong prefix


def wait_for_kiod(process, wallet_url):
    """Wait until the kiod ``process`` answers on ``wallet_url``; fail if it exits or KIOD_READY_TIMEOUT_SEC passes.

    Each probe is cut off after KIOD_PROBE_TIMEOUT_SEC (or the time left, if less), so a probe that hangs counts as
    no answer and the deadline still holds.
    """
    deadline = time.monotonic() + KIOD_READY_TIMEOUT_SEC
    while True:
        assert process.poll() is None, "kiod exited with %s before answering" % process.returncode
        remaining = deadline - time.monotonic()
        assert remaining > 0, "kiod did not answer on %s within %ss" % (wallet_url, KIOD_READY_TIMEOUT_SEC)
        try:
            probe = clio("--no-auto-kiod", "--wallet-url", wallet_url, "wallet", "list", raw=True,
                         timeout=min(KIOD_PROBE_TIMEOUT_SEC, remaining))
            if probe.returncode == 0:
                return
        except subprocess.TimeoutExpired:
            pass  # a probe that timed out is a kiod that has not answered yet
        time.sleep(KIOD_POLL_INTERVAL_SEC)


def stop_kiod(process):
    """Terminate the kiod ``process``, and kill it if it has not exited KIOD_STOP_TIMEOUT_SEC later."""
    process.terminate()
    try:
        process.wait(timeout=KIOD_STOP_TIMEOUT_SEC)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()


@contextlib.contextmanager
def running_kiod(data_dir):
    """Run a private kiod on a unix socket in ``data_dir`` (no TCP listener) and yield its wallet URL once it answers.

    The kiod is stopped when the block exits, and also when it never becomes ready, so a failed start leaves no
    process behind.
    """
    socket_file = os.path.join(data_dir, KIOD_SOCKET_NAME)
    process = subprocess.Popen(
        [Utils.SysWalletPath, "--data-dir", data_dir, "--config-dir", data_dir, "--wallet-dir", data_dir,
         "--unix-socket-path", socket_file, "--unlock-timeout", str(KIOD_UNLOCK_TIMEOUT_SEC)],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        wallet_url = "unix://" + socket_file
        wait_for_kiod(process, wallet_url)
        yield wallet_url
    finally:
        stop_kiod(process)


def kiod_sign_digest(data_dir, *params):
    """POST ``params`` to ``/v1/wallet/sign_digest`` of the kiod in ``data_dir``; return its status and reply."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as unix_socket:
        unix_socket.settimeout(KIOD_COMMAND_TIMEOUT_SEC)
        unix_socket.connect(os.path.join(data_dir, KIOD_SOCKET_NAME))
        connection = http.client.HTTPConnection("localhost")
        connection.sock = unix_socket
        connection.request("POST", "/v1/wallet/sign_digest", json.dumps(params))
        response = connection.getresponse()
        return response.status, json.loads(response.read())


def wallet_import(wallet_url, wallet_name, private_key, from_prompt):
    """Import ``private_key`` into a new wallet ``wallet_name``; return the ``CompletedProcess`` of the import.

    ``from_prompt`` feeds the key on stdin, the way the hidden prompt reads it; otherwise it goes in --private-key.
    """
    wallet = ["--no-auto-kiod", "--wallet-url", wallet_url, "wallet"]
    created = clio(*wallet, "create", "-n", wallet_name, "--to-console", raw=True, timeout=KIOD_COMMAND_TIMEOUT_SEC)
    assert created.returncode == 0, "wallet create failed: %s" % created.stderr
    import_args = [*wallet, "import", "-n", wallet_name] + ([] if from_prompt else ["--private-key", private_key])
    return subprocess.run([Utils.SysClientPath, *import_args], capture_output=True, text=True,
                          input=private_key + "\n" if from_prompt else None, timeout=KIOD_COMMAND_TIMEOUT_SEC)


def wallet_public_keys(wallet_url):
    """The public keys of every unlocked wallet in the kiod at ``wallet_url``."""
    res = clio("--no-auto-kiod", "--wallet-url", wallet_url, "wallet", "keys", raw=True,
               timeout=KIOD_COMMAND_TIMEOUT_SEC)
    assert res.returncode == 0, "wallet keys failed: %s" % res.stderr
    return json.loads(res.stdout)


def test_kiod_sign_digest():
    """kiod signs a digest for the purpose it is given, and refuses a request without a valid one."""
    with tempfile.TemporaryDirectory(prefix=KIOD_DIRECTORY_PREFIX) as data_dir, running_kiod(data_dir) as wallet_url:
        res = wallet_import(wallet_url, "signer", KAT_PVT_EM, False)
        assert res.returncode == 0, res.stderr
        for purpose, signature in KAT_SIG_EM.items():
            status, reply = kiod_sign_digest(data_dir, KAT_DIGEST, KAT_PUB_EM, purpose)
            assert status == http.HTTPStatus.CREATED and reply == signature, (status, reply)
        for purpose in ((), ("block",), (None,), (False,), (0,)):
            status, reply = kiod_sign_digest(data_dir, KAT_DIGEST, KAT_PUB_EM, *purpose)
            assert status >= http.HTTPStatus.BAD_REQUEST, (purpose, status, reply)


def test_wallet_import_key_forms():
    """``wallet import`` takes every form a key is handed over in, and each form yields its reference public key.

    A raw Ethereum secret is read as an EM key, with or without 0x and from the prompt or --private-key (a wallet
    export has no 0x). WIF and PVT_K1_/PVT_R1_/PVT_EM_/PVT_ED_/PVT_BLS_ keys import as before. A malformed key, and a
    well-formed secret that is no secp256k1 key (zero, or not below the curve order), are refused without printing
    them.
    """
    bare_eth_secret = KAT_ETH_SECRET[len("0x"):]
    k1_forms = clio("convert", "k1_private_key", "--private-key", KAT_PVT_K1, "--to-console", raw=True)
    wif = next(key for key in re.findall(r"Private key: (\S+)", k1_forms.stdout) if not key.startswith("PVT_"))
    sol = clio("create", "key", "--sol", "--to-console")
    r1 = clio("create", "key", "--r1", "--to-console")
    bls = create_bls_key()
    cases = [
        ("0x secret at the prompt", KAT_ETH_SECRET, True, KAT_PUB_EM),
        ("0x secret as --private-key", KAT_ETH_SECRET, False, KAT_PUB_EM),
        ("bare hex secret at the prompt", bare_eth_secret, True, KAT_PUB_EM),
        ("0X secret", "0X" + bare_eth_secret, False, KAT_PUB_EM),
        ("PVT_EM_", KAT_PVT_EM, False, KAT_PUB_EM),
        ("PVT_K1_", KAT_PVT_K1, False, KAT_PUB_K1),
        ("WIF", wif, True, KAT_PUB_K1),
        ("PVT_ED_", sol["Private key"], False, sol["Public key"]),
        ("PVT_R1_", r1["Private key"], False, r1["Public key"]),
        ("PVT_BLS_ at the prompt", bls["Private key"], True, bls["Public key"]),
    ]
    refused = [
        ("63 hex digits", KAT_ETH_SECRET[:-1]),
        ("64 characters, one not hex", KAT_ETH_SECRET[:-1] + "g"),
        ("zero", ZERO_ETH_SECRET),
        ("the secp256k1 curve order", SECP256K1_ORDER_ETH_SECRET),
    ]
    with tempfile.TemporaryDirectory(prefix=KIOD_DIRECTORY_PREFIX) as data_dir, running_kiod(data_dir) as wallet_url:
        for index, (label, private_key, from_prompt, public_key) in enumerate(cases):
            res = wallet_import(wallet_url, "key%d" % index, private_key, from_prompt)
            assert res.returncode == 0, "%s: import failed: %s" % (label, res.stderr)
            assert public_key in wallet_public_keys(wallet_url), "%s: %s not in the wallet" % (label, public_key)
            clio("--no-auto-kiod", "--wallet-url", wallet_url, "wallet", "lock_all", timeout=KIOD_COMMAND_TIMEOUT_SEC)
        for index, (label, private_key) in enumerate(refused):
            res = wallet_import(wallet_url, "bad%d" % index, private_key, False)
            assert res.returncode != 0, "%s: import should have failed" % label
            assert INVALID_PRIVATE_KEY_MESSAGE in res.stderr, "%s: %s" % (label, res.stderr)
            assert private_key not in res.stdout + res.stderr, "%s: the rejected key was printed" % label


try:
    test_create_key_em_roundtrip()
    test_create_key_sol()
    test_secret_key_output_files_are_owner_only()
    test_known_answer_vector()
    test_purposes_are_separate()
    test_recover_is_digest_bound()
    test_error_handling()
    test_eth_to_k1()
    test_wallet_import_key_forms()
    test_kiod_sign_digest()
    testSuccessful = True
except Exception as e:
    Print(e)
    Utils.errorExit("exception during processing")

exit(0 if testSuccessful else 1)
