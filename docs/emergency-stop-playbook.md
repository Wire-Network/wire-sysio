# Emergency stop playbook

The depot and each outpost carry a freeze of their own (the Andon cord). While a chain is frozen, no
funds leave protocol custody on it; OPP consensus, envelope delivery and epoch advance keep running on
every chain, so funds keep arriving and stay held, and nothing that falls due is skipped. This playbook
is §5.4 of the syndication underwriting specification written out with the exact actions for each
chain. The contracts behind it are described in [`sysio-synd.md`](sysio-synd.md) (The emergency stop),
[`sysio-bond-integration.md`](sysio-bond-integration.md) (The emergency stop) and
[`contract-upgrade-order.md`](contract-upgrade-order.md); the Solana side in wire-solana's
`opp-outpost-technical-spec.md` §7.19 and §8.10; the Ethereum side in wire-ethereum's `docs/deploy.md`
(Syndication pool, Pause).

| Chain | The freeze | Pulled by | Cleared by |
|---|---|---|---|
| Depot | `sysio.andon` `cord` row, `pulled` | `sysio.andon::pull`: delegates of `sysio.andon@pull` | `sysio.andon::clear`: delegates of `sysio.andon@clear` |
| Solana | liqsol-core `GlobalState.frozen` | `set_frozen(true)`: `GlobalConfig.panic` or `GlobalConfig.admin` | `set_frozen(false)`: the same two |
| Ethereum | OpenZeppelin `paused()` on `SyndicationPool`, `LiqEthToken`, `StakingModule` | `pause()`: any holder of the `panic` role (the deploy's `panicAccount` and the admin) | `unpause()`: the same |

The three are independent: pulling one changes nothing on the others. When unsure whether a fault
crossed chains, pull all three.

## Values used below

Every command reads these shell variables. Fill them in before launch and keep them with this
playbook; they do not change between incidents unless an account is replaced.

| Variable | Value |
|---|---|
| `DEPOT_URL` | HTTP endpoint of a depot producer node (`clio -u`) |
| `PANIC` | the depot panic account, delegated by native `updateauth` |
| `JUDGE` | the depot judge account, which `sysio.bond@rslvvalid` and `@rslvinvalid` delegate to |
| `SOL_RPC` | Solana RPC URL of the outpost's cluster |
| `SOL_PANIC_KEYPAIR` | keypair file of the Solana panic account (`GlobalConfig.panic`) |
| `SOL_ADMIN_KEYPAIR` | keypair file of the Solana admin (`GlobalConfig.admin`) |
| `SOL_CRANK_KEYPAIR` | any funded Solana keypair: it signs `pay_pending_desyndication` |
| `ETH_RPC_URL` | Ethereum RPC URL of the outpost's network |
| `SYNDICATION_POOL`, `OPP_INBOUND`, `OUTPOST_AUTHORITY`, `OUTPOST_MANAGER` | the `SyndicationPool`, `OPPInbound`, `OutpostManagerAuthority` and `OutpostManager` entries of the outpost deploy's `addressFile` |
| `LIQETH_TOKEN`, `STAKING_MODULE`, `LIQETH_AUTHORITY` | the `LiqEthToken`, `StakingModule` and `LiqEthAuthority` entries of the liqEth deploy's `addressFile` |

A few values belong to the incident itself and are set when it happens: `REASON` (why the cord was
pulled, one line), `NOTE` (what was found, one line), `NEW_PANIC` / `NEW_SOL_PANIC` / `NEW_ETH_PANIC`
and `OLD_ETH_PANIC` (when the panic account is replaced), `PAUSE_BLOCK` (the Ethereum block of the
first `pause()`), `REQUEST_ID` (a deferred desyndication being paid), `RELAY_SIGNER` (a Solana
relay signer's public key), and, for an envelope in doubt, `CHALLENGER`, `CHAIN_CODE`, `TOKEN_CODE`,
`EPOCH_INDEX` and `BOND_REQUEST_ID` (see [Holding and ruling](#holding-and-ruling-steps-5-and-6)), and,
for return resolution, `REQUEST_ID`, `HOLDER`, `TOKEN_CODE` and `AMOUNT` (see
[Reconciling](#reconciling-a-desyndication-the-outpost-did-not-pay)). Pair-level custody reconciliation
uses `CHAIN_CODE`, `TOKEN_CODE` and `REPORTED` (verified live custody in base units).

Ethereum transactions below are sent with Foundry's `cast` and a keystore named with `--account`
(`--ledger` works the same way). `SyndicationPool` is not deployed in any environment yet
(wire-ethereum `docs/deploy.md`, Rollout); until it is, skip its lines.

Every `clio get table` is written in the v6 form `clio get table <code> <table> -S <scope>`. The tables
read here (`sysio.andon` `cord`, `sysio.synd` `envelopes`, `ledger`, `syndcursors` and
`returns`, `sysio.bond` `requests`, `sysio.epoch` `epochstate`, `sysio.msgch` `envlog`) are unscoped KV tables stored under
their contract's own account, so the scope is the contract account; rows come back as `{key, value}`.

Depot actions signed by `sysio` are shown as `-p sysio@active`. Where `sysio` is held by a multisig,
propose the same action and data with `clio multisig propose` and execute it once approved.

## Before an incident

Fund each designated challenger with the relevant shadow LIQ token before a freeze, enough for
the request hold bond plus the pair's `challenge_extra`. While frozen, `sysio.liq::transfer`
refuses funding an ordinary challenger account; transfers from an already funded challenger
into protocol custody remain allowed.

Each item is a deploy or upgrade step. An item not done is a freeze that cannot be pulled.

1. **Depot.** `sysio.andon` is deployed privileged before `sysio.swap`, `sysio.liq`, `sysio.bond`,
   `sysio.synd` and `sysio.kicker` ([`contract-upgrade-order.md`](contract-upgrade-order.md)); until it
   exists every reader sees a clear cord. Fund permission storage through a RAM-only ROA policy
   from an existing registered node owner (`ROA_ISSUER`), then delegate and link the actions:
   ```bash
   clio -u "$DEPOT_URL" push action sysio.roa addpolicy "[\"sysio.andon\",\"$ROA_ISSUER\",\"0.0000 SYS\",\"0.0000 SYS\",\"0.0100 SYS\",0,0]" -p "$ROA_ISSUER@active"
   AUTH=$(jq -cn --arg panic "$PANIC" '{threshold:1,keys:[],accounts:[{permission:{actor:$panic,permission:"active"},weight:1},{permission:{actor:"sysio",permission:"active"},weight:1}]} | .accounts |= sort_by(.permission.actor)')
   clio -u "$DEPOT_URL" set account permission sysio.andon pull "$AUTH" active -p sysio.andon@active
   clio -u "$DEPOT_URL" set account permission sysio.andon clear "$AUTH" active -p sysio.andon@active
   clio -u "$DEPOT_URL" set action permission sysio.andon sysio.andon pull pull -p sysio.andon@active
   clio -u "$DEPOT_URL" set action permission sysio.andon sysio.andon clear clear -p sysio.andon@active
   clio -u "$DEPOT_URL" set action permission sysio.andon sysio.andon pullacct pull -p sysio.andon@active
   clio -u "$DEPOT_URL" set action permission sysio.andon sysio.andon clearacct clear -p sysio.andon@active
   clio -u "$DEPOT_URL" get account sysio.andon
   ```
   The last two links put the [account-creation cord](#the-account-creation-cord) on the same two
   permissions. Governance controls the account's active authority before these links exist. The panic
   account signs using its own key but declares `sysio.andon@pull` or `sysio.andon@clear`.
   Privileged `sysio.synd` automatically pulls with `sysio.andon@active` on a custody shortfall;
   that declared permission must exist. Deploy Andon before syndication carries traffic.
2. **Solana.** Upgrade liqsol-core and load the matching IDL in the relay
   (see [Upgrade window](#upgrade-window)). `GlobalState.frozen` occupies retired reserved bytes
   in the deployed 123-byte account; no account-growth migration is required. Name the panic account with the admin keypair
   (`set-panic`, [Solana commands](#solana-commands)) and read it back with `status`.
3. **Ethereum.** Set `panicAccount` in the deploy (or upgrade) config. A fresh deploy maps `pause` and
   `unpause` to the `panic` role from `permissions/outpost.yaml` and `permissions/liqeth.yaml` and
   grants the role to `panicAccount` and to the applying admin. On the outpost only `SyndicationPool`
   is pausable, and since it is not deployed anywhere yet its mapping always comes from
   `permissions/outpost.yaml`. A liqEth environment deployed earlier gets the mapping from the
   permissions-only step `liqeth_20260930.01_permissions` (wire-ethereum `docs/deploy.md`, Rolling the
   panic role out).
4. **Solana relay funding.** Fund the Solana key each `outpost_solana_client` relay signs
   `dispatch_attestations` with (the public key in its `--signature-provider`, logged at start as
   `Signer public key:`) for the rent of the payouts the outpost may store: on a freeze, a custody
   shortfall or a refused settlement, frozen or not (see [Funding](#funding-the-solana-relay-signer)).
5. **Per-transfer maximum.** Set it on every outpost (see [Per-transfer maximum](#per-transfer-maximum)).
   It is a limit, not a switch: the halt is the freeze.

## What stops and what keeps running

### Depot

| While the cord is pulled | Refused or deferred | Still runs |
|---|---|---|
| `sysio.swap` | every action that moves tokens (among them `exchange`, `addliquidity`, `remliquidity`, `withdraw`, `closeext` of a funded deposit, `tickyield` and `accrueyield` with yield owed, `inittoken`) | reads, and actions that move nothing (`sync`, `changefee`, `setyield`) |
| `sysio.liq` | `transfer` to anything but a custody contract (`sysio.bond`, `sysio.synd`, `sysio.opreg`), so holders cannot move shadow LIQ between themselves; `claim` by anyone but a custody contract; `queueyield` | `mint`; transfers into a custody contract; `claim` by a custody contract (it moves WIRE into custody) |
| `sysio.bond` | `claim` | `request`, `addbounty`, `accept`, `hold`, `approve`, `rslvvalid`, `rslvinvalid`, `sweepyield`, `prune` |
| `sysio.kicker` | `kick` returns without paying and without writing: `last_kick` stays where it was, so accrual keeps running and the first paying `kick` after the clear covers it, within the 72-hour catch-up | `setconfig`, `addpool`, `setpool`, `rmpool` |
| `sysio.synd` | the queue step's releases, delivery from `parked` and burns (deferred to the first step after the clear); `desyndicate`, `sweep`, `dropenv`, `sweepyield` (refused: `the andon cord is pulled: funds cannot leave custody`); `linkswept` delivers nothing and returns | intake (`onsynd`, `onyield`, `closeenv`); the queue step's refresh, outcome recording and request issuing; `challenge`; `setconfig`; `importsynd` |
| `sysio.msgch`, `sysio.epoch` | nothing | everything |

A frozen queue step prints `sysio.synd::queue: the andon cord is pulled; releases, deliveries and burns
wait for the clear` and spends none of its budget. On the first tick after clear,
buckets refill for all elapsed epochs, including the freeze, up to their burst cap.
Challenge windows keep counting (they do not extend).

**What the freeze does not cover.** The depot freeze covers syndication and swap custody and the
`sysio.kicker` gifts. Operator collateral and the other depot payouts listed below are a separate concern
and are not frozen:

- `sysio.opreg::claimremit(account, WIRE)` pays through `sysio.token` and runs during a freeze.
- `sysio.opreg::claimremit(account, token_code)` for a shadow LIQ `token_code` pays through `sysio.liq::transfer` to the
  operator, which is not a custody contract, so it IS refused while the cord is pulled; the
  `remitclaims` row stays and is claimed after the clear.
- The WIRE payouts of `sysio.system` (`claimpay`, `claimnodedis`) and `sysio.dclaim` (`claim`) read no
  cord and run.

If an incident involves one of these, the andon cord does not stop it; the owning contract's own
controls (or a contract redeploy) do.

### Solana outpost

| While `frozen` | Refused or deferred | Still runs |
|---|---|---|
| liqsol-core | `synd` (`syndicate_liqsol`), `desynd` (`desyndicate_liqsol`) and `report_liq_yield` refuse with `OutpostFrozen` (6087); a depot `DESYNDICATE_LIQ` is stored as a `PendingPayout` (reason `OutpostFrozen`) instead of paid; `pay_pending_desyndication` refuses | `epoch_in`, `dispatch_attestations` and every other attestation; every instruction outside the syndication surface |

The outpost also stores a `DESYNDICATE_LIQ` while it is not frozen, for three more reasons
(`PendingPayoutReason`, wire-solana `programs/liqsol-core/src/states/pending_payout.rs:33-52` at
bb134198): `CustodyShortfall`, which also freezes the outpost
([A shortfall-triggered pull](#a-shortfall-triggered-pull)); `LegacyUserRecord`; and `SettlementRefused`,
any other chain-state refusal once the recipient resolved, logged as `DesyndicateLIQSettlementRefused
... err_data=<reason>` (`instructions/opp/inbound.rs:5296-5305`). Every one is paid the same way
([Deferred desyndications](#deferred-desyndications)).

`GlobalState.paused` is a different flag with its own meaning; `set_frozen` does not touch it and it is
not the emergency stop. A `DESYNDICATE_LIQ` with request id 0 cannot key a `PendingPayout` and is
recorded unpaid; `sysio.synd` numbers desyndications from 1, so this only happens when the depot and
the outpost have diverged. The relay skips the yield report of a frozen or paused outpost and logs it at info.

### Ethereum outpost

| Contract | `pause()` stops | Keeps running |
|---|---|---|
| `SyndicationPool` | `syndicate` and `realizeYield` (`EnforcedPause`); a depot `DESYNDICATE_LIQ` is stored as a pending desyndication (`DesyndicationDeferred`, reason `OUTPOST_FROZEN`); `payPendingDesyndication` | OPP delivery; views |
| `LiqEthToken` | every liqETH transfer, mint and burn | views |
| `StakingModule` | `batchDeposit`, `topUpValidator` | the rest |

The relay reads `EnforcedPause` from `realizeYield` as expected and logs it at info on every crank, at most
once per chain minimum, until the pool is unpaused. A `DESYNDICATE_LIQ` with request id 0, or with a request id already stored, is
dropped (`DesyndicationDropped`). While the pool is paused a release is stored with no solvency
comparison (wire-ethereum `contracts/outpost/SyndicationPool.sol:620-627` at d4fbb8f8).

**Order on Ethereum.** `SyndicationPool` pays a desyndication with a liqETH transfer. A release the
token or the pool refuses while the pool itself is unpaused (liqETH paused, the transfer returning false
or reverting, an amount above the pool's principal) is stored as a pending desyndication with reason
`SETTLEMENT_REFUSED` (`DesyndicationDeferred`), not paid, and is paid by `payPendingDesyndication` once
the cause clears (for liqETH, once `LiqEthToken` is unpaused). A pool that cannot fund the payout, or
whose projected remaining deficit exceeds `custodyShortfallBps` of the carried depot outstanding,
fails the custody check: the pool
pauses itself and stores the release with reason `CUSTODY_SHORTFALL`
([A shortfall-triggered pull](#a-shortfall-triggered-pull)). Pausing
`SyndicationPool` first and unpausing it last is still the practice: it stores every release under
`OUTPOST_FROZEN` for the whole freeze instead of attempting transfers against a paused token.

**Pause `LiqEthToken` only when the token itself is at fault.** A paused liqETH blocks every transfer,
mint and burn, including the liqETH staking flows; desyndications arriving while only the token is
paused are stored as `SETTLEMENT_REFUSED` and paid by `payPendingDesyndication` after the unpause.

## Pulling the cord

### Depot

```bash
clio -u "$DEPOT_URL" push action sysio.andon pull "[\"$REASON\"]" -p sysio.andon@pull
clio -u "$DEPOT_URL" get table sysio.andon cord -S sysio.andon    # pulled = true, when, reason
```

`sysio` may pull with `-p sysio@active` and its own name as the actor. The reason is cut to 256 bytes.
Pulling a pulled cord changes nothing and prints `sysio.andon::pull: the cord is already pulled;
nothing changes`.

### Solana

```bash
ANCHOR_PROVIDER_URL="$SOL_RPC" ANCHOR_WALLET="$SOL_PANIC_KEYPAIR" npx ts-node scripts/wire-config/emergencyStop.ts freeze
ANCHOR_PROVIDER_URL="$SOL_RPC" ANCHOR_WALLET="$SOL_PANIC_KEYPAIR" npx ts-node scripts/wire-config/emergencyStop.ts status
```

(The script is described in [Solana commands](#solana-commands).) The admin keypair works the same way.
The program logs `set_frozen: frozen=true (was false) by <signer>`; setting it again changes nothing.

### Ethereum

Pull `SyndicationPool` first:

```bash
cast send --rpc-url "$ETH_RPC_URL" --account panic "$SYNDICATION_POOL" 'pause()'
cast send --rpc-url "$ETH_RPC_URL" --account panic "$STAKING_MODULE"   'pause()'
for c in "$SYNDICATION_POOL" "$STAKING_MODULE"; do
  cast call --rpc-url "$ETH_RPC_URL" "$c" 'paused()(bool)'
done
```

Only when liqETH itself is at fault (see "Pause `LiqEthToken` only when the token itself is at fault"
above), also:

```bash
cast send --rpc-url "$ETH_RPC_URL" --account panic "$LIQETH_TOKEN" 'pause()'
cast call --rpc-url "$ETH_RPC_URL" "$LIQETH_TOKEN" 'paused()(bool)'
```

Pausing a paused contract reverts (`EnforcedPause`), which is harmless: it was already frozen.

## The playbook

| Step | Real incident | False alarm |
|---|---|---|
| 1 | Pull the cord on the affected chain ([Pulling the cord](#pulling-the-cord)). Pull the others if the fault may have crossed. | Same. When unsure, pull. |
| 2 | Replace the panic account in case its key is the fault ([Replacing the panic account](#replacing-the-panic-account)). | Skip. |
| 3 | Record the block, the epoch and the last accepted envelope digest on each chain ([Recording](#recording-the-state-of-each-chain)). | Same. |
| 4 | Read the depot's `mismatch` table and each outpost's shortfall records, and compare each outpost's custody with the depot's outstanding shadow ([Comparing totals](#comparing-totals), [A shortfall-triggered pull](#a-shortfall-triggered-pull)). | Same. No new `mismatch` row; readings pass the applicable configured tolerance. |
| 5 | Before each request's challenge window ends, hold every doubtful BONDED request (`sysio.synd::challenge`) or obtain an invalid ruling (`sysio.bond::rslvinvalid`); a doubtful OPEN request can only be ruled. | None. |
| 6 | The judge, or `sysio`, rules each held request (`rslvvalid` / `rslvinvalid`). Invalid envelopes burn as in §4.7 once the cord clears. | None. |
| 7 | Fix and redeploy the faulty contract while still frozen, in the order of [`contract-upgrade-order.md`](contract-upgrade-order.md). | None. |
| 8 | Repair custody and clear the outposts first. Have each repaired outpost emit a post-repair message (or wait for its next one); wait for depot admission, verify its admission and healthy custody report, run governance `reconcile` for every affected pair, verify its incident is erased, then clear the depot cord and do the work that waited ([Clearing](#clearing-outposts-first-then-the-depot)). | Same admission check before clearing the depot. |
| 9 | Continue monitoring admitted messages from each outpost for `mismatch` rows and `SHORTFALL` ([Comparing totals](#comparing-totals)). Record earlier pre-repair sequences reporting the known shortfall as part of this incident. | Same. |
| 10 | Write up the cause and what was burned or returned ([What to record](#what-to-record)). | Write up what triggered the pull. |

Challenge windows keep counting during a freeze. Read `sysio.bond::requests`: a BONDED request
becomes eligible for permissionless approval at `bonded_at + window_sec`; an OPEN request has
no running challenge deadline yet. `approve` ignores the cord. A challenge (BONDED only) or `rslvinvalid`
(OPEN or BONDED) still works after the deadline while the request remains in that state, but approval can win
that race at any time. Once APPROVED, neither intervention is allowed and held items release
after clear. Act before approval eligibility whenever possible. A frozen queue step still issues requests, so `crank` during the freeze gives every WAITING
envelope a request to hold or rule.

### Holding and ruling (steps 5 and 6)

```bash
clio -u "$DEPOT_URL" get table sysio.synd envelopes -S sysio.synd -r -l 50   # chain_code, token_code, epoch_index, state, request_id
clio -u "$DEPOT_URL" push action sysio.synd crank '[256]' -p "$PANIC@active"   # issues the requests of WAITING envelopes
clio -u "$DEPOT_URL" get table sysio.bond requests -S sysio.bond -l 100   # match request_id; state, bonded_at, window_sec; read every result page
clio -u "$DEPOT_URL" push action sysio.synd challenge \
  "{\"challenger\": \"$CHALLENGER\", \"chain_code\": $CHAIN_CODE, \"token_code\": $TOKEN_CODE, \"epoch_index\": $EPOCH_INDEX}" \
  -p "$CHALLENGER@active"
clio -u "$DEPOT_URL" push action sysio.bond rslvinvalid "[$BOND_REQUEST_ID]" -p sysio.bond@rslvinvalid
clio -u "$DEPOT_URL" push action sysio.bond rslvvalid   "[$BOND_REQUEST_ID]" -p sysio.bond@rslvvalid
```

A ruling declares `sysio.bond`'s permission of the same name, never the signer's own account. The
wallet must hold a key that satisfies it: `$JUDGE`'s, or `sysio`'s. Read both authorities and their
action links with `clio get account sysio.bond`.

`CHAIN_CODE` and `TOKEN_CODE` are the `chain_code` and `token_code` objects exactly as the `envelopes`
row prints them, `EPOCH_INDEX` its `epoch_index`, and `BOND_REQUEST_ID` its `request_id`. `challenge`
accepts only an envelope in state REQUESTED, RELEASABLE or DONE whose request is BONDED: a
WAITING envelope has no request yet, so run `crank` first, and an OPEN request is ruled rather than held. `CHALLENGER` must not be `sysio.synd` or `sysio.bond`; contract accounts may challenge. The challenger pays the request's hold bond plus the pair's `challenge_extra`; both transfers go into
custody, so the challenge runs while the depot is frozen. `rslvinvalid` rules a request bonded or not,
so an unbonded envelope in doubt is ruled invalid directly. The queue records each ruling on its next
step; while the cord is pulled the burn of an INVALID envelope waits for the clear.

### Replacing the panic account

- Depot: replacing the two authorities is not enough. A panic account can add a permission beneath
  the one it satisfies and link its action to it, or to `sysio.any` or `owner`; `updateauth` on the
  action's permission neither removes that permission nor moves the link back, so the previous panic
  account could still pull or clear through it. The six writes, and the reasons for each, are the same
  as in [Replacing the judge account](#replacing-the-judge-account):
  ```bash
  PANIC="$NEW_PANIC"
  # AUTH carries the panic account's name, so rebuild it: the commands below read AUTH, not PANIC.
  AUTH=$(jq -cn --arg panic "$PANIC" '{threshold:1,keys:[],accounts:[{permission:{actor:$panic,permission:"active"},weight:1},{permission:{actor:"sysio",permission:"active"},weight:1}]} | .accounts |= sort_by(.permission.actor)')
  clio -u "$DEPOT_URL" set account permission sysio.andon pull "$AUTH" active -p sysio.andon@owner
  clio -u "$DEPOT_URL" set account permission sysio.andon clear "$AUTH" active -p sysio.andon@owner
  clio -u "$DEPOT_URL" set action permission sysio.andon sysio.andon pull NULL -p sysio.andon@owner
  clio -u "$DEPOT_URL" set action permission sysio.andon sysio.andon pull pull -p sysio.andon@owner
  clio -u "$DEPOT_URL" set action permission sysio.andon sysio.andon clear NULL -p sysio.andon@owner
  clio -u "$DEPOT_URL" set action permission sysio.andon sysio.andon clear clear -p sysio.andon@owner
  clio -u "$DEPOT_URL" set action permission sysio.andon sysio.andon pullacct NULL -p sysio.andon@owner
  clio -u "$DEPOT_URL" set action permission sysio.andon sysio.andon pullacct pull -p sysio.andon@owner
  clio -u "$DEPOT_URL" set action permission sysio.andon sysio.andon clearacct NULL -p sysio.andon@owner
  clio -u "$DEPOT_URL" set action permission sysio.andon sysio.andon clearacct clear -p sysio.andon@owner
  clio -u "$DEPOT_URL" get account sysio.andon
  ```
  Where `sysio` is held by a multisig, propose the ten as one transaction. The last four restore the
  account-creation cord's links, which the panic account can move the same way. Afterwards `get account`
  must show `pull` and `clear` with the new authority, `pull` linked to `pull` and `pullacct` and `clear`
  linked to `clear` and `clearacct`; rewrite any permission left beneath either to `sysio@active`, then
  delete it.
- Solana, as the admin:
  ```bash
  ANCHOR_PROVIDER_URL="$SOL_RPC" ANCHOR_WALLET="$SOL_ADMIN_KEYPAIR" npx ts-node scripts/wire-config/emergencyStop.ts set-panic "$NEW_SOL_PANIC"
  ```
- Ethereum, on both access managers. The `panic` role id is read from each manager. On the outpost,
  the deploy's `managerHandoff` moves `ADMIN_ROLE` of `OutpostManagerAuthority` to `OutpostManager` and
  leaves the deployer only the configuration role, so a `grantRole` or `revokeRole` sent straight to
  `OutpostManagerAuthority` reverts. Go through `OutpostManager` instead, signed by the configuration
  role holder: its `grantRole(uint64,address)` grants, and its `execute(address,bytes)` forwards the
  `revokeRole` call to the authority. The liqEth side has no handoff, so its admin calls
  `LiqEthAuthority` directly:
  ```bash
  # Outpost access manager (SyndicationPool), through OutpostManager
  ROLE=$(cast call --rpc-url "$ETH_RPC_URL" "$OUTPOST_AUTHORITY" 'getTargetFunctionRole(address,bytes4)(uint64)' "$SYNDICATION_POOL" "$(cast sig 'pause()')")
  cast send --rpc-url "$ETH_RPC_URL" --account admin "$OUTPOST_MANAGER" 'grantRole(uint64,address)' "$ROLE" "$NEW_ETH_PANIC"
  cast send --rpc-url "$ETH_RPC_URL" --account admin "$OUTPOST_MANAGER" 'execute(address,bytes)' "$OUTPOST_AUTHORITY" \
    "$(cast calldata 'revokeRole(uint64,address)' "$ROLE" "$OLD_ETH_PANIC")"
  # liqEth access manager (LiqEthToken, StakingModule), direct
  ROLE=$(cast call --rpc-url "$ETH_RPC_URL" "$LIQETH_AUTHORITY" 'getTargetFunctionRole(address,bytes4)(uint64)' "$LIQETH_TOKEN" "$(cast sig 'pause()')")
  cast send --rpc-url "$ETH_RPC_URL" --account admin "$LIQETH_AUTHORITY" 'grantRole(uint64,address,uint32)' "$ROLE" "$NEW_ETH_PANIC" 0
  cast send --rpc-url "$ETH_RPC_URL" --account admin "$LIQETH_AUTHORITY" 'revokeRole(uint64,address)' "$ROLE" "$OLD_ETH_PANIC"
  ```
  Then put the new address in `panicAccount` in the deploy config, so the next permissions apply
  grants it rather than the old one.

### Replacing the judge account

Replacing the two authorities is not enough to revoke a judge. A judge can add a permission beneath
the one it satisfies and link its ruling to it, or to `sysio.any` or `owner`; `updateauth` on the
ruling permission neither removes that permission nor moves the link back, so the previous judge could
still rule through it. Rotation is six writes, in this order: replace both authorities, then unlink
each ruling and link it back to the permission of its own name.

```bash
JUDGE="$NEW_JUDGE"
# AUTH carries the judge's name, so rebuild it: the commands below read AUTH, not JUDGE.
AUTH=$(jq -cn --arg judge "$JUDGE" '{threshold:1,keys:[],accounts:[{permission:{actor:$judge,permission:"active"},weight:1},{permission:{actor:"sysio",permission:"active"},weight:1}]} | .accounts |= sort_by(.permission.actor)')
clio -u "$DEPOT_URL" set account permission sysio.bond rslvvalid "$AUTH" active -p sysio.bond@owner
clio -u "$DEPOT_URL" set account permission sysio.bond rslvinvalid "$AUTH" active -p sysio.bond@owner
clio -u "$DEPOT_URL" set action permission sysio.bond sysio.bond rslvvalid NULL -p sysio.bond@owner
clio -u "$DEPOT_URL" set action permission sysio.bond sysio.bond rslvvalid rslvvalid -p sysio.bond@owner
clio -u "$DEPOT_URL" set action permission sysio.bond sysio.bond rslvinvalid NULL -p sysio.bond@owner
clio -u "$DEPOT_URL" set action permission sysio.bond sysio.bond rslvinvalid rslvinvalid -p sysio.bond@owner
clio -u "$DEPOT_URL" get account sysio.bond
```

- Each ruling is unlinked before it is linked. Linking an action to the permission it already requires
  is refused (`new requirement is same as old`), and in a single transaction that refusal would undo
  the whole rotation. After the unlink the link write succeeds wherever the link had been.
- An unlink is refused (`cannot unlink non-existent permission link`, or `no link found` inside a
  multisig proposal) only when that ruling has no link, so it already requires `active` and the
  previous judge cannot reach it. Drop that unlink and keep its link write.
- The writes declare `sysio.bond@owner`: a judge can move its link to `owner`, and a link write
  declared `sysio.bond@active` is then refused. Both permissions resolve to `sysio@active`, so the same
  keys sign.
- Where `sysio` is held by a multisig, propose the six writes as one transaction with
  `clio multisig propose_trx`, so the previous judge loses every path at once. Run each command above
  with `-s -j -d` to print its unsigned transaction, and put their actions into one in this order.
- `get account` must show `rslvvalid` and `rslvinvalid` with the new authority, each linked to its own
  action. Any permission still beneath either authorizes nothing now, but whoever holds it can keep
  adding permissions under it, each billed to `sysio.bond`'s RAM. Rewrite every one of them to
  `sysio@active` in one transaction first, then delete them deepest first:
  `clio -u "$DEPOT_URL" set account permission sysio.bond <name> NULL -p sysio.bond@owner`.

### Recording the state of each chain

```bash
# Depot: head and LIB, each chain's epoch, the last envelopes accepted per outpost, the cord
clio -u "$DEPOT_URL" get info
clio -u "$DEPOT_URL" get table sysio.epoch epochstate -S sysio.epoch
clio -u "$DEPOT_URL" get table sysio.msgch envlog -S sysio.msgch -r -l 20
clio -u "$DEPOT_URL" get table sysio.andon cord -S sysio.andon

# Solana: slot, next inbound epoch and the last accepted envelope hash, the flags and totals
solana -u "$SOL_RPC" slot
ANCHOR_PROVIDER_URL="$SOL_RPC" ANCHOR_WALLET="$SOL_CRANK_KEYPAIR" npx ts-node scripts/wire-config/emergencyStop.ts status

# Ethereum: block, next inbound epoch and the last accepted envelope hash
cast block-number --rpc-url "$ETH_RPC_URL"
cast call --rpc-url "$ETH_RPC_URL" "$OPP_INBOUND" 'nextEpochIndex()(uint32)'
cast call --rpc-url "$ETH_RPC_URL" "$OPP_INBOUND" 'previousEpochHash()(bytes32)'
```

### Comparing totals

The depot compares for you. Every `SYNDICATE_LIQ` and `LIQ_YIELD` an outpost sends carries its live
custody balance (`total_syndicated`), and `sysio.synd` checks it against the depot's outstanding shadow
of the token (the `sysio.liq` supply plus the yield in `liqpending`) as it admits the message
([`sysio-synd.md`](sysio-synd.md), The solvency check). A syndication is compared against outstanding
after its own mint. A gap beyond the pair's `syndconfig.custody_shortfall_bps` is written to `mismatch`
and pulls the cord. A smaller or equal gap is only logged as `TOLERATED`: it neither writes nor clears
an incident. Custody above outstanding is normal and only printed as `EXCESS`.

Read the policy as well as the balances. The depot defaults to zero tolerance without configuration;
bootstrap configures LIQETH at 100 bps (1%) and other tokens at zero. Ethereum independently uses
`custodyShortfallBps`, configured at 100 bps on deployment. Both settings have a hard maximum of
1000 bps (10%); do not assume their governance settings still match. For a deficit, the accepted
inequality is `(expected - reported) * 10000 <= expected * tolerance_bps`, using widened integers.
For Ethereum, `reported` is projected custody after subtracting a fully funded payout and `expected`
is the message's post-burn outstanding. Solana retains its strict post-payout backing check.

```bash
clio -u "$DEPOT_URL" get table sysio.synd mismatch -S sysio.synd -l 100   # latest unresolved incident per pair: chain_code, token_code, epoch_index, sequence, kind, reported, expected, at
clio -u "$DEPOT_URL" get table sysio.synd syndconfig -S sysio.synd        # custody_shortfall_bps per outpost/token; read every page
clio -u "$DEPOT_URL" get table sysio.liq stat -S sysio.liq                 # supply per shadow symbol
clio -u "$DEPOT_URL" get table sysio.liq liqpending -S sysio.liq           # released yield not yet queued
clio -u "$DEPOT_URL" get table sysio.synd syndcursors -S sysio.synd        # last_sequence admitted per outpost
clio -u "$DEPOT_URL" get table sysio.synd returns -S sysio.synd -r -l 20 # outstanding unpaid return obligations
cast call --rpc-url "$ETH_RPC_URL" "$SYNDICATION_POOL" 'poolBalanceDepot()(uint64)'
cast call --rpc-url "$ETH_RPC_URL" "$SYNDICATION_POOL" 'custodyShortfallBps()(uint32)'
cast call --rpc-url "$ETH_RPC_URL" "$SYNDICATION_POOL" 'liqSequence()(uint64)'
```

and `status` on Solana (`liq_sequence`, the pool ATA balance). What to check:

- Each `mismatch` row names the outpost, token and sequence of the message that reported the shortfall,
  the custody it reported and the outstanding it was compared with (`expected`). Match the sequence to
  the outpost's `synd` call (Solana) or `Syndicated` / yield event (Ethereum) to find the envelope.
  There is one row per `(chain_code, token_code)`: each new above-tolerance shortfall overwrites it. Snapshot
  every observed row and its admission trace externally. Only governance `reconcile` erases it;
  a later healthy report does not erase the incident.
- Now: compare each outpost's live custody (the Solana pool ATA, `poolBalanceDepot`) with the depot's
  current outstanding (`supply` plus `liqpending`) under that pair's depot tolerance. Separately check
  the outpost payout rule above: Ethereum permits its configured post-payout gap; Solana requires full
  backing after payment. Messages in flight only widen the margin: an unpaid or pending desyndication,
  an INVALID burn and a request-keyed `refundreturn` increase custody relative to outstanding, but do
  not guarantee full backing when a tolerated deficit already exists.
- `syndcursors.last_sequence` for an outpost is at most the outpost's sequence (`liqSequence` /
  `liq_sequence`); the gap is messages the depot has not yet admitted, and so not yet compared.
- Every desyndication the outpost has not paid is still in flight on the depot (its `returns` row has no
  `sent_epoch`, or one the outpost has not accepted yet), stored as a pending payout on the outpost
  ([Deferred desyndications](#deferred-desyndications)), or skipped by the outpost; a permanently
  cancelled one is reconciled by the return recovery rule
  ([Reconciling](#reconciling-a-desyndication-the-outpost-did-not-pay)).
- A freeze prevents custody leaving through guarded payouts, but a negative liqETH rebase can still
  reduce the token balance. Monitor custody and its deficit while frozen too.

A tolerated reading is a runtime threshold pass, not permission to clear an existing incident.
Governance `reconcile` still requires verified custody covering the full current outstanding. Recovery
after a pull also reserves every stored payout; follow the clearing procedure below.


### Reconciling a desyndication the outpost did not pay

Match every desyndication request id with the outpost's record of it. Each one is paid, stored or skipped
([`sysio-synd.md`](sysio-synd.md), Desyndication):

- **Paid**: Solana logs `opp_outpost: desyndicate_liq: paid ... request_id=<id>` (wire-solana
  `programs/liqsol-core/src/instructions/opp/inbound.rs:5759-5760` at bb134198), and after a stored
  record also `pay_pending_desyndication: request_id=<id> paid`;
  Ethereum emits `Desyndicated(recipient, nativeAmount, depotAmount, requestId)` and
  `desyndicationsPaid(requestId)` is true.
- **Stored**: a `PendingPayout` exists at `["pending_desyndication", request_id_le8]` (`npx ts-node scripts/wire-config/emergencyStop.ts
  pending`), or `pendingDesyndications(requestId)` has a non-zero `depotAmount`. Pay it
  ([Deferred desyndications](#deferred-desyndications)). Never refund a pending or still-payable payout.
- **Skipped**: Solana logged `opp_outpost: DesyndicateLIQError ... request_id=<id> err_data=<reason>`
  (`inbound.rs:4986-4994`) for a content or configuration refusal; Ethereum emitted
  `DesyndicationDropped(requestId, depotAmount, reason)` with `wrong chain`,
  `wrong token`, `amount out of range` or `unresolvable recipient` (wire-ethereum
  `contracts/outpost/SyndicationPool.sol:594-618` at d4fbb8f8).

**The return recovery rule.** A `sysio.synd::returns` row holds the request's original holder, token and
net burned amount until the outpost has consumed the envelope that carried it; a later `desyndicate` to
that outpost then erases it. Establish the external outcome with transaction finality and the outpost's
paid/pending records. A timeout, absence of a pending record, a duplicate event or a rejected
submission alone does not prove cancellation: a queued or replayable payout may still pay.

- **Paid and final:** nothing to do on the depot; the row expires by itself.
- **Pending, stored or still payable:** pay/retry on the outpost. Never refund.
- **Irreversibly rejected or cancelled:** only after proving nothing was paid and no payable external
  obligation remains, governance restores the net burned amount to the original holder with
  `refundreturn(request_id, holder, token_code, amount)`. It writes a `refunds` receipt with the mint, and
  a request that has one is refused, so an ambiguous submission can be resubmitted safely. While the
  `returns` row exists, take the arguments from it: they must match, and a return whose envelope the
  outpost has not consumed yet (`sent_epoch` 0, or above the outpost's `outpcons` epoch) is refused. Once
  the row has expired, take the holder and net amount from the desyndication's trace and check the amount
  against the outpost's drop event; the depot can no longer check them. The trace is the one whose queued
  DESYNDICATE_LIQ carries the request id: a `desyndicate`, a `desyndevm` or, for a swap order, a
  `desyndorder`, each of which names the holder. The fee stays
  collected. Governance can refund while the depot is frozen: restoring shadow mints into custody
  accounting without paying out external assets.

```bash
clio -u "$DEPOT_URL" get table sysio.synd returns -S sysio.synd -r -l 50
clio -u "$DEPOT_URL" get table sysio.synd refunds -S sysio.synd -r -l 50   # requests already refunded
cast call --rpc-url "$ETH_RPC_URL" "$SYNDICATION_POOL" 'desyndicationsPaid(uint64)(bool)' "$REQUEST_ID"
cast call --rpc-url "$ETH_RPC_URL" "$SYNDICATION_POOL" 'pendingDesyndications(uint64)(address,uint64,uint8)' "$REQUEST_ID"
ANCHOR_PROVIDER_URL="$SOL_RPC" ANCHOR_WALLET="$SOL_ADMIN_KEYPAIR" npx ts-node scripts/wire-config/emergencyStop.ts pending
```

After irreversible cancellation is independently proven, with nothing paid or still payable, refund the
request. `HOLDER` is the original holder, `TOKEN_CODE` the burned token's code object and `AMOUNT` the net
burned amount in base units:

```bash
clio -u "$DEPOT_URL" push action sysio.synd refundreturn \
  "{\"request_id\": $REQUEST_ID, \"holder\": \"$HOLDER\", \"token_code\": $TOKEN_CODE, \"amount\": $AMOUNT}" \
  -p sysio@active
```

Never `sysio.liq::recredit` a return: it leaves no receipt, so a later refund of the same request would
mint the amount again. A receipt is final, so check the arguments before submitting, and record the request
id of a wrong refund with the incident:

- **Wrong holder:** move the mistaken credit to the original holder with `sysio.liq::transfer`, signed by the
  account that received it, once the cord is clear. `transfer` notifies both accounts, so a contract on either
  can refuse it. Even then never `recredit` the original holder: that adds LIQ no custody backs while the
  mistaken credit stays spendable.
- **Amount too small:** `recredit` the verified shortfall to the same holder. This is the only use of `recredit`
  here.
- **Amount too large:** the excess has no custody behind it and must be recovered from the holder.

The Ethereum drops `already paid` / `already pending` and Solana's `DesyndicateLIQAlreadyPending` are
duplicate notices, never evidence of irreversible cancellation. Retain the incident's paid/cancelled
transaction evidence externally; depot return rows are erased rather than archived, and only a refund
leaves a receipt.

### A shortfall-triggered pull

Each chain names the two readings differently. Custody: the depot's `reported`, Solana's
`pool_balance`, Ethereum's `poolBalanceDepot`. Outstanding: the depot's `expected`, Solana's
`depot_outstanding`, Ethereum's `totalSyndicated`. The depot's `expected` includes the message's own
syndication; the outposts' custody is read before the payout leaves.

A gap beyond the applicable allowance pulls the cord of the chain that found it. The depot compares
an admitted `SYNDICATE_LIQ` or `LIQ_YIELD` with outstanding under the pair's `custody_shortfall_bps`.
Ethereum compares projected post-payout custody with the carried outstanding under `custodyShortfallBps`,
while Solana still requires full backing. Both outposts always require enough custody for the payout
itself. An above-tolerance shortfall is not proof of loss: either reading may be wrong. Compare the live balances of
[Comparing totals](#comparing-totals) before ruling envelopes, and pull the other chains if the fault
may have crossed.

**Depot.** A cord pulled by `sysio.synd` is identifiable in the action trace and has a reason of the form
`custody shortfall <chain> <token> seq <n>`. Start at step 3 of [the playbook](#the-playbook): the
`mismatch` row for `(chain_code, token_code)` has the figures (`reported`, `expected`).
The message that reported it was still held and minted. Each later above-tolerance shortfall overwrites that pair's
row, even while the cord remains pulled. Snapshot every observed overwrite and its admission trace
externally; the table is not an incident history.

Repairing custody does not change reports already built with pre-repair custody. Such a report can
write another incident and pull the cord again. Verify admission of a post-repair report, snapshot the
latest incident, then call governance `reconcile(chain_code, token_code, reported)` with verified live
custody covering current outstanding. A healthy report does not erase the incident. Verify every
affected pair is reconciled before clearing the depot cord; a later stale shortfall requires the same
verification and reconciliation again. Use the admission checks under
[Clearing](#clearing-outposts-first-then-the-depot).

Andon must be deployed before processing envelopes. A failed inline pull aborts the
transaction atomically when the account or declared permission is missing. Bootstrap must
deploy the Andon code as well as create its account before admitting traffic.

**Solana.** The outpost sets its own `GlobalState.frozen`, moves nothing and stores the payout
(`handle_desyndicate_liq`, `inbound.rs:5269-5289`). The program log of the `dispatch_attestations`
transaction carries the evidence:

```
opp_outpost: DesyndicateLIQCustodyShortfall user=<u> token_code=<t> amount=<a> request_id=<id> pool_balance=<b> depot_outstanding=<o> -- outpost frozen, payout stored
opp_outpost: DesyndicateLIQDeferred ... reason=CustodyShortfall { pool_balance: <b>, depot_outstanding: <o> } -- ...
```

`npx ts-node scripts/wire-config/emergencyStop.ts status` shows `frozen: true` and the pool balance; `pending` lists the record with
both figures. `b - a < o` is the shortfall. From then on every syndication instruction refuses with
`OutpostFrozen` and every later `DESYNDICATE_LIQ` is stored as `OutpostFrozen` without being compared
(`inbound.rs:5244`), as in any freeze. Clearing the flag is the operator's decision:
`pay_pending_desyndication` applies no floor (`inbound.rs:5822-5833`), so the stored payout is paid as
soon as the flag clears. Clear only once the pool covers the depot's current outstanding plus every
payout still stored.

**Ethereum.** `SyndicationPool` emits `CustodyShortfall(requestId, poolBalanceDepot, totalSyndicated)`
(`SyndicationPool.sol:236`), pauses itself if it is not paused already, moves no liqETH and stores the
release with reason `CUSTODY_SHORTFALL` (`_recordCustodyShortfall`, `:660-675`). `_handleDesyndicateLIQ`
checks, in order (`:591-652`):

1. content (`wrong chain`, `wrong token`, `amount out of range`), then `already paid`, then the recipient
   (`unresolvable recipient`): each dropped;
2. paused: stored as `OUTPOST_FROZEN` with no comparison (request id 0 dropped);
3. the solvency check: insufficient funds for the payout, or a projected post-payout gap beyond
   `custodyShortfallBps` of the carried outstanding, emits `CustodyShortfall`, pauses the pool and
   stores the release. A gap exactly at the configured limit passes. A request id
   0 still emits the event and pauses the pool, then is dropped (`request id 0 cannot be deferred`); a
   request id already stored still emits the event and pauses the pool, then is dropped as
   `already pending`, the first record kept;
4. `already pending`: dropped;
5. settlement: paid, or a refusal stored as `SETTLEMENT_REFUSED` (request id 0 dropped). A successful
   payout with a tolerated gap emits `CustodyShortfallTolerated`, carrying the projected remaining
   custody, carried outstanding and configured tolerance. Refused or deferred payouts do not emit it.

Read the evidence:

```bash
cast logs --rpc-url "$ETH_RPC_URL" --address "$SYNDICATION_POOL" \
  'CustodyShortfall(uint64 requestId, uint64 poolBalanceDepot, uint64 totalSyndicated)'
cast call --rpc-url "$ETH_RPC_URL" "$SYNDICATION_POOL" 'paused()(bool)'    # true
```

Only `SyndicationPool` is paused; pause `StakingModule` or `LiqEthToken` by hand if the
fault may reach them ([Pulling the cord](#pulling-the-cord)). `payPendingDesyndication` pays the stored
release after `unpause`, with the same rule as Solana: unpause only once the pool covers the depot's
outstanding plus every release still stored.

**A negative liqETH rebase** (`Yield.sol` calls `liqEth.decreaseIndex`, wire-ethereum
`contracts/liqEth/Yield.sol:514-518`) lowers the pool's custody with no depot burn. A deficit within the
configured allowance does not pull the depot or Ethereum cord through this check; a larger deficit
does so on the next relevant admitted report or payout. Ethereum still requires the payout to be
fully funded. If either cord has pulled, recovery at v1 is a full-backing top-up, not merely reducing
the deficit to within tolerance. Send liqETH to the pool until `poolBalanceDepot()`
covers the depot's outstanding plus every stored release (a plain transfer: a donation only raises
custody), then unpause the pool and pay the stored releases. Have the repaired outpost emit a
post-repair message (or wait for its next one), wait for depot admission and confirm no `mismatch` row
for the pair after governance reconciliation below; only then clear the depot cord. A governance
write-down of the depot's outstanding instead is pending the owner's ruling.

## Clearing: outposts first, then the depot

Clear the outposts first: each one then pays the desyndications it stored and reports its yield again,
while the depot, cleared last, still releases nothing. Clearing the depot last means no release or new
desyndication is made against an outpost that is still frozen. After a custody shortfall, keep the depot
cord pulled until each repaired outpost's post-repair message has been admitted with no mismatch,
as checked in step 3 below; an older message in flight can still carry the pre-repair shortfall.

### 1. Solana

```bash
ANCHOR_PROVIDER_URL="$SOL_RPC" ANCHOR_WALLET="$SOL_PANIC_KEYPAIR" npx ts-node scripts/wire-config/emergencyStop.ts clear
ANCHOR_PROVIDER_URL="$SOL_RPC" ANCHOR_WALLET="$SOL_CRANK_KEYPAIR" npx ts-node scripts/wire-config/emergencyStop.ts pending
ANCHOR_PROVIDER_URL="$SOL_RPC" ANCHOR_WALLET="$SOL_CRANK_KEYPAIR" npx ts-node scripts/wire-config/emergencyStop.ts pay-all
ANCHOR_PROVIDER_URL="$SOL_RPC" ANCHOR_WALLET="$SOL_CRANK_KEYPAIR" npx ts-node scripts/wire-config/emergencyStop.ts pending   # empty, or only records that cannot be paid yet
```

### 2. Ethereum

Unpause `SyndicationPool` last, so the liqETH it pays out can move:

```bash
cast send --rpc-url "$ETH_RPC_URL" --account panic "$LIQETH_TOKEN"     'unpause()'   # only if it was paused
cast send --rpc-url "$ETH_RPC_URL" --account panic "$STAKING_MODULE"   'unpause()'
cast send --rpc-url "$ETH_RPC_URL" --account panic "$SYNDICATION_POOL" 'unpause()'
```

Then pay every stored desyndication (see [Paying on Ethereum](#paying-on-ethereum)).

### 3. Depot

After repairing custody and clearing the outposts, have each repaired outpost emit a `SyndicateLIQ`
or `LIQYield` built after the repair (or wait for its next one). Record its `chain_code`, `sequence`
and evidence of emission after the repair. Keep the depot cord pulled while waiting for admission:
intake continues while frozen. Read the per-chain cursor and the mismatch records with clio v6:

```bash
clio -u "$DEPOT_URL" get table sysio.synd syndcursors -S sysio.synd
clio -u "$DEPOT_URL" get table sysio.synd mismatch -S sysio.synd
```

For the repaired outpost's `chain_code`, wait until `syndcursors.last_sequence` reaches the post-repair
message's `sequence`. Snapshot the current incident for each `(chain_code, token_code)`;
a healthy report does not erase its earlier mismatch. Confirm the post-repair admission trace has no
new shortfall.

Read all result pages when checking these tables. Confirm the message was actually admitted: if the
cursor has already advanced past it, a lower-sequence message can be dropped as a replay, so the
cursor alone plus an absent mismatch is not proof that this message passed the custody check.
Use its admission trace, or observe a later post-repair message's admission and check that sequence.
A mismatch on the post-repair message means recovery is not complete; investigate before clearing.
Earlier pre-repair sequences can overwrite the pair's mismatch while waiting: snapshot each one
externally. After a confirmed healthy post-repair admission, set `CHAIN_CODE` and `TOKEN_CODE` to the
objects printed by the row and `REPORTED` to independently verified live custody in base units:

```bash
clio -u "$DEPOT_URL" push action sysio.synd reconcile \
  "{\"chain_code\": $CHAIN_CODE, \"token_code\": $TOKEN_CODE, \"reported\": $REPORTED}" -p sysio@active
clio -u "$DEPOT_URL" get table sysio.synd mismatch -S sysio.synd
```

`reconcile` requires reported custody to cover current outstanding shadow and erases only this
pair's incident. It is a trusted governance attestation, not an on-chain external measurement, and
does not clear the cord. Repeat for every affected pair. Any newly admitted shortfall requires another
repair; read all table pages and ensure every affected pair's incident is absent before clearing.
Once these checks pass for every repaired outpost, clear the depot cord:

```bash
clio -u "$DEPOT_URL" push action sysio.andon clear "[\"$NOTE\"]" -p sysio.andon@clear
clio -u "$DEPOT_URL" get table sysio.andon cord -S sysio.andon    # pulled = false, when, reason
```

Clearing a clear cord changes nothing and prints `sysio.andon::clear: the cord is not pulled; nothing
changes`. Then drain the queue. Every step that waited during the freeze is done by the first queue
step after the clear: releases, deliveries from `parked`, the INVALID burns and the hold-share
forwards. `closeenv` runs a step inline on each inbound envelope, but only within
`CLOSEENV_QUEUE_LIMIT` (16), so crank it:

```bash
clio -u "$DEPOT_URL" push action sysio.synd crank '[256]' -p "$PANIC@active"
```

`crank` is permissionless (any account may sign it) and never throws. Repeat it until a step releases
nothing more: every `envelopes` row is DONE or INVALID, or waits only on its bucket (`syndication bucket
is empty until it refills`), which refills for every elapsed depot epoch up to its burst cap. A backlog longer than one step
sees needs a crank with a large limit before `sysio.bond`'s prune retention (7 days after a ruling)
elapses (see [`sysio-synd.md`](sysio-synd.md), Operational rule). If the transaction runs out of CPU,
use a smaller limit. After the clear, signed payouts refused during the freeze (`sysio.bond::claim`,
`sysio.liq::claim`, `sysio.synd::sweep`, `sysio.opreg::claimremit` of shadow LIQ) are retried by
whoever is owed; nothing they are owed was lost.

## Deferred desyndications

A desyndication an outpost stored instead of paying (while it was frozen, on a custody shortfall, or
on a refused settlement) was burned on the depot and is held on the outpost. Neither relay pays it:
paying it is this step, once its cause clears (for a freeze or a shortfall, after the outpost clears).
Each record is paid exactly once; a second payment fails. Its request id is the depot's desyndication
request id.

### Paying on Solana

The record is a `PendingPayout` account at seeds `["pending_desyndication", request_id as 8
little-endian bytes]` under liqsol-core, holding `request_id`, `user`, `token_code`, `amount`,
`rent_payer` and `reason`, 114 bytes in all (`PendingPayout::SPACE`, wire-solana
`programs/liqsol-core/src/states/pending_payout.rs:82`, pinned by its test `:121-128`). The reason is one
of four (`:33-52`):

| Reason | Stored when | Payable once |
|---|---|---|
| `OutpostFrozen` | `GlobalState.frozen` was set | the flag is cleared |
| `LegacyUserRecord` | a share record (pool or user side) was still the legacy layout | the record is migrated (below) |
| `CustodyShortfall { pool_balance, depot_outstanding }` | the solvency check failed; the outpost froze itself ([A shortfall-triggered pull](#a-shortfall-triggered-pull)) | the flag is cleared |
| `SettlementRefused` | any other chain-state refusal once the recipient resolved; the reason is in the `DesyndicateLIQSettlementRefused ... err_data=<reason>` log | that state is repaired |

The tags are per chain: Solana's order is `OutpostFrozen` 0, `LegacyUserRecord` 1, `CustodyShortfall`
2, `SettlementRefused` 3, and Ethereum's differs (below: `SETTLEMENT_REFUSED` is 1 there). Never read
a reason by its number across chains; read it by name.

The settlement logs `DesyndicateLIQDeferred user=... token_code=... amount=... request_id=...
pending=<pda> reason=<reason>` (`instructions/opp/inbound.rs:5403-5411`). `pending` lists every
record (by account type, so none is missed); `pay <request_id>` pays one; `pay-all` pays each in turn
and reports the ones that refuse. `pay_pending_desyndication` refuses, and keeps the record, while the
outpost is frozen (`OutpostFrozen`), while `GlobalState` cannot deserialize or its yield-index
layout marker is unsupported (`GlobalStateMigrationRequired`), while a share
record is legacy (`LegacyUserRecordMigrationRequired`), outside PostLaunch, and on any chain-state
refusal (`PendingDesyndicationNotPayable` 6089, reason logged). On payment the account closes and its
rent returns to `rent_payer`.

**Legacy share records.** A payout whose pool-side or user-side `UserRecord` still has the legacy
layout is stored with reason `LegacyUserRecord`, frozen or not. Migrate the record, then pay:

- the holder signs `register_user` for their liqSOL ATA, or
- the admin runs `migrate_user_record`, which accepts only a legacy record with no shares and an empty
  ATA (`AmbiguousLegacyState` otherwise); `anchor run migrate-user-records -- --execute` does it in
  batches for every such record.

A legacy record that still carries shares is refused by both (`AmbiguousLegacyState`); its payout stays
stored until that record can be migrated.

### Paying on Ethereum

The record is `pendingDesyndications(requestId)` on `SyndicationPool` (`recipient`, `depotAmount`,
`reason`); a stored record has a non-zero `depotAmount`. Its `reason` (`PendingPayoutReason`, wire-ethereum
`contracts/outpost/SyndicationPool.sol:155-159` at d4fbb8f8, `uint8` in the event and the getter) is one
of three:

| `reason` | Value | Stored when |
|---|---|---|
| `OUTPOST_FROZEN` | 0 | the pool was paused |
| `SETTLEMENT_REFUSED` | 1 | the pool was unpaused but the payout was refused: liqETH paused, the transfer returning false or reverting, or an amount above the pool's principal |
| `CUSTODY_SHORTFALL` | 2 | the solvency check failed and the pool paused itself ([A shortfall-triggered pull](#a-shortfall-triggered-pull)) |

These values are Ethereum's own; Solana numbers its reasons differently (`SettlementRefused` is 3
there). All three are found and paid the same way. A request id is outstanding when it has a
`DesyndicationDeferred` event and no later `Desyndicated`. From the block of the pause (or of the
`CustodyShortfall` event):

```bash
cast logs --rpc-url "$ETH_RPC_URL" --from-block "$PAUSE_BLOCK" --address "$SYNDICATION_POOL" \
  'DesyndicationDeferred(uint64 indexed requestId, address indexed recipient, uint64 depotAmount, uint8 reason)'
# for each requestId (topic 1), as REQUEST_ID:
cast call --rpc-url "$ETH_RPC_URL" "$SYNDICATION_POOL" 'pendingDesyndications(uint64)(address,uint64,uint8)' "$REQUEST_ID"
cast send --rpc-url "$ETH_RPC_URL" --account crank "$SYNDICATION_POOL" 'payPendingDesyndication(uint64)' "$REQUEST_ID"
```

`payPendingDesyndication` is permissionless. It reverts while paused, with `WIRE_NoPendingDesyndication`
once paid (or when nothing is stored), and with `WIRE_PendingDesyndicationUnpayable` when the pool
cannot pay now (the record is kept; retry after the pool's state changes). There is no cancel.

## The account-creation cord

`sysio.andon` holds a second cord, independent of the custody cord: pulling or clearing one leaves the
other as it was. While the account-creation cord is pulled, `sysio.roa::newuser` refuses with `the
account-creation andon cord is pulled: account creation is frozen`. `newuser` is the account-creation
path a tier-1 node owner's key reaches, so this is the stop for a compromised tier-1 key creating
accounts to exhaust RAM. Node-owner registration (`newnameduser`, capped per tier) and governance's own
`sysio::newaccount` are not frozen and are not counted.

| | Account-creation cord |
|---|---|
| Row | `sysio.andon` `acctcord` (`pulled`, `when`, `reason`, `clears`) |
| Pulled by | `sysio.andon::pullacct(reason)`: delegates of `sysio.andon@pull`; and `sysio.roa` automatically |
| Cleared by | `sysio.andon::clearacct(note)`: delegates of `sysio.andon@clear` |
| Refused while pulled | `sysio.roa::newuser` |

**The automatic pull.** `sysio.roa` counts every `newuser` from every tier-1 owner in a sliding window
of 60 equal buckets. The `newuser` that brings the window's count to the threshold creates its account
and pulls the cord inline with `sysio.andon@active`; `sysio.roa` is privileged and needs no custom
permission. The reason reads `account creation rate reached <count> newuser accounts in <window> s
(threshold <threshold>)`. The defaults are 90,000 accounts in 3,600 s (25 a second); governance changes them with
`sysio.roa::setacctrate(threshold, window_sec)`, where `window_sec` is a positive multiple of 60.
Changing the window length restarts the count. Read the settings and the live window with:

```bash
clio -u "$DEPOT_URL" get table sysio.roa acctratecfg -S sysio.roa   # absent until setacctrate: the defaults apply
clio -u "$DEPOT_URL" get table sysio.roa acctrate -S sysio.roa      # bucket_sec, head_bucket, clears_seen, counts
```

**Pulling and clearing.**

```bash
clio -u "$DEPOT_URL" push action sysio.andon pullacct "[\"$REASON\"]" -p sysio.andon@pull
clio -u "$DEPOT_URL" get table sysio.andon acctcord -S sysio.andon    # pulled = true, when, reason, clears
clio -u "$DEPOT_URL" push action sysio.andon clearacct "[\"$NOTE\"]" -p sysio.andon@clear
```

Before clearing after an automatic pull, find the owner (the sub-account names `newuser` mints are
`<owner>.<generated>`) and stop it: the owner's key must be rotated before `newuser` reopens. A clear
starts a new window: the accounts created before it never count toward the next pull.

## Funding the Solana relay signer

Storing a payout creates a `PendingPayout` account (114 bytes) whose rent the relay's Solana signer
pays in the `dispatch_attestations` transaction that settles the `DESYNDICATE_LIQ`
(`rent_payer: payer.key()`, `instructions/opp/inbound.rs:5398`). That happens for every stored reason,
frozen or not: a freeze, a custody shortfall, a legacy share record, a refused settlement. It is
refunded to that signer when the payout is paid. A signer that cannot fund the rent aborts the dispatch
window; the epoch waits (nothing is skipped) until the signer is funded and the relay retries. The
relay supplies the record's PDA writable for every non-zero request id
(`plugins/outpost_solana_client_plugin/src/outpost_solana_client.cpp:1416`), so any desyndication may
need the rent. Keep each relay signer funded for the desyndications in flight, and more during a freeze:

```bash
solana -u "$SOL_RPC" rent 114           # lamports per stored payout
solana -u "$SOL_RPC" balance "$RELAY_SIGNER"
```

## Upgrade window

- **Solana.** Upgrade liqsol-core and update the relay's loaded IDL together.
  `liq_sequence`, `liq_yield_reported` and `frozen` occupy retired reserved bytes in the
  deployed 123-byte `GlobalState`; `wire_state` and `bump` retain their offsets. The removed
  `migrate_global_state_liq_fields` instruction is not an upgrade step. The relay checks the
  IDL's bool `frozen` and `paused` declarations at startup, decodes the account using that IDL,
  and submits yield reports only in unpaused, unfrozen PostLaunch state. A decode failure logs
  the GlobalState PDA and byte length and fails the crank; it does not imply an account-growth
  migration. `GlobalStateMigrationRequired` can mean that the account cannot deserialize or that
  its separate yield-index layout marker is unsupported. Check the deployed program/IDL and
  marker; follow the program's yield-index upgrade procedure if that marker is unsupported.
  Configure and verify the panic account and freeze controls before admitting traffic.
- **Depot.** Deploy `sysio.andon` and configure native pull/clear permissions before the five contracts that read the cord
  (swap, liq, bond, synd, kicker); redeploy all six together whenever the `cord` row layout changes
  ([`contract-upgrade-order.md`](contract-upgrade-order.md)).
- **Ethereum.** Run the permissions steps above with `panicAccount` set.

## Pullers

Manage delegates with native `updateauth` and inspect them with `clio get account sysio.andon`.
Pull and clear have separate authorities, so a delegated puller need not be able to clear. The same two
authorities pull and clear the account-creation cord.
Privileged contracts bypass inline authorization checks: revoking a permission delegate alone
cannot constrain privileged `sysio.synd`. If that privilege is removed, change its inline
permission to `sysio.andon@pull` and grant `sysio.synd@sysio.code` in that authority.

## Per-transfer maximum

Each outpost refuses a single syndication above its maximum. The halt is the freeze, never a maximum of
0: 0 is the fail-closed value of an outpost nobody configured.

- Solana: `GlobalConfig.max_syndication_per_transfer`, in the smallest liqSOL unit (9 decimals), set
  by the admin only (the panic account cannot):
  ```bash
  MAX_SYNDICATION_PER_TRANSFER=250000000000 anchor run set-max-syndication   # 250 liqSOL
  ```
  (wire-solana `runbooks/syndication-maximum.md`). A refused `synd` is `SyndicationExceedsMaximum`
  (6090), or `SyndicationMaximumUnset` (6091) at 0.
- Ethereum: `SyndicationPool.maxSyndicationPerTransfer`, in wei, set through the `config` role (the
  `panic` role cannot):
  ```bash
  cast send --rpc-url "$ETH_RPC_URL" --account admin "$SYNDICATION_POOL" 'setMaxSyndicationPerTransfer(uint256)' 250000000000000000000
  cast call --rpc-url "$ETH_RPC_URL" "$SYNDICATION_POOL" 'maxSyndicationPerTransfer()(uint256)'
  ```

## What to record

Keep one record per incident, real or false alarm:

- who pulled each cord, when, and the reason given (action traces and transaction signatures identify actors; the depot `cord` row keeps only
  `pulled`, `when`, and the latest transition’s `reason`);
- per chain at the pull and at the clear: the block or slot, the epoch, the last accepted envelope
  digest ([Recording](#recording-the-state-of-each-chain));
- the `mismatch` rows and the custody and outstanding readings of [Comparing totals](#comparing-totals), at the pull and after the
  first envelope from each outpost following the clear; for a custody repair, also the post-repair
  message's chain and sequence, emission and admission evidence, the observed `syndcursors.last_sequence`,
  the governance reconciliation transaction, absence of each affected pair's incident before clearing,
  and external snapshots of earlier pre-repair mismatch rows;
- for a real incident: each envelope held or ruled, its request id and outcome, what was burned
  (`envelopes.burned`) and what was returned; each redeploy;
- every deferred desyndication: request id, amount, reason, the transaction that paid it, and any still
  unpaid with its refusal; for a `CustodyShortfall` / `CUSTODY_SHORTFALL` record, the two balances it
  carries;
- every return finished or refunded: request id, original holder, net amount, and final external
  evidence proving final payment or irreversible cancellation with nothing paid and no payable
  external obligation remaining;
- whether the panic account was replaced, and the new one;
- for a false alarm: what triggered the pull and what, if anything, should change so it does not recur.

## Solana commands

The freeze instructions are packaged as wire-solana `scripts/wire-config/emergencyStop.ts`, run from the
root of the wire-solana checkout whose `target/idl/liqsol_core.json` and `target/types/liqsol_core.ts`
match the deployed program (an `anchor build` of the deployed commit writes both). Run it directly with
`npx ts-node`, never with `anchor run`: `anchor run` overrides `ANCHOR_PROVIDER_URL` and `ANCHOR_WALLET`
from `Anchor.toml` (a remote cluster and the deployment wallet), which would send a freeze to the wrong
cluster. The script refuses to run unless both variables are set explicitly:

```bash
ANCHOR_PROVIDER_URL="$SOL_RPC" ANCHOR_WALLET="$SOL_PANIC_KEYPAIR" npx ts-node scripts/wire-config/emergencyStop.ts <command> [arg]
```

Before each command it prints the RPC URL, the cluster's genesis hash and the signer's public key. Check
all three (the genesis hash against the one recorded for the outpost's cluster, the signer against the
keypair you meant) before confirming a write. Even `status` and `pending` need `ANCHOR_WALLET` set, to any
keypair file, because the provider requires one; they sign nothing. Keypair per command:
`$SOL_PANIC_KEYPAIR` (or `$SOL_ADMIN_KEYPAIR`) for `freeze` and `clear`, `$SOL_ADMIN_KEYPAIR` for `set-panic`,
`$SOL_CRANK_KEYPAIR` for `pay`, `pay-all`, `status` and `pending`.

| Command | What it does | Signer |
|---|---|---|
| `status` | flags, panic account, maximum, epoch, sequence, totals and the pool balance | any |
| `freeze` / `clear` | `set_frozen(true)` / `set_frozen(false)` | the panic account or the admin |
| `set-panic <pubkey>` | `set_panic` | the admin |
| `pending` | every stored `PendingPayout`, with a shortfall record's two balances | any |
| `pay <request_id>` | `pay_pending_desyndication` for one request id | any |
| `pay-all` | `pay_pending_desyndication` for every stored record, reporting each refusal | any |
