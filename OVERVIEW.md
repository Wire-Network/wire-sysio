# Wire Network & the Omnichain Proof Protocol (OPP)

## Wire Network

Wire Network is a multi-chain consensus and interoperability platform built on the AntelopeIO protocol. It enables secure, trustless cross-chain communication through a specialized consensus mechanism and unified proof protocol. The network connects the Wire blockchain (the coordination layer, or **depot**) with external chains — Ethereum (EVM) and Solana (SVM) — via on-chain **Outpost** contracts deployed on each supported chain.

### Architecture at a Glance

| Layer | Components |
|-------|-----------|
| **Wire Blockchain (Depot)** | Block producers, system contracts (`sysio.msgch`, `sysio.epoch`, `sysio.opreg`, `sysio.chalg`, `sysio.synd`, `sysio.bond`, `sysio.liq`, `sysio.swap`, `sysio.dclaim`, `sysio.andon`, …) |
| **Operator Network** | Batch operators relaying OPP envelopes in rotating groups (default 21 operators, 3 groups of 7); bond providers underwriting syndication statements on the depot |
| **External Chains** | Outpost contracts on Ethereum and Solana |
| **Protocol Layer** | OPP — protobuf-encoded envelopes, per-outpost envelope hash chains, group consensus |

---

## The Omnichain Proof Protocol (OPP)

OPP is the cryptographic wire protocol that enables deterministic, consensus-backed proof transmission across blockchains. It uses Protocol Buffers for serialization and defines a hierarchical message structure:

```
Envelope (one per outpost per epoch, per direction)
  └─ Message (individual message within an envelope)
       └─ Attestation (typed data entry within a message)
```

### Key Concepts

- **Epochs**: Managed by `sysio.epoch` — each outpost chain runs its own consensus epoch, with its own counter, minimum duration (10 s .. 30 days, default 360 s) and batch-operator schedule. A chain advances only once its current epoch is decided and it has traffic, no sooner than its minimum after the epoch's start; an idle chain does not advance. Each epoch of a chain has one group of the batch operators serving that chain on duty as relayers.
- **Economic epochs**: A separate wall-clock grid on `sysio.epoch` that drives emissions, withdrawal maturity and producer pay. It never waits on outpost consensus.
- **Envelopes**: Epoch-level containers. Each envelope carries the epoch index and timestamp, its route endpoints, and `previous_envelope_hash` — the digest of the previous envelope on the same (depot, outpost) stream — so each direction forms a hash chain. An envelope is capped at 32,768 bytes on every chain.
- **Messages**: Individual cross-chain payloads containing a header (message ID, sequence, checksum, encoding flags) and a payload (an array of attestation entries).
- **Attestations**: Typed data units that represent cross-chain actions — operator rosters, liquidity syndication and desyndication, yield reports and node-owner registrations.

### Chain Addressing

OPP uses a universal chain-agnostic address system:

- **ChainKind** enum: `WIRE`, `EVM`, `SVM`
- **ChainAddress**: `(ChainKind, raw_bytes_address)` — no translation or mapping needed

This allows a single unified message format across all supported chains.

---

## How Cross-Chain Messages Flow

### Inbound (External Chain → Wire)

1. A user action on an external chain (e.g. syndicating liqETH into the Ethereum `SyndicationPool`) queues a protobuf-encoded attestation in the outpost's outbound buffer, which the outpost seals into its envelope for the epoch.
2. Every batch operator in the outpost's active group independently reads that envelope through its chain-specific client plugin (`outpost_ethereum_client_plugin`, `outpost_solana_client_plugin`).
3. Each operator delivers the envelope to Wire's `sysio.msgch` contract via the `deliver()` action.
4. `sysio.msgch` evaluates consensus: the first strict majority of the group's seats delivering an identical envelope decides the epoch, at any time. A split opens a `sysio.chalg` dispute once no delivered version can still reach a majority.
5. Attestations are extracted, validated, and routed to the appropriate system contract handlers.

### Outbound (Wire → External Chain)

1. System contracts queue attestations for a target outpost via `sysio.msgch::queueout()`. Once an outpost has 512 non-roster attestations waiting, `queueout` refuses another.
2. A queued attestation is traffic for the outpost's chain, which advances once it is due; `buildenv()` then packs the outpost's `READY` attestations, rosters first, into a protobuf-encoded outbound envelope of at most 32,768 bytes and 64 attestations; the rest stays queued for the next epoch.
3. Batch operators read the outbound envelope and submit it to the target chain's Outpost — whole to `OPPInbound.epochIn` on Ethereum, chunked to `epoch_in` on Solana.
4. The Outpost verifies the envelope chain and group consensus, then routes attestations to their registered handlers. An unhandled type is skipped, never reverted.

---

## Key Attestation Types

| Category | Types | Direction | Purpose |
|----------|-------|-----------|---------|
| **Operator Rosters** | `OPERATORS`, `BATCH_OPERATOR_GROUPS` | depot → outpost | The operators of the batch-operator groups the envelope describes, with their chain addresses, sent to an outpost when they differ from the roster it last received, and the groups with the next epoch's group marked. A rotating schedule sends the groups every epoch; a fixed schedule (one group) sends its group at genesis, when it changes, which it announces one epoch ahead, and with every roster. An empty window sends no roster and an empty next group withholds `BATCH_OPERATOR_GROUPS` |
| **Liquidity Syndication** | `SYNDICATE_LIQ`, `LIQ_YIELD` | outpost → depot | A user syndicating liq tokens into outpost custody; realized custody yield |
| **Liquidity Desyndication** | `DESYNDICATE_LIQ` | depot → outpost | Return syndicated liq tokens to a holder on the outpost |
| **Node Owners** | `NODE_OWNER_REG` | outpost → depot | Node-owner NFT committed on Ethereum, registering the owner on the depot |

Cross-chain swaps routed through outposts, outpost reserves and outpost-side operator collateral have been removed. Swaps are a depot-local AMM (`sysio.swap`) with no outpost participation; operator collateral is held on the depot by `sysio.opreg`.

---

## Participant Roles

### Block Producers
Elected via Appointed Proof of Stake (APoS). They validate transactions and produce blocks on the Wire blockchain — the standard Antelope producer role. Producers register with `sysio.opreg` and post depot-native collateral there.

### Batch Operators
Operators that choose the outpost chains they serve (`sysio.opreg::joinchain` / `leavechain`). Each chain seats groups of `operators_per_epoch` from the operators serving it (default 21 operators in 3 groups of 7): one group is on duty per epoch of the chain, and the chain's schedule slides forward every epoch. They run the `batch_operator_plugin` and are responsible for:
- Reading the outbound envelope of each outpost they serve and delivering it to `sysio.msgch`
- Relaying the depot's outbound envelopes to each outpost they serve
- Cranking the depot: `sysio.msgch::chkcons(chain)` (a chain's epoch advance), `sysio.epoch::tickeconomy` (economic clock), `sysio.chalg::chkdispute`, `sysio.swap::tickyield`, `sysio.liq::queueyield`, `sysio.kicker::kick`

Batch operators post depot-native collateral on `sysio.opreg`, one bond for every chain they serve; a non-canonical delivery is slashed, and missed deliveries on a chain evict the operator from that chain alone.

Signing keys for outbound submissions can be held locally (`KEY:`) or in a `kiod` daemon (`KIOD:`) — both built into `signature_provider_manager_plugin`. AWS KMS support (`KMS:` — Ethereum, WIRE K1 and Solana keys, remote signing so the key never leaves KMS) is provided by `signature_provider_kms_plugin`, enabled per config with `plugin = sysio::signature_provider_kms_plugin`. See `plugins/signature_provider_kms_plugin/test/README.md` for KMS key setup, IAM requirements, the `KMS:` spec format, and operational notes. AWS SSM Parameter Store support (`SSM:` — all key types) is `signature_provider_ssm_plugin`, enabled with `plugin = sysio::signature_provider_ssm_plugin`: the private key is fetched from a KMS-encrypted `SecureString` parameter once at startup and signing is local thereafter, fast enough for every signing path including block production. See `plugins/signature_provider_ssm_plugin/test/README.md` for parameter setup, IAM requirements, the `SSM:` spec format, and rotation notes. A `KMS:`/`SSM:` spec whose plugin is not enabled fails the boot with an error naming the `plugin =` line to add; host applications that embed the manager without the plugins can still register handlers from `main()` via `register_spec_handler()`.

### Bond Providers (Underwriters)
Depot accounts that underwrite provable statements on `sysio.bond` with depot-native tokens (WIRE or shadow LIQ). Today the issuer is `sysio.synd`: each syndication envelope is released only after its statement is bonded. A bond provider accepts a share of a request, earns a pro-rata share of the bounty when the statement is approved, and forfeits the bond to the issuer if the statement is resolved invalid. Any depot account can underwrite with the `batch_operator_plugin`'s underwriter role, which bonds an envelope only once the outpost confirms it.

### Node Owners
Holders of a node-owner NFT who commit it on the Ethereum outpost (`NODE_OWNER_REG`). They are registered on `sysio.roa`, receive node-owner WIRE distributions from `sysio.system`, and form the Tier-1 electorate that votes on `sysio.chalg` envelope disputes.

---

## System Contracts

| Contract | Role |
|----------|------|
| **sysio.msgch** | OPP channel — receives inbound envelopes, evaluates consensus, routes attestations, queues and builds outbound envelopes, cranks each chain's epoch |
| **sysio.epoch** | One consensus epoch per outpost chain, each with its sliding-window batch-operator schedule, and the single economic clock (emissions, withdrawal maturity), emissions gate |
| **sysio.opreg** | Operator registry and depot-native collateral ledger (deposit, withdraw queue, pull claims, slashing, termination), and the chains each batch operator serves (per-chain eviction) |
| **sysio.chalg** | Envelope-dispute vote by Tier-1 node owners; slash execution |
| **sysio.synd** | Liquidity syndication ledger: syndication envelopes, bonded release, desyndication, rate limits |
| **sysio.bond** | Generic bonded underwriting of provable statements |
| **sysio.liq** | Shadow liq tokens (`LIQETH`, `LIQSOL`) minted against outpost custody, with a WIRE yield index |
| **sysio.swap** | Depot-local constant-product AMM; every pair's second leg is WIRE |
| **sysio.kicker** | Budgeted simple-accrual T5 WIRE gifts to LIQ holders, priced by swap TWAP with bounded accrual and daily payouts |
| **sysio.dclaim** | Funded WIRE launch import, account linking and claims |
| **sysio.andon** | Emergency stops: a custody cord freezing depot fund egress, and an account-creation cord freezing `newuser` |
| **sysio.roa** | Resources and node-owner registry |
| **sysio.authex** | Links a depot account to its external-chain keys |
| **sysio.chains** / **sysio.tokens** | Chain (outpost) and token registries |
| **sysio.system** | Emissions and producer / batch-operator / node-owner pay |

---

## Ethereum Outpost Contracts

| Contract | Role |
|----------|------|
| **OPP.sol** | Outbound — queues attestations, seals and emits the outpost's per-epoch envelope |
| **OPPInbound.sol** | Inbound — accepts chunked `epochIn` deliveries, validates group consensus and the envelope chain, routes attestations to handlers |
| **SyndicationPool.sol** | liqETH custody: `syndicate` (`SYNDICATE_LIQ`), `realizeYield` (`LIQ_YIELD`), `DESYNDICATE_LIQ` payout |
| **BAR.sol** | Node-owner NFT escrow emitting `NODE_OWNER_REG` |
| **OutpostManager.sol** | OPP endpoint and role wiring |

On Solana the outpost lives in the `liqsol-core` program (`instructions/opp/`), alongside liqSOL staking and syndication.

---

## Consensus & Security

- **Group consensus**: An envelope is accepted on the first strict majority of the seats of the chain's active group, at any time in the epoch. Only the deliveries of operators eligible to deliver count, and every seat counts toward the majority, as on both outposts: a slashed or inactive operator never lowers the number needed.
- **Envelope hash chains**: Each envelope carries the digest of its predecessor on the same stream, and messages carry sequence numbers, so envelopes and messages cannot be reordered or replayed.
- **Disputes**: A split opens a `sysio.chalg` dispute once no delivered version can still reach a strict majority; a split a silent operator can still decide waits for it, or for governance. The dispute pauses that chain's epoch until Tier-1 node owners vote a canonical envelope; other chains keep advancing.
- **Slashing**: Operators that delivered a non-canonical envelope are slashed when the epoch's winner is accepted, by consensus or by the vote; silence is never slashed.
- **Bonded syndication**: Syndicated value is released on the depot only after `sysio.bond` underwriters bond the syndication statement; anyone may challenge it during the challenge window.
- **Emergency stop**: `sysio.andon` freezes depot fund egress; outposts pause independently (`SyndicationPool` pause on Ethereum, `frozen` on Solana). A second, independent depot cord freezes `sysio.roa::newuser`, pulled automatically when the network-wide account-creation rate reaches its threshold.

---

## The Vision

Wire Network implements a trustless, consensus-backed omnichain infrastructure where:

1. **OPP** provides a single deterministic message encoding across all blockchains
2. **Batch operators** collectively relay and validate messages with no single point of failure
3. **Bond providers** stand behind every syndication statement with slashable bonds
4. **On-chain governance** handles scheduling (epochs), routing (message channel), and economic enforcement (collateral, bonds, disputes)
5. **Atomic cross-chain settlement** — no bridging overhead, no trusted intermediaries
