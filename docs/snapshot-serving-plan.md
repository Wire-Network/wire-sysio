# Snapshot Serving Implementation Plan

## Overview

This plan covers the implementation of a snapshot distribution system with on-chain attestation. Snapshots are generated deterministically by node operators, served via HTTP, and verified against on-chain records after an auto-fetching node syncs to head.

---

## Goals

- Allow new nodes to bootstrap quickly from a verified snapshot rather than replaying all blocks
- Ensure snapshot authenticity via on-chain attestation from a quorum of top-ranked producers
- Deterministic snapshot generation so all providers produce identical root hashes for the same block
- Provide a simple HTTP endpoint for snapshot + peer list discovery
- Strictly verify auto-fetched snapshots against on-chain attestation while preserving manual `--snapshot` as an operator-trusted escape hatch

---

## Phase 1 — Deterministic Snapshot Format (COMPLETE)

**Status:** Implemented in `feature/snapshot-v2`. See `docs/snapshot-benchmarks.md` for full design evolution and benchmark results.

### What Was Built

A new binary snapshot format (`v1`) with **sequential writes** and **buffered inline BLAKE3 hashing**. Every snapshot node that writes a snapshot at the same block produces an identical file with an identical root hash.

**File format:**

```
[Header]  (8 bytes)
  magic:        uint32_t  (0x57495245 "WIRE")
  version:      uint32_t  (1)

[Section Data]
  section 0 raw packed rows
  section 1 raw packed rows
  ...

[Section Index]  (sorted by section name)
  name:         null-terminated string
  data_offset:  uint64_t
  data_size:    uint64_t
  row_count:    uint64_t
  hash:         char[32]  (BLAKE3 per-section hash)

[Footer]  (44 bytes)
  num_sections: uint32_t
  root_hash:    char[32]  (BLAKE3 of each section's name, row count and hash, in name order)
  index_offset: uint64_t
```

**Key implementation details:**

- **Writer (`threaded_snapshot_writer`):** Sequential single-threaded writes through a custom `hashing_streambuf` (1 MB buffer) that computes per-section BLAKE3 hashes inline. Section index written at end of file, enabling single-pass writes. Root hash computed over each section's name, row count and hash, in name order.
- **Reader (`threaded_snapshot_reader`):** Memory-mapped file. Reads footer to locate section index, then uses indexed lookup for O(num_sections) section access. Supports concurrent reads from multiple threads via thread-local datastream state. `madvise(MADV_DONTNEED)` releases pages after reading each section.
- **Integrity hash writer (`integrity_hash_snapshot_writer`):** Computes the same root hash as a full snapshot write but with no file I/O. Used for periodic verification.
- **BLAKE3 library:** Uses the standalone `blake3` library from vcpkg. Internal 64 KB buffer in `blake3_encoder` coalesces small writes.
- **Opening / `validate()` separation:** Opening a snapshot parses the header, footer, and section index, and checks the index against the root hash. `validate()` re-hashes the data of all sections from the memory map, once per reader.

**Design decisions (explored and rejected alternatives):**

| Approach | Why Rejected |
|----------|-------------|
| Parallel writes with temp files | Extra I/O pass to assemble final file negates parallelism gains |
| Sharded contract tables | Chainbase inserts must be sequential per index type; no read benefit |
| Post-write parallel SHA-256 hash | SHA-256 too slow; ~20s overhead vs near-zero for inline BLAKE3 |
| Unbuffered inline BLAKE3 | Per-call overhead on tiny `fc::raw::pack` writes (1-8 bytes) |

**Performance (33 GB realistic EOS mainnet distribution, release build):**

| | Integrity Hash | Write | Read |
|---|---|---|---|
| **Spring (no hash)** | — | 70.0s (476 MB/s) | 254.4s (131 MB/s) |
| **Wire (inline BLAKE3)** | 34.1s | 63.3s (527 MB/s) | 226.4s (148 MB/s) |

Wire writes are 10% faster than Spring's no-hash baseline (buffer consolidation compensates for BLAKE3 cost). Reads are 11% faster (indexed section lookup eliminates linear scan).

---

## Phase 2 — On-Chain Snapshot Attestation (IMPLEMENTED)

**Status:** Implemented in `feature/snapshot-serving`. Contract actions in `sysio.system`, nodeop integration in `producer_plugin` and `chain_plugin`.

### Approach: On-Chain Voting Contract

Rather than building a parallel BLS signing and P2P voting layer, snapshot attestation uses a simple on-chain voting contract. Any producer in the top 30 can vote, with no registration: a provider node holding only the producer's `snapshot` permission key computes snapshot hashes and votes on-chain. Once a quorum of producers agree on a hash for a given block, the record is marked as attested.

This approach was chosen over BLS aggregate signatures because:
- No new P2P message types or vote accumulation logic needed
- No requirement for BLS key sharing between producer and snapshot nodes
- Producers opt in — not all need to run snapshot infrastructure
- Uses existing transaction/action infrastructure entirely
- The trust assumption is a quorum of producers that each held a top-30 rank position when it voted

### System Contract Actions (in `sysio.system`)

Actions are implemented as a sub-contract class (`snapshot_attest`) following the `peer_keys` pattern — separate header and source file, dispatched via `EXTRA_DISPATCH` in CMakeLists.txt.

**Files:**
- `contracts/sysio.system/include/sysio.system/snapshot_attest.hpp`
- `contracts/sysio.system/src/snapshot_attest.cpp`

**Actions:**

```
votesnaphash(producer, block_id, snapshot_hash)  // producer auth, normally producer@snapshot
setsnpcfg(min_providers, block_spacing)   // sysio auth — set K and initialize cadence
getsnaphash(block_num)                    // read-only — returns attested record
```

**Tables (all scoped to `sysio`):**

| Table | Primary Key | Description |
|-------|------------|-------------|
| `snapconfig` | singleton | `{ min_providers, block_spacing }` |
| `snapvotes` | auto-increment `id` | `{ id, block_num, block_id, snapshot_hash, voters[] }` + `byblocknum` secondary |
| `snaprecords` | `block_num` | `{ block_num, block_id, snapshot_hash, attested_at_block }` |

**Who can vote:**
- Any producer holding one of the first 30 positions can vote; there is no registration. Rank is position in a walk that tests `is_schedulable_at_live_minimum`, so an active producer row, an ACTIVE `OPERATOR_TYPE_PRODUCER` row in sysio.opreg whose bond clears the live collateral minimum (bootstrapped exempt) and an active finalizer key are all required. The rank is read on every vote, so a raised minimum moves the band at once rather than when the rescore sweep arrives.
- The provider node signs as `producer@snapshot`, a permission linked to `votesnaphash` only. Rotating that key is a native `updateauth` and needs no contract call. Revoking a compromised key means replacing it and removing the vote link in one transaction, signed with authority that satisfies the link's current requirement, then deleting any permission created under `snapshot` and restoring the link: the `snapshot` permission can create those and move the vote link onto them or onto `owner`. sysio sponsors the permission's RAM, as for any account's permissions up to its sponsorship allowance.
**Voting:**
- The contract accepts only positive block heights divisible by configured `block_spacing`, matching the automatic provider schedule; manual/on-demand heights are rejected. The cadence is based on block number, never elapsed slots or time.
- Votes accumulate per `(block_num, block_id, snapshot_hash)` tuple. A producer can vote at multiple scheduled heights but cannot equivocate at one height, and exact retries of a pending tuple are idempotent while the producer can still vote (a retry of a finalized tuple is a no-op while its height remains eligible under the current cadence). A raised collateral minimum applies at the next vote.
- Producer and configuration churn never retracts an accepted vote.
**Attestation threshold:**
- `min_providers` is the fixed governance-set K required for every tuple.
- It defaults to zero, disabling voting until governance configures it in the range 1..30.
- K does not scale with the number of producers that vote. Configuration changes apply to pending heights, and an exact retry from a producer that can still vote can finalize a tuple that already meets a lowered K.
**Snapshot cadence:**
- `block_spacing` accepts every positive uint32 interval, with a 25,000-block default.
- Governance may change spacing at any time. Nodes read the two-uint32 KV row once at startup and must restart to adopt changes. Small intervals are for tests; production should use much larger values to avoid excessive snapshot overhead. Grace is `floor(min(block_spacing, 25000) / 2)` blocks, never more than 12,500 blocks.
**Storage:**
- `snap_vote` stores each competing tuple and its monotonic producer voters. Votes remain at every scheduled height until finalization.
- When one tuple reaches quorum, the contract writes `snap_record { block_num, block_id, snapshot_hash, attested_at_block }` and purges pending tuples through that height.
- Once a height has a final record, a conflicting block ID or hash raises disagreement error 9001.
- Only scheduled heights can create rows. Record frequency follows the configured cadence and compact records keep long-term storage bounded in practice.
### Snapshot Provider Node

A snapshot provider is a syncing node (not a producer, not a finalizer) that:
1. Generates snapshots at exact multiples of the network's configured `block_spacing`
2. Computes the deterministic BLAKE3 root hash
3. Submits `votesnaphash` transactions to the chain
4. Optionally serves snapshots over HTTP (Phase 3)

**Config:**

```ini
snapshot-producer-name = <account>    # enables snapshot provider mode + hash voting
```

When `snapshot-producer-name` is set:
- Startup creates or reuses the exact automatic request shape for its cached `block_spacing` (25,000 if no row exists), removing provider-owned requests with different spacing or bounds. An interval above half the uint32 height range cannot repeat, so it logs a diagnostic and leaves automatic scheduling disabled. Manual requests are preserved; there is no per-irreversible-block cadence refresh.
- On each finalized scheduled snapshot, a `votesnaphash` transaction is automatically submitted; unscheduled manual snapshots are not voted.
- If the contract returns a disagreement error (hash mismatch with attested record), the node logs a fatal error and shuts down.

Role exclusivity is enforced at startup: `snapshot-producer-name` cannot be used alongside `producer-name`.

### Snapshot Verification on Load

When a node starts with `--snapshot-endpoint`, it captures the auto-fetched snapshot's block number, block ID, and BLAKE3 root hash. Before replay, it validates the required ABI schemas and checks enabled state and cadence directly in the loaded snapshot. After replay, it captures the resulting startup configuration for the running node. Configuration and cadence rejections tell the operator to delete the loaded chain state before restarting without `--snapshot-endpoint`. Once the node syncs and LIB advances past the snapshot block, it verifies the tuple against the one the finalizing `votesnaphash` returned, taken from the blocks it executes (see `docs/snapshot-attestation.md`, section 4):

- **Invalid system ABI or missing/incompatible table schemas or vote result type:** Fatal startup error before replay.
- **Retained reversible blocks:** Fatal startup error before download.
- **Disabled or invalid startup configuration/cadence:** Fatal error before startup completes.
- **No irreversible attested tuple after sync and grace:** Fatal error.
- **Block ID and hash match:** Success — snapshot integrity confirmed.
- **Block ID or hash mismatch:** Fatal error; node shuts down.

Manual `--snapshot` bypasses the attestation ABI, enabled-state, and post-sync verification requirements because the operator explicitly selected and trusts that file. The shared post-replay startup read still validates any existing cadence configuration.

### Exit Criteria

- ✅ Contract actions implemented and tested
- ✅ Multiple top-ranked producers compute hashes and vote
- ✅ Attestation record created when quorum reached
- ✅ Auto-fetching node verifies the snapshot block ID and hash after syncing
- ✅ C++ covers scheduled fixed-K voting, attestation-record persistence, snapshot round trips,
  strict auto-fetch policy, and the trusted manual-snapshot bypass; wall-clock integration covers
  manual-height rejection and a ranked producer's vote

---

## Phase 3 — HTTP Snapshot Server (IMPLEMENTED)

**Status:** Implemented in `feature/snapshot-endpoint`. New `snapshot_api_plugin` with HTTP file serving extensions.

### Architecture

A new `snapshot_api_plugin` (separate from the existing `producer_api_plugin`) provides public read-only endpoints for snapshot discovery and download. A new `snapshot_ro` API category (`1 << 11`) allows operators to expose these endpoints publicly via `--http-category-address` while keeping the admin `snapshot` category private or loopback-only.

**Key design decisions:**

| Decision | Rationale |
|----------|-----------|
| Serve uncompressed via `file_body` (sendfile) | Zero-copy kernel sendfile maximizes throughput; compression breaks Range headers |
| No custom download rate limiting | HTTP plugin's existing `max_bytes_in_flight` and `max_requests_in_flight` provide sufficient back-pressure; operators use reverse proxies for finer control |
| POST with JSON body (not GET with path params) | Consistent with existing API pattern; avoids modifying HTTP dispatcher's exact-match routing |
| Separate plugin from `producer_api_plugin` | Public-facing vs operator-only separation; different API categories and trust models |

### Files

**New:**
- `plugins/snapshot_api_plugin/CMakeLists.txt`
- `plugins/snapshot_api_plugin/include/sysio/snapshot_api_plugin/snapshot_api_plugin.hpp`
- `plugins/snapshot_api_plugin/src/snapshot_api_plugin.cpp`
- `plugins/http_plugin/include/sysio/http_plugin/abstract_conn_fwd.hpp` — forward declaration header for `sysio::detail::abstract_conn` (avoids `sysio::detail` vs `sysio::chain::detail` namespace ambiguity)

**Modified:**
- `plugins/http_plugin/include/sysio/http_plugin/api_category.hpp` — added `snapshot_ro = 1 << 11`
- `plugins/http_plugin/include/sysio/http_plugin/common.hpp` — added `send_file_response()` and `get_request_header()` virtual methods to `abstract_conn`
- `plugins/http_plugin/include/sysio/http_plugin/http_plugin.hpp` — added `raw_url_handler` type and `add_raw_handler()` method
- `plugins/http_plugin/include/sysio/http_plugin/beast_http_session.hpp` — implemented `send_file_response()` using Beast's `http::file_body` with Range support
- `plugins/http_plugin/src/http_plugin.cpp` — `snapshot_ro` in category maps, `add_raw_handler()` implementation
- `libraries/chain/include/sysio/chain/snapshot_scheduler.hpp` — changed single callback to vector (`add_snapshot_finalized_callback`)
- `libraries/chain/snapshot_scheduler.cpp` — iterate callback vector
- `plugins/producer_plugin/include/sysio/producer_plugin/producer_plugin.hpp` — added `add_snapshot_finalized_callback()` and `get_snapshots_dir()`
- `plugins/producer_plugin/src/producer_plugin.cpp` — implemented new public methods
- `plugins/CMakeLists.txt` — added `add_subdirectory(snapshot_api_plugin)`
- `cmake/chain-tools.cmake` — added `snapshot_api_plugin` to link libraries
- `programs/nodeop/main.cpp` — registered `snapshot_api_plugin`

### Endpoints

All endpoints use `api_category::snapshot_ro` and are registered during `plugin_startup()`.

| Endpoint | Registration | Request | Response |
|----------|-------------|---------|----------|
| `POST /v1/snapshot/latest` | `add_raw_handler` (chain reads use the read-only queue) | no params | newest irreversibly attested on-disk metadata, regardless of startup quorum or later cadence changes; 404 if absent; 503 if discovery is unavailable |
| `POST /v1/snapshot/by_block` | `add_api` (read_only queue) | `{ block_num: N }` | matching catalog metadata, or 404 |
| `POST /v1/snapshot/download` | `add_raw_handler` | `{ block_num: N }` | Binary file for a servable entry, with `Content-Disposition: attachment`; supports `Range` (206 Partial Content) |

### Implementation Details

- **Snapshot catalog:** `std::shared_mutex`-protected `std::map<uint32_t, snapshot_entry>` mapping block_num → metadata (block_num, block_id, block_time, root_hash, file_path, file_size).
- **Catalog init:** On startup, scans `snapshots_dir` for `snapshot-*.bin` files. Opens each file with `threaded_snapshot_reader` (checks the section index against the root hash, does not hash the section data) and uses `snapshot_info()` to extract block metadata. A file that cannot be opened or read is skipped.
- **Catalog update:** Registers callback via `producer_plugin::add_snapshot_finalized_callback()`. New snapshots are automatically added to the catalog when finalized.
- **File serving:** The download endpoint uses `conn->send_file_response()` which delegates to Beast's `http::file_body` for zero-copy file transfer. Range headers are parsed for resumable downloads.
- **Raw handler pattern:** `add_raw_handler()` receives the `abstract_conn_ptr` directly (bypassing the `url_response_callback` layer) to support binary/file responses.

### `/v1/snapshot/peers` — Deferred

The peers endpoint is a separate feature and was not implemented in this phase.

---

## Phase 4 — Bootstrap from Snapshot Endpoint (IMPLEMENTED)

**Status:** Implemented in `feature/snapshot-endpoint`. Bootstrap logic in `chain_plugin`, download support in `fc::http_client`.

### Configuration

The endpoint is CLI-only because bootstrap is a single-use operation:

```
--snapshot-endpoint URL    Fetch snapshot from URL and bootstrap.
                           URL formats:
                             https://snap.example.com          → fetches latest
                             https://snap.example.com/50000    → fetches block 50000
```

Snapshot bootstrap is an attended operation against an operator-selected endpoint. It reports connection/request phases
and, every five seconds during transfer, downloaded bytes, percentage, rate, and ETA when `Content-Length` is available.
SIGINT cancels pending resolver or socket work and retains atomic temporary-file cleanup. The existing
`chain-state-db-size-mb` setting bounds both fixed-length and chunked response bodies. No snapshot-specific resource
options are added.

The block number is encoded as a trailing path component of the URL. If the last path segment is a decimal number, it's treated as a specific block request (POST to `/v1/snapshot/by_block`); otherwise POST to `/v1/snapshot/latest`.

### Files

**Modified:**
- `libraries/libfc/include/fc/network/http/http_client.hpp` — added `post_to_file()` method
- `libraries/libfc/src/network/http/http_client.cpp` — implemented `post_to_file()` (POST with JSON body, write binary response to temp file, rename on completion)
- `plugins/chain_plugin/src/chain_plugin.cpp` — `--snapshot-endpoint` option, bootstrap flow, strict attestation verification

### Bootstrap Flow (in `chain_plugin::plugin_initialize`)

1. **Mutual exclusion:** `--snapshot-endpoint` is incompatible with `--snapshot` (error if both set).
2. **Existing data check:** If chain data exists (`shared_memory.bin` / `chain_head.dat`), error with message:
   ```
   Cannot bootstrap from snapshot endpoint with existing chain data.
   Rerun with --delete-all-blocks --snapshot-endpoint URL to remove
   existing blocks and state before bootstrapping.
   ```
   This works naturally with `--delete-all-blocks` which clears state before snapshot handling.
3. **Fetch metadata:** POST to `/v1/snapshot/latest` or `/v1/snapshot/by_block` depending on URL format.
   A by-block response must identify exactly the block requested in the URL.
4. **Download snapshot:** Uses bounded `fc::http_client::post_to_file()` streaming to POST to
   `/v1/snapshot/download`, enforce size and disk-headroom bounds, and atomically save the response to the local
   snapshots directory.
5. **Snapshot identity and root verification:** Opening the file checks its section index against the root hash in the footer, which must equal the advertised `root_hash`. These checks read only metadata. It then validates the section data (re-hashing all sections) before any state is created, and startup loads it through the same reader, so the file is hashed once. A file that fails any of these checks is deleted. The loaded head must equal the advertised block.
6. **Configuration and cadence check:** Before replay, validate table schemas, read `{ min_providers, block_spacing }` directly from KV, require enabled state and positive spacing, and classify the loaded height against that snapshot's value. After replay, read the resulting running-node startup value once. Catch up any deferred irreversible attestation verification before startup completes; continue verification while syncing if needed.
7. **Continue normal loading:** Sets `snapshot_path` to downloaded file and `snapshot_auto_fetched = true`. No `--genesis-json` needed — snapshot contains genesis.

The bootstrap logic is encapsulated in `chain_plugin_impl::fetch_snapshot_from_endpoint()`.

### Strict Attestation Verification

Only auto-fetched snapshots pass through the strict pre-replay and post-sync attestation gates.
Manual `--snapshot` is the operator-trusted escape hatch and bypasses attestation verification:

| Condition | Result |
|-----------|--------|
| Manual `--snapshot` | Trusted load; no attestation checks |
| Specifically requested block differs from returned metadata | **FATAL** — rejected before download |
| Downloaded file does not match its hashes or the advertised root hash | **FATAL** — rejected before any state is created; the file is deleted |
| Loaded snapshot height outside its own cadence | **FATAL** — rejected before replay with state-deletion guidance |
| Loaded snapshot head differs from endpoint metadata | **FATAL** — rejected before replay |
| Retained reversible blocks (`reversible/fork_db.dat`) | **FATAL** — rejected before download |
| Missing/incompatible `snaprecords` or `snapconfig` schema, or `votesnaphash` result type | **FATAL** — startup rejected before replay |
| Malformed/disabled startup configuration or zero spacing | **FATAL** — rejected before startup completes |
| No irreversible attested tuple after grace | **FATAL** — shutdown |
| Block ID or hash mismatch | **FATAL** — shutdown |
| Block ID and hash match | Success; the pending marker is removed |
| Restart on state still holding `snapshot-attestation-pending.json` | **FATAL** — startup rejected with state-deletion guidance |

**Retry-based verification:** The attestation check (`verify_snapshot_attestation()`) runs on each irreversible block after the snapshot block. In the real-world flow, a snapshot is taken first, then providers independently generate their own snapshots (which can take minutes), submit votes, reach quorum, and the attestation becomes irreversible. The bootstrap node loads the snapshot, syncs forward, and eventually executes the block whose vote finalizes the height. That tuple counts once its block is irreversible and an irreversible block's QC claim reaches it.

The auto-fetched snapshot must contain a valid system ABI with compatible physical `snaprecords` and `snapconfig` table identifiers, keys, and value schemas. Its configuration row must enable a nonzero K, contain a positive spacing, and classify the loaded height as scheduled. These checks run before replay using the fixed binary KV row without an ABI decode, queue, timeout or retry. After replay, a second direct read captures the running node's startup value. Configuration and cadence rejections tell the operator to delete the loaded chain state before restarting without `--snapshot-endpoint`. The check then retries on each finalized block while the node is still catching up (finalized block time more than ~30 seconds behind wall-clock). At the live tip, a missing tuple remains pending for `floor(min(block_spacing, 25000) / 2)` finalized blocks past the snapshot height, capped at 12,500 independently of untrusted state. After that grace, the node shuts down because the remote source is untrusted without an on-chain attestation. Until verification succeeds, the state directory holds `snapshot-attestation-pending.json`, and a restart on that state is refused.

**Note:** ABI compatibility is verified before replay. The attested block ID/hash are verified after sync, because the attesting vote lands in blocks after the snapshot height.

---

## Operator Deployment Model

```
[Producer Node]                    [Snapshot Provider Node]
  producer-name = <account>          snapshot-producer-name = <account>
  (no snapshot-producer-name)        (no producer-name)
```

A producer in the top 30 needs no registration: it gives the snapshot provider node its `snapshot` permission key. The snapshot provider node syncs the chain, automatically generates snapshots at the configured cadence, votes on hashes via `votesnaphash`, and optionally serves snapshots over HTTP. The producer's other keys stay off that node.

For a complete operator setup guide — including the snapshot permission, attestation quorum configuration, snapshot generation, attestation voting, and HTTP network configuration with `--http-category-address` — see [`plugins/snapshot_api_plugin/README.md`](../plugins/snapshot_api_plugin/README.md).

---

## Testing

### Implemented Tests

**Contract tests** (`contracts/tests/sysio.snapshot_attest_tests.cpp`):
- Eligibility: any top-30 producer votes with no setup, a non-producer and a parked producer are refused, and the rank band follows producers parking
- Snapshot permission: votes signed by the linked permission, an unlinked permission refused, the key unable to sign anything but votes, and a rotated key retiring the old one
- Configuration: authority, quorum bounds, any positive uint32 cadence, and mutable quorum/cadence
- Voting: exact and adjacent configured-height bounds, future bounds, idempotency, per-height equivocation rejection, and independent heights
- Quorum: fixed K independent of the ranked producer count, governance changes on pending tuples, and explicit K=1 behavior
- Storage: monotonic producer votes, finalization purge, historical-height closure, disagreement error 9001, and `getsnaphash` behavior
**Chain-plugin policy tests** (`plugins/chain_plugin/test/plugin_config_test.cpp`):
- direct startup KV reads, post-replay governance state, and successful deliberate replay termination
- grace-window boundaries and the attestation tracker (forks, QC-claim coverage, ignored traces)
- pre-replay `snaprecords`/`snapconfig`/vote-result schema validation, enabled-configuration policy, recovery diagnostics, and trusted manual-snapshot bypass
- loaded block-ID and root-hash tuple matching
- endpoint metadata must honor an explicitly requested block and identify the loaded scheduled snapshot head exactly
- real auto-fetch download, enabled-config preflight, retained-block replay and live sync, and terminal tuple verification
- rejection of a snapshot whose state differs from the attested one, of retained reversible blocks, and of a restart before verification
- disabled attestation configuration rejected before startup completes

**Unit tests** (`unittests/snapshot_attest_tests.cpp` — 5 tests):
- `snapshot_hash_matches_attestation` — full chain with system contract, snapshot hash matches on-chain record
- `snapshot_roundtrip_preserves_hash` — write/read snapshot preserves BLAKE3 root hash
- `snapshot_hash_mismatch_detected` — wrong hash on-chain vs snapshot is detectable
- `snapshot_no_attestation_detected` — no vote → no record found
- `attestation_survives_snapshot_load` — attestation data survives snapshot round-trip in `snapshotted_tester`

**Integration test** (`tests/snapshot_attest_test.py` — 3 tests):
- Manual snapshot creation and rejection outside the configured test cadence, then a ranked producer attesting it
- Provider startup cadence, snapshot creation, restart after governance changes, unchanged-cadence reuse, and manual-request preservation
- Manual-first persisted request IDs, the half-range recurring boundary, and disabled automatic scheduling above it

**Snapshot API policy tests** (`tests/snapshot_api_plugin_tests.cpp`):
- scheduled explicit serving requires a complete, exact block-ID/root tuple whose attestation block is irreversible
- malformed, mismatched, missing, and pending scheduled attestations fail closed; manual entries remain explicit-only
- latest discovery tests its production paging driver: available bounds, continuation after a filtered-empty newest
  page, first-row selection, exhaustion, read failure, and deadline expiration

**Integration test** (`tests/snapshot_api_test.py` — 10 tests):

Phase 3 (API endpoints):
- `/v1/snapshot/latest` returns 404 without a scheduled snapshot and excludes newer manual snapshots
- Manual snapshots remain available through explicit-block metadata and download endpoints
- `/v1/snapshot/by_block` returns correct metadata
- `/v1/snapshot/by_block` returns 404 for non-existent block
- `/v1/snapshot/download` serves binary file matching on-disk snapshot
- Range header support (206 Partial Content with correct `Content-Range`)
- Additional manual snapshots remain explicit-only and do not replace scheduled discovery

Phase 4 (bootstrap):
- Base-URL bootstrap fails discovery when no attested scheduled snapshot is downloadable
- A specific manual snapshot URL is rejected before startup completes for the same cadence invariant
- Raw snapshot downloads honor HTTP `max-bytes-in-flight` admission control

C++ fixtures configure a 250-block cadence and cover the contract record, scheduled-serving
attestation gate, snapshot round trip, and strict auto-fetch verification. Integration coverage
proves manual endpoint snapshots cannot enter base-URL discovery: the serving API fails closed
before download, and the bootstrap client rejects an explicitly requested manual snapshot before
replay, using the loaded snapshot's own configuration.

---

## Open Questions

**Resolved:**
- **Hash algorithm:** BLAKE3 — faster than SHA-256, uses the standalone `blake3` library
- **Snapshot format:** Single-file binary with section index at end (not tar.zst — simpler, deterministic, already 10% faster than Spring)
- **Signing mechanism:** On-chain voting contract in `sysio.system`, not BLS aggregate signatures
  (no P2P changes; trust rests on producers that held a top-30 rank position when they voted)
- **Snapshot interval:** governance sets any positive uint32 cadence in `snapconfig`, default 25,000; nodes read it once at startup and operators restart them after changes.
- **Attestation threshold:** governance sets a fixed K in `min_providers`; it does not scale with the number of producers that vote
- **Contract location:** Actions added to `sysio.system` as a sub-contract class (not a separate `sysio.snapshot` contract) for direct access to the producers table and rank index
- **Manual snapshot verification:** manual `--snapshot` is operator-trusted and bypasses attestation checks. Auto-fetch via `--snapshot-endpoint` requires compatible table schemas, nonzero K and cadence validation against the snapshot's own state before replay; post-replay state supplies the running node's startup value. Attestation verification is caught up and continues after sync when pending.
- **Compression for distribution:** Serve uncompressed via `file_body` (kernel sendfile). Compression breaks Range headers, adds CPU cost per download, and operators already handle this via reverse proxies (nginx `gzip_static` / CDN). If needed later, generate `.bin.zst` alongside `.bin` during snapshot finalization and serve via `Accept-Encoding` negotiation.
- **Download rate limiting:** No custom limiting needed. HTTP plugin's existing `max_bytes_in_flight` and `max_requests_in_flight` provide sufficient back-pressure. Operators use reverse proxies for finer control.
- **API style for snapshot endpoints:** POST with JSON body (not GET with path params) for consistency with existing API pattern and to avoid modifying the HTTP dispatcher's exact-match routing.
- **Bootstrap config pattern:** Single CLI-only `--snapshot-endpoint` option with block number embedded in URL path (not separate `--snapshot-block-num` config option). CLI-only because bootstrap is a single-use operation.

**Still open:**
1. **Snapshot retention:** How many snapshots should a provider node retain? Prune policy?
2. **Peers endpoint:** `/v1/snapshot/peers` for peer discovery (deferred to separate feature).
