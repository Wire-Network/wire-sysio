# Linux CI performance

Use the matrix job summary to spot expensive builds. Each completed, uncancelled
job also attempts to publish `linux-ci-metrics-<platform>-<attempt>` for seven days.
The artifact contains only `ci-metrics.json`. Raw test output, job metadata and
install logs stay out of it. Existing failure diagnostics are unchanged.

Compare like platforms, events and attempts. Use the report to check whether a
cache change reduces compilation time while the same tests still run.

- `restores` describes the GitHub archive match. Check actual compiler reuse with
  `compiler.hits / (compiler.hits + compiler.misses)` when the denominator is positive.
  A partial archive restore can still supply most compiled objects.
- `step_seconds` comes from the current Actions attempt. Queue time precedes job
  start. Build time includes setup, configuration and compilation. vcpkg's
  reported install time is part of configuration. Avoid adding overlapping times.
- `tests` separates parallel and sharded CTest results. Timeouts are included in
  failures. Compare selected counts and outcomes within each phase. The slowest
  five cases help explain changes in elapsed time. Each step copies CTest stdout
  with `tee` and returns CTest's own exit status even if the copy fails. The
  report omits counts when the case list is incomplete or disagrees with CTest's
  summary. Keep JUnit generation out of the required commands because a failed
  report write can mask a test failure.
- CPU affinity, physical memory, cgroup peak and free workspace disk describe
  the runner environment. A cgroup peak can include other processes.

Missing fields, `null` and `unknown` indicate unavailable observations. A missing
sharded report is expected on ASan. Use the original step results to determine
success. Reporting is best effort and never retries a build or test.
