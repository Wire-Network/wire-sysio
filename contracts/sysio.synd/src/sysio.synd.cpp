#include <sysio.synd/sysio.synd.hpp>
#include <sysio.swap/swap_order.hpp>
#include <sysio.andon/sysio.andon.hpp>

#include <limits>

#include <sysio/action.hpp>
#include <sysio/print.hpp>
#include <sysio/privileged.hpp>
#include <sysio/system.hpp>
#include <sysio/opp/attestations/attestations.pb.hpp>
#include <sysio.authex/sysio.authex.hpp>
#include <sysio.opp.common/evm_wallet_proof.hpp>
#include <sysio.bond/sysio.bond.hpp>
#include <sysio.chains/sysio.chains.hpp>
#include <sysio.epoch/sysio.epoch.hpp>
#include <sysio.liq/sysio.liq.hpp>
#include <sysio.msgch/sysio.msgch.hpp>
#include <sysio.opp.common/depot_native_token.hpp>
#include <sysio.opp.common/envelope_statement.hpp>
#include <sysio.opp.common/require_privileged.hpp>
#include <sysio.opp.common/safe_ops.hpp>
#include <sysio.opp.common/shadow_custody.hpp>
#include <zpp_bits.h>

#include <magic_enum/magic_enum.hpp>

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>

namespace sysio {

namespace {

constexpr name ack_action = "ack"_n;
constexpr name settle_action = "settle"_n;
constexpr name requestkeep_action = "requestkeep"_n;
constexpr name syncenv_action = "syncenv"_n;
constexpr name logintake_action = "logintake"_n;
constexpr name logrelease_action = "logrelease"_n;
constexpr name logparked_action = "logparked"_n;
constexpr name logburn_action = "logburn"_n;
constexpr auto self_inline_receipt_msg = "syndication receipts require a self inline action";
constexpr auto outpost_token_not_found_msg = "outpost token not found";
constexpr auto custody_incident_not_found_msg = "custody incident not found";
constexpr auto custody_still_below_outstanding_msg = "custody still below outstanding";
constexpr auto return_request_id_space_exhausted_msg = "return request id space exhausted";


using opp::types::AttestationType;
using opp::types::ChainKind;

namespace custody = opp::shadow::custody;

/// The payer of every row this contract writes: the `sysio` RAM pool (privileged-contract model, as
/// sysio.liq uses). The envelope path has no signer whose RAM a held item could draw on, and this
/// contract account has no RAM quota of its own beyond what its code and abi take.
constexpr name ram_payer = synd::SYSTEM_ACCOUNT;

/// Permission this contract sends its own inline actions under.
constexpr name active_permission = "active"_n;

/// `sysio.liq`'s mint, burn and creditowed, which this contract alone may call, and its transfer.
constexpr name mint_action       = "mint"_n;
constexpr name burn_action       = "burn"_n;
constexpr name creditowed_action = "creditowed"_n;
constexpr name transfer_action   = "transfer"_n;
/// `sysio.msgch`'s outbound queue.
constexpr name queueout_action = "queueout"_n;
/// Final desyndication emission, after the holder's transfer notifications and the burn.
constexpr name emitdesynd_action = "emitdesynd"_n;
/// `sysio.liq::mintyield`, which a released yield item sends.
constexpr name mintyield_action = "mintyield"_n;
/// `sysio.bond::hold`, which a challenge sends, and `sysio.bond::claim`, which pulls what a ruling awards
/// this contract as the issuer.
constexpr name hold_action  = "hold"_n;
constexpr name claim_action = "claim"_n;
/// `sysio.andon::pull`, sent with Andon active authorization on a custody shortfall.
constexpr name pull_action = "pull"_n;

/// Largest amount an `asset` carries, as the unsigned base units every row holds.
constexpr uint64_t max_asset_amount = static_cast<uint64_t>(asset::max_amount);
/// Governance may tolerate at most a 10% custody loss.
constexpr uint32_t max_custody_shortfall_bps = 1'000;

/// Memos of the transfers a parked delivery and a desyndication send.
constexpr std::string_view desyndicate_memo     = "sysio.synd desyndicate";
/// Memo of the transfers a release to a linked account sends.
/// Memo of the transfer that pulls a challenger's charge.
constexpr std::string_view challenge_memo       = "sysio.synd challenge";
/// Memo of the transfer that pays `sysio` the WIRE the fee pot earned.
constexpr std::string_view fee_yield_memo       = "sysio.synd fee pot yield";

/// Refusals of the signed actions.
constexpr std::string_view no_link_message       = "account has no link for this chain";
constexpr std::string_view holder_unlinked_msg   = "holder is not AuthX-linked for the token's chain";
constexpr std::string_view not_outpost_message   = "chain_code is not an active outpost";
constexpr std::string_view quantity_message      = "quantity must be positive";
constexpr std::string_view precision_message     = "symbol precision mismatch";
constexpr std::string_view no_symbol_message     = "shadow symbol does not exist";
constexpr std::string_view window_message        = "importsynd is bootstrap-window only";
constexpr std::string_view finalized_message     = "import already finalized";
constexpr std::string_view fee_bps_message       = "fee must be at most 10000 basis points";
constexpr std::string_view custody_bps_message   = "custody shortfall tolerance must be at most 1000 basis points";
constexpr std::string_view window_sec_message    = "window_sec must be positive";
constexpr std::string_view config_range_message  = "bucket, bounty and challenge amounts must fit an asset";
constexpr std::string_view challenger_role_msg   = "the challenger cannot be sysio.synd or sysio.bond";
constexpr std::string_view no_envelope_message   = "envelope not found";
constexpr std::string_view challenged_message    = "the envelope's request is already challenged";
constexpr std::string_view unbonded_message      =
   "the envelope's request is not fully bonded; it cannot be challenged yet";
constexpr std::string_view unchallengeable_msg   =
   "only a REQUESTED, RELEASABLE or DONE envelope can be challenged";
constexpr std::string_view zero_charge_message   = "challenge charge is zero; configure challenge_extra";
constexpr std::string_view dropenv_state_message =
   "only an OPEN or WAITING envelope with no request issued can be dropped";
constexpr std::string_view no_request_message    = "the envelope's request is not in sysio.bond";
constexpr std::string_view request_final_message =
   "the envelope's request is approved or ruled; it cannot be challenged";
constexpr std::string_view charge_range_message  = "hold bond plus challenge extra exceeds the asset range";
constexpr std::string_view desynd_unset_message  = "desyndication budget is not configured";
constexpr std::string_view desynd_budget_message = "desyndication exceeds the current budget";
constexpr std::string_view min_desynd_config_message =
   "minimum desyndication must be positive and fit the burst and asset range";
constexpr std::string_view min_desynd_quantity_message = "quantity is below the minimum desyndication";
constexpr std::string_view desynd_max_fee_message = "desyndication fee exceeds max_fee";
constexpr std::string_view desynd_net_message    = "desyndication net of the fee must be positive";
constexpr std::string_view desynd_fee_flat_message =
   "flat desyndication fee must fit an asset and be below the minimum desyndication";

/// Diagnostic path names of the intake actions and of `retsent`.
constexpr std::string_view onsynd_path     = "onsynd";
constexpr std::string_view onyield_path    = "onyield";
constexpr std::string_view closeenv_path   = "closeenv";
constexpr std::string_view retsent_path = "retsent";

/// Drop reasons, one per rule an intake message can fail.
constexpr std::string_view pubkey_misfit_reason   = "pubkey does not fit the chain family";
constexpr std::string_view no_shadow_reason       = "token_code has no shadow symbol";
constexpr std::string_view other_chain_reason     = "token_code belongs to another chain";
constexpr std::string_view chain_kind_reason      = "chain_kind is not the outpost's chain family";
constexpr std::string_view amount_range_reason    = "amount out of range";
constexpr std::string_view headroom_reason        = "supply exceeds the asset range";
constexpr std::string_view envelope_range_reason  =
   "the envelope's total, rounded up to the bond increment, would exceed the asset range";
constexpr std::string_view envelope_yield_reason  = "the envelope's yield would exceed the shadow's headroom";
constexpr std::string_view envelope_closed_reason = "envelope already closed or of another digest";
constexpr std::string_view replay_reason          = "replayed sequence";
constexpr std::string_view digest_reason          = "envelope digest does not match; left OPEN";

/// Why `retsent` left a request id's row as it was.
constexpr std::string_view return_resolved_reason = "no outstanding return for the request id";
constexpr std::string_view return_outpost_reason  = "the return belongs to another outpost";
constexpr std::string_view return_stamped_reason  = "the return already records the envelope that carried it";

/// Why one step of the queue left an envelope or an item where it was.
constexpr std::string_view no_bond_reason         = "sysio.bond is not deployed; the envelope stays WAITING";
constexpr std::string_view bond_token_reason      = "sysio.bond cannot bond the token; the envelope stays WAITING";
constexpr std::string_view covered_range_reason   = "covered exceeds the asset range; the envelope stays WAITING";
constexpr std::string_view missing_request_reason = "request row not found in sysio.bond; the pair waits";
constexpr std::string_view unknown_state_reason   = "request in a state the queue does not know; the pair waits";
constexpr std::string_view dropped_reason         =
   "dropped by sysio: its items are burned and the envelope is INVALID";
constexpr std::string_view invalid_burning_reason =
   "request ruled INVALID; burning the envelope's items continues next step, the pair waits";
constexpr std::string_view invalid_burned_reason  = "request ruled INVALID; the envelope is burned and INVALID";
constexpr std::string_view unset_bucket_reason =
   "no syndconfig row: the syndication bucket is unset, nothing releases";
constexpr std::string_view empty_bucket_reason    = "syndication bucket is empty until it refills";
constexpr std::string_view yield_headroom_reason  = "yield exceeds the shadow's headroom; the item waits";
constexpr std::string_view frozen_burn_reason     =
   "request ruled INVALID while the andon cord is pulled; the burn waits for the clear, the pair waits";
constexpr std::string_view invalid_claim_reason   =
   "request ruled INVALID; the envelope's items are burned, the forfeit's claim waits for a crank, the pair waits";
constexpr std::string_view settling_issue_reason  =
   "an INVALID envelope of the pair is not settled yet; the envelope stays WAITING";

/// What a queue step prints once while the `sysio.andon` cord is pulled.
constexpr std::string_view frozen_step_note =
   "sysio.synd::queue: the andon cord is pulled; releases, deliveries and burns wait for the clear\n";
/// The solvency check's console verdicts and the reason a shortfall's pull carries. The pull reason is
/// `custody shortfall <chain> <token> seq <n>`, far below `andon::MAX_TEXT_BYTES`.
constexpr std::string_view excess_verdict       = ": EXCESS -- reported ";
constexpr std::string_view shortfall_verdict    = ": SHORTFALL -- reported ";
constexpr std::string_view tolerated_verdict    = ": TOLERATED -- reported ";
constexpr std::string_view outstanding_label    = " outstanding ";
constexpr std::string_view shortfall_reason     = "custody shortfall ";
constexpr std::string_view sequence_label       = " seq ";
constexpr std::string_view reason_separator     = " ";
constexpr std::string_view cord_pulled_note     = ": CORD PULLED -- ";
constexpr std::string_view cord_already_note    = ": CORD ALREADY PULLED -- the shortfall is recorded";


/// What `linkswept` prints when the cord keeps it from delivering.
constexpr std::string_view frozen_linkswept_note =
   "sysio.synd::linkswept: the andon cord is pulled; the parked balance waits for sweep after the clear\n";

/// Record that message `path` broke `reason` and was dropped. Prints, never throws.
void drop(std::string_view path, std::string_view reason) {
   sysio::print("sysio.synd::", std::string(path), ": DROP -- ", std::string(reason), "\n");
}

/// The chain family of `chain_code` when it is an active outpost, else `std::nullopt`. Never throws.
std::optional<ChainKind> outpost_kind(sysio::slug_name chain_code) {
   return sysio::chains::outpost_kind_of(synd::CHAINS_ACCOUNT, chain_code);
}

/// The checks every intake message shares: `token_code` has a shadow symbol on `sysio.liq`, it
/// mirrors a token of `chain_code`, and `amount` is positive, within the depot amount range and
/// within the shadow's headroom. Returns the shadow's `stat` row, or `std::nullopt` after a drop
/// diagnostic. Touches no row, so a dropped message consumes no sequence. Never throws.
std::optional<liq::currency_stats> resolve_intake(std::string_view path, sysio::slug_name chain_code,
                                                  sysio::slug_name token_code, uint64_t amount) {
   const auto st = liq::find_stat_by_token(synd::LIQ_ACCOUNT, token_code);
   if (!st) {
      drop(path, no_shadow_reason);
      return std::nullopt;
   }
   if (st->chain_code != chain_code) {
      drop(path, other_chain_reason);
      return std::nullopt;
   }
   if (amount == 0 || amount > static_cast<uint64_t>(opp::safe::depot_amount_max)) {
      drop(path, amount_range_reason);
      return std::nullopt;
   }
   if (amount > liq::headroom_of(synd::LIQ_ACCOUNT, *st)) {
      drop(path, headroom_reason);
      return std::nullopt;
   }
   return st;
}

/// The key of the envelope row of `(chain_code, token_code, epoch_index)`.
synd::envelope_key envelope_key_of(sysio::slug_name chain_code, sysio::slug_name token_code, uint32_t epoch_index) {
   return synd::envelope_key{.chain_code = chain_code.value, .token_code = token_code.value,
                             .epoch_index = epoch_index};
}

/// True iff a message of the envelope `(chain_code, epoch_index, digest)` may still add to the row of
/// `token_code`: the row does not exist yet, or it is OPEN with the same digest. Never throws.
bool envelope_accepts(name self, sysio::slug_name chain_code, sysio::slug_name token_code, uint32_t epoch_index,
                      const checksum256& digest) {
   const auto state = synd::ledger_t(self).try_get(synd::ledger_key{chain_code.value, token_code.value});
   if (state && epoch_index < state->retained_from_epoch) return false;
   synd::envelopes_t envelopes(self);
   const auto        row = envelopes.try_get(envelope_key_of(chain_code, token_code, epoch_index));
   return !row || (row->state == synd::envelope_state::OPEN && row->digest == digest);
}

/// `total` rounded up to a multiple of `increment`, or `std::nullopt` past the asset range.
std::optional<uint64_t> round_up_to(uint128_t total, uint64_t increment) {
   const uint128_t rounded = (total + increment - 1) / increment * increment;
   if (rounded > max_asset_amount) return std::nullopt;
   return static_cast<uint64_t>(rounded);
}

/// True iff the envelope row of `(chain_code, token_code, epoch_index)` can take one more item of
/// `synd_amount` syndicated and `yield_amount` yield base units of the shadow `st` and stay underwritable:
///   - its syndicated plus yield total, rounded up to the token's bond increment (`bond::increment_of`;
///     a token too coarse to bond is bounded unrounded), fits an `asset`, so `sysio.bond` can be asked
///     to cover it;
///   - for a yield report, its yield total fits the shadow's headroom now (`liq::headroom_of`), so the
///     yield is releasable unless the supply grows meanwhile (a release that finds it grown waits).
/// A message that fails is dropped with a diagnostic under `path`. Reads only; never throws.
bool envelope_fits(std::string_view path, name self, const liq::currency_stats& st, sysio::slug_name chain_code,
                   uint32_t epoch_index, uint64_t synd_amount, uint64_t yield_amount) {
   synd::envelopes_t envelopes(self);
   const auto        row = envelopes.try_get(envelope_key_of(chain_code, st.token_code, epoch_index));
   const uint64_t    synd_total  = row ? row->synd_total : 0;
   const uint64_t    yield_total = row ? row->yield_total : 0;
   const uint128_t   total       = static_cast<uint128_t>(synd_total) + yield_total + synd_amount + yield_amount;
   if (!round_up_to(total, bond::increment_of(st.supply.symbol).value_or(1))) {
      drop(path, envelope_range_reason);
      return false;
   }
   if (yield_amount > 0 &&
       static_cast<uint128_t>(yield_total) + yield_amount > liq::headroom_of(synd::LIQ_ACCOUNT, st)) {
      drop(path, envelope_yield_reason);
      return false;
   }
   return true;
}

/// Add one item of `synd_amount` syndicated and `yield_amount` yield base units to the envelope row of
/// `(chain_code, token_code, epoch_index)`, creating it OPEN with `digest` on the first. Saturating;
/// never throws.
void add_to_envelope(name self, sysio::slug_name chain_code, sysio::slug_name token_code, uint32_t epoch_index,
                     const checksum256& digest, uint64_t synd_amount, uint64_t yield_amount) {
   synd::envelopes_t        envelopes(self);
   const synd::envelope_key key = envelope_key_of(chain_code, token_code, epoch_index);
   synd::envelope_row       row = envelopes.try_get(key).value_or(synd::envelope_row{
      .chain_code  = chain_code,
      .token_code  = token_code,
      .epoch_index = epoch_index,
      .digest      = digest,
   });
   row.synd_total  = opp::safe::add_sat_u64(row.synd_total, synd_amount);
   row.yield_total = opp::safe::add_sat_u64(row.yield_total, yield_amount);
   ++row.item_count;
   envelopes.set(ram_payer, key, row);
}

/// Ensure the pair has operational queue positions; later intake leaves existing cursors untouched.
void ensure_ledger(name self, sysio::slug_name chain_code, sysio::slug_name token_code) {
   synd::ledger_t ledger(self);
   const synd::ledger_key key{chain_code.value, token_code.value};
   if (!ledger.contains(key))
      ledger.set(ram_payer, key, synd::ledger_row{.chain_code = chain_code, .token_code = token_code});
}

/// The key of `item` in `items`: its envelope row, then its id.
synd::item_key item_key_of(const synd::item_row& item) {
   return synd::item_key{.chain_code  = item.chain_code.value,
                         .token_code  = item.token_code.value,
                         .epoch_index = item.epoch_index,
                         .id          = item.id};
}

/// Store `item` under the next item id and return that id. Never throws.
uint64_t add_item(name self, synd::item_row item) {
   synd::syndcounters_t counters(self);
   synd::synd_counters  c = counters.get_or_default(synd::synd_counters{});
   item.id                = c.next_item_id++;
   counters.set(c, ram_payer);
   synd::items_t items(self);
   items.set(ram_payer, item_key_of(item), item);
   return item.id;
}

/// The key of the parked row of `(token_code, chain_kind, pubkey)`.
synd::parked_key parked_key_of(sysio::slug_name token_code, ChainKind chain_kind, const std::vector<char>& pubkey) {
   return synd::parked_key{.token_code = token_code.value,
                           .chain_kind = static_cast<uint64_t>(magic_enum::enum_integer(chain_kind)),
                           .pubkey     = pubkey};
}

/// The WIRE account that receives wallet-addressed credits, or an empty name.
name funding_account(ChainKind chain_kind, const std::vector<char>& pubkey) {
   return authex::funding_account_by_key(synd::AUTHEX_ACCOUNT, chain_kind, pubkey);
}

/// The pubkey `account` has linked on `chain_kind`, or `std::nullopt`. Never throws.
std::optional<std::vector<char>> linked_pubkey(name account, ChainKind chain_kind) {
   sysio::authex::links_t links(synd::AUTHEX_ACCOUNT);
   auto                   by_namechain = links.get_index<"bynamechain"_n>();
   const auto             it           = by_namechain.find(to_namechain_key(account, chain_kind));
   if (it == by_namechain.end()) return std::nullopt;
   return pubkey_to_bytes(it->pub_key);
}

/// The first epoch an outbound envelope is built for; `sent_epoch` 0 marks a return not yet sent.
constexpr uint32_t first_sent_epoch = 1;

/// The last depot epoch whose envelope outpost `chain_code` has consumed: the last epoch `sysio.msgch` accepted
/// from that outpost, which emits an epoch's envelope only after accepting the depot's. A return sent at or before
/// it has been paid, stored or skipped by the outpost. 0 before the outpost's first acceptance. Never throws.
uint32_t consumed_epoch(sysio::slug_name chain_code) {
   const std::optional<msgch::outpost_consensus_entry> accepted =
      msgch::outpost_consensus_t(synd::MSGCH_ACCOUNT).try_get(msgch::outpost_consensus_key{chain_code.value});
   return accepted ? accepted->epoch_index : 0;
}

/// Erase up to `synd::MAX_RETURNS_EXPIRED_PER_DESYNDICATE` of `chain_code`'s oldest `returns` rows whose
/// envelope the outpost has consumed (`consumed_epoch`). Never throws.
void expire_consumed_returns(name self, sysio::slug_name chain_code) {
   const uint32_t consumed = consumed_epoch(chain_code);
   if (consumed < first_sent_epoch) return;
   synd::returns_t pending(self);
   auto            by_sent = pending.get_index<"bysentepoch"_n>();
   auto            it      = by_sent.lower_bound(opp::outpost_epoch_key(chain_code.value, first_sent_epoch));
   for (uint32_t erased = 0; erased < synd::MAX_RETURNS_EXPIRED_PER_DESYNDICATE && it != by_sent.end() &&
                             it->chain_code == chain_code && it->sent_epoch <= consumed;
        ++erased) {
      it = by_sent.erase(std::move(it));
   }
}

/// `account`'s `active` authority, for an inline action this contract sends under its own or another system
/// contract's authority. A caller's authority comes from `opp::forwarded_authority` instead.
permission_level active_of(name account) { return permission_level{account, active_permission}; }

/// Credit `wire` WIRE this contract holds for `account` -- what a held or parked position banked and
/// the token's pool covered -- to `account`'s `sysio.liq` row of `sym` with `sysio.liq::creditowed`,
/// which moves the WIRE into `sysio.liq` in the same action. The account claims it through
/// `sysio.liq::claim`; no transfer is pushed to it, so an account that would refuse one cannot fail
/// the caller. Nothing for zero.
void credit_owed(name self, name account, symbol_code sym, uint64_t wire) {
   if (wire == 0) return;
   action(active_of(self), synd::LIQ_ACCOUNT, creditowed_action, std::make_tuple(account, sym, wire)).send();
}

/// True iff `account` exists and has contract code. Never throws.
bool has_code(name account) { return is_account(account) && get_code_hash(account) != checksum256{}; }

/// Whether parked principal came from a receipted live release or a launch import.
enum class principal_source {
   RELEASE, ///< principal joined to a live intake receipt
   IMPORT   ///< launch principal with no live intake receipt
};

/// Hold shadow principal and banked WIRE for a pubkey, returning its principal batch ID.
/// A yield-only contribution allocates no batch. Imports remain unattributed to live intakes.
/// The position settles at the live index before its balance grows. Never throws.
uint64_t park_shadow(name self, sysio::slug_name token_code, symbol_code sym, ChainKind chain_kind,
                     const std::vector<char>& pubkey, uint64_t amount, uint64_t banked, principal_source source) {
   if (amount == 0 && banked == 0)
      return 0;
   synd::parkeds_t        parked(self);
   const synd::parked_key key = parked_key_of(token_code, chain_kind, pubkey);
   synd::parked_row       row = parked.try_get(key).value_or(synd::parked_row{
      .token_code = token_code,
      .chain_kind = chain_kind,
      .pubkey     = pubkey,
   });
   if (amount > 0) {
      if (row.balance == 0) {
         synd::syndcounters_t counters(self);
         synd::synd_counters  state = counters.get_or_default(synd::synd_counters{});
         row.batch_id = state.next_batch_id++;
         counters.set(state, ram_payer);
      }
      if (source == principal_source::IMPORT)
         row.unattributed = opp::safe::add_sat_u64(row.unattributed, amount);
   }
   custody::settle_and_adjust(row.position, row.balance, static_cast<int64_t>(amount), synd::LIQ_ACCOUNT, sym);
   row.position.owed_wire = std::min(custody::MAX_OWED_WIRE, opp::safe::add_sat_u64(row.position.owed_wire, banked));
   parked.set(ram_payer, key, row);
   return amount > 0 ? row.batch_id : 0;
}

/// Emit a terminal receipt only once the envelope's held items have all been removed.
void log_burn(name self, const synd::envelope_row& row) {
   action(active_of(self), self, logburn_action,
          std::make_tuple(synd::burn_receipt{row.chain_code, row.token_code, row.epoch_index, row.digest}))
      .send();
}

/// Add `amount` of the shadow `token_code` (symbol `sym`) to the token's fee pot, settling its position
/// first. Never throws.
void add_to_feepot(name self, sysio::slug_name token_code, symbol_code sym, uint64_t amount) {
   if (amount == 0) return;
   synd::feepots_t       pots(self);
   const synd::token_key key{token_code.value};
   synd::fee_row         row = pots.try_get(key).value_or(synd::fee_row{.token_code = token_code});
   custody::settle_and_adjust(row.position, row.balance, static_cast<int64_t>(amount), synd::LIQ_ACCOUNT, sym);
   pots.set(ram_payer, key, row);
}

/// Take a bounty of at most `cap` base units of the shadow `token_code` (symbol `sym`) out of its fee
/// pot: what the pot holds when that is less, 0 when it is empty. Returns the bounty. Never throws.
uint64_t take_bounty(name self, sysio::slug_name token_code, symbol_code sym, uint64_t cap) {
   if (cap == 0) return 0;
   synd::feepots_t       pots(self);
   const synd::token_key key{token_code.value};
   auto                  pot = pots.try_get(key);
   if (!pot || pot->balance == 0) return 0;
   const uint64_t bounty = std::min(cap, pot->balance);
   custody::settle_and_adjust(pot->position, pot->balance, -static_cast<int64_t>(bounty), synd::LIQ_ACCOUNT, sym);
   pots.set(same_payer, key, *pot);
   return bounty;
}

/// `amount * bps / bond::BPS_DENOMINATOR` in 128 bits, floored: the fee on `amount`. At most `amount`,
/// because `setconfig` bounds `bps` by the denominator.
uint64_t fee_of(uint64_t amount, uint32_t bps) {
   return static_cast<uint64_t>(static_cast<uint128_t>(amount) * bps / bond::BPS_DENOMINATOR);
}

/// The desyndication fee on `quantity` under `config`: the basis-point part, `fee_of(quantity,
/// desynd_fee_bps)`, plus the flat `desynd_fee_flat`, which covers the external-chain gas of the round trip.
/// The basis-point part is at most `quantity` and `setconfig` bounds the flat part by the asset range, so
/// with `quantity` within the asset range the sum stays below 2^63 and cannot wrap. The fee may reach or
/// exceed `quantity` (at a high basis-point rate); the caller refuses that.
uint64_t desynd_fee_of(const synd::synd_config& config, uint64_t quantity) {
   return fee_of(quantity, config.desynd_fee_bps) + config.desynd_fee_flat;
}

/// Resolve the pair and validate the gross quantity identically for quotes and execution.
synd::synd_config assert_desynd_config(name self, slug_name chain_code, slug_name token_code, uint64_t quantity) {
   check(quantity > 0 && quantity <= max_asset_amount, quantity_message.data());
   const auto config = synd::syndconfig_t(self).try_get(
      synd::config_key{.chain_code = chain_code.value, .token_code = token_code.value});
   check(config.has_value(), desynd_unset_message.data());
   check(quantity >= config->min_desyndicate, min_desynd_quantity_message.data());
   return *config;
}

/// Validate a positive net and calculate the same fee/net pair for quotes and execution.
synd::desynd_quote assert_desynd_fee(const synd::synd_config& config, uint64_t quantity) {
   const uint64_t fee = desynd_fee_of(config, quantity);
   check(fee < quantity, desynd_net_message.data());
   return {.fee = fee, .net = quantity - fee};
}

/// The key of the bucket of `(chain_code, token_code, direction)`.
synd::bucket_key bucket_key_of(sysio::slug_name chain_code, sysio::slug_name token_code,
                               synd::bucket_direction direction) {
   return synd::bucket_key{.chain_code = chain_code.value,
                           .token_code = token_code.value,
                           .direction  = magic_enum::enum_integer(direction)};
}

/// Refill by elapsed seconds, including freezes, capped at burst. Frozen
/// queue steps never spend capacity; the first step after clearing ticks lazily.
synd::bucket_row tick_bucket(name self, sysio::slug_name chain_code, sysio::slug_name token_code,
                             synd::bucket_direction direction, uint64_t burst, uint64_t refill,
                             sysio::time_point_sec now) {
   synd::buckets_t  buckets(self);
   synd::bucket_row row = buckets.try_get(bucket_key_of(chain_code, token_code, direction))
                             .value_or(synd::bucket_row{
                                .chain_code  = chain_code,
                                .token_code  = token_code,
                                .direction   = direction,
                                .level       = burst,
                                .last_refill = now,
                             });
   if (now > row.last_refill) {
      const uint64_t elapsed  = now.sec_since_epoch() - row.last_refill.sec_since_epoch();
      const uint128_t refilled = static_cast<uint128_t>(row.level) + static_cast<uint128_t>(refill) * elapsed;
      row.level       = refilled < burst ? static_cast<uint64_t>(refilled) : burst;
      row.last_refill = now;
   }
   row.level       = std::min(row.level, burst);
   return row;
}

/// Linked accounts receive a ledger credit, including contracts and this custodian itself.
/// No recipient code executes; only genuinely unlinked identities need parked principal.
name deliverable_account(name self, ChainKind chain_kind, const std::vector<char>& pubkey) {
   const name account = funding_account(chain_kind, pubkey);
   return account != name{} && is_account(account) ? account : name{};
}

/// The statement `sysio.bond` underwrites for envelope `row`: its outpost, epoch, digest and token.
std::vector<char> statement_of(const synd::envelope_row& row) {
   return opp::envelope_statement::pack(opp::envelope_statement::statement{
      .chain_code  = row.chain_code.value,
      .epoch_index = row.epoch_index,
      .digest      = row.digest,
      .token_code  = row.token_code.value,
   });
}

/// Resolve an envelope's stable issuer-and-statement identity through bond's public accessor.
std::optional<bond::request_row> find_request(name self, const synd::envelope_row& row) {
   return bond::find_request(synd::BOND_ACCOUNT, self, opp::envelope_statement::schema, statement_of(row));
}

/// Snapshot a terminal outcome before acknowledging it. This function sends no funds and includes
/// DONE envelopes whose release finished before challenge finality. A ruling on an envelope the release walk
/// may be past -- finished before an INVALID ruling, or held -- rewinds the pair's `queue_epoch` to it.
/// A ruling that does not uphold a challenge moves the extra held on the row into the fee pot.
/// True when it changed `row`: a new request id, or a terminal outcome.
bool synchronize(name self, synd::envelope_row& row) {
   if (row.state == synd::envelope_state::OPEN || row.state == synd::envelope_state::WAITING ||
       row.outcome != synd::request_outcome::PENDING) return false;
   const auto req = find_request(self, row);
   if (!req) return false;
   const bool identified = row.request_id != req->id;
   row.request_id = req->id;
   using state = bond::request_state;
   using outcome = synd::request_outcome;
   if (req->state == state::APPROVED) row.outcome = outcome::APPROVED;
   else if (req->state == state::VALID) row.outcome = outcome::VALID;
   else if (req->state == state::INVALID) {
      row.outcome = outcome::INVALID;
      row.forfeit = req->bonded;
      row.bounty_returned = req->hold_beneficiary == name{} ? req->bounty : 0;
   } else return identified;
   if (row.outcome != outcome::INVALID && row.challenge_extra > 0) {
      if (const auto st = liq::find_stat_by_token(synd::LIQ_ACCOUNT, row.token_code)) {
         add_to_feepot(self, row.token_code, st->supply.symbol.code(), row.challenge_extra);
         row.challenge_extra = 0;
      }
   }
   if (row.outcome == outcome::INVALID && row.state == synd::envelope_state::DONE) {
      row.state = synd::envelope_state::HELD;
   }
   if (row.outcome == outcome::INVALID || row.state == synd::envelope_state::HELD) {
      synd::ledger_t ledger(self);
      const synd::ledger_key key{row.chain_code.value, row.token_code.value};
      auto lrow = ledger.try_get(key);
      if (lrow) {
         const bool rewind = lrow->queue_epoch > row.epoch_index;
         if (rewind) lrow->queue_epoch = row.epoch_index;
         if (row.outcome == outcome::INVALID) ++lrow->unsettled_invalid;
         if (rewind || row.outcome == outcome::INVALID) ledger.set(ram_payer, key, *lrow);
      }
   }
   action(active_of(self), synd::BOND_ACCOUNT, ack_action, std::make_tuple(req->id)).send();
   return true;
}

/// Record that the queue step left `(chain_code, token_code, epoch_index)` where it was, for `reason`.
/// Prints, never throws.
void note(sysio::slug_name chain_code, sysio::slug_name token_code, uint32_t epoch_index, std::string_view reason) {
   sysio::print("sysio.synd::queue: ", chain_code.to_string(), " ", token_code.to_string(), " epoch ", epoch_index,
                " -- ", std::string(reason), "\n");
}

/// A permissionless step's `limit`, clamped to `synd::MAX_CRANK_LIMIT`.
uint32_t bounded_limit(uint32_t limit) { return std::min(limit, synd::MAX_CRANK_LIMIT); }

/// The action a queue step runs in. `closeenv` runs two inline levels below the action that reached consensus,
/// so its step sends no `sysio.bond::claim`: the claim's `sysio.liq::claim` and that claim's transfer would
/// nest past the chain's inline depth limit.
enum class step_caller : uint8_t {
   crank,
   closeenv,
};

/// One bounded underwriting or release pass. Each owns its work/examination budget and pair cursor;
/// underwriting also uses a separate per-pair epoch cursor so release backlogs cannot stall issuance.
/// Both refresh reached outcomes before decisions. Only the release pass may move funds, and it waits
/// while frozen. Independent synchronization additionally covers envelopes already marked DONE.
class queue_step {
public:
   /// Examinations a step may make per work unit of its budget.
   static constexpr uint32_t EXAMINE_FACTOR = 4;

   /// A step of at most `limit` work units and `EXAMINE_FACTOR * limit` examinations, run by the contract
   /// `self` inside `caller`.
   queue_step(name self, uint32_t limit, step_caller caller, bool underwriting = false)
      : underwriting_(underwriting)
      , caller_(caller)
      , self_(self)
      , left_(limit)
      , looks_(static_cast<uint32_t>(
           std::min<uint64_t>(uint64_t{EXAMINE_FACTOR} * limit, std::numeric_limits<uint32_t>::max())))
      , now_(current_time_point())
      , frozen_(andon::pulled(andon::ANDON_ACCOUNT)) {}

   /// Run every shadow's pair, in shadow-symbol order from the pair the last step ran out on, wrapping
   /// around, until the budget or the examination cap is spent. Every pair visited costs one examination
   /// for its fixed reads, idle or not, so a step's reads are bounded by the cap whatever the number of
   /// pairs. The next step starts at the pair this step runs out on when that pair released or burned
   /// something, or when the cap ran out before it could look at any of its envelopes, and at the pair
   /// after it otherwise: a pair that keeps moving holds the cursor until its backlog drains, and a pair
   /// that moves nothing never holds it.
   void run() {
      if (frozen_) sysio::print(std::string(frozen_step_note));
      synd::syndstate_t       state(self_);
      synd::synd_state        stored = state.get_or_default(synd::synd_state{});
      const uint64_t          start  = underwriting_ ? stored.underwriting_cursor : stored.queue_cursor;
      liq::stats              statstable(synd::LIQ_ACCOUNT);
      std::optional<uint64_t> stopped_at;
      bool                    hold          = false;   // the next step starts at the pair it ran out on
      for (auto it = statstable.lower_bound(liq::symbol_key{start}); it != statstable.end() && !spent(); ++it) {
         const bool reached = run_pair(*it);
         if (spent()) {
            stopped_at = it.key().symbol_code;
            hold       = pair_.moved || !reached;
         }
      }
      for (auto it = statstable.begin(); it != statstable.end() && !spent(); ++it) {
         if (it.key().symbol_code >= start) break;   // walked above
         const bool reached = run_pair(*it);
         if (spent()) {
            stopped_at = it.key().symbol_code;
            hold       = pair_.moved || !reached;
         }
      }
      if (!stopped_at) return;
      uint64_t cursor = *stopped_at;
      if (!hold) {
         // The pair after it, or the first pair when it was the last: cursor 0 starts at the first.
         const auto next = statstable.lower_bound(liq::symbol_key{cursor + 1});
         cursor          = next != statstable.end() ? next.key().symbol_code : 0;
      }
      if (cursor != start) {
         if (underwriting_) stored.underwriting_cursor = cursor;
         else stored.queue_cursor = cursor;
         state.set(stored, ram_payer);
      }
   }

private:
   /// What one pair's walk has found so far.
   struct pair_state {
      bool                          synd_stopped   = false;   ///< no further syndication of the pair releases
      bool                          yield_stopped  = false;   ///< no further yield of the pair releases
      bool                          moved          = false;   ///< an item of the pair was released or burned
      uint64_t                      yield_reserved = 0;       ///< headroom taken by this step's yield mints
      std::optional<synd::pool_row> pool;                     ///< the token's yield pool, once pulled
   };

   /// Spend one work unit; false when none is left.
   bool spend() {
      if (left_ == 0) return false;
      --left_;
      return true;
   }

   /// Count one examination -- a pair visited, an envelope looked at, an item row read; false when the
   /// cap is reached.
   /// Separate from the budget, which it never touches.
   bool look() {
      if (looks_ == 0) return false;
      --looks_;
      return true;
   }

   /// The step can do nothing more: its budget or its examination cap is spent.
   bool spent() const { return left_ == 0 || looks_ == 0; }

   /// How many rows a walk may still collect: no more than it can pay for or look at.
   uint32_t collectable() const { return std::min(left_, looks_); }

   /// Walk the envelopes of the pair of `st` from its ledger's `queue_epoch`, at most as many as the
   /// budget and the examination cap leave: refresh each issued request, release RELEASABLE envelopes,
   /// issue the oldest WAITING envelope's request when no earlier one is unbonded and unruled, and move
   /// `queue_epoch` past the finished prefix. A fully bonded HELD envelope awaiting its ruling counts as
   /// finished for the release cursor. Each envelope looked at and each item row read counts one
   /// examination. The refresh reads state only and spends no budget, so every issued request the walk
   /// reaches has its outcome recorded, whatever the pair's flows; releasing, burning and requesting
   /// spend the budget. Entry costs one examination, for the ledger and config rows and the first
   /// envelope lookup. False when the cap ran out before the walk could look at an envelope the pair
   /// has; true otherwise, an idle pair included.
   bool run_pair(const liq::currency_stats& st) {
      pair_ = pair_state{};
      look();   // run() visits a pair only while the cap has room, so this entry look always succeeds
      synd::ledger_t         ledger(self_);
      const synd::ledger_key lkey{.chain_code = st.chain_code.value, .token_code = st.token_code.value};
      auto                   lrow = ledger.try_get(lkey);
      if (!lrow) return true;   // nothing was ever admitted for this pair
      synd::syndconfig_t configs(self_);
      const auto config =
         configs.try_get(synd::config_key{.chain_code = lkey.chain_code, .token_code = lkey.token_code});

      // Collected first: the walk rewrites the rows it visits. Nothing after the first WAITING
      // envelope can move -- the rest is WAITING or still OPEN.
      synd::envelopes_t               envelopes(self_);
      std::vector<synd::envelope_key> keys;
      const uint32_t start_epoch = underwriting_ ? lrow->underwriting_epoch : lrow->queue_epoch;
      auto first = envelopes.lower_bound(envelope_key_of(st.chain_code, st.token_code, start_epoch));
      const bool has_envelope = first != envelopes.end() && first.key().chain_code == lkey.chain_code &&
                                first.key().token_code == lkey.token_code;
      if (has_envelope && collectable() == 0) return false;   // the cap ran out on the entry look
      for (auto it = first; it != envelopes.end() && keys.size() < collectable(); ++it) {
         const synd::envelope_key& key = it.key();
         if (key.chain_code != lkey.chain_code || key.token_code != lkey.token_code) break;
         keys.push_back(key);
         if (it->state == synd::envelope_state::WAITING) break;
      }

      uint32_t queue_epoch = underwriting_ ? lrow->underwriting_epoch : lrow->queue_epoch;
      bool     finished    = true;    // the cursor can move past every envelope walked so far
      bool     unbonded    = false;   // an earlier request is neither bonded nor ruled: nothing moves past it
      for (const auto& key : keys) {
         if (!look()) break;
         auto row = envelopes.try_get(key);
         if (!row) continue;
         const synd::envelope_state  before     = row->state;
         const synd::request_outcome outcome    = row->outcome;
         const uint64_t              request_id = row->request_id;
         const uint64_t              released   = row->released;
         const uint64_t              burned     = row->burned;
         if (row->state == synd::envelope_state::REQUESTED || row->state == synd::envelope_state::RELEASABLE ||
             row->state == synd::envelope_state::HELD) {
            refresh(*row, unbonded, st);
         }
         if (!underwriting_ && row->state == synd::envelope_state::RELEASABLE && !unbonded && !frozen_) {
            release_items(*row, config, st);
         }
         if (underwriting_ && row->state == synd::envelope_state::WAITING && !unbonded) {
            if (settling(lkey)) {
               note(row->chain_code, row->token_code, row->epoch_index, settling_issue_reason);
            } else if (spend()) {
               issue_request(*row, config);
            }
         }
         // The outcome's snapshots (`forfeit`, `bounty_returned`) are only ever written with the outcome, and
         // `challenge_extra` is only ever cleared with the outcome or the state.
         if (row->state != before || row->outcome != outcome || row->request_id != request_id ||
             row->released != released || row->burned != burned) {
            envelopes.set(ram_payer, key, *row);
         }

         const bool done = underwriting_
            ? (!unbonded && (row->outcome != synd::request_outcome::PENDING ||
                            (row->state != synd::envelope_state::WAITING &&
                             row->state != synd::envelope_state::OPEN &&
                             row->state != synd::envelope_state::REQUESTED)))
            // A fully bonded hold awaiting its ruling keeps back only its own envelope: the walk moves on, and
            // `synchronize` brings it back when the ruling is recorded.
            : (row->state == synd::envelope_state::DONE || row->state == synd::envelope_state::INVALID ||
               (row->state == synd::envelope_state::HELD && row->outcome == synd::request_outcome::PENDING &&
                !unbonded));
         if (finished && done) {
            queue_epoch = key.epoch_index + 1;
         } else {
            finished = false;
         }
      }
      if (queue_epoch != start_epoch) {
         // Read again: a ruling this walk recorded may have rewound the pair's release cursor.
         lrow = ledger.try_get(lkey);
         if (lrow) {
            if (underwriting_) lrow->underwriting_epoch = queue_epoch;
            else lrow->queue_epoch = queue_epoch;
            ledger.set(ram_payer, lkey, *lrow);
         }
      }
      return true;
   }

   /// Refresh `row` from its `sysio.bond` request, found through the request's `bystatement` key. OPEN
   /// keeps it REQUESTED; BONDED makes it RELEASABLE; HELD makes it HELD. The first time the request is
   /// seen APPROVED, VALID or INVALID the outcome is recorded on `row` and the request row is never read
   /// again: APPROVED and VALID make it RELEASABLE, INVALID burns it (`invalidate`). Sets `unbonded` when
   /// the request is neither bonded nor ruled -- OPEN, or HELD before it was fully bonded, which `challenge`
   /// never does -- when no request row is found for an envelope with no recorded outcome, while an
   /// INVALID envelope's burn is unfinished, and on any state it does not know, where the items are left
   /// untouched.
   void refresh(synd::envelope_row& row, bool& unbonded, const liq::currency_stats& st) {
      using request_state = bond::request_state;
      using outcome       = synd::request_outcome;
      synchronize(self_, row);
      if (row.outcome == outcome::INVALID) {
         if (!underwriting_) invalidate(row, st, unbonded);
         return;
      }
      if (row.outcome != outcome::PENDING) {
         row.state = synd::envelope_state::RELEASABLE;
         return;
      }
      const auto req = find_request(self_, row);
      if (!req) {
         note(row.chain_code, row.token_code, row.epoch_index, missing_request_reason);
         unbonded = true;
         return;
      }
      row.request_id = req->id;
      if (req->state == request_state::OPEN) {
         row.state = synd::envelope_state::REQUESTED;
         unbonded  = true;
      } else if (req->state == request_state::BONDED) {
         row.state = synd::envelope_state::RELEASABLE;
      } else if (req->state == request_state::HELD) {
         row.state = synd::envelope_state::HELD;
         if (req->bonded < req->covered) unbonded = true;
      } else {
         note(row.chain_code, row.token_code, row.epoch_index, unknown_state_reason);
         unbonded = true;
      }
   }

   /// Burn envelope `row`, whose request was ruled INVALID, from the forfeit and bounty snapshotted on it.
   /// Every item of the envelope is erased in id order, one work unit each: a syndication's remainder is
   /// burned with `sysio.liq::burn` (its position settled; the WIRE it earned stays in the pool as slack),
   /// a yield report is dropped. While items are left the pair waits. Once none is, the forfeit -- every
   /// bond, which `rslvinvalid` records for the issuer -- and the bounty returned when the request was
   /// never held are pulled with `sysio.bond::claim` while sysio.bond still owes them to this contract
   /// (a claim with nothing owed would throw; anyone may have claimed them for this contract already,
   /// and a request row pruned since the snapshot was fully paid, so its tokens sit in this contract's
   /// row). What the envelope released is burned out of the forfeit, and the rest, with the returned
   /// bounty, goes to the fee pot. The challenger gets its extra back. The envelope is INVALID and the pair
   /// moves on. The claimed tokens arrive by the claim's inline transfer, which runs before the burn sent
   /// after it. A step `closeenv` runs stops before a claim it would send, and the pair waits for a `crank`
   /// to send it.
   void invalidate(synd::envelope_row& row, const liq::currency_stats& st, bool& unbonded) {
      // Burns and the claim that pulls the forfeit wait for the cord to clear; the outcome and its snapshot
      // are already recorded, so nothing is lost if sysio.bond prunes the request meanwhile.
      if (frozen_) {
         note(row.chain_code, row.token_code, row.epoch_index, frozen_burn_reason);
         unbonded = true;
         return;
      }
      const symbol_code code = st.supply.symbol.code();
      pull_first(st);
      synd::items_t items(self_);
      bool          emptied    = true;
      uint64_t      unreleased = 0;
      for (const auto& key : item_keys(row, emptied)) {
         if (!look() || !spend()) {
            emptied = false;
            break;
         }
         auto item = items.try_get(key);
         if (!item) continue;
         if (item->kind == synd::item_kind::SYNDICATION) {
            const uint64_t remaining = item->remaining;
            custody::settle_and_adjust(item->position, item->remaining, -static_cast<int64_t>(remaining),
                                       synd::LIQ_ACCOUNT, code);
            unreleased = opp::safe::add_sat_u64(unreleased, remaining);
         }
         items.erase(key);
         pair_.moved = true;
      }
      burn(row, unreleased);
      if (!emptied) {
         note(row.chain_code, row.token_code, row.epoch_index, invalid_burning_reason);
         unbonded = true;
         return;
      }

      if (bond::settlement_due(synd::BOND_ACCOUNT, row.request_id, self_) > 0) {
         if (caller_ == step_caller::closeenv) {
            note(row.chain_code, row.token_code, row.epoch_index, invalid_claim_reason);
            unbonded = true;
            return;
         }
         send_claim(row.request_id);
      }
      const uint64_t repaid = std::min(row.released, row.forfeit);
      burn(row, repaid);
      add_to_feepot(self_, row.token_code, code, opp::safe::add_sat_u64(row.forfeit - repaid, row.bounty_returned));
      refund_extra(row, st.supply.symbol);
      row.state = synd::envelope_state::INVALID;
      mark_settled(row);
      log_burn(self_, row);
      note(row.chain_code, row.token_code, row.epoch_index, invalid_burned_reason);
   }

   /// Pay the extra held on `row` back to its challenger. `sysio.liq::settle` notifies no one, so the
   /// challenger's code cannot fail the step. Nothing for zero.
   void refund_extra(synd::envelope_row& row, symbol sym) {
      if (row.challenge_extra == 0) return;
      action(active_of(self_), synd::LIQ_ACCOUNT, settle_action,
             std::make_tuple(self_, row.challenger, asset{static_cast<int64_t>(row.challenge_extra), sym}))
         .send();
      row.challenge_extra = 0;
   }

   /// Take INVALID envelope `row`, now settled, off its pair's `unsettled_invalid`.
   void mark_settled(const synd::envelope_row& row) {
      synd::ledger_t         ledger(self_);
      const synd::ledger_key key{row.chain_code.value, row.token_code.value};
      auto                   lrow = ledger.try_get(key);
      if (!lrow || lrow->unsettled_invalid == 0) return;
      --lrow->unsettled_invalid;
      ledger.set(ram_payer, key, *lrow);
   }

   /// Burn `amount` of `row`'s token out of this contract's `sysio.liq` row, which holds it, and count
   /// it in `row.burned`. Nothing for zero.
   void burn(synd::envelope_row& row, uint64_t amount) {
      if (amount == 0) return;
      action(active_of(self_), synd::LIQ_ACCOUNT, burn_action, std::make_tuple(row.token_code, amount)).send();
      row.burned = opp::safe::add_sat_u64(row.burned, amount);
   }

   /// Pull what `sysio.bond` owes this contract, as the issuer, on terminal request `request_id`.
   void send_claim(uint64_t request_id) {
      action(active_of(self_), synd::BOND_ACCOUNT, claim_action, std::make_tuple(request_id, self_)).send();
   }

   /// Ask `sysio.bond` to underwrite WAITING envelope `row`: every condition `request` checks is
   /// verified first, so the inline action cannot fail; on a failure the envelope stays WAITING and the
   /// reason is printed. The queued `syncenv` resolves the assigned id after request creation using the stable statement identity.
   void issue_request(synd::envelope_row& row, const std::optional<synd::synd_config>& config) {
      if (!has_code(synd::BOND_ACCOUNT)) {
         note(row.chain_code, row.token_code, row.epoch_index, no_bond_reason);
         return;
      }
      const auto custody_token =
         opp::custody::resolve_depot_native_token(synd::LIQ_ACCOUNT, synd::TOKEN_ACCOUNT, row.token_code);
      const auto increment = custody_token ? bond::increment_of(custody_token->sym) : std::nullopt;
      if (!increment) {
         note(row.chain_code, row.token_code, row.epoch_index, bond_token_reason);
         return;
      }
      const auto covered =
         round_up_to(static_cast<uint128_t>(row.synd_total) + static_cast<uint128_t>(row.yield_total), *increment);
      if (!covered) {
         note(row.chain_code, row.token_code, row.epoch_index, covered_range_reason);
         return;
      }
      std::vector<char> statement = statement_of(row);
      const uint32_t window_sec = config ? config->window_sec : synd::DEFAULT_WINDOW_SEC;
      const auto refusal = bond::request_refusal(synd::BOND_ACCOUNT, self_, opp::envelope_statement::schema,
                                                statement, row.token_code, *covered, 0, window_sec);
      if (!refusal.empty()) {
         note(row.chain_code, row.token_code, row.epoch_index, refusal);
         return;
      }
      const uint64_t bounty =
         take_bounty(self_, row.token_code, custody_token->sym.code(), config ? config->bounty : uint64_t{0});
      // sysio.bond pulls the bounty from this contract's liq row, where the fee pot's share of it sat.
      action(active_of(self_), synd::BOND_ACCOUNT, requestkeep_action,
             std::make_tuple(self_, opp::envelope_statement::schema, std::move(statement), row.token_code, *covered,
                             bounty, window_sec))
         .send();
      row.state = synd::envelope_state::REQUESTED;
      action(active_of(self_), self_, syncenv_action,
             std::make_tuple(row.chain_code, row.token_code, row.epoch_index)).send();
   }

   /// Release the items of RELEASABLE envelope `row` in id order while the budget lasts; the envelope
   /// is DONE once none is left. An item of a flow that has stopped for this step is passed over
   /// without spending: it cannot move until a later step.
   void release_items(synd::envelope_row& row, const std::optional<synd::synd_config>& config,
                      const liq::currency_stats& st) {
      synd::items_t items(self_);
      bool          emptied = true;   // every item of the envelope is gone
      for (const auto& key : item_keys(row, emptied)) {
         if (!look()) {
            emptied = false;
            break;
         }
         auto item = items.try_get(key);
         if (!item) continue;
         // The kind is checked first: a YIELD item holds no shadow and is never settled.
         const bool is_yield = item->kind == synd::item_kind::YIELD;
         if (is_yield ? pair_.yield_stopped : pair_.synd_stopped) {
            emptied = false;
            continue;
         }
         if (!spend()) {
            emptied = false;
            break;
         }
         const uint64_t remaining = item->remaining;
         if (is_yield) {
            release_yield(*item, row, st);
         } else {
            release_syndication(*item, row, config, st);
         }
         if (item->remaining != remaining) pair_.moved = true;
         if (item->remaining == 0) {
            items.erase(key);
         } else {
            emptied = false;
            if (item->remaining != remaining) items.set(ram_payer, key, *item);
         }
      }
      if (emptied) row.state = synd::envelope_state::DONE;
   }

   /// The keys of envelope `row`'s items in id order, at most the budget and examinations left: collected
   /// first, because the walk rewrites or erases the rows it visits. Clears `emptied` when items are left
   /// past them.
   std::vector<synd::item_key> item_keys(const synd::envelope_row& row, bool& emptied) {
      synd::items_t               items(self_);
      const synd::item_key        first{.chain_code  = row.chain_code.value,
                                        .token_code  = row.token_code.value,
                                        .epoch_index = row.epoch_index,
                                        .id          = 0};
      std::vector<synd::item_key> keys;
      for (auto it = items.lower_bound(first); it != items.end(); ++it) {
         const synd::item_key& key = it.key();
         if (key.chain_code != first.chain_code || key.token_code != first.token_code ||
             key.epoch_index != first.epoch_index) {
            break;
         }
         if (keys.size() >= collectable()) {
            emptied = false;
            break;
         }
         keys.push_back(key);
      }
      return keys;
   }

   /// Release one tranche of syndication `item`: tick the pair's bucket, take `min(remaining, level)`,
   /// move its fee to the fee pot and the rest to the account the pubkey has linked now, with the WIRE
   /// the item banked, or into `parked`. Stops the pair's syndications when the bucket is unset or
   /// empty.
   void release_syndication(synd::item_row& item, synd::envelope_row& row,
                            const std::optional<synd::synd_config>& config, const liq::currency_stats& st) {
      if (pair_.synd_stopped) return;
      if (!config) {
         note(item.chain_code, item.token_code, item.epoch_index, unset_bucket_reason);
         pair_.synd_stopped = true;
         return;
      }
      synd::bucket_row bucket = tick_bucket(self_, item.chain_code, item.token_code,
                                            synd::bucket_direction::SYNDICATION, config->synd_burst,
                                            config->synd_refill, now_);
      const uint64_t tranche = std::min(item.remaining, bucket.level);
      bucket.level -= tranche;
      synd::buckets_t(self_).set(ram_payer,
                                 bucket_key_of(item.chain_code, item.token_code, synd::bucket_direction::SYNDICATION),
                                 bucket);
      if (tranche == 0) {
         note(item.chain_code, item.token_code, item.epoch_index, empty_bucket_reason);
         pair_.synd_stopped = true;
         return;
      }

      const uint64_t    fee  = fee_of(tranche, config->synd_fee_bps);
      const uint64_t    net  = tranche - fee;
      const symbol      sym  = st.supply.symbol;
      const symbol_code code = sym.code();
      const name        account = deliverable_account(self_, item.chain_kind, item.pubkey);
      uint64_t parked_batch_id = 0;
      if (account != name{}) {
         // Pull first -- nothing this release queues may touch this contract's liq row ahead of the
         // claim (custody obligation 3) -- then take the item's banked WIRE out of what the pool covers.
         synd::pool_row& pool   = pulled_pool(st);
         const uint64_t  banked = custody::settle_and_take(item.position, item.remaining, pool.pool,
                                                           synd::LIQ_ACCOUNT, code);
         synd::yieldpools_t(self_).set(ram_payer, synd::token_key{st.token_code.value}, pool);
         custody::settle_and_adjust(item.position, item.remaining, -static_cast<int64_t>(tranche), synd::LIQ_ACCOUNT,
                                    code);
         // What the pool could not cover stays banked on the item for its next tranche; once the item is
         // released whole it would be erased with it, so it moves to the pubkey's parked row instead,
         // which a later `sweep` pays once the pool covers it.
         if (item.remaining == 0 && item.position.owed_wire > 0) {
            park_shadow(self_, item.token_code, code, item.chain_kind, item.pubkey, 0, item.position.owed_wire,
                        principal_source::RELEASE);
            item.position.owed_wire = 0;
         }
         if (net > 0) {
            action(active_of(self_), synd::LIQ_ACCOUNT, settle_action,
                   std::make_tuple(self_, account, asset{static_cast<int64_t>(net), sym}))
               .send();
         }
         credit_owed(self_, account, code, banked);
      } else {
         // Parked: the shadow stays in this contract's row, and the WIRE the item banked moves with it.
         custody::settle_and_adjust(item.position, item.remaining, -static_cast<int64_t>(tranche), synd::LIQ_ACCOUNT,
                                    code);
         const uint64_t banked   = item.position.owed_wire;
         item.position.owed_wire = 0;
         parked_batch_id = park_shadow(self_, item.token_code, code, item.chain_kind, item.pubkey, net, banked,
                                       principal_source::RELEASE);
      }
      add_to_feepot(self_, item.token_code, code, fee);
      row.released = opp::safe::add_sat_u64(row.released, tranche);
      const auto destination = net == 0            ? synd::release_destination::FEE_ONLY
                               : account != name{} ? synd::release_destination::ACCOUNT
                                                   : synd::release_destination::PARKED;
      action(active_of(self_), self_, logrelease_action,
             std::make_tuple(synd::release_receipt{item.id, item.chain_code, item.token_code, item.epoch_index, tranche,
                                                   fee, net, item.remaining, destination, net > 0 ? account : name{},
                                                   parked_batch_id}))
         .send();
   }

   /// Release yield `item` whole into `sysio.liq`'s pending yield by `mintyield`: no fee and no
   /// budget. When the shadow's headroom, net of this step's earlier yield, cannot take it, the item
   /// stays and the pair's yields stop until a later step.
   void release_yield(synd::item_row& item, synd::envelope_row& row, const liq::currency_stats& st) {
      if (pair_.yield_stopped) return;
      const uint64_t room = liq::headroom_of(synd::LIQ_ACCOUNT, st);
      const uint64_t free = room > pair_.yield_reserved ? room - pair_.yield_reserved : 0;
      if (item.remaining > free) {
         note(item.chain_code, item.token_code, item.epoch_index, yield_headroom_reason);
         pair_.yield_stopped = true;
         return;
      }
      action(active_of(self_), synd::LIQ_ACCOUNT, mintyield_action,
             std::make_tuple(item.chain_code, item.token_code, item.remaining))
         .send();
      pair_.yield_reserved += item.remaining;
      row.released          = opp::safe::add_sat_u64(row.released, item.remaining);
      item.remaining        = 0;
   }

   /// Pull the pair's yield pool, once per step, and store it: before a path that sends nothing else
   /// to the pool queues an action that touches this contract's liq row of the token (custody
   /// obligation 3).
   void pull_first(const liq::currency_stats& st) {
      synd::yieldpools_t(self_).set(ram_payer, synd::token_key{st.token_code.value}, pulled_pool(st));
   }

   /// The yield pool of the pair's token, pulled once per step before anything the step queues
   /// touches this contract's liq row of the token.
   synd::pool_row& pulled_pool(const liq::currency_stats& st) {
      if (!pair_.pool) {
         synd::pool_row pool = synd::yieldpools_t(self_)
                                  .try_get(synd::token_key{st.token_code.value})
                                  .value_or(synd::pool_row{.token_code = st.token_code});
         custody::pull(pool.pool, synd::LIQ_ACCOUNT, self_, st.supply.symbol.code());
         pair_.pool = pool;
      }
      return *pair_.pool;
   }

   /// Whether pair `key` has an INVALID envelope not settled yet: read at issuance, after this walk's refreshes.
   bool settling(const synd::ledger_key& key) const {
      const auto lrow = synd::ledger_t(self_).try_get(key);
      return lrow && lrow->unsettled_invalid > 0;
   }

   bool                    underwriting_; ///< issuance pass independent of release budget and cursor
   step_caller             caller_;            ///< the action the step runs in
   name                    self_;              ///< this contract
   uint32_t                left_;              ///< work units left
   uint32_t                looks_;             ///< examinations left
   sysio::time_point_sec   now_;               ///< the time the buckets tick to
   bool                    frozen_;            ///< the `sysio.andon` cord is pulled: nothing leaves or burns
   pair_state              pair_;              ///< the pair being walked

};

/// The release pass, then the underwriting pass, each of `limit` work units, run by the contract `self` inside
/// `caller`.
void run_passes(name self, uint32_t limit, step_caller caller) {
   queue_step(self, limit, caller).run();
   queue_step(self, limit, caller, true).run();
}

/// Receipt payloads are authenticated by their immediate emitter, not a user-supplied signer.
void require_receipt_origin(name self) {
   require_auth(self);
   check(get_sender() == self, self_inline_receipt_msg);
}

} // anonymous namespace

// ---------------------------------------------------------------------------
//  Intake
// ---------------------------------------------------------------------------

void synd::onsynd(sysio::slug_name chain_code, uint32_t epoch_index, checksum256 digest, uint64_t sequence,
                  ChainKind chain_kind, std::vector<char> pubkey, sysio::slug_name token_code, uint64_t amount,
                  uint64_t total_syndicated) {
   require_auth(MSGCH_ACCOUNT);
   if (!pubkey_fits(chain_kind, pubkey)) {
      drop(onsynd_path, pubkey_misfit_reason);
      return;
   }
   const auto st = resolve_intake(onsynd_path, chain_code, token_code, amount);
   if (!st) return;
   const auto kind = outpost_kind(chain_code);
   if (!kind || *kind != chain_kind) {
      drop(onsynd_path, chain_kind_reason);
      return;
   }
   if (!envelope_accepts(get_self(), chain_code, token_code, epoch_index, digest)) {
      drop(onsynd_path, envelope_closed_reason);
      return;
   }
   if (!envelope_fits(onsynd_path, get_self(), *st, chain_code, epoch_index, amount, 0)) return;
   // Every check is behind us: the sequence is consumed only by a message that is held.
   if (!admit_sequence(chain_code, sequence, 0)) {
      drop(onsynd_path, replay_reason);
      return;
   }
   // The carried custody already holds this syndication: compare it with the outstanding after its mint.
   // resolve_intake bounded the amount by the headroom, so the sum stays within the asset range.
   check_custody(onsynd_path, *st, chain_code, epoch_index, sequence, item_kind::SYNDICATION, total_syndicated,
                 liq::outstanding_of(LIQ_ACCOUNT, *st) + amount);

   // The position is settled at balance 0 first, so it starts at the live index: the item earns
   // exactly what the shadow minted into this contract's row below earns, from now on.
   item_row item{
      .chain_code  = chain_code,
      .token_code  = token_code,
      .epoch_index = epoch_index,
      .kind        = item_kind::SYNDICATION,
      .chain_kind  = chain_kind,
      .pubkey      = std::move(pubkey),
      .amount      = amount,
   };
   custody::settle_and_adjust(item.position, item.remaining, static_cast<int64_t>(amount), LIQ_ACCOUNT,
                              st->supply.symbol.code());
   // Keep the source identity in the action trace even after the operational item is erased.
   const auto item_id = add_item(get_self(), item);
   add_to_envelope(get_self(), chain_code, token_code, epoch_index, digest, amount, 0);
   ensure_ledger(get_self(), chain_code, token_code);

   // resolve_intake verified every condition `mint` checks: the shadow exists and the amount is
   // positive and within its headroom. This contract is an account, so the mint cannot fail.
   action(active_of(get_self()), LIQ_ACCOUNT, mint_action, std::make_tuple(get_self(), token_code, amount)).send();
   action(active_of(get_self()), get_self(), logintake_action,
          std::make_tuple(intake_receipt{item_id, chain_code, token_code, epoch_index, digest, sequence, chain_kind,
                                         std::move(item.pubkey), amount}))
      .send();
}

void synd::onyield(sysio::slug_name chain_code, uint32_t epoch_index, checksum256 digest, uint64_t sequence,
                   uint64_t outpost_epoch, sysio::slug_name token_code, uint64_t amount,
                   uint64_t total_syndicated) {
   require_auth(MSGCH_ACCOUNT);
   const auto st = resolve_intake(onyield_path, chain_code, token_code, amount);
   if (!st) return;
   if (!envelope_accepts(get_self(), chain_code, token_code, epoch_index, digest)) {
      drop(onyield_path, envelope_closed_reason);
      return;
   }
   if (!envelope_fits(onyield_path, get_self(), *st, chain_code, epoch_index, 0, amount)) return;
   if (!admit_sequence(chain_code, sequence, outpost_epoch)) {
      drop(onyield_path, replay_reason);
      return;
   }
   // The report is held and mints nothing yet: compare with the outstanding as it stands.
   check_custody(onyield_path, *st, chain_code, epoch_index, sequence, item_kind::YIELD, total_syndicated,
                 liq::outstanding_of(LIQ_ACCOUNT, *st));

   // A number only: no shadow is minted for it. Its position still checkpoints the live index, settled
   // at balance 0, so a walk that settled it by mistake would credit nothing rather than the index's
   // whole history; every item walk checks the kind first all the same.
   item_row item{
      .chain_code  = chain_code,
      .token_code  = token_code,
      .epoch_index = epoch_index,
      .kind        = item_kind::YIELD,
      .amount      = amount,
      .remaining   = amount,
   };
   uint64_t no_shadow = 0;
   custody::settle_and_adjust(item.position, no_shadow, 0, LIQ_ACCOUNT, st->supply.symbol.code());
   add_item(get_self(), std::move(item));
   add_to_envelope(get_self(), chain_code, token_code, epoch_index, digest, 0, amount);
   ensure_ledger(get_self(), chain_code, token_code);
}

void synd::closeenv(sysio::slug_name chain_code, uint32_t epoch_index, checksum256 digest) {
   require_auth(MSGCH_ACCOUNT);
   // One envelope row per token at most: walk the outpost's shadow tokens, a set bounded by the
   // registry, rather than every envelope row the outpost ever produced.
   liq::stats  statstable(LIQ_ACCOUNT);
   envelopes_t envelopes(get_self());
   for (auto it = statstable.begin(); it != statstable.end(); ++it) {
      if (it->chain_code != chain_code) continue;
      const envelope_key key = envelope_key_of(chain_code, it->token_code, epoch_index);
      auto               row = envelopes.try_get(key);
      if (!row || row->state != envelope_state::OPEN) continue;
      if (row->digest != digest) {
         drop(closeenv_path, digest_reason);
         continue;
      }
      row->state = envelope_state::WAITING;
      envelopes.set(ram_payer, key, *row);
   }
   sync(CLOSEENV_QUEUE_LIMIT);
   run_passes(get_self(), CLOSEENV_QUEUE_LIMIT, step_caller::closeenv);
}

// ---------------------------------------------------------------------------
//  Configuration and the queue
// ---------------------------------------------------------------------------

void synd::setconfig(sysio::slug_name chain_code, sysio::slug_name token_code, uint32_t synd_fee_bps,
                     uint32_t desynd_fee_bps, uint64_t synd_burst, uint64_t synd_refill, uint64_t desynd_burst,
                     uint64_t desynd_refill, uint32_t window_sec, uint64_t bounty, uint64_t challenge_extra,
                     uint64_t min_desyndicate, uint64_t desynd_fee_flat, uint32_t custody_shortfall_bps) {
   require_auth(SYSTEM_ACCOUNT);
   check(outpost_kind(chain_code).has_value(), not_outpost_message.data());
   const auto st = liq::find_stat_by_token(LIQ_ACCOUNT, token_code);
   check(st.has_value(), no_shadow_reason.data());
   check(st->chain_code == chain_code, other_chain_reason.data());
   check(synd_fee_bps <= bond::BPS_DENOMINATOR && desynd_fee_bps <= bond::BPS_DENOMINATOR, fee_bps_message.data());
   check(custody_shortfall_bps <= max_custody_shortfall_bps, custody_bps_message.data());
   check(window_sec > 0, window_sec_message.data());
   for (const uint64_t amount : { synd_burst, synd_refill, desynd_burst, desynd_refill, bounty, challenge_extra }) {
      check(amount <= max_asset_amount, config_range_message.data());
   }

   syndconfig_t configs(get_self());
   check(min_desyndicate > 0 && min_desyndicate <= max_asset_amount &&
         (desynd_burst == 0 || min_desyndicate <= desynd_burst), min_desynd_config_message.data());
   // Below the minimum, so a minimum-size desyndication nets at least one base unit at 0 bps.
   check(desynd_fee_flat <= max_asset_amount && desynd_fee_flat < min_desyndicate, desynd_fee_flat_message.data());
   configs.set(ram_payer, config_key{.chain_code = chain_code.value, .token_code = token_code.value},
               synd_config{
                  .chain_code      = chain_code,
                  .token_code      = token_code,
                  .synd_fee_bps    = synd_fee_bps,
                  .desynd_fee_bps  = desynd_fee_bps,
                  .synd_burst      = synd_burst,
                  .synd_refill     = synd_refill,
                  .desynd_burst    = desynd_burst,
                  .desynd_refill   = desynd_refill,
                  .window_sec      = window_sec,
                  .bounty          = bounty,
                  .challenge_extra = challenge_extra,
                  .min_desyndicate = min_desyndicate,
                  .desynd_fee_flat = desynd_fee_flat,
                  .custody_shortfall_bps = custody_shortfall_bps,
               });
}

void synd::crank(uint32_t limit) {
   // Permissionless and never throwing: a step only moves what the rules already allow. The caller
   // does not choose the CPU this contract pays: a larger limit is clamped.
   limit = bounded_limit(limit);
   sync(limit);
   run_passes(get_self(), limit, step_caller::crank);
}

void synd::syncenv(sysio::slug_name chain_code, sysio::slug_name token_code, uint32_t epoch_index) {
   envelopes_t envelopes(get_self());
   const auto key = envelope_key_of(chain_code, token_code, epoch_index);
   auto row = envelopes.try_get(key);
   if (!row) return;
   if (synchronize(get_self(), *row)) envelopes.set(ram_payer, key, *row);
}

void synd::sync(uint32_t limit) {
   limit = bounded_limit(limit);
   if (limit == 0) return;
   syndstate_t state(get_self());
   auto stored = state.get_or_default(synd_state{});
   envelopes_t envelopes(get_self());
   std::vector<envelope_key> keys;
   auto it = envelopes.lower_bound(stored.sync_cursor);
   if (it == envelopes.end()) it = envelopes.begin();
   for (; it != envelopes.end() && keys.size() < limit; ++it) keys.push_back(it.key());
   const auto next = it == envelopes.end() ? envelope_key{} : it.key();
   if (next.chain_code != stored.sync_cursor.chain_code || next.token_code != stored.sync_cursor.token_code ||
       next.epoch_index != stored.sync_cursor.epoch_index) {
      stored.sync_cursor = next;
      state.set(stored, ram_payer);
   }
   for (const auto& key : keys) syncenv(sysio::slug_name{key.chain_code}, sysio::slug_name{key.token_code}, key.epoch_index);
}

void synd::pruneenv(sysio::slug_name chain_code, sysio::slug_name token_code, uint32_t limit) {
   ledger_t ledger(get_self());
   const ledger_key lkey{chain_code.value, token_code.value};
   auto state = ledger.try_get(lkey);
   if (!state || limit == 0) return;
   envelopes_t envelopes(get_self());
   items_t items(get_self());
   bond::requests_t requests(BOND_ACCOUNT);
   auto it = envelopes.lower_bound(envelope_key_of(chain_code, token_code, 0));
   uint32_t examined = 0;
   bool pruned = false;
   while (it != envelopes.end() && examined++ < limit) {
      const auto row = *it;
      if (row.chain_code != chain_code || row.token_code != token_code) break;
      if (row.state != envelope_state::DONE && row.state != envelope_state::INVALID) break;
      const bool dropped = row.state == envelope_state::INVALID && row.request_id == 0;
      if (!dropped && row.outcome == request_outcome::PENDING) break;
      const auto item = items.lower_bound(item_key{chain_code.value, token_code.value, row.epoch_index, 0});
      if (item != items.end() && item->chain_code == chain_code && item->token_code == token_code &&
          item->epoch_index == row.epoch_index) break;
      const auto request = requests.try_get(bond::request_key{row.request_id});
      if (request && !request->outcome_acknowledged) break;
      state->retained_from_epoch = uint64_t{row.epoch_index} + 1;
      it = envelopes.erase(it);
      pruned = true;
   }
   if (pruned) ledger.set(ram_payer, lkey, *state);
}

void synd::reconcile(sysio::slug_name chain_code, sysio::slug_name token_code, uint64_t reported) {
   require_auth(SYSTEM_ACCOUNT);
   const auto st = liq::find_stat_by_token(LIQ_ACCOUNT, token_code);
   check(st.has_value() && st->chain_code == chain_code, outpost_token_not_found_msg);
   mismatches_t incidents(get_self());
   const mismatch_key key{chain_code.value, token_code.value};
   check(incidents.contains(key), custody_incident_not_found_msg);
   check(reported >= liq::outstanding_of(LIQ_ACCOUNT, *st), custody_still_below_outstanding_msg);
   incidents.erase(key);
}

void synd::refundreturn(uint64_t request_id, name holder, sysio::slug_name token_code, uint64_t amount) {
   require_auth(SYSTEM_ACCOUNT);
   const return_key key{request_id};
   refunds_t        refunds(get_self());
   check(!refunds.contains(key), "return already refunded");

   returns_t pending(get_self());
   if (const auto row = pending.try_get(key)) {
      check(row->holder == holder && row->token_code == token_code && row->amount == amount,
            "refund does not match the outstanding return");
      // Before the outpost consumes the envelope carrying the return, the depot cannot stop its payout: a queued
      // DESYNDICATE_LIQ still ships, and a shipped one is paid or stored when the outpost processes it. A refund
      // then would pay the holder twice.
      check(row->sent_epoch >= first_sent_epoch, "return not yet sent to its outpost");
      check(row->sent_epoch <= consumed_epoch(row->chain_code),
            "outpost has not consumed the envelope carrying this return");
      pending.erase(key);
   } else {
      // Only a refund or `expire_consumed_returns` erases a row, and a refund leaves a receipt, so the outpost has
      // consumed the envelope of an issued id with neither.
      const synd_counters counters = syndcounters_t(get_self()).get_or_default(synd_counters{});
      check(request_id > 0 && request_id < counters.next_request_id, "return request id was never issued");
   }

   // The receipt, the erase and the mint share one transaction: a failed mint undoes all three.
   refunds.set(ram_payer, key, refund_row{
      .request_id = request_id, .holder = holder, .token_code = token_code, .amount = amount});
   action(active_of(get_self()), LIQ_ACCOUNT, mint_action, std::make_tuple(holder, token_code, amount)).send();
}

// dropenv - the escape hatch for an envelope the queue can never request.
//
// Every SYNDICATION item's remainder is burned out of this contract's liq row in one burn (the WIRE the
// items earned stays in the pool as slack), every item is erased, and the envelope
// is INVALID: the queue's next step counts it finished and moves `queue_epoch` past it. Nothing is
// pulled here, so the burn may touch this contract's liq row freely.
void synd::dropenv(sysio::slug_name chain_code, sysio::slug_name token_code, uint32_t epoch_index) {
   require_auth(SYSTEM_ACCOUNT);
   andon::check_clear(andon::ANDON_ACCOUNT);   // a burn: waits for the cord to clear
   envelopes_t        envelopes(get_self());
   const envelope_key key = envelope_key_of(chain_code, token_code, epoch_index);
   auto               row = envelopes.try_get(key);
   check(row.has_value(), no_envelope_message.data());
   check((row->state == envelope_state::OPEN || row->state == envelope_state::WAITING) && row->request_id == 0,
         dropenv_state_message.data());
   check(liq::find_stat_by_token(LIQ_ACCOUNT, token_code).has_value(), no_shadow_reason.data());

   items_t        items(get_self());
   const item_key first{.chain_code = chain_code.value, .token_code = token_code.value, .epoch_index = epoch_index,
                        .id = 0};
   uint64_t       unreleased = 0;
   for (auto it = items.lower_bound(first); it != items.end();) {
      const item_key& ikey = it.key();
      if (ikey.chain_code != first.chain_code || ikey.token_code != first.token_code ||
          ikey.epoch_index != first.epoch_index) {
         break;
      }
      if (it->kind == item_kind::SYNDICATION) unreleased = opp::safe::add_sat_u64(unreleased, it->remaining);
      it = items.erase(it);
   }
   if (unreleased > 0) {
      action(active_of(get_self()), LIQ_ACCOUNT, burn_action, std::make_tuple(token_code, unreleased)).send();
   }
   row->burned = opp::safe::add_sat_u64(row->burned, unreleased);
   row->state  = envelope_state::INVALID;
   envelopes.set(same_payer, key, *row);
   log_burn(get_self(), *row);
   note(chain_code, token_code, epoch_index, dropped_reason);
}

void synd::challenge(name challenger, sysio::slug_name chain_code, sysio::slug_name token_code,
                     uint32_t epoch_index) {
   const permission_level challenger_authority = opp::forwarded_authority(challenger);
   check(challenger != get_self() && challenger != BOND_ACCOUNT, challenger_role_msg.data());

   envelopes_t        envelopes(get_self());
   const envelope_key key = envelope_key_of(chain_code, token_code, epoch_index);
   auto               row = envelopes.try_get(key);
   check(row.has_value(), no_envelope_message.data());
   check(row->state != envelope_state::HELD, challenged_message.data());
   // A DONE envelope is challengeable too: its request may still be only BONDED, its window open, and
   // the bond exists exactly so that what was released can be taken back.
   check(row->state == envelope_state::REQUESTED || row->state == envelope_state::RELEASABLE ||
            row->state == envelope_state::DONE,
         unchallengeable_msg.data());

   // sysio.bond refuses a second hold; mirrored here, before anything is charged, in this contract's words.
   const auto req = find_request(get_self(), *row);
   check(req.has_value(), no_request_message.data());
   check(req->state != bond::request_state::HELD, challenged_message.data());
   // Only a fully bonded request: nothing releases before then, and a held request takes no more bonds, so
   // holding an under-bonded one would stop the pair until a judge rules.
   check(req->state != bond::request_state::OPEN, unbonded_message.data());
   check(req->state == bond::request_state::BONDED, request_final_message.data());

   const auto st = liq::find_stat_by_token(LIQ_ACCOUNT, token_code);
   check(st.has_value(), no_shadow_reason.data());
   const uint32_t hold_bps  = bond::bondconfig_t(BOND_ACCOUNT).get_or_default(bond::bond_config{}).hold_bps;
   const uint64_t hold_bond = bond::hold_bond_of(req->covered, hold_bps);
   syndconfig_t   configs(get_self());
   const auto     config = configs.try_get(config_key{.chain_code = chain_code.value, .token_code = token_code.value});
   const uint64_t extra  = config ? config->challenge_extra : 0;
   check(extra <= max_asset_amount - hold_bond, charge_range_message.data());
   const uint64_t charge = hold_bond + extra;
   check(charge > 0, zero_charge_message.data());

   action(challenger_authority, LIQ_ACCOUNT, transfer_action,
          std::make_tuple(challenger, get_self(), asset{static_cast<int64_t>(charge), st->supply.symbol},
                          std::string{challenge_memo}))
      .send();
   // sysio.bond pulls the hold bond back out of this contract's row, where the charge put it. The
   // challenger signs the hold too: it is the beneficiary, and the hold-bond escrow bills its RAM.
   action(std::vector<permission_level>{active_of(get_self()), challenger_authority}, BOND_ACCOUNT, hold_action,
          std::make_tuple(req->id, challenger))
      .send();

   // The row keeps the extra out of the fee pot until the ruling: a bounty could spend it there.
   row->state           = envelope_state::HELD;
   row->challenger      = challenger;
   row->challenge_extra = extra;
   envelopes.set(same_payer, key, *row);

   // The queue may already have moved past a DONE envelope: rewind it, so the next step refreshes the
   // held envelope and processes the ruling.
   ledger_t         ledger(get_self());
   const ledger_key lkey{.chain_code = chain_code.value, .token_code = token_code.value};
   auto             lrow = ledger.try_get(lkey);
   if (lrow && lrow->queue_epoch > epoch_index) {
      lrow->queue_epoch = epoch_index;
      ledger.set(same_payer, lkey, *lrow);
   }
}

// sweepyield - pull what sysio.liq owes this contract's row into the token's pool, and pay out the fee
// pot's share.
//
// The fee pot is protocol revenue, so the WIRE its position earned is the protocol's: it is taken out of
// the pool, as far as the pool covers it, and sent to `sysio`. The pull is queued first (custody
// obligation 3), so the WIRE the transfer sends has arrived by the time it runs. Caller-signed, so the
// checked pull and a plain transfer are allowed here.
void synd::sweepyield(sysio::slug_name token_code) {
   andon::check_clear(andon::ANDON_ACCOUNT);   // pays the fee pot's WIRE out to sysio
   const auto st = liq::find_stat_by_token(LIQ_ACCOUNT, token_code);
   check(st.has_value(), no_shadow_reason.data());
   const symbol_code code = st->supply.symbol.code();
   yieldpools_t      pools(get_self());
   const token_key   key{token_code.value};
   pool_row          pool   = pools.try_get(key).value_or(pool_row{.token_code = token_code});
   const bool        pulled = custody::pull(pool.pool, LIQ_ACCOUNT, get_self(), code) > 0;

   feepots_t pots(get_self());
   auto      pot      = pots.try_get(key);
   uint64_t  fee_wire = 0;
   if (pot) {
      const custody::position before = pot->position;
      fee_wire = custody::settle_and_take(pot->position, pot->balance, pool.pool, LIQ_ACCOUNT, code);
      if (pot->position.index_checkpoint != before.index_checkpoint ||
          pot->position.owed_wire != before.owed_wire) {
         pots.set(same_payer, key, *pot);
      }
   }
   if (pulled || fee_wire > 0) pools.set(ram_payer, key, pool);
   if (fee_wire > 0) {
      action(active_of(get_self()), TOKEN_ACCOUNT, transfer_action,
             std::make_tuple(get_self(), SYSTEM_ACCOUNT, asset{static_cast<int64_t>(fee_wire), liq::WIRE_SYM},
                             std::string{fee_yield_memo}))
         .send();
   }
}

// ---------------------------------------------------------------------------
//  The parked hold
// ---------------------------------------------------------------------------

void synd::sweep(name account, ChainKind chain_kind) {
   andon::check_clear(andon::ANDON_ACCOUNT);
   const auto pubkey = linked_pubkey(account, chain_kind);
   check(pubkey.has_value(), no_link_message.data());
   const name primary = deliverable_account(get_self(), chain_kind, *pubkey);
   check(primary != name{}, no_link_message.data());
   deliver_parked(primary, chain_kind, *pubkey);
}

void synd::linkswept(name account, ChainKind chain_kind, std::vector<char> pubkey) {
   require_auth(AUTHEX_ACCOUNT);
   // Inline from the user's own createlink: anything short of a deliverable pubkey returns quietly
   // rather than abort the link.
   if (!is_account(account) || !pubkey_fits(chain_kind, pubkey)) return;
   // Never abort the link: while the cord is pulled the parked balance stays for `sweep` after the clear.
   if (andon::pulled(andon::ANDON_ACCOUNT)) {
      sysio::print(std::string(frozen_linkswept_note));
      return;
   }
   const name recipient = chain_kind == ChainKind::CHAIN_KIND_EVM
      ? deliverable_account(get_self(), chain_kind, pubkey) : account;
   if (recipient != name{}) deliver_parked(recipient, chain_kind, pubkey);
}

// ---------------------------------------------------------------------------
//  Desyndication
// ---------------------------------------------------------------------------

synd::desynd_quote synd::quotedesynd(slug_name chain_code, slug_name token_code, uint64_t quantity) {
   return assert_desynd_fee(assert_desynd_config(get_self(), chain_code, token_code, quantity), quantity);
}

void synd::setevmpayout(name holder, sysio::slug_name chain_code, std::vector<char> address,
                        const signature& proof, uint64_t nonce) {
   require_auth(holder);
   check(outpost_kind(chain_code) == ChainKind::CHAIN_KIND_EVM, "payout destination requires an EVM outpost");
   evm_payouts_t payouts(get_self());
   const payout_key key{chain_code, holder};
   const auto current = payouts.try_get(key);
   check(!current || nonce > current->nonce, "payout proof nonce must increase");
   const auto pubkey = opp::verify_evm_wallet(get_self(), "setevmpayout"_n, holder, chain_code, address, proof, nonce);
   payouts.set(ram_payer, key, evm_payout{chain_code, holder, std::move(address),
                                      std::vector<char>(pubkey.begin(), pubkey.end()), nonce});
}

void synd::desyndicate(name holder, asset quantity, uint64_t max_fee) {
   desyndicate_to(holder, quantity, max_fee, nullptr);
}

void synd::desyndevm(name holder, asset quantity, uint64_t max_fee, std::vector<char> expected_address) {
   desyndicate_to(holder, quantity, max_fee, &expected_address);
}

void synd::desyndicate_to(name holder, asset quantity, uint64_t max_fee,
                          const std::vector<char>* expected_address) {
   const permission_level holder_authority = opp::forwarded_authority(holder);
   request_return(holder, quantity, max_fee, holder_authority, 0, nullptr, expected_address);
}

void synd::desyndorder(name holder, uint64_t id) {
   using namespace opp::swap_order;
   require_sender(swap_account);
   const auto order = orders(swap_account, holder.value).get(order_key{id}, "swap order: order not found");
   check(order.status == state::returning, "swap order: no output to return");
   request_return(holder, order.output, order.max_fee, {}, id, &order);
}

void synd::request_return(name holder, asset quantity, uint64_t max_fee, permission_level holder_authority,
                          uint64_t order_id, const opp::swap_order::order_record* order,
                          const std::vector<char>* expected_address) {
   andon::check_clear(andon::ANDON_ACCOUNT);
   check(quantity.is_valid() && quantity.amount > 0, quantity_message.data());
   liq::stats                statstable(LIQ_ACCOUNT);
   const liq::currency_stats st = statstable.get(liq::symbol_key{quantity.symbol.code().raw()},
                                                 no_symbol_message.data());
   check(quantity.symbol == st.supply.symbol, precision_message.data());

   const auto kind = outpost_kind(st.chain_code);
   check(kind.has_value(), not_outpost_message.data());
   auto pubkey = linked_pubkey(holder, *kind);
   if (*kind == ChainKind::CHAIN_KIND_EVM) {
      const auto payout = evm_payouts_t(get_self()).try_get(payout_key{st.chain_code, holder});
      if (expected_address) {
         check(payout && payout->address == *expected_address, "Ethereum payout destination changed or is unset");
         pubkey = payout->pubkey;
      } else if (order && payout) {
         check(payout->pubkey == order->destination.linked_key, "Ethereum payout destination changed");
         pubkey = payout->pubkey;
      } else {
         check(!payout, "use desyndevm with the expected Ethereum payout address");
         check(!pubkey || funding_account(*kind, *pubkey) == holder,
               "set an explicit Ethereum payout destination for this node account");
      }
   } else {
      check(!expected_address, "an Ethereum payout requires an EVM outpost");
   }
   check(pubkey.has_value(), holder_unlinked_msg.data());

   // The pair's desyndication bucket, ticked to now, must hold the whole quantity;
   // it drops by the whole quantity, the fee included.
   const uint64_t quantity_units = static_cast<uint64_t>(quantity.amount);
   const auto config = assert_desynd_config(get_self(), st.chain_code, st.token_code, quantity_units);
   const auto quote = assert_desynd_fee(config, quantity_units);
   check(quote.fee <= max_fee, desynd_max_fee_message.data());
   if (order) {
      check((*kind == opp::types::CHAIN_KIND_SVM && order->destination.linked_key.size() == opp::swap_order::solana_key_size) ||
            (*kind == opp::types::CHAIN_KIND_EVM && order->destination.linked_key.size() == opp::swap_order::ethereum_key_size),
            "swap order: wrong destination chain family");
      check(*pubkey == order->destination.linked_key, "swap order: linked wallet changed");
      // An explicit Ethereum payout authorizes receipt, while conversion can
      // spend the wallet's existing LIQ under its standing allowance.
      if (*kind == ChainKind::CHAIN_KIND_EVM) {
         check(funding_account(*kind, *pubkey) == holder,
               "swap order: Ethereum spending wallet must fund the holder");
      }
      check(quote.net >= static_cast<uint64_t>(order->min_return.amount), "swap order: net return below minimum");
   }
   bucket_row     bucket = tick_bucket(get_self(), st.chain_code, st.token_code, bucket_direction::DESYNDICATION,
                                       config.desynd_burst, config.desynd_refill, current_time_point());
   check(quantity_units <= bucket.level, desynd_budget_message.data());
   bucket.level -= quantity_units;
   buckets_t(get_self()).set(ram_payer, bucket_key_of(st.chain_code, st.token_code, bucket_direction::DESYNDICATION),
                             bucket);

   // The fee, basis points plus the flat part, stays in this contract as part of the fee pot; only the rest
   // is burned and released on the outpost. A zero fee leaves the whole quantity to burn; a fee of the whole
   // quantity or more leaves nothing to release and is refused before the subtraction.
   const uint64_t fee    = quote.fee;
   const uint64_t amount = quote.net;

   // The fee pot's position settles before the transfer that backs the fee arrives; no distribution runs
   // between this action and its inline transfer, so both settle at one index. The quantity moves to this
   // contract under `holder@active` and the net is burned out of this contract's row. sysio.liq
   // settles both rows first, so the holder keeps the yield it earned.
   add_to_feepot(get_self(), st.token_code, st.supply.symbol.code(), fee);
   if (order)
      action(active_of(get_self()), LIQ_ACCOUNT, opp::swap_order::order_move_action, std::make_tuple(holder, order_id)).send();
   else
      action(holder_authority, LIQ_ACCOUNT, transfer_action,
             std::make_tuple(holder, get_self(), quantity, std::string{desyndicate_memo})).send();
   action(active_of(get_self()), LIQ_ACCOUNT, burn_action, std::make_tuple(st.token_code, amount)).send();

   syndcounters_t counters(get_self());
   synd_counters  c          = counters.get_or_default(synd_counters{});
   check(c.next_request_id < std::numeric_limits<uint64_t>::max(), return_request_id_space_exhausted_msg);
   const uint64_t request_id = c.next_request_id++;
   counters.set(c, ram_payer);

   expire_consumed_returns(get_self(), st.chain_code);
   const return_row row{
      .request_id = request_id,
      .holder = holder,
      .chain_code = st.chain_code,
      .token_code = st.token_code,
      .chain_kind = *kind,
      .pubkey = *pubkey,
      .amount = amount,
   };
   returns_t(get_self()).set(ram_payer, return_key{request_id}, row);

   if (order) {
      // ordmove and burn do not notify other contracts. The requested burn
      // is the only change to outstanding before the queued message runs.
      // Queue beside those actions so an inline keeper fits the default depth.
      const auto outstanding = liq::outstanding_of(LIQ_ACCOUNT, st);
      check(outstanding >= amount, "swap order: burn exceeds outstanding LIQ");
      queue_desyndication(row, outstanding - amount);
      action(active_of(get_self()), opp::swap_order::swap_account, opp::swap_order::order_done_action,
             std::make_tuple(holder, order_id, static_cast<int64_t>(amount))).send();
   } else {
      // The holder-authorized transfer can reenter through notifications.
      // Read live outstanding after this return and any nested burns have run.
      action(active_of(get_self()), get_self(), emitdesynd_action, std::make_tuple(request_id)).send();
   }
}

void synd::emitdesynd(uint64_t request_id) {
   require_receipt_origin(get_self());
   const auto row = returns_t(get_self()).get(return_key{request_id}, "outstanding return not found");
   const auto st = liq::find_stat_by_token(LIQ_ACCOUNT, row.token_code);
   check(st.has_value(), no_shadow_reason.data());
   queue_desyndication(row, liq::outstanding_of(LIQ_ACCOUNT, *st));
}

void synd::queue_desyndication(const return_row& row, uint64_t outstanding) {
   opp::attestations::DesyndicateLIQ msg;
   msg.chain_code = row.chain_code.value;
   msg.user       = opp::types::ChainAddress{row.chain_kind, row.pubkey};
   msg.amount     = opp::types::TokenAmount{row.token_code.value, static_cast<int64_t>(row.amount)};
   msg.request_id = row.request_id;
   msg.total_syndicated = outstanding;
   // `no_size{}`: raw protobuf bytes, the form the outpost decodes the attestation `data` field as
   // (the same encoding sysio.opreg's emitters use).
   std::vector<char> encoded;
   auto              out = zpp::bits::out{encoded, zpp::bits::no_size{}};
   (void)out(msg);

   action(active_of(get_self()), MSGCH_ACCOUNT, queueout_action,
          std::make_tuple(row.chain_code.value, AttestationType::ATTESTATION_TYPE_DESYNDICATE_LIQ, encoded))
      .send();
}

void synd::retsent(sysio::slug_name chain_code, uint32_t epoch_index, std::vector<uint64_t> request_ids) {
   require_auth(MSGCH_ACCOUNT);
   returns_t pending(get_self());
   for (const uint64_t request_id : request_ids) {
      const return_key key{request_id};
      auto             row = pending.try_get(key);
      if (!row.has_value()) {
         drop(retsent_path, return_resolved_reason);
         continue;
      }
      if (row->chain_code != chain_code) {
         drop(retsent_path, return_outpost_reason);
         continue;
      }
      if (row->sent_epoch != 0) {
         drop(retsent_path, return_stamped_reason);
         continue;
      }
      row->sent_epoch = epoch_index;
      pending.set(ram_payer, key, *row);
   }
}

// ---------------------------------------------------------------------------
//  Launch ingestion
// ---------------------------------------------------------------------------

void synd::importsynd(sysio::slug_name chain_code, sysio::slug_name token_code, std::vector<import_credit> credits) {
   opp::require_privileged_self();
   check(epoch::in_bootstrap_window(), window_message.data());
   syndstate_t state(get_self());
   check(!state.get_or_default(synd_state{}).import_complete, finalized_message.data());
   const auto st = liq::find_stat_by_token(LIQ_ACCOUNT, token_code);
   check(st.has_value(), no_shadow_reason.data());
   check(st->chain_code == chain_code, other_chain_reason.data());
   const auto kind = outpost_kind(chain_code);
   check(kind.has_value(), not_outpost_message.data());

   for (const auto& credit : credits) {
      check(pubkey_fits(*kind, credit.pubkey), pubkey_misfit_reason.data());
      if (credit.amount == 0) continue;
      check(credit.amount <= static_cast<uint64_t>(opp::safe::depot_amount_max), amount_range_reason.data());
      credit_by_pubkey(token_code, st->supply.symbol.code(), *kind, credit.pubkey, credit.amount);
   }
}

void synd::importdone() {
   opp::require_privileged_self();
   syndstate_t state(get_self());
   synd_state  st = state.get_or_default(synd_state{});
   check(!st.import_complete, finalized_message.data());
   st.import_complete = true;
   state.set(st, ram_payer);
}

// ---------------------------------------------------------------------------
//  Internals
// ---------------------------------------------------------------------------

bool synd::admit_sequence(sysio::slug_name chain_code, uint64_t sequence, uint64_t outpost_epoch) {
   syndcursors_t    cursors(get_self());
   const cursor_key key{chain_code.value};
   const auto       cursor = cursors.try_get(key);
   if (cursor && sequence <= cursor->last_sequence) return false;
   synd_cursor updated = cursor.value_or(synd_cursor{.chain_code = chain_code});
   updated.last_sequence = sequence;
   if (outpost_epoch != 0) updated.last_epoch = outpost_epoch;
   cursors.set(ram_payer, key, updated);
   return true;
}

void synd::check_custody(std::string_view path, const liq::currency_stats& st, sysio::slug_name chain_code,
                         uint32_t epoch_index, uint64_t sequence, item_kind kind, uint64_t reported,
                         uint64_t expected) {
   if (reported >= expected) {
      if (reported > expected)
         sysio::print("sysio.synd::", std::string(path), std::string(excess_verdict), reported,
                      std::string(outstanding_label), expected, "\n");
      return;
   }

   const auto config = syndconfig_t(get_self()).try_get(
      config_key{.chain_code = chain_code.value, .token_code = st.token_code.value});
   const uint32_t tolerance_bps = config ? config->custody_shortfall_bps : 0;
   // Compare exact ratios with widened integer products: no overflow, floating point or rounding up
   // of sub-unit tolerances. `reported < expected` above makes subtraction safe.
   if (static_cast<uint128_t>(expected - reported) * bond::BPS_DENOMINATOR <=
       static_cast<uint128_t>(expected) * tolerance_bps) {
      sysio::print("sysio.synd::", std::string(path), std::string(tolerated_verdict), reported,
                   std::string(outstanding_label), expected, "\n");
      return;
   }

   sysio::print("sysio.synd::", std::string(path), std::string(shortfall_verdict), reported,
                std::string(outstanding_label), expected, "\n");
   // Replace current evidence for this pair; never accumulate historical shortfall rows.
   mismatches_t(get_self()).set(ram_payer, mismatch_key{.chain_code = chain_code.value, .token_code = st.token_code.value},
                                mismatch_row{
                                   .chain_code  = chain_code,
                                   .token_code  = st.token_code,
                                   .epoch_index = epoch_index,
                                   .sequence    = sequence,
                                   .kind        = kind,
                                   .reported    = reported,
                                   .expected    = expected,
                                   .at          = time_point_sec(current_time_point()),
                                });

   // Privileged inline execution bypasses authority checks, but the declared
   // permission must exist. Andon's active permission exists from account creation.
   if (andon::pulled(andon::ANDON_ACCOUNT)) {
      sysio::print("sysio.synd::", std::string(path), std::string(cord_already_note), "\n");
      return;
   }
   const std::string reason = std::string(shortfall_reason) + chain_code.to_string() + std::string(reason_separator) +
                              st.token_code.to_string() + std::string(sequence_label) + std::to_string(sequence);
   sysio::print("sysio.synd::", std::string(path), std::string(cord_pulled_note), reason, "\n");
   action(active_of(andon::ANDON_ACCOUNT), andon::ANDON_ACCOUNT, pull_action, std::make_tuple(reason)).send();
}

void synd::deliver_parked(name account, ChainKind chain_kind, const std::vector<char>& pubkey) {
   liq::stats   statstable(LIQ_ACCOUNT);
   parkeds_t    parked(get_self());
   yieldpools_t pools(get_self());
   for (auto it = statstable.begin(); it != statstable.end(); ++it) {
      const parked_key key = parked_key_of(it->token_code, chain_kind, pubkey);
      const auto       row = parked.try_get(key);
      if (!row) continue;
      const symbol      sym = it->supply.symbol;
      const symbol_code code = sym.code();

      // Pull first -- nothing this delivery queues may touch this contract's liq row ahead of the
      // claim (custody obligation 3) -- then take the row's banked WIRE out of what the pool covers.
      const token_key pkey{it->token_code.value};
      pool_row        pool = pools.try_get(pkey).value_or(pool_row{.token_code = it->token_code});
      custody::pull(pool.pool, LIQ_ACCOUNT, get_self(), code);
      parked_row     settled = *row;
      const uint64_t banked  = custody::settle_and_take(settled.position, settled.balance, pool.pool, LIQ_ACCOUNT,
                                                       code);
      pools.set(ram_payer, pkey, pool);
      // Whatever the pool could not cover (flooring dust of this contract's liq row, custody
      // obligation 5) stays banked: the row is kept at balance 0 with it, and a later delivery pays it
      // once the pool covers it. With nothing left the row goes.
      const uint64_t balance = settled.balance;
      if (settled.position.owed_wire > 0) {
         settled.balance = 0;
         settled.batch_id = 0;
         settled.unattributed = 0;
         parked.set(ram_payer, key, settled);
      } else {
         parked.erase(key);
      }

      if (balance > 0) {
         action(active_of(get_self()), LIQ_ACCOUNT, settle_action,
                std::make_tuple(get_self(), account, asset{static_cast<int64_t>(balance), sym}))
            .send();
         action(active_of(get_self()), get_self(), logparked_action,
                std::make_tuple(parked_receipt{row->batch_id, it->token_code, chain_kind, pubkey, account, balance,
                                               row->unattributed}))
            .send();
      }
      credit_owed(get_self(), account, code, banked);
   }
}

void synd::credit_by_pubkey(sysio::slug_name token_code, symbol_code sym, ChainKind chain_kind,
                            const std::vector<char>& pubkey, uint64_t amount) {
   const name account = deliverable_account(get_self(), chain_kind, pubkey);
   if (account != name{}) {
      action(active_of(get_self()), LIQ_ACCOUNT, mint_action, std::make_tuple(account, token_code, amount)).send();
      return;
   }
   // Parked: the position settles at the live index before the balance grows, and the shadow it
   // attributes arrives in this contract's own row by the mint sent right after (custody
   // obligation 0).
   park_shadow(get_self(), token_code, sym, chain_kind, pubkey, amount, 0, principal_source::IMPORT);
   action(active_of(get_self()), LIQ_ACCOUNT, mint_action, std::make_tuple(get_self(), token_code, amount)).send();
}

void synd::logintake(intake_receipt) {
   require_receipt_origin(get_self());
}

void synd::logrelease(release_receipt) {
   require_receipt_origin(get_self());
}

void synd::logparked(parked_receipt) {
   require_receipt_origin(get_self());
}

void synd::logburn(burn_receipt) {
   require_receipt_origin(get_self());
}

} // namespace sysio
