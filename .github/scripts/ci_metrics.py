"""Summarize one Linux matrix job. Keep logs, environment values and test output out of artifacts."""

import json
import os
import re
import shutil
from collections import Counter
from datetime import datetime
from pathlib import Path


def read(path, parse=int):
    """Keep absent or malformed observations distinct from measured zeroes."""
    try:
        return parse(path.read_text(encoding="utf-8", errors="replace"))
    except (OSError, ValueError, KeyError, TypeError, OverflowError):
        return None


def ccache(text):
    """Select ccache --print-stats counters, independent of the archive restore result."""
    counters = dict(line.split() for line in text.splitlines() if len(line.split()) == 2)
    hits = int(counters["direct_cache_hit"]) + int(counters["preprocessed_cache_hit"])
    misses = int(counters["cache_miss"])
    size = counters.get("cache_size_kibibyte")
    return {"hits": hits, "misses": misses, "size_kib": int(size) if size else None}


def vcpkg(text):
    """Count observed source builds and binary restores in the manifest install log."""
    restored = re.findall(r"^Restored (\d+) package\(s\) from ", text, re.M)
    built = re.findall(r"^Building \S+:\S+", text, re.M)
    elapsed = re.search(
        r"^(?:All requested installations completed successfully in|Total install time): "
        r"([\d.]+) (us|ms|s|min|h)\b", text, re.M
    )
    scale = {"us": 1e-6, "ms": .001, "s": 1, "min": 60, "h": 3600}
    return {
        "restored": sum(map(int, restored)) if restored else None,
        "built": len(built) if built or (restored and elapsed) else None,
        "seconds": float(elapsed[1]) * scale[elapsed[2]] if elapsed else None,
    }


def tests(text):
    """Accept only a complete CTest transcript whose case counts agree with its summary."""
    cases = re.findall(
        r"^ *(\d+)/(\d+) Test +#\d+: (.+?) \.{2,} *"
        r"(Passed|\*\*\*Skipped|\*\*\*Not Run \(Disabled\)|\*\*\*Failed|\*\*\*Exception:|\*\*\*Timeout|\*\*\*Not Run)"
        r"[^\n]*? +(\d+\.\d+) sec *$", text, re.M
    )
    if not cases or any(int(row[0]) != i or int(row[1]) != len(cases) for i, row in enumerate(cases, 1)):
        return None
    statuses = Counter(row[3] for row in cases)
    # CTest excludes disabled cases from its total, but includes runtime skips.
    disabled = statuses["***Not Run (Disabled)"]
    total = len(cases) - disabled
    failed = total - statuses["Passed"] - statuses["***Skipped"]
    summaries = re.findall(r"^\d+% tests passed, (\d+) tests failed out of (\d+)$", text, re.M)
    if summaries != [(str(failed), str(total))]:
        return None
    durations = [(float(seconds), name) for _, _, name, _, seconds in cases]
    return {
        "selected": len(cases), "passed": statuses["Passed"], "failed": failed,
        "skipped": statuses["***Skipped"], "disabled": disabled, "timeouts": statuses["***Timeout"],
        "slowest": [
            {"name": name, "seconds": seconds} for seconds, name in sorted(durations, reverse=True)[:5]
        ],
    }


def timing(text, platform):
    """Use the current attempt's unique matrix job, excluding skipped or unfinished steps."""
    data = json.loads(text)
    jobs = [job for job in data["jobs"] if job["name"] == f"Build, test, and package ({platform})"]
    if len(jobs) != 1 or len(data["jobs"]) != data["total_count"]:
        return None
    job = jobs[0]

    def seconds(start, end):
        """Compute elapsed seconds from Actions UTC timestamps."""
        start_time = datetime.fromisoformat(start.replace("Z", "+00:00"))
        end_time = datetime.fromisoformat(end.replace("Z", "+00:00"))
        return int((end_time - start_time).total_seconds())

    phases = {
        "Build": "build",
        "Run Parallel Tests": "parallel",
        "Run Sharded NP/LR Tests": "sharded",
        "Build packages": "package",
        "Install base package": "install",
        "Assemble release package set (tgz + deb + rpm, base + dev)": "assemble",
    }
    result = {"queue": seconds(job["created_at"], job["started_at"])}
    for step in job["steps"]:
        if (step["name"] in phases and step.get("started_at") and step.get("completed_at")
                and step["conclusion"] != "skipped"):
            result[phases[step["name"]]] = seconds(step["started_at"], step["completed_at"])
    return result


def main():
    """Write a small allowlisted report and a human-readable job summary."""
    temp = Path(os.environ["RUNNER_TEMP"])
    platform = os.environ["PLATFORM"]
    restore = {"true": "exact", "false": "partial", "miss": "miss"}
    report = {
        "sha": os.environ["GITHUB_SHA"], "run_id": os.environ["GITHUB_RUN_ID"],
        "attempt": int(os.environ["GITHUB_RUN_ATTEMPT"]), "event": os.environ["GITHUB_EVENT_NAME"],
        "platform": platform, "result": os.environ["RESULT"],
        "cpus": len(os.sched_getaffinity(0)) if hasattr(os, "sched_getaffinity") else os.cpu_count(),
        "memory_bytes": os.sysconf("SC_PHYS_PAGES") * os.sysconf("SC_PAGE_SIZE"),
        "cgroup_peak_bytes": read(Path("/sys/fs/cgroup/memory.peak")),
        "disk_free_bytes": shutil.disk_usage(".").free,
        "restores": {k: restore.get(os.environ.get(k.upper() + "_RESTORE"), "unknown")
                     for k in ("ccache", "vcpkg", "ctest")},
        "compiler": read(temp / "ccache-stats", ccache),
        "vcpkg": read(Path("build/vcpkg-manifest-install.log"), vcpkg),
        "step_seconds": read(temp / "jobs.json", lambda text: timing(text, platform)),
        "tests": {phase: read(temp / f"{phase}.log", tests) for phase in ("parallel", "sharded")},
    }
    times = read(temp / "cmake-times", lambda text: list(map(int, text.split())))
    if times and len(times) == 2:
        report["configure_seconds"], report["compile_seconds"] = times
    (temp / "ci-metrics.json").write_text(json.dumps(report, indent=2) + "\n")
    with open(os.environ["GITHUB_STEP_SUMMARY"], "a") as summary:
        print(f"### Linux CI · {platform} · {report['result']}\n", file=summary)
        print("Cache restores · " + ", ".join(f"{k} {v}" for k, v in report["restores"].items()), file=summary)
        if report["compiler"]:
            print("\nCompiler · {hits} hits, {misses} misses".format(**report["compiler"]), file=summary)
        if report.get("compile_seconds") is not None:
            print("\nCMake · {configure_seconds}s configure, {compile_seconds}s build".format(**report), file=summary)
        for phase, counts in report["tests"].items():
            result = ("{passed}/{selected} passed, {failed} failed ({timeouts} timed out), "
                      "{skipped} skipped, {disabled} disabled").format(**counts) if counts else "no report"
            print(f"\n{phase} · {result}", file=summary)


if __name__ == "__main__":
    main()
