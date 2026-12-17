#!/usr/bin/env python3

import gzip
import json
import os
import shutil
import subprocess
import tempfile
from pathlib import Path

from TestHarness import Utils

###############################################################
# sysio_util_json_output_test
#
#  Test the destinations of sys-util's JSON exports: block-log print-log and genesis, chain-state build-info and
#  snapshot to-json, on copies of the blocks 1-29 and snapshot fixtures.
#  - An ordinary output file and stdout receive parseable JSON
#  - An output file under a missing directory fails with a nonzero status that names the path, creating nothing
#  - /dev/full, as the output file or as stdout, fails with a nonzero status and no success message
#  - print-log of a block log without blocks fails before it writes to the output file
#
###############################################################

Print=Utils.Print
testSuccessful=False

FIXTURE_DIR = Path(__file__).resolve().parents[1] / "unittests" / "snapshots"
FIXTURE_LAST = 29
DEV_FULL = Path("/dev/full")
SUCCESS_MESSAGES = ("Saved genesis JSON", "Saved build info JSON", "Completed writing snapshot")


def sys_util(args, cwd, stdout=subprocess.PIPE):
    """Run sys-util with ``args`` in ``cwd`` and return the completed process."""
    cmd = [Utils.SysioClientPath, *map(str, args)]
    if Utils.Debug: Print("cmd: %s" % " ".join(cmd))
    return subprocess.run(cmd, cwd=cwd, stdout=stdout, stderr=subprocess.PIPE, text=True)


def assert_ok(proc, what):
    """Assert that ``proc`` exited with status 0."""
    assert proc.returncode == 0, "%s failed with status %d:\n%s" % (what, proc.returncode, proc.stderr)


def assert_fails(proc, what):
    """Assert that ``proc`` exited with a nonzero status without announcing success."""
    assert proc.returncode != 0, "%s should have failed:\n%s" % (what, proc.stderr)
    output = (proc.stdout or "") + proc.stderr
    assert not any(m in output for m in SUCCESS_MESSAGES), "%s announced success:\n%s" % (what, output)


def test_export(name, file_args, stdout_args, check, work_dir):
    """Run the export ``name`` against each destination; ``file_args(path)`` writes to a file, ``stdout_args`` (if
    not None) writes to stdout, and ``check`` validates the parsed JSON."""
    Print("%s writes JSON to an ordinary file" % name)
    out_file = work_dir / "out.json"
    assert_ok(sys_util(file_args(out_file), work_dir), name)
    check(json.loads(out_file.read_text()))

    Print("%s fails for an output file under a missing directory" % name)
    missing_dir = work_dir / "missing"
    missing_file = missing_dir / "out.json"
    proc = sys_util(file_args(missing_file), work_dir)
    assert_fails(proc, "%s to a missing directory" % name)
    assert "'%s'" % missing_file in proc.stderr, "%s did not name the output file:\n%s" % (name, proc.stderr)
    assert not missing_dir.exists(), "%s created %s" % (name, missing_dir)

    if DEV_FULL.exists():
        Print("%s fails for an output file that cannot be written" % name)
        proc = sys_util(file_args(DEV_FULL), work_dir)
        assert_fails(proc, "%s to %s" % (name, DEV_FULL))
        assert "'%s'" % DEV_FULL in proc.stderr, "%s did not name the output file:\n%s" % (name, proc.stderr)

    if stdout_args is None:
        return

    Print("%s writes JSON to stdout" % name)
    proc = sys_util(stdout_args, work_dir)
    assert_ok(proc, "%s to stdout" % name)
    check(json.loads(proc.stdout))

    if DEV_FULL.exists():
        Print("%s fails for a stdout that cannot be written" % name)
        with open(DEV_FULL, "w") as full:
            assert_fails(sys_util(stdout_args, work_dir, stdout=full), "%s to stdout on %s" % (name, DEV_FULL))


def test_print_log_source_failure(work_dir):
    """print-log fails without touching an existing output file when its block log holds no blocks."""
    Print("block-log print-log leaves the output file unchanged when its block log holds no blocks")
    empty_dir = new_dir(work_dir)
    out_file = work_dir / "out.json"
    out_file.write_text("unchanged")
    proc = sys_util(["block-log", "print-log", "--blocks-dir", empty_dir, "--as-json-array", "--output-file", out_file],
                    work_dir)
    assert_fails(proc, "print-log of an empty block log")
    assert out_file.read_text() == "unchanged", "print-log wrote %r" % out_file.read_text()


def check_blocks(doc):
    """Assert that ``doc`` is the fixture's blocks 1-29."""
    found = [block["block_num"] for block in doc]
    assert found == list(range(1, FIXTURE_LAST + 1)), "printed blocks %s" % found


def check_genesis(doc):
    """Assert that ``doc`` is a genesis state."""
    assert "initial_timestamp" in doc and "initial_key" in doc, "not a genesis state: %s" % doc


def check_build_info(doc):
    """Assert that ``doc`` is a build environment."""
    assert "os" in doc and "arch" in doc, "not a build environment: %s" % doc


def check_snapshot(doc):
    """Assert that ``doc`` is a JSON snapshot."""
    assert "magic_number" in doc and "version" in doc, "not a JSON snapshot: %s" % list(doc)


def new_dir(parent):
    """Create and return a new directory under ``parent``."""
    return Path(tempfile.mkdtemp(dir=parent))


try:
    with tempfile.TemporaryDirectory() as parent:
        blocks_dir = new_dir(parent)
        for name in ("blocks.log", "blocks.index"):
            shutil.copyfile(FIXTURE_DIR / name, blocks_dir / name)

        print_log = ["block-log", "print-log", "--blocks-dir", blocks_dir, "--as-json-array"]
        test_export("block-log print-log", lambda path: print_log + ["--output-file", path], print_log, check_blocks,
                    new_dir(parent))

        test_print_log_source_failure(new_dir(parent))

        genesis = ["block-log", "genesis", "--blocks-dir", blocks_dir]
        test_export("block-log genesis", lambda path: genesis + ["--output-file", path], genesis, check_genesis,
                    new_dir(parent))

        test_export("chain-state build-info", lambda path: ["chain-state", "build-info", "--output-file", path],
                    ["chain-state", "build-info", "--print"], check_build_info, new_dir(parent))

        snapshot = new_dir(parent) / "snap_v1.bin"
        with gzip.open(FIXTURE_DIR / "snap_v1.bin.gz", "rb") as compressed, open(snapshot, "wb") as uncompressed:
            shutil.copyfileobj(compressed, uncompressed)
            # sys-util maps this file in a separate process, so make sure it is complete on disk first
            uncompressed.flush()
            os.fsync(uncompressed.fileno())
        to_json = ["snapshot", "to-json", "--input-file", snapshot, "--db-size", 128]
        test_export("snapshot to-json", lambda path: to_json + ["--output-file", path], None, check_snapshot,
                    new_dir(parent))

    testSuccessful=True
except Exception as e:
    Print(e)
    Utils.errorExit("exception during processing")

exitCode = 0 if testSuccessful else 1
exit(exitCode)
