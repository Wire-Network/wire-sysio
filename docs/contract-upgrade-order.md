# System-contract upgrade order

The system contracts are not independent deployables. `sysio.epoch::advance`
and `sysio.epoch::tickeconomy` inline actions into four other contracts, and the
emissions gate reads two contracts' tables, so a release's contract builds are
only correct **as a set**.
Upgrading them one at a time creates windows in which a new caller meets an old
callee.

**The rule: deploy each compatibility-coupled SET in ONE transaction.** A single
`sysio.msig` proposal carrying that set commits or fails as a unit, so the set
has no mixed-version window. The coupled set is usually smaller than the
release — see [The deployment recipe](#the-deployment-recipe) for what goes in
it, how to deploy it, and the size ceiling that decides whether it fits.
Contracts outside the coupled set stage separately, in any order.

## The deployment recipe

"Just `setcode` everything in one transaction" fails twice over — once on which
action deploys each account, once on transaction size.

**1. The deploy action depends on WHICH account holds the contract — the
transaction mixes both.**

*Separate system accounts* (`sysio.epoch`, `sysio.opreg`, `sysio.msgch`,
`sysio.chalg`, `sysio.synd`, …) deploy through **`sysio.roa::setsyscode(account,
vmtype, vmversion, code)` / `sysio.roa::setsysabi(account, abi)`**. Those set the
code/abi AND reconcile the account's gifted RAM to its exact new usage out of
sysio's pool via `giftram`, measured after the write (re-callable: a smaller
re-deploy reclaims). A raw `setcode` here skips that reconciliation and leaves
the account paying for any growth out of a finite quota it does not have — a
system account only has a small creation allowance. That includes `sysio.roa`
once active: `activateroa` pins its quota to its usage, so only its bootstrap
deploy is raw.

*The root `sysio` account* — which holds `sysio.system` and **is the RAM pool
itself** — deploys with the **native `setcode` / `setabi`**. `giftram` cannot
self-target: with `account == sysio` it moves the delta out of sysio's quota
and straight back, so it funds nothing. This is why the production bootstrap
deploys `system` on `sysio` natively (the harness encodes the same split as
`ContractSteps.DeployMode.raw` for bios/system/roa).

So an atomic transaction that includes `sysio.system` carries **native
`setcode`/`setabi` for `sysio`** plus **ROA `setsyscode`/`setsysabi` for every
other account in the set**.

**2. A large set does not fit in one transaction.** The default
`max_transaction_net_usage` is **524,288** bytes (`config::default_max_block_net_usage
/ 2`), and `sysio.msig::propose` receives the complete inner transaction before it
chunks storage, so proposing through msig does not dodge that input NET. `propose`
requires `{proposer, sysio.payer}`, so that NET is billed to the proposer, whose ROA
policy must cover it. The
contracts on `advance`'s path are not small (sizes of the builds in this tree):

| | code | abi | total |
|---|---|---|---|
| `sysio.epoch` | 95,314 | 6,758 | 102,072 |
| `sysio.system` | 277,387 | 66,071 | 343,458 |
| `sysio.opreg` | 115,210 | 27,979 | 143,189 |
| `sysio.msgch` | 177,916 | 21,421 | 199,337 |
| `sysio.chalg` | 32,009 | 6,797 | 38,806 |

All five together exceed the ceiling, so a release that changes every one of
them cannot deploy them atomically. Put in the atomic set only the contracts a
release's changes actually couple (see [The cross-contract
edges](#the-cross-contract-edges)), and **preflight the packed size of the actual
proposal** rather than trusting this table, which is a snapshot of one build.

When a release's coupled set does NOT fit, the options are: split off whatever is
genuinely uncoupled and stage it (see [Staged
rollout](#staged-rollout-when-one-transaction-is-not-possible)), or raise
`max_transaction_net_usage` via `setparams` first — as a **tested** path, with
the raise proposed and confirmed before the deploy proposal, never assumed to
work on the day.

## Why a mixed version is not merely degraded

The CDT-generated dispatcher ends every contract's `apply` with

```c
default:
  sysio::reject_undefined_action(sysio::name{r}, sysio::name{a});
```

so an inline action a stale callee does not implement **asserts**, and an assert
inside `advance` aborts the whole transaction. That is a chain-wide epoch stall:
no epoch advances, no envelope is built, no emission accrues, and every
`sysio.msgch::chkcons` retry takes the same path. The contracts are written so
`advance` cannot abort (`feedback_opp_handlers_never_throw.md`); a version skew
defeats that discipline from outside the contract.

The same holds on `sysio`: the dispatcher lets through only the chain's own
actions there (its native actions and `onblock`), so an action `sysio.system`
does not implement asserts too.

Table reads carry no dispatcher at all, so they fail differently again — and
the failure mode depends on whether the ROW exists, not on whether the FIELD
does:

- **The whole KV key is absent** → `get_or_default` yields the default. This is
  the only case that is quietly correct, and it is the case the
  `payclaimtot` transition below actually lands in: the new singleton does not
  exist yet under an old `sysio.system`.
- **The row exists in an older, shorter encoding** → the new reader still
  decodes those bytes. The streaming path underflows; the fixed-serializable
  `kv::global` path copies `sizeof(T)` from a short read. A field ADDED to an
  EXISTING row therefore does not "default to zero" — it needs a
  layout-compatible encoding or an explicit migration, decided per change.

## The cross-contract edges

Everything the two `sysio.epoch` clocks inline, directly:

| Caller | Callee | Actions |
|---|---|---|
| `advance` (consensus epoch) | `sysio.opreg` | `recorddel`, `termcheck` |
| `advance` | `sysio.msgch` | `queueout`, `buildenv` |
| `advance` | `sysio` | `rcrdduty` |
| `tickeconomy` (economic clock) | `sysio.opreg` | `flushwtdw` |
| `tickeconomy` | `sysio` | `accrueepoch`, `payepoch`, `settleduty` |

Those callees inline further (`termcheck` →
`sysio::forfeitduty` on an eviction, `payepoch` → `sysio.token::transfer` for
the pushed capex and governance buckets), so the transitive subtree — not just
the table above — sits inside each clock's abort surface. `advance(chain)`
itself is inlined by `sysio.msgch::chkcons(chain)` (and by
`sysio.msgch::bootstrap` / `bootchain` at a chain's epoch 0), so `sysio.msgch`
is both a caller and a callee of `sysio.epoch`; inside `advance`, `sysio.msgch::buildenv` also inlines
`sysio.epoch::notetraffic` when general-lane rows stay queued. Outside the clocks, `sysio.msgch::reportqueue`
inlines `notetraffic` once a strict majority of a chain's group seats reports an outbound backlog,
`sysio.msgch::resolvedisp` inlines it when a dispute resolves,
`sysio.msgch::queueout`
notifies `sysio.epoch` (`onqueueout`) when a chain's general-lane queue goes from empty to non-empty, and
`sysio.msgch`'s
acceptance of an epoch's winner (`evalcons` inside `deliver` and `chkcons`, and
`resolvedisp` inside `sysio.chalg::chkdispute`) inlines `sysio.chalg::slashop` →
`sysio.opreg::slash` for each non-canonical deliverer.

Independently of inlines, the emissions readiness gate in `sysio.epoch` **reads**
`sysio.system`'s `emitcfg`, `t5state` and `payclaimtot`, and `sysio.token`'s
`accounts`. `sysio.opreg::flushwtdw` (inline from `tickeconomy`) reads
`sysio.epoch`'s `epochstate`, `sysio.msgch`'s `outpcons` and `sysio.chalg`'s
`disputes` to judge each withdrawal's consensus waits, so a layout change to any
of those tables needs `sysio.opreg` rebuilt and deployed with it. `sysio.kicker::kick` reads the same four tables to size the treasury
reserve it never draws into, plus `sysio.swap`'s `stat` and `priceaccum` and
`sysio.liq`'s `stat` to price and size each gift.

WIRE-352 adds separate inline edges whose failure behavior depends on the caller:

| Caller | Callee/action | Required order | Mixed-state behavior |
|---|---|---|---|
| `sysio.msgch` node-owner dispatch | `sysio.roa::nodeownreg` | Deploy `sysio.msgch` and `sysio.roa` as one compatibility-coupled set. | WIRE-352 adds the required `eth_address` field. An old caller underflows the new action decoder; the inverse pairing is also unsupported. Node-owner delivery can abort. |
| `sysio.msgch` tracked Ethereum node-owner dispatch | `sysio.roa::regnodev2`, `sysio.roa::rejectnode` | Deploy both contracts before enabling tracked BAR commitments. | Valid registrations and malformed tracked payloads with a usable commitment ID each need a terminal outcome. A missing action can abort inbound envelope dispatch. |
| AuthEx and Ethereum wallet role proof verification | `sysio.chains::depotid` | Initialize the identity before the first link or verified role change, and before network genesis. | `createlink`, `setevmpayout` and `setevmopkey` refuse proofs without the depot identity. |
| DClaim imports and wallet-addressed syndication | `sysio.authex::funding` | Deploy together with the funding-account table. | The funding row selects which WIRE account receives an Ethereum wallet's credits when several accounts link that wallet. |
| Ethereum roster construction | `sysio.opreg::evmopsigners` | Deploy `sysio.epoch` and `sysio.opreg` together. | The roster reads the operator's reserved signer for that outpost. |
| Ethereum node-owner reply lane in `sysio.msgch::buildenv` | `sysio.roa::noderesults` | Deploy the result producer and reader as a coupled set before accepting tracked commitments. | The reply lane reads terminal outcomes by sequence, then sends each result to the matching Ethereum commitment. |
| `sysio.roa::nodeownreg` | `sysio.authex::recordlink` | Deploy `sysio.roa` and `sysio.authex` as the same compatibility-coupled set. | WIRE-352 adds the required `native_address` field. An old caller underflows the new action decoder; the inverse pairing is also unsupported. Node-owner delivery can abort. |
| `sysio.authex::createlink` | `sysio.dclaim::linkswept` | Deploy `sysio.dclaim` before the first user-created external-key link. | A missing or non-privileged callee aborts before link insertion. Any inline failure rolls the transaction back, so the user can submit a fresh retry. |
| `sysio.authex::recordlink` | `sysio.dclaim::linkswept` | Prefer deploying `sysio.dclaim` before trusted node-owner dispatch begins. | A missing or non-privileged callee skips the sweep but preserves the trusted link; governance can retry it after bootstrap with an identical `recordlink` submitted as `sysio.authex@active`. |
| `sysio.msgch` inbound envelope dispatch | `sysio.synd::onsynd`, `sysio.synd::onyield`, `sysio.synd::closeenv` | Deploy `sysio.msgch`, `sysio.synd`, `sysio.liq`, `sysio.bond` and `sysio.authex` as one compatibility-coupled set, and deploy `sysio.synd` before any liq token is activated. | The actions run inside the consensus transaction that accepts the envelope. A missing `sysio.synd`, or one without these actions, asserts in its dispatcher and aborts that transaction, so no envelope of the outpost is accepted until the set is whole. |
| `sysio.synd` intake and queue | `sysio.liq::mint`, `sysio.liq::burn`, `sysio.liq::mintyield` | The same set. | `sysio.synd` verifies every condition `mint` checks before sending it, so the current `sysio.liq` never refuses it. A `sysio.liq` without these actions, or one that does not accept `sysio.synd` as their only signer, aborts the intake and with it the inbound envelope. |
| `sysio.authex::createlink` | `sysio.synd::linkswept` | None. Nothing is parked before `sysio.synd` is deployed, and it deploys privileged through `setsyscode`. | A missing or non-privileged callee skips the sweep and keeps the link; the permissionless `sysio.synd::sweep` delivers the parked shadow later. The delivery's `sysio.liq::transfer` notifies the linking account, so a contract account whose transfer handler throws aborts its own `createlink` and cannot link while shadow is parked for its key. |
| `sysio.synd::linkswept`, `sysio.synd::sweep` | `sysio.liq::transfer`, `sysio.liq::creditowed` | Deploy `sysio.liq` before or with `sysio.synd`. | A `sysio.liq` without `creditowed` aborts the delivery: the user's `createlink` then fails as a whole and can be retried once the set is whole. |
| `sysio.synd` queue step (`closeenv`, `crank`) | `sysio.bond::request`, `sysio.bond::claim`, `sysio.liq::transfer`, `sysio.liq::mintyield`, `sysio.liq::burn`, `sysio.liq::creditowed` | Deploy `sysio.bond` before or with `sysio.synd`. | With no code on `sysio.bond` the step leaves each envelope WAITING and prints why; a later step requests it. `sysio.synd` checks every condition `request` checks before sending it, so the current `sysio.bond` never aborts the envelope path, but a `sysio.bond` without that action would abort `closeenv` and with it the inbound envelope. The current `sysio.bond` bills the request and escrow rows of a privileged issuer to the `sysio` RAM pool; an older build would bill them to `sysio.synd`, which has no RAM quota of its own, and abort `closeenv` the same way. |
| `sysio.synd` queue step, an envelope ruled INVALID or VALID after a challenge | `sysio.bond::claim` | Deploy `sysio.bond` before or with `sysio.synd`. | The step reads the `requests` and `escrows` rows first and sends `claim` only when `sysio.bond` records a forfeit or an award for `sysio.synd`, so the current `sysio.bond` never refuses it with `nothing to claim`. A `sysio.bond` whose rows or claim differ would abort `closeenv` and with it the inbound envelope; the two are one compatibility-coupled set. |
| `sysio.synd::challenge` | `sysio.liq::transfer`, `sysio.bond::hold` | Deploy `sysio.bond` and `sysio.synd` together. | A signed action: a missing or refusing callee fails only the challenge, which the challenger can retry. The current `sysio.bond::hold` requires the beneficiary's authority, which the current `sysio.synd` sends; with an older `sysio.synd`, every challenge fails until both are deployed. |
| Andon custody readers: swap, liq, bond, synd, kicker | Three-field `cord` row | Deploy all six from the same revision on a fresh deployment; configure native pull/clear permissions. | Existing cord rows use an incompatible layout; no in-place migration is supplied. |
| Syndication custody shortfall | Andon `pull(reason)` with `sysio.andon@active` | Deploy Andon before syndication carries traffic. Privileged syndication needs no custom pull permission. | Missing account/permission or incompatible code fails the transaction atomically. |
| `sysio.roa::newuser` account-creation rate | Andon `pullacct(reason)` with `sysio.andon@active`; reads the `acctcord` row | Deploy this `sysio.andon` before this `sysio.roa`. Privileged `sysio.roa` needs no custom pull permission. | Until `sysio.andon` exists `newuser` reads a clear cord; a `newuser` that reaches the threshold then fails atomically, since its inline pull has no receiver. |
| `sysio.synd` reading its own `mismatch` rows | its own table: `mismatch` is new | Deploy this `sysio.synd` fresh, as the row below requires. | One latest incident per chain/token; a new shortfall overwrites it. Snapshot evidence externally before governance reconciliation erases it. |
| Syndication envelope and bucket rows | Current ABI layouts | Deploy fresh without rows from earlier layouts. | Buckets now store level and last refill time only; no frozen marker or migration is included. |

Production deployment through `sysio.roa::setsyscode` privileges `sysio.dclaim`
as part of the deploy, so there is no separate privilege step. The durable
precondition is ordering: deploy DClaim before any link action can execute.

On a fresh deployment, after installing privileged `sysio.chains` and before
the first link, derive the expected WIRE chain ID with
`sys-util chain-state genesis-id <genesis.json>`. Supply the same
`--genesis-timestamp` override as nodeop when one was used. Compare the result
with `get_info.chain_id`. If they agree, push `sysio.chains::setdepotid` as
`sysio.chains@active` and verify the `depotid` row matches the expected ID.
The action accepts a nonzero ID once, during bootstrap. Network genesis closes
that window, so finish this step before `sysio.msgch::bootstrap`.

Finish the DClaim import before the first `createlink` or `recordlink`: fund `sysio.dclaim` with the total of the credits, push every
`importseed` batch, reconcile the `unmapped` rows against the export, and only
then seal the import with `importdone`. The LCO import in the cluster bootstrap
(`LcoImportSteps` in wire-tools-ts) runs these steps in the bootstrap window and
stops before the seal when a row differs. A link sweeps only the credits already
in `unmapped`, and its holder cannot trigger the sweep again: `createlink`
accepts one link per account and chain, and only `sysio.authex` may send
`linkswept`. `linkswept` moves the `unmapped` row matching the supplied chain and
address to the supplied account without consulting the link. For Ethereum,
`importseed` checks `sysio.authex::funding` and credits an already-bound wallet's
funding account directly. A late Solana import after its link was created may
still need a governance sweep through `sysio.msig` as `sysio.authex@active`.
The `links` row keeps only the account, chain and
public key, not the native address, so governance derives the address from the
stored key (SVM: the raw 32-byte ED key; EVM: the canonical 20-byte address of
the stored EM key, the trailing 20 bytes of `keccak256(X || Y)` over the 64-byte
coordinates, without the leading SEC1 `0x04` byte, as
`opp::evm_address_from_uncompressed_key` computes it) and checks the link and the
exact target `unmapped` row before proposing `linkswept`. The same derivation and
check come first when governance replays the identical `recordlink` for a
node-owner link.

The two added address fields are intentionally not a staged compatibility
protocol. Activate WIRE-352 in a quiesced maintenance window:

1. Stop user `createlink` submissions and pause inbound node-owner delivery.
2. Deploy `sysio.dclaim`, then verify that it is privileged and dispatches
   `linkswept`.
3. In one `sysio.msig` transaction, deploy the code and ABIs for
   `sysio.msgch`, `sysio.roa`, and `sysio.authex`. Preflight the actual packed
   proposal size as described above; do not split this trio across externally
   visible transactions.
4. Smoke-test one node-owner registration and one user-created EVM link, then
   resume operator delivery and user traffic.

This sequence keeps DClaim ready before either link path and prevents every
old/new pairing of the two changed inline payloads from becoming externally
observable.

### Economic clock activation

The economic clock moves emissions, withdrawal maturity and batch-operator pay off the consensus
epoch, and changes the inline signatures of `finishadv`, `accrueepoch`, `payepoch` and `flushwtdw`,
the layouts of `t5state`, `epochlog`, `blocklog`, `wtdwqueue` and `buckets`, and `initt5`'s
arguments. No migration is supplied: deploy `sysio.epoch`, `sysio`, `sysio.opreg`, `sysio.msgch` and
`sysio.synd` together on a fresh chain, then `sysio.epoch::seteconomy` before `sysio.system::initt5`
and before `sysio.msgch::bootstrap` (which refuses to start without it). `batch_operator_plugin` adds
`sysio.epoch::tickeconomy` to the relay's actions, so an operator whose `@active` has been restricted
by a `linkauth` must let it authorize that action too, or the plugin refuses to start.

### Per-chain consensus epochs

Each outpost chain runs its own consensus epoch. `sysio.epoch`'s `epochcfg` and `epochstate` become
tables keyed by chain, and `setconfig`, `schbatchgps`, `advance`, `finishadv`, `pause`, `unpause`,
`sysio.msgch::chkcons`, `sysio.opreg::recorddel` / `termcheck` and `sysio::rcrdduty` take the chain.
`sysio.opreg` adds `servchains` and keys `dellog` and the `wtdwqueue` consensus waits by chain,
`sysio.chalg` drops its dispute counter and `byepoch` index, `batchduty` / `dutystate` count
seat-seconds with one `batchduty` row per (operator, chain), and `termcheck` sends the new
`sysio::forfeitduty` when it evicts, as `regoperator` does for each chain an account registering
again still holds duty on. `sysio.opreg::setconfig` takes the new
`terminate_min_pct_samples`, kept on `opconfig`, and each `servchains` row carries
the duty tally `termcheck` reads. No migration is supplied: deploy
`sysio.epoch`, `sysio`, `sysio.opreg`, `sysio.msgch`, `sysio.chalg`, `sysio.chains`, `sysio.tokens`,
`sysio.liq` and `sysio.synd` together on a fresh chain with the matching `batch_operator_plugin`.
Before `sysio.msgch::bootstrap`, configure each active outpost with
`sysio.epoch::setconfig(chain, ...)`, have each batch operator `joinchain` the chains it serves, and
seat each chain's group with `schbatchgps(chain)`.

### Late deliveries and an epoch's books one advance later

`sysio.epoch::advance` closes an epoch's books (`sysio.opreg::recorddel` and `termcheck`, then
`sysio::rcrdduty`) at the advance after it, for the group it keeps on `epochstate` as `previous_group`, and
`sysio.msgch::deliver` accepts a late delivery for the previous epoch only byte-identical to that epoch's
winner, which each acceptance shifts into `outpcons`'s new `previous_epoch_index` and
`previous_winning_checksum`. Both rows gain their fields after the existing ones, so a reader built against
the shorter row still decodes the fields it knows, but a reader built against the new row cannot decode one
written in the shorter layout. Every reader is rebuilt: `sysio.msgch` and `sysio.opreg` read `epochstate`,
and `sysio.opreg` (`flushwtdw`) and `sysio.synd` read `outpcons`. `sysio.opreg::regoperator` and
`joinchain` treat a member of `previous_group` as still seated. No migration is supplied: deploy
`sysio.epoch`, `sysio.msgch`, `sysio.opreg` and `sysio.synd` together on a fresh chain.

### Depot-paced epochs

A chain advances only once it is due: `epochstate` drops `next_epoch_start` and gains `traffic_since` and
`due_at`, both zero while the chain is idle, and each advance opens the next epoch at its own time. Traffic is
recorded by the new `sysio.epoch::notetraffic` (auth `sysio.msgch`, inlined by `buildenv` for rows an envelope
leaves behind, by the new `sysio.msgch::reportqueue` once a strict majority of the seats of the chain's group
reports an outbound backlog on the outpost, and by `resolvedisp` at a dispute's resolution), by `sysio.epoch`'s
handler of the `sysio.msgch::queueout` notification, and by `resendroster`. `reportqueue` keeps its reports in the
new `sysio.msgch::qreports` table.
`sysio.msgch::chkcons` advances a decided epoch once `due_at` has passed, and `rcrdduty` credits one chain
minimum per duty epoch. `epochcfg` gains `traffic_wait_sec` and `late_window_sec`, new `setconfig` arguments after
`epoch_duration_sec`: `due_at` is the later of the epoch start plus the minimum and the traffic plus that wait, and
`sysio.msgch::deliver` takes a late delivery only within the late window from the current epoch's start.
The `epochstate` and `epochcfg` layouts change in place, so every reader is rebuilt: `sysio.msgch` reads both,
`sysio.opreg` reads `epochstate`, and the test-only `epoch_stub` writes `epochstate`. No migration is supplied: deploy
`sysio.epoch` and `sysio.msgch` together, with the rebuilt `sysio.opreg`, on a fresh chain with the matching
`batch_operator_plugin`, which reads `due_at` and `sysio.msgch::outpcons` to push `chkcons`. The plugin adds
`sysio.msgch::reportqueue` to the relay's actions, so an operator whose `@active` has been restricted by a
`linkauth` must let it authorize that action too, or the plugin refuses to start. Its backlog reports read the
outposts' backlog state (Ethereum's new `OPP.pendingOutbound()`; Solana's `OutboundMessageBuffer.attestation_count`
and `LatestOutboundEnvelope.epoch_index`, which need no program change), so the Ethereum outpost deploys with it.

### Governance advance of an undecided epoch

`sysio.epoch::advance` under `sysio.epoch`'s own authority refuses an active outpost whose current epoch has not
reached consensus, which it reads from `sysio.msgch::outpcons`, so `sysio.epoch` is rebuilt with any change to that
row. `sysio.msgch`'s advances are unchanged. No state changes: deploy `sysio.epoch` alone.

### Books close once the late window passes; the next group reports a backlog

`sysio.epoch` gains `closebooks` (auth `sysio.msgch`), which `sysio.msgch::chkcons` inlines once the previous epoch's
late-delivery window has passed while its books are open: it closes them as `advance` does and empties
`previous_group`, so the next advance skips them and the epoch takes no late delivery after. `sysio.msgch::reportqueue`
also takes a report from a member of the chain's next group, tallied toward that group's own strict majority of its
seats. No state changes: deploy `sysio.epoch` with or before `sysio.msgch`, with the matching
`batch_operator_plugin`, which pushes `chkcons` once the late window has passed and lets a next-group member report.

## The two rules for future changes

1. **A contract that gains an action `advance` inlines deploys BEFORE
   `sysio.epoch`.** Otherwise the new caller reaches an old callee that cannot
   dispatch it, and every advance aborts.
2. **A contract whose new state the gate must reserve deploys AFTER
   `sysio.epoch`.** Otherwise the new writer commits state the old gate does not
   know to reserve, and the gate authorizes what the treasury cannot cover.

**The two edges point in OPPOSITE directions along the dependency arrow, so they
cannot be collapsed into one inequality.** State them separately:

- **Call edge — `callee_version >= caller_version`.** The contract that RECEIVES
  an inlined action upgrades first, because the new caller emits an action the
  old callee cannot dispatch.
- **Table edge — `reader_version >= writer_version`.** The contract that READS
  the new state upgrades first, because the new writer commits state the old
  reader does not know to account for.

A sentence that says "the caller must never be older than the callee" inverts
the first one, and following it produces exactly the epoch-new / callee-old
state that aborts every advance.

## Staged rollout (when one transaction is not possible)

Derive the order from the two rules above for the edges a release actually
changes. For the edges on `advance`'s path today, and the one `sysio.bond::accept` adds:

| Edge | Why |
|---|---|
| `sysio.opreg`, `sysio.chalg`, `sysio.msgch` before `sysio.epoch`, when the release adds or changes an action `advance` or `tickeconomy` inlines into them | Call edge: the new clock would otherwise reach a callee that cannot dispatch the action, and every advance or tick aborts. |
| `sysio` (`sysio.system`) before `sysio.epoch`, when the release adds or changes `rcrdduty` / `accrueepoch` / `payepoch` / `settleduty` | Call edge: the new clock would otherwise reach a `sysio.system` that cannot dispatch the action, and every advance or tick aborts. |
| `sysio` (`sysio.system`) before `sysio.opreg`, when the release adds or changes `forfeitduty` | Call edge: `termcheck` inlines it inside `advance`, so an old `sysio.system` aborts every advance that evicts, and every `regoperator` that forfeits an earlier registration's duty. |
| `sysio.epoch` and `sysio.kicker` before `sysio.system`, when `sysio.system` gains state the emissions gate must reserve (as `payclaimtot` reserves unclaimed `payclaims`) | Table edge: the old gate counts the new backing as spendable, so a later pay period can double-commit it and leave credited claims underfunded; an old kicker counts it as available treasury and `kick` can draw it. |
| `sysio.epoch` before `sysio.msgch`, when the release adds or changes an action `chkcons` (`advance`, `closebooks`) or `buildenv` / `reportqueue` / `resolvedisp` (`notetraffic`) inlines into `sysio.epoch` | Call edge in the other direction. |
| `sysio.chalg` before `sysio.msgch`, when the release changes `slashop` or the authority it accepts | Call edge: `sysio.msgch`'s acceptance of an epoch's winner inlines `slashop` under `sysio.msgch@active`, so a `sysio.chalg` that refuses it aborts each `deliver`, `chkcons` or `chkdispute` that accepts a winner while a non-canonical delivery is on record. |
| `sysio` (`sysio.system`) before `sysio.bond` | Call edge: `accept` on a request from a `sysio.*` issuer sends `sysio::addsubjex`, and the dispatcher rejects an action the deployed contract does not define, so every such `accept` aborts. |

When a release changes both directions of one pair, the two contracts are a
compatibility-coupled set and must deploy in one transaction; if they do not fit,
make the change layout-compatible so that either intermediate state is safe, or
raise `max_transaction_net_usage` first.

A reader that meets a KV key the new writer has not created yet reads the
default from `get_or_default` — the correct answer while nothing is written, and
the absent-key case rather than the short-decode one (see
[above](#why-a-mixed-version-is-not-merely-degraded)).

## Downgrades

### No-expiry claim layouts (WIRE-339 / WIRE-353)

This pre-launch change requires fresh state for the changed serialized layouts. Operator
pay (`sysio.system::payclaims`), per-token returned collateral and credited yield
(`sysio.opreg::remitclaims`), and DClaim pending/unmapped balances omit expiry fields and
indexes. DClaim also removes the claim-window field from `capcfg` and the `setclmwindow`
and `flushexpired` actions. There is no in-place table migration or compatibility shim.

Operator pruning and re-registration preserve any earned but uncredited shadow yield in
`sysio.opreg::yielddebts`, keyed by account and token. `claimyield` can collect this debt
without an operator record, only to the original account's WIRE remit and only within
that token's received-yield pool. Debt does not accrue again or expire; rounding dust
remains owed until backing is available. A full WIRE remit rejects collection atomically.
These system-funded rows deliberately retain storage until the beneficiary collects them.

`sysio.reserv` and `sysio.uwrit` are retired by the syndication architecture. Do not
restore their old sweep actions or deployment edges. `sysio.bond` already retains unpaid
claims, and its paid-only cleanup remains unchanged.

Before any separately designed rollback, stop all affected claim writers and settle or
explicitly preserve every liability, including archived yield debt and unlinked DClaim
credits. Restoring the old ABI alone cannot decode these rows. DClaim's finalized
`imported_complete` flag must remain set when adapting `capcfg`; restoring its old claim
window must never reopen imports. Removal of an inline action requires retiring its
callers first; addition requires deploying the callee first. Fresh-state bootstrap must
use a matching contract set and generated SDK interface.

**A downgrade is not the upgrade run backwards. It is a data-migration problem
first, and a code-ordering problem second** — because by the time you want to
roll back, the claim tables may hold value that only the NEW code can pay out:

| Table | Contract | Paid out by | Stranded when that contract rolls back |
|---|---|---|---|
| `payclaims` | `sysio.system` | `claimpay` | earned epoch pay |
| `wireclaims` | `sysio.bond` | `claimwire` | WIRE yield earned by underwriters and issuers, banked at `claim` per account and issuer |
| `remitclaims` | `sysio.opreg` | `claimremit` | debited operator collateral |
| `yielddebts` | `sysio.opreg` | `claimyield`, then `claimremit` | banked yield retained after operator removal |
| `pclaims`, `unmapped` | `sysio.dclaim` | `claim`, after `linkswept` for unlinked credits | rewards and imported credits |

These rows record obligations, including earned yield that its pool cannot yet cover.
Rolling back without preserving them can strand both backed claims and unpaid yield debt.

There is also a live-writer hazard with no upgrade counterpart: rolling
`sysio.epoch` back while the new `sysio.system` is still deployed lets `payepoch`
keep CREATING claims that the reverted gate does not reserve, so the treasury
resumes double-committing while the pile of unreachable claims grows.

The safe procedure is therefore:

1. **Quiesce the credit writers** so no new claim rows appear.
2. **Drain or migrate the claim tables** — claimants pull, or the balances
   are migrated. This step is the one that actually gates the rollback, and it
   cannot be completed unilaterally: a claimant who never claims holds it open.
3. **Roll back the coupled set in the mirror of the upgrade order** — the writer
   is retired before the reader that accounts for it, and the caller before the
   callee it would otherwise inline into.
4. **Roll `sysio.opreg` back only once its remits are handled, and `sysio.bond`
   only once its `wireclaims` are drained.**

**A live chain with uncooperative claimants is not safely downgradeable** by
code order alone. If a rollback has to happen anyway, the outstanding balances
are a liability to settle deliberately, not a detail the deploy sequence
absorbs.

## PR 662 follow-on pre-launch deployment

Deploy this revision on fresh state and regenerate the OPP models and SDK contract types together.
There is no migration or compatibility path for earlier development deployments. Recreate development
clusters rather than decoding their former configuration and emissions rows.

The external staking-reward message, dispatch, DClaim reward cursor/counter, T5 bonus funding action
and shortfall counter, and LIQ bonus actions/configuration are removed. Funded pre-launch imports,
LIQ earned-yield distribution and their normal claim actions remain.

`sysio.synd::setconfig` requires `min_desyndicate` as an ordinary uint64, and `syndconfig` stores it
as an ordinary field. Bootstrap schema version 1 contains chains, tokens, LIQ pools and syndications;
it has no external-reserve or underwriting configuration.

Custody tolerance adds an ordinary `uint32 custody_shortfall_bps` field to `setconfig` and `syndconfig`.
Deploy on fresh pre-launch state and regenerate SDK contract types. Supply zero for strict backing on
other pairs and 100 for LIQETH's 1% shortfall allowance. This is part of the existing per-pair row;
there is no compatibility table or migration. Every later `setconfig` must preserve the intended value.

## WIRE-382 pre-launch deployment

This change extends the persisted `snapconfig` row from `min_providers` to
`(min_providers, block_spacing)` and extends `setsnpcfg` by the same required field. There is no in-place
row migration, compatibility shim, or mixed-version contract/node interface. Bootstrap fresh state with
matching system-contract artifacts, native nodes, and generated SDK types, then initialize the two-field
configuration before enabling snapshot providers or endpoint bootstrap.

Nodes read the two-uint32 `snapconfig` KV row directly once at startup, defaulting to 25,000 blocks
when it is absent. Governance may change any positive uint32 interval, but operators must restart
provider and serving nodes afterward. Small values are for testing; production should use much larger
values to avoid excessive snapshot overhead. Grace is `floor(min(block_spacing, 25000) / 2)` blocks.
At startup, provider nodes create or reuse the
exact automatic request shape, removing requests with the reserved `snapshot-provider auto` description
when their spacing or bounds differ. For an interval too large to repeat (above half the uint32 height range), all provider-owned
automatic requests are removed and none is created. Manual requests remain untouched. There is no
irreversible-block refresh.

## WIRE-415 pre-launch deployment

Deploy this `sysio.msgch` on fresh state and regenerate the SDK contract types with it. The
`attestations` table's `bystatus`, `bytype` and `byepoch` indexes are replaced by `byqueue`, and a row
written before the change has no `byqueue` entry, so `buildenv` never finds it: a queued
`DESYNDICATE_LIQ` would never ship, and an inbound row would never be erased. There is no migration
path.

## WIRE-439 node-owner registration

Deploy the matching `sysio.roa` and `sysio.msgch` WASMs together in one transaction,
or quiesce inbound dispatch until both are installed. ROA's ABI adds the self-inline
`nodeownfin(owner, tier)` allocation action; stored-row layouts are unchanged.
Mixed revisions are not compatible: old MSGCH creates
the account before new ROA rejects it, while new MSGCH leaves creation to ROA.
Do not process node-owner claims between separate deployments. Preserve both
contracts' privileged status and the default inline-depth limit.

Claim traces contain `nodeownreg`, native `newaccount`, `nodeownfin` and
`recordlink`; `newnameduser` is called internally and emits no separate action trace.
Index registration outcomes from `nodeowners`/`nodeownerreg`, not the presence
of a `newnameduser` trace. The external `nodeownreg` payload is unchanged.

Deploy the new-account-only Hub and Tools companions with this pair. Existing
memberships and historical audit reason values remain readable; this update does
not remediate previously bound links or release escrowed NFTs.

## Strict depot inbound attestation dispatch

`sysio.msgch` adds the independent `inpending` table; no existing row layout or action signature
changes. Deploy its new WASM and ABI together. A blocked majority envelope keeps the source chain
in its current epoch and retains its exact bytes and checksum, even if operator eligibility changes.
After installing a handler-capable upgrade, retry `sysio.msgch::chkcons(chain_code)`. A blocked
dispute keeps its existing vote/pause state and is retried through `sysio.chalg::chkdispute`.
Do not roll back to a contract that ignores `inpending` while this table contains a winner: the old
code could re-tally a different envelope or consume a type without handling it. Inspect `inpending`
and the dispatch diagnostic before coordinating source/destination upgrades.


## Native swap order controls (pre-launch)

Bootstrap fresh state with matching `sysio.swap`, `sysio.msgch`, `sysio.liq`
and `sysio.synd` artifacts and their generated client types. `sysio.swap` owns
`swaporders`; LIQ's `ordmove` and syndication's `desyndorder` decode its shared
`order_record`, including the independent origin `source_revision`. The message
channel dispatches delta updates and admits conversion snapshots. These four
contracts form the deployment set for native swap controls. Both relay plugins
remain unchanged.
