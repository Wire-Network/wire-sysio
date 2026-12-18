# Outpost Solana Client Plugin

The `outpost_solana_client_plugin` provides Solana JSON-RPC client integration for Wire Sysio. It manages the lifecycle and configuration of one or more `solana_client` instances, each backed by a `signature_provider` for transaction signing.

## Table of Contents

- [Plugin Configuration](#plugin-configuration)
- [Class Diagrams](#class-diagrams)
- [Inbound Dispatch Manifests](#inbound-dispatch-manifests)
- [Outpost Cranks](#outpost-cranks)
- [Outbound Backlog](#outbound-backlog)
- [Envelope Chunk and Delivery Tally Cleanup](#envelope-chunk-and-delivery-tally-cleanup)
- [Client Architecture](#client-architecture)
- [solana_client (RPC Client)](#solana_client-rpc-client)
- [solana_program_data_client (Raw/Vanilla Programs)](#solana_program_data_client-rawvanilla-programs)
- [solana_program_client (Anchor/IDL Programs)](#solana_program_client-anchoridl-programs)
- [Typed Account Data with FC_REFLECT](#typed-account-data-with-fc_reflect)
- [Complete Tool Example](#complete-tool-example)
- [Supported Borsh Types](#supported-borsh-types)

---

## Plugin Configuration

### Required Plugins

The plugin depends on two other plugins that must also be configured:

- `signature_provider_manager_plugin` -- manages signing keys
- `outpost_client_plugin` -- base outpost client infrastructure

### Command-Line / Config File Options

#### `--signature-provider` (required)

Registers a signing key. Format:

```
<name>,<chain-kind>,<key-type>,<public-key>,<provider-type>:<data>
```

| Field | Description |
|---|---|
| `name` | Lookup ID for this provider (used in `--outpost-solana-client`) |
| `chain-kind` | Target chain: `solana`, `ethereum`, `wire` |
| `key-type` | Native key type: `solana` (ED25519) |
| `public-key` | Base58-encoded Solana public key |
| `provider-type:data` | `KEY:<private-key>`, `SSM:<param-ref>`, or `KMS:<key-ref>` for an AWS KMS `ECC_NIST_EDWARDS25519` key (`KIOD:` cannot sign Solana messages) |

Example using the repository's public test fixture key:

```
--signature-provider sol-signer,solana,solana,FDkbys9aWZSSCMYmstq948DfFmjxY69x4qUj7KSr7LCa,KEY:5pNoVifxrWsaAPDyaKGPoKiPjhhbHGaEFdTVmjx9qZJKS472eGsA5118YqEf2m7xUreC2kv6TDq9sssRceeQXHrJ
```

#### `--outpost-solana-client` (required, multi-token)

Registers a Solana RPC client instance. Format:

```
<client-id>,<sig-provider-id>,<rpc-url>
```

| Field | Description |
|---|---|
| `client-id` | Unique identifier for this client instance |
| `sig-provider-id` | Explicit, non-empty name of a registered `--signature-provider` |
| `rpc-url` | Solana JSON-RPC endpoint URL |

Startup resolves the signer reference exactly and requires it to use the
Solana chain and key type. Anonymous signature-provider aliases cannot be
referenced.

Multiple clients can be configured:

```
--outpost-solana-client devnet-client,sol-signer,https://api.devnet.solana.com
--outpost-solana-client mainnet-client,sol-mainnet-signer,https://api.mainnet-beta.solana.com
```

HTTPS RPC endpoints use system CA roots and mandatory DNS/IP identity verification. Use
`--outpost-solana-additional-ca-file <bundle.pem>` or
`--outpost-solana-additional-ca-path <hashed-directory>` to add private trust roots. Use
`--outpost-solana-proxy http://host:port` for an explicit proxy. Verification cannot be disabled, and proxy
environment variables are not applied implicitly.

#### `--solana-idl-file` (optional, multi-token)

Loads one or more Anchor IDL JSON files for use with `solana_program_client`:

```
--solana-idl-file /path/to/counter.json /path/to/another_program.json
```

#### `--solana-outpost-program-name` (optional, default `opp_outpost`)

Anchor IDL program name of the Solana OPP outpost. When an outpost client is
constructed, the loaded `--solana-idl-file` set is filtered to programs whose
IDL name matches this value. The default names a standalone `opp_outpost`
program, which wire-solana no longer builds: the OPP outpost is hosted inside the
`liqsol-core` program, whose generated IDL is named `liqsol_core`, so deployments
pass:

```
--solana-outpost-program-name liqsol_core
```

### Full Example

```bash
./outpost_solana_client_tool \
   --signature-provider sol-signer,solana,solana,FDkbys9aWZSSCMYmstq948DfFmjxY69x4qUj7KSr7LCa,KEY:5pNoVifxrWsaAPDyaKGPoKiPjhhbHGaEFdTVmjx9qZJKS472eGsA5118YqEf2m7xUreC2kv6TDq9sssRceeQXHrJ \
   --outpost-solana-client my-client,sol-signer,https://api.devnet.solana.com \
   --solana-idl-file ./idl/counter_anchor.json
```

### Config File

The same options work in a config `.ini` file:

```ini
signature-provider = sol-signer,solana,solana,FDkbys9aWZSSCMYmstq948DfFmjxY69x4qUj7KSr7LCa,KEY:5pNoVifxrWsaAPDyaKGPoKiPjhhbHGaEFdTVmjx9qZJKS472eGsA5118YqEf2m7xUreC2kv6TDq9sssRceeQXHrJ
outpost-solana-client = my-client,sol-signer,https://api.devnet.solana.com
solana-idl-file = ./idl/counter_anchor.json
```

---

## Class Diagrams

### Plugin & Client Hierarchy

```plantuml
@startuml
skinparam classAttributeIconSize 0
skinparam classFontSize 12
skinparam packageFontSize 14
skinparam linetype ortho
hide empty members

package "sysio" {
   class outpost_solana_client_plugin {
      - my : unique_ptr<impl>
      + plugin_initialize(options)
      + plugin_startup()
      + plugin_shutdown()
      + set_program_options(cli, cfg)
      + get_clients() : vector<solana_client_entry_ptr>
      + get_client(id) : solana_client_entry_ptr
      + get_idl_files() : vector<pair<path, vector<program>>>
   }

   class solana_client_entry_t <<struct>> {
      + id : string
      + url : string
      + signature_provider : signature_provider_ptr
      + client : solana_client_ptr
   }

   outpost_solana_client_plugin "1" *-- "1..*" solana_client_entry_t : manages >
}

package "fc::network::solana" {
   class solana_client <<enable_shared_from_this>> {
      - _signature_provider : signature_provider_ptr
      - _pubkey : solana_public_key
      - _client : json_rpc_client
      - _programs_map : threadsafe_map
      - _data_programs_map : threadsafe_map
      __Account Methods__
      + get_account_info(address, commitment) : optional<account_info>
      + get_balance(address, commitment) : uint64_t
      + get_multiple_accounts(addresses, commitment)
      __Block / Slot Methods__
      + get_block_height(commitment) : uint64_t
      + get_slot(commitment) : uint64_t
      + get_block(slot, commitment) : variant
      + get_latest_blockhash(commitment) : blockhash_info
      __Transaction Methods__
      + send_transaction(tx, skip_preflight) : string
      + simulate_transaction(tx, commitment) : variant
      + get_transaction(sig, commitment) : variant
      + request_airdrop(address, lamports) : string
      __Transaction Building__
      + create_transaction(instructions, fee_payer) : transaction
      + sign_transaction(tx) : transaction
      + send_and_confirm_transaction(tx, commitment) : string
      __Program Client Factory__
      + get_program<C>(program_id, idls) : shared_ptr<C>
      + get_data_program<C>(program_id) : shared_ptr<C>
      __Other__
      + execute(method, params) : variant
      + get_pubkey() : solana_public_key
      + get_version() : variant
   }

   solana_client_entry_t o-- solana_client : client >
}

package "fc::crypto" {
   interface signature_provider_ptr <<shared_ptr>> {
      + sign(digest) : signature
      + public_key() : public_key_type
   }
}

solana_client_entry_t o-- signature_provider_ptr : signature_provider >
solana_client --> signature_provider_ptr : signs with >

@enduml
```

### Program Client Classes

```plantuml
@startuml
skinparam classAttributeIconSize 0
skinparam classFontSize 12
skinparam linetype ortho
hide empty members

package "fc::network::solana" {
   class solana_program_data_client <<enable_shared_from_this>> {
      + program_id : solana_public_key
      + client : solana_client_ptr
      __Public API__
      + call(data, accounts, commitment) : vector<uint8_t>
      + send_tx(data, accounts) : string
      + send_and_confirm_tx(data, accounts, commitment) : string
      __Protected__
      # create_call() : solana_program_data_call_fn
      # create_tx() : solana_program_data_tx_fn
      # build_instruction(data, accounts) : instruction
   }

   class solana_program_client <<enable_shared_from_this>> {
      + program_id : solana_public_key
      + client : solana_client_ptr
      - _idl_map : threadsafe_map<string, instruction>
      - _program : shared_ptr<idl::program>
      __IDL Lookup__
      + has_idl(name) : bool
      + get_idl(name) : instruction&
      + get_program() : idl::program*
      __Execute (Manual Accounts)__
      + execute_call(instr, accounts, params, commitment) : variant
      + execute_tx(instr, accounts, params) : string
      + resolve_accounts(instr, params, overrides) : vector<account_meta>
      __Account Data__
      + get_account_data<RT>(type_name, address, commitment) : RT
      __Protected: Callable Factories__
      # create_call<RT, Args>(instr) : solana_program_call_fn
      # create_tx<RT, Args>(instr) : solana_program_tx_fn
      # create_account_data_get<RT>(type_name, pda) : solana_program_account_data_fn
      __Protected: Borsh Encode/Decode__
      # encode_type(encoder, value, type)
      # encode_fields(encoder, value, fields)
      # decode_type(decoder, type) : variant
      # decode_fields(decoder, fields) : variant
      # decode_account_data(data, account_name) : variant
      # build_instruction_data(instr, params) : vector<uint8_t>
      # derive_pda(seeds, params) : pair<pubkey, bump>
   }

   class solana_client {
   }

   solana_client ..> solana_program_client : "get_program<C>()" >
   solana_client ..> solana_program_data_client : "get_data_program<C>()" >
   solana_program_data_client --> solana_client : client >
   solana_program_client --> solana_client : client >
}

@enduml
```

### Tool Example Clients

The following diagram shows the concrete client implementations from `solana_client_rpc_tool/main.cpp`, demonstrating both raw and IDL-based program interaction patterns.

```plantuml
@startuml
skinparam classAttributeIconSize 0
skinparam classFontSize 12
skinparam linetype ortho
hide empty members

' ── Base classes (simplified) ──

abstract class solana_program_data_client {
   + program_id : solana_public_key
   + client : solana_client_ptr
   + call(data, accounts) : vector<uint8_t>
   + send_tx(data, accounts) : string
   + send_and_confirm_tx(data, accounts) : string
}

abstract class solana_program_client {
   + program_id : solana_public_key
   + client : solana_client_ptr
   # create_tx<RT,Args>(instr) : solana_program_tx_fn
   # create_call<RT,Args>(instr) : solana_program_call_fn
   # create_account_data_get<RT>(type, pda) : solana_program_account_data_fn
   + get_idl(name) : instruction&
   + get_account_data<RT>(type, address) : RT
}

' ── Typed account data struct ──

class account_counter_data <<struct>> {
   + count : uint64_t
   + bump : uint8_t
   __ FC_REFLECT __
   (count)(bump)
}

' ── Raw / vanilla counter client ──

class solana_program_test_counter_data_client <<struct>> {
   + counter_pda : solana_public_key
   + counter_bump : uint8_t
   --
   + get_counter_value() : uint64_t
   + increment(amount : uint64_t) : string
}

' ── Anchor counter client (fc::variant) ──

class solana_program_test_counter_anchor_client <<struct>> {
   + counter_pda : solana_public_key
   + counter_bump : uint8_t
   + initialize : solana_program_tx_fn<string>
   + increment : solana_program_tx_fn<string, uint64_t>
   + get_counter : solana_program_account_data_fn<fc::variant>
   --
   + is_initialized() : bool
   + get_counter_value() : uint64_t
   + get_counter_data() : fc::variant
}

' ── Anchor counter client (typed struct) ──

class solana_program_test_counter_anchor_typed_client <<struct>> {
   + counter_pda : solana_public_key
   + counter_bump : uint8_t
   + initialize : solana_program_tx_fn<string>
   + increment : solana_program_tx_fn<string, uint64_t>
   + get_counter : solana_program_account_data_fn<account_counter_data>
   --
   + is_initialized() : bool
   + get_counter_value() : uint64_t
}

' ── Inheritance ──

solana_program_data_client <|-- solana_program_test_counter_data_client
solana_program_client <|-- solana_program_test_counter_anchor_client
solana_program_client <|-- solana_program_test_counter_anchor_typed_client

' ── Typed client uses the reflected struct ──

solana_program_test_counter_anchor_typed_client ..> account_counter_data : "returns from\nget_counter()" >

note right of solana_program_test_counter_data_client
   **Raw program** (Cdea2BC...)
   Manual instruction data
   and account list construction.
   No IDL required.
end note

note right of solana_program_test_counter_anchor_client
   **Anchor program** (8qR5fPr...)
   IDL-driven: accounts auto-resolved,
   args Borsh-encoded from IDL.
   Returns fc::variant.
end note

note right of solana_program_test_counter_anchor_typed_client
   **Anchor program** (8qR5fPr...)
   Same as above but returns
   strongly-typed account_counter_data
   via FC_REFLECT deserialization.
end note

@enduml
```

### Plugin Lifecycle Sequence

```plantuml
@startuml
skinparam participantFontSize 12
skinparam sequenceFontSize 11

participant "main()" as Main
participant "outpost_solana_client_plugin" as Plugin
participant "signature_provider_manager" as SigMgr
participant "solana_client" as Client
participant "solana_program_client" as ProgramClient

Main -> Plugin : plugin_initialize(options)
activate Plugin

Plugin -> Plugin : load IDL files\n(--solana-idl-file)

note right of Plugin
  the signature_provider_manager -- an
  APPBASE_PLUGIN_REQUIRES dependency --
  created every configured provider at its
  own plugin_initialize, before this runs,
  so providers resolve here regardless of
  --plugin ordering
end note

loop for each --outpost-solana-client spec
   Plugin -> Plugin : parse + validate spec
   Plugin -> SigMgr : get_provider(sig_id)
   SigMgr --> Plugin : signature_provider_ptr

   Plugin -> Client ** : new solana_client(sig_provider, rpc_url)
   Plugin -> Plugin : add_client(id, entry)
end

Plugin --> Main : initialized
deactivate Plugin

Main -> Plugin : get_client("sol-local")
Plugin --> Main : solana_client_entry_ptr

Main -> Client : get_program<MyClient>(program_id, idls)
Client -> ProgramClient ** : new MyClient(client, program_id, idls)
Client --> Main : shared_ptr<MyClient>

Main -> ProgramClient : initialize()
ProgramClient -> ProgramClient : resolve_accounts()\nbuild_instruction_data()
ProgramClient -> Client : send_and_confirm_transaction(tx)
Client --> ProgramClient : signature
ProgramClient --> Main : signature

Main -> ProgramClient : get_counter(commitment)
ProgramClient -> Client : get_account_info(pda)
Client --> ProgramClient : account_info
ProgramClient -> ProgramClient : decode_account_data()
ProgramClient --> Main : decoded data (variant or struct)

@enduml
```

---

## Inbound Dispatch Manifests

Settlement of a consensus envelope is a separate instruction (`dispatch_attestations`)
driven from the on-chain cursor, and every effect account a handler resolves out of
`remaining_accounts` must be derived by this relay. `extract_inbound_effects` walks the
envelope once, in dispatch order, and `build_dispatch_manifests` derives one manifest per
attestation. Attestations that need no effect account (`OPERATORS`, `BATCH_OPERATOR_GROUPS`)
keep an empty manifest so the indices stay aligned with the on-chain cursor. The one shape
that needs effect accounts, and what it derives:

| `effect_shape` | Attestation | Accounts derived |
|---|---|---|
| `desyndicate_liq` | `DESYNDICATE_LIQ` | the liqSOL pool's `GlobalState` and `DistributionState` singletons, the pool authority, the pool and user Token-2022 ATAs with their `UserRecord`s, the holder’s payout preference PDA and its configured destination accounts if present, the bucket ATA, the liqSOL mint, Token-2022, the bucket authority, the mint's transfer-hook program and extra-metas PDA, and liqsol-core itself; plus, for every non-zero request id and even when `DistributionState` cannot be read, the writable `PendingPayout` PDA (`["pending_desyndication", request_id_le8]`) the handler stores the payout at whenever it cannot pay inline: the outpost is frozen, the solvency check finds a custody shortfall, a share record is still the legacy layout, or the settlement meets any other chain-state refusal (wire-solana `PendingPayoutReason`: `OutpostFrozen`, `CustodyShortfall`, `LegacyUserRecord`, `SettlementRefused`). Without it any of these aborts the dispatch with `EffectAccountMissing` |
| `auto_convert_liq` | `AUTO_CONVERT_LIQ` | the writable `AutoConversionOrder` PDA derived from the initial terms commitment. A keeper supplies sale accounts in a later transaction. |

Custody is read from the account the on-chain handler branches on (`DistributionState`),
never from the mutable `OutpostConfig` token map. An absent account degrades to the accounts the handler needs to log-and-skip; a
present but unreadable one throws, because a guessed manifest is one the program is
guaranteed to abort on. Each shape's account list is in lock-step with the program's
`require_remaining_account` calls in wire-solana `inbound.rs`: a program-side change to
what a handler requires and the matching shape here must move together. The relay
boot-checks the declarations it decodes (`EpochDeliveries`, `LatestOutboundEnvelope`, and
`DistributionState` on a program that declares it) so a drifted IDL fails at startup rather
than on the first drain.

### Solana Transaction Budgets

Data chunk uploads confirm at `processed`; the terminal `epoch_in` waits for
`confirmed`. The job calls every tick until this operator's inbound reply, read at
`finalized`, is recorded by the depot. A delivery the outpost already recorded under
this relay (its key among `EpochDeliveries.deliveries`, read at `processed`) is not
sent again: the outpost tips on the delivery that completes a strict majority, so only
the rest of the group can settle it. When that epoch has tipped the call drains its
dispatch instead. The read gets the settled check's short budget, and a failed or
timed-out read is not known recorded, so the delivery goes out.
Epoch 1 is the exception: until it tips, a recorded delivery re-sends its terminal
call at most once per 10 s (`RESEEDABLE_RESEND_INTERVAL`, the shortest chain minimum
`sysio.epoch` accepts), because an `opp_bootstrap` reseed can replace the group under
the open tally and leave the kept members' recorded deliveries a majority of the new
group, which tips only on a terminal call. The batch-operator role boot-checks that
`EpochDeliveries` declares `deliveries` as records carrying an `operator` pubkey.

Envelope data chunks stay bare so the full 668-byte chunk remains within Solana's
1,232-byte packet limit. The separate zero-data terminal `epoch_in` call and every
`dispatch_attestations` round use the producer's ordered ComputeBudget preamble:

1. request a 256,000-byte heap frame;
2. set the compute-unit limit to 1,400,000; and
3. invoke liqsol-core.

The limit is an execution ceiling, not expected consumption. Terminal admission and
dispatch share one budget definition and preamble builder, matching liqsol-core's
capacity tests.

`epoch_in_full_data_chunk_fits_packet_limit`,
`epoch_in_terminal_budget_matches_producer_and_fits_packet_limit`, and
`dispatch_attestations_full_manifest_fits_packet_limit` serialize the production
instruction vectors. They pin the bare chunk behavior, exact heap/CU ordering, and
packet size at the relay's full dynamic-account budget against the 1,232-byte limit.
The tests report measured sizes for the current IDL and account layout.

## Outpost Cranks

While this operator is elected on the chain, the outbound relay job calls `crank_outpost`
after its delivery call, at most once per chain minimum, whether or not the chain advances.
On Solana that is liqsol-core's permissionless
`report_liq_yield`: it claims the syndicated pool's pending rewards and reports the delta
since the previous report as one `LIQ_YIELD` attestation (a no-op on chain when nothing
new was claimed). The relay reads `GlobalState` first and submits only when it is
PostLaunch, its emergency stop (`frozen`) is clear, and `paused` is false. Frozen or
paused outposts are logged at info and skipped. The relay decodes `GlobalState` through
the loaded IDL, which must declare bool `frozen` and `paused` fields (checked at startup);
a bad discriminator, truncated data or an invalid field fails the crank before any
transaction is built. Decode failures identify the PDA and account length so an IDL/program
mismatch can be diagnosed. Reports request 800,000 compute units, matching liqsol-core's
`executeReportLiqYield` helper. The relay derives
every account of the instruction (`report_liq_yield_overrides`),
signs with the operator's Solana key, and skips on a program that does not declare the
instruction. A failed crank is logged by the job and tried again a chain minimum later.

## Outbound Backlog

`read_outbound_backlog` reads `OutboundMessageBuffer` and `LatestOutboundEnvelope` in one
`getMultipleAccounts` at `confirmed` with a header-only `dataSlice`, so the count and the
latest emitted epoch come from one bank. It reports `attestation_count`, read at its fixed
offset of the `repr(C)` buffer, as the pending count and `LatestOutboundEnvelope.epoch_index`
as the latest emitted epoch. Boot decodes an `OutboundMessageBuffer` probe through the loaded
IDL and refuses one whose `attestation_count` is not a u16 at that offset. The buffer does not date its backlog, so the age is reported as
zero, which the depot counts as the report's time. Each account must be present, owned by
the program and carry its IDL discriminator.

---

## Envelope Chunk and Delivery Tally Cleanup

The batch operator reaps its own settled `EnvelopeChunks` buffers after delivery,
on delivery-path settled skips, and on idle inbound ticks. It calls
`cleanup_envelope_chunks` only after the epoch
has drained and its outbound envelope has been emitted, returning rent to the
uploader. Sweeps close oldest buffers first within a five-second budget; failures
and repeated deadline stops without progress back off before retrying.

The RPC endpoint must allow `getProgramAccounts` with discriminator and operator
`memcmp` filters and a header-only `dataSlice`, as well as `getMultipleAccounts`
with a header-only `dataSlice` for both settlement gates in one `confirmed`
snapshot. Cleanup uses `confirmed`; inbound envelope delivery still reads the full
outbound account at `finalized`. A failed close is reconciled by a `getAccountInfo`
absence read of that exact buffer at `processed`.

The batch operator's loaded IDL must declare `cleanup_envelope_chunks`,
`EnvelopeChunks`, `OutpostConfig` and `LatestOutboundEnvelope`. Boot validates the
`EnvelopeChunks` epoch/operator offsets and both settlement cursor offsets against
that IDL so header drift fails visibly at startup.

The same sweep also reaps the `EpochDeliveries` tallies this operator's `epoch_in`
created (the first `epoch_in` of an epoch pays for its tally), by
`cleanup_epoch_deliveries`, under the same settlement gates, budget and back-off.
Discovery is a second `getProgramAccounts` read with discriminator and `payer`
`memcmp` filters and no `dataSlice`; `payer` sits at a fixed offset ahead of the
recorded deliveries. This is optional: when the loaded IDL does not declare
`cleanup_epoch_deliveries`, the relay logs it at startup and leaves tallies alone.
When it does, boot validates the `EpochDeliveries` epoch/payer offsets against the IDL.

---

## Client Architecture

```
outpost_solana_client_plugin
   |
   +-- solana_client (JSON-RPC + signing)
          |
          +-- get_program<T>()       --> solana_program_client  (Anchor/IDL)
          +-- get_data_program<T>()  --> solana_program_data_client (raw/vanilla)
```

- **`solana_client`** -- low-level RPC client with transaction signing
- **`solana_program_data_client`** -- base class for raw (non-IDL) program interaction
- **`solana_program_client`** -- base class for Anchor/IDL-based program interaction with automatic account resolution, Borsh encoding/decoding, and typed callable functions

Client instances are cached by `(program_id, client_type)` pair, so calling `get_program<MyClient>(id)` multiple times returns the same instance.

---

## solana_client (RPC Client)

The `solana_client` wraps all standard Solana JSON-RPC methods and provides transaction building/signing.

### Accessing the Client

```cpp
#include <sysio/outpost_solana_client_plugin.hpp>

auto& sol_plug = app->get_plugin<sysio::outpost_solana_client_plugin>();
auto client_entry = sol_plug.get_client("my-client");
auto& client = client_entry->client; // solana_client_ptr
```

### Basic RPC Queries

```cpp
// Chain info
auto slot = client->get_slot();
auto block_height = client->get_block_height();
auto version = client->get_version();

// Account info
auto balance = client->get_balance(client->get_pubkey());
auto account = client->get_account_info(some_address);

// Blockhash
auto blockhash = client->get_latest_blockhash();
```

### Building and Sending Transactions

```cpp
// Build a system transfer instruction
auto instr = system::instructions::transfer(from, to, lamports);

// Create, sign, and send
auto tx = client->create_transaction({instr}, client->get_pubkey());
client->sign_transaction(tx);
auto sig = client->send_and_confirm_transaction(tx);
```

---

## solana_program_data_client (Raw/Vanilla Programs)

For programs without an Anchor IDL. You manually construct instruction data and account lists.

### Defining a Custom Data Client

From `solana_client_rpc_tool/main.cpp` -- the raw counter program client:

```cpp
#include <fc/network/solana/solana_client.hpp>
#include <fc/network/solana/solana_system_programs.hpp>

using namespace fc::network::solana;

struct solana_program_test_counter_data_client : solana_program_data_client {
   static constexpr const char* COUNTER_SEED = "counter";

   solana_public_key counter_pda;
   uint8_t counter_bump;

   solana_program_test_counter_data_client(const solana_client_ptr& client,
                                           const solana_public_key& program_id)
      : solana_program_data_client(client, program_id) {
      std::vector<std::vector<uint8_t>> seeds = {
         std::vector<uint8_t>(COUNTER_SEED, COUNTER_SEED + strlen(COUNTER_SEED))
      };
      std::tie(counter_pda, counter_bump) =
         system::find_program_address(seeds, program_id);
   }

   uint64_t get_counter_value() {
      auto account_info = client->get_account_info(counter_pda);
      if (!account_info.has_value() || account_info->data.size() < 8)
         return 0;
      uint64_t value = 0;
      std::memcpy(&value, account_info->data.data(), sizeof(uint64_t));
      return value;
   }

   std::string increment(uint64_t increment_amount) {
      // Build raw instruction data: 8-byte little-endian u64
      std::vector<uint8_t> data(8);
      std::memcpy(data.data(), &increment_amount, sizeof(uint64_t));

      // Build accounts manually
      std::vector<account_meta> accounts = {
         account_meta::signer(client->get_pubkey(), true),
         account_meta::writable(counter_pda, false),
         account_meta::readonly(system::program_ids::SYSTEM_PROGRAM, false)
      };

      return send_and_confirm_tx(data, accounts);
   }
};
```

### Using the Data Client

```cpp
auto program_id = solana_public_key::from_base58("Cdea2BCiWYBPTQJQq2oWjn5vCkfgENSHNG4GVnWqSvyw");
auto raw_counter = client->get_data_program<solana_program_test_counter_data_client>(program_id);

uint64_t value = raw_counter->get_counter_value();

auto sig = raw_counter->increment(1);
uint64_t new_value = raw_counter->get_counter_value();
```

---

## solana_program_client (Anchor/IDL Programs)

For Anchor programs with IDL definitions. The client automatically handles:

- Borsh encoding/decoding of instruction arguments
- Anchor 8-byte instruction discriminators
- Account resolution (signers, PDAs, fixed addresses)
- PDA derivation from IDL seed definitions
- Account data decoding from IDL type definitions

### Defining an Anchor Client

From `solana_client_rpc_tool/main.cpp` -- the Anchor counter program client:

```cpp
#include <fc/network/solana/solana_client.hpp>
#include <fc/network/solana/solana_system_programs.hpp>

using namespace fc::network::solana;

struct solana_program_test_counter_anchor_client : solana_program_client {
   static constexpr const char* COUNTER_SEED = "counter";

   solana_public_key counter_pda;
   uint8_t counter_bump;

   // Typed callable functions -- created from IDL
   solana_program_tx_fn<std::string> initialize;
   solana_program_tx_fn<std::string, uint64_t> increment;
   solana_program_account_data_fn<fc::variant> get_counter;

   solana_program_test_counter_anchor_client(const solana_client_ptr& client,
                                              const solana_public_key& program_id,
                                              const std::vector<idl::program>& idls = {})
      : solana_program_client(client, program_id, idls) {
      std::vector<std::vector<uint8_t>> seeds = {
         std::vector<uint8_t>(COUNTER_SEED, COUNTER_SEED + strlen(COUNTER_SEED))
      };
      std::tie(counter_pda, counter_bump) =
         system::find_program_address(seeds, program_id);

      // Bind IDL instructions to typed callable functions
      initialize = create_tx<std::string>(get_idl("initialize"));
      increment  = create_tx<std::string, uint64_t>(get_idl("increment"));

      // Bind account data getter (returns fc::variant)
      get_counter = create_account_data_get<fc::variant>("Counter", counter_pda);
   }

   bool is_initialized() {
      auto account_info = client->get_account_info(counter_pda);
      return account_info.has_value() && !account_info->data.empty();
   }

   uint64_t get_counter_value() {
      if (!is_initialized())
         return 0;
      return get_counter(commitment_t::confirmed)["count"].as_uint64();
   }

   fc::variant get_counter_data() {
      if (!is_initialized())
         return fc::variant();
      return get_account_data<fc::variant>("Counter", counter_pda);
   }
};
```

### Using the Anchor Client

```cpp
auto program_id = solana_public_key::from_base58("8qR5fPrG9YWSWc68NLArP8m4JhM4e1T3aJ4waV9RKYQb");
auto anchor_counter = client->get_program<solana_program_test_counter_anchor_client>(
   program_id, all_idls);

// Initialize (accounts auto-resolved from IDL)
if (!anchor_counter->is_initialized()) {
   auto sig = anchor_counter->initialize();
}

// Read current value
uint64_t value = anchor_counter->get_counter_value();

// Increment (argument Borsh-encoded from IDL args definition)
auto sig = anchor_counter->increment(5);
uint64_t new_value = anchor_counter->get_counter_value();
```

### Key API

| Method | Description |
|---|---|
| `get_idl(name)` | Look up an IDL instruction definition by name |
| `create_tx<RT, Args...>(instr)` | Create a state-changing transaction function |
| `create_call<RT, Args...>(instr)` | Create a read-only simulation function |
| `create_account_data_get<RT>(type, pda)` | Create a reusable account data getter |
| `get_account_data<RT>(type, address)` | One-shot fetch and decode account data |
| `resolve_accounts(instr, params, overrides)` | Manually resolve accounts from IDL |

---

## Typed Account Data with FC_REFLECT

Instead of accessing decoded account data through `fc::variant` with string key lookups, you can define a C++ struct that mirrors the IDL type and use `FC_REFLECT` for automatic deserialization.

### Example: IDL Type Definition

Given an Anchor IDL with this type:

```json
{
  "types": [
    {
      "name": "Counter",
      "type": {
        "kind": "struct",
        "fields": [
          { "name": "count", "type": "u64" },
          { "name": "bump", "type": "u8" }
        ]
      }
    }
  ]
}
```

### Step 1: Define a Matching C++ Struct

The struct field names **must** match the IDL field names exactly. The IDL decoder first produces an `fc::variant`, and `FC_REFLECT` enables conversion to your struct via `variant.as<T>()`.

```cpp
#include <fc/reflect/reflect.hpp>

struct account_counter_data {
   uint64_t count = 0;
   uint8_t bump = 0;
};
FC_REFLECT(account_counter_data, (count)(bump))
```

### Step 2: Define a Typed Client

From `solana_client_rpc_tool/main.cpp` -- the typed Anchor counter client:

```cpp
struct solana_program_test_counter_anchor_typed_client : solana_program_client {
   static constexpr const char* COUNTER_SEED = "counter";

   solana_public_key counter_pda;
   uint8_t counter_bump;

   solana_program_tx_fn<std::string> initialize;
   solana_program_tx_fn<std::string, uint64_t> increment;

   // Typed getter -- returns account_counter_data directly
   solana_program_account_data_fn<account_counter_data> get_counter;

   solana_program_test_counter_anchor_typed_client(
      const solana_client_ptr& client,
      const solana_public_key& program_id,
      const std::vector<idl::program>& idls = {})
      : solana_program_client(client, program_id, idls) {
      std::vector<std::vector<uint8_t>> seeds = {
         std::vector<uint8_t>(COUNTER_SEED, COUNTER_SEED + strlen(COUNTER_SEED))};
      std::tie(counter_pda, counter_bump) =
         system::find_program_address(seeds, program_id);

      initialize = create_tx<std::string>(get_idl("initialize"));
      increment  = create_tx<std::string, uint64_t>(get_idl("increment"));

      // Use account_counter_data instead of fc::variant
      get_counter = create_account_data_get<account_counter_data>("Counter", counter_pda);
   }

   bool is_initialized() {
      auto account_info = client->get_account_info(counter_pda);
      return account_info.has_value() && !account_info->data.empty();
   }

   uint64_t get_counter_value() {
      if (!is_initialized())
         return 0;
      // Direct struct field access -- no string key lookups
      return get_counter(commitment_t::confirmed).count;
   }
};
```

### Step 3: Use It

```cpp
auto typed_counter = client->get_program<solana_program_test_counter_anchor_typed_client>(
   program_id, all_idls);

// get_counter() returns account_counter_data, not fc::variant
account_counter_data data = typed_counter->get_counter(commitment_t::confirmed);
uint64_t count = data.count;
uint8_t bump = data.bump;

// Or use the convenience method
uint64_t value = typed_counter->get_counter_value();
```

### IDL Type to C++ Type Mapping for FC_REFLECT

| IDL Type | C++ Type |
|---|---|
| `bool` | `bool` |
| `u8` | `uint8_t` |
| `u16` | `uint16_t` |
| `u32` | `uint32_t` |
| `u64` | `uint64_t` |
| `u128` | `fc::uint128` |
| `u256` | `fc::uint256` |
| `i8` | `int8_t` |
| `i16` | `int16_t` |
| `i32` | `int32_t` |
| `i64` | `int64_t` |
| `i128` | `fc::int128` |
| `i256` | `fc::int256` |
| `f32` | `float` |
| `f64` | `double` |
| `string` | `std::string` |
| `bytes` | `std::vector<uint8_t>` |
| `publicKey` | `solana_public_key` (use base58 string in variant) |

---

## Complete Tool Example

The following is the complete `main()` from `solana_client_rpc_tool/main.cpp`, demonstrating plugin initialization, RPC queries, and interaction with all three client types (raw, Anchor/variant, Anchor/typed):

```cpp
int main(int argc, char* argv[]) {
   try {
      appbase::scoped_app app;

      app->set_version_string(sysio::version::version_client());
      app->set_full_version_string(sysio::version::version_full());

      application::register_plugin<signature_provider_manager_plugin>();
      application::register_plugin<outpost_client_plugin>();
      application::register_plugin<outpost_solana_client_plugin>();

      if (!app->initialize<signature_provider_manager_plugin,
                           outpost_client_plugin,
                           outpost_solana_client_plugin>(argc, argv, initialize_logging)) {
         const auto& opts = app->get_options();
         if (opts.contains("help") || opts.contains("version") ||
             opts.contains("full-version") || opts.contains("print-default-config"))
            return 0;
         return 1;
      }

      auto& sol_plug = app->get_plugin<sysio::outpost_solana_client_plugin>();

      // Clients are constructed at plugin_initialize (the signature-provider
      // manager creates every provider at its own init, before this plugin
      // initializes), so they are ready to read immediately after init.

      // Get the first configured client
      auto clients = sol_plug.get_clients();
      FC_ASSERT(!clients.empty(), "No Solana clients configured");

      auto client_entry = clients[0];
      auto& client = client_entry->client;

      ilog("Connected to Solana RPC: {}", client_entry->url);
      ilog("Signer public key: {}", client->get_pubkey().to_base58());

      // ── Basic RPC Queries ──
      auto slot = client->get_slot();
      auto block_height = client->get_block_height();
      auto balance = client->get_balance(client->get_pubkey());
      auto version = client->get_version();

      // ── Load IDL files ──
      auto& idl_files = sol_plug.get_idl_files();
      std::vector<idl::program> all_idls;
      for (auto& [file_path, programs] : idl_files) {
         for (auto& prog : programs)
            all_idls.push_back(prog);
      }

      // ── Raw Counter Program (solana_program_data_client) ──
      const solana_public_key counter_program_id =
         solana_public_key::from_base58("Cdea2BCiWYBPTQJQq2oWjn5vCkfgENSHNG4GVnWqSvyw");
      auto raw_counter =
         client->get_data_program<solana_program_test_counter_data_client>(counter_program_id);

      uint64_t current_value = raw_counter->get_counter_value();
      auto sig = raw_counter->increment(1);

      // ── Anchor Counter Program (solana_program_client, fc::variant) ──
      const solana_public_key anchor_program_id =
         solana_public_key::from_base58("8qR5fPrG9YWSWc68NLArP8m4JhM4e1T3aJ4waV9RKYQb");
      auto anchor_counter =
         client->get_program<solana_program_test_counter_anchor_client>(
            anchor_program_id, all_idls);

      if (!anchor_counter->is_initialized())
         anchor_counter->initialize();

      auto anchor_sig = anchor_counter->increment(5);

      // ── Typed Anchor Counter (solana_program_client, account_counter_data) ──
      auto typed_counter =
         client->get_program<solana_program_test_counter_anchor_typed_client>(
            anchor_program_id, all_idls);

      uint64_t typed_value = typed_counter->get_counter_value();
      auto typed_sig = typed_counter->increment(3);

   } catch (const fc::exception& e) {
      elog("{}", e.to_detail_string());
      return 1;
   } catch (const std::exception& e) {
      elog("{}", e.what());
      return 1;
   }
   return 0;
}
```

---

## Supported Borsh Types

The IDL encoder/decoder supports all standard Anchor IDL types:

- **Primitives**: `bool`, `u8`-`u256`, `i8`-`i256`, `f32`, `f64`, `string`, `bytes`, `publicKey`
- **Option**: `{ "option": <type> }` -- encoded as 1-byte tag + value
- **Vec**: `{ "vec": <type> }` -- encoded as 4-byte LE length + elements
- **Array**: `{ "array": [<type>, <size>] }` -- fixed-size, no length prefix
- **Defined (struct/enum)**: `{ "defined": { "name": "<type>" } }` -- resolved from IDL `types` section
- **Struct**: fields encoded in order
- **Enum**: 1-byte variant index + variant fields
