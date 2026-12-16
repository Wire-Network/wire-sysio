#!/usr/bin/env python3

import filecmp
import re
import shutil
import subprocess
import tempfile
from pathlib import Path

from TestHarness import Utils

###############################################################
# sysio_util_block_log_test
#
#  Test the block ranges sys-util's block-log trim-blocklog, extract-blocks and split-blocks commands accept
#  and produce, on copies of the blocks 1-29 fixture.
#  - Invalid trim ranges leave blocks.log and blocks.index byte-identical
#  - Valid trims, extracts and splits produce logs whose index agrees with them
#  - split-blocks writes every block exactly once, whatever the stride
#
###############################################################

Print=Utils.Print
testSuccessful=False

FIXTURE_DIR = Path(__file__).resolve().parents[1] / "unittests" / "snapshots"
FIXTURE_FILES = ("blocks.log", "blocks.index")
FIXTURE_LAST = 29
# trim-blocklog keeps the log's own first block for --first 0 and its own last block for --last 4294967295
KEEP_LAST = 4294967295


def block_log(*args):
    """Run ``sys-util block-log`` with ``args`` and return the completed process, stderr merged into stdout."""
    cmd = [Utils.SysioClientPath, "block-log", *map(str, args)]
    if Utils.Debug: Print("cmd: %s" % " ".join(cmd))
    return subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)


def assert_ok(proc, what):
    """Assert that ``proc`` exited with status 0."""
    assert proc.returncode == 0, "%s failed with status %d:\n%s" % (what, proc.returncode, proc.stdout)


def assert_fails(proc, what):
    """Assert that ``proc`` exited with a nonzero status."""
    assert proc.returncode != 0, "%s should have failed:\n%s" % (what, proc.stdout)


def copy_fixture(parent):
    """Copy the fixture blocks.log and blocks.index into a new directory under ``parent`` and return it."""
    blocks_dir = Path(tempfile.mkdtemp(dir=parent))
    for name in FIXTURE_FILES:
        shutil.copyfile(FIXTURE_DIR / name, blocks_dir / name)
    return blocks_dir


def assert_same_files(blocks_dir, reference_dir):
    """Assert that blocks.log and blocks.index in ``blocks_dir`` are byte-identical to those in ``reference_dir``."""
    for name in FIXTURE_FILES:
        assert filecmp.cmp(blocks_dir / name, reference_dir / name, shallow=False), \
            "%s differs from %s" % (blocks_dir / name, reference_dir / name)


def assert_holds(blocks_dir, first, last):
    """Assert that blocks.log and blocks.index in ``blocks_dir`` are well formed and hold blocks ``first``-``last``."""
    proc = block_log("smoke-test", "--blocks-dir", blocks_dir)
    assert_ok(proc, "smoke-test of %s" % blocks_dir)
    found = (int(re.search(r"first block= (\d+)", proc.stdout).group(1)),
             int(re.search(r"last block= (\d+)", proc.stdout).group(1)))
    assert found == (first, last), "%s holds blocks %d-%d, expected %d-%d" % (blocks_dir, *found, first, last)
    index_size = (blocks_dir / "blocks.index").stat().st_size
    assert index_size == (last - first + 1) * 8, "%s/blocks.index has %d bytes for blocks %d-%d" % (
        blocks_dir, index_size, first, last)


def assert_ranges(out_dir, ranges, parent):
    """Assert that ``out_dir`` holds one blocks-<first>-<last> pair per range in ``ranges``, each well formed."""
    expected = sorted("blocks-%d-%d.%s" % (first, last, ext) for first, last in ranges for ext in ("index", "log"))
    found = sorted(p.name for p in out_dir.iterdir())
    assert found == expected, "%s holds %s, expected %s" % (out_dir, found, expected)
    for first, last in ranges:
        staged = Path(tempfile.mkdtemp(dir=parent))
        for name in FIXTURE_FILES:
            shutil.copyfile(out_dir / name.replace("blocks", "blocks-%d-%d" % (first, last)), staged / name)
        assert_holds(staged, first, last)


def trim(blocks_dir, first, last):
    """Run trim-blocklog on ``blocks_dir`` and return the completed process."""
    return block_log("trim-blocklog", "--blocks-dir", blocks_dir, "--first", first, "--last", last)


def test_trim(parent):
    """Invalid trim ranges change nothing; valid ones trim either or both ends and pass smoke-test."""
    Print("trim-blocklog rejects invalid ranges without changing the files")
    for first, last in [(12, 10), (0, 30), (0, 0), (30, KEEP_LAST), (35, 40), (2, 30)]:
        blocks_dir = copy_fixture(parent)
        assert_fails(trim(blocks_dir, first, last), "trim --first %d --last %d" % (first, last))
        assert_same_files(blocks_dir, FIXTURE_DIR)
        assert not (blocks_dir / "old").exists()

    Print("trim-blocklog rejects a first block below the start of a log that starts above block 1")
    trimmed = copy_fixture(parent)
    assert_ok(trim(trimmed, 5, KEEP_LAST), "trim --first 5")
    reference = Path(tempfile.mkdtemp(dir=parent))
    for name in FIXTURE_FILES:
        shutil.copyfile(trimmed / name, reference / name)
    assert_fails(trim(trimmed, 3, 10), "trim --first 3 --last 10 of blocks 5-29")
    assert_same_files(trimmed, reference)

    Print("trim-blocklog leaves the files unchanged when both endpoints are the log's own")
    for first, last in [(1, FIXTURE_LAST), (0, KEEP_LAST), (1, KEEP_LAST), (0, FIXTURE_LAST)]:
        blocks_dir = copy_fixture(parent)
        assert_ok(trim(blocks_dir, first, last), "trim --first %d --last %d" % (first, last))
        assert_same_files(blocks_dir, FIXTURE_DIR)

    Print("trim-blocklog trims valid ranges")
    for first, last, expected in [(1, 10, (1, 10)), (0, 10, (1, 10)), (12, 20, (12, 20)), (12, KEEP_LAST, (12, 29)),
                                  (29, 29, (29, 29)), (1, 1, (1, 1))]:
        blocks_dir = copy_fixture(parent)
        assert_ok(trim(blocks_dir, first, last), "trim --first %d --last %d" % (first, last))
        assert_holds(blocks_dir, *expected)


def test_extract(parent):
    """extract-blocks caps the last block at the end of the log and rejects ranges it cannot serve."""
    source = copy_fixture(parent)

    Print("extract-blocks writes one range to the filenames, the log and the index")
    for first, last, expected in [(15, 40, (15, 29)), (15, FIXTURE_LAST, (15, 29)), (15, KEEP_LAST, (15, 29)),
                                  (1, 10, (1, 10)), (1, 40, (1, 29)), (20, 20, (20, 20))]:
        out_dir = Path(parent) / ("extract-%d-%d" % (first, last))
        assert_ok(block_log("extract-blocks", "--blocks-dir", source, "--output-dir", out_dir, "--first", first,
                            "--last", last), "extract-blocks --first %d --last %d" % (first, last))
        assert_ranges(out_dir, [expected], parent)

    Print("extract-blocks rejects unavailable or reversed ranges before creating output")
    for first, last in [(20, 10), (30, 40), (0, 10)]:
        out_dir = Path(parent) / ("rejected-%d-%d" % (first, last))
        assert_fails(block_log("extract-blocks", "--blocks-dir", source, "--output-dir", out_dir, "--first", first,
                               "--last", last), "extract-blocks --first %d --last %d" % (first, last))
        assert not out_dir.exists(), "%s was created" % out_dir

    assert_same_files(source, FIXTURE_DIR)


def test_split(parent):
    """split-blocks writes every block exactly once, for any stride and a log starting at any block."""
    Print("split-blocks covers every block exactly once")
    for stride, source_first, ranges in [
        (4294967295, 1, [(1, 29)]),
        (100000, 1, [(1, 29)]),
        (29, 1, [(1, 29)]),
        (10, 1, [(1, 10), (11, 20), (21, 29)]),
        (4294967295, 5, [(5, 29)]),
        (10, 5, [(5, 10), (11, 20), (21, 29)]),
        (7, 5, [(5, 7), (8, 14), (15, 21), (22, 28), (29, 29)]),
    ]:
        source = copy_fixture(parent)
        if source_first != 1:
            assert_ok(trim(source, source_first, KEEP_LAST), "trim --first %d" % source_first)
        out_dir = Path(parent) / ("split-%d-%d" % (stride, source_first))
        assert_ok(block_log("split-blocks", "--blocks-dir", source, "--output-dir", out_dir, "--stride", stride),
                  "split-blocks --stride %d" % stride)
        assert_ranges(out_dir, ranges, parent)

    Print("split-blocks rejects a zero stride")
    out_dir = Path(parent) / "split-0"
    assert_fails(block_log("split-blocks", "--blocks-dir", copy_fixture(parent), "--output-dir", out_dir,
                           "--stride", 0), "split-blocks --stride 0")
    assert not out_dir.exists(), "%s was created" % out_dir


def check_fixture():
    """Fail with a clear message if the fixture no longer holds the blocks 1-29 the expected ranges assume."""
    index_size = (FIXTURE_DIR / "blocks.index").stat().st_size
    assert index_size == FIXTURE_LAST * 8, "%s no longer holds blocks 1-%d; update the expected ranges in this test" % (
        FIXTURE_DIR, FIXTURE_LAST)


try:
    check_fixture()
    with tempfile.TemporaryDirectory() as parent:
        test_trim(parent)
        test_extract(parent)
        test_split(parent)

    testSuccessful=True
except Exception as e:
    Print(e)
    Utils.errorExit("exception during processing")

exitCode = 0 if testSuccessful else 1
exit(exitCode)
