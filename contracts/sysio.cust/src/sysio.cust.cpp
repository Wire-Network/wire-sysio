#include <sysio.cust/sysio.cust.hpp>
#include <sysio.andon/sysio.andon.hpp>
#include <sysio.authex/sysio.authex.hpp>
#include <sysio.bond/sysio.bond.hpp>
#include <sysio.chains/sysio.chains.hpp>
#include <sysio.epoch/sysio.epoch.hpp>
#include <sysio.msgch/sysio.msgch.hpp>
#include <sysio.tokens/sysio.tokens.hpp>
#include <sysio.opp.common/contract_code.hpp>
#include <sysio.opp.common/custody_math.hpp>
#include <sysio.opp.common/require_privileged.hpp>
#include <magic_enum/magic_enum.hpp>

namespace sysio {
namespace {

using namespace opp::token_custody;
using ledger = cust;
using key = ledger::pair_key;
using state = ledger::deposit_state;
using direction = ledger::bucket_direction;
using incident = ledger::incident_cause;
using bond_state = bond::request_state;
using enum AttestationType;
using enum TokenAdmission;
using enum TokenConfigStatus;
using enum DesyndicateTokenPurpose;
using enum DesyndicateTokenStatus;
using enum TokenRiskTier;
using reservation = ledger::refund_reservation;

constexpr name governance = "sysio"_n;
constexpr name chains_account = "sysio.chains"_n;
constexpr name tokens_account = "sysio.tokens"_n;
constexpr name authex_account = "sysio.authex"_n;
constexpr name bond_account = "sysio.bond"_n;
constexpr name deposit_schema = "tokendeposit"_n;
constexpr name request_action = "requestkeep"_n;
constexpr name acknowledge_action = "ack"_n;
constexpr name confirm_bond_action = "confirmbond"_n;
constexpr name approve_action = "approve"_n;
constexpr name withdraw_request_action = "withdraw"_n;
constexpr name hold_action = "hold"_n;
constexpr name claim_action = "claim"_n;
constexpr auto liqsol_code = "LIQSOL"_s;
constexpr auto amount_max = opp::safe::depot_amount_max;
constexpr uint64_t underwriting_bps = 15000;
constexpr auto basis_points = bond::BPS_DENOMINATOR;
constexpr uint32_t maximum_work = 32;
constexpr uint64_t retention_window = 1024;
constexpr uint32_t maximum_retained_digests = 16;
constexpr uint32_t inline_replay_limit = 4;
constexpr uint32_t maximum_receipt_limit = 65'536;
constexpr uint32_t emergency_slots = 1;
constexpr uint32_t config_slots = 1;
constexpr uint32_t desyndication_slots = 2; // One detail row and one reserved terminal-event digest.
constexpr uint32_t deposit_slots = 2 + desyndication_slots; // Detail and digest, plus a reserved refund.
constexpr uint32_t minimum_receipt_limit = emergency_slots + config_slots + deposit_slots;
constexpr size_t maximum_memo_bytes = 256;
constexpr uint64_t drain_minimum_withdrawal = 1;
constexpr uint64_t last_identifier = std::numeric_limits<uint64_t>::max();
constexpr std::string_view unavailable_pair = "unknown or unapplied custody pair";
constexpr std::string_view held_amount_out_of_range = "custody: covered exceeds the asset range; refund due";
constexpr std::string_view challenge_memo = "token deposit challenge";
constexpr std::string_view andon_reason_prefix = "token custody: ";

/// Action refusals and content diagnostics for custody operators and clients.
namespace diagnostic {
constexpr auto encoding_failed = "could not encode custody message";
constexpr auto incident_unresolved = "custody pair has an unresolved incident";
constexpr auto invalid_audit = "custody receipt budget or audit window is invalid";
constexpr auto receipt_budget_full = "custody receipt budget is exhausted";
constexpr auto inbound_identity_mismatch = "custody: refused attestation identity";
constexpr auto invalid_admission = "unsupported custody admission mode";
constexpr auto invalid_deposit_limits = "invalid custody deposit limits";
constexpr auto invalid_bucket_limits = "invalid custody bucket limits";
constexpr auto invalid_fees = "invalid custody fees or challenge charge";
constexpr auto underwriting_settings_required = "enabled custody needs valuation, refill and bounded underwriting periods";
constexpr auto drain_refill_required = "drain mode requires a refilling withdrawal bucket";
constexpr auto withdrawal_outside_limits = "withdrawal is outside the custody limits";
constexpr auto fee_at_least_gross = "withdrawal fee must be less than gross";
constexpr auto insufficient_balance = "insufficient custody balance";
constexpr auto wrong_outpost = "custody outpost differs from the admitted deployment";
constexpr auto desyndication_identifiers_exhausted = "custody desyndication ids exhausted";
constexpr auto unknown_registry_binding = "unknown custody registry binding";
constexpr auto invalid_registry_binding = "registry binding is not an active token custody candidate";
constexpr auto mint_already_bound = "mint is already bound to another pair";
constexpr auto revision_unavailable = "custody config revision unavailable";
constexpr auto policy_below_floor = "custody policy is below the immutable admission floor";
constexpr auto wrong_outpost_incident = "custody outpost incident does not match";
constexpr auto bond_unavailable = "custody underwriting contract has no code";
constexpr auto bond_effect_missing = "custody underwriting action was not applied";
constexpr auto bond_confirmation_sender = "custody bond confirmation requires a self inline action";
constexpr auto unrefundable_depositor = "custody receipt has no valid refund recipient or amount";
constexpr auto missing_bond_request = "custody: durable underwriting request is missing";
constexpr auto cap_below_obligations = "custody cap is below current obligations";
constexpr auto malformed_attestation = "custody: undecodable attestation opened a source chain hold";
constexpr auto chain_held = "custody source chain is held";
constexpr auto invalid_event_sender = "custody events must be sent inline by sysio.msgch";
constexpr auto invalid_work_limit = "invalid custody work limit";
constexpr auto incident_unreconciled = "custody incident has not reconciled";
constexpr auto invalid_shipment_sender = "custody shipment must be sent inline by sysio.msgch";
constexpr auto unknown_deposit = "unknown custody deposit";
constexpr auto deposit_not_challengeable = "custody deposit cannot be challenged";
constexpr auto deposit_not_bonded = "custody deposit is not fully bonded";
constexpr auto liqsol_unavailable = "LIQSOL is unavailable";
constexpr auto challenge_charge_out_of_range = "custody challenge charge is outside the asset range";
constexpr auto ruling_waits_for_crank = "custody deposit ruling belongs to crank";
constexpr auto no_linked_wallet = "holder has no linked wallet on the custody chain";
constexpr auto sweep_requires_linked_account = "sweep requires the account custody releases to for this wallet";
constexpr auto invalid_transfer_recipient = "invalid custody transfer recipient";
constexpr auto invalid_transfer = "invalid custody transfer";
constexpr auto withdrawal_fee_over_cap = "withdrawal exceeds maximum custody fee";
constexpr auto withdrawal_bucket_exhausted = "custody withdrawal bucket is exhausted";
constexpr auto refund_requires_depositor = "refund requires the original depositor";
constexpr auto no_refundable_hold = "deposit has no refundable hold";
constexpr auto resolve_bond_before_refund = "resolve custody underwriting before requesting refund";
constexpr auto unknown_desyndication = "unknown custody desyndication";
constexpr auto desyndication_not_cancellable = "custody desyndication is not eligible for cancellation";
constexpr auto invalid_risk_tier = "custody risk tier must be strict or issuer-risk";
constexpr auto evm_requires_issuer_risk = "EVM custody pairs must be issuer-risk";
constexpr auto screening_requires_issuer_risk = "custody screening applies only to issuer-risk pairs";
constexpr auto risk_tier_changed = "custody risk tier and screening are fixed by the first applied revision";
constexpr auto address_screened = "custody address is screened";
constexpr auto invalid_screened_address =
   "screened address must be a WIRE account, a 32-byte SVM key or a 20-byte EVM address";
constexpr auto already_screened = "address is already screened";
constexpr auto not_screened = "address is not screened";
constexpr auto empty_screen_list = "screen list is empty";
} // namespace diagnostic

/// Raw public key of TokenkegQfeZyiNwAJbNbGKPFXCWuBvf9Ss623VQ5DA.
constexpr std::array<uint8_t, svm_address_size> classic_program{
   0x06, 0xdd, 0xf6, 0xe1, 0xd7, 0x65, 0xa1, 0x93, 0xd9, 0xcb, 0xe1, 0x46, 0xce, 0xeb, 0x79, 0xac,
   0x1c, 0xb4, 0x85, 0xed, 0x5f, 0x5b, 0x37, 0x91, 0x3a, 0x8c, 0xf5, 0x85, 0x7e, 0xff, 0x00, 0xa9};
/// Raw public key of the native wrapped SOL mint.
constexpr std::array<uint8_t, svm_address_size> wrapped_sol{
   0x06, 0x9b, 0x88, 0x57, 0xfe, 0xab, 0x81, 0x84, 0xfb, 0x68, 0x7f, 0x63, 0x46, 0x18, 0xc0, 0x35,
   0xda, 0xc4, 0x39, 0xdc, 0x1a, 0xeb, 0x3b, 0x55, 0x98, 0xa0, 0xf0, 0x00, 0x00, 0x00, 0x00, 0x01};

/// Build an active permission, used with the contract's code authority.
permission_level active(name actor) { return {actor, active_permission}; }

/// Convert a SHA-256 to protobuf bytes in digest order.
std::vector<char> digest_bytes(const checksum256& digest) {
   const auto bytes = digest.extract_as_byte_array();
   return {bytes.begin(), bytes.end()};
}

/// Encode the exact attestation bytes that the depot will queue.
template<typename Message>
std::vector<char> encode(const Message& message) {
   std::vector<char> data;
   auto output = zpp::bits::out{data, zpp::bits::no_size{}};
   check(output(message) == zpp::bits::errc{}, diagnostic::encoding_failed);
   return data;
}

/// Ordinary origins stop at the high-water mark, leaving room for incident evidence.
bool can_reserve(const ledger::config_row& config, const ledger::stat_row& stat, uint32_t slots) {
   return stat.receipt_count <= config.receipt_limit - emergency_slots - slots;
}

/// Bound the number of simultaneously open deposits using the source policy's admission limits.
bool deposit_budget_fits(const ledger::policy& settings, uint64_t minimum_deposit, uint32_t receipt_limit) {
   if (settings.mode == TOKEN_ADMISSION_UNSPECIFIED) return true;
   const auto maximum_deposits = (settings.position_cap - 1) / minimum_deposit + 1;
   return maximum_deposits <= receipt_limit / deposit_slots;
}

/// Capture the governance-set window at the time evidence becomes eligible for retention.
uint64_t audit_deadline(const ledger::config_row& config) {
   return uint64_t{current_time_point().sec_since_epoch()} + config.audit_seconds;
}

/// Scan one pair's table in key order, bounding visits even when rows cannot be pruned.
template<typename Table, typename Predicate>
uint32_t prune_rows(Table table, key pair, ledger::receipt_key from, uint32_t limit, Predicate&& eligible) {
   uint32_t removed = 0;
   auto next = table.lower_bound(from);
   for (uint32_t count = 0; count < limit && next != table.end() && next->key.matches(pair); ++count) {
      if (eligible(*next)) {
         next = table.erase(std::move(next));
         ++removed;
      } else {
         ++next;
      }
   }
   return removed;
}

/// Submit one message through the shared outbound queue.
void queue(name self, uint64_t chain, AttestationType type, const std::vector<char>& data) {
   action(active(self), msgch_account, queue_action, std::make_tuple(chain, type, data)).send();
}

/// Derive the composite key for a pair-local receipt.
ledger::receipt_key receipt(key pair, uint64_t id) { return {pair.chain_code, pair.token_code, id}; }

/// Load active settings for a signed ledger action.
ledger::config_row current_config(name self, key pair) {
   auto config = ledger::configs(self).get(pair, unavailable_pair.data());
   check(config.revision != 0, unavailable_pair.data());
   return config;
}

/// Whether undecodable envelope content is holding all custody pairs on the source chain.
bool chain_is_held(name self, uint64_t chain) {
   return ledger::chain_holds(self).try_get({chain}).has_value();
}

/// Guard custody value movement against the cord and chain or pair holds.
void assert_clear(name self, key pair, const ledger::stat_row& stat) {
   andon::check_clear(andon::ANDON_ACCOUNT);
   check(!stat.incident, diagnostic::incident_unresolved);
   check(!chain_is_held(self, pair.chain_code), diagnostic::chain_held);
}

/// Whether two registry texts name one deployment. `sysio.chains` accepts an EVM address in any letter case, so EVM
/// texts are compared by the bytes they decode to.
bool same_outpost(ChainKind kind, const std::string& registered, const std::string& pinned) {
   if (kind != evm_kind) return !registered.empty() && registered == pinned;
   const auto address = opp::evm_address_from_hex(registered);
   return address && address == opp::evm_address_from_hex(pinned);
}

/// Bind all messages to the original deployment in the chain registry.
bool matches_outpost(const ledger::config_row& config) {
   const auto route = chains::chains_t(chains_account).try_get({slug_name{config.pair.chain_code}});
   return route && route->active && !route->is_depot && route->kind == config.chain_kind &&
          same_outpost(config.chain_kind, route->outpost.opp_addr, config.outpost);
}

/// The registered kind of a token that custody on this chain holds.
opp::types::TokenKind custody_token_kind(ChainKind kind) {
   return kind == evm_kind ? opp::types::TOKEN_KIND_ERC20 : opp::types::TOKEN_KIND_SPL;
}

/// Look up the live registry binding and verify it agrees with the immutable custody identity.
bool valid_route(const ledger::config_row& config) {
   const slug_name chain{config.pair.chain_code};
   const slug_name token{config.pair.token_code};
   const auto registered = tokens::tokens_t(tokens_account).try_get({token});
   const auto binding = tokens::chaintokens_t(tokens_account).try_get({chain, token});
   return matches_outpost(config) &&
          registered && registered->active && registered->kind == custody_token_kind(config.chain_kind) &&
          registered->precision == config.decimals &&
          (registered->address.kind != config.chain_kind || registered->address.address.empty() ||
           registered->address.address == config.mint) &&
          binding && binding->active && !binding->is_native && binding->contract_addr == config.mint;
}

/// Validate complete governance settings, including the ability to redeem in drain mode.
void assert_policy(const ledger::policy& settings) {
   check(settings.mode == TOKEN_ADMISSION_ENABLED || settings.mode == TOKEN_ADMISSION_DRAIN,
         diagnostic::invalid_admission);
   check(settings.risk_tier == TOKEN_RISK_TIER_STRICT || settings.risk_tier == TOKEN_RISK_TIER_ISSUER_RISK,
         diagnostic::invalid_risk_tier);
   check(!settings.screening || settings.risk_tier == TOKEN_RISK_TIER_ISSUER_RISK,
         diagnostic::screening_requires_issuer_risk);
   check(settings.min_deposit > 0 && settings.max_deposit >= settings.min_deposit &&
         settings.position_cap >= settings.max_deposit && settings.position_cap <= amount_max,
         diagnostic::invalid_deposit_limits);
   check(settings.intake_burst >= settings.max_deposit && settings.intake_burst <= amount_max &&
         settings.intake_refill <= settings.intake_burst &&
         settings.min_withdrawal > 0 && settings.withdrawal_burst >= settings.min_withdrawal &&
         settings.withdrawal_burst <= amount_max && settings.withdrawal_refill <= settings.withdrawal_burst,
         diagnostic::invalid_bucket_limits);
   check(settings.deposit_fee_bps <= basis_points && settings.withdrawal_fee_bps <= basis_points &&
         settings.withdrawal_flat_fee <= amount_max && settings.challenge_extra <= amount_max,
         diagnostic::invalid_fees);
   check(settings.mode == TOKEN_ADMISSION_DRAIN ||
         (settings.liqsol_per_token > 0 && settings.intake_refill > 0 && settings.challenge_window_sec > 0 &&
          settings.underwriting_timeout_sec >= settings.challenge_window_sec),
         diagnostic::underwriting_settings_required);
   check(settings.mode != TOKEN_ADMISSION_DRAIN || settings.withdrawal_refill > 0,
         diagnostic::drain_refill_required);
}

/// Percentage fees always round down.
uint64_t percentage_fee(uint64_t gross, uint32_t rate) {
   return static_cast<uint64_t>(uint128_t{gross} * rate / basis_points);
}

/// The quote path and debit path share their range and fee arithmetic.
ledger::withdrawal_quote calculate_withdrawal(const ledger::policy& settings, uint64_t gross) {
   const bool drain = settings.mode == TOKEN_ADMISSION_DRAIN;
   check(gross >= (drain ? drain_minimum_withdrawal : settings.min_withdrawal) && gross <= settings.withdrawal_burst,
         diagnostic::withdrawal_outside_limits);
   const uint64_t fee = drain ? 0 : percentage_fee(gross, settings.withdrawal_fee_bps) + settings.withdrawal_flat_fee;
   check(fee < gross, diagnostic::fee_at_least_gross);
   return {fee, gross - fee};
}

/// Credit a row without replacing the RAM payer of an existing balance.
template<typename Table, typename Key>
void credit(Table table, const Key& key, uint64_t amount, name payer) {
   if (amount == 0) return;
   auto row = table.try_get(key);
   if (row) {
      row->amount += amount;
      table.set(same_payer, key, *row);
   } else {
      table.emplace(payer, key, [&](auto& balance) { balance.amount = amount; });
   }
}

/// Move out spendable units, deleting an empty row.
void debit(name self, ledger::account_key key, uint64_t amount) {
   ledger::accounts accounts(self);
   auto row = accounts.try_get(key);
   check(row && amount <= row->amount, diagnostic::insufficient_balance);
   row->amount -= amount;
   if (row->amount == 0) accounts.erase(key);
   else accounts.set(same_payer, key, *row);
}

/// Update and spend a pair-local token bucket only when it can cover the whole charge.
bool spend(name self, key pair, direction side, uint64_t burst, uint64_t refill, uint64_t cost) {
   ledger::buckets buckets(self);
   auto row = buckets.try_get(pair).value_or(ledger::bucket_row{});
   auto& bucket = side == direction::INTAKE ? row.intake : row.withdrawal;
   const uint64_t now = current_time_point().sec_since_epoch();
   if (bucket.last_refill == 0) bucket = {burst, now};
   bucket.level = opp::custody::refill_bucket(bucket.level, burst, refill, now - bucket.last_refill);
   if (cost > bucket.level) return false;
   bucket.level -= cost;
   bucket.last_refill = now;
   buckets.set(governance, pair, row);
   return true;
}

/// Pull the global Andon cord through the custody-specific action.
void pull_cord(name self, incident reason) {
   if (andon::pulled(andon::ANDON_ACCOUNT)) return;
   action(active(self), andon::ANDON_ACCOUNT, andon::TOKEN_CUSTODY_PULL,
          std::make_tuple(std::string{andon_reason_prefix} + std::string{magic_enum::enum_name(reason)})).send();
}

/// An issuer freeze of an issuer-risk pair's vault is the issuer's action, not a fault of custody: the pair
/// incident isolates it. Every other cause, on every tier, points at custody and stops all custody.
bool pulls_cord(const ledger::config_row& config, incident cause) {
   return !(cause == incident::VAULT_FROZEN_REPORTED && config.risk_tier == TOKEN_RISK_TIER_ISSUER_RISK);
}

/// Record the first evidence per cause and advance the freshness floor on later adverse evidence.
void record_incident(name self, const ledger::config_row& config, ledger::stat_row& stat,
                     ledger::incident_row& report, const ledger::incident_evidence& evidence,
                     std::optional<uint64_t> proof_floor = std::nullopt) {
   if (!stat.incident) report.opened_at = stat.event_sequence;
   stat.incident = true;
   if (proof_floor) {
      report.requires_solvency_proof = true;
      report.proof_required_after = std::max(report.proof_required_after, *proof_floor);
   }
   if (std::none_of(report.causes.begin(), report.causes.end(),
                    [&](const auto& prior) { return prior.cause == evidence.cause; })) {
      report.causes.push_back(evidence);
   }
   if (pulls_cord(config, evidence.cause)) pull_cord(self, evidence.cause);
}

/// Close a deposit's retained event evidence at the same time as the receipt.
void close_deposit_evidence(name self, const ledger::deposit_row& deposit) {
   ledger::inbox events(self);
   if (auto event = events.try_get(deposit.key)) {
      event->audit_until = deposit.audit_until;
      events.set(same_payer, event->key, *event);
   }
}

/// Remove a deposit from the release order while preserving its original refund claim.
void mark_refund_due(name self, ledger::deposit_row& deposit) {
   if (deposit.state == state::HELD) ledger::work(self).erase(deposit.key);
   deposit.state = state::REFUND_DUE;
   ledger::refund_work(self).set(governance, deposit.key, {deposit.key});
}

/// Serialize the statement in chain, token, sequence, signer, gross, evidence order.
std::vector<char> statement(const ledger::deposit_row& deposit) {
   return pack(std::make_tuple(deposit.key.chain_code, deposit.key.token_code, deposit.key.id,
                              deposit.depositor, deposit.gross, deposit.envelope_digest));
}

/// Locate a durable request by its statement, or by its once-observed ID.
std::optional<bond::request_row> find_request(name self, const ledger::deposit_row& deposit) {
   if (deposit.request_id != 0) return bond::requests_t(bond_account).try_get({deposit.request_id});
   return bond::find_request(bond_account, self, deposit_schema, statement(deposit));
}

/// Queue a postcondition after the preceding inline bond actions run.
void confirm_bond(name self, ledger::receipt_key key, ledger::bond_effect effect) {
   action(active(self), self, confirm_bond_action, std::make_tuple(key, effect)).send();
}

/// Calculate the ceiling of 1.5 times the SOL value and round up to the bond increment.
std::optional<uint64_t> coverage(uint32_t decimals, const ledger::deposit_row& deposit, uint64_t increment) {
   uint64_t scale = basis_points;
   for (uint32_t decimal = 0; decimal < decimals; ++decimal) scale *= bond::DECIMAL_BASE;
   const auto numerator = uint128_t{deposit.gross} * deposit.liqsol_per_token;
   // If multiplication by the rate would overflow, the quotient is already past the asset bound.
   if (numerator > uint128_t{amount_max} * scale / underwriting_bps) return std::nullopt;
   const auto covered = (numerator * underwriting_bps + scale - 1) / scale;
   return opp::custody::round_up_to(covered, increment);
}

/// Distinguish unavailable infrastructure from an amount that can never be bonded.
enum class underwriting_result { REQUESTED, RETRY, COVERAGE_OUT_OF_RANGE };

/// Ask for underwriting only after shared sysio.bond preflight succeeds.
underwriting_result request_underwriting(name self, uint32_t decimals, ledger::deposit_row& deposit) {
   const auto token = opp::custody::resolve_depot_native_token(bond::LIQ_ACCOUNT, bond::TOKEN_ACCOUNT, liqsol_code);
   const auto increment = token ? bond::increment_of(token->sym) : std::nullopt;
   if (!increment || !opp::has_code(bond_account)) return underwriting_result::RETRY;
   const auto covered = coverage(decimals, deposit, *increment);
   if (!covered) {
      print(held_amount_out_of_range.data());
      return underwriting_result::COVERAGE_OUT_OF_RANGE;
   }
   auto body = statement(deposit);
   constexpr uint64_t bounty = 0;
   const auto refusal = bond::request_refusal(bond_account, self, deposit_schema, body, liqsol_code, *covered,
                                              bounty, deposit.challenge_window_sec);
   if (!refusal.empty()) {
      print(refusal.data());
      return underwriting_result::RETRY;
   }
   action(active(self), bond_account, request_action,
          std::make_tuple(self, deposit_schema, std::move(body), liqsol_code, *covered, bounty,
                          deposit.challenge_window_sec)).send();
   deposit.requested = true;
   confirm_bond(self, deposit.key, ledger::bond_effect::REQUESTED);
   return underwriting_result::REQUESTED;
}

/// Acknowledge a terminal request. Callers verify the effect before the transaction commits.
void acknowledge(name self, uint64_t id) {
   check(opp::has_code(bond_account), diagnostic::bond_unavailable);
   action(active(self), bond_account, acknowledge_action, std::make_tuple(id)).send();
}

/// Withdraw an OPEN request or acknowledge a previously resolved one before making a refund payable.
void settle_refund_bond(name self, ledger::receipt_key key, const bond::request_row& request) {
   check(opp::has_code(bond_account), diagnostic::bond_unavailable);
   const bool withdrawing = request.state == bond_state::OPEN;
   if (withdrawing)
      action(active(self), bond_account, withdraw_request_action, std::make_tuple(request.id)).send();
   acknowledge(self, request.id);
   confirm_bond(self, key, withdrawing ? ledger::bond_effect::WITHDRAWAL_CONFIRMED : ledger::bond_effect::REFUND_READY);
}

/// Collect and record an INVALID request's forfeit, including claims already pulled on our behalf.
void collect_forfeit(name self, ledger::stat_row& stat, ledger::deposit_row& deposit,
                     const bond::request_row& request) {
   check(opp::has_code(bond_account), diagnostic::bond_unavailable);
   if (request.forfeit_pending > 0) {
      opp::require_token_code(bond::LIQ_ACCOUNT);
      action(active(self), bond_account, claim_action, std::make_tuple(request.id, self)).send();
   }
   stat.forfeited_liqsol += request.bonded;
   ledger::forfeits(self).set(governance, deposit.key, {request.id, request.bonded});
   deposit.request_id = request.id;
   deposit.bond_settled = true;
   acknowledge(self, request.id);
   confirm_bond(self, deposit.key, ledger::bond_effect::FORFEIT_CLAIMED);
}

/// Allocate the next pair ID and enqueue bytes before returning a new desyndication receipt.
void create_desyndication(name self, const ledger::config_row& config, ledger::stat_row& stat,
                   ledger::return_row row) {
   check(matches_outpost(config), diagnostic::wrong_outpost);
   check(stat.desyndication_id != last_identifier, diagnostic::desyndication_identifiers_exhausted);
   if (row.purpose == DESYNDICATE_TOKEN_PURPOSE_REFUND) {
      const auto deposit = ledger::deposits(self).try_get(receipt(config.pair, row.deposit_sequence));
      check(deposit && valid_wallet(config.chain_kind, deposit->depositor) && row.recipient == deposit->depositor,
            diagnostic::unrefundable_depositor);
   }
   if (row.purpose == DESYNDICATE_TOKEN_PURPOSE_WITHDRAWAL) {
      check(can_reserve(config, stat, desyndication_slots), diagnostic::receipt_budget_full);
      stat.receipt_count += desyndication_slots;
   }
   row.key = receipt(config.pair, ++stat.desyndication_id);
   row.revision = config.revision;
   row.created_epoch = epoch::current_epoch_index(config.pair.chain_code);
   DesyndicateToken message;
   message.chain_code = config.pair.chain_code;
   message.mint = typed_address(config.chain_kind, config.mint);
   message.decimals = config.decimals;
   message.desyndication_id = row.key.id;
   message.revision = row.revision;
   message.purpose = row.purpose;
   message.recipient = typed_address(config.chain_kind, row.recipient);
   message.net.token_code = config.pair.token_code;
   message.net.amount = static_cast<int64_t>(row.net);
   message.deposit_sequence = row.deposit_sequence;
   message.issued_supply = stat.issued;
   auto data = encode(message);
   row.digest = sha256(data.data(), data.size());
   ledger::returns(self).set(governance, row.key, row);
   queue(self, config.pair.chain_code, ATTESTATION_TYPE_DESYNDICATE_TOKEN, data);
}

/// Convert native key bytes to the checksum layout used as a parked balance key.
checksum256 parked_digest(const std::vector<char>& address) { return sha256(address.data(), address.size()); }

/// Whether a screened address is well formed: exactly one of a WIRE account, a 32-byte SVM key or a
/// 20-byte EVM address.
bool valid_screened(const ledger::screened_address& address) {
   if (address.kind == ChainKind::CHAIN_KIND_WIRE) return address.account.value != 0 && address.address.empty();
   return address.account.value == 0 && valid_address(address.kind, address.address);
}

/// Table key of a screened address.
ledger::screened_key screened_key_of(const ledger::screened_address& address) {
   const auto bytes = pack(address);
   return {sha256(bytes.data(), bytes.size())};
}

/// Whether the address is listed. Unscreened pairs never call this.
bool listed(name self, const ledger::screened_address& address) {
   return ledger::screened(self).try_get(screened_key_of(address)).has_value();
}

/// Whether a WIRE account is listed.
bool listed_account(name self, name account) {
   return listed(self, {.kind = ChainKind::CHAIN_KIND_WIRE, .account = account});
}

/// The address the screened list names a wallet by: a Solana key itself, or the address of an Ethereum key. Empty when
/// the key is not a wallet of the chain. An Ethereum key costs a point decompression.
std::optional<std::vector<char>> wallet_address(ChainKind kind, const std::vector<char>& key) {
   if (kind == evm_kind) return opp::secp256k1::evm_address_from_compressed_key(key.data(), key.size());
   return valid_wallet(kind, key) ? std::optional{key} : std::nullopt;
}

/// Whether a wallet is listed by its resolved address. A key with no address counts as listed: it cannot be cleared.
bool listed_wallet(name self, ChainKind kind, const std::optional<std::vector<char>>& address) {
   return !address || listed(self, {.kind = kind, .address = *address});
}

/// Whether a party known by its wallet key and that key's resolved address is screened on a screening pair: the wallet
/// is listed, or the key is linked to an existing WIRE account that is listed.
bool is_screened_party(name self, const ledger::config_row& config, const std::vector<char>& key,
                       const std::optional<std::vector<char>>& address) {
   if (!config.screening) return false;
   if (listed_wallet(self, config.chain_kind, address)) return true;
   const auto account = authex::linked_account(authex_account, config.chain_kind, key);
   return account.value != 0 && is_account(account) && listed_account(self, account);
}

/// Whether a party known by its wallet key alone is screened on a screening pair.
bool is_screened_party(name self, const ledger::config_row& config, const std::vector<char>& key) {
   return config.screening && is_screened_party(self, config, key, wallet_address(config.chain_kind, key));
}

/// Whether a party known by its WIRE account is screened on a screening pair: the account is listed, or the
/// key it has linked on the pair's chain is listed.
bool is_screened_party(name self, const ledger::config_row& config, name account) {
   if (!config.screening) return false;
   if (listed_account(self, account)) return true;
   const auto key = authex::linked_pubkey(authex_account, account, config.chain_kind);
   return key.has_value() && listed_wallet(self, config.chain_kind, wallet_address(config.chain_kind, *key));
}

} // namespace

checksum256 cust::config_row::by_mint() const {
   const auto bytes = pack(std::make_tuple(pair.chain_code, mint));
   return sha256(bytes.data(), bytes.size());
}

void cust::setconfig(slug_name chain_code, slug_name token_code, policy settings,
                           uint64_t clear_incident_sequence) {
   require_auth(governance);
   assert_policy(settings);
   const auto self = get_self();
   const key pair{chain_code.value, token_code.value};
   configs table(self);
   auto config = table.try_get(pair);
   const auto route = chains::chains_t(chains_account).try_get({chain_code});
   const auto token = tokens::tokens_t(tokens_account).try_get({token_code});
   const auto binding = tokens::chaintokens_t(tokens_account).try_get({chain_code, token_code});
   check(route && token && binding, diagnostic::unknown_registry_binding);
   if (!config) {
      config = config_row{.pair = pair, .chain_kind = route->kind, .mint = binding->contract_addr,
                          .outpost = route->outpost.opp_addr, .decimals = token->precision,
                          .minimum_deposit = settings.min_deposit, .minimum_withdrawal = settings.min_withdrawal};
   }
   const std::vector<char> excluded_mint(wrapped_sol.begin(), wrapped_sol.end());
   check(valid_address(config->chain_kind, config->mint) && config->mint != excluded_mint &&
         config->decimals <= max_decimals && valid_route(*config), diagnostic::invalid_registry_binding);
   // Strict means the issuer cannot freeze or inflate the token, which no check of an arbitrary contract can prove.
   check(config->chain_kind != evm_kind || settings.risk_tier == TOKEN_RISK_TIER_ISSUER_RISK,
         diagnostic::evm_requires_issuer_risk);
   const auto index = table.get_index<mint_index>();
   const auto alias = index.find(config->by_mint());
   check(alias == index.end() || alias->pair.token_code == pair.token_code, diagnostic::mint_already_bound);
   check(config->pending_revision == 0 && config->revision != last_identifier, diagnostic::revision_unavailable);
   check(config->revision == 0 ||
         (settings.risk_tier == config->risk_tier && settings.screening == config->screening),
         diagnostic::risk_tier_changed);
   check(settings.min_deposit >= config->minimum_deposit &&
         settings.min_withdrawal >= config->minimum_withdrawal, diagnostic::policy_below_floor);
   stats totals(self);
   auto stat = totals.try_get(pair).value_or(stat_row{});
   const auto incident = incidents(self).try_get(pair);
   check(clear_incident_sequence == 0 || (incident && !incident->outpost_clear_applied &&
         incident->outpost_incident_sequence == clear_incident_sequence &&
         stat.event_sequence >= incident->retained_high), diagnostic::wrong_outpost_incident);
   check(settings.position_cap >= stat.accounted(), diagnostic::cap_below_obligations);
   check(deposit_budget_fits(settings, config->minimum_deposit, config->receipt_limit), diagnostic::invalid_deposit_limits);
   check(settings.mode == TOKEN_ADMISSION_DRAIN || clear_incident_sequence != 0 ||
         can_reserve(*config, stat, config_slots), diagnostic::receipt_budget_full);
   stat.receipt_count += config_slots;

   TokenConfig message;
   message.chain_code = pair.chain_code;
   message.token_code = pair.token_code;
   message.mint = typed_address(config->chain_kind, config->mint);
   if (config->chain_kind == svm_kind) message.token_program.assign(classic_program.begin(), classic_program.end());
   message.decimals = config->decimals;
   message.revision = config->revision + 1;
   message.admission = settings.mode;
   message.min_deposit = settings.min_deposit;
   message.max_deposit = settings.max_deposit;
   message.position_cap = settings.position_cap;
   message.deposit_fee_bps = settings.deposit_fee_bps;
   message.clear_incident_sequence = clear_incident_sequence;
   message.risk_tier = settings.risk_tier;
   message.screening = settings.screening;
   const auto data = encode(message);
   config->pending_revision = message.revision;
   config->pending = settings;
   config->pending_digest = sha256(data.data(), data.size());
   config->clear_incident_sequence = clear_incident_sequence;
   table.set(governance, pair, *config);
   totals.set(governance, pair, stat);
   queue(self, pair.chain_code, ATTESTATION_TYPE_TOKEN_CONFIG, data);
}

void cust::setaudit(slug_name chain_code, slug_name token_code, uint32_t receipt_limit, uint32_t audit_seconds) {
   require_auth(governance);
   const auto self = get_self();
   const key pair{chain_code.value, token_code.value};
   configs table(self);
   auto config = table.get(pair, unavailable_pair.data());
   const auto stat = stats(self).get(pair);
   check(audit_seconds > 0 && receipt_limit >= minimum_receipt_limit && receipt_limit <= maximum_receipt_limit &&
         receipt_limit >= stat.receipt_count && deposit_budget_fits(config.current, config.minimum_deposit, receipt_limit) &&
         deposit_budget_fits(config.pending, config.minimum_deposit, receipt_limit), diagnostic::invalid_audit);
   config.receipt_limit = receipt_limit;
   config.audit_seconds = audit_seconds;
   table.set(same_payer, pair, config);
}

void cust::prune(slug_name chain_code, slug_name token_code, uint64_t event_from,
                  uint64_t deposit_from, uint64_t desyndication_from, uint32_t limit) {
   check(limit > 0 && limit <= maximum_work, diagnostic::invalid_work_limit);
   const auto self = get_self();
   const key pair{chain_code.value, token_code.value};
   stats totals(self);
   auto stat = totals.get(pair, unavailable_pair.data());
   const auto now = uint64_t{current_time_point().sec_since_epoch()};
   incident_audits completed(self);
   stat.receipt_count -= prune_rows(inbox(self), pair, receipt(pair, event_from), limit, [&](const inbox_row& row) {
      if (row.incident_group == 0) return row.audit_until != 0 && row.audit_until <= now;
      const auto group = receipt(pair, row.incident_group);
      auto closure = completed.try_get(group);
      if (!closure || closure->audit_until > now) return false;
      if (--closure->remaining == 0) completed.erase(group);
      else completed.set(same_payer, group, *closure);
      return true;
   });
   stat.receipt_count -= prune_rows(deposits(self), pair, receipt(pair, deposit_from), limit,
      [&](const deposit_row& row) {
         if (row.audit_until == 0 || row.audit_until > now || (row.requested && !row.bond_settled)) return false;
         forfeits awards(self);
         if (awards.try_get(row.key)) awards.erase(row.key);
         return true;
      });
   stat.receipt_count -= prune_rows(returns(self), pair, receipt(pair, desyndication_from), limit, [&](const return_row& row) {
      return row.audit_until != 0 && row.audit_until <= now && !row.credit_pending;
   });
   totals.set(same_payer, pair, stat);
}

void cust::recredit(slug_name chain_code, slug_name token_code, uint64_t desyndication_id) {
   const auto self = get_self();
   const key pair{chain_code.value, token_code.value};
   stats totals(self);
   auto stat = totals.get(pair, unavailable_pair.data());
   assert_clear(self, pair, stat);
   returns desyndications(self);
   const auto desyndication_key = receipt(pair, desyndication_id);
   auto desyndication = desyndications.get(desyndication_key, diagnostic::unknown_desyndication);
   if (!desyndication.credit_pending) return;
   credit(accounts(self), account_key{pair, desyndication.holder}, desyndication.net, governance);
   stat.withheld_cancellations -= desyndication.net;
   stat.issued += desyndication.net;
   desyndication.credit_pending = false;
   desyndications.set(same_payer, desyndication_key, desyndication);
   totals.set(same_payer, pair, stat);
}

std::optional<cust::pair_key> cust::apply_event(uint64_t chain, attestation_type type,
                                                    const std::vector<char>& data, uint32_t epoch,
                                                    const checksum256& digest, bool replaying) {
   // Authenticated content cannot abort evalcons. Every attributable next event is consumed
   // even if its shape, provenance, or effect disagrees with the depot.
   const auto self = get_self();
   std::optional<pair_key> consumed;
   const bool decoded = visit_inbound(type, data, [&](const auto& message) {
      using message_type = std::decay_t<decltype(message)>;
      constexpr bool is_incident = std::is_same_v<message_type, TokenCustodyIncident>;
      const key pair{chain, token_of(message)};
      configs configurations(self);
      auto config = configurations.try_get(pair);
      if (!config || message.chain_code != chain || message.event_sequence == 0 ||
          !same_mint(message.mint, config->chain_kind, config->mint) || !matches_outpost(*config)) {
         print(diagnostic::inbound_identity_mismatch);
         return;
      }

      stats totals(self);
      const auto previous = totals.try_get(pair);
      auto stat = previous.value_or(stat_row{});
      incidents incident_table(self);
      auto episode = incident_table.try_get(pair).value_or(incident_row{});
      inbox events(self);
      const auto event_key = receipt(pair, message.event_sequence);
      const auto expected = opp::safe::add_sat_u64(stat.event_sequence, 1);
      const auto content_digest = sha256(data.data(), data.size());
      auto prior = events.try_get(event_key);
      inbox_row event = prior.value_or(inbox_row{event_key, type, content_digest, epoch, digest});
      bool observed = true;
      if constexpr (is_incident) observed = message.vault_balance_observed;
      // An Ethereum outpost that could not read the token reports no vault, and so no balance.
      if constexpr (std::is_same_v<message_type, TokenConfigResult>)
         observed = config->chain_kind != evm_kind || !message.vault.empty();
      const uint64_t liability = message.liability;
      const uint64_t balance = message.vault_balance;
      const auto evidence = [&](incident cause, uint32_t evidence_epoch, const checksum256& envelope) {
         incident_evidence result{cause, expected, message.event_sequence, stat.accounted(), liability,
                                  balance, observed, evidence_epoch, envelope, content_digest};
         if constexpr (requires { message.vault; }) result.vault = message.vault;
         if constexpr (requires { message.desyndication_id; }) {
            result.desyndication_id = message.desyndication_id;
            if (const auto desyndication = returns(self).try_get(receipt(pair, message.desyndication_id))) {
               result.desyndication_known = true;
               result.observed_desyndication_status = desyndication->status;
               result.desyndication_sent_epoch = desyndication->sent_epoch;
            }
         }
         return result;
      };
      const auto diagnose_repeat = [&](bool conflicting) {
         replay_diagnostics(self).set(governance, pair, {message.event_sequence, type, epoch, digest, content_digest,
                                                       prior ? prior->content_digest : checksum256{}, conflicting});
      };

      if (prior && (prior->type != type || prior->content_digest != content_digest)) {
         diagnose_repeat(true);
         auto conflict = evidence(incident::CONTRADICTION, epoch, digest);
         conflict.first_content_digest = prior->content_digest;
         record_incident(self, *config, stat, episode, conflict, stat.event_sequence);
         incident_table.set(governance, pair, episode);
         totals.set(governance, pair, stat);
         return;
      }
      // A digest-only record can recover when the same authenticated bytes arrive at the cursor.
      if (message.event_sequence <= stat.event_sequence ||
          (prior && !replaying && (!prior->data.empty() || message.event_sequence != expected))) {
         diagnose_repeat(false);
         return;
      }
      if (message.event_sequence > expected) {
         const bool fits_payload = message.event_sequence - stat.event_sequence <= retention_window;
         if (fits_payload || episode.retained_digests < maximum_retained_digests) {
            if (fits_payload) event.data = data;
            else ++episode.retained_digests;
            events.set(governance, event_key, event);
            ++stat.receipt_count;
         } else {
            episode.overflow_arrivals = opp::safe::add_sat_u64(episode.overflow_arrivals, 1);
         }
         episode.retained_high = std::max(episode.retained_high, uint64_t{message.event_sequence});
         record_incident(self, *config, stat, episode, evidence(incident::SEQUENCE_GAP, epoch, digest));
         incident_table.set(governance, pair, episode);
         totals.set(governance, pair, stat);
         return;
      }

      const bool snapshot_valid = valid_snapshot(config->chain_kind, message);
      bool contradicted = !previous || !snapshot_valid || !valid(config->chain_kind, message);
      bool used_reservation = false;
      bool open_obligation = false;
      const uint64_t deadline = audit_deadline(*config);
      if constexpr (std::is_same_v<message_type, TokenConfigResult>) {
         contradicted |= message.revision != config->pending_revision ||
            message.config_digest != digest_bytes(config->pending_digest) ||
            (!config->vault.empty() && !message.vault.empty() && message.vault != config->vault) ||
            (message.status == TOKEN_CONFIG_STATUS_APPLIED && config->clear_incident_sequence != 0 &&
             (message.vault_balance < message.liability ||
              episode.outpost_incident_sequence != config->clear_incident_sequence));
         if (!contradicted) {
            if (message.status == TOKEN_CONFIG_STATUS_APPLIED) {
               if (config->revision == 0) {
                  config->risk_tier = config->pending.risk_tier;
                  config->screening = config->pending.screening;
               }
               config->revision = message.revision;
               config->current = config->pending;
               if (config->vault.empty()) config->vault = message.vault;
               if (config->clear_incident_sequence != 0 &&
                   episode.outpost_incident_sequence == config->clear_incident_sequence) {
                  episode.outpost_clear_applied = true;
               }
            }
            config->pending_revision = 0;
            config->pending = {};
            config->clear_incident_sequence = 0;
            config->last_status = message.status;
            config->last_refusal = message.refusal;
            configurations.set(governance, pair, *config);
            used_reservation = true;
         }
      } else if constexpr (std::is_same_v<message_type, SyndicateToken>) {
         const uint64_t gross = message.gross.amount > 0 ? uint64_t(message.gross.amount) : 0;
         stat.held += gross;
         const auto& depositor = message.depositor;
         const auto depositor_address = depositor.kind == config->chain_kind
            ? wallet_address(config->chain_kind, depositor.address) : std::nullopt;
         contradicted |= !depositor_address || config->revision == 0 || message.revision != config->revision ||
            message.decimals != config->decimals || message.risk_tier != config->risk_tier ||
            stat.accounted() != message.liability;
         const auto& settings = config->current;
         const auto fee = percentage_fee(gross, settings.deposit_fee_bps);
         const bool eligible = valid_route(*config) && settings.mode == TOKEN_ADMISSION_ENABLED &&
            gross >= settings.min_deposit && gross <= settings.max_deposit &&
            stat.accounted() <= settings.position_cap && fee < gross && fee <= message.max_fee;
         const auto initial_state = contradicted || message.vault_balance < message.liability
            ? state::QUARANTINED
            : is_screened_party(self, *config, depositor.address, depositor_address)
               ? state::SCREENED : (eligible ? state::HELD : state::REFUND_DUE);
         deposits(self).set(governance, event_key, deposit_row{
            .key = event_key,
            .depositor = depositor_address ? depositor.address : std::vector<char>{},
            .gross = gross, .max_fee = message.max_fee,
            .fee = fee, .revision = message.revision, .intake_burst = settings.intake_burst,
            .intake_refill = settings.intake_refill,
            .liqsol_per_token = settings.liqsol_per_token, .challenge_window_sec = settings.challenge_window_sec,
            .underwriting_timeout_sec = settings.underwriting_timeout_sec, .challenge_extra = settings.challenge_extra,
            .epoch = event.epoch,
            .envelope_digest = event.envelope_digest, .state = initial_state});
         if (initial_state == state::HELD) work(self).set(governance, event_key, {event_key});
         if (initial_state == state::REFUND_DUE) refund_work(self).set(governance, event_key, {event_key});
         stat.receipt_count += deposit_slots - 1;
         open_obligation = true;
      } else if constexpr (std::is_same_v<message_type, DesyndicateTokenResult>) {
         returns desyndications(self);
         const auto desyndication_key = receipt(pair, message.desyndication_id);
         auto desyndication = desyndications.try_get(desyndication_key);
         const bool paid = message.status == DESYNDICATE_TOKEN_STATUS_PAID;
         contradicted |= !desyndication || desyndication->sent_epoch == 0 ||
            desyndication->status != DESYNDICATE_TOKEN_STATUS_UNSPECIFIED ||
            message.desyndication_digest != digest_bytes(desyndication->digest) ||
            (paid ? message.paid != desyndication->net : !desyndication->cancellation_requested);
         deposits receipts(self);
         std::optional<deposit_row> deposit;
         if (!contradicted && desyndication->purpose == DESYNDICATE_TOKEN_PURPOSE_REFUND) {
            deposit = receipts.try_get(receipt(pair, desyndication->deposit_sequence));
            // Only an issuer-risk pair ever asks for a refund cancellation (canceldesynd).
            contradicted = (!paid && config->risk_tier != TOKEN_RISK_TIER_ISSUER_RISK) || !deposit ||
               deposit->state != state::REFUND_QUEUED || deposit->gross != desyndication->net ||
               stat.unpaid_refunds < desyndication->net;
         } else if (!contradicted) {
            contradicted = desyndication->purpose != DESYNDICATE_TOKEN_PURPOSE_WITHDRAWAL ||
               stat.unpaid_withdrawals < desyndication->net;
         }
         if (contradicted) {
            if (desyndication && desyndication->contradiction_sequence == 0) {
               desyndication->contradiction_sequence = event_key.id;
               desyndication->contradiction_digest = content_digest;
               desyndications.set(same_payer, desyndication_key, *desyndication);
            }
         } else {
            if (deposit && paid) {
               stat.unpaid_refunds -= desyndication->net;
               deposit->state = state::REFUNDED;
               deposit->audit_until = deadline;
               receipts.set(same_payer, deposit->key, *deposit);
               close_deposit_evidence(self, *deposit);
            } else if (deposit) {
               // The outpost liability is unchanged by a cancellation, so the units return to held.
               // This result consumes the refund-result slot; the reservation stays USED until a re-queue.
               stat.unpaid_refunds -= desyndication->net;
               stat.held += desyndication->net;
               deposit->state = is_screened_party(self, *config, deposit->depositor)
                  ? state::SCREENED : state::REFUND_CANCELLED;
               receipts.set(same_payer, deposit->key, *deposit);
            } else {
               stat.unpaid_withdrawals -= desyndication->net;
               if (!paid) {
                  const bool solvent = stat.accounted() + desyndication->net == message.liability &&
                     message.vault_balance >= message.liability;
                  if (solvent && !stat.incident && !andon::pulled(andon::ANDON_ACCOUNT) &&
                      !chain_is_held(self, pair.chain_code)) {
                     credit(accounts(self), account_key{pair, desyndication->holder}, desyndication->net, governance);
                     stat.issued += desyndication->net;
                  } else {
                     desyndication->credit_pending = true;
                     stat.withheld_cancellations += desyndication->net;
                  }
               }
            }
            desyndication->status = message.status;
            desyndication->result_sequence = event_key.id;
            desyndication->result_epoch = event.epoch;
            desyndication->result_digest = event.envelope_digest;
            desyndication->audit_until = deadline;
            desyndications.set(same_payer, desyndication_key, *desyndication);
            used_reservation = true;
         }
      } else if constexpr (is_incident) {
         using enum TokenCustodyIncidentKind;
         if (episode.audit_group == 0) episode.audit_group = event_key.id;
         ++episode.audit_count;
         event.incident_group = episode.audit_group;
         open_obligation = true;
         if (!episode.outpost_incident_sequence || episode.outpost_clear_applied) {
            episode.outpost_incident_sequence = event_key.id;
            episode.outpost_clear_applied = false;
         } else {
            contradicted = true;
         }
         const auto observation = evidence(incident::CONTRADICTION_REPORTED, event.epoch, event.envelope_digest);
         contradicted |= (!config->vault.empty() && message.vault != config->vault) ||
            (message.kind == TOKEN_CUSTODY_INCIDENT_KIND_CONTRADICTION && message.desyndication_id != 0 &&
             !observation.desyndication_known);
         switch (message.kind) {
            case TOKEN_CUSTODY_INCIDENT_KIND_VAULT_FROZEN:
               record_incident(self, *config, stat, episode,
                               evidence(incident::VAULT_FROZEN_REPORTED, event.epoch, event.envelope_digest), event_key.id);
               break;
            case TOKEN_CUSTODY_INCIDENT_KIND_SHORTFALL:
               record_incident(self, *config, stat, episode,
                               evidence(incident::SHORTFALL_REPORTED, event.epoch, event.envelope_digest), event_key.id);
               break;
            case TOKEN_CUSTODY_INCIDENT_KIND_CONTRADICTION:
               record_incident(self, *config, stat, episode, observation, event_key.id);
               break;
            default: break;
         }
      }

      const auto report = [&](incident cause) {
         record_incident(self, *config, stat, episode, evidence(cause, event.epoch, event.envelope_digest), event_key.id);
      };
      if (contradicted) report(incident::CONTRADICTION);
      if (snapshot_valid && stat.accounted() != liability) report(incident::LIABILITY_MISMATCH);
      if (snapshot_valid && observed && balance < liability) report(incident::SHORTFALL);
      if (!contradicted && observed && stat.accounted() == liability && balance >= liability) {
         stat.solvency_sequence = event_key.id;
      }

      if (!prior && !used_reservation) ++stat.receipt_count;
      if (prior && used_reservation) --stat.receipt_count;
      if (prior && prior->data.empty()) --episode.retained_digests;
      stat.event_sequence = event_key.id;
      if (snapshot_valid) {
         stat.liability = liability;
         stat.vault_balance = balance;
         stat.vault_balance_observed = observed;
      }
      event.status = contradicted ? event_state::CONTRADICTED : event_state::APPLIED;
      event.data.clear();
      event.audit_until = open_obligation ? 0 : deadline;
      events.set(governance, event_key, event);
      if (stat.incident) incident_table.set(governance, pair, episode);
      totals.set(governance, pair, stat);
      consumed = pair;
   });
   if (!decoded) {
      // The accepted envelope authenticates chain, epoch, digest and type. The generated codec
      // did not authenticate a pair or cursor, so record no pair-level state or partial fields.
      // Later decoded messages can expose a gap on the affected pair. LIQ is independent of this hold.
      chain_holds holds(self);
      if (!holds.try_get({chain})) {
         holds.set(governance, {chain}, {epoch, digest, type});
         print(diagnostic::malformed_attestation);
      }
   }
   return consumed;
}

void cust::onevent(uint64_t chain_code, attestation_type type, std::vector<char> data,
                   uint32_t epoch, checksum256 digest) {
   require_auth(msgch_account);
   check(get_sender() == msgch_account, diagnostic::invalid_event_sender);
   if (const auto pair = apply_event(chain_code, type, data, epoch, digest, false)) {
      replay_events(*pair, inline_replay_limit);
   }
}

void cust::replay_events(pair_key pair, uint32_t limit) {
   const auto self = get_self();
   for (uint32_t count = 0; count < limit; ++count) {
      const auto stat = stats(self).try_get(pair);
      if (!stat || stat->event_sequence == last_identifier) return;
      const auto next = inbox(self).try_get(receipt(pair, stat->event_sequence + 1));
      if (!next || next->data.empty() ||
          !apply_event(pair.chain_code, next->type, next->data, next->epoch, next->envelope_digest, true)) return;
   }
}

void cust::replay(slug_name chain_code, slug_name token_code, uint32_t limit) {
   check(limit > 0 && limit <= maximum_work, diagnostic::invalid_work_limit);
   replay_events({chain_code.value, token_code.value}, limit);
}

void cust::clear(slug_name chain_code, slug_name token_code) {
   require_auth(governance);
   const auto self = get_self();
   const key pair{chain_code.value, token_code.value};
   stats totals(self);
   auto stat = totals.get(pair, unavailable_pair.data());
   incidents open_incidents(self);
   const auto episode = open_incidents.try_get(pair);
   if (!episode) return;
   inbox events(self);
   const auto next = events.lower_bound(receipt(pair, opp::safe::add_sat_u64(stat.event_sequence, 1)));
   const bool retained = next != events.end() && next->key.matches(pair) && next->status == event_state::RETAINED;
   check(stat.event_sequence >= episode->retained_high && !retained &&
         (!episode->outpost_incident_sequence || episode->outpost_clear_applied) &&
         episode->invalid_underwriting_count == 0 &&
         (!episode->requires_solvency_proof ||
          stat.solvency_sequence > std::max(episode->opened_at, episode->proof_required_after)),
         diagnostic::incident_unreconciled);
   if (episode->audit_count != 0) {
      const auto config = configs(self).get(pair, unavailable_pair.data());
      incident_audits(self).set(governance, receipt(pair, episode->audit_group),
                               {audit_deadline(config), episode->audit_count});
   }
   open_incidents.erase(pair);
   stat.incident = false;
   totals.set(governance, pair, stat);
}

void cust::clearchain(slug_name chain_code) {
   require_auth(governance);
   chain_holds holds(get_self());
   const chain_hold_key key{chain_code.value};
   if (holds.try_get(key)) holds.erase(key);
}

void cust::retsent(uint64_t chain_code, uint32_t epoch, std::vector<shipment> shipped) {
   require_auth(msgch_account);
   check(get_sender() == msgch_account, diagnostic::invalid_shipment_sender);
   returns desyndications(get_self());
   for (const auto& item : shipped) {
      const receipt_key key{chain_code, item.token_code, item.desyndication_id};
      auto row = desyndications.try_get(key);
      if (!row || row->digest != item.digest || row->sent_epoch != 0) continue;
      row->sent_epoch = epoch;
      desyndications.set(same_payer, key, *row);
   }
}

void cust::confirmbond(receipt_key deposit_key, bond_effect effect) {
   const auto self = get_self();
   require_auth(self);
   check(get_sender() == self, diagnostic::bond_confirmation_sender);
   deposits receipts(self);
   auto deposit = receipts.get(deposit_key, diagnostic::unknown_deposit);
   const auto request = find_request(self, deposit);
   check(request.has_value(), diagnostic::bond_effect_missing);
   switch (effect) {
      case bond_effect::REQUESTED:
         check(request->state == bond_state::OPEN, diagnostic::bond_effect_missing);
         break;
      case bond_effect::CHALLENGED:
         check(request->state == bond_state::HELD, diagnostic::bond_effect_missing);
         break;
      case bond_effect::ACKNOWLEDGED:
         check(request->outcome_acknowledged, diagnostic::bond_effect_missing);
         break;
      case bond_effect::FORFEIT_CLAIMED:
         check(request->state == bond_state::INVALID && request->outcome_acknowledged &&
               bond::settlement_due(bond_account, request->id, self) == 0, diagnostic::bond_effect_missing);
         break;
      case bond_effect::WITHDRAWAL_CONFIRMED:
         check(request->state == bond_state::WITHDRAWN, diagnostic::bond_effect_missing);
         [[fallthrough]];
      case bond_effect::REFUND_READY:
         check(deposit.state == state::HELD && request->outcome_acknowledged &&
               (request->state == bond_state::APPROVED || request->state == bond_state::VALID ||
                request->state == bond_state::WITHDRAWN), diagnostic::bond_effect_missing);
         deposit.request_id = request->id;
         deposit.bond_settled = true;
         mark_refund_due(self, deposit);
         receipts.set(same_payer, deposit.key, deposit);
         break;
   }
}

void cust::crank(slug_name chain_code, slug_name token_code, uint32_t limit) {
   check(limit > 0 && limit <= maximum_work, diagnostic::invalid_work_limit);
   const auto self = get_self();
   const key pair{chain_code.value, token_code.value};
   const auto config = current_config(self, pair);
   stats totals(self);
   auto stat = totals.get(pair);
   work queue_table(self);
   deposits held(self);
   bool cord_pulled = andon::pulled(andon::ANDON_ACCOUNT);
   incidents incident_table(self);
   auto episode = incident_table.try_get(pair).value_or(incident_row{});
   work_cursors cursors(self);
   auto cursor = cursors.try_get(pair).value_or(work_cursor_row{});
   const auto first = receipt(pair, 0);
   const auto now = current_time_point();
   const bool bond_available = opp::has_code(bond_account);
   if (cursor.sequence == last_identifier) cursor.sequence = 0;
   auto next_hold = queue_table.lower_bound(receipt(pair, cursor.sequence + 1));
   if (next_hold == queue_table.end() || !next_hold->key.matches(pair)) next_hold = queue_table.lower_bound(first);
   // Rotate the underwriting scan so an early request cannot starve later ones.
   for (uint32_t count = 0; bond_available && count < limit && next_hold != queue_table.end() && next_hold->key.matches(pair); ++count) {
      auto deposit = held.get(next_hold->key);
      ++next_hold;
      cursor.sequence = deposit.key.id;
      if (!deposit.requested) {
         if (const auto existing = find_request(self, deposit)) {
            deposit.requested = true;
            deposit.request_id = existing->id;
         } else if (request_underwriting(self, config.decimals, deposit) == underwriting_result::COVERAGE_OUT_OF_RANGE) {
            mark_refund_due(self, deposit);
         }
      } else if (const auto request = find_request(self, deposit)) {
         deposit.request_id = request->id;
         switch (request->state) {
            case bond_state::OPEN:
               if (now >= request->created_at + seconds(deposit.underwriting_timeout_sec)) {
                  settle_refund_bond(self, deposit.key, *request);
               }
               break;
            case bond_state::BONDED:
               if (now >= request->bonded_at + seconds(request->window_sec)) {
                  action(active(self), bond_account, approve_action, std::make_tuple(request->id)).send();
               }
               break;
            case bond_state::VALID:
               if (request->bonded < request->covered) {
                  settle_refund_bond(self, deposit.key, *request);
               }
               break;
            case bond_state::WITHDRAWN:
               settle_refund_bond(self, deposit.key, *request);
               break;
            case bond_state::INVALID:
               deposit.state = state::QUARANTINED;
               deposit.invalid_underwriting = true;
               ++episode.invalid_underwriting_count;
               if (!cord_pulled && (request->forfeit_pending == 0 || opp::has_code(bond::LIQ_ACCOUNT)))
                  collect_forfeit(self, stat, deposit, *request);
               record_incident(self, config, stat, episode, incident_evidence{
                  incident::INVALID_UNDERWRITING, stat.event_sequence, deposit.key.id, stat.accounted(), stat.liability,
                  stat.vault_balance, stat.vault_balance_observed, deposit.epoch, deposit.envelope_digest});
               cord_pulled = true;
               queue_table.erase(deposit.key);
               break;
            default: break;
         }
      } else {
         print(diagnostic::missing_bond_request);
         deposit.state = state::QUARANTINED;
         deposit.bond_settled = true;
         record_incident(self, config, stat, episode, incident_evidence{
            incident::CONTRADICTION, stat.event_sequence, deposit.key.id, stat.accounted(), stat.liability,
            stat.vault_balance, stat.vault_balance_observed, deposit.epoch, deposit.envelope_digest}, stat.event_sequence);
         cord_pulled = true;
         queue_table.erase(deposit.key);
      }
      held.set(same_payer, deposit.key, deposit);
   }
   cursors.set(governance, pair, cursor);
   if (stat.incident) incident_table.set(governance, pair, episode);
   const bool frozen = stat.incident || cord_pulled || chain_is_held(self, pair.chain_code);
   if (!frozen && matches_outpost(config)) {
      refund_work refunds(self);
      const auto next = refunds.lower_bound(receipt(pair, 0));
      const bool refund_waiting = next != refunds.end() && next->key.matches(pair);
      if (refund_waiting && is_screened_party(self, config, held.get(next->key).depositor)) {
         // A listed depositor's refund is never queued. Its intent leaves the head of the refund order.
         auto deposit = held.get(next->key);
         deposit.state = state::SCREENED;
         held.set(same_payer, deposit.key, deposit);
         refunds.erase(deposit.key);
      } else if (refund_waiting) {
         const auto outbound_queue = msgch::outqueue_t(msgch_account).try_get({pair.chain_code});
         if (!outbound_queue || outbound_queue->queued < msgch::MAX_QUEUED_ATTESTATIONS) {
            auto deposit = held.get(next->key);
            return_row desyndication{.purpose = DESYNDICATE_TOKEN_PURPOSE_REFUND,
                              .recipient = deposit.depositor, .deposit_sequence = deposit.key.id,
                              .gross = deposit.gross, .net = deposit.gross};
            stat.held -= deposit.gross;
            stat.unpaid_refunds += deposit.gross;
            create_desyndication(self, config, stat, desyndication);
            deposit.state = state::REFUND_QUEUED;
            deposit.refund_reservation = reservation::USED; // The return row and its result take the reservation.
            held.set(same_payer, deposit.key, deposit);
            refunds.erase(deposit.key);
            totals.set(governance, pair, stat);
            // queueout runs inline after this action. One refund cannot overbook the queue.
            return;
         }
      }
   }

   // Release holds in source order. Terminal rows and refund intents are not scanned.
   for (uint32_t count = 0; bond_available && !frozen && count < limit; ++count) {
      const auto next = queue_table.lower_bound(first);
      if (next == queue_table.end() || !next->key.matches(pair)) break;
      auto deposit = held.get(next->key);
      if (!deposit.requested) break;
      const auto request = find_request(self, deposit);
      if (!request || request->bonded != request->covered ||
          (request->state != bond_state::APPROVED && request->state != bond_state::VALID)) break;
      const auto holder = authex::linked_account(authex_account, config.chain_kind, deposit.depositor);
      const bool linked = holder.value != 0 && is_account(holder);
      if (is_screened_party(self, config, deposit.depositor)) {
         // Settle the bond exactly as release does, but keep the units held and the refund reservation.
         deposit.state = state::SCREENED;
         deposit.request_id = request->id;
         deposit.bond_settled = true;
         acknowledge(self, request->id);
         confirm_bond(self, deposit.key, bond_effect::ACKNOWLEDGED);
         held.set(same_payer, deposit.key, deposit);
         queue_table.erase(deposit.key);
         continue;
      }
      const auto burst = std::max(config.current.intake_burst, deposit.intake_burst);
      const auto refill = config.current.intake_refill > 0 ? config.current.intake_refill : deposit.intake_refill;
      if (!spend(self, pair, direction::INTAKE, burst, refill, deposit.gross)) break;

      const auto net = deposit.gross - deposit.fee;
      if (linked) {
         credit(accounts(self), account_key{pair, holder}, net, governance);
      } else {
         credit(parked(self), parked_key{pair, parked_digest(deposit.depositor)}, net, governance);
      }
      credit(fees(self), pair, deposit.fee, governance);
      stat.held -= deposit.gross;
      stat.issued += deposit.gross;
      deposit.state = state::CREDITED;
      deposit.audit_until = audit_deadline(config);
      close_deposit_evidence(self, deposit);
      stat.receipt_count -= desyndication_slots; // This deposit did not use its refund reservation.
      deposit.request_id = request->id;
      deposit.bond_settled = true;
      acknowledge(self, request->id);
      confirm_bond(self, deposit.key, bond_effect::ACKNOWLEDGED);
      held.set(same_payer, deposit.key, deposit);
      queue_table.erase(deposit.key);
   }
   totals.set(governance, pair, stat);
}

void cust::challenge(name challenger, slug_name chain_code, slug_name token_code, uint64_t sequence) {
   const permission_level challenger_authority = opp::forwarded_authority(challenger);
   const auto self = get_self();
   const key pair{chain_code.value, token_code.value};
   const auto deposit = deposits(self).get(receipt(pair, sequence), diagnostic::unknown_deposit);
   check(challenger != self && challenger != bond_account && deposit.state == state::HELD && deposit.requested,
         diagnostic::deposit_not_challengeable);
   const auto request = find_request(self, deposit);
   check(request && request->state == bond_state::BONDED, diagnostic::deposit_not_bonded);
   check(opp::has_code(bond_account), diagnostic::bond_unavailable);
   const auto token = opp::custody::resolve_depot_native_token(bond::LIQ_ACCOUNT, bond::TOKEN_ACCOUNT, liqsol_code);
   check(token.has_value(), diagnostic::liqsol_unavailable);
   const auto settings = bond::bondconfig_t(bond_account).get_or_default(bond::bond_config{});
   const auto hold = bond::hold_bond_of(request->covered, settings.hold_bps);
   const auto charge = hold + deposit.challenge_extra;
   check(charge > 0 && charge <= amount_max, diagnostic::challenge_charge_out_of_range);
   opp::custody::pull_depot_native(self, challenger, *token, charge, challenge_memo);
   action(std::vector<permission_level>{active(self), challenger_authority}, bond_account, hold_action,
          std::make_tuple(request->id, challenger)).send();
   confirm_bond(self, deposit.key, bond_effect::CHALLENGED);
}

void cust::claimforfeit(slug_name chain_code, slug_name token_code, uint64_t sequence) {
   const auto self = get_self();
   const key pair{chain_code.value, token_code.value};
   const auto deposit_key = receipt(pair, sequence);
   deposits receipts(self);
   auto deposit = receipts.get(deposit_key, diagnostic::unknown_deposit);
   if (deposit.bond_settled || !deposit.requested) return;
   check(deposit.state == state::QUARANTINED, diagnostic::ruling_waits_for_crank);
   const auto request = find_request(self, deposit);
   if (!request || request->state != bond_state::INVALID) return;
   andon::check_clear(andon::ANDON_ACCOUNT);
   stats totals(self);
   auto stat = totals.get(pair);
   collect_forfeit(self, stat, deposit, *request);
   totals.set(same_payer, pair, stat);
   receipts.set(same_payer, deposit_key, deposit);
}

void cust::sweep(name holder, slug_name chain_code, slug_name token_code) {
   const auto self = get_self();
   const key pair{chain_code.value, token_code.value};
   assert_clear(self, pair, stats(self).get(pair, unavailable_pair.data()));
   const auto config = configs(self).get(pair, unavailable_pair.data());
   const auto address = authex::linked_pubkey(authex_account, holder, config.chain_kind);
   check(is_account(holder) && address && address->size() == wallet_size(config.chain_kind),
         diagnostic::no_linked_wallet);
   // The node-owner path can link one Ethereum key to several accounts. Release credits the one this lookup names.
   check(holder == authex::linked_account(authex_account, config.chain_kind, *address),
         diagnostic::sweep_requires_linked_account);
   check(!is_screened_party(self, config, holder), diagnostic::address_screened);
   parked balances(self);
   const parked_key key{pair, parked_digest(*address)};
   const auto balance = balances.try_get(key);
   if (!balance) return;
   credit(accounts(self), account_key{pair, holder}, balance->amount, governance);
   balances.erase(key);
}

void cust::transfer(name from, name to, slug_name chain_code, slug_name token_code,
                          uint64_t amount, std::string memo) {
   require_auth(from);
   const auto self = get_self();
   const key pair{chain_code.value, token_code.value};
   assert_clear(self, pair, stats(self).get(pair, unavailable_pair.data()));
   check(from != to && is_account(to), diagnostic::invalid_transfer_recipient);
   check(amount > 0 && amount <= amount_max && memo.size() <= maximum_memo_bytes, diagnostic::invalid_transfer);
   const auto config = configs(self).get(pair, unavailable_pair.data());
   check(!is_screened_party(self, config, from) && !is_screened_party(self, config, to),
         diagnostic::address_screened);
   debit(self, {pair, from}, amount);
   credit(accounts(self), account_key{pair, to}, amount, from);
}

cust::withdrawal_quote cust::quote(slug_name chain_code, slug_name token_code, uint64_t gross) {
   return calculate_withdrawal(current_config(get_self(), {chain_code.value, token_code.value}).current, gross);
}

void cust::withdraw(name holder, slug_name chain_code, slug_name token_code, uint64_t gross, uint64_t max_fee) {
   require_auth(holder);
   const auto self = get_self();
   const key pair{chain_code.value, token_code.value};
   const auto config = current_config(self, pair);
   stats totals(self);
   auto stat = totals.get(pair);
   assert_clear(self, pair, stat);
   const auto address = authex::linked_pubkey(authex_account, holder, config.chain_kind);
   check(address && address->size() == wallet_size(config.chain_kind), diagnostic::no_linked_wallet);
   check(!is_screened_party(self, config, holder), diagnostic::address_screened);
   const auto result = calculate_withdrawal(config.current, gross);
   check(result.fee <= max_fee, diagnostic::withdrawal_fee_over_cap);
   check(spend(self, pair, direction::WITHDRAWAL, config.current.withdrawal_burst,
               config.current.withdrawal_refill, gross), diagnostic::withdrawal_bucket_exhausted);
   debit(self, {pair, holder}, gross);
   credit(fees(self), pair, result.fee, governance);
   stat.issued -= result.net;
   stat.unpaid_withdrawals += result.net;
   create_desyndication(self, config, stat, return_row{.purpose = DESYNDICATE_TOKEN_PURPOSE_WITHDRAWAL,
      .holder = holder, .recipient = *address, .gross = gross, .fee = result.fee, .net = result.net});
   totals.set(governance, pair, stat);
}

void cust::refund(name holder, slug_name chain_code, slug_name token_code, uint64_t sequence) {
   const auto self = get_self();
   const key pair{chain_code.value, token_code.value};
   deposits receipts(self);
   const auto deposit_key = receipt(pair, sequence);
   auto deposit = receipts.get(deposit_key, diagnostic::unknown_deposit);
   const auto config = configs(self).get(pair, unavailable_pair.data());
   const bool quarantined = deposit.state == state::QUARANTINED;
   // A cancelled issuer-risk refund, or a screened deposit whose depositor has been unlisted, is re-queued.
   const bool requeue = deposit.state == state::REFUND_CANCELLED || deposit.state == state::SCREENED;
   if (quarantined || requeue) require_auth(governance);
   else {
      require_auth(holder);
      const auto address = authex::linked_pubkey(authex_account, holder, config.chain_kind);
      check(address && *address == deposit.depositor, diagnostic::refund_requires_depositor);
      check(!is_screened_party(self, config, holder), diagnostic::address_screened);
   }
   check(quarantined || requeue || deposit.state == state::HELD, diagnostic::no_refundable_hold);
   if (quarantined && deposit.gross == 0) {
      if (deposit.audit_until != 0) return;
      stats totals(self);
      auto stat = totals.get(pair);
      deposit.audit_until = audit_deadline(config);
      close_deposit_evidence(self, deposit);
      receipts.set(same_payer, deposit_key, deposit);
      stat.receipt_count -= desyndication_slots;
      totals.set(same_payer, pair, stat);
      return;
   }
   check(valid_wallet(config.chain_kind, deposit.depositor) && deposit.gross <= amount_max,
         diagnostic::unrefundable_depositor);
   check(!is_screened_party(self, config, deposit.depositor), diagnostic::address_screened);
   if (deposit.requested && !deposit.bond_settled) {
      const auto request = find_request(self, deposit);
      check(request && (request->state == bond_state::OPEN || request->state == bond_state::APPROVED ||
                       request->state == bond_state::VALID || request->state == bond_state::WITHDRAWN),
            diagnostic::resolve_bond_before_refund);
      settle_refund_bond(self, deposit.key, *request);
      return;
   }
   if (requeue) {
      // Charged here, after the bond branch returns, so the count and the saved row always change together.
      if (deposit.refund_reservation == reservation::USED) {
         stats totals(self);
         auto stat = totals.get(pair);
         check(can_reserve(config, stat, desyndication_slots), diagnostic::receipt_budget_full);
         stat.receipt_count += desyndication_slots;
         totals.set(same_payer, pair, stat);
      }
      deposit.refund_reservation = reservation::RESERVED;
   }
   if (deposit.invalid_underwriting) {
      incidents incident_table(self);
      auto episode = incident_table.get(pair);
      --episode.invalid_underwriting_count;
      incident_table.set(same_payer, pair, episode);
      deposit.invalid_underwriting = false;
   }
   mark_refund_due(self, deposit);
   receipts.set(same_payer, deposit_key, deposit);
}

void cust::canceldesynd(slug_name chain_code, slug_name token_code, uint64_t desyndication_id) {
   require_auth(governance);
   const auto self = get_self();
   const key pair{chain_code.value, token_code.value};
   const auto config = current_config(self, pair);
   const auto desyndication_key = receipt(pair, desyndication_id);
   returns desyndications(self);
   auto desyndication = desyndications.get(desyndication_key, diagnostic::unknown_desyndication);
   // Withdrawals are cancellable on every tier. A refund is cancellable only on an issuer-risk pair, whose
   // issuer can freeze the depositor's token account; a strict pair's refund stays payable.
   const bool cancellable_purpose = desyndication.purpose == DESYNDICATE_TOKEN_PURPOSE_WITHDRAWAL ||
      (desyndication.purpose == DESYNDICATE_TOKEN_PURPOSE_REFUND && config.risk_tier == TOKEN_RISK_TIER_ISSUER_RISK);
   check(desyndication.status == DESYNDICATE_TOKEN_STATUS_UNSPECIFIED && !desyndication.cancellation_requested &&
         desyndication.sent_epoch != 0 && cancellable_purpose, diagnostic::desyndication_not_cancellable);
   check(matches_outpost(config), diagnostic::wrong_outpost);
   // The desyndication already reserved the shared PAID or CANCELLED result slot.
   DesyndicateTokenCancel message;
   message.chain_code = pair.chain_code;
   message.token_code = pair.token_code;
   message.mint = typed_address(config.chain_kind, config.mint);
   message.desyndication_id = desyndication_id;
   message.desyndication_digest = digest_bytes(desyndication.digest);
   desyndication.cancellation_requested = true;
   desyndications.set(same_payer, desyndication_key, desyndication);
   queue(self, pair.chain_code, ATTESTATION_TYPE_DESYNDICATE_TOKEN_CANCEL, encode(message));
}

void cust::screen(std::vector<screened_address> addresses) {
   require_auth(governance);
   check(!addresses.empty(), diagnostic::empty_screen_list);
   screened list(get_self());
   for (const auto& address : addresses) {
      check(valid_screened(address), diagnostic::invalid_screened_address);
      const auto key = screened_key_of(address);
      check(!list.try_get(key), diagnostic::already_screened);
      list.set(governance, key, {address});
   }
}

void cust::unscreen(std::vector<screened_address> addresses) {
   require_auth(governance);
   check(!addresses.empty(), diagnostic::empty_screen_list);
   screened list(get_self());
   for (const auto& address : addresses) {
      check(valid_screened(address), diagnostic::invalid_screened_address);
      const auto key = screened_key_of(address);
      check(list.try_get(key).has_value(), diagnostic::not_screened);
      list.erase(key);
   }
}

} // namespace sysio
