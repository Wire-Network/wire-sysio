#pragma once

#include <sysio/sysio.hpp>
#include <sysio/crypto.hpp>
#include <sysio/kv_table.hpp>
#include <sysio/slug_name.hpp>
#include <sysio.opp.common/token_custody_wire.hpp>

namespace sysio {

/// Depot ledger for approved tokens held at a Solana or Ethereum outpost, denominated in native base units.
class [[sysio::contract("sysio.cust")]] cust : public contract {
public:
   using contract::contract;
   using admission = opp::attestations::TokenAdmission;
   using config_status = opp::attestations::TokenConfigStatus;
   using config_refusal = opp::attestations::TokenConfigRefusal;
   using desyndication_purpose = opp::attestations::DesyndicateTokenPurpose;
   using desyndication_status = opp::attestations::DesyndicateTokenStatus;
   using attestation_type = opp::types::AttestationType;
   using token_risk_tier = opp::attestations::TokenRiskTier;
   using chain_kind = opp::types::ChainKind;

   /// Default pair allocation measured in receipts, including reserved terminal event slots.
   static constexpr uint32_t default_receipt_limit = 4096;
   /// The default audit window is one week in depot seconds.
   static constexpr uint32_t default_audit_seconds = 7 * 24 * 60 * 60;

   /// Chain and asset identity used by every ledger.
   struct pair_key {
      uint64_t chain_code = 0;
      uint64_t token_code = 0;
      SYSLIB_SERIALIZE(pair_key, (chain_code)(token_code))
   };

   /// Limits and prices staged together, then activated by a matching outpost receipt.
   struct policy {
      admission mode = admission::TOKEN_ADMISSION_UNSPECIFIED;
      uint64_t min_deposit = 0;
      uint64_t max_deposit = 0;
      uint64_t position_cap = 0;
      uint64_t intake_burst = 0;
      uint64_t intake_refill = 0;
      uint64_t withdrawal_burst = 0;
      uint64_t withdrawal_refill = 0;
      uint64_t min_withdrawal = 0;
      uint32_t deposit_fee_bps = 0;
      uint32_t withdrawal_fee_bps = 0;
      uint64_t withdrawal_flat_fee = 0;
      uint64_t liqsol_per_token = 0;
      uint32_t challenge_window_sec = 0;
      uint32_t underwriting_timeout_sec = 0;
      uint64_t challenge_extra = 0;
      /// Admission screen of the mint. Never UNSPECIFIED; fixed by the pair's first applied revision.
      token_risk_tier risk_tier = token_risk_tier::TOKEN_RISK_TIER_UNSPECIFIED;
      /// Screen holders and recipients against the `screened` list. ISSUER_RISK only; fixed like the tier.
      bool screening = false;
      SYSLIB_SERIALIZE(policy, (mode)(min_deposit)(max_deposit)(position_cap)(intake_burst)(intake_refill)
                       (withdrawal_burst)(withdrawal_refill)(min_withdrawal)(deposit_fee_bps)
                       (withdrawal_fee_bps)(withdrawal_flat_fee)(liqsol_per_token)(challenge_window_sec)(underwriting_timeout_sec)
                       (challenge_extra)(risk_tier)(screening))
   };

   /// An immutable mint binding and the latest active and proposed settings.
   struct [[sysio::table("config")]] config_row {
      pair_key pair;
      /// Chain family of the outpost, pinned from `sysio.chains` by the first `setconfig`.
      cust::chain_kind chain_kind = cust::chain_kind::CHAIN_KIND_UNKNOWN;
      std::vector<char> mint; ///< SVM: the 32-byte mint. EVM: the 20-byte ERC-20 address.
      std::vector<char> vault; ///< Vault address pinned by the first applied outpost result.
      std::string outpost;
      uint32_t decimals = 0;
      /// Pair identity pinned from the pending policy by the first applied outpost result.
      token_risk_tier risk_tier = token_risk_tier::TOKEN_RISK_TIER_UNSPECIFIED;
      /// Pinned with the tier. Custody decisions read these copies, never `current` or `pending`.
      bool screening = false;
      uint64_t revision = 0;
      policy current;
      uint64_t pending_revision = 0;
      policy pending;
      checksum256 pending_digest;
      uint64_t clear_incident_sequence = 0;
      uint64_t minimum_deposit = 0;
      uint64_t minimum_withdrawal = 0;
      uint32_t receipt_limit = default_receipt_limit;
      uint32_t audit_seconds = default_audit_seconds;
      config_status last_status = config_status::TOKEN_CONFIG_STATUS_UNSPECIFIED;
      config_refusal last_refusal = config_refusal::TOKEN_CONFIG_REFUSAL_NONE;

      /// Reverse binding key for uniqueness on each chain.
      checksum256 by_mint() const;
      SYSLIB_SERIALIZE(config_row, (pair)(chain_kind)(mint)(vault)(outpost)(decimals)(risk_tier)(screening)(revision)
                       (current)(pending_revision)(pending)(pending_digest)(clear_incident_sequence)(minimum_deposit)(minimum_withdrawal)
                       (receipt_limit)(audit_seconds)(last_status)(last_refusal))
   };
   static constexpr name mint_index = "bymint"_n;
   using configs = kv::table<"config"_n, pair_key, config_row,
      kv::index<mint_index, const_mem_fun<config_row, checksum256, &config_row::by_mint>>>;

   /// Pair totals at the last applied source event.
   struct [[sysio::table("stat")]] stat_row {
      uint64_t issued = 0;
      uint128_t held = 0; ///< Includes positive gross amounts even on contradictory deposits.
      uint64_t unpaid_withdrawals = 0;
      uint64_t unpaid_refunds = 0;
      uint64_t withheld_cancellations = 0; ///< Net owed on terminal cancellations without a solvent snapshot.
      uint64_t forfeited_liqsol = 0; ///< Pair escrow total retained when individual audit details expire.
      uint64_t receipt_count = 0; ///< Detail rows, event digests, and reserved response slots.
      uint64_t event_sequence = 0;
      uint64_t desyndication_id = 0;
      uint64_t vault_balance = 0;
      uint64_t liability = 0;
      uint64_t solvency_sequence = 0; ///< Latest applied, observed snapshot satisfying A == L <= V.
      bool vault_balance_observed = false;
      bool incident = false;

      /// Issued, held and unpaid obligations count exactly once.
      uint128_t accounted() const { return held + issued + unpaid_withdrawals + unpaid_refunds + withheld_cancellations; }
      SYSLIB_SERIALIZE(stat_row, (issued)(held)(unpaid_withdrawals)(unpaid_refunds)
                       (withheld_cancellations)(forfeited_liqsol)(receipt_count)(event_sequence)(desyndication_id)
                       (vault_balance)(liability)(solvency_sequence)(vault_balance_observed)(incident))
   };
   using stats = kv::table<"stat"_n, pair_key, stat_row>;

   /// Pair and monotonically allocated deposit or desyndication identifier.
   struct receipt_key {
      uint64_t chain_code = 0;
      uint64_t token_code = 0;
      uint64_t id = 0;

      /// Check that an ordered table iterator still belongs to this pair.
      bool matches(pair_key pair) const { return chain_code == pair.chain_code && token_code == pair.token_code; }
      SYSLIB_SERIALIZE(receipt_key, (chain_code)(token_code)(id))
   };

   /// State of a deposit obligation.
   /// SCREENED holds a deposit whose depositor or recipient is listed on a screening pair. It keeps its held
   /// units, receipt slots and bond acknowledgement, and leaves only through governance `refund` once unlisted.
   /// REFUND_CANCELLED holds a deposit whose refund an issuer-risk pair cancelled; governance can re-queue it.
   enum class deposit_state : uint8_t {
      HELD, CREDITED, REFUND_DUE, REFUND_QUEUED, REFUNDED, QUARANTINED, SCREENED, REFUND_CANCELLED
   };

   /// Whether a deposit still holds the two receipt slots that intake reserved for its refund return row and
   /// result. A refund return row uses them; a governance re-queue reserves them again.
   enum class refund_reservation : uint8_t { RESERVED, USED };

   /// One accepted deposit and its pinned underwriting terms.
   struct [[sysio::table("deposits")]] deposit_row {
      receipt_key key;
      std::vector<char> depositor; ///< Original signer from a decodable deposit, or empty if unverified.
      uint64_t gross = 0;
      uint64_t max_fee = 0;
      uint64_t fee = 0;
      uint64_t revision = 0;
      uint64_t intake_burst = 0;
      uint64_t intake_refill = 0;
      uint64_t liqsol_per_token = 0;
      uint32_t challenge_window_sec = 0;
      uint32_t underwriting_timeout_sec = 0;
      uint64_t challenge_extra = 0;
      uint32_t epoch = 0;
      checksum256 envelope_digest;
      uint64_t request_id = 0;
      bool requested = false;
      bool bond_settled = false;
      bool invalid_underwriting = false; ///< Requires governance disposition after collecting the forfeit.
      uint64_t audit_until = 0; ///< Expiry of the audit window after closing this obligation.
      deposit_state state = deposit_state::HELD;
      cust::refund_reservation refund_reservation = cust::refund_reservation::RESERVED;
      SYSLIB_SERIALIZE(deposit_row, (key)(depositor)(gross)(max_fee)(fee)(revision)(intake_burst)(intake_refill)(liqsol_per_token)
                       (challenge_window_sec)(underwriting_timeout_sec)(challenge_extra)(epoch)(envelope_digest)(request_id)
                       (requested)(bond_settled)(invalid_underwriting)(audit_until)(state)(refund_reservation))
   };
   using deposits = kv::table<"deposits"_n, receipt_key, deposit_row>;

   /// Ordered set of deposits waiting for underwriting and release.
   struct [[sysio::table("work")]] work_row {
      receipt_key key;
      SYSLIB_SERIALIZE(work_row, (key))
   };
   using work = kv::table<"work"_n, receipt_key, work_row>;

   /// Refund intents progress independently of the underwriting queue.
   struct [[sysio::table("refundwork")]] refund_work_row {
      receipt_key key;
      SYSLIB_SERIALIZE(refund_work_row, (key))
   };
   using refund_work = kv::table<"refundwork"_n, receipt_key, refund_work_row>;

   /// An immutable desyndication and its dispatch and terminal provenance.
   struct [[sysio::table("returns")]] return_row {
      receipt_key key;
      desyndication_purpose purpose = desyndication_purpose::DESYNDICATE_TOKEN_PURPOSE_UNSPECIFIED;
      name holder;
      std::vector<char> recipient;
      uint64_t revision = 0;
      uint64_t deposit_sequence = 0;
      uint64_t gross = 0;
      uint64_t fee = 0;
      uint64_t net = 0;
      uint32_t created_epoch = 0;
      uint32_t sent_epoch = 0;
      checksum256 digest;
      bool cancellation_requested = false;
      desyndication_status status = desyndication_status::DESYNDICATE_TOKEN_STATUS_UNSPECIFIED;
      uint64_t result_sequence = 0;
      uint32_t result_epoch = 0;
      checksum256 result_digest;
      uint64_t contradiction_sequence = 0;
      checksum256 contradiction_digest; ///< First contradicting result's content digest.
      uint64_t audit_until = 0; ///< Expiry of the terminal desyndication audit window.
      bool credit_pending = false; ///< Cancellation restored an obligation that still needs recredit.
      SYSLIB_SERIALIZE(return_row, (key)(purpose)(holder)(recipient)(revision)(deposit_sequence)(gross)(fee)(net)
                       (created_epoch)(sent_epoch)(digest)(cancellation_requested)(status)
                       (result_sequence)(result_epoch)(result_digest)(contradiction_sequence)(contradiction_digest)(audit_until)(credit_pending))
   };
   using returns = kv::table<"returns"_n, receipt_key, return_row>;

   /// Spendable account balance, keyed by pair and WIRE holder.
   struct account_key {
      pair_key pair;
      name holder;
      SYSLIB_SERIALIZE(account_key, (pair)(holder))
   };

   /// Parked balance, keyed by pair and original signer.
   struct parked_key {
      pair_key pair;
      checksum256 depositor;
      SYSLIB_SERIALIZE(parked_key, (pair)(depositor))
   };

   /// Spendable token units of one WIRE holder.
   struct [[sysio::table("accounts")]] account_row {
      uint64_t amount = 0;
      SYSLIB_SERIALIZE(account_row, (amount))
   };
   /// Token units reserved for a signer awaiting a link.
   struct [[sysio::table("parked")]] parked_row {
      uint64_t amount = 0;
      SYSLIB_SERIALIZE(parked_row, (amount))
   };
   /// Backed fees belonging to a single pair.
   struct [[sysio::table("feepot")]] fee_row {
      uint64_t amount = 0;
      SYSLIB_SERIALIZE(fee_row, (amount))
   };
   using accounts = kv::table<"accounts"_n, account_key, account_row>;
   using parked = kv::table<"parked"_n, parked_key, parked_row>;
   using fees = kv::table<"feepot"_n, pair_key, fee_row>;

   /// Kept separately from token fees, with one LIQSOL receipt per ruled deposit.
   struct [[sysio::table("forfeits")]] forfeit_row {
      uint64_t request_id = 0;
      uint64_t amount = 0;
      SYSLIB_SERIALIZE(forfeit_row, (request_id)(amount))
   };
   using forfeits = kv::table<"forfeits"_n, receipt_key, forfeit_row>;

   /// A chain-tagged address on the screening list: a WIRE account, an SVM public key or an EVM address.
   struct screened_address {
      chain_kind kind = chain_kind::CHAIN_KIND_UNKNOWN; ///< CHAIN_KIND_WIRE, CHAIN_KIND_SVM or CHAIN_KIND_EVM.
      name account;                                     ///< WIRE: the account. Otherwise empty.
      std::vector<char> address;                        ///< SVM: the 32-byte public key. EVM: the 20-byte address. Otherwise empty.
      SYSLIB_SERIALIZE(screened_address, (kind)(account)(address))
   };

   /// Digest of a screened address's serialized form.
   struct screened_key {
      checksum256 address;
      SYSLIB_SERIALIZE(screened_key, (address))
   };

   /// One listed address. Screening pairs refuse every credit, transfer and payout that involves it, or that involves
   /// an address linked to it through `sysio.authex`: a wallet key and its WIRE account are screened as one party.
   /// An EVM key is looked up by the address it derives to. Each pair checks only its own chain's keys.
   struct [[sysio::table("screened")]] screened_row {
      screened_address address;
      SYSLIB_SERIALIZE(screened_row, (address))
   };
   using screened = kv::table<"screened"_n, screened_key, screened_row>;

   /// Direction of a pair's rate limiter.
   enum class bucket_direction : uint8_t { INTAKE, WITHDRAWAL };

   /// Refillable capacity and the depot second through which it was accounted.
   struct bucket {
      uint64_t level = 0;
      uint64_t last_refill = 0;
      SYSLIB_SERIALIZE(bucket, (level)(last_refill))
   };

   /// Separate intake and withdrawal budgets under the same pair.
   struct [[sysio::table("buckets")]] bucket_row {
      bucket intake;
      bucket withdrawal;
      SYSLIB_SERIALIZE(bucket_row, (intake)(withdrawal))
   };
   using buckets = kv::table<"buckets"_n, pair_key, bucket_row>;

   /// Each cause retains its first observation for the duration of the incident.
   enum class incident_cause : uint8_t {
      SEQUENCE_GAP, CONTRADICTION, LIABILITY_MISMATCH, SHORTFALL, VAULT_FROZEN_REPORTED,
      SHORTFALL_REPORTED, CONTRADICTION_REPORTED, INVALID_UNDERWRITING
   };

   /// Authenticated context and the two content identities when a sequence conflicts.
   struct incident_evidence {
      incident_cause cause;
      uint64_t expected_sequence;
      uint64_t seen_sequence;
      uint128_t accounted;
      uint64_t liability;
      uint64_t vault_balance;
      bool vault_balance_observed;
      uint32_t epoch;
      checksum256 envelope_digest;
      checksum256 content_digest;
      checksum256 first_content_digest;
      std::vector<char> vault;
      uint64_t desyndication_id = 0;
      bool desyndication_known = false;
      desyndication_status observed_desyndication_status = desyndication_status::DESYNDICATE_TOKEN_STATUS_UNSPECIFIED;
      uint32_t desyndication_sent_epoch = 0;
      SYSLIB_SERIALIZE(incident_evidence, (cause)(expected_sequence)(seen_sequence)(accounted)(liability)
                       (vault_balance)(vault_balance_observed)(epoch)(envelope_digest)(content_digest)
                       (first_content_digest)(vault)(desyndication_id)(desyndication_known)(observed_desyndication_status)(desyndication_sent_epoch))
   };

   /// A pair's open incident. Its evidence vector has at most one entry per cause.
   /// Replay advances only through bytes available in the authenticated inbox or redelivered by msgch.
   /// A lost event needs a governed repair outside this prototype.
   struct [[sysio::table("incidents")]] incident_row {
      uint64_t opened_at = 0;
      uint64_t retained_high = 0;
      uint32_t retained_digests = 0; ///< Outstanding digest-only rows beyond the payload window.
      uint64_t overflow_arrivals = 0; ///< Far-future deliveries discarded after the digest limit.
      uint64_t proof_required_after = 0;
      bool requires_solvency_proof = false;
      uint64_t outpost_incident_sequence = 0;
      uint64_t audit_group = 0; ///< First incident message in this episode.
      uint64_t audit_count = 0;
      uint64_t invalid_underwriting_count = 0;
      bool outpost_clear_applied = false;
      std::vector<incident_evidence> causes;
      SYSLIB_SERIALIZE(incident_row, (opened_at)(retained_high)(retained_digests)(overflow_arrivals)(proof_required_after)(requires_solvency_proof)(outpost_incident_sequence)
                       (audit_group)(audit_count)(invalid_underwriting_count)(outpost_clear_applied)(causes))
   };
   using incidents = kv::table<"incidents"_n, pair_key, incident_row>;

   /// Source chain of a custody hold.
   struct chain_hold_key {
      uint64_t chain_code;
      SYSLIB_SERIALIZE(chain_hold_key, (chain_code))
   };

   /// First undecodable attestation of an active source-chain custody hold.
   /// Only the envelope identity and type are known. Pair cursors stay at the last decoded event.
   struct [[sysio::table("chainholds")]] chain_hold_row {
      uint32_t epoch;
      checksum256 envelope_digest;
      attestation_type type;
      SYSLIB_SERIALIZE(chain_hold_row, (epoch)(envelope_digest)(type))
   };
   using chain_holds = kv::table<"chainholds"_n, chain_hold_key, chain_hold_row>;

   /// Closure and audit deadline shared by the episode's incident messages.
   struct [[sysio::table("closures")]] incident_audit_row {
      uint64_t audit_until;
      uint64_t remaining;
      SYSLIB_SERIALIZE(incident_audit_row, (audit_until)(remaining))
   };
   using incident_audits = kv::table<"closures"_n, receipt_key, incident_audit_row>;

   /// Lifecycle of the first-seen attestation at each source sequence.
   enum class event_state : uint8_t { RETAINED, APPLIED, CONTRADICTED };

   /// Durable first-seen identity. Only a bounded suffix retains payload bytes.
   struct [[sysio::table("inbox")]] inbox_row {
      receipt_key key;
      attestation_type type;
      checksum256 content_digest;
      uint32_t epoch;
      checksum256 envelope_digest;
      event_state status = event_state::RETAINED;
      std::vector<char> data;
      uint64_t audit_until = 0;
      uint64_t incident_group = 0;
      SYSLIB_SERIALIZE(inbox_row, (key)(type)(content_digest)(epoch)(envelope_digest)(status)(data)
                       (audit_until)(incident_group))
   };
   using inbox = kv::table<"inbox"_n, receipt_key, inbox_row>;

   /// Last deposit inspected by the underwriting pass; wrap at the end of the pair.
   struct [[sysio::table("workcursor")]] work_cursor_row {
      uint64_t sequence = 0;
      SYSLIB_SERIALIZE(work_cursor_row, (sequence))
   };
   using work_cursors = kv::table<"workcursor"_n, pair_key, work_cursor_row>;

   /// Last repeat or conflict observed for the pair.
   struct [[sysio::table("replaydiag")]] replay_diagnostic {
      uint64_t sequence;
      attestation_type type;
      uint32_t epoch;
      checksum256 envelope_digest;
      checksum256 event_digest;
      checksum256 first_event_digest;
      bool conflicting = false;
      SYSLIB_SERIALIZE(replay_diagnostic, (sequence)(type)(epoch)(envelope_digest)(event_digest)
                       (first_event_digest)(conflicting))
   };
   using replay_diagnostics = kv::table<"replaydiag"_n, pair_key, replay_diagnostic>;

   /// Queue the next revision. Only governance can whitelist a registry binding.
   [[sysio::action]] void setconfig(slug_name chain_code, slug_name token_code, policy settings,
                                    uint64_t clear_incident_sequence);
   /// Allocate bounded receipt capacity and set how long terminal evidence stays verifiable.
   [[sysio::action]] void setaudit(slug_name chain_code, slug_name token_code,
                                  uint32_t receipt_limit, uint32_t audit_seconds);
   /// Examine at most limit rows per table, starting at each inclusive cursor.
   [[sysio::action]] void prune(slug_name chain_code, slug_name token_code, uint64_t event_from,
                               uint64_t deposit_from, uint64_t desyndication_from, uint32_t limit);
   /// Restore a cancelled net once a later finalized snapshot has reconciled the pair.
   [[sysio::action]] void recredit(slug_name chain_code, slug_name token_code, uint64_t desyndication_id);
   /// Consume an authenticated custody event from the accepted envelope.
   [[sysio::action]] void onevent(uint64_t chain_code, attestation_type type, std::vector<char> data,
                                  uint32_t epoch, checksum256 digest);
   /// Stamp only the desyndication attestations actually packed into the outbound envelope.
   [[sysio::action]] void retsent(uint64_t chain_code, uint32_t epoch,
                                  std::vector<opp::token_custody::shipment> shipped);
   /// Reapply bounded retained events in source order.
   [[sysio::action]] void replay(slug_name chain_code, slug_name token_code, uint32_t limit);
   /// Clear the pair incident after canonical reconciliation. Governance only.
   [[sysio::action]] void clear(slug_name chain_code, slug_name token_code);
   /// Lift the source-chain custody hold after governance reviews the envelope evidence.
   /// Each pair's own sequence and incident reconciliation proceeds independently.
   [[sysio::action]] void clearchain(slug_name chain_code);
   /// Bond effects which custody verifies after the corresponding inline actions execute.
   enum class bond_effect : uint8_t { REQUESTED, CHALLENGED, ACKNOWLEDGED, FORFEIT_CLAIMED, REFUND_READY, WITHDRAWAL_CONFIRMED };

   /// Verify queued bond effects in the same transaction. Only custody may call this inline.
   [[sysio::action]] void confirmbond(receipt_key deposit_key, bond_effect effect);
   /// Issue underwriting, consume a ruling, release approved holds or queue refunds in bounded work.
   [[sysio::action]] void crank(slug_name chain_code, slug_name token_code, uint32_t limit);
   /// Challenge the fully bonded statement covering one unreleased deposit.
   [[sysio::action]] void challenge(name challenger, slug_name chain_code, slug_name token_code, uint64_t sequence);
   /// Claim a quarantined deposit's LIQSOL forfeit once bond payouts are available.
   [[sysio::action]] void claimforfeit(slug_name chain_code, slug_name token_code, uint64_t sequence);
   /// Move parked units to the account currently linked to the signer. An Ethereum key can have several links;
   /// only the account a release would have credited may sweep.
   [[sysio::action]] void sweep(name holder, slug_name chain_code, slug_name token_code);
   /// Transfer units within the pair, billing new account RAM to the signer.
   [[sysio::action]] void transfer(name from, name to, slug_name chain_code, slug_name token_code,
                                   uint64_t amount, std::string memo);

   /// Integer withdrawal quote used by both execution and callers.
   struct withdrawal_quote {
      uint64_t fee;
      uint64_t net;
      SYSLIB_SERIALIZE(withdrawal_quote, (fee)(net))
   };
   /// Quote the exact withdrawal fee and net payable.
   [[sysio::action]] withdrawal_quote quote(slug_name chain_code, slug_name token_code, uint64_t gross);
   /// Debit gross and queue a desyndication to the holder's linked wallet on the pair's chain.
   [[sysio::action]] void withdraw(name holder, slug_name chain_code, slug_name token_code,
                                   uint64_t gross, uint64_t max_fee);
   /// Queue a full refund intent for the original linked depositor or a governance-verified hold.
   [[sysio::action]] void refund(name holder, slug_name chain_code, slug_name token_code, uint64_t sequence);
   /// Ask the outpost to cancel an unresolved withdrawal, or an unresolved refund on an issuer-risk pair.
   /// Governance only.
   [[sysio::action]] void canceldesynd(slug_name chain_code, slug_name token_code, uint64_t desyndication_id);
   /// List addresses for screening pairs. Governance only; listing an already listed address is refused.
   [[sysio::action]] void screen(std::vector<screened_address> addresses);
   /// Remove listed addresses. Governance only; removing an unlisted address is refused.
   [[sysio::action]] void unscreen(std::vector<screened_address> addresses);

private:
   /// Process already authenticated bytes or preserve their evidence for later replay.
   std::optional<pair_key> apply_event(uint64_t chain, attestation_type type, const std::vector<char>& data,
                                       uint32_t epoch, const checksum256& digest, bool replaying);
   /// Apply retained successors in a bounded batch.
   void replay_events(pair_key pair, uint32_t limit);
};

} // namespace sysio
