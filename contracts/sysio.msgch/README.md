# sysio.msgch

Inbound/outbound OPP message chain management and consensus tracking contract.

## Responsibility

- Accepts inbound OPP envelopes delivered by the batch operators of the active group, one delivery per
  operator per outpost per epoch (`MAX_ENVELOPE_BYTES` = 32,768; larger deliveries are rejected)
- Evaluates consensus for each outpost's current epoch: the first strict majority of the seats of the
  chain's group on duty (`count * 2 > seats`) decides it, at any time. Only the deliveries of members
  eligible to deliver (`ACTIVE` and not `EVICTED` from the chain) count, while every seat counts toward the
  majority, as on both outposts: a slashed, evicted or inactive member never lowers the number needed. A split of at least two delivered versions opens a
  `sysio.chalg` dispute once no version can still reach a majority with the eligible operators still
  silent; while it is open, a version an eligible operator delivers joins its candidates
  (`sysio.chalg::addcands`). A split that a silent operator can still decide waits for that operator's
  delivery; while the operator stays offline, the epoch waits for governance. An epoch that reached consensus stays decided:
  a later delivery of the accepted bytes is recorded as delivered, and a differing one is refused
- Accepts a late delivery, for an outpost's previous epoch, from a member of the group that served it
  (`sysio.epoch` `previous_group`) while the chain sits in the next epoch, within its late-delivery window
  (`epochcfg.late_window_sec` from that epoch's start): only byte-identical to that epoch's accepted
  envelope (`winner_of`), stored without its bytes, and never re-evaluated. The previous epoch's
  books record it as delivered when they close; a differing one is refused and is that member's miss.
  None is taken once those books have closed. Any older epoch is refused
- Slashes non-canonical deliverers when an epoch's winner is accepted, by consensus or by dispute
  resolution: every operator whose recorded delivery for the epoch differs from the winner, one that
  delivered while a dispute was open included, is slashed through `sysio.chalg::slashop` in the
  accepting transaction. Silence is never slashed
- Validates the per-outpost envelope chain and message sequence, stores the accepted messages and
  attestations, and routes each attestation to its depot handler
- Queues outbound attestations and packs them into one OPP envelope per outpost per epoch, schedule
  attestations first; whatever does not fit under the envelope caps stays queued for the next epoch
- Records each outpost chain's traffic on `sysio.epoch`: the first general-lane attestation queued to an
  empty queue (notifying `sysio.epoch`, which records it at now), general-lane rows an envelope leaves
  behind (`sysio.epoch::notetraffic` since the oldest of them became ready), and an outbound backlog on
  the outpost that eligible members of the group on duty, or of the group announced to take duty next
  (`sysio.epoch`'s `next_group`), as many as
  a strict majority of that group's seats report for its decided current epoch
  (`reportqueue`; `notetraffic` since the majority-th earliest reported time, so a minority can neither
  make the chain due nor move its traffic earlier than the other members report), and a dispute's
  resolution (`resolvedisp`; `notetraffic` at the resolution). A chain with no traffic is idle and never
  advances
- Drives each outpost chain's epoch: `chkcons(chain)` closes the previous epoch's books once that
  epoch's late-delivery window has passed (`sysio.epoch::closebooks`), re-tallies an undecided current
  epoch, whose eligible members can change with no new delivery, and advances that chain's `sysio.epoch`
  epoch once the outpost has reached consensus and the chain is due (`sysio.epoch` `due_at`: its minimum
  duration has passed since its epoch start, and its traffic wait since its traffic began)

## Tables

| Table | Type | Description |
|-------|------|-------------|
| `envelopes` | `kv::table` | Inbound deliveries, one row per batch operator per outpost per epoch (working state, pruned per outpost to its current and previous epoch; `sysio.epoch` reads the previous epoch's rows, late deliveries included, when it closes that epoch's books) |
| `messages` | `kv::table` | Individual OPP messages extracted from consensus-verified envelopes |
| `attestations` | `kv::table` | Attestations extracted inbound, and outbound attestations queued (`READY`) for envelope packing. The `byqueue` index orders them by outpost, status and lane |
| `outqueue` | `kv::table` | Per-outpost count of queued general-lane attestations, capped at `MAX_QUEUED_ATTESTATIONS`; revised non-cancel conversion snapshots leave 10% headroom |
| `qreports` | `kv::table` | Outbound backlog reports, one row per (outpost, batch operator): the epoch it reported in, `pending_count` and `oldest_pending_at` (the report's time when zero or later). Each tally counts the outpost's rows of its current epoch from the eligible members of one group, its group on duty or its next group. Each report erases the outpost's rows of earlier epochs, so an outpost holds its current epoch's rows and, until its next report, its last reported epoch's: one per reporting member of those two groups, or of a group that a governance `schbatchgps` replaced mid-epoch, which the tally ignores |
| `outenvelopes` | `kv::table` | Built outbound envelopes awaiting relay, with their canonical epoch digest |
| `inpending` | `kv::table` | One blocked strict-majority winner per outpost: epoch, winning checksum and exact raw envelope bytes, retained until every type has a depot inbound handler |
| `outpcons` | `kv::table` | Per-outpost consensus record: the latest accepted epoch and its winning checksum, the epoch and winner before it (`previous_epoch_index`, `previous_winning_checksum`, shifted on each acceptance), accepted envelope digest and inbound message-chain tip |
| `attseq` | `kv::table` | Attestation sequence counter |
| `envlog` | `kv::table` | Metadata-only envelope audit log; each outpost keeps its newest `2 * epoch_retention_envelope_log_count` rows |

## Actions

| Action | Auth | Description |
|--------|------|-------------|
| `bootstrap` | `sysio.msgch` | Network genesis only: asserts the economic clock and `sysio.system` emissions config are set, then runs `sysio.epoch::advance` for every active outpost chain; fails if any has no seated schedule window |
| `bootchain` | `sysio.msgch` | After the network genesis: runs the genesis `sysio.epoch::advance` of one active outpost chain activated later, whose schedule window must be seated |
| `deliver` | batch operator (`ACTIVE` in `sysio.opreg` and a member of the chain that is not `EVICTED`; the chain's resident active group, or for a late delivery the group that served its previous epoch) | Deliver an inbound envelope for an outpost's current epoch, from its epoch 1; once the epoch has reached consensus, only the accepted envelope's bytes. Calls `evalcons` inline. A late delivery, for the previous epoch, must come within the chain's late-delivery window (`epochcfg.late_window_sec` from the current epoch's start) and be that epoch's accepted envelope; it is recorded without `evalcons`. Any older epoch is refused |
| `evalcons` | `sysio.msgch` | Evaluate consensus for a started chain's current epoch; on the first strict majority of the group's seats, counting eligible members' deliveries, store and dispatch the attestations and slash every operator whose delivery differs from the winner; with at least two versions delivered, open a `sysio.chalg` dispute once no version can still reach a majority with the eligible operators still silent. For an epoch with an open dispute, only add every version an eligible member has delivered that is not yet a candidate (`sysio.chalg::addcands`). No effect for another epoch, or once the epoch has reached consensus or its dispute is resolved |
| `chkcons` | permissionless | For one active outpost chain past its genesis: close the previous epoch's books once its late-delivery window has passed and they are still open (`sysio.epoch::closebooks`), a dispute open on the current epoch included; then re-tally an undecided current epoch (`evalcons` inline, at any time; with a dispute open, this only adds candidates) or, unless a dispute is open, call `sysio.epoch::advance` for a decided one once the chain is due. A decided epoch on an idle chain stays current |
| `reportqueue` | batch operator (a member of the chain's group on duty or of its next group, the replacement announced in `sysio.epoch`'s `next_group`, `ACTIVE` in `sysio.opreg` and a member of the chain that is not `EVICTED`) | Report the outpost's outbound backlog for the chain's decided current epoch: `pending_count` queued messages, pending since `oldest_pending_ms` (Ethereum: its oldest queued message; Solana: zero; zero, or a time later than now, counts as now). The decided epoch proves the outpost emitted it, so no message that left in that emit counts. Replaces the operator's `qreports` row, erases the outpost's rows of earlier epochs and runs the tally of each group the reporter sits in (the announced group may share members with the group on duty, and a shared member's report counts toward both). Once a group's eligible members as many as a strict majority of its seats have reported in the current epoch, sends `sysio.epoch::notetraffic` since the majority-th earliest of their reported times, the earliest of the groups' when both have a majority; a group's majority counts only its own members' reports, so the announced group makes the chain due for a group on duty left without a majority of eligible reporters. Refused for a chain that is not an active outpost or has not started, for another epoch, for an undecided epoch (a disputed one included), and with a zero `pending_count`. A paused chain records the traffic but does not advance until it resumes |
| `resolvedisp` | `sysio.chalg` | Dispatch the winning envelope of a resolved dispute and slash every operator whose delivery for the epoch differs from it, then record the chain's traffic at the resolution (`sysio.epoch::notetraffic`), so the chain becomes due and advances, putting any group `sysio.epoch` announced on duty |
| `queueout` | `sysio.epoch`, `sysio.opreg`, `sysio.synd`, `sysio.msgch`, or `sysio.swap` (inline conversion producer only) | Queue an outbound attestation for an outpost. Rejects `data` larger than `MAX_ATTESTATION_DATA_BYTES`, or `MAX_GENERAL_ATTESTATION_DATA_BYTES` (7,656) for a general-lane row, which must fit beside a full schedule lane, so every queued row ships. Also rejects a general-lane row once the outpost already holds `MAX_QUEUED_ATTESTATIONS` (512) of them. Revised non-cancel conversions require fewer than 460 queued rows; initial requests and cancellation retain normal admission. A general-lane row that finds the outpost's queue empty notifies `sysio.epoch`, which records the chain's traffic at now |
| `buildenv` | `sysio.epoch` | Pack the outpost's `READY` attestations into its outbound envelope for the epoch: the schedule lane (`OPERATORS`, `BATCH_OPERATOR_GROUPS`) first, then up to eight pending Ethereum node-owner results, then the general lane in `queueout` order, up to `MAX_ENVELOPE_BYTES` and `MAX_ENVELOPE_ATTESTATIONS` (64). It reads only that outpost's rows. With nothing `READY` the envelope carries no attestations, since an outpost takes the depot's epochs in sequence. General-lane rows left behind record the chain's traffic since the oldest of them became ready (`sysio.epoch::notetraffic`) |

## Attestation routing

Inbound (outpost → depot):

- `SYNDICATE_LIQ` → `sysio.synd::onsynd`, `LIQ_YIELD` → `sysio.synd::onyield`. Each carries the
  envelope's epoch and canonical digest, and is forwarded only once the payload's token is an active
  `TOKEN_KIND_LIQ` row on `sysio.tokens` bound to the proven outpost and, for a syndication, the
  user's key family is the outpost's own. After the envelope's last attestation it sends
  `sysio.synd::closeenv`, only when at least one of them reached `sysio.synd`.
- `NODE_OWNER_REG` → `sysio.roa::nodeownreg` for untracked Ethereum claims.
- `NODE_OWNER_REG_V2` → `sysio.roa::regnodev2` for tracked Ethereum claims. Malformed tracked claims
  with a usable commitment ID go to `sysio.roa::rejectnode`.
- `SWAP_ORDER_APPROVAL` and `SWAP_ORDER_UPDATE` go to `sysio.swap`. The message
  channel resolves the linked source and the proposed terms before forwarding.
  The swap contract drops invalid, expired and replayed revisions without
  aborting the envelope.
- Every other type blocks the whole envelope before any attestation is marked `PROCESSED` or any
  handler runs. This includes zero/omitted types, raw unknown or retired numbers, and defined types
  with no depot inbound handler (`OPERATOR_ACTION`, `OPERATORS`, `BATCH_OPERATOR_GROUPS`,
  `DESYNDICATE_LIQ`, `NODE_OWNER_RESULT`, `AUTO_CONVERT_LIQ`). Adding a schema member requires an explicit routing
  decision at compile time.

A strict-majority envelope blocked on an unsupported type is pinned in `inpending`. `deliver` refuses
another checksum for that epoch, and `chkcons` retries the exact bytes before re-tallying eligibility.
Accepted chain tips, processed rows, value effects and epoch advancement wait for full dispatch;
there is no partial prefix to replay. The diagnostic reports the chain, epoch, zero-based attestation
index across all messages, and decoded type. Inspect the retained bytes for the original wire type.
Upgrade `sysio.msgch` to supply the handler, then run the permissionless `chkcons(chain_code)` crank;
a successful retry removes `inpending` and records `outpcons` once. There is no skip/blackhole action.

For a dispute-selected envelope, a blocked dispatch reverts resolution, keeping the dispute open,
its votes, pause and raw deliveries intact. After upgrading, retry `sysio.chalg::chkdispute`.
Supported handlers retain their payload-specific refusal outcomes. An inline handler failure rolls
back the entire transaction; it cannot leave a PROCESSED row or advance a chain tip.

Outbound (depot → outpost):

- `OPERATORS` and `BATCH_OPERATOR_GROUPS` from `sysio.epoch::advance(chain)`, to that chain's outpost.
  They form the schedule lane, which ships first and which the queue cap never refuses.
- `NODE_OWNER_RESULT` from `sysio.roa::noderesults`. `buildenv` reads the Ethereum reply lane
  directly, advances its cursor only for results shipped, and records traffic when more are pending.
- `DESYNDICATE_LIQ` carries holder and order-authorized returns. If the queue
  is full when a return is requested, the producer transaction reverts.
- `AUTO_CONVERT_LIQ` carries a standalone conversion snapshot from `sysio.swap`.
  It uses the general lane and can ship in any envelope. Initial requests and
  cancellations retain normal admission; later non-cancel snapshots leave 10%
  headroom. Admission headroom preserves space for ordinary traffic; FIFO latency
  still depends on backlog and epoch pacing. Queued entries are not replaced.

## Dependencies

- Reads each chain's epoch state from `sysio.epoch`, and operator status and served chains from
  `sysio.opreg`
- Opens disputes on `sysio.chalg` (`opendispute`) and adds late candidates to an open one (`addcands`);
  `sysio.chalg::chkdispute` calls back into `resolvedisp`
- Slashes non-canonical deliverers through `sysio.chalg::slashop`, under `sysio.msgch@active`, as it sends
  `opendispute`
- Triggers `sysio.epoch::advance` and `closebooks` from `chkcons` (and `advance` from `bootstrap` / `bootchain` at a
  chain's genesis),
  and records chain traffic on `sysio.epoch` (`notetraffic` from `buildenv`, `reportqueue` and `resolvedisp`; a `queueout`
  notification)
- Routes inbound attestations to `sysio.synd`, `sysio.swap` and `sysio.roa`; node-owner linking can indirectly sweep funded DClaim imports
