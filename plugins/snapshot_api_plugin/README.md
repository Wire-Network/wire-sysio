# Snapshot API Plugin — Operator Guide

The `snapshot_api_plugin` provides public, read-only HTTP endpoints for snapshot discovery and download. It allows node operators to serve snapshots to other nodes on the network, enabling fast bootstrap without manual file transfers.

## Enabling the Plugin

Add the plugin to your `nodeop` startup:

```
--plugin sysio::snapshot_api_plugin
```

The plugin depends on `chain_plugin`, `producer_plugin`, and `http_plugin` (loaded automatically).

## Network Configuration

### Default (all APIs on one address)

With the default `--http-server-address` setting, the snapshot endpoints are served alongside all other APIs:

```
nodeop \
  --http-server-address 0.0.0.0:8888 \
  --plugin sysio::snapshot_api_plugin \
  ...
```

This exposes **all** enabled API categories on port 8888. For production nodes this is usually not desirable — you likely want to keep admin APIs (producer, chain write) on loopback while exposing only snapshot endpoints publicly.

This is especially important when `producer_api_plugin` is enabled. Its `producer_rw` and admin `snapshot` categories
can pause production, alter runtime settings, or create/schedule snapshot work. `nodeop` warns when those categories
are reachable beyond loopback, but it does not block the configuration because some producers intentionally run their
admin APIs on closed private networks. Treat any non-loopback bind for those categories as a deliberate
private-management-network decision, not as a public HTTP configuration.

### Recommended: Isolate with `--http-category-address`

Use `--http-category-address` to bind only the `snapshot_ro` category to a public address, keeping everything else on loopback:

```
nodeop \
  --http-server-address http-category-address \
  --http-category-address chain_ro,127.0.0.1:8888 \
  --http-category-address chain_rw,127.0.0.1:8888 \
  --http-category-address producer_ro,127.0.0.1:8888 \
  --http-category-address producer_rw,127.0.0.1:8888 \
  --http-category-address net_ro,127.0.0.1:8888 \
  --http-category-address net_rw,127.0.0.1:8888 \
  --http-category-address snapshot,127.0.0.1:8888 \
  --http-category-address snapshot_ro,0.0.0.0:9090 \
  --plugin sysio::snapshot_api_plugin \
  --plugin sysio::chain_api_plugin \
  --plugin sysio::producer_api_plugin \
  --plugin sysio::net_api_plugin \
  ...
```

In this setup:
- Port **8888** (loopback only) serves chain, producer, net, and admin snapshot APIs
- Port **9090** (public) serves the read-only snapshot endpoints plus the node-global endpoints —
  `/v1/chain/get_info` and `/v1/node/get_supported_apis` are reachable on every listener by design

When using `--http-category-address`, the `--http-server-address` must be set to the literal string `http-category-address` and `--unix-socket-path` must not be set.

### Minimal public-only configuration

If the node's sole purpose is serving snapshots:

```
nodeop \
  --http-server-address http-category-address \
  --http-category-address snapshot_ro,0.0.0.0:9090 \
  --plugin sysio::snapshot_api_plugin \
  ...
```

Only the three snapshot read-only endpoints will be reachable, along with the node-global
`/v1/node/get_supported_apis` (always served) and `/v1/chain/get_info` when `sysio::chain_api_plugin`
is loaded — node-global endpoints are reachable on every listener by design.

## Full Provider Setup

A snapshot provider generates snapshots, attests to them on-chain, and serves them to the network. This requires a producer holding one of the top 30 rank positions, and a provider node holding the key of that producer's `snapshot` permission.

### 1. Register as a producer

The node operator must be a registered producer with a rank of 30 or below:

Before the commands below, complete [steps 1–3 of the block-producer guide](../../docs/becoming-a-block-producer.md):
link the outpost identities, create the PRODUCER operator row, and post every required collateral
pair. `regproducer` is admitted only after that operator becomes ACTIVE.

```bash
# Register as a block producer
clio push action sysio regproducer \
  '{"producer": "myproducer1", "producer_key": "SYS6...", "url": "", "location": 0}' \
  -p myproducer1@active

# Register a finalizer key. Snapshot voting requires the producer to hold one of
# the top 30 rank POSITIONS, and rank is position in the score-ordered producer index among
# schedulable producers -- an ACTIVE OPERATOR_TYPE_PRODUCER operator in sysio.opreg carrying an
# active finalizer key. There is no action that assigns a rank.
clio push action sysio regfinkey \
  '{"finalizer_name": "myproducer1", "finalizer_key": "PUB_BLS...", "proof_of_possession": "SIG_BLS..."}' \
  -p myproducer1@active
```

### 2. Give the node a snapshot key

There is no snapshot registration: a producer in the top 30 votes whenever its provider node does. The provider node
votes as the producer. Give it the key of a `snapshot` permission linked to `votesnaphash` and nothing else, so the
producer's other keys never reach that node:

```bash
# A permission whose key the provider node holds, able to sign snapshot votes and nothing else
clio set account permission myproducer1 snapshot SYS6... active -p myproducer1@active
clio set action permission myproducer1 sysio votesnaphash snapshot -p myproducer1@active
```

To rotate that key later, update the permission; no contract call is needed:

```bash
clio set account permission myproducer1 snapshot SYS7... active -p myproducer1@active
```

Rotation alone does not revoke a compromised key: the `snapshot` permission can create permissions under itself and
move the `votesnaphash` link onto one of them, or onto `owner`. Revoking it replaces the key and removes the link in
one transaction, then deletes those permissions and restores the link, as described under "The snapshot permission"
in [snapshot attestation](../../docs/snapshot-attestation.md).

The permission and its link are billed to the producer's own RAM, which the grant from its first `regproducer`
covers.

### 3. Configure attestation quorum and cadence (network-wide)

The attestation config is a network-wide singleton set by the `sysio` authority. It controls both how many provider
votes are needed and which block heights are eligible:

```bash
clio push action sysio setsnpcfg \
  '{"min_providers": 3, "block_spacing": 25000}' \
  -p sysio@active
```

- `min_providers` — fixed number K of distinct producer votes required; voting remains disabled until this nonzero value is configured
- `block_spacing` — any positive uint32 block interval, default 25,000; governance may change it at any time.
  Nodes read the two-uint32 KV row directly once at startup, without ABI decoding or queued configuration reads.
  Restart provider and serving nodes to adopt changes. Small values are for testing; production should use much
  larger intervals to avoid excessive snapshot overhead. Verification grace is
  `floor(min(block_spacing, 25000) / 2)` blocks and cannot exceed 12,500 blocks.

### 4. Enable automatic scheduled snapshots

For production, enable snapshot provider mode in `config.ini`:

```ini
snapshot-producer-name = myproducer1
```

and give the node the private key of `myproducer1@snapshot` through its signature provider.

Provider mode schedules at exact multiples of its startup `block_spacing`, using 25,000 when no row exists.
For `block_spacing = 25000`, those are 25,000, 50,000, 75,000, and so on. Startup reuses the exact automatic
request shape and removes provider-owned requests with different spacing or bounds. An interval too large
to repeat (above half the uint32 height range) disables automatic scheduling with a diagnostic.
Manual schedules are untouched. The contract still rejects
votes until governance configures a nonzero quorum. No per-block cadence refresh occurs.

`votesnaphash` is submitted automatically after each configured-cadence snapshot finalizes. Manual snapshots are not
attested unless their height also happens to be eligible under the configured cadence.

### 5. Attestation lifecycle

The provider plugin submits the snapshot's block ID and root hash automatically. The equivalent action is shown here
only as a protocol reference; its block ID must name an exact multiple of the configured `block_spacing`:

```bash
clio push action sysio votesnaphash \
  '{"producer": "myproducer1", "block_id": "0000c350...", "snapshot_hash": "abcdef12..."}' \
  -p myproducer1@snapshot
```

The `votesnaphash` action accumulates producer identities in the `snapvotes` table. Every tuple uses the current fixed K;
the number of ranked producers does not change it. Configuration changes apply to pending heights, and neither key
rotation nor a producer leaving the top 30 retracts accepted votes. Once K is met, the system contract moves the entry to `snaprecords` and purges pending
votes through that height. That finalizing vote returns the `snap_record` it writes; every other vote returns no value.

Auto-fetching nodes require compatible table schemas and vote result type, nonzero K and an eligible height in the loaded
snapshot's own configuration before replay. After replay, the resulting configuration is cached for the
running node. Configuration or cadence rejection tells the operator to delete the loaded chain state before
restarting without `--snapshot-endpoint`. After syncing, nodes verify the snapshot against the tuple the finalizing
`votesnaphash` returned, taken from irreversible blocks, never against rows of the loaded state; they shut down if the
snapshot is unattested or disagrees. Manual `--snapshot` remains an operator-trusted path without attestation
verification.

The manual `create_snapshot` and `schedule_snapshot` APIs remain available through `producer_api_plugin`, but they are
not part of the provider attestation workflow. When a snapshot finalizes (becomes irreversible), it is automatically
added to the serving catalog and remains available through the explicit-block metadata and download endpoints.

### Startup catalog

On startup, the plugin scans the snapshots directory for existing `snapshot-*.bin` files and adds them to the catalog. No
manual re-creation is needed after a restart. The scan skips files whose section index does not match their root hash. It
does not hash the section data; a node validates the snapshot it downloads before loading it.

## API Endpoints

All endpoints use POST with JSON bodies, consistent with other Wire Sysio APIs.

### `POST /v1/snapshot/latest`

Returns metadata for the newest snapshot whose matching on-chain attestation is
irreversible and whose file is still available on disk. Newer manual snapshots, unavailable files, and scheduled
snapshots that are not yet attested are skipped, so base-URL bootstrap discovers the newest snapshot it can immediately
download. Discovery reads final attestation records newest-first in bounded pages limited to the locally available
snapshot-height range, and transient table-read failures are retried before discovery fails closed.

Discovery does not depend on startup quorum or cadence: an exact irreversible attestation row remains
proof after cadence changes, including on nodes that started before the first `setsnpcfg`.
No matching attestation returns 404. Malformed binary configuration fails node startup;
record discovery read failures can still return 503.

**Request:** empty body or `{}`

**Response (200):**
```json
{
  "block_num": 50000,
  "block_id": "0000c350...",
  "block_time": "2025-01-15T12:00:00.000",
  "root_hash": "abcdef12..."
}
```

**Response (404):** No attested scheduled snapshot is currently downloadable. Manual snapshots may still be available
by explicit block.

**Response (503):** Discovery could not complete before its deadline or after retrying an attestation-table read.

**Response (400):** The body is neither empty nor `{}`.

### `POST /v1/snapshot/by_block`

Returns metadata for a snapshot at a specific block number. Download eligibility is enforced separately by the raw
download endpoint.

**Request:**
```json
{"block_num": 50000}
```

**Response (200):** Same format as `/v1/snapshot/latest`.

**Response (404):** No snapshot found for the requested block.

### `POST /v1/snapshot/download`

Downloads a snapshot file as a binary stream. Scheduled snapshots return 404 until an irreversible on-chain
`snaprecords` row matches the exact block ID and root hash. Manual unscheduled snapshots remain explicitly downloadable.
An absent configuration at startup uses the default 25,000-block spacing to classify explicit downloads, so files
at those heights retain the attestation gate. Discovery independently scans exact irreversible tuples.
Explicit serving uses the same post-replay startup configuration as provider scheduling and verification grace.

**Request:**
```json
{"block_num": 50000}
```

**Response (200):**
- `Content-Type: application/octet-stream`
- `Content-Disposition: attachment; filename="snapshot-50000.bin"`
- `Accept-Ranges: bytes`
- `Content-Length: <file size>`

**Response (400):** The body is missing or malformed.

**Range header support:** Include a `Range: bytes=START-END` header for partial downloads (resumable transfers). The server responds with `206 Partial Content` and a `Content-Range` header. An END past the end of the file is clamped to its last byte; a START past it gets `416 Range Not Satisfiable`.

## Bootstrapping a Node from a Snapshot Endpoint

Nodes can bootstrap directly from a snapshot-serving node using the `--snapshot-endpoint` option on `chain_plugin`:

```bash
# Bootstrap from the latest available snapshot
nodeop \
  --delete-all-blocks \
  --snapshot-endpoint http://snapshot-provider:9090 \
  --p2p-peer-address snapshot-provider:9876 \
  ...

# Bootstrap from a specific block number
nodeop \
  --delete-all-blocks \
  --snapshot-endpoint http://snapshot-provider:9090/50000 \
  --p2p-peer-address snapshot-provider:9876 \
  ...
```

The bootstrap process:
1. Fetches snapshot metadata from the endpoint
2. Downloads the snapshot binary, compares its stored root hash with the advertised one, and verifies the file's hashes
   before creating any state; a file that fails is deleted
3. Loads the snapshot and rejects a head outside its own KV cadence before replay; afterward, caches the resulting startup configuration
4. Begins syncing from the loaded snapshot
5. After syncing, verifies the snapshot against the tuple its finalizing attestation vote returned; until then a
   restart on the loaded state is refused

`--delete-all-blocks` is required when existing state or retained reversible blocks are present; a retained block log
is replayed. The `--snapshot-endpoint` option is incompatible with `--snapshot` (local file).
Manual/on-demand snapshots remain available through the explicit-block serving APIs. Base-URL discovery ignores their
unscheduled heights. An explicit-block bootstrap can download one, but rejects it before startup completes if the height
is outside the snapshot's own pre-replay cadence and therefore cannot receive a matching attestation.

### Bootstrap download status and limits

Snapshot bootstrap is attended. Metadata has a finite total deadline. The file transfer intentionally has no
DNS/connect, request-upload, response-header, response-body, idle, total, or inherited task deadline, preserving
support for large or temporarily stalled downloads. It remains resource-bounded by the response-size and disk-space
checks below. The transfer reports phase changes and, every five seconds, downloaded bytes, percentage, transfer
rate, and ETA when the response supplies `Content-Length`. Pressing Ctrl+C cancels pending resolver or socket work
and removes the partial file.

HTTPS endpoints use system CA roots and mandatory DNS/IP identity verification. Private roots can be added with
`--snapshot-endpoint-additional-ca-file` or `--snapshot-endpoint-additional-ca-path`; use
`--snapshot-endpoint-proxy http://host:port` for an explicit proxy. The corresponding `--outbound-http-*` options
provide process-wide fallbacks; snapshot-specific values take precedence.

The existing chain database size setting supplies the download ceiling:

| Option | Default | Purpose |
|---|---:|---|
| `--chain-state-db-size-mb` | `1024` | Maximum accepted snapshot response size and chain-state database size |

The response-size limit must be positive. A fixed-length response that exceeds the maximum is rejected from its
`Content-Length` before a temporary file is opened. Chunked or lengthless responses are stopped at the same byte
ceiling. Available disk space is checked before and throughout the transfer, and a failed transfer removes its
hidden `.<target>.tmp.<pid>.<random>` sibling. After a crash, a leftover sibling can be removed once its writer
process is gone.
Long transfers recheck after at most 64 MiB or five seconds of progress and retain an additional 64 MiB safety margin
to bound interference from concurrent disk consumers between probes.

## Reverse Proxy Considerations

For production deployments, consider placing a reverse proxy (nginx, caddy) in front of the snapshot endpoint:

- **Rate limiting** — prevent a single client from saturating bandwidth
- **TLS termination** — serve snapshots over HTTPS
- **Caching / CDN** — offload download bandwidth from the node
- **Access control** — restrict by IP or authentication

Configure the proxy with response-size, idle, and total-transfer limits that are no weaker than the origin node's
bootstrap limits. Proxy authentication and TLS reduce interception and unauthorized access risk, but they do not
replace the origin-side resource bounds.

The snapshot files are served uncompressed via zero-copy `sendfile()`. If bandwidth is a concern, configure compression at the proxy layer (e.g., `gzip_static` or `zstd_static` in nginx with pre-compressed files).
