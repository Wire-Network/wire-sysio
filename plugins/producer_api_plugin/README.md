# Producer API Plugin - Operator Guide

The `producer_api_plugin` exposes HTTP endpoints for inspecting and administering a producing node. It is intended
for node operators and automation that already run inside the operator's trusted management environment.

## API Categories

The plugin registers endpoints in these HTTP API categories:

- `producer_ro` - read-only producer status, runtime options, greylist/whitelist state, protocol feature state,
  unapplied transaction inspection, and the node's subjective bills.
- `producer_rw` - administrative actions such as pause/resume production, changing runtime options, updating greylist
  and whitelist settings, scheduling protocol feature activations, and requesting integrity hashes.
- `snapshot` - administrative snapshot creation and snapshot scheduling through the producer API.

## Subjective Bills

`/v1/producer/get_subjective_bills` (`producer_ro`) returns the accounts this node bills most subjective CPU, most CPU
first and, among equal CPU, by account name. A bill is what `/v1/chain/get_account` reports as an account's
`subjective_cpu_bill_limit.used` and `subjective_net_bill_limit.used`: pending charges plus what is still decaying.
Accounts the node exempts, and every account while subjective billing is off, have no bill. Bills are ranked by CPU
only: an account billed much NET but little CPU ranks low.

| Param | Default | Meaning |
|---|---|---|
| `limit` | `100` | The most bills to return, at most `1000`; null means the default. `0` returns an empty `bills`. A larger limit fails with an invalid request error. |

| Result | Meaning |
|---|---|
| `disabled` | `true` if this node has subjective billing off, so that no account has a bill. |
| `cpu_allowed_us` | This node's `subjective-account-cpu-allowed-us`. |
| `net_allowed_bytes` | This node's `subjective-account-net-allowed-bytes`. |
| `total` | Accounts with a bill, listed or not. A `limit` above it returns every bill. |
| `bills` | `account`, `cpu_us` and `net_bytes` of the `limit` largest bills, in rank order. |

```bash
curl -s -X POST http://127.0.0.1:8889/v1/producer/get_subjective_bills -d '{"limit": 10}'
```

Every bill in a response is read at the same time. There is no paging: bills decay and grow between requests, so pages
of a ranking would not add up to one. Ranking reads every billed account but keeps only the bills it returns, so its
time grows with the number of billed accounts, whatever `limit`, and its memory with `limit`. `limit` is capped because
the bills returned are sorted, and converted for the response, before the node returns to processing transactions.

> **Warning:** ranking runs on the main thread with no deadline, so the node processes no transactions until it
> finishes: in a Release build, about 1.4 ms for 100,000 billed accounts and 30 ms for 1,000,000. It is not bounded by
> `http-max-response-time-ms`, since a ranking cut off part way would return the wrong bills and a smaller `limit` would
> take as long; one that runs past it logs a warning with how long it took. On a producer that bills many accounts (a
> response's `total`), call it when needed rather than on a schedule, and keep `producer_ro` off untrusted networks.

## Network Exposure

The `producer_rw` and `snapshot` categories are administrative APIs. Exposing them to an untrusted network can allow a
remote caller to disrupt production, change node runtime behavior, or create/schedule expensive snapshot work. The
plugin logs a startup warning when these categories are not bound only to loopback, but it does not reject that
configuration because block producers may intentionally operate inside closed or private networks.

Do not expose these categories to the public internet. If a deployment needs remote administration, make the exposure a
deliberate private-management-network decision and protect it with external controls such as firewall rules, security
groups, VPN access, or an authenticated reverse proxy.

## Recommended Category Binding

Prefer `--http-category-address` so public or peer-facing APIs are separated from producer administration:

```bash
nodeop \
  --http-server-address http-category-address \
  --http-category-address chain_ro,0.0.0.0:8888 \
  --http-category-address chain_rw,127.0.0.1:8889 \
  --http-category-address producer_ro,127.0.0.1:8889 \
  --http-category-address producer_rw,127.0.0.1:8889 \
  --http-category-address snapshot,127.0.0.1:8889 \
  --plugin sysio::chain_api_plugin \
  --plugin sysio::producer_api_plugin \
  ...
```

If the node is inside a closed management network, the admin categories may instead be bound to that private interface,
for example `producer_rw,10.0.0.10:8889`, as long as network policy restricts access to trusted operators and
automation.

Avoid using a public all-category listener such as `--http-server-address 0.0.0.0:8888` together with
`producer_api_plugin` unless the listener is reachable only from a trusted management network. That form exposes every
enabled API category, including `producer_rw` and `snapshot`.

## Public Snapshot Serving

Use `snapshot_api_plugin` for public snapshot discovery and download. Its `snapshot_ro` category is read-only and can be
bound publicly while keeping the producer API's admin `snapshot` category private.
