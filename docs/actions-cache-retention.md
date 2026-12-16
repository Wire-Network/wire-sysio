# Actions cache retention

Linux and macOS PRs restore shared compiler caches. Non-PR jobs save a new
compiler archive after successful compilation on an exact-key miss. A later test
failure still fails the job and leaves the completed compilation reusable.
Cancelled jobs and incomplete builds skip that save.

[Actions cache cleanup](../.github/workflows/actions_cache_cleanup.yaml) runs
daily. It drops PR-scoped compiler archives and keeps up to two other archives
per platform by default. The newest `master` archive gets the first slot when
available. Last access determines the remaining slots. The cleanup leaves
vcpkg binaries and CTest scheduling data alone.

Use `dry_run=true` to inspect eligible entries without deletion. The summary
shows the inventory before cleanup. A PR vcpkg cache accessed over a minute
after creation suggests reuse. Only surviving entries are visible and access
alone cannot establish how many packages were restored.

## Checking capacity

GitHub can evict entries before the next cleanup. Review the
[repository cache size eviction limit](https://docs.github.com/en/repositories/managing-your-repositorys-settings-and-features/enabling-features-for-your-repository/managing-github-actions-settings-for-a-repository#configuring-cache-settings-for-your-repository)
if active platforms keep losing their shared archives. For a capacity trial,
record the old limit, leave retention unchanged and compare two weeks of
like-for-like builds. Track archive misses, compiler hits, build duration and
[storage cost](https://docs.github.com/en/billing/concepts/product-billing/github-actions).
Restore the previous limit if the extra storage fails to reduce total cost.
