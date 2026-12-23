#!/usr/bin/env python3

import tempfile
import gzip
import os
import shutil
import json

from TestHarness import Utils

Print=Utils.Print
testSuccessful=False

expected_results = [
    {
        "file": "unittests/snapshots/snap_v1.bin.gz",
        "result": {
            "version": 1,
            "chain_id": "0d06d380760d8761a0279f4adad19bd656958a5288df12424b8b4621ef9704e4",
            "head_block_id": "0000001d1e93a281da774ab8b66e98b025dd4ad4454a53398add00e4ae9ab964",
            "head_block_num": 29,
            "head_block_time": "2025-01-01T00:00:14.000"
        }
    }
]

def test_success():
    for test in expected_results:
        with gzip.open(test['file'], 'rb') as compressed_snap_file:
            with tempfile.NamedTemporaryFile('wb') as uncompressed_snap_file:
                shutil.copyfileobj(compressed_snap_file, uncompressed_snap_file)
                # sys-util opens this path in a separate process; flush and fsync so macOS CI cannot mmap a
                # partially-buffered snapshot and fail validation with a root hash mismatch.
                uncompressed_snap_file.flush()
                os.fsync(uncompressed_snap_file.fileno())
                assert(test['result'] == json.loads(Utils.processSysioUtilCmd(f"snapshot info {uncompressed_snap_file.name}", "do snap info", silentErrors=False, exitOnError=True)))

def test_failure():
    assert(None == Utils.processSysioUtilCmd("snapshot info nonexistentfile.bin", "do snap info"))

def test_damaged_snapshot():
    """Snapshot info refuses a file whose data does not match its hashes."""
    with gzip.open(expected_results[0]['file'], 'rb') as compressed_snap_file:
        contents = bytearray(compressed_snap_file.read())
    contents[len(contents) // 2] ^= 0xff
    with tempfile.NamedTemporaryFile('wb') as damaged_snap_file:
        damaged_snap_file.write(contents)
        damaged_snap_file.flush()
        os.fsync(damaged_snap_file.fileno())
        assert(None == Utils.processSysioUtilCmd(f"snapshot info {damaged_snap_file.name}", "do snap info"))

try:
    test_success()
    test_failure()
    test_damaged_snapshot()

    testSuccessful=True
except Exception as e:
    Print(e)
    Utils.errorExit("exception during processing")

exitCode = 0 if testSuccessful else 1
exit(exitCode)
