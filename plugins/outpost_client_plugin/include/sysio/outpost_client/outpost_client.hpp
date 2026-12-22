#pragma once

#include <cstddef>
#include <cstdint>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fc/crypto/sha256.hpp>
#include <fc/exception/exception.hpp>
#include <fc/time.hpp>
#include <sysio/opp/opp.hpp>

namespace sysio {

/// Cross-chain hard cap for a serialized OPP envelope accepted from an outpost.
/// This mirrors the Solana program's `MAX_ENVELOPE_BYTES`, the Ethereum
/// `OPPCommon.MAX_ENVELOPE_BYTES`, and the depot's `sysio.msgch` packing cap —
/// the e2e-supported WIRE / Ethereum / Solana envelope boundary.
///
/// MIRROR DUTY — never let one side differ. Bound on Solana by the BPF heap the
/// receiving chain's finalize path uses, and on Ethereum by EIP-7825's
/// 16'777'216-gas per-transaction cap on the inbound delivery that carries an
/// envelope. Every derived guard in the clients (hex bounds, JSON-RPC response
/// ceilings, Solana chunk counts) follows from this single declaration.
inline constexpr size_t OPP_MAX_ENVELOPE_BYTES = 32'768;

/**
 * @brief What an outpost has queued for WIRE and not yet emitted, read at one block or slot.
 *
 * The relay reports it to the depot (`sysio.msgch::reportqueue`) as the chain's outbound traffic, once the outpost has
 * emitted the envelope of the depot's current epoch.
 */
struct outbound_backlog {
   /// The latest WIRE epoch the outpost emitted an outbound envelope for (Ethereum: finalized at its consensus tip,
   /// published or not); 0 before its first emit.
   uint32_t outbound_epoch    = 0;
   /// Messages (Ethereum) or attestations (Solana) queued for the next emit.
   uint32_t pending_count     = 0;
   /// When the backlog began, in milliseconds since the Unix epoch; 0 while nothing is queued, or when the outpost does
   /// not date it, which the depot counts as the report's time. Ethereum estimates it from the oldest pending
   /// message's block, at 12 seconds a slot; Solana reports 0.
   uint64_t oldest_pending_ms = 0;
};

/**
 * @brief Chain-agnostic facade for OPP delivery on a single external outpost.
 *
 * This is the SPI (Service Provider Interface) between `batch_operator_plugin`
 * and the chain-specific `outpost_ethereum_client_plugin` /
 * `outpost_solana_client_plugin`. The orchestrating `outpost_opp_job` holds an
 * `outpost_client_ptr` and calls only the virtuals below — it never interprets
 * an ETH address, Solana public key, PDA, or signature-provider format.
 *
 * Each concrete implementation owns its chain-specific machinery (opp contract
 * clients, program clients, signature providers) and is responsible for
 * enforcing the deadline passed to every RPC-bound call so that a hung remote
 * chain cannot starve the cron worker pool.
 */
class outpost_client {
public:
   virtual ~outpost_client() = default;

   /// Chain kind this outpost targets — used by the orchestrator only for
   /// diagnostics and for selecting the correct debug endpoint enum value.
   virtual sysio::opp::types::ChainKind chain_kind() const = 0;

   /// Slug-packed chain code of this chain's `sysio.chains` row, registered with `sysio.chains::regchain`.
   virtual uint64_t chain_code() const = 0;

   /// Numeric chain id on the target chain. Anvil = 31337, ETH mainnet = 1,
   /// Solana = 0 (Solana has no numeric chain id; clusters are identified by
   /// genesis hash).
   virtual uint32_t chain_id() const = 0;

   /**
    * @brief Raw chain-native address that authenticates this client's writes.
    *
    * Ethereum returns the 20-byte address derived from the configured
    * transaction signer. Solana returns the configured signer's 32-byte
    * public key. The returned address identifies the configured transaction
    * signer for chain-native client operations.
    *
    * @return Opaque chain-native address bytes; 20 bytes for Ethereum and 32
    *         bytes for Solana.
    */
   virtual std::vector<uint8_t> authenticated_caller_address() const = 0;

   /// Human-readable identifier safe to embed in log lines and metrics.
   /// Canonical format: `{chain_code}:{ChainKind_Name}:{chain_id}`
   /// `chain_code()` prints as the raw packed `slug_name` integer, so the row
   /// registered as `ETH` against a local chain renders
   /// `"23373212024832:CHAIN_KIND_EVM:31337"`.
   ///
   /// The default implementation derives the string from the other three
   /// getters — concretes only override when they want a chain-specific
   /// supplement (e.g. cluster name for Solana). Virtual, not pure.
   virtual std::string to_string() const {
      return std::format("{}:{}:{}",
                         chain_code(),
                         sysio::opp::types::ChainKind_Name(chain_kind()),
                         chain_id());
   }

   /**
    * @brief OPP OUTBOUND — submit a single envelope to the remote chain.
    *
    * Must enforce `deadline` internally; a hung chain RPC must not block the
    * caller beyond this duration. Solana may chunk one envelope across
    * multiple `epoch_in` transactions; Ethereum sends the whole envelope in
    * one `epochIn` and re-sends it while the outpost reports the epoch tipped
    * on this relay's digest and unfinished. The outpost's outbound emit runs in
    * whichever of those calls finishes dispatch with gas left for it, so after
    * a spill it is a continuation, not the consensus-reaching call.
    *
    * @param epoch_index     The current WIRE epoch this envelope belongs to.
    * @param envelope_bytes  Raw protobuf `opp::Envelope` bytes.
    * @param deadline        Upper bound on the total time spent talking to the
    *                        remote chain for this call.
    * @return Chain-native transaction id / signature suitable for logs, or
    *         EMPTY when the relay found nothing to send (the outpost had already
    *         settled it, it settled on another relay's envelope, or this relay's
    *         delivery is already recorded and awaits the rest of the group).
    *         Neither a signature nor an empty return marks the job complete: it
    *         calls again each cron tick until the depot records this operator's
    *         inbound delivery of the epoch, so a recorded delivery must send
    *         nothing.
    * @throws chain::outpost_delivery_incomplete_exception when the epoch is
    *         left open for THIS relay to finish on a later tick; the job does
    *         not mark it handled.
    * @throws fc::exception on RPC failure or deadline expiry.
    */
   virtual std::string deliver_outbound_envelope(uint32_t                 epoch_index,
                                                 const std::vector<char>& envelope_bytes,
                                                 fc::microseconds         deadline) = 0;

   /**
    * @brief OPP INBOUND — pull the envelope the remote chain has produced for
    *        this epoch and return its raw protobuf bytes.
    *
    * Filters by `epoch_index` internally. Solana exposes a single latest-outbound
    * storage slot, so a poll may still observe the preceding epoch until the
    * delivery that emits this one overwrites it; `sysio.msgch::deliver` takes
    * that stale envelope only as a late delivery of the preceding epoch's
    * accepted envelope from the group that served it, within the chain's late
    * window, and refuses it otherwise. A client may have work to do before the
    * envelope can be read — the Ethereum outpost publishes an envelope only when
    * a relay hands it the epoch's messages, which its client does from here —
    * and returns empty until it can. The group announced for the next advance
    * reads too, delivering nothing, so such work is done by whichever group it
    * falls to. The bytes need not come from a settled
    * block: on Ethereum the envelope is fixed once the outpost's record closing
    * it is settled, and any publication of it carries the same bytes, so the
    * client delivers a publication from the head once it matches that settled
    * record.
    *
    * @param epoch_index  Only envelopes whose `epoch_index` field matches this
    *                     value are returned; all others are silently dropped.
    * @param deadline     Upper bound on the total time spent talking to the
    *                     remote chain for this call.
    * @return Raw `opp::Envelope` bytes ready for `sysio.msgch::deliver`, or an
    *         empty vector while this epoch's envelope is not yet readable.
    * @throws fc::exception on RPC failure or deadline expiry.
    */
   virtual std::vector<char> read_inbound_envelope(uint32_t         epoch_index,
                                                   fc::microseconds deadline) = 0;

   /**
    * @brief The digest of the envelope this outpost emitted for `epoch_index`, from the outpost's own write-once
    *        record of its emits: keccak256 of the canonical encoded envelope, which is the protocol's epoch digest
    *        and what the next envelope carries as `previous_envelope_hash`. Read at the client's settled
    *        commitment, as `read_inbound_envelope` reads: Solana's `finalized`, Ethereum's configured read
    *        confirmation.
    *
    * @return The digest, or nullopt when the outpost holds no final record for that epoch: nothing emitted for it
    *         yet, or the record has left the outpost's retention window.
    * @throws fc::exception on RPC failure, deadline expiry, or an outpost interface that keeps no such record.
    */
   virtual std::optional<fc::sha256> read_emitted_envelope_digest(uint32_t         epoch_index,
                                                                  fc::microseconds deadline) = 0;

   /**
    * @brief The outpost's outbound backlog and the latest epoch it emitted for, from ONE read at one block or slot,
    *        so the count, its age and the epoch cannot disagree. Read at `confirmed` on Solana and at the client's
    *        read confirmation on Ethereum.
    *
    * @param deadline  Upper bound on the total time spent talking to the remote chain for this call.
    * @throws fc::exception on RPC failure, deadline expiry, or an outpost account or view that does not decode.
    */
   virtual outbound_backlog read_outbound_backlog(fc::microseconds deadline) = 0;

   /**
    * @brief OUTPOST CRANKS — drive the outpost's permissionless per-epoch
    *        instructions that nothing on the outpost schedules.
    *
    * Called by the outbound relay job after its delivery call, at most once
    * per chain minimum while this operator is elected on the chain, whether
    * or not the chain advances, so what the outpost accrues on an idle chain
    * is still queued. It rides the same operator key as the delivery, after
    * it. Best-effort: a failure is logged by the job and tried again a chain
    * minimum later, and it never travels back into the delivery result.
    *
    * The default cranks nothing. The Solana relay overrides it with the liqSOL
    * pool's `report_liq_yield` (PostLaunch only; a no-op on chain when nothing
    * new was claimed since the previous report); the Ethereum relay with the
    * syndication pool's `realizeYield`, on the pool the outpost registers as its
    * `DESYNDICATE_LIQ` handler (idle until one is, and quiet when the pool has
    * nothing to report).
    *
    * @param epoch_index  The chain's current WIRE epoch.
    * @param deadline     Upper bound on the total time spent talking to the
    *                     remote chain for this call.
    * @throws fc::exception on RPC failure, tx revert, or deadline expiry.
    */
   virtual void crank_outpost(uint32_t epoch_index, fc::microseconds deadline) {
      (void)epoch_index;
      (void)deadline;
   }

   /**
    * @brief OUTPOST FOLLOWING — keep up with what the outpost emits, as it emits it.
    *
    * Called on its own cadence (`batch-outpost-follow-ms`), whether or not this operator is elected, so the
    * operator elected for an epoch already holds what the outpost emitted toward it. Following is a cache: it
    * never decides what is delivered, and a client that follows nothing loses only latency.
    *
    * The default follows nothing. The Ethereum relay overrides it to collect the outpost's `OutboundMessage`
    * events from a block cursor, so no block is skipped however late a call comes, and the messages of the
    * pending outbound epochs are in hand when the epoch is published.
    *
    * @param deadline  Upper bound on the total time spent talking to the remote chain for this call.
    * @throws fc::exception on RPC failure or deadline expiry.
    */
   virtual void follow_outpost(fc::microseconds deadline) { (void)deadline; }

protected:
   /// Throw `fc::timeout_exception` if the wall-clock has crossed `deadline_abs`.
   /// Called by concretes before each blocking RPC to bound how long a hung
   /// remote chain can occupy a cron worker. Uses `to_string()` as the label
   /// so the thrown message identifies the outpost instance.
   void throw_if_past_deadline(fc::time_point   deadline_abs,
                               std::string_view op) const {
      if (fc::time_point::now() >= deadline_abs) {
         FC_THROW_EXCEPTION(fc::timeout_exception,
                            "{}: deadline exceeded during {}",
                            to_string(),
                            std::string(op));
      }
   }
};

using outpost_client_ptr = std::shared_ptr<outpost_client>;

} // namespace sysio
