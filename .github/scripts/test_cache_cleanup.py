"""Exercise the scheduled cleanup script offline with a fake GitHub CLI."""

import json
import os
import subprocess
import tempfile
import textwrap
import unittest
from pathlib import Path


WORKFLOW = Path(__file__).resolve().parents[1] / "workflows/actions_cache_cleanup.yaml"
MASTER = "refs/heads/master"
RELEASE = "refs/heads/release/1"
TAG = "refs/tags/v1"
PR = "refs/pull/3/merge"


def entry(number, ref, prefix="ccache-gcc", accessed=None):
    """Use the ID for creation order, independent of subsequent access."""
    return {
        "id": number, "ref": ref, "key": f"{prefix}-{number:040x}",
        "created_at": f"2026-01-{number:02d}T00:00:00.123Z",
        "last_accessed_at": f"2026-01-{accessed or number:02d}T00:00:00.123Z",
        "size_in_bytes": 2**30,
    }


def cleanup(entries, keep=2, dry_run=False, api_status=0):
    """Run the workflow shell against synthetic API output, recording deletion requests."""
    script = textwrap.dedent(WORKFLOW.read_text().split("        run: |\n", 1)[1])
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        gh = root / "gh"
        gh.write_text("""#!/bin/bash
if [[ "$1" == api && "$2" == --paginate ]]; then
    cat inventory
    exit "$API_STATUS"
fi
[[ "$1" == cache && "$2" == delete ]] || exit 1
echo "$3" >> requests
""")
        gh.chmod(0o700)
        (root / "inventory").write_text("".join(json.dumps(e) + "\n" for e in entries))
        requests = root / "requests"
        requests.touch()
        summary = root / "summary"
        summary.touch()
        env = {
            "PATH": folder + os.pathsep + os.environ["PATH"], "TMPDIR": folder,
            "GITHUB_STEP_SUMMARY": str(summary), "GH_REPO": "example/fixture",
            "KEEP_PER_PREFIX": str(keep), "CACHE_CLEANUP_DRY_RUN": str(dry_run).lower(),
            "API_STATUS": str(api_status),
        }
        result = subprocess.run(["bash", "-c", script], cwd=root, env=env, capture_output=True, text=True)
        return result, sorted(map(int, requests.read_text().split())), summary.read_text()


class CacheCleanupTests(unittest.TestCase):
    """The deletion list must stay bounded to eligible compiler caches."""

    def test_should_protect_latest_master_then_keep_most_recent_per_platform(self):
        """An older hot master entry and active release refs cannot evict the latest master."""
        result, ids, _ = cleanup([
            entry(1, MASTER, accessed=9), entry(2, MASTER), entry(3, RELEASE, accessed=10),
            entry(4, TAG, accessed=8), entry(5, PR), entry(6, MASTER, "ccache-macos-arm64"),
            entry(7, PR, "vcpkg-binaries-gcc"), entry(8, PR, "ctest-cost-gcc"),
        ])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(ids, [1, 4, 5])
        self.assertIn("Total eligible size: 3072 MiB", result.stdout)

    def test_should_keep_one_master_and_fall_back_to_recency_without_master(self):
        """A one-slot policy still preserves a usable archive per platform."""
        result, ids, _ = cleanup([
            entry(1, MASTER), entry(2, RELEASE), entry(3, TAG, "ccache-asan", accessed=8),
            entry(4, RELEASE, "ccache-asan"),
        ], keep=1)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(ids, [2, 4])

    def test_should_report_inventory_in_dry_run_without_deleting(self):
        """Distinguish later PR dependency access from missing access timestamps."""
        result, ids, summary = cleanup([
            entry(1, PR), entry(2, PR, "vcpkg-binaries-gcc", accessed=3),
            dict(entry(3, PR, "vcpkg-binaries-asan"), last_accessed_at=None),
            entry(4, MASTER),
        ], dry_run=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(ids, [])
        self.assertEqual(result.stdout.count("Dry run: would delete"), 1)
        self.assertIn("| Repository | 4 | 4096 |", summary)
        self.assertIn("| Master compiler caches | 1 | 1024 |", summary)
        self.assertIn("| PR vcpkg | 2 | 2048 |", summary)
        self.assertIn("1 observed, 1 unknown", summary)

    def test_should_stop_before_deletion_on_invalid_limit_or_partial_inventory(self):
        """An API error after a page of results must prevent all deletions."""
        for options in (dict(keep=0), dict(keep=-1), dict(api_status=1)):
            with self.subTest(options=options):
                result, ids, _ = cleanup([entry(1, PR)], **options)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(ids, [])
