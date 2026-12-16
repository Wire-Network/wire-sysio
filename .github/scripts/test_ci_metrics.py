"""Exercise Linux metrics with local fixtures only."""

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

import ci_metrics


class MetricsTests(unittest.TestCase):
    """Missing telemetry must stay distinguishable from a zero observation."""

    def test_should_separate_archive_restore_from_compiler_hits(self):
        """Build a report without the Actions API or a second test invocation."""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "ccache-stats").write_text(
                "direct_cache_hit 3\npreprocessed_cache_hit 2\ncache_miss 5\ncache_size_kibibyte 100\n"
            )
            (root / "cmake-times").write_text("12 34\n")
            (root / "jobs.json").write_text("truncated")
            (root / "parallel.xml").write_text(
                '<testsuite tests="5">'
                '<testcase status="run" name="ok" time="1"><system-out>PRIVATE</system-out></testcase>'
                '<testcase status="notrun" name="skip" time="0"><skipped/></testcase>'
                '<testcase status="disabled" name="off" time="0"/>'
                '<testcase status="fail" name="bad" time="3"><failure message="Failed"/></testcase>'
                '<testcase status="fail" name="slow" time="9"><failure message="Timeout"/></testcase>'
                '</testsuite>'
            )
            env = {
                "RUNNER_TEMP": directory, "GITHUB_STEP_SUMMARY": str(root / "summary"),
                "PLATFORM": "gcc", "RESULT": "failure", "GITHUB_SHA": "abc",
                "GITHUB_RUN_ATTEMPT": "2", "GITHUB_RUN_ID": "99", "GITHUB_EVENT_NAME": "push",
                "CCACHE_RESTORE": "false", "VCPKG_RESTORE": "true", "CTEST_RESTORE": "miss",
                "UNRELATED": "PRIVATE",
            }
            subprocess.run([sys.executable, ci_metrics.__file__], env=env, cwd=root, check=True)
            artifact = (root / "ci-metrics.json").read_text()
            summary = (root / "summary").read_text()
        self.assertNotIn("PRIVATE", artifact + summary)
        data = json.loads(artifact)
        self.assertEqual(data["result"], "failure")
        self.assertEqual(data["restores"], {"ccache": "partial", "vcpkg": "exact", "ctest": "miss"})
        self.assertEqual(data["compiler"], {"hits": 5, "misses": 5, "size_kib": 100})
        self.assertEqual([data["configure_seconds"], data["compile_seconds"]], [12, 34])
        self.assertIsNone(data["step_seconds"])
        self.assertIsNone(data["vcpkg"])
        self.assertIsNone(data["tests"]["sharded"])
        counts = data["tests"]["parallel"]
        self.assertEqual(counts.pop("slowest")[0], {"name": "slow", "seconds": 9})
        self.assertEqual(counts, dict(selected=5, passed=1, failed=2, timeouts=1, skipped=1, disabled=1))
        self.assertIn("2 failed (1 timed out)", summary)

    def test_should_distinguish_vcpkg_builds_from_binary_restores(self):
        """Count installed packages separately and normalize vcpkg durations."""
        hot = "Restored 53 package(s) from cache\nAll requested installations completed successfully in: 1.1 s"
        cold = ("Restored 0 package(s) from cache\nBuilding foo:x64-linux-release...\n"
                "All requested installations completed successfully in: 23 min")
        self.assertEqual(ci_metrics.vcpkg(hot), dict(restored=53, built=0, seconds=1.1))
        self.assertEqual(ci_metrics.vcpkg(cold), dict(restored=0, built=1, seconds=1380))
        self.assertIsNone(ci_metrics.vcpkg("error")["built"])

    def test_should_ignore_skipped_and_unfinished_steps_and_incomplete_pages(self):
        """Only completed steps of the matching matrix job have a duration."""
        start, end = "2026-01-01T00:00:01Z", "2026-01-01T00:00:08Z"
        step = dict(name="Run Parallel Tests", started_at=start, completed_at=end, conclusion="failure")
        job = dict(name="Build, test, and package (gcc)", created_at=start, started_at=end,
                   steps=[step, dict(step, name="Build", completed_at=None),
                          dict(step, name="Run Sharded NP/LR Tests", conclusion="skipped")])
        page = dict(jobs=[job], total_count=1)
        self.assertEqual(ci_metrics.timing(json.dumps(page), "gcc"), {"queue": 7, "parallel": 7})
        self.assertIsNone(ci_metrics.timing(json.dumps(page), "asan"))
        self.assertIsNone(ci_metrics.timing(json.dumps(dict(page, total_count=2)), "gcc"))

    def test_should_reject_incomplete_test_counts(self):
        """A truncated suite cannot prove a green test run."""
        self.assertIsNone(ci_metrics.tests('<testsuite tests="1"/>'))
