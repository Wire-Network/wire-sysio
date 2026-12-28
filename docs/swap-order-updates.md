# Holder and wallet controls for native swaps

The order's linked origin wallet can relax a stalled swap or cancel it with a
transaction on that origin chain. The customer's WIRE account continues to own
the assets. A keeper executes the order-authorized actions on WIRE; an update
does not require another customer WIRE signature.

New order deadlines are Unix timestamps in **seconds**. Both `authorder` and
`proposeord` require a future deadline no more than 30 days after declaration on
WIRE; the exact 30-day boundary is allowed. This bounds destination account-rent
retention and rejects millisecond timestamps before an origin swap is funded.
Approvals, threshold reductions and settlement retain that committed deadline;
updates cannot extend it. The initial customer transaction, OPP messages and relay
plugins are unchanged.

`SWAP_ORDER_UPDATE` identifies the order, its original `terms_id`, the origin
approver and a monotonically increasing source revision. Its two threshold
fields are unsigned reduction magnitudes:

| Field | Effect | Units |
|---|---|---|
| `min_return_delta` | Subtract from the minimum destination LIQ output of the WIRE trade | Nine-decimal LIQ base units |
| `min_native_delta` | Subtract from the minimum final native payout | Nine-decimal native base units; lamports for SOL, 10^9 wei for ETH |

One reduction may be zero. A non-cancel update must lower an applicable minimum;
reductions saturate at one base unit, so independently queued reductions commute
even when their sum reaches the floor. A no-effect update is dropped without
changing the order or its accepted source revision. Once the WIRE trade executed, its LIQ output
is fixed and only a reduction of the native minimum can affect settlement.
The source adapters do not copy or reconstruct WIRE's threshold state.

Distinct valid reductions add: reducing a minimum by 5 and then by 10 has the
same final result as reducing it by 10 and then by 5. Repeating a positive value
under a new source revision applies it again. Replaying an already accepted
revision does nothing. OPP authenticates the committed source stream and keeps
its order. `source_revision` is the origin replay boundary; the independent
`revision` counts previously queued conversion snapshots superseded by the current
terms. The first edit after a snapshot was queued advances this version; further
unsent edits accumulate in that version. Pending orders and executed orders whose
initial conversion has not been queued retain revision zero. No queued message is
modified, and the origin `source_revision` remains independent.

Cancellation uses the same attestation with `cancelled = true`, independently
of either delta. It prevents future execution or conversion requests on WIRE.
It cannot recall an attestation already committed to an outbound envelope or
reverse a completed trade. It is intended to stop an order that is stalled.

An accepted update marks the conversion snapshot as needing emission. The
keeper calls `emitconv` separately, so outbound capacity cannot prevent WIRE
from recording a relaxation or cancellation. `AUTO_CONVERT_LIQ` continues to
carry an absolute native minimum and revision; destination handlers accept a
newer, consistent non-cancel snapshot and preserve terminal status. A matching
authenticated cancellation takes precedence even if its revision is older.

The holder can also sign `sysio.swap::updateorder(holder, id, min_return_delta,
min_native_delta)` with `holder@active`, or call `cancelorder`, including for
origin-approved orders. Local holder edits do not advance `source_revision`, so
queued origin deltas still apply in full. After WIRE execution, cancellation
stops the remaining native conversion request; it does not undo the LIQ trade
or ordinary return.

After its conversion request arrives on the destination chain, the recorded
owner/recipient can directly relax or cancel an unfilled conversion:
`update_auto_conversion` on Solana and
`updateEthSwapOrder` on Ethereum. These controls change only the native minimum
or terminal cancellation flag. Each destination tracks the last raw WIRE
minimum separately from its effective minimum, which includes wallet-local
reductions. A newer WIRE snapshot applies only the decrease from the previous
raw WIRE minimum, preserving all local reductions. No-effect local reductions
are rejected; the floor is one lamport or one nanoETH respectively. Cancellation
cannot reopen, redirect or undo a filled conversion. A received cancellation
from any authorized path is terminal; an unseen remote cancellation cannot
atomically stop an already completed fill.

These optional amendments add no approval or transaction to the initial swap:
the origin transaction still funds and authorizes the swap in one submission.

Ordinary `DESYNDICATE_LIQ` and conversion authorization remain independent
attestations. Desyndication pays the holder's LIQ account even when conversion
is absent or stalled. The holder may move fungible funds; an unexpired,
uncancelled order can settle against a later replenishment of its authorized
account. Neither relay plugin changes.

Non-cancel origin updates use low-priority admission with 10% headroom on both
outposts. Cancellation keeps normal admission. Solana reserves slots and bytes
for the approval and update message types alongside syndication and yield.
Revised non-cancel `AUTO_CONVERT_LIQ` snapshots also leave 10% of the depot's
outbound queue available for ordinary traffic. Revision-zero initial requests
and cancellation snapshots retain normal admission. If admission refuses an
updated snapshot, the holder's amendment remains recorded and the keeper can
retry `emitconv` after capacity is available. These rules bound contention
without per-wallet quotas or source-side copies of the initial terms.

Build the OPP packages from this schema before building the outposts and Tools.
Deploy matching `sysio.msgch`, `sysio.swap`, `sysio.liq` and `sysio.synd`
contracts as one set on fresh pre-launch state. The dispatcher and swap ABI use
the delta fields; LIQ's authorized move and syndication's authorized return both
decode the shared order row, including `source_revision`.
Then publish the generated models and client types through the normal release
pipeline. Standalone consumers need those published packages; a platform build
uses the generated sibling packages directly.
