# Becoming a block producer on WIRE

This guide is for an operator who wants to produce blocks on WIRE. Every step below is
**self-service**: you sign each action with your own account, and nothing on this path requires a
vote, a governance action, or anyone's approval. Once you have bonded collateral and registered
your keys, the chain schedules you automatically by rank.

There are two ways onto the schedule, and this guide covers the second:

- **Genesis producers** are placed in the schedule when a chain is bootstrapped. They are
  registered as *bootstrapped* operators, which only the registry contract itself can do.
- **Collateral-backed producers** post a bond in `sysio.opreg` on WIRE and earn a schedule
  position by rank. That is the open path, and it is the one described here.

## What you need before you start

| | |
|---|---|
| A WIRE account | The account that will produce blocks. Its `active` permission signs everything below. |
| An Ethereum key and a Solana key | Used only to link your WIRE account to each active outpost chain (step 1). No collateral is posted on those chains. |
| The required collateral, held on WIRE | The tokens `sysio.opreg`'s configuration lists, typically shadow LIQ (`LIQETH`, `LIQSOL`) and/or `WIRE`. |
| A machine running `nodeop` | Reachable by the peer network, with your signing keys available to it. |

You must bond **every** token the network requires, not just one. The requirement lives in
`sysio.opreg`'s configuration (`opconfig.req_prod_collat`) as a minimum per token, and
eligibility needs every one of them met. Posting extra of one token buys you nothing for another.

## Step 1 — Link your outpost addresses

```
sysio.authex::createlink(chain_kind, account, sig, pub_key, nonce)
```

Sign this once per active outpost chain, with your Ethereum and Solana keys respectively.
`regoperator` refuses an account that lacks a link for any active outpost chain.

The `nonce` is a millisecond timestamp and is rejected if it is more than ten minutes old, so
generate it at signing time.

## Step 2 — Register as a producer operator

```
sysio.opreg::regoperator(account, OPERATOR_TYPE_PRODUCER, is_bootstrapped = false)
```

Signed by your own account. `is_bootstrapped` must be `false`; setting it `true` requires the
registry contract's own authority and is reserved for genesis producers. During chain bootstrap,
the bootstrap process explicitly pushes those privileged `regoperator` actions as
`sysio.opreg@active`; the registry does not create genesis rows by itself.

You are now registered but not yet eligible. Your status stays `UNKNOWN` until the bond arrives.

## Step 3 — Post your collateral on WIRE

Read `opconfig.req_prod_collat` for the tokens and minimums, hold those tokens on WIRE, and bond
each one:

```
sysio.opreg::deposit(account, token_code, amount)
```

Signed by your WIRE account's `active` permission (`owner` or a permission beneath `active` is
refused), one `token_code` per call: `WIRE` or a shadow LIQ symbol such as
`LIQETH` or `LIQSOL`. The action requires an existing non-bootstrapped operator row, transfers the
token into `sysio.opreg` inline, and credits your balance. Collateral is held only on WIRE;
nothing is deposited on the outpost chains.

When every required token is at or above its minimum, your operator status flips to `ACTIVE` on
its own. No producer rank exists yet: the first score is written only after the producer row and
active finalizer key are created in steps 4 and 5.

You can top up at any time. Your bond multiplies your score, so collateral above the minimum raises
your rank as soon as it lands. Once your producer row exists, every balance change rescores it, so
falling below a minimum costs you your rank at once.

## Step 4 — Register your block-signing key

```
sysio.system::regproducer(producer, producer_key, url, location)
```

Use `regproducer2` instead if you want a multi-key block-signing authority rather than a single
key. The `url` is where you publish information about your operation. `location` sets your place
in the production order: each new schedule runs in ascending `location`, account name breaking
ties, so producers next to each other in that order take consecutive rounds. It has no effect on
rank or on the per-block rate. To move, repeat the registration action you used, `regproducer` or
`regproducer2`, with your current URL and signing key or authority and the new `location`. The
change applies the next time the set of scheduled producers changes; a running schedule is never
reordered on its own.

Your first registration also takes a **registration order** from a chain-wide counter, which breaks
ties between equal scores. Registering again, or parking and returning, keeps it.

It also moves 4,576 bytes of RAM from the system pool to your account. Permissions and their action
links are billed to your own account, and a new account's RAM has room for none, so this is what pays
for the keys producers usually add: a claim key for `claimpay` and `claimremit`, the snapshot key a
provider node votes with, an operations key, extra `owner`/`active` keys. Producer rows are never
erased, so the grant comes once per account; genesis producers, which keep a single key, receive none.

Creating a producer row, or reactivating one parked with `unregprod`, succeeds only after
`sysio.opreg` reports your account as an `ACTIVE` producer that meets the live minimums. Calling
`regproducer` or `regproducer2` before admission cannot create or reactivate the row. Genesis
producers are the explicit collateral exception because the bootstrap process registers their
operator rows as bootstrapped and `ACTIVE`.

An already-active producer row may still update its URL, location, or signing authority if a later
minimum increase puts its bond below the new bar. That update allocates no new producer row and
does not restore schedule eligibility: the live collateral check still keeps its rank demoted until
the bond is topped up. A multi-key authority is limited to five keys so one block cannot force
unbounded signature verification.

## Step 5 — Register a finalizer key

```
sysio.system::regfinkey(finalizer_name, finalizer_key, proof_of_possession)
```

This is a BLS key with its proof of possession, generated with `sys-util`:

```bash
sys-util bls create key --to-console
```

Two rules matter here. The key must be **globally unique**, so you cannot reuse another producer's
key or share one across accounts you control. And the first key you register is activated
automatically; if you later register additional keys, `actfinkey` chooses which one is active and
`delfinkey` removes one. At most five keys may be retained at once; deleting an inactive key frees
a slot for the next rotation. These bounded rows are billed to `sysio`, so the producer account
does not need RAM merely to register or rotate finalizer keys.

A producer without an active finalizer key can never be scheduled, because it could not take part
in finality.

## Step 6 — Run your node

Start `nodeop` with your producer name and both keys available to it, the block-signing key and the
finalizer key. The node must be peered into the network and caught up before its first slot
arrives, or it will simply miss the round.

## What happens next

Nothing. That is the point.

Rank is **position in a score-ordered index**, derived by iteration rather than assigned by any
action. The chain rebuilds the schedule at most once every 120 block slots, roughly a minute; at
that point the highest ranked eligible producers become the active schedule, and the finalizer
policy is rebuilt to match. If your score puts you in the top 21 you are scheduled, and you begin
producing in your slot. Rank decides only whether you are among the 21; your `location` decides
where in the round you produce.

To hold a position at all you need three things at once: an active producer row, an `ACTIVE`
producer operator registration backed by collateral, and an active finalizer key. Missing any one
of them means no position, no pay, and no schedule slot.

Two of those are worth watching after you are already running. A finalizer key that is removed or
deactivated costs you your position immediately, however large your bond — the chain measures a
producer it cannot schedule as one that holds no rank at all. And the collateral requirement is a
governance setting, so it can be raised after you have bonded: if that happens your registration
stays `ACTIVE` and nothing is taken from you, but you hold no rank until you top up to the new
minimum. A raised minimum reaches the table through a background rescore rather than all at once,
and the schedule keeps being rebuilt while that runs — ranking converges over a few rounds rather
than switching in one step, so expect a short window where positions reflect a mix of the old and
new minimum.

A **lowered** minimum works the other way and is worth knowing about: it does not promote you on
its own. If you fell below the bar and governance later lowers it under your bond, your operator
status is only re-evaluated when your balance next moves — so make any deposit, however small, to
be picked back up.

## How your rank is scored

A score orders producers **within a tier**. Tier always beats score, so no amount of seniority or
collateral lifts a producer out of the tier it is in.

There are three, and they sort in this order:

| Tier | Who is in it |
|---|---|
| **healthy** | Every qualifying producer that posted its own bond. |
| **bootstrapped** | The genesis producers a chain launches with. |
| **demoted** | Producers currently being penalised for unserved rounds, plus anyone not presently eligible at all. |

Healthy sorting **ahead of** bootstrapped is the whole design of the hand-over. Genesis producers
are the network's always-on backup: they are ACTIVE by fiat, they hold no bond to measure, and the
miss machinery never terminates them, so the chain always has someone able to produce. But any
community producer that qualifies outranks all of them. They fill the schedule only while there are
too few community producers to fill it, and they yield those slots automatically as real producers
arrive. Nobody has to vote them out, and there is no flag day.

```
score = M x (seniority + snapshot credit + base)
```

| Term | What it is |
|---|---|
| M | Your bond divided by the required minimum, taken as the **minimum** across every required token, counted in hundredths. Linear and uncapped, so bonding above the minimum raises your rank; below 1x you hold no rank at all. Bootstrapped producers hold no bond and count as 1x. |
| Seniority | Your time in the schedule, counted in whole hours. Each round that pay counts adds the scheduled time since the last round it counted, up to one rotation of the schedule, so a day in the schedule is a day of seniority at any schedule size and a reordered schedule never credits a rotation twice. A round you do not serve costs a penalty, seven days by default, down to zero. |
| Snapshot credit | Snapshot attestations that reached quorum in the current pay period, worth three days at full credit by default. |
| Base | Seven days by default, the same for everyone, so a producer with no seniority still scores and standbys rank by stake. |

Everything in the parentheses is multiplied by M, so snapshot credit is worth more at a larger stake
and a miss costs M times the penalty. Ranking by M gives the same order as ranking by each producer's
share of the total stake, since every producer would be divided by the same total.

A standby at k_s times the minimum overtakes an incumbent at k_i with seniority S only when
k_s x base > k_i x (S + base). With the 7-day base, a standby needs this multiple of the
incumbent's stake:

| Incumbent seniority | Stake needed to overtake |
|---|---|
| 30 days | about 5.3x |
| 1 year | about 53x |
| 2 years | about 105x |

Stake moving producers around inside the top 21 changes nothing: membership changes only when a
producer crosses the 21st position, and a running schedule keeps its order.

Equal scores rank by registration order, earliest first.

Seniority is kept while you are parked, on standby or demoted, but it grows only in rounds you are
scheduled for. Termination or slashing resets it to zero and clears your registration order. A
terminated producer that bonds again takes a new order with `regproducer`, and accrues no seniority
until it does.

Three further factors, relay, API and benchmark service, exist in the configuration at zero weight.
They stay at zero until the chain can observe them; a self-declared factor would only be a source
of free points.

Snapshot service is optional. While you hold one of the top 30 rank positions you can vote snapshot
hashes, with no registration: give your provider node the key of a `snapshot` permission linked to
`votesnaphash`, and it votes for you. Vote rows are billed to `sysio`; the permission and its link
come out of the RAM your first registration granted (see
[snapshot attestation](snapshot-attestation.md)). Only votes that reach quorum are
credited, so running a provider node alone earns nothing. The credit is a rating of the CURRENT pay period and
is stamped with it, so it expires at the period boundary rather than being consumed when you leave:
attestations you earned this period still count if you park and come back inside it, and none of
them survive into the next one. Blocks already counted toward your pay behave the opposite way,
because they are earnings rather than a rating.

## Getting paid

Producers are paid **per counted block**. A block you produce is counted, but only one round per
rotation of the schedule counts: if a schedule change gives you a second round in the same
rotation, its blocks are not counted. Each counted block earns the same rate, computed as the
active share of the producer pool divided by the period's slot count. A block you miss is never
counted, and that pay stays in the treasury rather than being handed to whoever did produce.

Positions 22 and beyond, up to a configured end rank, are **standbys**. They draw a retainer from a
separate slice of the pool, decaying linearly with position, so the network keeps a ready bench.

Counted blocks are not forfeited. If you are not payable when a payout runs — parked, demoted, or
temporarily under-collateralized — your count is held rather than cleared, and it is paid at the
first payout after you are payable again. Unregistering right after producing and
re-registering before your next round costs you nothing provided you still meet the admission
requirements; if governance raised a collateral minimum while you were parked, top up first.

Termination does not forfeit them either, but re-registering alone does not make you payable:
termination credits your whole bond to your `claimremit` claim, and `regoperator` starts a new
`UNKNOWN` registration with no bond. Cancel any withdrawal still queued from before termination with
`cancelwtdw`: the queue is per account, so it would reserve part of the new bond and be paid out of
it when it matures. Then post every required bond again, and call `regproducer`: termination reset
your seniority and registration order, and you accrue seniority again only once you register again.
If your producer row was parked, the call is also what makes you payable. The held blocks are paid
at the first payout after that. Slashing is the exception: a slashed producer can never be payable
again, so any blocks it produced and was not yet paid for are forfeited.

The one bound worth stating: a payout walks the ranking from the top and stops after a fixed number
of rows, far below which no producer is paid anything anyway. Settling held blocks therefore
requires you to be back within that reach, which is roughly twenty times the paid band — so in
practice it means being a ranked producer again, not a specific position.

Claim what you have earned with `claimpay`.

## Staying in the schedule

A **round** is your entire slot window. You **served** it if you produced at least a threshold
number of its blocks — six of twelve by default. Anything less counts against you, whether you
delivered nothing or delivered five: holding a slot and covering half of it is the bar, and a node
that routinely delivers a fraction of its window is not carrying the slot it holds.

There is one gate. Miss the bar on **three rounds in a row** and you are demoted; serve one round
and the streak resets to zero. Both numbers are configurable, and setting the block threshold to
zero relaxes the bar to "produced anything at all".

Only rounds you were actually scheduled for count, so time spent off the schedule neither helps nor
hurts you. The streak is consecutive rather than a rate, so it measures whether you are down right
now, not what your record looked like last week.

Demotion is categorical: it moves you into a tier that no amount of seniority or collateral climbs
out of, and the next rebuild drops you from the schedule.

There are two ways back, and which one applies depends on whether you still hold a slot:

1. **Serve a round.** This is the way back *while you are still scheduled*, which happens more often
   than you might expect — demotion and rescheduling are separate events, and the schedule floor can
   hold that gap open. Serving clears the streak and the demotion together.
2. **Call `regproducer` again.** This is the way back *once the schedule has actually dropped you*,
   and it is refused as a pardon while you are still in it. Off the schedule there are no rounds
   left to serve, so this clears the streak along with the demotion; re-supplying your signing key
   is what makes it a statement of readiness. There is no cooldown and no waiting period. If the
   producer row was parked, reactivation also rechecks operator status and the live collateral
   minimum, so top up before calling it when the bar has moved.

Neither door returns the seniority the unserved rounds cost.

The schedule check is what keeps the second door honest. `regproducer` costs nothing but a
signature and can be repeated, so if a scheduled producer could call it to erase a demotion, an
absent operator would simply run it on a timer and hold its slot without ever producing.

One subtlety worth planning around: even a single unserved round short of demotion costs the miss
penalty, and if that drops you below the last scheduled position you stop being scheduled — without
being demoted. Off the schedule you accrue nothing, so you return when your score again outranks
the last scheduled producer: when one leaves or loses seniority, or when more collateral or snapshot
credit lifts you.

Changing either threshold re-derives every producer's standing as the rescore sweep drains, so a
lowered limit binds on streaks that already breach it and a raised one releases the producers now
under it. It is not applied only to rounds missed from that point on.

## Leaving, voluntarily or otherwise

- **Park** with `unregprod`. Your bond is untouched and your operator status stays `ACTIVE`; you
  simply hold no schedule position. `regproducer` brings you back at the position your bond,
  seniority and registration order earn after rechecking current admission; a minimum raised while you were
  parked requires a top-up first. Parked time adds no seniority.
- **Withdraw** with `sysio.opreg::withdraw(account, token_code, amount)`. The request is queued
  rather than immediate (`cancelwtdw` cancels it before it flushes); once it flushes at an epoch
  advance, the funds are credited to a per-token claim that you pull with
  `sysio.opreg::claimremit(account, token_code)`. Once your balance falls below the minimum for
  any required token you leave `ACTIVE` and the schedule drops you at the next rebuild.
- **Collect shadow yield.** Bonded shadow LIQ keeps earning WIRE yield: each bonded unit earns
  what one unit of that shadow token earns in `sysio.liq`, from the moment it is bonded until it
  leaves your balance. `sysio.opreg::claimyield(account, token_code)` credits what you have
  earned to your WIRE claim, which you pull with `sysio.opreg::claimremit(account, WIRE)`. Yield
  earned before a slash or a withdrawal stays claimable. Yield credits are always backed by WIRE
  the registry has already pulled from `sysio.liq`. If `claimyield` reports yield not yet
  covered, anyone can call `sysio.opreg::sweepyield(token_code)` to pull more in once more yield
  is distributed. On termination the covered part is credited to your WIRE claim alongside the
  returned principal. The rest stays owed to you: call `claimyield`, which pulls it in, before the
  registry prunes your terminated operator row after `terminate_prune_delay_ms`. Anything still
  unclaimed when the row is pruned is forfeited. `claimyield` needs no signature, so anyone,
  such as a keeper, can call it for you; the credit only ever lands in your own WIRE claim.
  Shadow stops earning for you when it leaves your bonded balance. After a withdrawal flushes,
  the shadow waiting in your claim row earns for the registry until you call `claimremit`.
  Yield is shared first come, first served: rounding can leave the last claimant up to a few
  atomic WIRE short, and that dust is paid only when later slack covers it.
- **Slashing** is punitive and permanent. A slashed operator's row is never pruned and the registry
  refuses to re-register it, so a slashed account cannot come back. Its seniority is reset.

## A note on schedule size

The chain will not publish a schedule smaller than its safety floor. If demotions or withdrawals
would leave too few eligible producers, it keeps the last good schedule rather than concentrate
block production and finality onto too few nodes. During such a window a demoted producer may keep
its slot, which is exactly the case the "serve a round to recover" rule above exists for.
