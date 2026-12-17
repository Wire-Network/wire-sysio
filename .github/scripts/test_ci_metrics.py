"""Exercise Linux metrics with local fixtures only."""

import json
import os
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

import ci_metrics


def step_script(name):
    """Read one Linux workflow shell block for offline checks."""
    workflow = Path(__file__).resolve().parents[1] / "workflows/linux_amd64_build.yaml"
    block = workflow.read_text().split(f"      - name: {name}\n", 1)[1].split("\n      - ", 1)[0]
    return textwrap.dedent(block.split("        run: |\n", 1)[1])


class WorkflowTests(unittest.TestCase):
    """Exercise the Linux workflow commands in isolated directories."""

    def test_should_send_build_metrics_to_the_container_temp_directory(self):
        """The runner host path is unavailable inside the build container."""
        script = step_script("Build").replace("${{ matrix.build_jobs }}", "2")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            temp = root / "container temp"
            temp.mkdir()
            scripts = root / ".github/scripts"
            scripts.mkdir(parents=True)
            (scripts / "build-sysio.sh").write_text('echo "5 15" > "$SYSIO_METRICS_DIR/cmake-times"\n')
            (root / "chown").symlink_to("/usr/bin/true")
            env = {"PATH": directory + os.pathsep + os.environ["PATH"],
                   "RUNNER_TEMP": str(temp), "SYSIO_METRICS_DIR": str(root / "host")}
            subprocess.run(["bash", "-e", "-c", script], cwd=root, env=env, check=True)
            self.assertEqual((temp / "cmake-times").read_text(), "5 15\n")

    def test_should_preserve_ctest_exit_status_even_when_capture_is_unwritable(self):
        """Exercise success and failure without a second attempt or a writable report requirement."""
        for step, phase in (("Run Parallel Tests", "parallel"), ("Run Sharded NP/LR Tests", "sharded")):
            script = step_script(step)
            for writable in (True, False):
                for failure in (True, False):
                    with self.subTest(phase=phase, writable=writable, failure=failure):
                        self.check_phase(script, phase, writable, failure)

    def check_phase(self, script, phase, writable, failure):
        """A file in place of RUNNER_TEMP rejects writes even for a privileged container."""
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            build = root / "build"
            build.mkdir()
            temp = root / "reports"
            if writable:
                temp.mkdir()
            else:
                temp.touch()
            (build / "CTestTestfile.cmake").write_text(
                f'add_test(parallel "sh" "-c" "echo parallel >> calls; exit {int(failure)}")\n'
                f'add_test(sharded "sh" "-c" "echo sharded >> calls; exit {int(failure)}")\n'
                'set_tests_properties(sharded PROPERTIES LABELS "long_running_tests")\n'
            )
            result = subprocess.run(
                ["bash", "-eo", "pipefail", "-c", script], cwd=root, capture_output=True, text=True,
                env={"PATH": os.environ["PATH"], "RUNNER_TEMP": str(temp)},
            )
            self.assertEqual(result.returncode, 8 if failure else 0, result.stdout + result.stderr)
            self.assertEqual((build / "calls").read_text().splitlines(), [phase])
            if writable:
                counts = ci_metrics.tests((temp / f"{phase}.log").read_text())
                self.assertEqual(counts["failed"], int(failure))
                self.assertEqual(counts["passed"], int(not failure))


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
            (root / "parallel.log").write_text(
                "1/5 Test #3: off ........***Not Run (Disabled)   0.00 sec\n"
                "2/5 Test #1: ok .........   Passed    1.00 sec\n"
                "3/5 Test #2: bad ........***Failed    3.00 sec\nPRIVATE\n"
                "4/5 Test #4: skip .......***Skipped   0.00 sec\n"
                "5/5 Test #5: slow .......***Timeout   9.00 sec\n"
                "50% tests passed, 2 tests failed out of 4\n"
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
        case = "1/2 Test #1: ok ....   Passed    0.01 sec\n"
        summary = "100% tests passed, 0 tests failed out of 2\n"
        self.assertIsNone(ci_metrics.tests(case + summary))
        self.assertIsNone(ci_metrics.tests(case + case + summary))
        self.assertIsNone(ci_metrics.tests(case.replace("1/2", "1/1")))
        self.assertIsNone(ci_metrics.tests(case + "2/2 Test #2: bad ....***Failed   0.02 sec\n" + summary))

    def test_should_count_exceptions_and_unexpected_non_execution_as_failures(self):
        """Only explicit skips and disabled cases may be excluded from the failure count."""
        counts = ci_metrics.tests(
            "1/2 Test #1: crash ....***Exception: SegFault   0.10 sec\n"
            "2/2 Test #2: missing ..***Not Run   0.00 sec\n"
            "0% tests passed, 2 tests failed out of 2\n"
        )
        self.assertEqual(counts["failed"], 2)
        self.assertEqual(counts["skipped"], 0)
