# Origin-authorized swap updates

The order's linked origin wallet can relax a stalled swap or cancel it with a
transaction on that origin chain. The customer's WIRE account continues to own
the assets. A keeper executes the order-authorized actions on WIRE; an update
does not require another customer WIRE signature.

`SWAP_ORDER_UPDATE` identifies the order, its original `terms_id`, the origin
approver and a monotonically increasing source revision. Its two threshold
fields are unsigned reduction magnitudes:

| Field | Effect | Units |
|---|---|---|
| `min_return_delta` | Subtract from the minimum destination LIQ output of the WIRE trade | Nine-decimal LIQ base units |
| `min_native_delta` | Subtract from the minimum final native payout | Nine-decimal native base units; lamports for SOL, 10^9 wei for ETH |

One reduction may be zero. A non-cancel update must lower an applicable minimum
and leave both minimums positive; an invalid reduction is dropped without
changing the order or its revision. Once the WIRE trade executed, its LIQ output
is fixed and only a reduction of the native minimum can affect settlement.
The source adapters do not copy or reconstruct WIRE's threshold state.

Distinct valid reductions add: reducing a minimum by 5 and then by 10 has the
same final result as reducing it by 10 and then by 5. Repeating a positive value
under a new source revision applies it again. Replaying an already accepted
revision does nothing. OPP authenticates the committed source stream and keeps
its order; the order's highest accepted revision is the replay boundary.

Cancellation uses the same attestation with `cancelled = true`, independently
of either delta. It prevents future execution or conversion requests on WIRE.
It cannot recall an attestation already committed to an outbound envelope or
reverse a completed trade. It is intended to stop an order that is stalled.

An accepted update marks the conversion snapshot as needing emission. The
keeper calls `emitconv` separately, so outbound capacity cannot prevent WIRE
from recording a relaxation or cancellation. `AUTO_CONVERT_LIQ` continues to
carry an absolute native minimum and revision; destination handlers accept a
newer, consistent snapshot and preserve terminal status.

Ordinary `DESYNDICATE_LIQ` and conversion authorization remain independent
attestations. Desyndication pays the holder's LIQ account even when conversion
is absent or stalled. The holder may move fungible funds; an unexpired,
uncancelled order can settle against a later replenishment of its authorized
account. Neither relay plugin changes.

Non-cancel origin updates use low-priority admission with 10% headroom on both
outposts. Cancellation keeps normal admission. Solana reserves slots and bytes
for the approval and update message types alongside syndication and yield.
These rules bound contention without per-wallet quotas or source-side copies
of the initial terms.

Build the OPP packages from this schema before building the outposts and Tools.
Deploy the matching `sysio.msgch` and `sysio.swap` contracts as a coupled set:
the dispatcher's `onsrcupdate` call and the receiving ABI use the delta fields.
Then publish the generated models and client types through the normal release
pipeline. Standalone consumers need those published packages; a platform build
uses the generated sibling packages directly.
