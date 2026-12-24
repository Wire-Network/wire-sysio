#include <sysio.swap/swap_order.hpp>
#include <sysio.authex/sysio.authex.hpp>
#include <sysio.msgch/sysio.msgch.hpp>
#include <sysio.epoch/sysio.epoch.hpp>
#include <sysio/privileged.hpp>
#include <sysio/crypto.hpp>                 // public_key / ecc_public_key for node-owner key validation
#include <sysio.chains/sysio.chains.hpp>
#include <sysio.tokens/sysio.tokens.hpp>   // active-liq-token gate on the SYNDICATE_LIQ / LIQ_YIELD paths
#include <sysio.chalg/sysio.chalg.hpp>     // dispute trigger + open-dispute gate (disputes table)
#include <sysio.opreg/sysio.opreg.hpp>     // operator-status delivery gate (operators table)
#include <sysio.roa.hpp>                    // authoritative Tier-1 electorate preflight
#include <sysio/slug_name.hpp>
#include <sysio.opp.common/evm_address.hpp>
#include <sysio.opp.common/secp256k1_point.hpp>
#include <sysio.opp.common/safe_ops.hpp>   // to_depot_amount — WSA-028 fail-closed TokenAmount gate
#include <sysio.opp.common/name_ops.hpp>   // parse_wire_account_name — never-throw account-name parse
#include <sysio.opp.common/opp_canonical_codec.hpp> // canonical envelope encoding + keccak epoch digest
#include <sysio.system/emissions.hpp>      // emitcfg_t / t5state_t existence checks in bootstrap()
#include <sysio/opp/opp.pb.hpp>
#include <sysio/opp/attestations/attestations.pb.hpp>
#include <zpp_bits.h>
#include <magic_enum/magic_enum.hpp>
#include <algorithm>
#include <limits>
#include <optional>
#include <type_traits>

namespace sysio {

using opp::types::ChainKind;
using opp::types::WireKeyType;
using opp::types::MessageDirection;
using opp::types::MessageStatus;
using opp::types::EnvelopeStatus;
using opp::types::AttestationType;
using opp::types::AttestationStatus;
using opp::types::NodeOwnerTier;

namespace {

constexpr auto     SYSTEM_ACCOUNT  = "sysio"_n;
constexpr auto     EPOCH_ACCOUNT   = "sysio.epoch"_n;
constexpr auto     OPREG_ACCOUNT   = "sysio.opreg"_n;

constexpr auto     CHALG_ACCOUNT   = "sysio.chalg"_n;
constexpr auto     CHAINS_ACCOUNT  = "sysio.chains"_n;
constexpr auto     AUTHEX_ACCOUNT = "sysio.authex"_n;
constexpr auto     TOKENS_ACCOUNT  = "sysio.tokens"_n;

constexpr auto     ROA_ACCOUNT     = "sysio.roa"_n;

/// Action identifiers owned by sysio.epoch and sent by msgch.
namespace epoch_actions {
constexpr name ADVANCE      = "advance"_n;
constexpr name CLOSE_BOOKS  = "closebooks"_n;
constexpr name NOTE_TRAFFIC = "notetraffic"_n;
} // namespace epoch_actions

/// Action identifiers owned by sysio.chalg and sent by msgch.
namespace chalg_actions {
constexpr name SLASH_OPERATOR = "slashop"_n;
constexpr name OPEN_DISPUTE   = "opendispute"_n;
constexpr name ADD_CANDIDATES = "addcands"_n;
} // namespace chalg_actions

/// Durable reason text for the slash of a non-canonical delivery: the prefix, the outpost chain, the epoch
/// separator, then that chain's epoch index (see `non_canonical_delivery_reason`).
constexpr std::string_view NON_CANONICAL_DELIVERY_REASON_PREFIX = "non-canonical OPP envelope delivery, chain ";
constexpr std::string_view NON_CANONICAL_DELIVERY_REASON_EPOCH  = " epoch ";

/// The syndication contract and the intake actions an accepted envelope's syndication value is
/// routed to.
namespace synd {
/// The syndication contract: holds every inbound syndication and yield report until it is underwritten.
constexpr auto account         = "sysio.synd"_n;
/// One SYNDICATE_LIQ of the envelope, with the envelope's identity (outpost, epoch, digest).
constexpr auto action_onsynd   = "onsynd"_n;
/// One LIQ_YIELD of the envelope, with the same identity.
constexpr auto action_onyield  = "onyield"_n;
/// Sent once after the envelope's last attestation, only when one of them reached `sysio.synd`.
constexpr auto action_closeenv = "closeenv"_n;
/// Sent once per outbound envelope that carried a DESYNDICATE_LIQ, with the envelope's epoch and the
/// request ids it carried.
constexpr auto action_retsent = "retsent"_n;
} // namespace synd

// System-owned rows bill to the sysio RAM pool, not this contract account (privileged-contract
// model, as sysio.token uses): the account stays finite at code+abi size; growth draws from the pool.
constexpr name     ram_payer       = "sysio"_n;

/// WIRE chain numeric id used in `opp::Endpoints` — on the outbound wire envelope's
/// route endpoints and on the audit log. One end of every cross-chain envelope is
/// always WIRE.
constexpr uint32_t WIRE_CHAIN_ID  = 1;

/// The payload format emitted and accepted by this release; zero is not an implicit V1.
constexpr uint32_t SUPPORTED_PAYLOAD_VERSION = 1;
/// Admission failure distinct from protobuf decoding, header validation, and consensus failures.
constexpr auto UNSUPPORTED_PAYLOAD_VERSION = "unsupported OPP MessagePayload version";

/// Strict inbound routing and pinned-envelope recovery diagnostics.
namespace inbound_dispatch {
constexpr auto UNSUPPORTED = "unsupported depot inbound attestation reached dispatch";
constexpr auto PIN_MISMATCH = "inbound dispatch must retry the pinned envelope";
constexpr auto DELIVERY_MISMATCH = "delivery differs from pinned inbound envelope";
constexpr auto EPOCH_MISMATCH = "pending inbound envelope epoch mismatch";
constexpr auto STOPPED = "msgch: dispatch stopped chain={} epoch={} index={} decoded_type={}\n";
} // namespace inbound_dispatch

/// Message of the `check` `deliver` raises for a chain whose genesis advance has not run.
constexpr std::string_view DELIVER_BEFORE_GENESIS =
   "deliver: the chain's epoch has not started; envelopes are accepted from its epoch 1";

/// Message of the `check` `deliver` raises for a delivery to a decided epoch that differs from its winner.
constexpr std::string_view DELIVERY_DIFFERS_FROM_ACCEPTED =
   "deliver: the epoch has reached consensus and the envelope differs from the accepted one";

/// Message of the `check` `deliver` raises for a deliverer seated in neither the chain's current group nor
/// the group that served its previous epoch.
constexpr std::string_view DELIVERER_NOT_IN_GROUP =
   "deliver: caller is in neither the chain's current batch operator group nor its previous one";

/// Messages of the `check` `deliver` raises for a deliverer that cannot deliver to the chain now (`delivery_refusal`).
constexpr std::string_view DELIVERER_NOT_REGISTERED = "delivering operator has no sysio.opreg registration";
constexpr std::string_view DELIVERER_NOT_ACTIVE     = "delivering operator is not ACTIVE in sysio.opreg";
constexpr std::string_view DELIVERER_NOT_SERVING    =
   "delivering operator does not serve this chain or was evicted from it";

/// Message of the `check` `deliver` raises for a late delivery from outside the group that served the
/// previous epoch.
constexpr std::string_view LATE_DELIVERER_NOT_IN_PREVIOUS_GROUP =
   "deliver: a late delivery must come from the group that served the previous epoch";

/// Message of the `check` `deliver` raises for a late delivery once the chain's late-delivery window, from its
/// current epoch's start, has closed.
constexpr std::string_view LATE_DELIVERY_AFTER_WINDOW =
   "deliver: the late-delivery window for the previous epoch has closed";

/// Message of the `check` `deliver` raises for a late delivery that is not byte-identical to the previous
/// epoch's accepted envelope, or for a previous epoch with no accepted envelope.
constexpr std::string_view LATE_DELIVERY_DIFFERS_FROM_ACCEPTED =
   "deliver: late delivery differs from the previous epoch's accepted envelope";

/// Messages of the `check`s `reportqueue` raises.
constexpr std::string_view REPORT_NOT_ACTIVE_OUTPOST = "reportqueue: chain is not an active outpost";
constexpr std::string_view REPORT_BEFORE_GENESIS =
   "reportqueue: the chain's epoch has not started; backlogs are reported from its epoch 1";
/// Prefix of the epoch-mismatch message: the report's epoch, then the chain's current one.
constexpr std::string_view REPORT_EPOCH_MISMATCH = "reportqueue: report is not for the chain's current epoch: report=";
constexpr std::string_view REPORT_UNDECIDED_EPOCH =
   "reportqueue: the chain's current epoch has not reached consensus; its backlog is reported once it has";
constexpr std::string_view REPORT_WITHOUT_BACKLOG =
   "reportqueue: pending_count must be positive; an empty queue is not reported";
constexpr std::string_view REPORTER_NOT_ELIGIBLE =
   "reportqueue: reporter is not ACTIVE in sysio.opreg, or does not serve this chain or was evicted from it";
constexpr std::string_view REPORTER_NOT_IN_GROUP =
   "reportqueue: reporter is in neither the chain's group on duty nor its next group";

// `operator""_s` is declared at global scope by <sysio/slug_name.hpp>.

/// Codename of the Ethereum outpost — the sole source of node-owner NFT (ERC1155) deposits, which
/// occur on Ethereum mainnet only. This is the `ChainSpec.code` the launch and dev bootstrap configs
/// register for the EVM chain (`etc/config/dex/dex-config*.json`); it is stable across environments
/// (only `external_chain_id` differs: 1 on mainnet, 31337 on the anvil devnet). `dispatch_node_owner_reg`
/// binds inbound registrations to this exact outpost — see the WSA-005 note there.
constexpr sysio::slug_name NODE_OWNER_SRC_CHAIN = "ETHEREUM"_s;

/// Epochs of inbound `envelopes` rows kept: the current epoch, which consensus reads, and the previous
/// one, which takes late deliveries and whose rows `sysio.epoch` reads when it closes that epoch's
/// books (`closebooks`, or the advance after it). Every delivery of the current epoch prunes against it,
/// so the previous epoch's rows survive until the advance after it.
constexpr uint32_t INBOUND_ENVELOPE_RETENTION_EPOCHS = 2;

/// Maximum expired `envelopes` rows a single `deliver` erases. Each delivery adds one row, so a
/// budget above one outpaces inserts and clears an epoch with few deliveries after a full one.
constexpr uint32_t ENVELOPE_PRUNE_BUDGET = 4;

static_assert(INBOUND_ENVELOPE_RETENTION_EPOCHS >= 2,
              "the prune must keep the previous epoch, whose books close no later than the next advance");
static_assert(ENVELOPE_PRUNE_BUDGET > 1, "the prune must outpace the one row each delivery adds");

/// `envlog` rows an outpost logs per epoch: one accepted inbound envelope and one outbound emit. An
/// outpost keeps this many rows per epoch of `epoch_retention_envelope_log_count`.
constexpr uint32_t ENVELOPE_LOG_ROWS_PER_EPOCH = 2;

/// Maximum `envlog` rows of its own outpost a single write evicts.
constexpr uint32_t ENVELOPE_LOG_EVICTION_BUDGET = 2;

static_assert(ENVELOPE_LOG_EVICTION_BUDGET > 1,
              "the eviction must outpace the one row each write adds, so a lowered retention converges");

/// Stable audit marker for a UIC rejected before it can reach `rcrdcommit`.
constexpr const char* UIC_DISPATCH_REJECTED_LOG_PREFIX =
   "UIC_DISPATCH_REJECTED";

/// Diagnostic for a split with fewer competing versions than a Tier-1 vote can adjudicate.
constexpr const char* DISPUTE_TOO_FEW_CANDIDATES_LOG =
   "msgch::maybe_open_dispute: no dispute for (chain={}, epoch={}): "
   "{} distinct version(s), a vote needs >={}\n";

/// Diagnostic for a split in which a version can still reach a strict majority with the silent members.
constexpr const char* DISPUTE_A_VERSION_CAN_STILL_WIN_LOG =
   "msgch::maybe_open_dispute: no dispute for (chain={}, epoch={}): "
   "a version can still win (leading {} + silent {}, majority {} of {} seats)\n";

/// Diagnostic for a terminal split that cannot be voted on until Tier-1 registration exists.
constexpr const char* DISPUTE_NO_TIER_ONE_ELECTORATE_LOG =
   "msgch::maybe_open_dispute: no dispute for (chain={}, epoch={}): "
   "no registered tier-1 node owners\n";

/// Mint the next attestation id from the `attseq` singleton.
///
/// Replaces a `std::max<uint64_t>(1, atts.available_primary_key())` call
/// at every `attestations_t` insertion site. The `attseq` singleton survives
/// `buildenv` erasing shipped and inbound rows, so the monotonic counter
/// keeps advancing across phases even when the atts table is drained.
/// Reusing an erased row's id would give a later attestation the same
/// identity as an earlier audit record.
///
/// First call materialises the row at `next = 2` and returns `1`.
/// Subsequent calls return the current `next` and post-increment.
uint64_t mint_att_id(name self) {
   msgch::att_seq_t seq(self);
   msgch::att_seq_key pk{0};
   if (!seq.contains(pk)) {
      seq.emplace(ram_payer, pk, msgch::att_seq_entry{ .id = 0, .next = 2 });
      return 1;
   }
   auto row = seq.get(pk);
   uint64_t out = row.next;
   seq.modify(same_payer, pk, [&](auto& r) { r.next = out + 1; });
   return out;
}

/// The outpost's `outqueue` row, or an empty one before its first general-lane attestation.
msgch::outbound_queue_entry outbound_queue_of(const msgch::outqueue_t& queues, uint64_t chain_code) {
   return queues.try_get(msgch::outbound_queue_key{chain_code})
      .value_or(msgch::outbound_queue_entry{.chain_code = chain_code, .queued = 0});
}

/// Why batch operator `account` cannot deliver to outpost `chain_code` now, or nullopt when it can: it must be ACTIVE
/// in `sysio.opreg`, a missing registration failing closed, and a member of the chain that is not EVICTED
/// (`opreg::delivers_on_chain`), so a member that left the chain still delivers the seats it holds. `deliver` refuses
/// with the reason, and consensus counts only the deliveries of members it gives none.
std::optional<std::string_view> delivery_refusal(name account, uint64_t chain_code) {
   const std::optional<opreg::operator_entry> op =
      opreg::operators_t(OPREG_ACCOUNT).try_get(opreg::operator_key{account.value});
   if (!op) return DELIVERER_NOT_REGISTERED;
   if (op->status != opp::types::OperatorStatus::OPERATOR_STATUS_ACTIVE) return DELIVERER_NOT_ACTIVE;
   if (!opreg::delivers_on_chain(account, sysio::slug_name{chain_code})) return DELIVERER_NOT_SERVING;
   return std::nullopt;
}

/// Outpost `chain_code`'s group on duty as consensus counts it: `seats` sizes the strict majority and only the
/// deliveries of `eligible` members count toward it.
struct duty_group {
   /// Every seat of the group on duty, whatever its member's status: a slashed, evicted or inactive member keeps
   /// its seat, so it never lowers the number of deliveries a majority needs. Both outposts count the same seats.
   uint32_t          seats = 0;
   /// The members that can deliver now: those `delivery_refusal` gives no reason, exactly the ones `deliver` admits.
   std::vector<name> eligible;

   /// Whether `account` is one of the `eligible` members.
   bool is_eligible(name account) const {
      return std::find(eligible.begin(), eligible.end(), account) != eligible.end();
   }
};

/// `members`, a group of outpost `chain_code`'s schedule, as consensus counts it: a seat per member and the eligible
/// members, read in one pass so the majority and the members counted toward it cannot diverge.
///
/// The group is a snapshot taken at `schbatchgps` / `advance`; it may hold fewer than `operators_per_epoch` members
/// (`sysio.epoch::finishadv`), and the seats are the members it holds.
/// A member slashed, terminated, evicted or dropped below its collateral minimum mid-epoch keeps its seat but is no
/// longer eligible: `deliver` refuses it, and a delivery it made earlier no longer counts.
duty_group duty_group_from(const std::vector<name>& members, uint64_t chain_code) {
   duty_group group{.seats = static_cast<uint32_t>(members.size())};
   for (const name member : members) {
      if (!delivery_refusal(member, chain_code)) group.eligible.push_back(member);
   }
   return group;
}

/// Outpost `chain_code`'s group on duty as consensus counts it (`duty_group_from`). Empty when the epoch state is
/// unreadable or the group cursor is out of range: fail-closed, as `deliver` admits a current-epoch delivery only
/// from the same group of the same epoch state.
duty_group duty_group_of(uint64_t chain_code) {
   const std::optional<epoch::epoch_state> state = epoch::epoch_state_of(chain_code);
   if (!state || state->current_batch_op_group >= state->batch_op_groups.size()) return {};
   return duty_group_from(state->batch_op_groups[state->current_batch_op_group], chain_code);
}

/// The groups of `state`'s schedule that `account` reports the chain's backlog in: the group on duty and the group
/// announced to take duty next (`next_group`), each of which makes the chain due by its own strict majority. The
/// two groups may share members, and a shared member's report counts toward both. Empty when `account` sits in
/// neither.
std::vector<std::vector<name>> reporting_groups_of(const epoch::epoch_state& state, name account) {
   std::vector<std::vector<name>> groups;
   if (epoch::in_current_group(state, account)) groups.push_back(state.batch_op_groups[state.current_batch_op_group]);
   if (std::find(state.next_group.begin(), state.next_group.end(), account) != state.next_group.end()) {
      groups.push_back(state.next_group);
   }
   return groups;
}

/// Smallest delivery count that is a strict majority of a group of `seats` (`count * 2 > seats`). An even group
/// needs more than half: 3 of 4, never 2.
constexpr uint32_t strict_majority_size(uint32_t seats) {
   return seats / 2 + 1;
}

static_assert(strict_majority_size(1) == 1 && strict_majority_size(2) == 2 && strict_majority_size(3) == 2 &&
              strict_majority_size(4) == 3 && strict_majority_size(7) == 4,
              "a strict majority is more than half of the group's seats");

/// Insert a metadata row into `envelope_log` for outpost `chain_code`, then evict up to
/// `ENVELOPE_LOG_EVICTION_BUDGET` of that outpost's oldest rows while it holds more than
/// `ENVELOPE_LOG_ROWS_PER_EPOCH * epoch_retention_envelope_log_count`. Retention is per outpost, so a
/// busy outpost never evicts another's history. No config means no cap.
///
/// The outpost's rows are contiguous in `chain_seq` (inserted at the tail, evicted from the head, the
/// newest never evicted), so its row count is the newest sequence minus the oldest plus one.
void write_envelope_log(name self,
                        uint64_t                     chain_code,
                        const sysio::opp::Endpoints& endpoints,
                        uint32_t                     epoch_index,
                        const checksum256&           checksum) {
   msgch::envelope_log_t tbl(self);
   auto by_chain = tbl.get_index<"bychain"_n>();

   // The outpost's newest row: one step back from the first entry past its range.
   uint64_t chain_seq = 1;
   {
      auto newest = by_chain.upper_bound(opp::outpost_sequence_key(chain_code, std::numeric_limits<uint64_t>::max()));
      --newest;
      if (newest != by_chain.end() && newest->chain_code == chain_code) chain_seq = newest->chain_seq + 1;
   }

   const uint64_t new_id = std::max<uint64_t>(1, tbl.available_primary_key());
   tbl.emplace(ram_payer, msgch::id_key{new_id}, msgch::envelope_log_entry{
      .id          = new_id,
      .chain_code  = chain_code,
      .chain_seq   = chain_seq,
      .endpoints   = endpoints,
      .epoch_index = epoch_index,
      .checksum    = checksum,
      .emitted_at  = current_time_point(),
   });

   const std::optional<epoch::epoch_config> cfg =
      epoch::epochcfg_t(EPOCH_ACCOUNT).try_get(epoch::chain_key{chain_code});
   if (!cfg) return;
   const uint64_t cap = uint64_t{ENVELOPE_LOG_ROWS_PER_EPOCH} * cfg->epoch_retention_envelope_log_count;

   auto oldest = by_chain.lower_bound(opp::outpost_sequence_key(chain_code, 0));
   for (uint32_t evicted = 0; evicted < ENVELOPE_LOG_EVICTION_BUDGET && oldest != by_chain.end() &&
                              oldest->chain_code == chain_code && chain_seq - oldest->chain_seq + 1 > cap;
        ++evicted) {
      oldest = by_chain.erase(std::move(oldest));
   }
}

/// Erase up to `ENVELOPE_PRUNE_BUDGET` of outpost `chain_code`'s inbound `envelopes` rows that fell out
/// of the retention window, oldest epoch first. Walks the outpost's own `byoutepoch` range, so one
/// outpost's deliveries never prune another's rows, and stops at its first retained epoch, so a call
/// is O(budget).
///
/// Ids never restart: `deliver` calls this after inserting its row, the newest id, which is in the
/// current or previous epoch and so outside the pruned range.
void prune_expired_envelopes(name self, uint64_t chain_code, uint32_t current_epoch) {
   if (current_epoch < INBOUND_ENVELOPE_RETENTION_EPOCHS) return;
   const uint128_t newest_expired =
      opp::outpost_epoch_key(chain_code, current_epoch - INBOUND_ENVELOPE_RETENTION_EPOCHS);

   msgch::envelopes_t envs(self);
   auto by_outpost_epoch = envs.get_index<"byoutepoch"_n>();
   auto it = by_outpost_epoch.lower_bound(opp::outpost_epoch_key(chain_code, 0));
   for (uint32_t erased = 0; erased < ENVELOPE_PRUNE_BUDGET && it != by_outpost_epoch.end() &&
                             it->by_outpost_epoch() <= newest_expired; ++erased) {
      it = by_outpost_epoch.erase(std::move(it));
   }
}

/// Inbound source-chain binding check (WSA-005).
///
/// A consensus-reached envelope is delivered for exactly ONE proven source outpost:
/// `proven_chain_code`, which `deliver` validated as an active, non-depot row on
/// `sysio.chains` before the envelope reached consensus. Every value-bearing attestation the
/// envelope carries ALSO embeds its own chain identifier in the decoded payload
/// (`SyndicateLIQ.chain_code`, `LIQYield.chain_code`). That embedded identifier MUST
/// equal the proven source outpost: in the OPP model an attestation about chain X is always relayed
/// by outpost X, as exercised by the active intake paths in `sysio.dispatch_tests`.
///
/// A mismatch means an envelope proven from outpost A is asking the depot to apply a value-bearing
/// effect on a different chain B. Batch-operator consensus proves only that A's operators agree on
/// the envelope bytes; it does NOT prove the depositor acted on B. Applying the effect anyway would
/// let a compromised or malicious A-operator quorum mutate an unrelated chain B's
/// syndication ledger — the
/// cross-chain provenance forgery WSA-005 describes.
///
/// Per `feedback_opp_handlers_never_throw`, dispatch must never abort the envelope on a single bad
/// attestation: a `check()` here would revert the whole `deliver` / `evalcons` transaction and stall
/// consensus chain-wide. Instead we log the rejection (greppable under `--contracts-console`) and the
/// caller drops the single offending attestation, leaving every well-formed attestation in the same
/// envelope free to dispatch.
///
/// `path` labels the dispatch path in the diagnostic. Returns true iff the binding holds.
[[nodiscard]] bool source_chain_binding_ok(uint64_t proven_chain_code,
                                           uint64_t payload_chain_code,
                                           const char* path) {
   if (payload_chain_code == proven_chain_code) return true;
   sysio::print("msgch::", path, ": DROP attestation -- payload chain_code=", payload_chain_code,
                " does not match the proven source outpost chain_code=", proven_chain_code,
                " (WSA-005 cross-chain provenance mismatch)\n");
   return false;
}

/// The syndicating user's key family must be the proven outpost's own: an outpost of family F
/// verifies and emits F-family keys only, so a key of another family is a forgery whatever it
/// resolves to, before `sysio.synd` holds any of it. Print + false, never a throw, for the reason
/// `source_chain_binding_ok` gives.
[[nodiscard]] bool user_kind_matches_chain(uint64_t proven_chain_code, ChainKind user_kind, const char* path) {
   const auto kind = sysio::chains::outpost_kind_of(CHAINS_ACCOUNT, sysio::slug_name{proven_chain_code});
   if (kind && *kind == user_kind) return true;
   sysio::print("msgch::", path, ": DROP attestation -- user kind ", std::string(magic_enum::enum_name(user_kind)),
                " is not the proven source outpost's chain family\n");
   return false;
}

/// Reinterpret an exactly-32-byte protobuf `bytes` field as a checksum256. Returns std::nullopt
/// for any other length; chain and header verification treat a malformed hash as a mismatch,
/// never as a match or a wildcard.
std::optional<checksum256> to_checksum256_exact(const std::vector<char>& bytes) {
   if (bytes.size() != 32)
      return std::nullopt;
   std::array<uint8_t, 32> raw{};
   for (size_t i = 0; i < 32; ++i)
      raw[i] = static_cast<uint8_t>(bytes[i]);
   return checksum256{raw};
}

/// Validate every message's semantic header (opp.proto MessageHeader) against the spec
/// derivation shared by all three emitters AND against the per-outpost inbound message chain.
///
/// Per-message self-consistency: each attestation's `data_size` must equal its `data` length,
/// `payload_size` / `payload_checksum` must recompute over the payload's canonical bytes,
/// `header_checksum` must recompute over the field-complete header with `message_id` and
/// `header_checksum` blanked, and `message_id` must be that checksum with its first 8 bytes
/// replaced by `previous_message_id`'s sequence number + 1.
///
/// Chain continuity: `inbound_message_tip` is the `message_id` of the last accepted message from
/// this outpost (empty at stream genesis). The first message must continue it -- its
/// `previous_message_id` must equal the tip -- and each subsequent message in the envelope must
/// chain to the one before it (`previous_message_id` == the prior message's `message_id`). This
/// is what stops replay: the envelope-level chain orders envelopes but does not bind the messages
/// inside them, so without this a correctly envelope-chained successor could carry an earlier
/// valid `Message` verbatim (self-consistent header and all) and re-dispatch its attestations --
/// e.g. crediting one escrow deposit twice. As with the envelope chain, the FIRST message ever
/// accepted for an outpost (empty tip) bootstraps regardless of its `previous_message_id`; from
/// then on the stream is strictly chained.
///
/// On success `new_message_tip` is set to the last message's `message_id` (or left equal to
/// `inbound_message_tip` for a zero-message envelope -- the EVM outpost emits empty-message epoch
/// acks, which are valid and leave the tip unmoved). Returns false on the first violation; the
/// caller drops the envelope without dispatching and without throwing, per the never-throw
/// handler convention.
[[nodiscard]] bool semantic_headers_ok(const opp::Envelope& envelope,
                                       const checksum256& inbound_message_tip,
                                       checksum256& new_message_tip, uint64_t chain_code,
                                       uint32_t epoch_index) {
   const auto drop = [&](size_t msg_index, const char* what) {
      sysio::print_fmt("DROP envelope semantic header: chain_code={} epoch={} message={} {}\n",
                     chain_code, epoch_index,
                     msg_index, what);
      return false;
   };

   checksum256 running_tip     = inbound_message_tip;
   bool        have_predecessor = inbound_message_tip != checksum256{};

   for (size_t i = 0; i < envelope.messages.size(); ++i) {
      const auto& msg    = envelope.messages[i];
      const auto& header = msg.header;

      for (const auto& entry : msg.payload.attestations) {
         if (static_cast<uint32_t>(entry.data_size) != entry.data.size()) {
            return drop(i, "attestation data_size does not match data length");
         }
      }

      const std::vector<char> payload_bytes = opp::canonical::encode(msg.payload);
      if (static_cast<uint32_t>(header.payload_size) != payload_bytes.size()) {
         return drop(i, "payload_size does not match the canonical payload bytes");
      }
      const checksum256 payload_checksum = keccak(payload_bytes.data(), payload_bytes.size());
      const auto claimed_payload_checksum = to_checksum256_exact(header.payload_checksum);
      if (!claimed_payload_checksum.has_value() || *claimed_payload_checksum != payload_checksum) {
         return drop(i, "payload_checksum does not recompute");
      }

      const checksum256 header_checksum = opp::canonical::header_digest(header);
      const auto claimed_header_checksum = to_checksum256_exact(header.header_checksum);
      if (!claimed_header_checksum.has_value() || *claimed_header_checksum != header_checksum) {
         return drop(i, "header_checksum does not recompute");
      }

      // `previous_message_id` has exactly two canonical forms -- empty at stream genesis or a
      // full 32-byte id; `message_sequence` yields nullopt for anything else, so a truncated or
      // padded value can never alias genesis or a valid sequence source, even when the checksum
      // and id were re-derived over it by a colluding emitter.
      const auto prev_sequence = opp::canonical::message_sequence(header.previous_message_id);
      if (!prev_sequence.has_value()) {
         return drop(i, "previous_message_id is neither empty nor 32 bytes");
      }
      const checksum256 expected_id =
         opp::canonical::derive_message_id(header_checksum, *prev_sequence + 1);
      const auto claimed_id = to_checksum256_exact(header.message_id);
      if (!claimed_id.has_value() || *claimed_id != expected_id) {
         return drop(i, "message_id does not derive from header_checksum and the sequence number");
      }

      // Chain continuity: bind this message to the real predecessor (the stored inbound tip for
      // the first message, the prior message's id for the rest). The self-consistency check above
      // only proves `message_id` embeds `seq(previous_message_id) + 1`; without this a replayed
      // message would carry a self-consistent header whose `previous_message_id` points at some
      // OLD tip rather than the current one. Skipped only for the very first message ever accepted
      // for the outpost (empty tip), matching the envelope-chain bootstrap.
      if (have_predecessor) {
         const auto claimed_prev = to_checksum256_exact(header.previous_message_id);
         if (!claimed_prev.has_value() || *claimed_prev != running_tip) {
            return drop(i, "previous_message_id does not continue the accepted message stream");
         }
      }
      running_tip      = *claimed_id;
      have_predecessor = true;
   }

   new_message_tip = running_tip;
   return true;
}

/// True iff `(chain_code, token_code)` is an active TOKEN_KIND_LIQ registry row bound to an
/// active chaintokens row: the only tokens the shadow ledger mints against.
bool is_active_liq_token(sysio::slug_name chain_code, sysio::slug_name token_code) {
   sysio::tokens::tokens_t tokens(TOKENS_ACCOUNT);
   const auto token = tokens.try_get(sysio::tokens::token_key{ token_code });
   if (!token || !token->active || token->kind != opp::types::TOKEN_KIND_LIQ) return false;
   sysio::tokens::chaintokens_t bindings(TOKENS_ACCOUNT);
   const auto binding = bindings.try_get(sysio::tokens::chain_token_key{ chain_code, token_code });
   return binding && binding->active;
}

/// SYNDICATE_LIQ: a user syndicated liq on the outpost. After the source-chain binding, the
/// user-key family, the amount range and the active-liq-token checks, the syndication goes to
/// `sysio.synd::onsynd` with the envelope's identity -- `epoch_index` and its canonical
/// `envelope_digest` -- which holds it, linked user or not, until its envelope is underwritten.
/// sysio.synd re-checks the token, the amount and the sequence and drops (never aborts) what it
/// cannot hold. The outpost's live custody total, `total_syndicated`, is forwarded verbatim for
/// sysio.synd to compare. Never-throw: every refusal here is a print + return. Returns true iff
/// `onsynd` was sent.
bool dispatch_syndicate_liq(name self, const std::vector<char>& data, uint64_t chain_code, uint32_t epoch_index,
                            const checksum256& envelope_digest) {
   opp::attestations::SyndicateLIQ syndication;
   {
      auto in = zpp::bits::in{std::span{data.data(), data.size()}, zpp::bits::no_size{}};
      if (in(syndication) != zpp::bits::errc{}) return false;
   }
   if (!source_chain_binding_ok(chain_code, syndication.chain_code, "dispatch_syndicate_liq")) return false;
   if (!user_kind_matches_chain(chain_code, syndication.user.kind, "dispatch_syndicate_liq")) return false;
   const std::optional<uint64_t> amount =
      sysio::opp::safe::to_depot_amount(static_cast<int64_t>(syndication.amount.amount));
   if (!amount) return false;
   const sysio::slug_name chain_code_slug{chain_code};
   const sysio::slug_name token_code{syndication.amount.token_code};
   if (!is_active_liq_token(chain_code_slug, token_code)) {
      sysio::print("msgch::dispatch_syndicate_liq: DROP attestation -- token is not an active liq token\n");
      return false;
   }
   action(permission_level{self, "active"_n}, synd::account, synd::action_onsynd,
          std::make_tuple(chain_code_slug, epoch_index, envelope_digest, syndication.sequence, syndication.user.kind,
                          syndication.user.address, token_code, *amount, syndication.total_syndicated)).send();
   return true;
}

/// The request id of the DESYNDICATE_LIQ attestation `data`, or `std::nullopt` when the bytes do not decode
/// or carry no id (0, which the outpost reads as "no id"). `sysio.synd` queues every DESYNDICATE_LIQ with a
/// nonzero id. Anything else is skipped rather than aborting, because `buildenv` runs inside
/// `sysio.epoch::advance`.
std::optional<uint64_t> desyndication_request_id(const std::vector<char>& data) {
   opp::attestations::DesyndicateLIQ desyndication;
   auto in = zpp::bits::in{std::span{data.data(), data.size()}, zpp::bits::no_size{}};
   if (in(desyndication) != zpp::bits::errc{} || desyndication.request_id == 0) return std::nullopt;
   return desyndication.request_id;
}

/// LIQ_YIELD: the outpost claimed yield for its syndicated pool since its last report. After the
/// same checks as a syndication it goes to `sysio.synd::onyield` with the envelope's identity,
/// which holds the amount as a number until the envelope is underwritten; nothing is minted on this
/// path. The outpost's live custody total, `total_syndicated`, is forwarded verbatim. Never-throw.
/// Returns true iff `onyield` was sent.
bool dispatch_liq_yield(name self, const std::vector<char>& data, uint64_t chain_code, uint32_t epoch_index,
                        const checksum256& envelope_digest) {
   opp::attestations::LIQYield report;
   {
      auto in = zpp::bits::in{std::span{data.data(), data.size()}, zpp::bits::no_size{}};
      if (in(report) != zpp::bits::errc{}) return false;
   }
   if (!source_chain_binding_ok(chain_code, report.chain_code, "dispatch_liq_yield")) return false;
   const std::optional<uint64_t> amount =
      sysio::opp::safe::to_depot_amount(static_cast<int64_t>(report.amount.amount));
   if (!amount) return false;
   const sysio::slug_name chain_code_slug{chain_code};
   const sysio::slug_name token_code{report.amount.token_code};
   if (!is_active_liq_token(chain_code_slug, token_code)) {
      sysio::print("msgch::dispatch_liq_yield: DROP attestation -- token is not an active liq token\n");
      return false;
   }
   action(permission_level{self, "active"_n}, synd::account, synd::action_onyield,
          std::make_tuple(chain_code_slug, epoch_index, envelope_digest, report.sequence, report.epoch,
                          token_code, *amount, report.total_syndicated)).send();
   return true;
}

/// Validate and parse `s` (from `WireAccount.name`) into a sysio::name. The name string
/// constructor aborts on an out-of-charset character, so we pre-validate here to keep the depot
/// dispatch non-throwing. Returns nullopt for an empty, over-long (>12), or out-of-charset name.
/// The tier-specific length rule (tier-1 = 2-6, tier 2/3 = 1-12) is enforced later by nodeownreg;
/// here we only guarantee the name is constructible and within the node-owner budget.
std::optional<name> parse_owner_name(const std::string& s) {
   // Node-owner names are capped tighter (<=12) than the full 13-char account domain; charset,
   // final-symbol, and constructibility are delegated to the shared parser so the rules live in
   // one place.
   if (s.size() > 12) return std::nullopt;
   return sysio::opp::safe::parse_wire_account_name(s);
}

/// Build a sysio::public_key from a WireKeyType + the raw key bytes carried in
/// `ChainAddress.address` (NodeOwnerRegistration.address) -- the bytes have NO variant-index prefix;
/// `key_type` is the discriminant. Returns nullopt on a length mismatch or an unsupported key type
/// so the caller can soft-drop. K1/R1/EM are the 33-byte secp256k1 point (variant 0/1/3), ED is the
/// 32-byte ed25519 point (variant 4). WA (variable-length WebAuthn -- can't be length-validated
/// without risking a datastream abort) and BLS (a finalizer/consensus key, never an account
/// owner/active authority) are not valid node-owner account keys and are rejected.
std::optional<sysio::public_key> public_key_from_wire_key(WireKeyType kt, const std::vector<char>& b) {
   // Validate + copy the 33-byte compressed secp256k1 point shared by K1/R1/EM.
   auto as_ecc = [&]() -> std::optional<sysio::ecc_public_key> {
      if (b.size() != 33) return std::nullopt;
      sysio::ecc_public_key arr;
      std::copy(b.begin(), b.end(), arr.begin());
      return arr;
   };
   sysio::public_key pk;
   switch (kt) {
      case WireKeyType::WIRE_KEY_TYPE_K1: { auto a = as_ecc(); if (!a) return std::nullopt; pk.emplace<0>(*a); return pk; }
      case WireKeyType::WIRE_KEY_TYPE_R1: { auto a = as_ecc(); if (!a) return std::nullopt; pk.emplace<1>(*a); return pk; }
      case WireKeyType::WIRE_KEY_TYPE_EM: { auto a = as_ecc(); if (!a) return std::nullopt; pk.emplace<3>(*a); return pk; }
      case WireKeyType::WIRE_KEY_TYPE_ED: {
         if (b.size() != 32) return std::nullopt;
         sysio::ed_public_key arr;
         std::copy(b.begin(), b.end(), reinterpret_cast<char*>(arr.data()));
         pk.emplace<4>(arr);
         return pk;
      }
      default:  // WIRE_KEY_TYPE_UNKNOWN / WA / BLS
         return std::nullopt;
   }
}

struct em_identity {
   sysio::public_key key;
   std::vector<char> address;
};

/// Validate the BAR-provided uncompressed secp256k1 key, compress it for authex storage, and derive
/// its canonical EVM address from the same bytes. `reg.actor.address` is metadata only and is never
/// trusted as identity input. Bytes that are not a curve point are refused: no private key exists
/// for them, so the link they would create could never sign, yet `advance` would still publish it
/// in the OPERATORS roster.
std::optional<em_identity> em_identity_from_uncompressed_key(const std::vector<char>& b) {
   if (!opp::secp256k1::is_uncompressed_key(b.data(), b.size())) return std::nullopt;
   const auto address = opp::evm_address_from_uncompressed_key(b.data(), b.size());
   if (!address) return std::nullopt;

   sysio::ecc_public_key compressed{};
   // The compressed prefix encodes Y's parity; Y is bytes [33,65), parity is its LSB.
   compressed[0] = (static_cast<uint8_t>(b[64]) & 1) == 0 ? opp::secp256k1::compressed_even_y_prefix
                                                          : opp::secp256k1::compressed_odd_y_prefix;
   std::copy(b.begin() + 1, b.begin() + 33, compressed.begin() + 1);  // X coordinate

   sysio::public_key pk;
   pk.emplace<3>(compressed);  // variant index 3 = EM
   return em_identity{
      .key = pk,
      .address = *address,
   };
}

void send_note_traffic(name self, uint64_t chain_code, time_point since);

/// Decode a registration and send it to sysio.roa::nodeownreg or sysio.roa::regnodev2.
/// ROA rejects existing accounts before creating the chosen name, allocating the tier and
/// recording the depositor's ETH link atomically. Privileged msgch declares {sysio.roa, active}.
///
/// Undecodable registrations and tracked claims without a usable commitment ID are dropped.
/// Other malformed tracked claims send sysio.roa::rejectnode so Ethereum can settle that
/// commitment. ROA records the result of a well-formed tracked claim, including any rejection.
///
/// WSA-005 source binding: this path is value-bearing (it creates a Wire account, registers a node
/// owner, and records an ETH authex link, with the consensus-reached attestation as the sole proof).
/// `NodeOwnerRegistration` carries no chain code of its own -- the claim is an ERC1155 NFT deposit
/// identified only by `ChainAddress` (VM-family) fields -- so, unlike the other value-bearing payloads,
/// it cannot self-describe its source. But node-owner NFT deposits originate on exactly one outpost:
/// the Ethereum mainnet chain (`NODE_OWNER_SRC_CHAIN`). So bind to that outpost directly -- accept only
/// when the proven source `chain_code` IS the Ethereum outpost, and drop a registration relayed by any
/// other outpost. That covers both a non-EVM (SVM/WIRE) quorum AND a second, unrelated EVM outpost
/// (Polygon/Base/Arbitrum/...): a `CHAIN_KIND_EVM` family check would let those through, but they are
/// not the chain the NFT was deposited on. This is the exact-outpost binding the other paths get from
/// `source_chain_binding_ok`; the constant stands in for the chain code the claim does not carry.
/// (If multiple Ethereum-family outposts must each source node-owner registrations, the source has to
/// become a chain-code field on the proto -- a coordinated outpost change, tracked as a follow-up.)
void dispatch_node_owner_reg(name self, const std::vector<char>& data, uint64_t chain_code, bool tracked = false) {
   if (!source_chain_binding_ok(chain_code, NODE_OWNER_SRC_CHAIN.value, "dispatch_node_owner_reg"))
      return;

   opp::attestations::NodeOwnerRegistration reg;
   {
      auto in = zpp::bits::in{std::span{data.data(), data.size()}, zpp::bits::no_size{}};
      if (in(reg) != zpp::bits::errc{}) return;  // malformed proto; drop
   }

   const auto commit = to_checksum256_exact(reg.commit_id);
   if (tracked) {
      if (!commit || *commit == checksum256{}) return;
      // The inbound envelope consumed the current epoch's traffic. An outcome
      // is outbound work for the next epoch, including when Ethereum is idle.
      send_note_traffic(self, chain_code, current_time_point());
   }
   const uint32_t tier_raw = reg.tier;
   const auto tier = tier_raw >= 1 && tier_raw <= 3 ? static_cast<uint8_t>(tier_raw) : uint8_t{0};
   const auto owner = parse_owner_name(reg.account.name);
   const auto wire_pk = public_key_from_wire_key(reg.wire_pub_key.key_type, reg.wire_pub_key.key);
   const auto eth_identity = em_identity_from_uncompressed_key(reg.actor_pub_key);
   const bool invalid_source = tracked && (!eth_identity || reg.actor.kind != ChainKind::CHAIN_KIND_EVM
      || reg.actor.address != eth_identity->address || reg.token_contract.kind != ChainKind::CHAIN_KIND_EVM
      || reg.token_contract.address.size() != opp::evm_address_size || reg.token_id != tier_raw
      || reg.token_amount != 1);
   const auto authority = permission_level{ROA_ACCOUNT, "active"_n};
   if (!tier || !owner || !wire_pk || !eth_identity || invalid_source) {
      if (tracked) action(authority, ROA_ACCOUNT, "rejectnode"_n,
                           std::make_tuple(*commit, owner.value_or(name{}), tier)).send();
      return;
   }

   if (tracked) {
      action(authority, ROA_ACCOUNT, "regnodev2"_n,
             std::make_tuple(*commit, *owner, tier, eth_identity->key, *wire_pk, eth_identity->address)).send();
   } else {
      action(authority, ROA_ACCOUNT, "nodeownreg"_n,
             std::make_tuple(*owner, tier, eth_identity->key, *wire_pk, eth_identity->address)).send();
   }
}

/// Only deliver a well-formed, consensus-accepted source message to an existing order.
template <typename Message>
void dispatch_swap_order(name self, const std::vector<char>& data, uint64_t chain_code, ChainKind source_kind) {
   using namespace opp::swap_order;
   const auto drop = [](std::string_view reason) {
      print("msgch::dispatch_swap_order: DROP attestation -- ", reason, "\n");
   };
   Message message;
   auto in = zpp::bits::in{std::span{data.data(), data.size()}, zpp::bits::no_size{}};
   if (in(message) != zpp::bits::errc{} || message.order_id == 0 || message.terms_id.size() != 32)
      return drop("invalid swap payload");
   if (message.approver.kind != source_kind) return drop("wrong source key family");

   const auto holder = authex::funding_account_by_key(AUTHEX_ACCOUNT, source_kind, message.approver.address);
   if (holder == name{}) return drop("unlinked source key");
   const uint64_t id = message.order_id;
   const auto order = orders(swap_account, holder.value).try_get(order_key{id});
   if (!order || order->destination.terms_id != message.terms_id)
      return drop("no matching order");

   const permission_level authority{self, "active"_n};
   if constexpr (std::is_same_v<Message, opp::attestations::SwapOrderApproval>) {
      const auto amount = opp::safe::to_depot_amount(static_cast<int64_t>(message.credit.amount));
      if (!amount) return drop("invalid source credit");
      action(authority, swap_account, source_approval_action,
             std::make_tuple(holder, id, chain_code, message.terms_id, *amount,
                uint64_t{message.credit.token_code}, message.approver.address)).send();
   } else {
      action(authority, swap_account, source_update_action,
             std::make_tuple(holder, id, chain_code, message.terms_id, message.approver.address,
                uint64_t{message.revision}, uint64_t{message.min_return_delta},
                uint64_t{message.min_native_delta}, message.cancelled)).send();
   }
}

/// Whether this implementation has a depot inbound handler. Name every schema member so a
/// schema addition requires a routing decision at compile time. Raw future values remain unsupported.
#pragma clang diagnostic push
#pragma clang diagnostic error "-Wswitch"
bool supports_inbound_attestation(AttestationType type) {
   switch (type) {
      case AttestationType::ATTESTATION_TYPE_SYNDICATE_LIQ:
      case AttestationType::ATTESTATION_TYPE_LIQ_YIELD:
      case AttestationType::ATTESTATION_TYPE_NODE_OWNER_REG:
      case AttestationType::ATTESTATION_TYPE_NODE_OWNER_REG_V2:
      case AttestationType::ATTESTATION_TYPE_SWAP_ORDER_APPROVAL:
      case AttestationType::ATTESTATION_TYPE_SWAP_ORDER_UPDATE:
         return true;
      case AttestationType::ATTESTATION_TYPE_UNSPECIFIED:
      case AttestationType::ATTESTATION_TYPE_OPERATOR_ACTION:
      case AttestationType::ATTESTATION_TYPE_DESYNDICATE_LIQ:
      case AttestationType::ATTESTATION_TYPE_OPERATORS:
      case AttestationType::ATTESTATION_TYPE_BATCH_OPERATOR_GROUPS:
      case AttestationType::ATTESTATION_TYPE_NODE_OWNER_RESULT:
      case AttestationType::ATTESTATION_TYPE_AUTO_CONVERT_LIQ:
         return false;
   }
   return false;
}

/// Dispatch one preflighted inbound attestation using its handler's payload-specific rules.
/// Swap handlers bind the approver's key family to the proven source chain's registry kind.
/// Returns true iff onsynd/onyield was sent, obliging the caller to close the syndication envelope.
[[nodiscard]] bool dispatch_attestation(name self,
                                        AttestationType type,
                                        const std::vector<char>& data,
                                        uint64_t chain_code,
                                        uint32_t epoch_index,
                                        const checksum256& envelope_digest,
                                        ChainKind source_kind) {
   switch (type) {
      case AttestationType::ATTESTATION_TYPE_SYNDICATE_LIQ:
         return dispatch_syndicate_liq(self, data, chain_code, epoch_index, envelope_digest);
      case AttestationType::ATTESTATION_TYPE_LIQ_YIELD:
         return dispatch_liq_yield(self, data, chain_code, epoch_index, envelope_digest);
      case AttestationType::ATTESTATION_TYPE_NODE_OWNER_REG:
         dispatch_node_owner_reg(self, data, chain_code);
         return false;
      case AttestationType::ATTESTATION_TYPE_NODE_OWNER_REG_V2:
         dispatch_node_owner_reg(self, data, chain_code, true);
         return false;
      case AttestationType::ATTESTATION_TYPE_SWAP_ORDER_APPROVAL:
         dispatch_swap_order<opp::attestations::SwapOrderApproval>(self, data, chain_code, source_kind);
         return false;
      case AttestationType::ATTESTATION_TYPE_SWAP_ORDER_UPDATE:
         dispatch_swap_order<opp::attestations::SwapOrderUpdate>(self, data, chain_code, source_kind);
         return false;
      case AttestationType::ATTESTATION_TYPE_UNSPECIFIED:
      case AttestationType::ATTESTATION_TYPE_OPERATOR_ACTION:
      case AttestationType::ATTESTATION_TYPE_DESYNDICATE_LIQ:
      case AttestationType::ATTESTATION_TYPE_OPERATORS:
      case AttestationType::ATTESTATION_TYPE_BATCH_OPERATOR_GROUPS:
      case AttestationType::ATTESTATION_TYPE_NODE_OWNER_RESULT:
      case AttestationType::ATTESTATION_TYPE_AUTO_CONVERT_LIQ:
         break;
   }
   check(false, inbound_dispatch::UNSUPPORTED);
   return false;
}
#pragma clang diagnostic pop

/// Validate an inbound envelope against the per-outpost chains for `chain_code` at `epoch_index`:
/// the envelope-level chain (`previous_envelope_hash` continues `outpcons.envelope_digest`) and the
/// per-message semantic headers + inbound message chain (`semantic_headers_ok`). Pure read + compute
/// -- writes no state. On success `out_envelope_digest` is the envelope's canonical epoch digest and
/// `out_new_message_tip` the message tip the outpost advances to on acceptance; returns false (with a
/// diagnostic, never throwing) on any chain break or header violation.
///
/// Run at BOTH ingress and acceptance: `deliver` `check()`s it, rejecting the operator's own
/// malformed / forged / stale envelope before it is ever recorded, while `apply_consensus` soft-drops
/// on it as defense in depth. Within an epoch the tip is stable UNTIL that epoch's winner is
/// accepted -- so a deliver-accepted envelope validates identically at acceptance. Once accepted,
/// the tip has advanced past the winner itself; `deliver` therefore bypasses this validation for a
/// LATE CONFIRMATION (an envelope byte-identical to the recorded winner, see the bypass in
/// `deliver`) instead of mis-classifying it as a chain break. Ingress rejection is what stops a
/// majority-relayed invalid envelope from reaching consensus and stranding the epoch: a reverted
/// `deliver` records no row, so no invalid version can win the tally (and the operator can
/// re-deliver a corrected envelope), whereas a recorded-then-soft-dropped winner would leave
/// `consensus_reached` true, no `outpcons` row, and no dispute or re-delivery path -- a permanent
/// stall.
[[nodiscard]] bool inbound_envelope_valid(name self, const opp::Envelope& envelope,
                                          uint64_t chain_code, uint32_t epoch_index,
                                          checksum256& out_envelope_digest,
                                          checksum256& out_new_message_tip) {
   out_envelope_digest = opp::canonical::epoch_digest(envelope);
   checksum256 inbound_message_tip{};
   {
      msgch::outpost_consensus_t opcons(self);
      auto opc_pk = msgch::outpost_consensus_key{chain_code};
      checksum256 chain_tip{};
      if (opcons.contains(opc_pk)) {
         const auto row      = opcons.get(opc_pk);
         chain_tip           = row.envelope_digest;
         inbound_message_tip = row.message_tip;
      }
      if (chain_tip != checksum256{}) {
         const auto prev = to_checksum256_exact(envelope.previous_envelope_hash);
         if (!prev.has_value() || *prev != chain_tip) {
            sysio::print_fmt("DROP envelope chain break: chain_code={} epoch={} "
                           "previous_envelope_hash does not continue the accepted chain\n",
                           chain_code, epoch_index);
            return false;
         }
      }
   }
   out_new_message_tip = checksum256{};
   return semantic_headers_ok(envelope, inbound_message_tip, out_new_message_tip, chain_code,
                              epoch_index);
}

/// The `sysio.opreg` status reason of the slash of a delivery to outpost `chain_code`'s epoch `epoch_index`
/// that differs from the epoch's winner.
std::string non_canonical_delivery_reason(uint64_t chain_code, uint32_t epoch_index) {
   return std::string(NON_CANONICAL_DELIVERY_REASON_PREFIX) + sysio::slug_name{chain_code}.to_string() +
          std::string(NON_CANONICAL_DELIVERY_REASON_EPOCH) + std::to_string(epoch_index);
}

/// Slash, through `sysio.chalg::slashop`, the operator of every recorded delivery to outpost `chain_code`'s
/// epoch `epoch_index` whose checksum differs from the accepted `winning_checksum`. Silence is never slashed.
///
/// Every row of the (outpost, epoch) bucket is judged, eligible or not, including a delivery recorded while
/// a dispute was open. `deliver` admits one row per operator, each from a member seated in the chain's
/// group, so the walk stays within the group, and refuses a differing delivery once the epoch is decided,
/// so nothing recorded later escapes. `sysio.opreg::slash` returns without effect for an operator already
/// slashed, terminated or pruned, so this never aborts the acceptance.
void slash_non_canonical_deliverers(name self, uint64_t chain_code, uint32_t epoch_index,
                                    const checksum256& winning_checksum) {
   const uint128_t   composite = opp::outpost_epoch_key(chain_code, epoch_index);
   msgch::envelopes_t envs(self);
   auto               oe_idx = envs.get_index<"byoutepoch"_n>();
   for (auto it = oe_idx.lower_bound(composite);
        it != oe_idx.end() && it->by_outpost_epoch() == composite; ++it) {
      if (it->checksum == winning_checksum) continue;
      action(permission_level{self, "active"_n}, CHALG_ACCOUNT, chalg_actions::SLASH_OPERATOR,
             std::make_tuple(it->batch_op_name, non_canonical_delivery_reason(chain_code, epoch_index)))
         .send();
   }
}

/// Apply a consensus-reached inbound envelope for one (outpost, epoch): decode it, verify it
/// continues the per-outpost envelope chain, store and dispatch its attestations, write the
/// audit-log row, drain the working envelope rows, record per-outpost consensus, and slash every
/// operator whose recorded delivery differs from the winner (`slash_non_canonical_deliverers`).
/// Shared by `evalcons` (strict-majority path) and `resolvedisp` (dispute-resolution path) so both
/// routes process the winner identically.
///
/// `raw` is the winning envelope's bytes; `winning_checksum` is its sha256, recorded on `outpcons`.
/// Acceptance also records the envelope's canonical epoch digest on `outpcons.envelope_digest`,
/// the inbound chain tip the next envelope from this outpost must continue from.
///
/// Returns true after complete dispatch (or an idempotent re-fire of an accepted winner). Returns
/// false on invalid envelope validation or an unsupported inbound type. Unsupported majority winners
/// are pinned in `inpending` before returning, so chkcons retries the exact bytes after an upgrade.
/// `resolvedisp` asserts the result: an unsupported dispute winner rolls resolution back, keeping
/// the dispute OPEN/paused with its votes and deliveries available for another chkdispute.
[[nodiscard]] bool apply_consensus(name self, uint64_t chain_code, uint32_t epoch_index,
                                   const std::vector<char>& raw,
                                   const checksum256& winning_checksum) {
   const uint128_t composite = opp::outpost_epoch_key(chain_code, epoch_index);

   // Idempotency guard on the DURABLE per-outpost consensus row: a winner already recorded for this
   // epoch was decoded, dispatched and logged, and is never applied again. Neither caller reaches it in
   // normal operation (`evalcons` returns for a decided epoch, and a dispute opens only for an epoch
   // without a winner), so it is defense in depth against a re-dispatch.
   if (msgch::consensus_for_epoch(self, chain_code, epoch_index)) {
      sysio::print_fmt("apply_consensus: chain_code={} epoch={} already dispatched, "
                     "treating as benign no-op\n",
                     chain_code, epoch_index);
      return true;   // winner already recorded for this epoch -- an accepted state
   }

   const auto now     = current_time_point();
   const auto now_sec = static_cast<uint64_t>(now.sec_since_epoch());

   // Decode the protobuf Envelope (raw protobuf, no size prefix).
   opp::Envelope envelope;
   auto in = zpp::bits::in{std::span{raw.data(), raw.size()}, zpp::bits::no_size{}};
   auto decode_result = in(envelope);
   check(decode_result == zpp::bits::errc{}, "failed to decode inbound OPP Envelope");

   // The source chain row feeds the audit-log endpoints projection below; `deliver` validated the
   // outpost at delivery time and `resolvedisp` re-enters through the same registry. The inbound
   // envelope-chain + semantic-header verification (ENFORCED since SEC-102) lives in
   // `inbound_envelope_valid`, which `deliver` already ran at ingress and which is re-checked below.
   const auto op_row = [&]() {
      sysio::chains::chains_t chains_tbl(CHAINS_ACCOUNT);
      return chains_tbl.get(sysio::chains::chain_key{sysio::slug_name{chain_code}},
                            "sysio.msgch: inbound envelope names an unregistered chain_code");
   }();
   // Validate the envelope-level chain + per-message semantic headers -- the SAME check `deliver`
   // runs at ingress (see `inbound_envelope_valid`), re-run here as defense in depth. A drop is a
   // SOFT return, never a throw: on the evalcons path one operator's bad envelope must not revert a
   // consensus-eval tx (`resolvedisp` `check()`s the result instead; see the callers). With ingress
   // validation in place this should not fail for a recorded delivery -- the tip is stable across an
   // epoch's deliveries -- but the guard stays as the authoritative acceptance point.
   checksum256 envelope_digest{};
   checksum256 new_message_tip{};
   if (!inbound_envelope_valid(self, envelope, chain_code, epoch_index, envelope_digest,
                               new_message_tip)) {
      return false;
   }

   // Preflight the entire envelope before recording PROCESSED rows or queueing any inline effect.
   // A strict-majority winner must remain fixed even if its operators later lose eligibility.
   // Dispute resolution uses the same preflight; its caller reverts a blocked resolution, retaining
   // the open dispute, votes and original deliveries for a later chkdispute after an upgrade.
   msgch::pending_inbound_t pending(self);
   const auto pending_key = msgch::outpost_consensus_key{chain_code};
   if (const auto pinned = pending.try_get(pending_key)) {
      check(pinned->epoch_index == epoch_index && pinned->winning_checksum == winning_checksum,
            inbound_dispatch::PIN_MISMATCH);
   }
   size_t attestation_index = 0;
   for (const auto& message : envelope.messages) {
      for (const auto& entry : message.payload.attestations) {
         if (!supports_inbound_attestation(entry.type)) {
            if (!pending.contains(pending_key)) {
               pending.emplace(ram_payer, pending_key,
                               msgch::pending_inbound_entry{chain_code, epoch_index, winning_checksum, raw});
            }
            sysio::print_fmt(inbound_dispatch::STOPPED,
                             chain_code, epoch_index, attestation_index, magic_enum::enum_integer(entry.type));
            return false;
         }
         ++attestation_index;
      }
   }

   // The `messages` row is intentionally not written here. The raw envelope bytes have already served
   // their consensus purpose at this point: attestations are extracted + dispatched below, the durable
   // trail lives in the metadata-only `envelope_log`, and idempotency keys off the durable `outpcons`
   // row (see the guard above) -- never off a `messages` row. Emplacing a `message_entry` whose
   // `raw_payload` mirrors `raw` (up to MAX_ENVELOPE_BYTES) only to erase it again at the end of this
   // same action would burn KV serialisation, undo-log entries, and a peak-RAM blip on the payer for
   // zero net storage. The `messages` / `message_entry` schema is left in place; if a downstream
   // consumer of inbound message rows ever materialises, the emplace can be reintroduced (and the
   // matching erase left out).

   // Extract + dispatch each attestation in every message of the envelope. The proven source
   // outpost is `chain_code` (validated by `deliver`); the per-attestation dispatch binds every
   // value-bearing payload to it (WSA-005) -- by exact chain_code via `source_chain_binding_ok`
   // where the payload carries one, and (for NodeOwnerRegistration, which carries no chain code)
   // against the fixed Ethereum source outpost `NODE_OWNER_SRC_CHAIN` in `dispatch_node_owner_reg`.
   msgch::attestations_t atts(self);
   // Whether any attestation reached sysio.synd as syndication value: only then is the envelope
   // closed there, so an envelope without syndication value touches sysio.synd not at all.
   bool carried_syndication_value = false;
   for (auto& msg : envelope.messages) {
      for (auto& entry : msg.payload.attestations) {
         uint64_t att_id = mint_att_id(self);
         atts.emplace(ram_payer, msgch::id_key{att_id}, msgch::attestation_entry{
            .id                  = att_id,
            .chain_code          = chain_code,
            .epoch_index         = epoch_index,
            .type                = entry.type,
            .status              = AttestationStatus::ATTESTATION_STATUS_PROCESSED,
            .data                = entry.data,
            .pending_timestamp   = 0,
            .ready_timestamp     = now_sec,
            .processed_timestamp = now_sec,
         });
         if (dispatch_attestation(self, entry.type, entry.data, chain_code, epoch_index,
                                  envelope_digest, op_row.kind)) {
            carried_syndication_value = true;
         }
      }
   }
   // After the envelope's last attestation: sysio.synd moves what it held for this envelope to
   // WAITING. It runs after every onsynd / onyield queued above, as inline actions execute in order.
   if (carried_syndication_value) {
      action(permission_level{self, "active"_n}, synd::account, synd::action_closeenv,
             std::make_tuple(sysio::slug_name{chain_code}, epoch_index, envelope_digest)).send();
   }

   // Audit log + inline cleanup of working state.
   {
      sysio::opp::Endpoints endpoints;
      endpoints.start.kind = op_row.kind;
      endpoints.start.id   = op_row.external_chain_id;
      endpoints.end.kind   = ChainKind::CHAIN_KIND_WIRE;
      endpoints.end.id     = WIRE_CHAIN_ID;
      write_envelope_log(self, chain_code, endpoints, epoch_index, envelope_digest);

      // Drop heavy raw_data from each per-batch-op envelope row but KEEP the metadata tuple:
      // sysio.epoch::advance reads who delivered. `deliver` erases the rows once they leave the
      // retention window.
      msgch::envelopes_t envs(self);
      std::vector<uint64_t> ids_to_clear;
      auto modify_idx = envs.get_index<"byoutepoch"_n>();
      for (auto it = modify_idx.lower_bound(composite);
           it != modify_idx.end() && it->by_outpost_epoch() == composite; ++it) {
         ids_to_clear.push_back(it->id);
      }
      for (auto id : ids_to_clear) {
         envs.modify(same_payer, msgch::id_key{id}, [](auto& r) {
            r.raw_data.clear();
            r.raw_data.shrink_to_fit();
         });
      }
   }

   // Record per-outpost consensus: the winning delivery checksum, the accepted envelope's canonical
   // epoch digest (the new inbound ENVELOPE tip), and the last accepted message's id (the new inbound
   // MESSAGE tip -- unchanged for a zero-message ack). The winner the row held moves to its previous
   // fields, which a late delivery for that epoch must repeat. The idempotency guard above returned for
   // a winner already recorded for this epoch, so the row holds an earlier one.
   msgch::outpost_consensus_t opcons(self);
   auto opc_pk = msgch::outpost_consensus_key{chain_code};
   if (!opcons.contains(opc_pk)) {
      opcons.emplace(ram_payer, opc_pk, msgch::outpost_consensus_entry{
         .chain_code                = chain_code,
         .epoch_index               = epoch_index,
         .consensus_reached         = true,
         .winning_checksum          = winning_checksum,
         .envelope_digest           = envelope_digest,
         .message_tip               = new_message_tip,
         .previous_epoch_index      = 0,
         .previous_winning_checksum = checksum256{},
      });
   } else {
      opcons.modify(same_payer, opc_pk, [&](auto& r) {
         r.previous_epoch_index      = r.epoch_index;
         r.previous_winning_checksum = r.winning_checksum;
         r.epoch_index       = epoch_index;
         r.consensus_reached = true;
         r.winning_checksum  = winning_checksum;
         r.envelope_digest   = envelope_digest;
         r.message_tip       = new_message_tip;
      });
   }

   if (pending.contains(pending_key)) pending.erase(pending_key);

   slash_non_canonical_deliverers(self, chain_code, epoch_index, winning_checksum);
   return true;
}

/// Send `sysio.epoch::advance` for outpost `chain_code` under msgch's own authority.
void send_advance(name self, uint64_t chain_code) {
   action(
      permission_level{self, "active"_n},
      EPOCH_ACCOUNT,
      epoch_actions::ADVANCE,
      std::make_tuple(sysio::slug_name{chain_code})
   ).send();
}

/// Send `sysio.epoch::notetraffic` for outpost `chain_code` under msgch's own authority: traffic for the outpost
/// began at `since`.
void send_note_traffic(name self, uint64_t chain_code, time_point since) {
   action(
      permission_level{self, "active"_n},
      EPOCH_ACCOUNT,
      epoch_actions::NOTE_TRAFFIC,
      std::make_tuple(sysio::slug_name{chain_code}, since)
   ).send();
}

/// One dispute candidate per version in `seen_checksums`, each listing the eligible members in `checksum_operators`
/// that delivered it.
std::vector<chalg::dispute_candidate> dispute_candidates(const std::vector<checksum256>&       seen_checksums,
                                                         const std::vector<std::vector<name>>& checksum_operators) {
   std::vector<chalg::dispute_candidate> candidates;
   candidates.reserve(seen_checksums.size());
   for (size_t g = 0; g < seen_checksums.size(); ++g) {
      candidates.push_back(chalg::dispute_candidate{
         .checksum  = seen_checksums[g],
         .operators = checksum_operators[g],
      });
   }
   return candidates;
}

/// Open a Tier-1 dispute vote via sysio.chalg for a split of (`chain_code`, `epoch_index`), the chain's
/// current epoch, with at least two delivered versions and no strict majority of `group`'s seats, once no version
/// can still win: with `s` eligible members still silent and `m` the strict majority of the seats, every version's
/// count plus `s` falls short of `m`. Otherwise the split waits for more deliveries; one a silent member keeps open
/// waits for that member or for governance. `total_deliveries` and `checksum_counts` count eligible members only,
/// one delivery each.
void maybe_open_dispute(name self, uint64_t chain_code, uint32_t epoch_index, const duty_group& group,
                        uint32_t total_deliveries,
                        const std::vector<checksum256>& seen_checksums,
                        const std::vector<uint32_t>& checksum_counts,
                        const std::vector<std::vector<name>>& checksum_operators) {
   // OPP silent-return diagnostics: each branch below silently declines to open a
   // dispute. Logged (visible under --contracts-console) so "the dispute never
   // opened" is greppable instead of a black hole.
   if (seen_checksums.size() < chalg_limits::minimum_dispute_candidate_versions) {
      sysio::print_fmt(DISPUTE_TOO_FEW_CANDIDATES_LOG,
                     chain_code, epoch_index, (uint32_t)seen_checksums.size(),
                     chalg_limits::minimum_dispute_candidate_versions);
      return;
   }

   // The same majority size evalcons accepts, so a split is disputed exactly when evalcons can no longer decide it.
   const uint32_t majority_size = strict_majority_size(group.seats);
   const uint32_t silent        = static_cast<uint32_t>(group.eligible.size()) - total_deliveries;
   uint32_t       leading_count = 0;
   for (const uint32_t count : checksum_counts) leading_count = std::max(leading_count, count);
   if (leading_count + silent >= majority_size) {
      sysio::print_fmt(DISPUTE_A_VERSION_CAN_STILL_WIN_LOG,
                     chain_code, epoch_index, leading_count, silent, majority_size, group.seats);
      return;
   }

   // `opendispute` defensively asserts this invariant, but this user-triggered evalcons route
   // must remain retryable: a missing Tier-1 electorate must not revert the terminal delivery or
   // pause the epoch before a node owner has registered.
   const uint8_t network_gen = roa::current_network_gen(ROA_ACCOUNT);
   const uint8_t tier_one = magic_enum::enum_integer(NodeOwnerTier::NODE_OWNER_TIER_T1);
   if (roa::nodeowner_count(ROA_ACCOUNT, network_gen, tier_one) == 0) {
      sysio::print_fmt(DISPUTE_NO_TIER_ONE_ELECTORATE_LOG, chain_code, epoch_index);
      return;
   }

   action(
      permission_level{self, "active"_n},
      CHALG_ACCOUNT,
      chalg_actions::OPEN_DISPUTE,
      std::make_tuple(chain_code, epoch_index, dispute_candidates(seen_checksums, checksum_operators))
   ).send();
}

/// Add to the OPEN `dispute` every version in `seen_checksums` (delivered by the eligible members in
/// `checksum_operators`) that is not yet one of its candidates, through `sysio.chalg::addcands`, so a version
/// delivered after the dispute opened can still be voted on. Sends nothing when every version is listed.
void add_late_candidates(name self, const chalg::dispute_entry& dispute,
                         const std::vector<checksum256>& seen_checksums,
                         const std::vector<std::vector<name>>& checksum_operators) {
   std::vector<chalg::dispute_candidate> late = dispute_candidates(seen_checksums, checksum_operators);
   late.erase(std::remove_if(late.begin(), late.end(),
                             [&](const chalg::dispute_candidate& c) { return dispute.has_candidate(c.checksum); }),
              late.end());
   if (late.empty()) return;

   action(
      permission_level{self, "active"_n},
      CHALG_ACCOUNT,
      chalg_actions::ADD_CANDIDATES,
      std::make_tuple(dispute.chain_code, dispute.epoch_index, late)
   ).send();
}

} // anonymous namespace

// ---------------------------------------------------------------------------
//  bootstrap — run the network genesis: every active outpost's genesis advance
// ---------------------------------------------------------------------------
void msgch::bootstrap() {
   require_auth(get_self());
   check(epoch::in_bootstrap_window(), "bootstrap can only run before the network genesis");

   // A missing economy is a bootstrap defect, not an operational state: refuse to
   // start a chain that cannot pay its first economic epoch. Without these checks
   // the economic clock would tick with its emissions gate blocked (the gate never
   // throws, by design) and the misconfiguration would surface only as an empty
   // treasury payout. The economic gate reasons (treasury exhaustion / balance
   // shortfall) remain the economic clock's soft hold -- only the set-up-once
   // singletons are asserted here.
   check(epoch::economycfg_t(EPOCH_ACCOUNT).exists(),
         "msgch::bootstrap: economic clock not configured -- sysio.epoch::seteconomy must run before bootstrap");
   check(sysiosystem::emissions::emitcfg_t(SYSTEM_ACCOUNT).exists(),
         "msgch::bootstrap: emissions config missing -- sysio.system::setemitcfg must run before bootstrap");
   check(sysiosystem::emissions::t5state_t(SYSTEM_ACCOUNT).exists(),
         "msgch::bootstrap: emissions state uninitialized -- sysio.system::initt5 must run before bootstrap");

   // Each active outpost starts its own epoch 1; a chain without an epoch config or a seated schedule
   // window fails its advance, and with it the bootstrap.
   uint32_t started = 0;
   sysio::chains::chains_t chains_tbl(CHAINS_ACCOUNT);
   for (auto it = chains_tbl.begin(); it != chains_tbl.end(); ++it) {
      if (!it->active || it->is_depot) continue;
      send_advance(get_self(), it->code.value);
      ++started;
   }
   check(started > 0, "msgch::bootstrap: no active outpost chain to start");
}

// ---------------------------------------------------------------------------
//  bootchain — genesis advance of one outpost activated after the network genesis
// ---------------------------------------------------------------------------
void msgch::bootchain(uint64_t chain_code) {
   require_auth(get_self());
   check(!epoch::in_bootstrap_window(), "bootchain: the network has not started; run bootstrap");
   check(sysio::chains::outpost_kind_of(CHAINS_ACCOUNT, sysio::slug_name{chain_code}).has_value(),
         "bootchain: chain is not an active outpost");
   check(epoch::current_epoch_index(chain_code) == 0, "bootchain: the chain's epoch has already started");
   send_advance(get_self(), chain_code);
}

// ---------------------------------------------------------------------------
//  deliver — batch operator delivers inbound OPP data for a specific outpost
// ---------------------------------------------------------------------------
void msgch::deliver(name batch_op_name, uint64_t chain_code, std::vector<char> data) {
   // The deliverer signs and sits in the chain's group on duty or, for a late delivery, in the group that
   // served its previous epoch. Which of the two it must be is checked against the envelope's epoch below.
   require_auth(batch_op_name);
   const std::optional<epoch::epoch_state> state = epoch::epoch_state_of(chain_code);
   check(state.has_value(), epoch::EPOCH_STATE_NOT_INITIALIZED);
   const bool in_current_group  = epoch::in_current_group(*state, batch_op_name);
   const bool in_previous_group = epoch::in_previous_group(*state, batch_op_name);
   check(in_current_group || in_previous_group, DELIVERER_NOT_IN_GROUP);

   // Gate on the operator's *current* opreg status, not just resident-group
   // membership. The batch-op group is a snapshot taken at advance()/schbatchgps
   // time; an operator slashed, terminated, or dropped below its collateral
   // minimum (status -> UNKNOWN) mid-window stays in batch_op_groups[current]
   // until the next reschedule. Membership is therefore necessary but not
   // sufficient: only a member consensus counts (`delivery_refusal`) may deliver.
   if (const std::optional<std::string_view> refusal = delivery_refusal(batch_op_name, chain_code)) {
      check(false, *refusal);
   }

   check(!data.empty(), "delivery data cannot be empty");

   // Enforce the protocol envelope cap on the inbound boundary, not just in the
   // outbound `buildenv` packer: every outpost packs to the same 32 KiB cap, so
   // an oversized delivery is malformed by construction. The generic chain
   // ceilings (`max_inline_action_size` ~512 KiB, `max_kv_value_size` ~256 KiB)
   // are far looser and would otherwise let an operator persist envelopes here
   // that WIRE's own packer could never emit. Checked before decode/hash so the
   // rejection costs as little CPU as possible.
   check(data.size() <= MAX_ENVELOPE_BYTES, "inbound envelope exceeds MAX_ENVELOPE_BYTES");

   // Verify outpost exists on the new `sysio.chains::chains` table.
   // `chain_code` is the originating chain's slug_name value (uint64) per
   // the data-model refactor — the chain row's PK is `code.value`.
   // Reject deliveries from the depot self-row (`is_depot==true`) and
   // from inactive chains; both are protocol invariants.
   sysio::chains::chains_t chains_tbl(CHAINS_ACCOUNT);
   auto chain_pk = sysio::chains::chain_key{sysio::slug_name{chain_code}};
   check(chains_tbl.contains(chain_pk), "outpost not found in sysio.chains");
   auto op_row = chains_tbl.get(chain_pk);
   check(!op_row.is_depot, "deliver: chain_code refers to the depot self-row");
   check(op_row.active, "deliver: outpost is not active");

   // Decode envelope to validate its epoch_index: the chain's current epoch, or its previous one for a late
   // delivery. The decoded envelope is re-used by the semantic-header/chain validation below (after the
   // duplicate check).
   const uint32_t current_epoch = state->current_epoch_index;
   check(current_epoch > 0, DELIVER_BEFORE_GENESIS);
   opp::Envelope env_check;
   {
      auto in = zpp::bits::in{std::span{data.data(), data.size()}, zpp::bits::no_size{}};
      auto result = in(env_check);
      check(result == zpp::bits::errc{}, "failed to decode inbound envelope");
      // Reject every unsupported decoded payload before recording any delivery.
      for (const auto& message : env_check.messages) {
         check(static_cast<uint32_t>(message.payload.version) == SUPPORTED_PAYLOAD_VERSION,
               UNSUPPORTED_PAYLOAD_VERSION);
      }
   }
   // Every outpost emits an empty `envelope_hash`. The epoch digest blanks the field, so a populated one would give
   // the same envelope a second raw checksum and split the consensus tally.
   check(env_check.envelope_hash.empty(), "deliver: inbound envelope_hash must be empty");
   const uint32_t epoch = static_cast<uint32_t>(env_check.epoch_index);
   // A late delivery is for the chain's previous epoch; any older epoch is refused.
   const bool late_delivery = current_epoch > 1 && epoch == current_epoch - 1;
   // Lambda overload: the formatted message (triple std::to_string concat) is built only on the failure
   // path, not on every successful delivery.
   check(epoch == current_epoch || late_delivery, [&] {
      return "envelope epoch_index mismatch: envelope=" + std::to_string(epoch) +
             " current=" + std::to_string(current_epoch);
   });
   if (late_delivery) {
      check(in_previous_group, LATE_DELIVERER_NOT_IN_PREVIOUS_GROUP);
      // Only within the chain's late-delivery window; a later one is the member's miss when the books close.
      const std::optional<epoch::epoch_config> cfg =
         epoch::epochcfg_t(EPOCH_ACCOUNT).try_get(epoch::chain_key{chain_code});
      check(cfg.has_value(), epoch::EPOCH_CONFIG_NOT_INITIALIZED);
      check(current_time_point() < epoch::late_window_end(*state, *cfg), LATE_DELIVERY_AFTER_WINDOW);
   } else {
      check(in_current_group, epoch::NOT_IN_ACTIVE_GROUP);
   }

   // Compute checksum trustlessly inside the contract
   checksum256 cs = sha256(data.data(), data.size());

   // Reject duplicate delivery from the same operator for the same outpost+epoch.
   // A revert (check) is deliberate, NOT a soft print-and-return: a reverted
   // transaction is never recorded in a block and bills no CPU/NET, whereas the
   // previous soft-return shape landed every duplicate as a recorded, billed
   // no-op. Distinct operators delivering matching content are NOT duplicates --
   // each inserts its own row below, which is exactly what evalcons counts
   // toward the per-checksum consensus tally.
   envelopes_t envs(get_self());
   auto oe_idx = envs.get_index<"byoutepoch"_n>();
   uint128_t composite = opp::outpost_epoch_key(chain_code, epoch);
   for (auto it = oe_idx.lower_bound(composite);
        it != oe_idx.end() && it->by_outpost_epoch() == composite; ++it) {
      check(it->batch_op_name != batch_op_name,
            "operator already delivered for this outpost+epoch");
   }

   // Reject a forged, malformed, or stale (chain-breaking / replayed) envelope at ingress by
   // REVERTING -- see `inbound_envelope_valid`. Runs AFTER the duplicate check, so a same-operator
   // re-delivery reports "already delivered" rather than a chain break once its first delivery has
   // reached consensus and advanced the tip. Validating here, rather than only soft-dropping at
   // consensus, keeps an invalid envelope from ever being recorded: a majority
   // relaying the same invalid envelope can no longer reach consensus only to be soft-dropped, which
   // would strand the epoch with no `outpcons` row and no dispute path (consensus_reached stays
   // true). A reverted tx records nothing, so the operator can immediately deliver a corrected one.
   //
   // A decided epoch takes only its winner's bytes. Accepting the winner slashed every recorded delivery
   // that differs from it, so a differing one now is refused, and the epoch's books record its operator's
   // miss when they close. A late delivery, for the previous epoch, is held to that epoch's
   // winner the same way, and a previous epoch with no accepted winner takes none.
   //
   // LATE CONFIRMATION bypass: once this epoch's winner is accepted, `outpcons.envelope_digest`
   // advances to the accepted envelope's own digest, so the winner no longer "continues" the chain
   // it just extended -- validating it against the advanced tip would revert every remaining
   // operator's delivery of the exact accepted bytes. Those rows are protocol-relevant:
   // `sysio.epoch::advance` records each member's delivery, and a reverted delivery would instead mark
   // the confirmer as a non-deliverer. An envelope whose sha256 equals the recorded winner of ITS
   // epoch (`winner_of`) is byte-identical to the winner that already passed full validation at ingress
   // and acceptance, so it is recorded without re-validation.
   const std::optional<checksum256> winner = winner_of(get_self(), chain_code, epoch);
   if (late_delivery) {
      check(winner.has_value() && *winner == cs, LATE_DELIVERY_DIFFERS_FROM_ACCEPTED);
   } else {
      check(!winner.has_value() || *winner == cs, DELIVERY_DIFFERS_FROM_ACCEPTED);
   }
   if (!late_delivery) {
      if (const auto pinned = pending_inbound_t(get_self()).try_get(outpost_consensus_key{chain_code})) {
         check(pinned->epoch_index == epoch && pinned->winning_checksum == cs,
               inbound_dispatch::DELIVERY_MISMATCH);
      }
   }
   const bool repeats_winner = winner.has_value();
   if (!repeats_winner) {
      checksum256 ingress_digest{};
      checksum256 ingress_message_tip{};
      check(inbound_envelope_valid(get_self(), env_check, chain_code, epoch, ingress_digest,
                                   ingress_message_tip),
            "delivered envelope failed inbound-chain or semantic-header validation");
   }

   // Store envelope
   uint64_t env_id = std::max<uint64_t>(1, envs.available_primary_key());

   envs.emplace(ram_payer, id_key{env_id}, envelope_entry{
      .id            = env_id,
      .chain_code    = chain_code,
      .epoch_index   = epoch,
      .batch_op_name = batch_op_name,
      // `chain_kind` is the VM family (ChainKind enum) of the originating
      // chain — preserved on the row so per-batch-op audit consumers don't
      // need a follow-up cross-contract read of `sysio.chains` to know
      // whether this was an EVM/SVM/WIRE delivery. The chain row's `kind`
      // is authoritative; this is just the cached projection.
      .chain_kind    = op_row.kind,
      .checksum      = cs,
      // A delivery that repeats its epoch's already-applied winner: `outpcons` records that acceptance,
      // so `apply_consensus` never decodes this bucket's bytes again; `advance` needs only the metadata.
      .raw_data      = repeats_winner ? std::vector<char>{} : std::move(data),
      .received_at   = current_time_point(),
   });

   // After the emplace, so the newest id always survives (see prune_expired_envelopes). Pruned against the
   // chain's current epoch, so a late delivery's own epoch is kept.
   prune_expired_envelopes(get_self(), chain_code, current_epoch);

   // A late delivery's epoch is decided and no longer current: there is nothing to evaluate.
   if (late_delivery) return;

   // Evaluate consensus inline
   action(
      permission_level{get_self(), "active"_n},
      get_self(),
      "evalcons"_n,
      std::make_tuple(chain_code, epoch)
   ).send();
}

// ---------------------------------------------------------------------------
//  evalcons — evaluate consensus on inbound envelopes for outpost+epoch
// ---------------------------------------------------------------------------
void msgch::evalcons(uint64_t chain_code, uint32_t epoch_index) {
   require_auth(get_self());

   // Consensus is reached only on a started chain's current epoch: the group counted is its group on duty.
   const uint32_t current_epoch = epoch::current_epoch_index(chain_code);
   if (current_epoch == 0 || epoch_index != current_epoch) return;

   // A decided epoch stays decided: `deliver` records a later delivery of the accepted bytes as delivered and
   // refuses a differing one.
   if (consensus_for_epoch(get_self(), chain_code, epoch_index)) return;

   // A blocked strict-majority winner is immutable. Retry it before consulting the current
   // eligibility set; an upgrade may now provide its missing handler.
   if (const auto pinned = pending_inbound_t(get_self()).try_get(outpost_consensus_key{chain_code})) {
      check(pinned->epoch_index == epoch_index, inbound_dispatch::EPOCH_MISMATCH);
      (void)apply_consensus(get_self(), chain_code, epoch_index, pinned->raw_data, pinned->winning_checksum);
      return;
   }

   envelopes_t envs(get_self());
   auto oe_idx = envs.get_index<"byoutepoch"_n>();
   uint128_t composite = opp::outpost_epoch_key(chain_code, epoch_index);

   // If a dispute has been opened for this (outpost, epoch), the dispute-vote flow owns its
   // resolution and winner dispatch (via `resolvedisp`): evalcons never decides the epoch or opens
   // another dispute for it. While the dispute is open, the tally below only adds to its candidates
   // the versions eligible members have delivered that it does not list yet.
   const std::optional<chalg::dispute_entry> dispute = chalg::dispute_of(CHALG_ACCOUNT, chain_code, epoch_index);
   if (dispute && dispute->status != opp::types::DisputeStatus::DISPUTE_STATUS_OPEN) return;

   // The group is resolved BEFORE the tally so both the counts and the threshold come from one snapshot -- see
   // duty_group_of(). A delivery from a member that is no longer eligible is skipped outright.
   const duty_group group = duty_group_of(chain_code);
   if (group.eligible.empty()) {
      sysio::print_fmt("msgch::evalcons: no consensus for (chain={}, epoch={}): no eligible batch operators\n",
                     chain_code, epoch_index);
      return;
   }

   // Group envelopes by checksum, tracking the operators that delivered each version (CDT-compatible
   // parallel vectors). The per-version operator lists become dispute candidates once no version
   // can still win, or join an open dispute's candidates.
   std::vector<checksum256>       seen_checksums;
   std::vector<uint32_t>          checksum_counts;
   std::vector<std::vector<char>> checksum_data;
   std::vector<std::vector<name>> checksum_operators;
   uint32_t                       total_deliveries = 0;

   for (auto it = oe_idx.lower_bound(composite);
        it != oe_idx.end() && it->by_outpost_epoch() == composite; ++it) {
      if (!group.is_eligible(it->batch_op_name)) continue;
      bool found = false;
      for (size_t g = 0; g < seen_checksums.size(); ++g) {
         if (seen_checksums[g] == it->checksum) {
            checksum_counts[g]++;
            checksum_operators[g].push_back(it->batch_op_name);
            found = true;
            break;
         }
      }
      if (!found) {
         seen_checksums.push_back(it->checksum);
         checksum_counts.push_back(1);
         // The bytes serve only the acceptance of a winner, which an epoch with a dispute never reaches here.
         checksum_data.push_back(dispute ? std::vector<char>{} : it->raw_data);
         checksum_operators.push_back(std::vector<name>{it->batch_op_name});
      }
      total_deliveries++;
   }

   if (dispute) {
      add_late_candidates(get_self(), *dispute, seen_checksums, checksum_operators);
      return;
   }

   // Consensus on the first strict majority of the group's seats, whenever its eligible members' deliveries form
   // one. At most one version can hold one.
   const uint32_t majority_size     = strict_majority_size(group.seats);
   bool           consensus_reached = false;
   size_t         consensus_group   = 0;
   for (size_t g = 0; g < seen_checksums.size(); ++g) {
      if (checksum_counts[g] >= majority_size) {
         consensus_reached = true;
         consensus_group   = g;
         break;
      }
   }

   if (!consensus_reached) {
      // A dispute opens once no version can still reach a majority; otherwise wait for more deliveries.
      maybe_open_dispute(get_self(), chain_code, epoch_index, group, total_deliveries, seen_checksums,
                         checksum_counts, checksum_operators);
      return;
   }

   // Consensus reached: store + dispatch the winning envelope, record the per-outpost winner and slash
   // every delivery that differs from it, all in this delivery's transaction; chkcons advances the chain.
   // Unsupported types pin this winner without dispatching effects. chkcons retries that pin
   // before a new eligibility tally; its delivering operator's transaction still commits.
   (void)apply_consensus(get_self(), chain_code, epoch_index,
                         checksum_data[consensus_group], seen_checksums[consensus_group]);
}

// ---------------------------------------------------------------------------
//  chkcons — close one outpost's previous epoch's books once they can close, then re-tally its undecided epoch,
//  or advance a decided one once it is due
// ---------------------------------------------------------------------------
void msgch::chkcons(uint64_t chain_code) {
   check(sysio::chains::outpost_kind_of(CHAINS_ACCOUNT, sysio::slug_name{chain_code}).has_value(),
         "chkcons: chain is not an active outpost");
   const std::optional<epoch::epoch_state> state = epoch::epoch_state_of(chain_code);
   // A chain starts only through its genesis advance (`bootstrap` / `bootchain`).
   if (!state || state->current_epoch_index == 0) return;
   const uint32_t epoch = state->current_epoch_index;

   // Close the previous epoch's books once its late deliveries can no longer come, so a current epoch that stays idle
   // or disputed holds none of that epoch's duty back. It comes before the dispute gate below, which holds only the
   // current epoch's re-tally and advance. The inline runs before either; an advance finds them closed.
   const std::optional<epoch::epoch_config> cfg =
      epoch::epochcfg_t(EPOCH_ACCOUNT).try_get(epoch::chain_key{chain_code});
   if (cfg && epoch::books_closable(*state, *cfg, current_time_point())) {
      action(permission_level{get_self(), "active"_n}, EPOCH_ACCOUNT, epoch_actions::CLOSE_BOOKS,
             std::make_tuple(sysio::slug_name{chain_code}))
         .send();
   }

   // Readiness is the durable `epoch_index == current epoch` signal that apply_consensus writes on
   // dispatch. We intentionally do NOT also gate on `consensus_reached`: advance() can return without
   // bumping the epoch (its due check returns gracefully), and that
   // commit is not rolled back, so a pre-emptive reset of consensus_reached would strand the epoch
   // with nothing to re-arm it -- apply_consensus does not re-fire once the delivery set is complete.
   // A stale row from a prior epoch fails this check; a fresh dispatch for the new epoch overwrites it.
   const bool has_consensus = consensus_for_epoch(get_self(), chain_code, epoch).has_value();

   if (!has_consensus) {
      // Re-tally the undecided epoch, at any time: its eligible members can change mid-epoch (a slash, an
      // eviction, a collateral change) with no new delivery, which can leave no version able to win or, for a
      // member made eligible again, decide it, or add its version to the epoch's open dispute. The inline is sent
      // as msgch itself, so evalcons's require_auth holds. It runs after this action returns, so an epoch it
      // decides advances on a later chkcons.
      action(
         permission_level{get_self(), "active"_n},
         get_self(),
         "evalcons"_n,
         std::make_tuple(chain_code, epoch)
      ).send();
      return;
   }

   // Open-dispute gate: while this chain's current epoch has an OPEN OPP dispute, hold its advancement. Two
   // overlapping holds protect a disputed epoch: the chain's `sysio.epoch::is_paused` (set by opendispute) is the
   // hard stop -- advance() itself throws while paused -- and this gate is the soft one that returns BEFORE chkcons
   // triggers advance, so it never hits that throw mid-dispute. chkdispute resolves the dispute (resolvedisp) and
   // lifts the chain's pause. Another chain's dispute does not hold this one.
   if (chalg::has_open_dispute(CHALG_ACCOUNT, chain_code, epoch)) return;

   // A decided epoch advances once the chain is due (`sysio.epoch` `due_at`). An idle chain stays in its decided
   // epoch.
   if (!epoch::advance_due(*state, current_time_point())) return;

   // All conditions met. Trigger advance. Per-outpost consensus is intentionally NOT reset here:
   // advance() can legally return without advancing (its due check), and that graceful return does
   // not roll back a reset done beforehand, which would permanently strand the epoch. Stale consensus is
   // invalidated instead by the `epoch_index == epoch` check above once advance() actually bumps the
   // epoch, and the next epoch's dispatch overwrites the row.
   send_advance(get_self(), chain_code);
}

// ---------------------------------------------------------------------------
//  reportqueue — a batch operator reports its outpost's outbound backlog
// ---------------------------------------------------------------------------
void msgch::reportqueue(name batch_op, uint64_t chain_code, uint32_t epoch_index, uint32_t pending_count,
                        uint64_t oldest_pending_ms) {
   require_auth(batch_op);
   check(sysio::chains::outpost_kind_of(CHAINS_ACCOUNT, sysio::slug_name{chain_code}).has_value(),
         REPORT_NOT_ACTIVE_OUTPOST);
   const std::optional<epoch::epoch_state> state = epoch::epoch_state_of(chain_code);
   check(state.has_value() && state->current_epoch_index > 0, REPORT_BEFORE_GENESIS);
   const uint32_t current_epoch = state->current_epoch_index;
   check(epoch_index == current_epoch, [&] {
      return std::string(REPORT_EPOCH_MISMATCH) + std::to_string(epoch_index) +
             " current=" + std::to_string(current_epoch);
   });
   // The accepted envelope proves the outpost emitted the epoch, so no message that left in that emit is reported.
   check(consensus_for_epoch(get_self(), chain_code, current_epoch).has_value(), REPORT_UNDECIDED_EPOCH);
   // No idle heartbeat: only a pending backlog is reported.
   check(pending_count > 0, REPORT_WITHOUT_BACKLOG);

   // The reporter sits in the chain's group on duty or the announced one, or both, and is eligible: eligibility is
   // the member's own, the same in every group it sits in.
   const std::vector<std::vector<name>> member_groups = reporting_groups_of(*state, batch_op);
   check(!member_groups.empty(), REPORTER_NOT_IN_GROUP);
   std::vector<duty_group> groups;
   groups.reserve(member_groups.size());
   for (const std::vector<name>& members : member_groups) groups.push_back(duty_group_from(members, chain_code));
   check(groups.front().is_eligible(batch_op), REPORTER_NOT_ELIGIBLE);

   // A missing time, or one later than now, counts as now, never earlier. Capped in milliseconds, so the conversion
   // cannot overflow.
   const int64_t    microseconds_per_millisecond = milliseconds(1).count();
   const uint64_t   now_ms      = static_cast<uint64_t>(current_time_point().time_since_epoch().count() /
                                                        microseconds_per_millisecond);
   const uint64_t   reported_ms = oldest_pending_ms == 0 ? now_ms : std::min(oldest_pending_ms, now_ms);
   const time_point oldest_pending_at{milliseconds(static_cast<int64_t>(reported_ms))};

   qreports_t reports(get_self());
   reports.set(ram_payer, queue_report_key{chain_code, batch_op}, queue_report_entry{
      .chain_code        = chain_code,
      .account           = batch_op,
      .epoch_index       = current_epoch,
      .pending_count     = pending_count,
      .oldest_pending_at = oldest_pending_at,
   });

   // Collect the current epoch's reports. A report of an earlier epoch never counts again, so the walk erases it.
   std::vector<std::pair<name, time_point>> reported;
   for (auto it = reports.lower_bound(queue_report_key{chain_code, name{}});
        it != reports.end() && it->chain_code == chain_code;) {
      if (it->epoch_index != current_epoch) {
         it = reports.erase(std::move(it));
         continue;
      }
      reported.emplace_back(it->account, it->oldest_pending_at);
      ++it;
   }

   // Tally each of the reporter's groups: a strict majority of its seats, as consensus needs, from its eligible members'
   // reports, so a report counts toward every group its reporter sits in. A majority's time is its majority-th
   // earliest, which a minority can never move earlier than the other members' earliest; the chain's traffic is the
   // earliest such time. sysio.epoch keeps the earliest traffic, so a repeat is harmless.
   std::optional<time_point> traffic_since;
   for (const duty_group& group : groups) {
      std::vector<time_point> reported_since;
      for (const auto& [account, oldest] : reported) {
         if (group.is_eligible(account)) reported_since.push_back(oldest);
      }
      const uint32_t majority_size = strict_majority_size(group.seats);
      if (reported_since.size() < majority_size) continue;
      const auto majority_th = reported_since.begin() + (majority_size - 1);
      std::nth_element(reported_since.begin(), majority_th, reported_since.end());
      if (!traffic_since || *majority_th < *traffic_since) traffic_since = *majority_th;
   }
   if (traffic_since) send_note_traffic(get_self(), chain_code, *traffic_since);
}

// ---------------------------------------------------------------------------
//  resolvedisp — dispatch the winning envelope of a resolved dispute
// ---------------------------------------------------------------------------
void msgch::resolvedisp(uint64_t chain_code, uint32_t epoch_index, checksum256 winning_checksum) {
   require_auth(CHALG_ACCOUNT);

   // Locate the winning envelope's raw bytes among this (outpost, epoch)'s deliveries. The dispute
   // path never cleared raw_data (evalcons returned early before the consensus cleanup), so the
   // bytes are still on file. Copy them out before apply_consensus drains the rows. `deliver`'s
   // retention prune never reaches them: an open dispute pauses the epoch, so it is still current.
   envelopes_t envs(get_self());
   auto oe_idx = envs.get_index<"byoutepoch"_n>();
   uint128_t composite = opp::outpost_epoch_key(chain_code, epoch_index);

   std::vector<char> raw;
   bool found = false;
   for (auto it = oe_idx.lower_bound(composite);
        it != oe_idx.end() && it->by_outpost_epoch() == composite; ++it) {
      if (it->checksum == winning_checksum) {
         raw   = it->raw_data;
         found = true;
         break;
      }
   }
   // Asserted-unreachable in normal operation: the winning checksum is a dispute candidate, every
   // candidate came from a delivered envelope, and the dispute path retains raw_data (above). If it
   // ever fired it reverts the chkdispute crank (the dispute stays OPEN, the epoch stays paused) -- a
   // safe stall, not state corruption.
   check(found, "resolvedisp: winning envelope not found for this outpost+epoch");

   // Unlike the evalcons path, a rejected winner here MUST throw. `chkdispute` (chalg) marks the
   // dispute RESOLVED and then unpauses the epoch in the SAME transaction that inline-calls this
   // action. A false result (invalid envelope or unsupported type) must roll that whole
   // transaction back, preserving the open dispute, votes, pause and original bytes for retry.
   check(apply_consensus(get_self(), chain_code, epoch_index, raw, winning_checksum),
         "resolvedisp: winning envelope failed depot validation; dispute left OPEN");

   // The resolution records the chain's traffic at its time, so the chain becomes due and moves on: the resolved group,
   // its losers slashed, holds no majority of its seats to report a backlog. The next group on duty is the replacement
   // its last advance announced, or else the resolved group (sysio.epoch README, Recovery).
   send_note_traffic(get_self(), chain_code, current_time_point());
}

// ---------------------------------------------------------------------------
//  queueout — queue outbound attestation for an outpost
// ---------------------------------------------------------------------------
void msgch::queueout(uint64_t chain_code,
                     opp::types::AttestationType attest_type,
                     std::vector<char> data) {
   // Authorization gate: only the depot's own system contracts may queue an outbound
   // attestation. queueout carries no ABI-level auth, so without this check ANY account could
   // call it directly and inject a forged attestation that buildenv() then packs into the
   // depot's group-signed outbound envelope — a forged DESYNDICATE_LIQ that
   // the outpost authenticates by the group signature and executes. The authorized callers
   // (sysio.epoch / .opreg / .synd) each send under their own {self, active}
   // authority; get_self() permits msgch's own inline use and governance.
   if (attest_type == AttestationType::ATTESTATION_TYPE_AUTO_CONVERT_LIQ) {
      opp::swap_order::require_sender(opp::swap_order::swap_account);
   } else {
      check(has_auth(EPOCH_ACCOUNT) || has_auth(OPREG_ACCOUNT) ||
            has_auth(synd::account) || has_auth(get_self()),
            "queueout: caller not authorized to queue outbound attestations");
   }

   // A row no envelope can carry would abort every later `buildenv`, and with it `sysio.epoch::advance`.
   // Rejecting it here reverts only the producer's transaction, including the state change it queued
   // the row for.
   check(data.size() <= MAX_ATTESTATION_DATA_BYTES,
         "sysio.msgch::queueout: attestation exceeds MAX_ATTESTATION_DATA_BYTES");
   // A general-lane row must also fit beside the schedule lane every envelope carries first, or it
   // would stall the general lane behind it for good.
   const queue_lane lane = lane_of(attest_type);
   check(lane == queue_lane::schedule || data.size() <= MAX_GENERAL_ATTESTATION_DATA_BYTES,
         "sysio.msgch::queueout: attestation exceeds MAX_GENERAL_ATTESTATION_DATA_BYTES");

   // The chains registry is the ONLY authority on which chain codes exist.
   //
   // This is not an attack gate -- the authorization check above is. It is an
   // ops gate: production call sites derive their code from
   // sysio.chains, but a governance msig holding one of those authorities can
   // call queueout directly, and a typo'd code used to abort here. Without it
   // the row is created READY and is then unreachable forever: epoch::advance
   // only fans buildenv to registered active outposts and no prune action
   // exists -- so it is permanent sysio-pool RAM.
   //
   // The SVM terminal-account estimator that used to live beside this lookup
   // was deliberately deleted (it made the depot model another chain's packet
   // limit); the registration assert was scaffolding for it and fell out by
   // accident. Only the assert comes back.
   sysio::chains::chains_t chains_tbl(CHAINS_ACCOUNT);
   chains_tbl.get(sysio::chains::chain_key{sysio::slug_name{chain_code}},
                  "sysio.msgch::queueout: chain_code is not registered");

   // Backpressure: past the cap, a general-lane row fails its producer's transaction (a `desyndicate`
   // reverts whole, burn included) instead of growing the queue. Schedule rows are exempt because
   // `sysio.epoch` queues them inside `advance`, which must not fail.
   if (lane == queue_lane::general) {
      outqueue_t queues(get_self());
      auto       queue = outbound_queue_of(queues, chain_code);
      check(queue.queued < MAX_QUEUED_ATTESTATIONS, "sysio.msgch::queueout: outbound queue is full for this outpost");
      if (attest_type == AttestationType::ATTESTATION_TYPE_AUTO_CONVERT_LIQ) {
         opp::attestations::AutoConvertLIQ conversion;
         auto in = zpp::bits::in{data, zpp::bits::no_size{}};
         check(in(conversion) == zpp::bits::errc{}, "sysio.msgch::queueout: invalid conversion snapshot");
         if (conversion.revision != 0 && !conversion.cancelled)
            check(queue.queued < MAX_QUEUED_CONVERSION_UPDATES,
                  "sysio.msgch::queueout: conversion updates must leave outbound headroom");
      }
      // The first general-lane row of an empty queue is the outpost's traffic: sysio.epoch records it at now
      // (`epoch::onqueueout`), so the chain is due one minimum later. A notification rather than an inline action,
      // so a queueout at the deepest inline level still succeeds. A queue that was already non-empty has its
      // traffic recorded.
      if (queue.queued == 0) require_recipient(EPOCH_ACCOUNT);
      ++queue.queued;
      queues.set(ram_payer, outbound_queue_key{chain_code}, queue);
   }

   auto now_sec = static_cast<uint64_t>(current_time_point().sec_since_epoch());

   attestations_t atts(get_self());
   uint64_t att_id = mint_att_id(get_self());

   atts.emplace(ram_payer, id_key{att_id}, attestation_entry{
      .id                  = att_id,
      .chain_code          = chain_code,
      .epoch_index         = epoch::current_epoch_index(chain_code),
      .type                = attest_type,
      .status              = AttestationStatus::ATTESTATION_STATUS_READY,
      .data                = data,
      .pending_timestamp   = 0,
      .ready_timestamp     = now_sec,
      .processed_timestamp = 0,
   });
}

// ---------------------------------------------------------------------------
//  buildenv — build outbound envelope from READY attestations
//
//  The envelope carries the outpost's own current epoch index: each outpost
//  consumes its own sequential, chain-keyed stream.
//
//  Packs this outpost's READY attestations in queue order (schedule lane
//  first, FIFO within a lane) into a single outbound envelope, up to
//  MAX_ENVELOPE_BYTES and MAX_ENVELOPE_ATTESTATIONS; the rest stay READY and
//  ride the next epoch's `buildenv` call. Mirrors the Solana
//  (`emit_outbound_inner`) packing loop — never drop, never refuse, always
//  emit what fits.
//
//  An epoch with nothing READY still ships an envelope, with no attestations:
//  an outpost takes the depot's epochs in sequence and emits its own epoch N
//  only after accepting ours.
//
//  Each envelope chains from its predecessor on the same outpost stream:
//  `previous_envelope_hash` carries the prior emit's canonical epoch digest
//  (keccak256 over the canonical field-complete encoding with `envelope_hash`
//  blanked; see opp_canonical_codec.hpp), the same digest the receiving
//  outpost computes as its consensus tip. The first emit for an outpost
//  chains from the empty hash (genesis).
//
//  The envelope's route endpoints are stamped from the destination's
//  `sysio.chains` row (start = WIRE, end = {kind, external_chain_id}). The
//  endpoints ride inside the epoch-digest preimage, so the receiving outpost
//  can verify `end` against the chain it actually runs on (EVM outposts
//  compare `block.chainid`) and reject an envelope that a misconfigured
//  relay delivered to the wrong same-kind outpost.
// ---------------------------------------------------------------------------
void msgch::buildenv(uint64_t chain_code) {
   require_auth(EPOCH_ACCOUNT);

   const uint32_t epoch = epoch::current_epoch_index(chain_code);
   attestations_t atts(get_self());
   // OPP wire timestamps (`MessageHeader.timestamp`, `Envelope.epoch_timestamp`) are milliseconds
   // since the Unix epoch (opp.proto). WIRE's half-second blocks make sub-second resolution
   // meaningful, so emit real milliseconds.
   const uint64_t now_ms =
      static_cast<uint64_t>(current_time_point().time_since_epoch().count()) / 1000;

   // Phase 1: take this outpost's READY rows in queue order, stopping at the first one that would push
   // the estimate past MAX_ENVELOPE_BYTES, or at MAX_ENVELOPE_ATTESTATIONS. The walk reads nothing it
   // does not ship, so its cost does not grow with the backlog, and the rows it leaves keep their place.
   //
   // The estimate is conservative. The trim loop below is the source of truth for the encoded size
   // invariant.
   //
   // This pass deliberately does NOT bound the envelope by any destination chain's transaction
   // capacity. Solana dispatch is resumable: the outpost settles `[cursor, cursor + dispatch_limit)`
   // per terminal call and the relay loops until the cursor drains, so an envelope that needs more
   // effect accounts than one Solana transaction can carry is settled across several calls rather
   // than refused here. Sizing a WIRE consensus envelope against another chain's packet limit put
   // that chain's MTU inside depot consensus; the cursor removes the need.
   auto by_queue = atts.get_index<"byqueue"_n>();
   const auto in_ready_queue = [&](const auto& row) {
      return row != by_queue.end() && row->chain_code == chain_code &&
             row->status == AttestationStatus::ATTESTATION_STATUS_READY;
   };

   auto ready = by_queue.lower_bound(
      queue_key(chain_code, AttestationStatus::ATTESTATION_STATUS_READY, queue_lane::schedule));
   const bool any_ready = in_ready_queue(ready);

   std::vector<opp::AttestationEntry> entries;
   std::vector<std::optional<uint64_t>> included_ids;
   size_t estimated_bytes = ENVELOPE_BASELINE_BYTES;
   const auto append = [&](AttestationType type, const std::vector<char>& data, std::optional<uint64_t> id) {
      const size_t entry_bytes = ATTESTATION_OVERHEAD_BYTES + data.size();
      if (entries.size() == MAX_ENVELOPE_ATTESTATIONS || estimated_bytes + entry_bytes > MAX_ENVELOPE_BYTES)
         return false;
      estimated_bytes += entry_bytes;
      opp::AttestationEntry entry;
      entry.type = type;
      entry.data_size = zpp::bits::vuint32_t{static_cast<uint32_t>(data.size())};
      entry.data = data;
      entries.push_back(std::move(entry));
      included_ids.push_back(id);
      return true;
   };

   // Preserve the schedule lane, then reserve a bounded share for terminal NFT
   // results before ordinary traffic. A full general queue cannot abort an inbound registration.
   for (; in_ready_queue(ready) && lane_of(ready->type) == queue_lane::schedule; ++ready) {
      if (!append(ready->type, ready->data, ready->id)) break;
   }
   node_reply_cursor_t reply_cursor(get_self());
   const att_seq_key cursor_key{0};
   const uint64_t next_reply = reply_cursor.try_get(cursor_key).value_or(node_reply_cursor{0, 1}).next;
   if (chain_code == NODE_OWNER_SRC_CHAIN.value
       && (!in_ready_queue(ready) || lane_of(ready->type) == queue_lane::general)) {
      constexpr unsigned max_replies_per_epoch = 8;
      const roa::node_results_t results(ROA_ACCOUNT);
      auto result = results.lower_bound(roa::node_result_key{next_reply});
      for (unsigned count = 0; result != results.end() && count < max_replies_per_epoch; ++result, ++count) {
         opp::attestations::NodeOwnerResult reply;
         const auto raw = result->commit_id.extract_as_byte_array();
         reply.commit_id.assign(raw.begin(), raw.end());
         reply.accepted = result->accepted();
         reply.reason = result->reason;
         std::vector<char> data;
         auto out = zpp::bits::out{data, zpp::bits::no_size{}};
         (void)out(reply);
         if (!append(AttestationType::ATTESTATION_TYPE_NODE_OWNER_RESULT, data, std::nullopt)) break;
      }
   }
   for (; in_ready_queue(ready); ++ready) {
      if (!append(ready->type, ready->data, ready->id)) break;
   }

   // Invariant, not a reachable failure: `queueout` caps every row at MAX_ATTESTATION_DATA_BYTES, which
   // is what the estimate leaves an otherwise empty envelope, so the first row always fits.
   check(!any_ready || !entries.empty(),
         "sysio.msgch::buildenv: a single READY attestation exceeds the outbound envelope");

   const auto op_row = [&]() {
      sysio::chains::chains_t chains_tbl(CHAINS_ACCOUNT);
      return chains_tbl.get(sysio::chains::chain_key{sysio::slug_name{chain_code}},
                            "sysio.msgch::buildenv: chain_code is not registered");
   }();

   // Route endpoints, stamped into the wire envelope below and mirrored on the envlog audit
   // row (symmetric with the evalcons inbound projection: `kind` → ChainId.kind,
   // `external_chain_id` → ChainId.id). `end` is the envelope's destination binding: it rides
   // inside the epoch-digest preimage, so the receiving outpost can reject a cross-delivered
   // envelope by comparing it against its own chain identity. Routing still derives from the
   // chains registry row, never from these wire fields.
   opp::Endpoints route_endpoints;
   route_endpoints.start.kind = ChainKind::CHAIN_KIND_WIRE;
   route_endpoints.start.id   = WIRE_CHAIN_ID;
   route_endpoints.end.kind   = op_row.kind;
   route_endpoints.end.id     = op_row.external_chain_id;

   // Chain links come from the previous emit, the newest row for this outpost: one step back from the
   // first `byoutepoch` entry past it, so retained rows are never walked. No row means genesis: both
   // links chain from empty.
   outenvelopes_t envelopes(get_self());
   std::vector<char> prev_envelope_digest;
   std::vector<char> prev_message_id;
   {
      auto by_epoch = envelopes.get_index<"byoutepoch"_n>();
      auto it = by_epoch.upper_bound(
         opp::outpost_epoch_key(chain_code, std::numeric_limits<uint32_t>::max()));
      --it;
      if (it != by_epoch.end() && it->chain_code == chain_code) {
         const auto digest_bytes = it->envelope_hash.extract_as_byte_array();
         prev_envelope_digest.assign(digest_bytes.begin(), digest_bytes.end());
         const auto tip_bytes = it->last_message_id.extract_as_byte_array();
         prev_message_id.assign(tip_bytes.begin(), tip_bytes.end());
      }
   }

   // Serialise the OPP Envelope wrapping `src` into the canonical field-complete protobuf wire
   // format (opp_canonical_codec.hpp; no size prefix). Because `envelope_hash` is empty on the
   // wire, the packed bytes are exactly the epoch-digest preimage: keccak256(packed) is this
   // envelope's epoch digest, which the NEXT envelope for this outpost carries in
   // `previous_envelope_hash`.
   //
   // The semantic header (opp.proto MessageHeader) is derived on every (re)build:
   // `payload_size` / `payload_checksum` over the payload's canonical bytes, `header_checksum`
   // over the field-complete header with `message_id`/`header_checksum` blanked, and
   // `message_id` — that checksum with its first 8 bytes replaced by the message's big-endian
   // sequence number, continuing this outpost's stream from `prev_message_id`.
   //
   // Pulled into a lambda so the trim loop below can re-run it after popping an entry. `src` is
   // copied (not moved) because the trim loop may need to rebuild from a shorter prefix of
   // `entries`. `message_id` holds the last build's derived id; after the trim loop converges it
   // is this outpost's new message-stream tip, stored on the outbound row below.
   checksum256 message_id{};
   auto build_packed = [&](const std::vector<opp::AttestationEntry>& src) {
      opp::MessagePayload payload;
      payload.version = zpp::bits::vuint32_t{SUPPORTED_PAYLOAD_VERSION};
      payload.attestations = src;

      const std::vector<char> payload_bytes = opp::canonical::encode(payload);
      const checksum256 payload_checksum = keccak(payload_bytes.data(), payload_bytes.size());

      opp::MessageHeader header;
      header.previous_message_id = prev_message_id;
      header.payload_size = zpp::bits::vuint32_t{static_cast<uint32_t>(payload_bytes.size())};
      {
         const auto pc_bytes = payload_checksum.extract_as_byte_array();
         header.payload_checksum.assign(pc_bytes.begin(), pc_bytes.end());
      }
      header.timestamp = zpp::bits::vuint64_t{now_ms};

      // The stored tip is always empty (genesis) or a full 32-byte id; a non-canonical length
      // here means corrupted own-state and must fail loudly, unlike the inbound never-throw path.
      const auto prev_sequence = opp::canonical::message_sequence(prev_message_id);
      check(prev_sequence.has_value(),
            "sysio.msgch::buildenv: stored outbound message tip is malformed");
      const checksum256 header_checksum = opp::canonical::header_digest(header);
      message_id = opp::canonical::derive_message_id(header_checksum, *prev_sequence + 1);
      {
         const auto hc_bytes = header_checksum.extract_as_byte_array();
         header.header_checksum.assign(hc_bytes.begin(), hc_bytes.end());
         const auto mid_bytes = message_id.extract_as_byte_array();
         header.message_id.assign(mid_bytes.begin(), mid_bytes.end());
      }

      opp::Message msg;
      msg.header = std::move(header);
      msg.payload = std::move(payload);

      opp::Envelope env;
      env.endpoints = route_endpoints;
      env.epoch_index = zpp::bits::vuint32_t{epoch};
      env.epoch_timestamp = zpp::bits::vuint64_t{now_ms};
      env.previous_envelope_hash = prev_envelope_digest;
      env.messages.push_back(std::move(msg));

      return opp::canonical::encode(env);
   };

   // Phase 3: trim loop. Serialise; if the result overshoots MAX_ENVELOPE_BYTES (the estimator
   // under-counted relative to the actual zpp::bits encoding for this candidate set), pop the last
   // entry and retry. This loop -- not the estimator -- is the sole authority on the size invariant. It
   // replaces the previous post-build hard abort, which left this action in a dead-letter loop on
   // estimator drift: the erasures would roll back with the aborted tx, the same set would re-pack
   // against the same estimator next epoch, and the same check would trip again. Popped entries stay
   // READY and ride the next `buildenv` call. Erasure waits until the loop converges, so a popped entry
   // is never touched.
   std::vector<char> packed = build_packed(entries);
   while (packed.size() > MAX_ENVELOPE_BYTES) {
      // Invariant: the estimate over-counts the real encoding, so one row within the `queueout` cap
      // always packs and the loop never pops the last entry.
      check(entries.size() > 1,
            "sysio.msgch::buildenv: a single READY attestation exceeds "
            "MAX_ENVELOPE_BYTES -- cannot pack into an envelope");
      entries.pop_back();
      included_ids.pop_back();
      packed = build_packed(entries);
   }

   // The shipped rows' bytes are in `packed` now: erase them, and count the general-lane ones out of the
   // outpost's queue. Rows the walk stopped before, or the trim loop popped, stay READY for the next
   // epoch's `buildenv` call.
   uint32_t              general_shipped = 0;
   uint64_t              replies_shipped = 0;
   std::vector<uint64_t> shipped_returns;
   for (size_t i = 0; i < included_ids.size(); ++i) {
      if (!included_ids[i]) {
         ++replies_shipped;
         continue;
      }
      if (lane_of(entries[i].type) == queue_lane::general) ++general_shipped;
      if (entries[i].type == AttestationType::ATTESTATION_TYPE_DESYNDICATE_LIQ) {
         if (const auto request_id = desyndication_request_id(entries[i].data)) {
            shipped_returns.push_back(*request_id);
         }
      }
      atts.erase(id_key{*included_ids[i]});
   }
   if (replies_shipped) {
      reply_cursor.set(ram_payer, cursor_key, node_reply_cursor{0, next_reply + replies_shipped});
   }
   if (general_shipped > 0) {
      outqueue_t queues(get_self());
      auto       queue = outbound_queue_of(queues, chain_code);
      // Saturating: the count only bounds `queueout`, and a short one must not abort `advance`.
      queue.queued -= std::min(queue.queued, general_shipped);
      queues.set(ram_payer, outbound_queue_key{chain_code}, queue);
   }
   // General-lane rows left behind are traffic since the oldest of them became ready: the advance that ran this
   // build cleared the chain's traffic, so the chain is due one minimum after its new epoch starts.
   if (const std::optional<time_point> oldest_ready = oldest_ready_general(get_self(), chain_code)) {
      send_note_traffic(get_self(), chain_code, *oldest_ready);
   } else if (chain_code == NODE_OWNER_SRC_CHAIN.value) {
      const roa::node_results_t results(ROA_ACCOUNT);
      if (results.lower_bound(roa::node_result_key{next_reply + replies_shipped}) != results.end()) {
         send_note_traffic(get_self(), chain_code, current_time_point());
      }
   }
   // sysio.synd records this envelope's epoch on each shipped desyndication's `returns` row. A row can wait
   // in the queue past several envelopes, so only this build knows which envelope carried it.
   if (!shipped_returns.empty()) {
      action(permission_level{get_self(), "active"_n}, synd::account, synd::action_retsent,
             std::make_tuple(sysio::slug_name{chain_code}, epoch, shipped_returns)).send();
   }

   // This envelope's canonical epoch digest: keccak256 over the packed bytes, which equal the
   // digest preimage because `envelope_hash` is empty on the wire. This is the value the receiving
   // outpost computes as its consensus digest (`OPPCommon.epochHash`) and the value the next
   // envelope for this outpost chains from.
   const checksum256 envelope_digest = keccak(packed.data(), packed.size());

   // Store outbound envelope
   uint64_t out_id = std::max<uint64_t>(1, envelopes.available_primary_key());

   envelopes.emplace(ram_payer, id_key{out_id}, outbound_envelope{
      .id              = out_id,
      .chain_code      = chain_code,
      .epoch_index     = epoch,
      .envelope_hash   = envelope_digest,
      .status          = EnvelopeStatus::ENVELOPE_STATUS_PENDING_DELIVERY,
      .raw_envelope    = packed,
      .last_message_id = message_id,
   });

   // === AUDIT LOG + INLINE CLEANUP OF WORKING STATE ===
   //
   // Audit-log row mirrors the outbound emit (WIRE → outpost). Then drain the outenvelopes rows the
   // outpost has consumed and this outpost's inbound attestations, already dispatched.
   {
      // Same endpoints the wire envelope carries (derived above from the
      // destination's `sysio.chains` row).
      write_envelope_log(get_self(), chain_code, route_endpoints, epoch, envelope_digest);

      // Drop the prefix of prior emits the outpost has consumed: an outpost emits epoch N only after
      // accepting ours, so `outpcons.epoch_index` covering a row's epoch proves consumption. The walk
      // stops at the first row it does not cover, the oldest copy the outpost still needs; no
      // `outpcons` row acknowledges nothing.
      auto by_epoch = envelopes.get_index<"byoutepoch"_n>();
      auto it = by_epoch.lower_bound(opp::outpost_epoch_key(chain_code, 0));
      outpost_consensus_t opcons(get_self());
      const auto opc_pk = outpost_consensus_key{chain_code};
      if (opcons.contains(opc_pk)) {
         const uint32_t acked = opcons.get(opc_pk).epoch_index;
         while (it != by_epoch.end() && it->chain_code == chain_code && it->epoch_index <= acked) {
            if (it->id == out_id) { ++it; continue; }
            it = by_epoch.erase(std::move(it));
         }
      }
      if (it != by_epoch.end() && it->chain_code == chain_code && it->id != out_id) {
         // Not expected: only a transaction signed directly by sysio.msgch or sysio.epoch skips the
         // `chkcons` consensus check. Logged once so retained rows are visible.
         sysio::print_fmt("msgch::buildenv: retaining unacknowledged emits from epoch {}, chain_code={}\n",
                        it->epoch_index, chain_code);
      }

      // Drop this outpost's inbound attestations: `evalcons` stores them PROCESSED and dispatches them
      // inline, so their bytes are dead weight on chain. The range holds this outpost's rows only.
      for (auto inbound = by_queue.lower_bound(
              queue_key(chain_code, AttestationStatus::ATTESTATION_STATUS_PROCESSED, queue_lane::schedule));
           inbound != by_queue.end() && inbound->chain_code == chain_code &&
           inbound->status == AttestationStatus::ATTESTATION_STATUS_PROCESSED; ) {
         inbound = by_queue.erase(std::move(inbound));
      }
   }
}

} // namespace sysio
