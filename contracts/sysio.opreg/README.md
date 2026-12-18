# sysio.opreg

The depot's operator registry: who the producers, batch operators, underwriters and challengers are,
the collateral each has bonded, and the outpost chains each batch operator serves.

## Responsibility

- Registers operators and keeps each one's global status (`UNKNOWN`, `ACTIVE`, `SLASHED`,
  `TERMINATED`). A role's status follows its collateral: an operator is `ACTIVE` while its available
  balance meets every requirement of its role (`opconfig`). One bond backs every chain an operator
  serves, and slashing and termination are global
- Custodies depot-native collateral (WIRE through `sysio.token`, shadow LIQ through `sysio.liq`).
  Withdrawals wait in `wtdwqueue` for an economic wait and a consensus wait on each chain they depend
  on; every payout is credited to `remitclaims` and pulled by the operator with `claimremit`
- Records the outpost chains each batch operator serves (`servchains`). A chain's schedule
  (`sysio.epoch`) seats only operators `SERVING` it
- Keeps a rolling delivery log per chain (`dellog`); `termcheck` evicts a batch operator that keeps
  missing its duty epochs on a chain from that chain alone

## Tables

| Table | Type | Description |
|-------|------|-------------|
| `operators` | `kv::table` | One row per operator, keyed by account: type, status, bootstrap flag, collateral balances, timestamps, status reason and the newest `MAX_RECENT_ACTIONS` audit entries. Indexed by type and status |
| `opconfig` | `kv::global` | Eviction rails (`terminate_max_consecutive_misses`, `terminate_max_pct_misses_24h`, `terminate_min_pct_samples`, `terminate_window_ms`), the prune delay, and each role's per-(chain, token) minimum bonds |
| `servchains` | `kv::table` | One row per (chain, batch operator), keyed chain first: `SERVING`, `LEFT` or `EVICTED`, the join time, the last change, the eviction reason and the duty tally the miss rails read. Indexed by account |
| `wtdwqueue` | `kv::table` | Pending withdrawals keyed by request id: the economic epoch each is eligible at and its per-chain consensus waits. Released by `flushwtdw`. Indexed by account |
| `dellog` | `kv::table` | One row per (chain, batch operator, duty epoch) the chain closed: delivered to that chain or missed. Keyed by chain, account and time; rows older than `terminate_window_ms` are pruned oldest-first, across chains through the `bylogid` index and per member by `termcheck`, each leaving its membership's tally |
| `remitclaims` | `kv::table` | Collateral and yield owed to an account, per token, until `claimremit` |
| `yielddebts` | `kv::table` | Shadow yield earned but not yet covered by the yield pool, kept across pruning and re-registration |
| `yieldpool` | `kv::table` | Per shadow token: WIRE received from `sysio.liq` and WIRE already credited |
| `opcounters` | `kv::global` | Next withdrawal and delivery-log ids, and the `flushwtdw` sweep under way: the request id the next flush starts at and the economic epoch the sweep started at |

## Actions

| Action | Auth | Description |
|--------|------|-------------|
| `setconfig` | `sysio.opreg` | Set the eviction rails, the prune delay and the per-role minimum bonds. `terminate_window_ms` must span `terminate_min_pct_samples` duty epochs (one per `epoch_duration_sec`) of every chain's epoch schedule |
| `regoperator` | the account, or `sysio.opreg` | Register an operator. Only `sysio.opreg` registers a bootstrapped one. An account registering itself needs a `sysio.authex` link for every active outpost, except a batch operator, whose links `joinchain` checks. A terminated account registers again once its balances are drained and no schedule seats it, its last seat's books included; the new registration serves no chain and forfeits the account's unsettled batch duty from the earlier one |
| `joinchain` | the operator, or `sysio.opreg` | Serve one active outpost: see below |
| `setevmopkey` | the operator | Reserve an Ethereum signer for one outpost with a wallet proof and an increasing nonce. Leave service and wait for outstanding seats to clear before changing the signer. |
| `clearevmkey` | the operator | Release the signer under the same service restrictions. The last nonce remains recorded. |
| `leavechain` | the operator | Stop serving one outpost: see below |
| `deposit` | the operator | Bond WIRE or a shadow LIQ token |
| `withdraw` | the operator | Queue a withdrawal; it stops counting toward the operator's available balance at once |
| `cancelwtdw` | the operator | Cancel a queued withdrawal |
| `flushwtdw` | `sysio.epoch` | Release matured withdrawals into `remitclaims` (from `tickeconomy`): see below |
| `available` | read-only | An operator's spendable balance for one (chain, token) |
| `processprod`, `processbatch`, `processuw` | `sysio.opreg` | Eligibility transitions after a balance change, decided from the operator's live row |
| `slash` | `sysio.chalg` | Seize the operator's collateral and mark it `SLASHED` |
| `recorddel` | `sysio.epoch` | Record one member's delivery result for a duty epoch of one chain, at the advance after it |
| `termcheck` | `sysio.epoch` | Evict a batch operator from one chain when its rolling log there breaches a rail: see below |
| `terminate` | `sysio.opreg` | Terminate an operator globally: its whole collateral, queued withdrawals included, is credited to `remitclaims` and its queued withdrawals are dropped |
| `claimremit` | the operator | Pull one token's credited collateral or yield |
| `sweepyield` | permissionless | Pull the shadow yield `sysio.liq` owes the registry into its yield pool |
| `claimyield` | permissionless | Credit an operator's earned shadow yield to its WIRE claim |
| `prune` | permissionless | Erase settled operators terminated longer than the prune delay, with their chain memberships, and aged-out `dellog` rows |

## Withdrawals

`withdraw` queues a request with two waits. The economic wait ends `WITHDRAW_WAIT_ECONOMIC_EPOCHS`
economic epochs after the request. The consensus waits are per chain: for each chain the request waits
on, it records that chain's epoch index + `WITHDRAW_WAIT_EPOCHS`. A chain's wait passes once the chain
reaches that index or once its current epoch is decided (its winner accepted, no dispute open on it); an
undecided or disputed current epoch holds the request.

- A batch operator waits on each chain it serves (`SERVING`) and each chain whose group, or its announced
  `next_group`, still seats it (a `LEFT` or `EVICTED` member's remaining seats). Any other
  operator type waits on every chain.
- Only a chain whose epoch has started at the request is waited on. With no chain to wait on, only the
  economic wait applies.

`flushwtdw` (from each `sysio.epoch::tickeconomy`) releases requests in sweeps. A sweep walks the queue
in request order from the head, skips a request a consensus wait still holds, and ends at the first
request whose economic wait had not passed when the sweep started; the next flush starts a new sweep at
the head. A request that matures during a sweep waits for the next one, so every sweep ends however many
requests keep maturing, and the next sweep revisits the requests the last one skipped. One flush releases
at most `MAX_WTDW_FLUSH_PER_EPOCH` requests and skips at most `MAX_WTDW_HELD_SKIPS_PER_FLUSH`; the next
resumes the sweep at the request it stopped on.

## Served chains

A batch operator chooses the outpost chains it serves. Each chain runs its own group, and
`sysio.epoch` seats a chain's group only from `ACTIVE` batch operators whose membership of that chain
is `SERVING`.

- **`joinchain(account, chain_code)`** needs a batch operator that is neither `SLASHED` nor
  `TERMINATED` and an active outpost. An Ethereum roster carries the operator's reserved signer.
  When joining for the first time, an operator with its wallet's funding account can reserve that
  wallet implicitly. Other operators sharing the wallet must prove a distinct signer with
  `setevmopkey`. Solana rosters use the operator's AuthX link. With no membership row the operator becomes
  `SERVING`. A `LEFT` operator that the chain's schedule still seats cancels its leave: it is `SERVING`
  again with its join time and rails unchanged. An `EVICTED` operator rejoins only once that chain's schedule
  holds none of its seats, and a rejoin with no seat restarts the join time. A seat stays in the schedule until
  its epoch's books close: once a replacement group takes its place, it is the chain's `previous_group` until the
  next epoch's late-delivery window has passed and `sysio.msgch::chkcons` closes those books, or the next advance
  does. A chain advances only with traffic, so on an idle chain a seat, and the `regoperator` and evicted
  `joinchain` refusals it causes, holds until enough advances happen (each needs traffic or a
  `sysio.epoch::resendroster`).
- **`leavechain(account, chain_code)`** turns `SERVING` into `LEFT`. The operator draws no new seat on
  the chain and still owes the duty of each seat it holds there, delivering for it with a vote. A group whose
  draw would fall below its seat floor keeps a member that left (`sysio.epoch` README), so on a group with no
  standby a leave holds until another operator serves the chain.
- **`EVICTED`** removes the operator from one chain. `sysio.msgch::deliver` refuses its deliveries on
  that chain and consensus no longer counts one it made, while each seat it holds still counts toward
  the group's majority. A `LEFT` member still delivers its remaining seats.

## Eviction

`sysio.epoch::advance(chain)` closes the books of the epoch before the closing one: it sends `recorddel`
and `termcheck` for each member of the group that served that epoch, so a late delivery made within the
chain's late window (`sysio.epoch` `epochcfg.late_window_sec`) counts as delivered. Each membership keeps a
duty tally: the duties recorded on the chain since the operator's latest join, its misses, and its misses
since the last delivery. `recorddel` adds to it, and
every row the retention sweeps erase leaves its duties and misses, so `termcheck` reads one row however
long the log is. It evicts the operator from the chain when its missed duty epochs since the last
delivery, whatever their age, number more than `terminate_max_consecutive_misses`, or the whole-percent
miss rate of its duties within `terminate_window_ms` is above `terminate_max_pct_misses_24h`. The percent
rail applies only once the tally holds at least `terminate_min_pct_samples` duties (default 20), so one
early miss cannot evict alone; the consecutive rail applies from the first. `termcheck` first erases up to
`MAX_DELLOG_PRUNE_PER_CHECK` of the member's own rows that aged out of `terminate_window_ms`, and while one
is left the percent rail waits for a later check, so its rate never counts a duty from outside the window.
The membership becomes `EVICTED` with the rail as its reason; the operator's status, its bond and its
other chains are untouched. The window may already seat it once more, in the group drawn when its duty
epoch slid out: it cannot deliver that seat, which still counts toward that group's majority, and no group
drawn after the eviction seats it. An `EVICTED` member
is not evaluated again, and it rejoins as a `LEFT` operator does, which restarts the rails.
Bootstrapped operators are never evicted. Governance's `terminate` is the global removal.

The eviction forfeits the operator's unsettled batch duty on the chain (`sysio.system::forfeitduty`):
it is paid nothing for the chain's open or settling pay period, nor for any seat it still holds there,
while its other chains keep paying. Duty on the chain starts again from its rejoin.

A membership ends with its registration: `prune` erases a pruned operator's rows and `regoperator`
erases them when the account registers again. `regoperator` also forfeits the account's unsettled
batch duty on every chain (`sysio.system::forfeitduty` for each), open or settling, whether its old row
is replaced or was pruned, so a new registration is paid only for its own seats.
