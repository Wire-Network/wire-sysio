#include <fc/log/logger.hpp>
#include <fc/crypto/sha256.hpp>
#include <fc/int128.hpp>
#include <fc/io/json.hpp>
#include <fc/slug_name.hpp>
#include <fc/variant_object.hpp>
#include <boost/endian/conversion.hpp>
#include <magic_enum/magic_enum.hpp>
#include <algorithm>
#include <array>
#include <format>
#include <functional>
#include <future>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string_view>
#include <thread>

#include "async_action_completion.hpp"
#include "chain_epochs.hpp"
#include "economic_clock.hpp"
#include "group_election.hpp"
#include "role_config.hpp"
#include "served_chains.hpp"
#include "synd_crank.hpp"
#include "underwriter.hpp"
#include "yield_cranks.hpp"

#include <sysio/batch_operator_plugin/batch_operator_plugin.hpp>
#include <sysio/batch_operator_plugin/depot_ops.hpp>
#include <sysio/batch_operator_plugin/outpost_epoch_lookup.hpp>
#include <sysio/batch_operator_plugin/outpost_opp_job.hpp>
#include <sysio/opp/depot/chains_registry.hpp>
#include <sysio/opp/depot/opreg_status.hpp>
#include <sysio.opreg/opreg_constants.hpp>
#include <sysio/chain/abi_serializer.hpp>
#include <sysio/chain/plugin_interface.hpp>
#include <sysio/chain/subjective_billing.hpp>
#include <sysio/chain/transaction.hpp>
#include <sysio/chain_plugin/chain_plugin.hpp>
#include <sysio/opp/opp.hpp>
#include <sysio/opp/attestations/attestations.pb.h>
#include <sysio/outpost_ethereum_client_plugin/outpost_ethereum_client.hpp>
#include <sysio/outpost_solana_client_plugin/outpost_solana_client.hpp>

namespace sysio {

using namespace chain_apis;
using namespace sysio::opp::types;
namespace eth = fc::network::ethereum;
namespace sol = fc::network::solana;

namespace {
   /// `--batch-epoch-poll-ms` default: the longest interval between the relay's polls of a chain (the cadence of a
   /// chain at the default 360 s epoch), and the poll interval of the depot cranks and the underwriter.
   constexpr fc::microseconds EPOCH_POLL        = fc::seconds(15);
   /// How often each outpost relay follows what its outpost emits (`--batch-outpost-follow-ms`): a third of a
   /// 12-second Ethereum slot. Following reads from a block cursor, so the spacing bounds only how stale what it
   /// holds may be; no block is skipped at any spacing.
   constexpr fc::microseconds OUTPOST_FOLLOW_POLL = fc::seconds(4);
   /// Minimum spacing between this operator's `sysio.swap::tickyield` pushes per
   /// yield pool (`--batch-yield-tick-interval-ms`).
   constexpr fc::microseconds YIELD_TICK_INTERVAL = fc::minutes(1);

   /// `d` in whole milliseconds, the unit of the `-ms` options and of cron schedules.
   constexpr uint32_t whole_milliseconds(fc::microseconds d) {
      return static_cast<uint32_t>(d.count() / fc::milliseconds(1).count());
   }
   /// First retry spacing of this operator's `sysio.kicker::kick` pushes per LIQ
   /// token (`--batch-kick-interval-ms`). `kick_due` already withholds every push
   /// the rows show cannot pay; this bounds the retries of one that still did not
   /// (an Andon hold, a gift below `min_gift`), doubling per unpaid attempt.
   constexpr fc::microseconds KICK_INTERVAL = fc::minutes(1);
   /// Longest wait between this operator's unpaid kick attempts on one pool.
   constexpr fc::microseconds KICK_RETRY_CEILING = batch_operator_detail::kicker::max_retry_wait;
   /// `--batch-kick-crank` default: on, like every other depot crank, which
   /// runs whenever its contract is deployed.
   constexpr bool KICK_CRANK_ENABLED = true;

   /// Minimum private cron-service thread count even when 0 outposts are
   /// discovered at startup — keeps `epoch_tick` viable so a cold-sync node
   /// that finds outposts later still responds.
   constexpr std::size_t MIN_CRON_THREADS = 5;
   /// Inbound, outbound, backlog and follow cron entries for each relayed outpost. Each holds a pool thread while
   /// it runs (the follow entry for up to the delivery timeout on a slow log scan), so the pool has one per entry.
   constexpr std::size_t OPP_CRON_JOBS_PER_OUTPOST = 4;
   /// The plugin-wide epoch polling cron entry.
   constexpr std::size_t EPOCH_TICK_CRON_JOBS = 1;
   /// The depot cranks' polling cron entry (disputes, economic clock, yield).
   constexpr std::size_t CRANK_CRON_JOBS = 1;
   /// The underwriter's polling cron entry.
   constexpr std::size_t UNDERWRITER_CRON_JOBS = 1;
   /// The kick crank's polling cron entry.
   constexpr std::size_t KICK_CRON_JOBS = 1;
   /// Exact secondary-index lookups should return at most the matching row.
   constexpr uint32_t EXACT_LOOKUP_LIMIT = 1;
   /// Rows per page of a secondary-index range read (`read_index_range`), which pages until the range is done.
   constexpr uint32_t RANGE_PAGE_ROWS = 50;
   /// How long past the head block's time a pushed transaction stays valid.
   constexpr fc::microseconds PUSH_EXPIRATION = fc::seconds(30);
   /// How long a depot read, or a depot push tied to no one chain, may take: a push is not waited on past its
   /// expiration. A chain's own pushes take its delivery timeout (`batch_operator_detail::derive_cadence`).
   constexpr fc::microseconds DEPOT_CALL_TIMEOUT = PUSH_EXPIRATION;

   /// Work units per `sysio.synd::crank`; the contract clamps its own work and examination budgets.
   constexpr uint32_t UNDERWRITER_CRANK_LIMIT = 16;
   /// Requests one `sysio.bond::prune` examines (at most sysio.bond's MAX_PRUNE_LIMIT), and envelopes one
   /// `sysio.synd::pruneenv` acts on.
   constexpr uint32_t UNDERWRITER_PRUNE_LIMIT = 64;
   /// Spacing of the underwriter's housekeeping: its prunes, and its claims of what a forfeited bond earned.
   constexpr fc::microseconds UNDERWRITER_HOUSEKEEPING_INTERVAL = fc::minutes(10);
   /// Spacing of the underwriter's rebuild of its outpost clients from `sysio.chains`.
   constexpr fc::microseconds UNDERWRITER_CLIENTS_INTERVAL = fc::minutes(1);
   /// Fallback spacing when no epoch, trace, accept/approve or outcome-sync trigger requests a crank.
   constexpr fc::microseconds UNDERWRITER_IDLE_CRANK_INTERVAL = fc::minutes(5);
   /// What a signer signs at startup to show that its signatures recover to its own key.
   constexpr std::string_view SIGNER_PROBE = "batch_operator_plugin signer probe";
   /// A `kv::global` singleton table holds exactly one row.
   constexpr uint32_t SINGLETON_ROW_LIMIT = 1;
   /// Why a relay job is dropped: its chain is no longer relayed, or `sysio.msgch::deliver` refuses the operator's own
   /// status on every chain.
   constexpr std::string_view JOB_DROP_UNRELAYED      = "unrelayed";
   constexpr std::string_view JOB_DROP_REFUSED_STATUS = "refused-status";

   // ── WIRE contract identifiers (actions, tables, indexes, field names) ──
   // Centralised so a contract rename/refactor shows up as one search hit,
   // and so we can't accidentally query "envelopes" when the contract was
   // renamed to something else.

   namespace msgch {
      constexpr auto account             = batch_operator_detail::consensus::account;
      constexpr auto table_envelopes     = "envelopes";
      constexpr auto table_outenvelopes  = "outenvelopes";
      constexpr auto table_outpcons      = batch_operator_detail::consensus::table_outpcons;
      constexpr auto action_deliver      = "deliver";
      constexpr auto action_chkcons      = "chkcons";
      /// Field names on `envelope_entry` / `outbound_envelope` rows.
      namespace field {
         constexpr auto chain_code     = "chain_code";
         constexpr auto epoch_index    = "epoch_index";
         constexpr auto status         = "status";
         constexpr auto raw_envelope   = "raw_envelope";
         constexpr auto envelope_hash  = "envelope_hash";
         constexpr auto batch_op_name  = batch_operator_detail::envelope_batch_op_field;
         constexpr auto data           = "data";
      }
   }

   // The awareness poll that gates chkcons, the cranks and the relay jobs reads `operators::status`; the relayed chains
   // come from this operator's `servchains` rows. The `OperatorStatus` spellings and the `is_active` and delivery
   // decisions live in `sysio/opp/depot/opreg_status.hpp`.
   namespace opreg = sysio::opreg_names;

   /// The per-chain consensus epoch tables (`chain_epochs.hpp`).
   namespace epoch = batch_operator_detail::epoch;

   namespace chalg {
      constexpr auto account           = "sysio.chalg";
      constexpr auto table_disputes    = "disputes";
      constexpr auto action_chkdispute = "chkdispute";
      /// Field names on `dispute_entry` rows, plus the `chkdispute` action arg.
      namespace field {
         constexpr auto id         = "id";
         constexpr auto status     = "status";
         constexpr auto dispute_id = "dispute_id";
      }
   }

   /// Chain registry was split out of `sysio.epoch` onto its own
   /// `sysio.chains` contract. The `outposts` table was replaced by the
   /// `chains` KV table, keyed by slug_name (uint64 packed). Field spellings
   /// live in the shared `sysio/opp/depot/chains_registry.hpp` row view.
   namespace chains = sysio::opp::depot::chains;

   namespace uw = batch_operator_detail::underwriter;

   using batch_operator_detail::pushed_action;

   /// Every action the relay pushes whatever its options: `<operator>@active` must be allowed to declare each one
   /// (`linkauth`).
   constexpr std::array RELAY_ACTIONS{
      pushed_action{msgch::account, msgch::action_deliver},
      pushed_action{msgch::account, msgch::action_chkcons},
      pushed_action{batch_operator_detail::backlog::account, batch_operator_detail::backlog::action_reportqueue},
      pushed_action{chalg::account, chalg::action_chkdispute},
      pushed_action{batch_operator_detail::economy::account, batch_operator_detail::economy::action_tickeconomy},
      pushed_action{batch_operator_detail::swap::account, batch_operator_detail::swap::action_tickyield},
      pushed_action{batch_operator_detail::liq::account, batch_operator_detail::liq::action_queueyield},
   };
   /// What the relay pushes only while the kick crank is on (`--batch-kick-crank`).
   constexpr pushed_action KICK_ACTION{batch_operator_detail::kicker::account,
                                       batch_operator_detail::kicker::action_kick};

   /// Every action the underwriter pushes: its permission must be allowed to declare each one (`linkauth`).
   constexpr std::array UNDERWRITER_ACTIONS{
      pushed_action{uw::bond::account, uw::bond::action_accept},
      pushed_action{uw::bond::account, uw::bond::action_approve},
      pushed_action{uw::bond::account, uw::bond::action_claim},
      pushed_action{uw::bond::account, uw::bond::action_prune},
      pushed_action{uw::synd::account, uw::synd::action_crank},
      pushed_action{uw::synd::account, uw::synd::action_pruneenv},
   };

   /// The contracts the underwriter reads and pushes to; it idles until every one runs code. Not `sysio.andon`:
   /// until that runs code there is no cord to pull.
   constexpr std::array UNDERWRITER_CONTRACTS{uw::bond::account, uw::synd::account,
                                              batch_operator_detail::liq::account};
}

using batch_operator_detail::outpost_descriptor;
using batch_operator_detail::unserviceable_chain;

namespace {
   /// The remote contract identities a relay job or an underwriter client was built for, so a `setoutpost`
   /// redeploy is noticed and the job or client rebuilt.
   struct outpost_deployment {
      std::string opp_addr;
      std::string opp_inbound_addr;

      explicit outpost_deployment(const outpost_descriptor& op)
         : opp_addr(op.opp_addr)
         , opp_inbound_addr(op.opp_inbound_addr) {}

      /// Whether `op` still names this deployment.
      bool matches(const outpost_descriptor& op) const {
         return op.opp_addr == opp_addr && op.opp_inbound_addr == opp_inbound_addr;
      }
   };

   /// An outpost client the underwriter verifies with, and the deployment it was built for.
   struct built_outpost_client {
      std::shared_ptr<sysio::outpost_client> client;
      outpost_deployment                     deployment;
   };

   /// A `sysio.liq` shadow, as the underwriter uses it.
   struct liq_token {
      chain::symbol symbol;           ///< the shadow's symbol: its caps and balances are in it
      fc::slug_name chain_code{};     ///< the outpost whose token it shadows
   };

   /// The authorization a role declares on its depot actions and the signature provider whose key alone satisfies
   /// it, resolved once the node is synced (`impl::resolve_signer`).
   struct signer {
      chain::permission_level            auth;
      fc::crypto::signature_provider_ptr provider;
   };

   /// The descriptor of `chain_code` in `outposts`, or nullptr when it is not there.
   const outpost_descriptor* find_outpost(const std::vector<outpost_descriptor>& outposts, uint64_t chain_code) {
      const auto it = std::ranges::find(outposts, chain_code, &outpost_descriptor::id);
      return it == outposts.end() ? nullptr : &*it;
   }

   /// `find_outpost` by the chain's registry code as a slug.
   const outpost_descriptor* find_outpost(const std::vector<outpost_descriptor>& outposts, fc::slug_name chain_code) {
      return find_outpost(outposts, chain_code.value);
   }

   /// Whether `account` runs code. Call from a read window.
   bool runs_code(const chain::controller& controller, std::string_view account) {
      const chain::account_metadata_object* meta = controller.find_account_metadata(chain::name(account));
      return meta != nullptr && meta->code_hash != chain::digest_type();
   }

   /// "request <id> (<chain> <token> epoch <n>)", or "request <id>" when its statement does not decode.
   std::string describe(const uw::request& r) {
      const std::optional<uw::envelope_statement> s = uw::decode_statement(r.statement);
      if (!s) return std::format("request {}", r.id);
      return std::format("request {} ({} {} epoch {})", r.id, s->chain_code.to_string(), s->token_code.to_string(),
                         s->epoch_index);
   }
}

// ---------------------------------------------------------------------------
//  Implementation
// ---------------------------------------------------------------------------
struct batch_operator_plugin::impl {
   // Configuration
   chain::name  operator_account;
   /// Derived from `operator_account` at plugin_initialize: the relay runs iff
   /// an account was configured. There is no separate enable flag.
   bool         enabled             = false;
   fc::microseconds epoch_poll          = EPOCH_POLL;
   fc::microseconds outpost_follow_poll = OUTPOST_FOLLOW_POLL;
   fc::microseconds yield_tick_interval = YIELD_TICK_INTERVAL;

   /// `account@permission` the underwriter bonds and claims as (`batch-underwriter-account`).
   chain::permission_level underwriter_auth;
   /// Derived from `underwriter_auth` at plugin_initialize: the underwriter runs iff an account was configured,
   /// with or without the relay.
   bool                    underwriter_enabled = false;
   /// Explicit exposure policies by shadow symbol code; default-created entries disable underwriting.
   std::map<chain::symbol_code, batch_operator_detail::exposure_policy> underwriter_exposure_policies;

   /// The relay's and the underwriter's signers, resolved by `resolve_signers` once the node is synced.
   std::optional<signer> relay_signer;
   std::optional<signer> underwriter_signer;

   /// What the underwriter reads in a read window every pass (`refresh_underwriter_chain_view`), acting on the last
   /// reading: whether the contracts it needs run code (`UNDERWRITER_CONTRACTS`), whether `sysio.andon` does, the head
   /// block's time, and whether its key still satisfies its permission.
   std::atomic<bool>           underwriter_contracts_deployed{false};
   std::atomic<bool>           andon_deployed{false};
   std::atomic<fc::time_point> underwriter_head_time{};
   std::atomic<bool>           underwriter_signer_valid{true};
   /// Whether the relay's key still satisfies `<operator>@active`, read with the yield contracts' presence.
   std::atomic<bool>           relay_signer_valid{true};

   // Underwriter state, see `underwriter_tick`. Touched only from the underwriter's cron job.
   std::map<fc::slug_name, built_outpost_client> underwriter_clients;   ///< by outpost chain code
   fc::time_point                           underwriter_clients_at;   ///< last rebuild of `underwriter_clients`
   fc::time_point                           underwriter_housekeeping_at;   ///< last housekeeping
   uw::synd_crank_state                     underwriter_crank;
   /// The lowest `sysio.bond::requests` id the next pass reads (`underwriter::next_scan_start`); 0 reads them all.
   uw::request_id_t                         underwriter_scan_from = 0;
   /// Where the underwriter's prunes are in their walk of `sysio.bond::requests` (`underwriter::prune_sweep`).
   uw::prune_sweep                          underwriter_prune_sweep;
   /// Every request the underwriter bonded, until its request row is pruned (`underwriter::remember_bonded`).
   std::set<uw::request_id_t>               underwriter_bonded;
   /// Submitted accepts not yet accounted for by the irreversible view, including uncertain submissions.
   uw::pending_accept_map                  underwriter_pending_accepts;
   /// Startup quarantine in LIB time: transactions from a previous process may still be live.
   std::optional<fc::time_point_sec>        underwriter_accepts_after;
   /// Which forfeit stops bonding (`underwriter::forfeit_watch`).
   uw::forfeit_watch                        underwriter_forfeits;
   /// `--batch-kick-crank`: whether this operator pushes `sysio.kicker::kick`.
   bool         kick_crank_enabled = KICK_CRANK_ENABLED;
   /// `--batch-kick-interval-ms`: the first retry spacing of an unpaid kick (`kick_backoff`).
   fc::microseconds kick_interval = KICK_INTERVAL;

   // Yield cranks -- see `crank_yield` and `kick_tick`.
   /// Whether `sysio.swap` and `sysio.liq` run code, refreshed off the read-only
   /// executor queue every poll (a chainbase read belongs in a read window). The
   /// cranks act on the last reading rather than wait for a fresh one: one poll
   /// of lag is nothing against a yield horizon, and it keeps the cron thread
   /// off chainbase.
   std::atomic<bool>                    yield_contracts_deployed{false};
   batch_operator_detail::crank_spacing yield_tick_spacing;
   /// Whether `sysio.kicker` runs code, refreshed by the kick crank's own job. It, `kick_backoff` and `kick_scan`
   /// are touched only from that job.
   std::atomic<bool>                     kicker_deployed{false};
   batch_operator_detail::kick_backoff   kick_backoff;
   /// Fair bounded traversal of kicker pools across polls.
   batch_operator_detail::kick_pool_scan kick_scan;

   // Relay state, written by the epoch tick, and by the deferred startup before the cron service runs. Only
   // `chain_epochs` is read from other threads: the per-outpost jobs read it through `depot_ops`.
   /// Each outpost chain's consensus epoch and this operator's election on it, from the last good read.
   batch_operator_detail::chain_epochs chain_epochs;
   /// Guards `chain_epochs` between the epoch tick that replaces it and the per-outpost jobs that read it.
   mutable std::mutex                  chain_epochs_mx;
   /// This operator's `servchains` memberships, from the last good read.
   batch_operator_detail::chain_memberships memberships;
   /// The chains this operator relays (`batch_operator_detail::relayed_chains`), recomputed every read.
   std::set<uint64_t>                  relayed;
   /// Every active outpost on `sysio.chains`, from the last good read.
   std::vector<outpost_descriptor>     outposts;
   /// When the epoch tick next reads the chains. Its cron entry fires every `epoch_tick_step`; the read waits for the
   /// shortest poll interval of the relayed chains (`batch_operator_detail::epoch_tick_interval`).
   fc::time_point                      next_epoch_read;
   /// When this operator last pushed a paced `chkcons`, a re-tally or a books close, for each chain
   /// (`batch_operator_detail::chkcons_reason`). Touched only by the epoch tick.
   batch_operator_detail::paced_pushes paced_chkcons;

   // Operator awareness — set by `poll_own_status()` from sysio.opreg::operators.
   /// Whether `chkcons`, the depot cranks and the kick crank push: false once the operator is SLASHED or TERMINATED.
   /// Written by the epoch tick, read by the crank and kick cron jobs.
   std::atomic<bool>        is_active{true};
   /// Whether the relay jobs run: `sysio.msgch::deliver` accepts the operator's status, which only ACTIVE passes.
   /// False until a read of the status shows ACTIVE. Written and read by the epoch tick, and by the deferred startup
   /// before the cron service runs.
   bool                     status_delivers = false;
   /// Whether `poll_own_status` has read the status once. Same threads as `status_delivers`.
   bool                     status_read = false;

   // Plugin references
   chain_plugin*                     chain_plug = nullptr;
   cron_plugin*                      cron_plug  = nullptr;
   outpost_ethereum_client_plugin*   eth_plug   = nullptr;
   outpost_solana_client_plugin*     sol_plug   = nullptr;

   // Debugging signal — emitted when an OPP envelope is computed.
   // Only fires when num_slots() > 0 (i.e. external_debugging_plugin is connected).
   signal<void(const opp::debugging::DebugEnvelopeEvent&)> debug_envelope_signal;

   /// Private cron_service owned by this plugin, created by `run_deferred_startup` and sized from the outposts
   /// discovered then. It runs the relay's epoch_tick, cranks and per-outpost jobs, which `refresh_relay` adds and
   /// removes as the relayed chain set changes, and the underwriter's poll. Stopped at plugin_shutdown.
   sysio::services::cron_service_ptr cron_svc;
   std::vector<cron_service::job_id_t> cron_job_ids;
   /// Cron job IDs for a scheduled outpost relay job's four entries, and the chain's poll interval the outbound,
   /// inbound and backlog entries run at (the follow entry runs at `outpost_follow_poll`).
   struct scheduled_opp_job_ids {
      cron_service::job_id_t outbound = 0;
      cron_service::job_id_t inbound  = 0;
      cron_service::job_id_t backlog  = 0;
      cron_service::job_id_t follow   = 0;
      fc::microseconds       interval;
   };
   static_assert(sizeof(scheduled_opp_job_ids) ==
                    OPP_CRON_JOBS_PER_OUTPOST * sizeof(cron_service::job_id_t) + sizeof(fc::microseconds),
                 "OPP_CRON_JOBS_PER_OUTPOST sizes the cron pool: one thread for each per-outpost entry held here");
   std::map<uint64_t, scheduled_opp_job_ids> scheduled_opp_jobs;
   std::atomic<bool>                 shutting_down{false};

   /// Sync gate: `channels::irreversible_block` subscription that arms
   /// {@link run_deferred_startup_or_quit} once `controller::is_synced()`
   /// holds — a LIB advance is the only event that can turn the predicate
   /// true. Unsubscribed after arming; otherwise the handle's destructor
   /// releases it (no shutdown unsubscribe needed: posted channel deliveries
   /// are drained without executing after quit, and the slot checks
   /// `shutting_down` first).
   chain::plugin_interface::channels::irreversible_block::channel_type::handle sync_gate_subscription;

   // -----------------------------------------------------------------------
   //  Chain-agnostic orchestration layer
   // -----------------------------------------------------------------------

   /// Concrete `sysio::depot_ops` backed by this impl. Lets an
   /// `outpost_opp_job` reach WIRE's read_table / push_action /
   /// debug_envelope_signal without knowing it's embedded in
   /// `batch_operator_plugin`.
   class depot_ops_impl_t : public sysio::depot_ops {
      impl& _impl;
   public:
      explicit depot_ops_impl_t(impl& i) : _impl(i) {}

      std::optional<sysio::outbound_envelope_record>
      read_pending_outbound(uint64_t chain_code, uint32_t epoch_index) override {
         // Exact-match the `(chain_code, epoch_index)` secondary index. A fixed
         // latest-N primary-key scan can hide an active outpost behind unrelated
         // rows when the deployment has many outposts or bursty outbound emits.
         sysio::chain_apis::read_only::get_table_rows_params p;
         p.code        = chain::name(msgch::account);
         p.scope       = msgch::account;
         p.table       = msgch::table_outenvelopes;
         p.find        = batch_operator_detail::byoutepoch_find_bound(chain_code, epoch_index);
         p.index_name  = batch_operator_detail::byoutepoch_index_name;
         p.limit       = EXACT_LOOKUP_LIMIT;
         p.values_only = true;
         auto rows = _impl.read_table(std::move(p));
         for (auto& row : rows.rows) {
            auto     obj         = row.get_object();
            uint64_t row_outpost = obj[msgch::field::chain_code].as_uint64();
            auto     row_epoch   = static_cast<uint32_t>(obj[msgch::field::epoch_index].as_uint64());
            auto     status      = obj[msgch::field::status].as<EnvelopeStatus>();
            if (row_outpost != chain_code || row_epoch != epoch_index
                || status != ENVELOPE_STATUS_PENDING_DELIVERY) continue;

            sysio::outbound_envelope_record rec;
            rec.chain_code        = row_outpost;
            rec.epoch_index       = row_epoch;
            rec.envelope_hash_hex = obj[msgch::field::envelope_hash].as_string();
            auto raw_bytes        = fc::from_hex(obj[msgch::field::raw_envelope].as_string());
            rec.raw_envelope.assign(raw_bytes.begin(), raw_bytes.end());
            return rec;
         }
         return std::nullopt;
      }

      bool has_delivered_envelope(uint64_t chain_code, uint32_t epoch_index) override {
         return _impl.has_delivered_envelope(chain_code, epoch_index);
      }

      push_outcome deliver_to_depot(uint64_t chain_code,
                                    const std::vector<char>& raw_messages,
                                    fc::microseconds timeout) override {
         return _impl.push_action(
            msgch::account, msgch::action_deliver, *_impl.relay_signer,
            fc::mutable_variant_object()
               (msgch::field::batch_op_name, _impl.operator_account.to_string())
               (msgch::field::chain_code,    chain_code)
               (msgch::field::data,          raw_messages),
            timeout);
      }

      void push_chkcons_if_due(uint64_t chain_code) override {
         const std::optional<batch_operator_detail::chain_epoch_view> view = _impl.chain_epoch_of(chain_code);
         if (!view || !batch_operator_detail::pushes_chkcons_after_delivery(*view, fc::time_point::now())) return;
         _impl.push_chkcons(chain_code);
      }

      bool has_reported_backlog(uint64_t chain_code, uint32_t epoch_index) override {
         return _impl.has_reported_backlog(chain_code, epoch_index);
      }

      bool report_backlog(uint64_t chain_code, uint32_t epoch_index, uint32_t pending_count,
                          uint64_t oldest_pending_ms) override {
         namespace backlog = batch_operator_detail::backlog;
         // A refusal is an expected race with the chain's epoch state, read a poll earlier: the epoch moved on, or
         // its group changed.
         return _impl.push_action(backlog::account, backlog::action_reportqueue, *_impl.relay_signer,
                                  fc::mutable_variant_object()
                                     (backlog::field::batch_op,          _impl.operator_account.to_string())
                                     (backlog::field::chain_code,        chain_code)
                                     (backlog::field::epoch_index,       epoch_index)
                                     (backlog::field::pending_count,     pending_count)
                                     (backlog::field::oldest_pending_ms, oldest_pending_ms),
                                  _impl.delivery_timeout_of(chain_code), nullptr,
                                  batch_operator_detail::refusal_log::info) == push_outcome::accepted;
      }

      void emit_debug_envelope(sysio::opp::debugging::DebugEnvelopeEvent event) override {
         if (_impl.debug_envelope_signal.num_slots() == 0) return;
         // The orchestrating job emits with `name{}` for the batch_op_name
         // slot because it doesn't know the operator identity; fill it in
         // before publishing to slots.
         std::get<2>(event) = _impl.operator_account;
         _impl.debug_envelope_signal(event);
      }

      // Each query reads the chain's last-read view; a chain without one answers false or 0.
      bool is_elected(uint64_t chain_code) const override {
         const std::optional<batch_operator_detail::chain_epoch_view> view = _impl.chain_epoch_of(chain_code);
         return view && view->election.is_elected;
      }
      bool is_on_duty(uint64_t chain_code) const override {
         const std::optional<batch_operator_detail::chain_epoch_view> view = _impl.chain_epoch_of(chain_code);
         return view && batch_operator_detail::is_on_duty(*view);
      }
      uint32_t current_epoch(uint64_t chain_code) const override {
         const std::optional<batch_operator_detail::chain_epoch_view> view = _impl.chain_epoch_of(chain_code);
         return view ? view->epoch_index : 0;
      }
      fc::microseconds late_window_left(uint64_t chain_code) const override {
         const std::optional<batch_operator_detail::chain_epoch_view> view = _impl.chain_epoch_of(chain_code);
         return view ? batch_operator_detail::late_window_left(*view, fc::time_point::now()) : fc::microseconds();
      }
      bool reports_backlog(uint64_t chain_code) const override {
         const std::optional<batch_operator_detail::chain_epoch_view> view = _impl.chain_epoch_of(chain_code);
         return view && batch_operator_detail::reports_backlog(*view, fc::time_point::now());
      }
      bool is_decided(uint64_t chain_code) const override {
         const std::optional<batch_operator_detail::chain_epoch_view> view = _impl.chain_epoch_of(chain_code);
         return view && view->decided;
      }
      fc::microseconds minimum_duration(uint64_t chain_code) const override {
         const std::optional<batch_operator_detail::chain_epoch_view> view = _impl.chain_epoch_of(chain_code);
         return view ? view->epoch_duration : fc::microseconds();
      }
      fc::microseconds delivery_timeout(uint64_t chain_code) const override {
         return _impl.delivery_timeout_of(chain_code);
      }
   };

   std::unique_ptr<depot_ops_impl_t>                              depot_ops_backing{
      std::make_unique<depot_ops_impl_t>(*this)};
   /// A built relay job together with the remote contract identities it was
   /// built from. Addresses now come from `sysio.chains`, where governance can
   /// change them under a running node via `setoutpost`; keeping the pair here
   /// lets `prune_stale_opp_jobs` notice a redeploy and rebuild, instead of
   /// leaving the job relaying to an address the outpost has moved off.
   struct built_opp_job {
      std::shared_ptr<sysio::outpost_opp_job> job;
      outpost_deployment                      deployment;
   };
   std::map<uint64_t, built_opp_job>                              opp_jobs;

   // -----------------------------------------------------------------------
   //  Table read helper
   // -----------------------------------------------------------------------

   /// Thin delegate to `chain_plugin::read_table_rows`, which posts the scan onto the app executor's read_only queue
   /// so chainbase iteration runs during the controller's read window instead of racing with block apply.
   sysio::chain_apis::read_only::get_table_rows_result
   read_table(sysio::chain_apis::read_only::get_table_rows_params p) {
      return chain_plug->read_table_rows(std::move(p), DEPOT_CALL_TIMEOUT, "batch_operator", shutting_down);
   }

   /// `read_table`, but nullopt when the read failed (logged by chain_plugin), so a caller that must not act on a
   /// partial view can tell a failure from an empty table.
   std::optional<sysio::chain_apis::read_only::get_table_rows_result>
   read_table_checked(sysio::chain_apis::read_only::get_table_rows_params p) {
      return chain_plug->read_table_rows_checked(std::move(p), DEPOT_CALL_TIMEOUT,
                                                 chain_plug->get_abi_serializer_max_time(), "batch_operator",
                                                 shutting_down);
   }

   /// Every row of `code::table` from the key `from` (a key object; empty starts at the first row), values only, or
   /// nullopt when the read failed. `scope` filters only a table whose first key is `scope`.
   std::optional<fc::variants> read_all_rows(std::string_view code, std::string_view scope, std::string_view table,
                                             const fc::variant_object& from = {}) {
      sysio::chain_apis::read_only::get_table_rows_params p;
      p.code        = chain::name(code);
      p.scope       = std::string(scope);
      p.table       = std::string(table);
      if (from.size() > 0) p.lower_bound = fc::json::to_string(from, fc::json::yield_function_t{});
      p.all_rows    = true;
      p.values_only = true;
      std::optional<sysio::chain_apis::read_only::get_table_rows_result> rows = read_table_checked(std::move(p));
      if (!rows) return std::nullopt;
      return std::move(rows->rows);
   }

   /// Every row of `code::table` whose `index` secondary key lies in `range`, values only, read page by page until the
   /// range is done; nullopt when a read failed (logged by chain_plugin). A non-unique key spans several rows, which an
   /// exact-match `find` would cut to its first.
   std::optional<fc::variants> read_index_range(std::string_view code, std::string_view table, std::string_view index,
                                                const batch_operator_detail::index_range& range) {
      return batch_operator_detail::read_range(
         range, [&](const std::string& lower_bound,
                    const std::string& upper_bound) -> std::optional<batch_operator_detail::table_page> {
            sysio::chain_apis::read_only::get_table_rows_params p;
            p.code        = chain::name(code);
            p.scope       = std::string(code);
            p.table       = std::string(table);
            p.index_name  = std::string(index);
            p.lower_bound = lower_bound;
            p.upper_bound = upper_bound;
            p.limit       = RANGE_PAGE_ROWS;
            p.values_only = true;
            std::optional<sysio::chain_apis::read_only::get_table_rows_result> rows = read_table_checked(std::move(p));
            if (!rows) return std::nullopt;
            return batch_operator_detail::table_page{
               .rows = std::move(rows->rows), .more = rows->more, .next_key = std::move(rows->next_key)};
         });
   }

   /// Whether this operator already delivered an envelope for outpost `chain_code`'s epoch `epoch_index`: every
   /// `sysio.msgch::envelopes` row of that chain epoch (its `byoutepoch` range, one row per deliverer), searched for
   /// this operator. False when the read failed: a delivery the depot already holds is refused as a duplicate.
   bool has_delivered_envelope(uint64_t chain_code, uint32_t epoch_index) {
      const std::optional<fc::variants> rows =
         read_index_range(msgch::account, msgch::table_envelopes, batch_operator_detail::byoutepoch_index_name,
                          batch_operator_detail::byoutepoch_range(chain_code, epoch_index));
      if (!rows) return false;
      try {
         return batch_operator_detail::delivered_by(*rows, operator_account);
      } catch (const fc::exception& e) {
         wlog("batch_operator: an envelopes row did not decode: {}", e.top_message());
         return false;
      }
   }

   /// Whether this operator's `sysio.msgch::qreports` row for outpost `chain_code` was made in epoch `epoch_index`,
   /// by an exact lookup of the row. False when the read failed: a report made again is only a re-tally.
   bool has_reported_backlog(uint64_t chain_code, uint32_t epoch_index) {
      namespace backlog = batch_operator_detail::backlog;
      sysio::chain_apis::read_only::get_table_rows_params p;
      p.code        = chain::name(backlog::account);
      p.scope       = backlog::account;
      p.table       = backlog::table_qreports;
      p.find        = batch_operator_detail::queue_report_find_bound(chain_code, operator_account);
      p.limit       = EXACT_LOOKUP_LIMIT;
      p.values_only = true;
      const std::optional<sysio::chain_apis::read_only::get_table_rows_result> rows = read_table_checked(std::move(p));
      if (!rows) return false;
      try {
         return batch_operator_detail::reported_in_epoch(rows->rows, chain_code, operator_account, epoch_index);
      } catch (const fc::exception& e) {
         wlog("batch_operator: a qreports row did not decode: {}", e.top_message());
         return false;
      }
   }

   // -----------------------------------------------------------------------
   //  Epoch state polling
   // -----------------------------------------------------------------------

   /**
    * The epoch tick. Re-reads every chain's consensus epoch, this operator's memberships and the active outposts,
    * rebuilds the relay over the chains it relays (`refresh_relay`), then pushes `sysio.msgch::chkcons` for each of
    * them it is elected on. Its cron entry fires every `epoch_tick_step` (a second); a tick reads only once the
    * shortest poll interval of the relayed chains has passed since the last read: 1/24 of the shortest relayed
    * chain epoch, no more often than once a second and at least every `epoch_poll`.
    *
    * A chain's genesis advance (epoch 0 -> 1) is not a batch operator's: `sysio.msgch::bootstrap` and `bootchain`
    * run it under msgch's own authority. From epoch 1 on the elected group TRIGGERS each advance with `chkcons`,
    * which sends the inline `sysio.epoch::advance` (again under msgch's authority) once the chain's epoch is decided
    * and the chain is due (`due_at`), and any operator serving the chain does once it has stayed due past the
    * liveness grace; an operator never authorizes an advance directly.
    */
   void poll_epoch_state() {
      if (shutting_down || !enabled) return;
      const fc::time_point now = fc::time_point::now();
      if (now < next_epoch_read) return;
      try {
         refresh_relay();
      } FC_LOG_AND_DROP();
      next_epoch_read = batch_operator_detail::next_epoch_read_at(
         now, batch_operator_detail::epoch_tick_interval(chain_epochs, relayed, epoch_poll),
         batch_operator_detail::epoch_tick_step(epoch_poll));
      // SLASHED / TERMINATED operators push nothing (`refresh_relay` read the status).
      if (!is_active) return;
      push_chkcons();
   }

   /// Push `sysio.msgch::chkcons` for every relayed chain `batch_operator_detail::chkcons_chains` names: as an
   /// elected operator, for a decided epoch once the chain is due (`chkcons` advances it), and at most once per chain
   /// minimum for an epoch undecided past the chain minimum (`chkcons` re-tallies it) or for previous-epoch books
   /// open past the late-delivery window (`chkcons` closes them), which the group on duty of a chain a dispute pauses
   /// pushes too; as any ACTIVE operator serving the chain, for a
   /// decided epoch that has stayed due past the liveness grace, which its elected group has not advanced. A decided
   /// epoch on an idle chain whose books have closed needs nothing. The action is permissionless, but a push from every
   /// batch operator every poll would waste transaction slots. A failed push is logged and the next chain is still
   /// pushed.
   void push_chkcons() {
      using batch_operator_detail::chkcons_reason;
      const fc::time_point                                   now = fc::time_point::now();
      const std::vector<batch_operator_detail::chkcons_push> pushes =
         batch_operator_detail::chkcons_chains(chain_epochs, relayed, now, paced_chkcons, status_delivers);
      batch_operator_detail::record_paced_pushes(paced_chkcons, pushes, now);
      for (const batch_operator_detail::chkcons_push& push : pushes) {
         if (push.reason == chkcons_reason::liveness) {
            wlog("batch_operator: chain {} has stayed due past the liveness grace without advancing; pushing "
                 "chkcons as an operator serving it",
                 fc::slug_name{push.chain_code}.to_string());
         }
         push_chkcons(push.chain_code);
      }
   }

   /// Push `sysio.msgch::chkcons` for `chain_code`, under the chain's delivery timeout. A failed push is logged.
   void push_chkcons(uint64_t chain_code) {
      try {
         push_action(msgch::account, msgch::action_chkcons, *relay_signer,
                     fc::mutable_variant_object()(msgch::field::chain_code, chain_code),
                     delivery_timeout_of(chain_code));
      } catch (const fc::exception& e) {
         dlog("batch_operator: chkcons({}): {}", fc::slug_name{chain_code}.to_string(), e.to_string());
      } catch (const std::exception& e) {
         dlog("batch_operator: chkcons({}): {}", fc::slug_name{chain_code}.to_string(), e.what());
      }
   }

   /**
    * The depot cranks no election gates: every OPEN envelope dispute, every due economic epoch and the yield cranks.
    * Runs as its own cron job every `epoch_poll`, so neither its pushes, each of which may wait out
    * `DEPOT_CALL_TIMEOUT`, nor its cadence follow the epoch tick, which a short chain epoch speeds up. Pushes only for
    * an ACTIVE operator, as the epoch tick last read it.
    */
   void crank_tick() {
      if (shutting_down || !enabled || !is_active) return;
      if (!relay_signer_valid) report_stale_signer(*relay_signer, "the relay");

      // Tally any OPEN envelope dispute. Deliberately NOT gated on election
      // — see crank_open_disputes.
      try {
         crank_open_disputes();
      } FC_LOG_AND_DROP();

      // Open every due economic epoch. Not gated on election either — see
      // crank_economic_clock.
      try {
         crank_economic_clock();
      } FC_LOG_AND_DROP();

      // Sell queued yield and queue reported yield. Not gated on election
      // either — see crank_yield. Idle until both contracts are deployed.
      refresh_yield_contract_presence();
      if (yield_contracts_deployed) {
         try {
            crank_yield();
         } FC_LOG_AND_DROP();
      }
   }

   /**
    * Crank `sysio.chalg::chkdispute` for every OPEN envelope dispute.
    *
    * `sysio.chalg::opendispute` sends `sysio.epoch::pause`, and `chkdispute` is
    * the ONLY action that tallies the Tier-1 votes, dispatches the winning
    * envelope and lifts that pause. Nothing on chain drives it: an envelope
    * dispute halts the disputed chain's `sysio.epoch::advance` itself, so no
    * inline poke from the epoch cycle can reach it. Without this crank a
    * dispute stays OPEN after Tier-1 has already reached quorum, and the
    * disputed chain's epoch advancement is paused indefinitely.
    *
    * Not gated on `is_elected` (unlike the `chkcons` push above): the elected
    * operator may be the very one that is offline or delivered the
    * non-canonical envelope — often the reason the dispute exists. Disputes are
    * rare, so pushing from every ACTIVE operator costs effectively nothing, and
    * `chkdispute` asserts the dispute is still OPEN, which makes a redundant
    * push a cheap no-op.
    *
    * The scan is a full-table filter: the table retains RESOLVED rows as the
    * audit trail, but disputes are rare.
    */
   void crank_open_disputes() {
      sysio::chain_apis::read_only::get_table_rows_params p;
      p.code        = chain::name(chalg::account);
      p.scope       = chalg::account;
      p.table       = chalg::table_disputes;
      p.all_rows    = true;
      p.values_only = true;
      p.filter      = [](const fc::variant& row) {
         const auto& obj = row.get_object();
         auto status_it  = obj.find(chalg::field::status);
         return status_it != obj.end() &&
                status_it->value().as<DisputeStatus>() == DISPUTE_STATUS_OPEN;
      };
      auto rows = read_table(std::move(p));

      for (const auto& r : rows.rows) {
         const auto& obj = r.get_object();
         auto id_it      = obj.find(chalg::field::id);
         if (id_it == obj.end()) continue;
         const uint64_t dispute_id = id_it->value().as_uint64();

         try {
            push_action(chalg::account, chalg::action_chkdispute, *relay_signer,
                        fc::mutable_variant_object()(chalg::field::dispute_id, dispute_id), DEPOT_CALL_TIMEOUT);
         } catch (const fc::exception& e) {
            // Expected-transient: the dispute resolved between the scan and the push, or
            // another operator's crank won the race.
            dlog("batch_operator: chkdispute({}): {}", dispute_id, e.to_string());
         }
      }
   }

   /**
    * Crank `sysio.epoch::tickeconomy` for every economic epoch whose grid boundary has passed, oldest
    * first, at most `economy::ticks_per_poll` per poll (a start time in the past, or a stall, catches
    * up over successive polls).
    *
    * Not gated on `is_elected`: the economic clock never waits on consensus, and a dispute pause
    * suspends the election while the clock must keep running. Every ACTIVE operator pushes the due
    * epochs; the contract opens each one once and refuses the rest, so a redundant push costs only
    * its refusal. Nothing is pushed before the network genesis (the `netgenesis` marker), which the
    * contract requires. The catch-up stops at the first push that is refused or times out, so one poll
    * waits on at most one failed tick.
    */
   void crank_economic_clock() {
      using namespace batch_operator_detail;
      sysio::chain_apis::read_only::get_table_rows_params genesis;
      genesis.code        = chain::name(economy::account);
      genesis.scope       = economy::account;
      genesis.table       = economy::table_netgenesis;
      genesis.limit       = SINGLETON_ROW_LIMIT;
      genesis.values_only = true;
      const auto genesis_rows = read_table_checked(std::move(genesis));
      if (!genesis_rows) return;   // a failed read is not "no genesis yet"
      const bool network_genesis_done = !genesis_rows->rows.empty();

      sysio::chain_apis::read_only::get_table_rows_params config;
      config.code        = chain::name(economy::account);
      config.scope       = economy::account;
      config.table       = economy::table_economycfg;
      config.limit       = SINGLETON_ROW_LIMIT;
      config.values_only = true;
      const auto config_rows = read_table_checked(std::move(config));
      if (!config_rows || config_rows->rows.empty() || !config_rows->rows.front().is_object()) return;

      sysio::chain_apis::read_only::get_table_rows_params state;
      state.code        = chain::name(economy::account);
      state.scope       = economy::account;
      state.table       = economy::table_economystate;
      state.limit       = SINGLETON_ROW_LIMIT;
      state.values_only = true;
      const auto state_rows = read_table_checked(std::move(state));
      if (!state_rows) return;   // a failed read is not "no ticks yet"
      const bool has_state = !state_rows->rows.empty() && state_rows->rows.front().is_object();

      const auto clock = decode_economic_clock(
         config_rows->rows.front().get_object(), has_state ? &state_rows->rows.front().get_object() : nullptr);
      if (!clock) return;

      for (const uint32_t epoch_index :
           economic_epochs_due(*clock, network_genesis_done, fc::time_point::now(), economy::ticks_per_poll)) {
         try {
            // A later index cannot open before this one, so a refused or timed-out push ends the
            // catch-up; the next poll re-reads the clock.
            if (push_action(economy::account, economy::action_tickeconomy, *relay_signer,
                            fc::mutable_variant_object()(economy::field::epoch_index, epoch_index),
                            DEPOT_CALL_TIMEOUT) != push_outcome::accepted) {
               break;
            }
         } catch (const fc::exception& e) {
            // Expected-transient: another operator opened the epoch first.
            dlog("batch_operator: tickeconomy({}): {}", epoch_index, e.to_string());
            break;
         }
      }
   }

   /**
    * Refresh `yield_contracts_deployed` from a read window. `sysio.swap` and
    * `sysio.liq` are the two contracts the yield cranks read, and a depot whose
    * bootstrap has not deployed them (or never will) must not pay a failed table
    * read -- an `elog` per poll -- for tables that legitimately do not exist.
    */
   void refresh_yield_contract_presence() {
      // `this` outlives every queued task: appbase drains the executor before it
      // destroys plugins (the same guarantee chain_plugin::read_table_rows_checked
      // relies on for its own posted scans).
      app().executor().post(appbase::priority::low, appbase::exec_queue::read_only, [this] {
         using namespace batch_operator_detail;
         if (shutting_down) return;
         const auto& controller = chain_plug->chain();
         const bool  deployed   = runs_code(controller, swap::account) && runs_code(controller, liq::account);
         note_signer_validity(controller, relay_signer, relay_signer_valid);
         if (yield_contracts_deployed.exchange(deployed) != deployed) {
            ilog("batch_operator: yield cranks {}: {} and {} {}",
                 deployed ? "active" : "idle", swap::account, liq::account,
                 deployed ? "are deployed" : "are not both deployed");
         }
      });
   }

   /// Refresh `kicker_deployed` from a read window, for the same reason as `refresh_yield_contract_presence`.
   void refresh_kicker_presence() {
      app().executor().post(appbase::priority::low, appbase::exec_queue::read_only, [this] {
         using namespace batch_operator_detail;
         if (shutting_down) return;
         const bool kicker_runs = runs_code(chain_plug->chain(), kicker::account);
         if (kicker_deployed.exchange(kicker_runs) != kicker_runs) {
            ilog("batch_operator: kick crank {}: {} is {}",
                 kicker_runs ? "active" : "idle", kicker::account,
                 kicker_runs ? "deployed" : "not deployed");
         }
      });
   }

   /**
    * Crank the two permissionless yield actions nothing on chain schedules:
    * `sysio.swap::tickyield` for every yield pool whose reservoir has a queued
    * balance, and `sysio.liq::queueyield` for every shadow with yield pending from
    * an outpost `LIQ_YIELD` report. Like `crank_open_disputes`, NOT gated on
    * `is_elected`: the elected operator may be the one that is offline, and every
    * push is a cheap no-op once its work is done (`tickyield` returns when nothing
    * is queued or the clip is below its floor; `queueyield` when nothing is
    * pending). `yield_tick_spacing` bounds this operator to one tick per pool per
    * `batch-yield-tick-interval-ms`: a reservoir drains over a horizon of hours
    * while every ACTIVE operator polls every few seconds.
    */
   void crank_yield() {
      crank_yield_ticks();
      crank_pending_yield();
   }

   /// `tickyield` for every tickable pool whose reservoir has something queued.
   void crank_yield_ticks() {
      using namespace batch_operator_detail;
      // The pools: only a yield pool with its tick parameters set survives the
      // action's own checks; the pool's symbol code is the row's kv key, so the
      // rows are read with their keys.
      sysio::chain_apis::read_only::get_table_rows_params pools;
      pools.code     = chain::name(swap::account);
      pools.scope    = swap::account;
      pools.table    = swap::table_stat;
      pools.all_rows = true;
      pools.filter   = [](const fc::variant& row) {
         const auto value = row_value(row.get_object());
         return value && is_tickable_pool(*value);
      };
      auto pool_rows = read_table(std::move(pools));
      if (pool_rows.rows.empty()) return;

      // The reservoirs: what is queued to sell, keyed by the same symbol code.
      sysio::chain_apis::read_only::get_table_rows_params reservoirs;
      reservoirs.code     = chain::name(swap::account);
      reservoirs.scope    = swap::account;
      reservoirs.table    = swap::table_reservoirs;
      reservoirs.all_rows = true;
      std::map<uint64_t, int64_t> queued_by_pool;
      for (const auto& r : read_table(std::move(reservoirs)).rows) {
         const auto& row   = r.get_object();
         const auto  code  = row_symbol_code(row);
         const auto  value = row_value(row);
         if (!code || !value) continue;
         auto balance = value->find(swap::field::balance);
         if (balance == value->end() || !balance->value().is_object()) continue;
         queued_by_pool[code->value] = asset_amount(balance->value().get_object(), swap::field::quantity);
      }

      const auto now      = fc::time_point::now();
      for (const auto& r : pool_rows.rows) {
         const auto code = row_symbol_code(r.get_object());
         if (!code) continue;
         const auto queued = queued_by_pool.find(code->value);
         if (queued == queued_by_pool.end() || queued->second <= 0) continue;
         const auto pool = code->name();
         if (!yield_tick_spacing.due(pool, now, yield_tick_interval)) continue;
         try {
            push_action(swap::account, swap::action_tickyield, *relay_signer,
                        fc::mutable_variant_object()(swap::field::pair_token, *code), DEPOT_CALL_TIMEOUT);
            yield_tick_spacing.mark(pool, now);
         } catch (const fc::exception& e) {
            // Expected-transient: another operator's tick sold the clip first, or the
            // pool's parameters changed between the scan and the push.
            dlog("batch_operator: tickyield({}): {}", pool, e.to_string());
         }
      }
   }

   /// `queueyield` for every shadow with yield pending from an outpost report.
   void crank_pending_yield() {
      using namespace batch_operator_detail;
      sysio::chain_apis::read_only::get_table_rows_params pending;
      pending.code     = chain::name(liq::account);
      pending.scope    = liq::account;
      pending.table    = liq::table_liqpending;
      pending.all_rows = true;
      for (const auto& r : read_table(std::move(pending)).rows) {
         const auto& row   = r.get_object();
         const auto  code  = row_symbol_code(row);
         const auto  value = row_value(row);
         if (!code || !value || asset_amount(*value, liq::field::quantity) <= 0) continue;
         try {
            push_action(liq::account, liq::action_queueyield, *relay_signer,
                        fc::mutable_variant_object()(liq::field::sym, *code), DEPOT_CALL_TIMEOUT);
         } catch (const fc::exception& e) {
            // Expected-transient: another operator queued it first. Persistent while
            // the shadow has no yield pool yet (`regliqpool` still to come).
            dlog("batch_operator: queueyield({}): {}", code->name(), e.to_string());
         }
      }
   }

   /**
    * One pass of the kick crank, run by its own cron job (`batch_operator_kick`) so that its pushes -- each may
    * wait out a full `DEPOT_CALL_TIMEOUT` -- never hold up the epoch tick and the election state the per-outpost jobs
    * read. Pushes only for an ACTIVE operator whose relay key still signs, like the epoch tick's own cranks, and
    * idles until `sysio.kicker` runs code.
    */
   void kick_tick() {
      if (shutting_down || !enabled || !kick_crank_enabled) return;
      if (!is_active || !relay_signer_valid) return;
      refresh_kicker_presence();
      if (!kicker_deployed) return;
      try {
         crank_kicks();
      } FC_LOG_AND_DROP();
   }

   /**
    * Crank `sysio.kicker::kick(sym)` for every kicker pool `kick_due` says could pay.
    *
    * Read at most ten pools per poll and retain the next-key cursor, so one pass
    * stays bounded as governance adds pools. A page whose read fails ends the pass
    * without moving the cursor: it is not the end of a sweep, and treating it as one
    * would restart from the first page and prune the retry markers of every pool
    * past it. Complete sweeps prune removed symbols from the retry markers.
    *
    * Like `crank_yield`, NOT gated on `is_elected`: the elected operator may be
    * the one that is offline. `kick_due` withholds every push the rows show would
    * not pay -- the clock check, a zero LIQ supply, TWAP warm-up after each payment,
    * an exhausted budget, a spent daily ceiling -- so the node spends nothing between
    * payments. A kick
    * that passes them and still does not pay (an Andon hold, a gift below `min_gift`,
    * a treasury reserve, spot past the spot guard, a broken swap pair) is retried on `kick_backoff`, starting at
    * `batch-kick-interval-ms` and doubling to `KICK_RETRY_CEILING` while `last_kick`
    * does not move. The backoff is marked on every attempt, failed or not.
    */
   void crank_kicks() {
      using namespace batch_operator_detail;
      // The config singleton: without it `kick` asserts "kicker not configured".
      sysio::chain_apis::read_only::get_table_rows_params config;
      config.code        = chain::name(kicker::account);
      config.scope       = kicker::account;
      config.table       = kicker::table_kickcfg;
      config.limit       = SINGLETON_ROW_LIMIT;
      config.values_only = true;
      const auto config_rows = read_table_checked(std::move(config));
      if (!config_rows || config_rows->rows.empty() || !config_rows->rows.front().is_object()) return;
      const auto settings = read_kick_settings(config_rows->rows.front().get_object());
      if (!settings) return;

      // One page of pools, keyed by the LIQ symbol code `kick` takes, then the `sysio.liq::stat` row of each
      // token on it: `kick` pays nothing on a zero supply, and only restarts the clock. Every read is bounded
      // (a page of at most ten pools, an exact lookup per token), so the page bounds the whole poll.
      kick_page(kick_scan, kick_backoff, *settings, kick_interval, KICK_RETRY_CEILING,
                [this](const std::string& lower_bound) {
                   sysio::chain_apis::read_only::get_table_rows_params pools;
                   pools.code        = chain::name(kicker::account);
                   pools.scope       = kicker::account;
                   pools.table       = kicker::table_kickpools;
                   pools.limit       = kicker::pools_per_poll;
                   pools.lower_bound = lower_bound;
                   return read_table_checked(std::move(pools));
                },
                [this](chain::symbol_code code) { return read_liq_stat(code); },
                [this](chain::symbol_code code) { push_kick(code); }, [] { return fc::time_point::now(); },
                [this] { return shutting_down.load(); });
   }

   /// The `sysio.liq::stat` value of the LIQ token `code` (none when it has no row), by an exact key lookup; nullopt
   /// when the read failed.
   std::optional<fc::variants> read_liq_stat(chain::symbol_code code) {
      using namespace batch_operator_detail;
      sysio::chain_apis::read_only::get_table_rows_params stat;
      stat.code        = chain::name(liq::account);
      stat.scope       = liq::account;
      stat.table       = liq::table_stat;
      stat.find        = fc::json::to_string(fc::mutable_variant_object()(liq::field::symbol_code, code.value),
                                             fc::json::yield_function_t{});
      stat.limit       = EXACT_LOOKUP_LIMIT;
      stat.values_only = true;
      std::optional<sysio::chain_apis::read_only::get_table_rows_result> rows = read_table_checked(std::move(stat));
      if (!rows) return std::nullopt;
      return std::move(rows->rows);
   }

   /// Push `sysio.kicker::kick(code)` as the relay. A refusal is logged by the push callback; a throw here is
   /// logged and dropped.
   void push_kick(chain::symbol_code code) {
      using namespace batch_operator_detail;
      try {
         push_action(kicker::account, kicker::action_kick, *relay_signer,
                     fc::mutable_variant_object()(kicker::field::sym, code), DEPOT_CALL_TIMEOUT);
      } catch (const fc::exception& e) {
         // Expected-transient: governance removed the pool between the scan and
         // the push. Persistent while the pool's LIQ/WIRE swap pair is missing or
         // invalid, which only governance can repair.
         dlog("batch_operator: kick({}): {}", code.name(), e.to_string());
      }
   }

   /**
    * Refresh the two gates set by this operator's own `sysio.opreg::operators` status, read by an exact lookup of its
    * row:
    *   * `is_active` (`opreg_status::compute_is_active`): `chkcons` and the cranks push; false once SLASHED or
    *     TERMINATED, kept on any other status.
    *   * `status_delivers` (`opreg_status::compute_delivers`): the relay jobs run; true only while
    *     `sysio.msgch::deliver` accepts the status, which needs ACTIVE. The jobs start at the first read of ACTIVE;
    *     `refresh_relay` stops them on every chain once the status is refused and rebuilds them once it reads ACTIVE
    *     again.
    * An operator with no row reads as UNKNOWN (`batch_operator_detail::own_status_of`). A failed read changes neither
    * gate. Logs the first read's relay decision and each flip after it.
    */
   void poll_own_status() {
      sysio::chain_apis::read_only::get_table_rows_params p;
      p.code        = chain::name(opreg::account);
      p.scope       = opreg::account;
      p.table       = opreg::table_operators;
      p.find        = batch_operator_detail::operator_find_bound(operator_account);
      p.limit       = EXACT_LOOKUP_LIMIT;
      p.values_only = true;
      const std::optional<sysio::chain_apis::read_only::get_table_rows_result> rows = read_table_checked(std::move(p));
      if (!rows) return;
      const std::string status = batch_operator_detail::own_status_of(rows->rows, operator_account);

      const bool was_active = is_active;
      is_active = sysio::opp::depot::opreg_status::compute_is_active(status, was_active);
      if (was_active && !is_active) {
         elog("batch_operator: own status flipped to {} — halting chkcons and crank pushes", status);
      } else if (!was_active && is_active) {
         ilog("batch_operator: own status flipped to ACTIVE — resuming chkcons and crank pushes");
      }

      const bool was_delivering = status_delivers;
      status_delivers = sysio::opp::depot::opreg_status::compute_delivers(status, was_delivering);
      if (!status_read) {
         status_read = true;
         if (status_delivers) {
            ilog("batch_operator: own status reads ACTIVE — starting the relay jobs");
         } else {
            wlog("batch_operator: own status {} is refused by sysio.msgch::deliver — the relay jobs start once it "
                 "reads ACTIVE", status);
         }
      } else if (was_delivering && !status_delivers) {
         elog("batch_operator: own status {} is refused by sysio.msgch::deliver — stopping the relay jobs", status);
      } else if (!was_delivering && status_delivers) {
         ilog("batch_operator: own status flipped to ACTIVE — restarting the relay jobs");
      }
   }

   /// Every chain's consensus epoch from all `epochstate` and `epochcfg` rows, and whether its current epoch is decided
   /// from all `sysio.msgch::outpcons` rows, or nullopt when any of the three tables could not be read. A row that does
   /// not decode is logged and left out.
   std::optional<batch_operator_detail::chain_epochs> read_chain_epochs() {
      const std::optional<fc::variants> states =
         read_all_rows(epoch::account, epoch::account, epoch::table_epochstate);
      if (!states) return std::nullopt;
      const std::optional<fc::variants> configs = read_all_rows(epoch::account, epoch::account, epoch::table_epochcfg);
      if (!configs) return std::nullopt;
      const std::optional<fc::variants> consensus_rows =
         read_all_rows(msgch::account, msgch::account, msgch::table_outpcons);
      if (!consensus_rows) return std::nullopt;
      batch_operator_detail::decoded_chain_epochs decoded = batch_operator_detail::decode_chain_epochs(
         *states, *configs, *consensus_rows, operator_account, epoch_poll);
      for (const std::string& why : decoded.skipped) {
         wlog("batch_operator: chain epoch left out: {}", why);
      }
      return std::move(decoded.views);
   }

   /// This operator's `servchains` memberships, one per chain, read as its range of the `byaccount` index, or nullopt
   /// when the table could not be read or a row did not decode.
   std::optional<batch_operator_detail::chain_memberships> read_memberships() {
      const std::optional<fc::variants> rows =
         read_index_range(opreg::account, opreg::table_servchains, opreg::index_byaccount,
                          batch_operator_detail::membership_range(operator_account));
      if (!rows) return std::nullopt;
      try {
         return batch_operator_detail::decode_memberships(*rows, operator_account);
      } catch (const fc::exception& e) {
         wlog("batch_operator: memberships left as last read: a servchains row did not decode: {}", e.top_message());
         return std::nullopt;
      }
   }

   /// How long `chain_code`'s outpost calls and depot pushes may take, from its last-read epoch duration.
   fc::microseconds delivery_timeout_of(uint64_t chain_code) const {
      std::lock_guard<std::mutex> lock(chain_epochs_mx);
      return batch_operator_detail::delivery_timeout_of(chain_epochs, chain_code);
   }

   /// `chain_code`'s last-read consensus epoch, or nullopt before its epoch state has been read.
   std::optional<batch_operator_detail::chain_epoch_view> chain_epoch_of(uint64_t chain_code) const {
      std::lock_guard<std::mutex> lock(chain_epochs_mx);
      const auto view = chain_epochs.find(chain_code);
      if (view == chain_epochs.end()) return std::nullopt;
      return view->second;
   }

   /// The chain codes of `chains` as slugs, or "none".
   static std::string describe_chains(const std::set<uint64_t>& chains) {
      std::string names;
      for (const uint64_t chain_code : chains) {
         if (!names.empty()) names += ", ";
         names += fc::slug_name{chain_code}.to_string();
      }
      return names.empty() ? std::string("none") : names;
   }

   /// Log, for each chain in `now_relayed`, what changed between the last-read `chain_epochs` and `views`: a new
   /// epoch or a chain newly relayed (this operator's election on it), and a dispute pause starting or ending.
   void report_epoch_changes(const batch_operator_detail::chain_epochs& views,
                             const std::set<uint64_t>& now_relayed) const {
      for (const uint64_t chain_code : now_relayed) {
         const auto view = views.find(chain_code);
         if (view == views.end()) continue;
         const batch_operator_detail::chain_epoch_view& current = view->second;
         const auto previous = chain_epochs.find(chain_code);
         const bool known    = previous != chain_epochs.end() && relayed.contains(chain_code);
         const std::string code = fc::slug_name{chain_code}.to_string();

         if (current.is_paused && !(known && previous->second.is_paused)) {
            ilog("batch_operator: chain {} epoch {} is paused by a dispute; nobody is elected on it until it resumes",
                 code, current.epoch_index);
         } else if (!current.is_paused && known && previous->second.is_paused) {
            ilog("batch_operator: chain {} epoch {} resumed", code, current.epoch_index);
         }

         if (known && previous->second.epoch_index == current.epoch_index) {
            if (current.election.is_elected) {
               dlog("batch_operator: chain {} epoch {} elected", code, current.epoch_index);
            }
            continue;
         }
         if (current.election.is_elected) {
            ilog("batch_operator: chain {} ELECTED for epoch {} (group {}, {} members)", code, current.epoch_index,
                 current.election.my_group, current.election.current_group_members.size());
         } else {
            ilog("{}", batch_operator_detail::not_elected_message(chain_code, current.epoch_index, current.election));
         }
      }
   }

   /**
    * Re-read what the relay acts on and rebuild it: this operator's own status (`poll_own_status`), every chain's
    * consensus epoch, its memberships and the active outposts, then the chains it relays (active, and served per
    * `batch_operator_detail::relays_chain`) and their jobs, which run only while `sysio.msgch::deliver` accepts its
    * status. A read that fails keeps that table's last good reading, so a transient failure neither drops a chain
    * nor clears an election. `build_opp_jobs` and `schedule_opp_jobs` are idempotent, so a chain this operator joins,
    * or governance activates, starts relaying without a restart, and the jobs a refused status stopped restart once
    * it reads ACTIVE again.
    */
   void refresh_relay() {
      try {
         poll_own_status();
      } FC_LOG_AND_DROP();
      std::optional<batch_operator_detail::chain_epochs> views = read_chain_epochs();
      if (std::optional<batch_operator_detail::chain_memberships> read = read_memberships()) {
         memberships = std::move(*read);
      }
      if (std::optional<std::vector<outpost_descriptor>> active = read_active_outposts()) {
         outposts = std::move(*active);
         dlog("batch_operator: loaded {} outposts (sysio.chains)", outposts.size());
      }

      const std::vector<outpost_descriptor> relay_outposts = batch_operator_detail::relayed_outposts(
         outposts, batch_operator_detail::relayed_chains(memberships, views ? *views : chain_epochs));
      std::set<uint64_t> now_relayed;
      for (const outpost_descriptor& op : relay_outposts) now_relayed.insert(op.id);

      if (views) {
         report_epoch_changes(*views, now_relayed);
         std::lock_guard<std::mutex> lock(chain_epochs_mx);
         chain_epochs = std::move(*views);
      }
      if (now_relayed != relayed) {
         ilog("batch_operator: relaying {} of {} active chain(s): {}", now_relayed.size(), outposts.size(),
              describe_chains(now_relayed));
      }
      relayed = std::move(now_relayed);

      const std::vector<outpost_descriptor> job_outposts =
         batch_operator_detail::relay_job_outposts(relay_outposts, status_delivers);
      prune_stale_opp_jobs(job_outposts, status_delivers ? JOB_DROP_UNRELAYED : JOB_DROP_REFUSED_STATUS);
      build_opp_jobs(job_outposts);
      schedule_opp_jobs();
   }

   // -----------------------------------------------------------------------
   //  Outpost registry
   // -----------------------------------------------------------------------

   /// The active outposts on `sysio.chains::chains`, or nullopt when the table cannot be read.
   ///
   /// Each row carries the chain's slug_name + kind + external_chain_id + is_depot + active. Outposts are the
   /// non-depot, active rows; the single is_depot=true row is the WIRE chain itself and is skipped.
   ///
   /// Startup race: in a multi-node cluster the batch-op node replays blocks from the producer asynchronously.
   /// There's a brief window where `sysio.chains` exists on the producer but the local node hasn't replayed far
   /// enough to see it, and the read fails (logged by chain_plugin). The caller keeps its last-known set and retries
   /// on its next tick.
   std::optional<std::vector<outpost_descriptor>> read_active_outposts() {
      const std::optional<fc::variants> rows = read_all_rows(chains::account, chains::account, chains::table_chains);
      if (!rows) {
         wlog("batch_operator: outpost refresh deferred: sysio.chains could not be read");
         return std::nullopt;
      }
      std::vector<outpost_descriptor> active;
      for (const fc::variant& row : *rows) {
         const fc::variant_object& obj = row.get_object();
         // `code` is a `slug_name`. fc::slug_name's own from_variant reads the
         // decoded slug string ("" for zero) and the transitional
         // `{value: <uint64>}` object, so the shape is not probed here.
         uint64_t code_val = 0;
         if (auto code_obj = obj.find(chains::field::code); code_obj != obj.end()) {
            code_val = code_obj->value().as<fc::slug_name>().value;
         }
         bool is_depot = obj[chains::field::is_depot].as_bool();
         bool is_active = obj[chains::field::active].as_bool();
         if (is_depot || !is_active) continue;
         outpost_descriptor od;
         od.id         = code_val;  // slug_name uint64 doubles as outpost id
         od.chain_kind = obj[chains::field::kind].as<ChainKind>();
         od.chain_id   = static_cast<uint32_t>(obj[chains::field::external_chain_id].as_uint64());
         // The remote contract identities live in a nested struct on the row.
         // Absent (pre-upgrade row) reads as empty, which fails closed in
         // `make_outpost_client` exactly like a row governance has not configured yet.
         if (auto out_it = obj.find(chains::field::outpost);
             out_it != obj.end() && out_it->value().is_object()) {
            const fc::variant_object& out_obj = out_it->value().get_object();
            if (auto a = out_obj.find(chains::field::outpost_addr::opp_addr); a != out_obj.end())
               od.opp_addr = a->value().as_string();
            if (auto a = out_obj.find(chains::field::outpost_addr::opp_inbound_addr); a != out_obj.end())
               od.opp_inbound_addr = a->value().as_string();
         }
         active.push_back(std::move(od));
      }
      return active;
   }

   /// Build the outpost client for `op` with the chain-specific plugin factories, for `role` (which Solana IDL
   /// declarations it validates at boot).
   ///
   /// A missing RPC client, an unsupported chain kind or a factory refusal is local configuration only the
   /// operator can fix, reported as `unserviceable`. Missing CONTRACT ADDRESSES are governance state on the row,
   /// fixable with `sysio.chains::setoutpost` without touching any node, so the chain is skipped (no client, no
   /// reason) and picked up on a later refresh. Pending Ethereum discovery is likewise retried by either role.
   batch_operator_detail::client_build make_outpost_client(const outpost_descriptor& op, solana_outpost_role role) {
      const std::string code_str = fc::slug_name{op.id}.to_string();
      try {
         if (op.chain_kind == CHAIN_KIND_EVM) {
            // Bind this exact outpost to its own remote identity: the RPC
            // client is the one registered under this chain's OWN code, and
            // the OPP / OPPInbound contract addresses come from the row
            // itself. `create_outpost_client` additionally asserts the
            // client's configured or discovered chain ID equals the row's
            // external_chain_id, so a client registered under the wrong code
            // is caught rather than relayed through.
            const auto entry = eth_plug->get_client(code_str);
            if (!entry) {
               return {.unserviceable = "no Ethereum RPC client is registered under this chain code"};
            }
            // Discovery publishes a ready snapshot later; both roles retry on their normal refresh tick.
            if (!entry->client) return {};
            if (op.opp_addr.empty() || op.opp_inbound_addr.empty()) {
               wlog("batch_operator: outpost {} (EVM) has no OPP/OPPInbound address on its "
                    "sysio.chains row; skipping until sysio.chains::setoutpost supplies both",
                    code_str);
               return {};
            }
            return {.client = eth_plug->create_outpost_client(code_str, op.id, op.chain_id,
                                                              op.opp_addr, op.opp_inbound_addr)};
         }
         if (op.chain_kind == CHAIN_KIND_SVM) {
            // SVM: the RPC client is likewise registered under the chain's
            // own code. The per-outpost identity is the program id on the
            // row; `sysio.chains` already rejects an SVM row that carries a
            // separate inbound address, so only presence is checked here.
            if (!sol_plug->get_client(code_str)) {
               return {.unserviceable = "no Solana RPC client is registered under this chain code"};
            }
            if (op.opp_addr.empty()) {
               wlog("batch_operator: outpost {} (SVM) has no program id on its sysio.chains "
                    "row; skipping until sysio.chains::setoutpost supplies one",
                    code_str);
               return {};
            }
            return {.client = sol_plug->create_outpost_client(code_str, op.id, op.chain_id, op.opp_addr, role)};
         }
         // A chain kind this build does not know how to serve is just as
         // unserviceable as a missing client, and equally unfixable
         // on-chain: the operator needs a newer nodeop.
         return {.unserviceable = std::format("chain kind {} is not supported by this build",
                                              ChainKind_Name(op.chain_kind))};
      } catch (const fc::exception& e) {
         // The factory throws on a client that cannot serve this row at all,
         // most importantly when the client registered under this chain code
         // reports a different eth_chainId than the row's external_chain_id.
         // That is a misconfiguration only the operator can fix, so it is
         // unserviceable on the same terms as a missing client; swallowing it
         // would leave the node silently unable to do its job on that chain.
         return {.unserviceable = std::format("outpost client could not be built: {}", e.top_message())};
      } catch (const std::exception& e) {
         // The same for a standard exception, such as a lookup of an ABI file that was never loaded.
         return {.unserviceable = std::format("outpost client could not be built: {}", e.what())};
      }
   }

   /// `batch_operator_detail::build_missing` with each client made for `role` by `make_outpost_client`.
   template <typename Key, typename Built, typename Wrap>
   std::vector<unserviceable_chain> build_missing(std::map<Key, Built>& built,
                                                  const std::vector<outpost_descriptor>& chains,
                                                  solana_outpost_role role, Wrap&& wrap) {
      return batch_operator_detail::build_missing(
         built, chains, [&](const outpost_descriptor& op) { return make_outpost_client(op, role); },
         std::forward<Wrap>(wrap));
   }

   /// Drop what `built` holds for a chain that left `chains`, or whose deployment moved (`setoutpost`), calling
   /// `on_drop(chain_code, why)` for each, `why` being `absent_why` or "redeployed", so the next `build_missing` builds
   /// it again for the new address.
   template <typename Key, typename Built, typename OnDrop>
   static void drop_stale(std::map<Key, Built>& built, const std::vector<outpost_descriptor>& chains,
                          std::string_view absent_why, OnDrop&& on_drop) {
      for (auto it = built.begin(); it != built.end();) {
         const outpost_descriptor* current = find_outpost(chains, it->first);
         if (current != nullptr && it->second.deployment.matches(*current)) {
            ++it;
            continue;
         }
         on_drop(it->first, current == nullptr ? absent_why : std::string_view{"redeployed"});
         it = built.erase(it);
      }
   }

   /// Name the relayed chains this node cannot serve and shut it down, so the failure is visible to a supervisor
   /// instead of hiding behind a running process. Only the operator can fix it (it is local config).
   void quit_unserviceable(const std::vector<unserviceable_chain>& unserviceable, size_t relayed_count,
                           std::string_view why_every_chain) {
      for (const auto& [code, why] : unserviceable) {
         elog("batch_operator: cannot relay chain {}: {}", code, why);
      }
      elog("batch_operator: cannot relay {} of the {} chain(s) this operator serves, shutting down node ({})",
           unserviceable.size(), relayed_count, why_every_chain);
      app().quit();
   }

   /// Construct an `outpost_opp_job` per relayed outpost. Idempotent: already-built jobs stay.
   /// Called from `refresh_relay`; scheduling is handled separately so
   /// startup-created jobs and later-relayed jobs share the same path.
   ///
   /// A chain this operator serves seats it in that chain's groups, so an
   /// operator that cannot reach the chain cannot do its job — it would simply
   /// withhold deliveries for that chain and drag its group below consensus.
   /// An unserviceable relayed chain is therefore FATAL, not skippable; a chain
   /// the operator does not serve is never built, so it is never refused. This
   /// runs after the sync gate, where `sysio.chains` is actually readable.
   void build_opp_jobs(const std::vector<outpost_descriptor>& relay_outposts) {
      if (!depot_ops_backing) return; // plugin not initialized yet
      const std::vector<unserviceable_chain> unserviceable = build_missing(
         opp_jobs, relay_outposts, solana_outpost_role::batch_operator,
         [&](const outpost_descriptor& op, const std::shared_ptr<sysio::outpost_client>& client) {
            std::shared_ptr<sysio::outpost_opp_job> job =
               std::make_shared<sysio::outpost_opp_job>(client, *depot_ops_backing);
            ilog("batch_operator: built outpost_opp_job for {}", client->to_string());
            return built_opp_job{std::move(job), outpost_deployment{op}};
         });
      if (!unserviceable.empty()) {
         quit_unserviceable(unserviceable, relay_outposts.size(),
                            "a group member must deliver on every chain it serves");
      }
   }

   /// Forget a cron job ID after the job has been cancelled individually.
   void forget_cron_job_id(cron_service::job_id_t id) {
      cron_job_ids.erase(std::remove(cron_job_ids.begin(), cron_job_ids.end(), id),
                         cron_job_ids.end());
   }

   /// Cancel the outbound, inbound, backlog and follow cron entries for one outpost, if they exist.
   void cancel_scheduled_opp_job(uint64_t chain_code) {
      auto sched_it = scheduled_opp_jobs.find(chain_code);
      if (sched_it == scheduled_opp_jobs.end()) return;
      if (cron_svc) {
         cron_svc->cancel(sched_it->second.outbound);
         cron_svc->cancel(sched_it->second.inbound);
         cron_svc->cancel(sched_it->second.backlog);
         cron_svc->cancel(sched_it->second.follow);
      }
      forget_cron_job_id(sched_it->second.outbound);
      forget_cron_job_id(sched_it->second.inbound);
      forget_cron_job_id(sched_it->second.backlog);
      forget_cron_job_id(sched_it->second.follow);
      scheduled_opp_jobs.erase(sched_it);
   }

   /// Drop relay jobs that no longer match `job_outposts`: the chain went
   /// inactive or is no longer relayed (left with no seat, evicted), the
   /// operator's own status is refused by `sysio.msgch::deliver` (`absent_why`
   /// names which), or governance moved its remote deployment with `setoutpost`.
   /// `build_opp_jobs` rebuilds what is dropped here on the same refresh, so an
   /// address change costs one tick rather than an operator restart — without
   /// it a redeployed outpost would keep receiving deliveries at a dead
   /// address, and inbound reads would keep polling the old contract.
   void prune_stale_opp_jobs(const std::vector<outpost_descriptor>& job_outposts, std::string_view absent_why) {
      drop_stale(opp_jobs, job_outposts, absent_why, [&](uint64_t chain_code, std::string_view why) {
         cancel_scheduled_opp_job(chain_code);
         ilog("batch_operator: removed outpost_opp_job for {} outpost {}", why, fc::slug_name{chain_code}.to_string());
      });
   }

   /// Schedule one cron direction for an outpost relay job, every `interval`.
   cron_service::job_id_t schedule_opp_job_direction(uint64_t chain_code,
                                                     const std::shared_ptr<sysio::outpost_opp_job>& job,
                                                     std::string_view direction,
                                                     void (sysio::outpost_opp_job::*runner)(),
                                                     fc::microseconds interval) {
      sysio::services::cron_service::job_schedule sched;
      sched.milliseconds = {sysio::services::cron_service::job_schedule::step_value{whole_milliseconds(interval)}};
      sysio::services::cron_service::job_metadata_t meta;
      meta.label         = std::format("outpost_opp_{}_{}", direction, chain_code);
      meta.one_at_a_time = true;
      auto id = cron_svc->add(sched,
                              [job_wp = std::weak_ptr<sysio::outpost_opp_job>(job), runner]() {
                                 if (auto j = job_wp.lock()) ((*j).*runner)();
                              },
                              meta);
      cron_job_ids.push_back(id);
      ilog("batch_operator_plugin: scheduled {} for {} (id={}, every {}ms)",
           meta.label, job->client().to_string(), id, whole_milliseconds(interval));
      return id;
   }

   /// Schedule the outbound, inbound and backlog cron jobs for a single relayed outpost, every `interval`, and its
   /// follow job every `outpost_follow_poll`. Jobs already scheduled at another interval (the chain's epoch duration
   /// changed) are rescheduled; the job's own mutex serializes a run of the old entries with one of the new.
   void schedule_opp_job(uint64_t chain_code, const std::shared_ptr<sysio::outpost_opp_job>& job,
                         fc::microseconds interval) {
      if (!cron_svc || shutting_down) return;
      if (const auto scheduled = scheduled_opp_jobs.find(chain_code); scheduled != scheduled_opp_jobs.end()) {
         if (scheduled->second.interval == interval) return;
         cancel_scheduled_opp_job(chain_code);
      }
      const cron_service::job_id_t outbound_id = schedule_opp_job_direction(
         chain_code, job, "outbound", &sysio::outpost_opp_job::run_outbound, interval);
      const cron_service::job_id_t inbound_id = schedule_opp_job_direction(
         chain_code, job, "inbound", &sysio::outpost_opp_job::run_inbound, interval);
      const cron_service::job_id_t backlog_id = schedule_opp_job_direction(
         chain_code, job, "backlog", &sysio::outpost_opp_job::run_backlog, interval);
      const cron_service::job_id_t follow_id = schedule_opp_job_direction(
         chain_code, job, "follow", &sysio::outpost_opp_job::run_follow, outpost_follow_poll);
      scheduled_opp_jobs.emplace(chain_code, scheduled_opp_job_ids{
         .outbound = outbound_id,
         .inbound  = inbound_id,
         .backlog  = backlog_id,
         .follow   = follow_id,
         .interval = interval,
      });
   }

   /// Schedule every built relay job at its chain's poll interval.
   void schedule_opp_jobs() {
      for (const auto& [chain_code, built] : opp_jobs) {
         schedule_opp_job(chain_code, built.job,
                          batch_operator_detail::poll_interval_of(chain_epochs, chain_code, epoch_poll));
      }
   }

   // -----------------------------------------------------------------------
   //  Signers
   // -----------------------------------------------------------------------

   /// The signer of `role`, declaring `level`: the one operator-configured WIRE signature provider whose key alone
   /// satisfies `level` on chain. Nullopt, logged, when there is none, when there is more than one (the choice would
   /// fall to provider order), when its signatures do not recover to its key, or when `level` may not declare one
   /// of `actions`. Call on the main thread, after the sync gate.
   std::optional<signer> resolve_signer(std::string_view role, const chain::permission_level& level,
                                        std::span<const pushed_action> actions) {
      const chain::controller& chain    = chain_plug->chain();
      const std::vector<pushed_action> unlinked = batch_operator_detail::unlinked_actions(
         actions, [&](const pushed_action& a) {
            return permission_satisfies_link(chain, level, chain::name(a.contract), chain::name(a.action));
         });
      for (const auto& [contract, action] : unlinked) {
         elog("batch_operator: {} declares {}@{}, which may not authorize {}::{}: link that action to it",
              role, level.actor.to_string(), level.permission.to_string(), contract, action);
      }
      const bool linked = unlinked.empty();
      signature_provider_manager_plugin& sig_plug = app().get_plugin<signature_provider_manager_plugin>();
      const batch_operator_detail::signer_choice<fc::crypto::signature_provider_ptr> choice =
         batch_operator_detail::choose_signer(
         sig_plug.query_providers(std::nullopt, fc::crypto::chain_kind_wire),
         [&](const fc::crypto::signature_provider_ptr& provider) {
            return sig_plug.is_operator_configured_provider(provider->key_name) &&
                   key_alone_satisfies(chain, level, provider->public_key);
         });
      if (!choice.chosen) {
         elog("batch_operator: {} needs exactly one configured WIRE signature provider whose key alone satisfies "
              "{}@{}, found {}", role, level.actor.to_string(), level.permission.to_string(), choice.matches);
         return std::nullopt;
      }
      const fc::sha256 probe = fc::sha256::hash(SIGNER_PROBE.data(), SIGNER_PROBE.size());
      if (!batch_operator_detail::signs_for_its_key(role, **choice.chosen, probe) || !linked) return std::nullopt;
      return signer{.auth = level, .provider = *choice.chosen};
   }

   /// Resolve the signer of every enabled role. False when one cannot be resolved, after both are reported.
   bool resolve_signers() {
      bool resolved = true;
      if (enabled) {
         // A disabled crank's action is not required: its link cannot stop the node.
         const std::vector<pushed_action> relay_actions = batch_operator_detail::required_actions(
            RELAY_ACTIONS, std::array{batch_operator_detail::optional_action{KICK_ACTION, kick_crank_enabled}});
         relay_signer = resolve_signer("the relay", {operator_account, chain::config::active_name}, relay_actions);
         resolved     = relay_signer.has_value() && resolved;
      }
      if (underwriter_enabled) {
         underwriter_signer = resolve_signer("the underwriter", underwriter_auth, UNDERWRITER_ACTIONS);
         resolved           = underwriter_signer.has_value() && resolved;
      }
      return resolved;
   }

   // -----------------------------------------------------------------------
   //  Underwriter
   // -----------------------------------------------------------------------

   /**
    * One pass of the underwriter, run by its own cron job: bond each OPEN `sysio.synd` envelope request whose
    * envelope the outpost has confirmed, crank `sysio.synd`, then approve, claim and prune what it bonded.
    * `underwriter::plan_actions` plans underwriting actions and `synd_crank_state` schedules cranks. This reads
    * their inputs and pushes their actions, all signed by `underwriter_signer`.
    *
    * Bonding is what releases an envelope's syndications, so a request is bonded only when its outpost authenticates
    * its digest directly or authenticates a later WIRE-accepted checkpoint covering its accepted envelope, within
    * the token's exposure cap and the account's balance, while the andon cord is clear, and while no bond of the
    * underwriter's has been ruled INVALID since the node started. A pass whose funding or freeze reads fail does
    * nothing: planning from part of that state could exceed a cap or miss a freeze. What it cannot act on waits for
    * a later pass and is logged on every pass it holds; deduplicating those lines is left to log tooling.
    */
   void underwriter_tick() {
      if (shutting_down || !underwriter_enabled) return;
      try {
         run_underwriter_pass();
      } FC_LOG_AND_DROP();
   }

   /// The body of `underwriter_tick`.
   void run_underwriter_pass() {
      refresh_underwriter_chain_view();
      if (!underwriter_contracts_deployed) return;
      if (!underwriter_signer_valid) {   // nothing it pushes could be authorized
         report_stale_signer(*underwriter_signer, "the underwriter");
         return;
      }
      // Chain time governs contract windows and reservation expiry; wall time also guards startup after failover.
      const fc::time_point head_time = underwriter_head_time.load();
      if (head_time == fc::time_point()) return;
      const fc::time_point now = fc::time_point::now();
      if (now - underwriter_clients_at >= UNDERWRITER_CLIENTS_INTERVAL) {
         underwriter_clients_at = now;
         underwriter_refresh_clients();
      }

      const std::optional<std::map<fc::slug_name, liq_token>> tokens = read_liq_tokens();
      if (!tokens) return;
      std::optional<uw::plan_inputs> in = read_underwriter_state(*tokens, head_time);
      if (!in || shutting_down) return;
      const std::optional<batch_operator_detail::chain_epoch_indexes> current_epochs = read_underwriter_epochs();
      if (shutting_down) return;
      uw::remember_bonded(underwriter_bonded, in->bonds, in->requests);
      if (underwriter_forfeits.note(uw::forfeited_requests(in->requests, underwriter_bonded))) {
         elog("batch_operator: underwriter stops bonding until the node is restarted: request {} was ruled INVALID "
              "with our bond on it", *underwriter_forfeits.halted_by);
      }
      in->bonded = underwriter_bonded;
      in->halted = underwriter_forfeits.halted_by.has_value();
      if (!underwriter_accepts_after) {
         underwriter_accepts_after = uw::startup_accept_deadline(in->now, now, PUSH_EXPIRATION);
      }
      in->accepts_after = underwriter_accepts_after;
      in->pending_accepts = underwriter_pending_accepts;
      if (!in->frozen && !in->halted) {
         read_accepted_prefixes(*in);
         in->emitted = read_emitted_digests(*in);
      }
      const uw::plan plan = uw::plan_actions(*in);
      underwriter_pending_accepts = plan.pending_accepts;
      report_plan(*in, plan);
      const fc::time_point crank_now = fc::time_point::now();
      const bool crank_due = underwriter_crank.due(plan, in->requests, current_epochs, crank_now,
                                                   UNDERWRITER_IDLE_CRANK_INTERVAL);
      push_plan(plan, crank_due, current_epochs, crank_now);
      underwriter_scan_from = uw::next_scan_start(underwriter_scan_from, in->requests, in->bonds, underwriter_bonded,
                                                underwriter_pending_accepts);

      if (now - underwriter_housekeeping_at >= UNDERWRITER_HOUSEKEEPING_INTERVAL) {
         underwriter_housekeeping_at = now;
         for (const uw::request_id_t id : plan.forfeit_claims) underwriter_claim(id);
         underwriter_prune(*tokens);
      }
   }

   /// Refresh what the underwriter reads in a read window: the contracts' presence, the head block's time and its
   /// key's validity, as `refresh_yield_contract_presence` does for the yield cranks.
   void refresh_underwriter_chain_view() {
      app().executor().post(appbase::priority::low, appbase::exec_queue::read_only, [this] {
         if (shutting_down) return;
         const chain::controller& controller = chain_plug->chain();
         andon_deployed                      = runs_code(controller, uw::andon::account);
         underwriter_head_time               = controller.head().block_time();
         note_signer_validity(controller, underwriter_signer, underwriter_signer_valid);
         const bool deployed = std::ranges::all_of(UNDERWRITER_CONTRACTS, [&](const char* account) {
            return runs_code(controller, account);
         });
         if (underwriter_contracts_deployed.exchange(deployed) != deployed) {
            std::string accounts;
            for (const char* account : UNDERWRITER_CONTRACTS) {
               accounts += std::format("{}{}", accounts.empty() ? "" : ", ", account);
            }
            ilog("batch_operator: underwriter {}: {} {}", deployed ? "active" : "idle", accounts,
                 deployed ? "all run code" : "do not all run code yet");
         }
      });
   }

   /// Refresh `valid` from whether `s`'s key still satisfies its authorization on chain. A rotated key needs a
   /// restart: signers are chosen once, at startup. Call from a read window.
   static void note_signer_validity(const chain::controller& chain, const std::optional<signer>& s,
                                    std::atomic<bool>& valid) {
      if (s) valid = key_alone_satisfies(chain, s->auth, s->provider->public_key);
   }

   /// Log that `s`'s key no longer satisfies its authorization.
   static void report_stale_signer(const signer& s, std::string_view role) {
      elog("batch_operator: {}'s key no longer satisfies {}@{}; restart the node with the new key", role,
           s.auth.actor.to_string(), s.auth.permission.to_string());
   }

   /// Push one action as the underwriter. True when the transaction was accepted; a refusal is logged by the push
   /// callback.
   /// `submitted_until` is set once queued, even if acceptance later times out or fails.
   bool underwriter_push(const char* contract, const char* action, const fc::variant_object& data,
                          std::optional<fc::time_point_sec>* submitted_until = nullptr,
                          std::shared_ptr<batch_operator_detail::async_action_completion>* completion = nullptr) {
      if (shutting_down) return false;
      try {
         return push_action(contract, action, *underwriter_signer, data, DEPOT_CALL_TIMEOUT, submitted_until,
                            batch_operator_detail::refusal_log::error, completion) == push_outcome::accepted;
      } catch (const fc::exception& e) {
         wlog("batch_operator: underwriter {}::{}: {}", contract, action, e.to_string());
      } catch (const std::exception& e) {
         wlog("batch_operator: underwriter {}::{}: {}", contract, action, e.what());
      }
      return false;
   }

   /// Push what the plan decided: accepts first, so their releases start this pass, then the crank, approves and
   /// claims. Reserve each submitted accept until the irreversible view accounts for it or its transaction expires;
   /// a partial accept leaves the request OPEN, so the contract cannot refuse a repeated contribution for us.
   /// `crank_due` includes chain epoch changes, prior inline work, accepts/approvals, outcome synchronization and idle
   /// recovery. Keep the decision's clock even when accepts wait for their delivery callbacks.
   void push_plan(const uw::plan& plan, bool crank_due,
                  const std::optional<batch_operator_detail::chain_epoch_indexes>& current_epochs,
                  fc::time_point crank_now) {
      for (const uw::accept_action& accept : plan.accepts) {
         std::optional<fc::time_point_sec> submitted_until;
         const bool accepted = underwriter_push(uw::bond::account, uw::bond::action_accept,
                              fc::mutable_variant_object()
                                 (uw::bond::field::underwriter, underwriter_auth.actor)
                                 (uw::bond::field::request_id,  accept.request_id)
                                 (uw::bond::field::amount,      accept.amount.get_amount()), &submitted_until);
         // A timeout does not cancel the queued submission. Reserve it regardless of the callback result.
         uw::remember_submitted_accept(underwriter_pending_accepts, accept, submitted_until);
         if (accepted) {
            ilog("batch_operator: underwriter pushed an accept of request {} ({})", accept.request_id,
                 accept.amount.to_string());
         }
      }
      if (crank_due) {
         underwriter_crank.note(current_epochs, crank_now);
         underwriter_push(uw::synd::account, uw::synd::action_crank,
                          fc::mutable_variant_object()(uw::synd::field::limit, UNDERWRITER_CRANK_LIMIT), nullptr,
                          &underwriter_crank.completion);
      }
      for (const uw::request_id_t id : plan.approves) {
         underwriter_push(uw::bond::account, uw::bond::action_approve,
                          fc::mutable_variant_object()(uw::bond::field::request_id, id));
      }
      for (const uw::request_id_t id : plan.claims) underwriter_claim(id);
   }

   /// Push `sysio.bond::claim` of the underwriter's bond on request `id`.
   void underwriter_claim(uw::request_id_t id) {
      underwriter_push(uw::bond::account, uw::bond::action_claim,
                       fc::mutable_variant_object()
                          (uw::bond::field::request_id, id)
                          (uw::bond::field::account,    underwriter_auth.actor));
   }

   /// Report what the plan leaves to people: a freeze, a halt, challenged and forfeited requests, and requests left
   /// awaiting further coverage.
   void report_plan(const uw::plan_inputs& in, const uw::plan& plan) {
      std::map<uw::request_id_t, const uw::request*> by_id;
      for (const uw::request& r : in.requests) by_id.emplace(r.id, &r);
      const auto name_of = [&](uw::request_id_t id) {
         const auto r = by_id.find(id);
         return r == by_id.end() ? std::format("request {}", id) : describe(*r->second);
      };
      if (in.frozen) {
         wlog("batch_operator: underwriter paused: the sysio.andon cord is pulled, so nothing is bonded, approved or "
              "claimed until it clears");
      }
      if (underwriter_forfeits.halted_by) {
         elog("batch_operator: underwriter bonds nothing until the node is restarted: {} was ruled INVALID with our "
              "bond on it", name_of(*underwriter_forfeits.halted_by));
      }
      for (const uw::request_id_t id : plan.held) {
         elog("batch_operator: underwriter {} is challenged (HELD) with our bond on it: sysio must rule it",
              name_of(id));
      }
      for (const uw::request_id_t id : plan.blocked) {
         elog("batch_operator: underwriter {} was challenged (HELD) before it was bonded: its pair releases nothing "
              "until a judge rules it", name_of(id));
      }
      for (const uw::request_id_t id : plan.forfeited) {
         elog("batch_operator: underwriter {} was ruled INVALID: our bond on it is forfeited", name_of(id));
      }
      for (const uw::waiting_request& waiting : plan.waiting) {
         if (waiting.reason == uw::wait_reason::CONTRADICTED) {
            report_contradiction(in, waiting.request_id);
            continue;
         }
         if (waiting.reason == uw::wait_reason::PENDING_ACCEPT || waiting.reason == uw::wait_reason::STARTUP_FINALITY) {
            ilog("batch_operator: underwriter left the rest of {} awaiting coverage: {}", name_of(waiting.request_id),
                 magic_enum::enum_name(waiting.reason));
         } else {
            wlog("batch_operator: underwriter left the rest of {} awaiting coverage: {}", name_of(waiting.request_id),
                 magic_enum::enum_name(waiting.reason));
         }
      }
   }

   /// Report a request whose statement names a digest its outpost did not record for that epoch: the depot accepted
   /// an envelope the outpost never emitted, or the statement misstates it. It is never bonded.
   void report_contradiction(const uw::plan_inputs& in, uw::request_id_t request_id) {
      const auto r = std::ranges::find(in.requests, request_id, &uw::request::id);
      if (r == in.requests.end()) return;
      const std::optional<uw::envelope_statement> s = uw::decode_statement(r->statement);
      if (!s) return;
      const auto emitted = in.emitted.find({s->chain_code, s->epoch_index});
      if (emitted == in.emitted.end()) return;
      elog("batch_operator: underwriter: {} states digest {}, but outpost {} recorded {} for epoch {}; not bonded",
           describe(*r), s->digest.str(), s->chain_code.to_string(), emitted->second.str(), s->epoch_index);
   }

   /// The next `sysio.bond::prune` of `underwriter_prune_sweep`, and `sysio.synd::pruneenv` for every shadow's pair.
   /// Both are permissionless and bounded by UNDERWRITER_PRUNE_LIMIT.
   void underwriter_prune(const std::map<fc::slug_name, liq_token>& tokens) {
      uw::prune_sweep& sweep = underwriter_prune_sweep;
      if (!sweep.last) {
         const std::optional<uw::request_id_page> newest = read_bond_request_ids(0, 1, true);
         if (newest) sweep.last = newest->ids.empty() ? 0 : newest->ids.front();
      }
      const std::optional<uw::request_id_page> page =
         read_bond_request_ids(sweep.from, UNDERWRITER_PRUNE_LIMIT + 1, false);
      const bool pruned = underwriter_push(uw::bond::account, uw::bond::action_prune,
                                           fc::mutable_variant_object()
                                              (uw::bond::field::from_id, sweep.from)
                                              (uw::bond::field::limit,   UNDERWRITER_PRUNE_LIMIT));
      if (pruned && page && sweep.last) sweep.advance(*page, UNDERWRITER_PRUNE_LIMIT);
      for (const auto& [token_code, token] : tokens) {
         underwriter_push(uw::synd::account, uw::synd::action_pruneenv,
                          fc::mutable_variant_object()
                             (uw::synd::field::chain_code, token.chain_code)
                             (uw::synd::field::token_code, token_code)
                             (uw::synd::field::limit,      UNDERWRITER_PRUNE_LIMIT));
      }
   }

   /// Keep one outpost client per active chain for verification, rebuilding one whose deployment moved. A chain this
   /// node cannot serve is reported and its requests wait; the other chains go on.
   void underwriter_refresh_clients() {
      try {
         const std::optional<std::vector<outpost_descriptor>> active = read_active_outposts();
         if (!active) return;
         drop_stale(underwriter_clients, *active, "inactive", [](fc::slug_name chain_code, std::string_view why) {
            ilog("batch_operator: underwriter dropped its client for {} outpost {}", why, chain_code.to_string());
         });
         const std::vector<unserviceable_chain> unserviceable = build_missing(
            underwriter_clients, *active, solana_outpost_role::underwriter,
            [](const outpost_descriptor& op, const std::shared_ptr<sysio::outpost_client>& client) {
               return built_outpost_client{client, outpost_deployment{op}};
            });
         for (const unserviceable_chain& chain : unserviceable) {
            elog("batch_operator: underwriter cannot verify chain {}, its requests wait: {}", chain.code, chain.why);
         }
      } catch (const fc::exception& e) {
         wlog("batch_operator: underwriter could not refresh its outpost clients: {}", e.top_message());
      } catch (const std::exception& e) {
         wlog("batch_operator: underwriter could not refresh its outpost clients: {}", e.what());
      }
   }

   /// Everything a pass decides from but the verification, or nullopt when a read failed (logged by chain_plugin).
   std::optional<uw::plan_inputs> read_underwriter_state(const std::map<fc::slug_name, liq_token>& tokens,
                                                         fc::time_point now) {
      uw::plan_inputs in;
      // Separate LIB read windows: time must precede requests, then bonds, then balances so retiring a reservation
      // on request state or expiry cannot omit its landed contribution from the later exposure and balance reads.
      in.now        = now;
      std::optional<std::vector<uw::request>> requests = read_bond_requests(underwriter_scan_from, symbols_of(tokens));
      if (!requests) return std::nullopt;
      in.requests = std::move(*requests);
      std::optional<std::map<uw::request_id_t, uw::bond_position>> bonds =
         read_own_bonds(underwriter_scan_from, in.requests);
      if (!bonds) return std::nullopt;
      in.bonds = std::move(*bonds);
      in.exposure_policies = exposure_policies_by_token(tokens);
      std::optional<std::map<fc::slug_name, chain::asset>> balances = read_own_balances(tokens);
      if (!balances) return std::nullopt;
      in.balances                     = std::move(*balances);
      const std::optional<bool> frozen = read_cord_pulled();
      if (!frozen) return std::nullopt;
      in.frozen = *frozen;
      return in;
   }

   /// Every chain's consensus epoch index, one `epochstate` row per chain; empty before any chain's genesis advance.
   /// A failed read, or a row that does not decode, omits only the epoch trigger.
   std::optional<batch_operator_detail::chain_epoch_indexes> read_underwriter_epochs() {
      const std::optional<fc::variants> rows = read_all_rows(epoch::account, epoch::account, epoch::table_epochstate);
      if (!rows) return std::nullopt;
      try {
         return batch_operator_detail::epoch_indexes_of(*rows);
      } catch (const fc::exception& error) {
         elog("batch_operator: underwriter cannot read the chains' consensus epochs: {}", error.top_message());
         return std::nullopt;
      }
   }

   /// The symbol of every token a request can be bonded in: each `sysio.liq` shadow, and WIRE.
   static uw::token_symbols symbols_of(const std::map<fc::slug_name, liq_token>& tokens) {
      uw::token_symbols out{{uw::wire::token_code, uw::wire::asset_symbol}};
      for (const auto& [token_code, token] : tokens) out.emplace(token_code, token.symbol);
      return out;
   }

   /// Every `sysio.bond::requests` row from id `from` that decodes with `symbols`, or nullopt when the read failed.
   std::optional<std::vector<uw::request>> read_bond_requests(uw::request_id_t from, const uw::token_symbols& symbols) {
      const std::optional<fc::variants> rows = read_all_rows(uw::bond::account, uw::bond::account,
                                                             uw::bond::table_requests,
                                                             fc::mutable_variant_object()(uw::bond::field::id, from));
      if (!rows) return std::nullopt;
      std::vector<uw::request> out;
      size_t                   undecodable = 0;
      for (const fc::variant& r : *rows) {
         std::optional<uw::request> decoded = uw::decode_request(r.get_object(), symbols);
         if (decoded) out.push_back(std::move(*decoded));
         else ++undecodable;
      }
      if (undecodable > 0) {
         elog("batch_operator: underwriter skips {} sysio.bond::requests row(s) that do not decode", undecodable);
      }
      return out;
   }

   /// The ids of at most `count` `sysio.bond::requests` rows from id `from`, newest first if `newest_first`, or nullopt
   /// when the read failed or a row carries no id.
   std::optional<uw::request_id_page> read_bond_request_ids(uw::request_id_t from, uint32_t count, bool newest_first) {
      sysio::chain_apis::read_only::get_table_rows_params p;
      p.code        = chain::name(uw::bond::account);
      p.scope       = uw::bond::account;
      p.table       = uw::bond::table_requests;
      p.lower_bound = fc::json::to_string(fc::mutable_variant_object()(uw::bond::field::id, from),
                                          fc::json::yield_function_t{});
      p.limit       = count;
      p.reverse     = newest_first;
      p.values_only = true;
      const std::optional<sysio::chain_apis::read_only::get_table_rows_result> rows = read_table_checked(std::move(p));
      if (!rows) return std::nullopt;
      uw::request_id_page page{.more = rows->more};
      try {
         for (const fc::variant& r : rows->rows) page.ids.push_back(r.get_object()[uw::bond::field::id].as_uint64());
      } catch (const fc::exception& e) {
         elog("batch_operator: underwriter cannot read sysio.bond::requests ids: {}", e.top_message());
         return std::nullopt;
      }
      return page;
   }

   /// The underwriter's `sysio.bond::bonds` rows on requests from id `from`, by request id, each in its request's
   /// token, or nullopt when the read failed or one of them does not decode or names no request among `requests`: a
   /// bond it cannot read or attribute to a token must not drop out of its exposure. The table is keyed by request id
   /// first, and the scan window `from` holds every request the underwriter has a bond on.
   std::optional<std::map<uw::request_id_t, uw::bond_position>>
   read_own_bonds(uw::request_id_t from, const std::vector<uw::request>& requests) {
      const std::optional<fc::variants> rows =
         read_all_rows(uw::bond::account, uw::bond::account, uw::bond::table_bonds,
                       fc::mutable_variant_object()(uw::bond::field::request_id, from)
                                                   (uw::bond::field::underwriter, chain::name()));
      if (!rows) return std::nullopt;
      std::map<uw::request_id_t, uw::bond_position> out;
      try {
         for (const fc::variant& r : *rows) {
            const std::optional<uw::bond_position> b =
               uw::decode_bond(r.get_object(), underwriter_auth.actor, requests);
            if (b) out.emplace(b->request_id, *b);
         }
      } catch (const fc::exception& e) {
         elog("batch_operator: underwriter skips this pass: {}", e.top_message());
         underwriter_scan_from = 0;   // read every request next pass, in case the scan window was what missed one
         return std::nullopt;
      }
      return out;
   }

   /// Every `sysio.liq` shadow by registry token code, or nullopt when the read failed.
   std::optional<std::map<fc::slug_name, liq_token>> read_liq_tokens() {
      namespace liq   = batch_operator_detail::liq;
      const std::optional<fc::variants> rows = read_all_rows(liq::account, liq::account, liq::table_stat);
      if (!rows) return std::nullopt;
      std::map<fc::slug_name, liq_token> out;
      size_t                             undecodable = 0;
      for (const fc::variant& r : *rows) {
         try {
            const fc::variant_object& row = r.get_object();
            out.emplace(row[liq::field::token_code].as<fc::slug_name>(),
                        liq_token{
                           .symbol     = chain::asset::from_string(row[liq::field::supply].as_string()).get_symbol(),
                           .chain_code = row[liq::field::chain_code].as<fc::slug_name>(),
                        });
         } catch (const fc::exception&) {
            ++undecodable;
         }
      }
      if (undecodable > 0) {
         elog("batch_operator: underwriter skips {} sysio.liq::stat row(s) that do not decode", undecodable);
      }
      return out;
   }

   /// Exposure policies keyed by registry token code, preserving explicit unlimited entries. A finite cap whose
   /// precision differs from its shadow's is not applied; a policy that names no shadow is reported.
   std::map<fc::slug_name, batch_operator_detail::exposure_policy>
   exposure_policies_by_token(const std::map<fc::slug_name, liq_token>& tokens) {
      std::map<fc::slug_name, chain::symbol> shadows;
      for (const auto& [token_code, token] : tokens) {
         shadows.emplace(token_code, token.symbol);
      }
      return batch_operator_detail::resolve_exposure_policies(
         underwriter_exposure_policies, shadows,
         [](const chain::asset& cap, const chain::symbol& shadow) {
            elog("batch_operator: batch-underwriter-max-exposure {} does not match the shadow's symbol {}; not "
                 "underwriting it", cap.to_string(), shadow.to_string());
         },
         [](const char* option, const std::string& value) {
            wlog("batch_operator: {} {} names no sysio.liq shadow", option, value);
         });
   }

   /// The underwriter's `sysio.liq` balances by registry token code, or nullopt when the read failed.
   std::optional<std::map<fc::slug_name, chain::asset>>
   read_own_balances(const std::map<fc::slug_name, liq_token>& tokens) {
      namespace liq = batch_operator_detail::liq;
      const std::optional<fc::variants> rows =
         read_all_rows(liq::account, underwriter_auth.actor.to_string(), liq::table_accounts);
      if (!rows) return std::nullopt;
      std::map<chain::symbol_code, chain::asset> by_symbol;
      for (const fc::variant& r : *rows) {
         try {
            const chain::asset held = chain::asset::from_string(r.get_object()[liq::field::balance].as_string());
            by_symbol.insert_or_assign(held.get_symbol().to_symbol_code(), held);
         } catch (const fc::exception&) {
            // A row that does not decode is no balance to bond from.
         }
      }
      std::map<fc::slug_name, chain::asset> out;
      for (const auto& [token_code, token] : tokens) {
         const auto held = by_symbol.find(token.symbol.to_symbol_code());
         if (held != by_symbol.end() && held->second.get_symbol() == token.symbol && held->second.get_amount() > 0) {
            out.emplace(token_code, held->second);
         }
      }
      return out;
   }

   /// Whether the `sysio.andon` cord is pulled, or nullopt when that cannot be read. Clear until `sysio.andon` runs
   /// code, and while it holds no cord row.
   std::optional<bool> read_cord_pulled() {
      if (!andon_deployed) return false;
      sysio::chain_apis::read_only::get_table_rows_params p;
      p.code        = chain::name(uw::andon::account);
      p.scope       = uw::andon::account;
      p.table       = uw::andon::table_cord;
      p.limit       = 1;
      p.values_only = true;
      const std::optional<sysio::chain_apis::read_only::get_table_rows_result> rows = read_table_checked(std::move(p));
      if (!rows) return std::nullopt;
      if (rows->rows.empty()) return false;
      try {
         return rows->rows.front().get_object()[uw::andon::field::pulled].as_bool();
      } catch (const fc::exception&) {
         elog("batch_operator: underwriter pauses: the sysio.andon cord does not decode");
         return std::nullopt;
      }
   }

   /// Read WIRE's irreversible stream tips and bind each older OPEN request to its original accepted syndication
   /// row. `sysio.msgch` enforces every predecessor link; `sysio.synd` creates these immutable identities only from
   /// its accepted dispatch. `sysio.bond` assigns the request id and `sysio.synd` records it by statement lookup.
   /// No historical body or audit log is needed.
   /// Missing/malformed rows provide no prefix proof; direct outpost verification remains available.
   void read_accepted_prefixes(uw::plan_inputs& in) {
      const auto wanted = uw::wanted_envelopes(in.requests);
      if (wanted.empty()) return;
      const auto tips = read_all_rows(msgch::account, msgch::account, msgch::table_outpcons);
      if (!tips) return;
      for (const auto& value : *tips) {
         try {
            const auto checkpoint = uw::decode_checkpoint(value.get_object());
            if (checkpoint) in.checkpoints.emplace(*checkpoint);
         } catch (const fc::exception& e) {
            wlog("batch_operator: underwriter cannot decode an accepted stream tip: {}", e.top_message());
         }
      }
      for (const auto& request : in.requests) {
         if (request.state != uw::request_state::OPEN || !uw::is_envelope_request(request) ||
             request.bonded >= request.covered) continue;
         const auto s = uw::decode_statement(request.statement);
         if (!s || s->token_code != request.token_code) continue;
         const auto tip = in.checkpoints.find(s->chain_code);
         if (tip == in.checkpoints.end() || s->epoch_index > tip->second.epoch_index) continue;
         sysio::chain_apis::read_only::get_table_rows_params p;
         p.code = chain::name(uw::synd::account);
         p.scope = uw::synd::account;
         p.table = uw::synd::table_envelopes;
         p.find = fc::json::to_string(fc::mutable_variant_object()
            (uw::synd::field::chain_code, s->chain_code.value)
            (uw::synd::field::token_code, s->token_code.value)
            (uw::synd::field::epoch_index, s->epoch_index), fc::json::yield_function_t{});
         p.limit = EXACT_LOOKUP_LIMIT;
         p.values_only = true;
         const auto rows = read_table_checked(std::move(p));
         if (!rows || rows->rows.empty()) continue;
         const auto accepted = uw::decode_accepted_envelope(rows->rows.front().get_object());
         if (accepted && accepted->first == request.id) in.accepted.emplace(*accepted);
      }
   }

   /// Independently read a recent checkpoint per chain at the outpost client's settled commitment. If it matches
   /// WIRE, older accepted requests need no historical outpost record; otherwise try each exact requested epoch.
   /// A chain whose read fails is reported and leaves only its own requests waiting.
   std::map<uw::envelope_key, fc::sha256> read_emitted_digests(const uw::plan_inputs& in) {
      auto emitted = uw::collect_emitted(
         uw::wanted_envelopes(in.requests),
         [&](fc::slug_name chain_code, uint32_t epoch) -> std::optional<fc::sha256> {
            if (shutting_down) return std::nullopt;
            const auto client = underwriter_clients.find(chain_code);
            FC_ASSERT(client != underwriter_clients.end(), "this node has no client for it");
            return client->second.client->read_emitted_envelope_digest(epoch, delivery_timeout_of(chain_code.value));
         },
         [](fc::slug_name chain_code, const std::string& why) { report_unreadable(chain_code, why); },
         in.checkpoints, in.accepted);
      for (const auto& [chain_code, checkpoint] : in.checkpoints) {
         const auto record = emitted.find({chain_code, checkpoint.epoch_index});
         if (record == emitted.end()) continue;
         if (uw::checkpoint_verified(chain_code, checkpoint, emitted)) {
            ilog("batch_operator: underwriter verified accepted checkpoint for outpost {} epoch {} digest {}",
                 chain_code.to_string(), checkpoint.epoch_index, checkpoint.digest.str());
         } else {
            elog("batch_operator: underwriter: outpost {} epoch {} accepted checkpoint digest {}, but source "
                 "recorded {}; direct request verification required",
                 chain_code.to_string(), checkpoint.epoch_index, checkpoint.digest.str(), record->second.str());
         }
      }
      return emitted;
   }

   /// Report that `chain_code`'s outpost could not be read this pass, and why.
   static void report_unreadable(fc::slug_name chain_code, std::string_view why) {
      wlog("batch_operator: underwriter cannot read outpost {}, its requests wait: {}", chain_code.to_string(), why);
   }

   // -----------------------------------------------------------------------
   //  Helpers
   // -----------------------------------------------------------------------

   /// An unsigned depot transaction and the digest its signature covers.
   struct unsigned_trx {
      chain::signed_transaction trx;
      chain::digest_type        digest;
   };

   /// `contract::action_name` declaring `auth`, unsigned, against the current head. Reads chain state (the ABI, the
   /// head): call on the main thread or in a read window. Nullopt, logged, when it cannot be built.
   std::optional<unsigned_trx> build_unsigned(const std::string& contract, const std::string& action_name,
                                              const chain::permission_level& auth, const fc::variant_object& data) {
      const chain::controller& chain = chain_plug->chain();
      try {
         const fc::microseconds abi_time = chain_plug->get_abi_serializer_max_time();
         auto resolver = make_resolver(chain, abi_time, throw_on_yield::no);
         const chain::abi_serializer_ptr abis = resolver(chain::name(contract));
         if (!abis) {
            elog("batch_operator: no ABI found for {}", contract);
            return std::nullopt;
         }
         const chain::type_name action_type = abis->get_action_type(chain::name(action_name));
         chain::bytes action_data = abis->variant_to_binary(
            action_type, fc::variant(data), chain::abi_serializer::create_yield_function(abi_time));
         unsigned_trx out;
         out.trx.actions.emplace_back(std::vector<chain::permission_level>{auth}, chain::name(contract),
                                      chain::name(action_name), std::move(action_data));
         out.trx.set_reference_block(chain.head().id());
         out.trx.expiration = fc::time_point_sec(chain.head().block_time() + PUSH_EXPIRATION);
         out.digest         = out.trx.sig_digest(chain.get_chain_id(), out.trx.context_free_data);
         return out;
      } catch (const fc::exception& e) {
         elog("batch_operator: cannot build {}::{}: {}", contract, action_name, e.to_string());
      } catch (const std::exception& e) {
         elog("batch_operator: cannot build {}::{}: {}", contract, action_name, e.what());
      }
      return std::nullopt;
   }

   /// Submit a signed transaction through `read_write::push_transaction`, completing `completion`, within `timeout`.
   /// Resolves ABIs: call on the main thread.
   void submit(const std::shared_ptr<batch_operator_detail::async_action_completion>& completion,
               const std::string& contract, const std::string& action_name, const fc::variant& packed_var,
               fc::microseconds timeout, batch_operator_detail::refusal_log refusal) {
      try {
         std::shared_ptr<read_write> rw =
            std::make_shared<read_write>(chain_plug->get_read_write_api(timeout));
         rw->push_transaction(
            packed_var.get_object(),
            batch_operator_detail::create_push_action_callback(rw, completion, contract, action_name, refusal));
      } catch (const fc::exception& e) {
         completion->complete([&] { elog(batch_operator_detail::push_action_log::failure, contract, action_name,
                                         e.to_string()); });
      } catch (const std::exception& e) {
         completion->complete([&] { elog(batch_operator_detail::push_action_log::failure, contract, action_name,
                                         e.what()); });
      }
   }

   /// Whether `future` is ready by `deadline`. Waits in short slices and gives up once the node is shutting down,
   /// so a push in flight does not hold a cron thread, and with it shutdown, for the rest of its deadline.
   template <typename T>
   bool ready_by(const std::future<T>& future, fc::time_point deadline) const {
      constexpr auto slice = std::chrono::milliseconds(200);
      while (true) {
         const fc::microseconds left = std::max(deadline - fc::time_point::now(), fc::microseconds(0));
         const auto wait = std::min<std::chrono::microseconds>(std::chrono::microseconds(left.count()), slice);
         if (future.wait_for(wait) == std::future_status::ready) return true;
         if (left.count() == 0 || shutting_down) return false;
      }
   }

   /// Build, sign and submit a depot action, declaring `by.auth` and signed by `by.provider`. Accepted when the node
   /// accepted the transaction within `timeout`, refused when the contract refused it, otherwise unconfirmed; a refusal
   /// or failure is logged by the push callback, at `refusal`'s level.
   ///
   /// Called from cron threads, which may not read chain state: the build runs in a read window and the submission
   /// on the main thread, while the signature, possibly a remote signer, stays here. The waits do not cancel
   /// anything: each posted task owns what it uses, so returning on a timeout is safe. `submitted_until`, when
   /// supplied, records the exact signed expiration before submission and remains set on a callback timeout.
   /// `result`, when supplied, receives the push's completion once submitted, still readable after a timeout.
   push_outcome push_action(const std::string& contract,
                            const std::string& action_name,
                            const signer& by,
                            const fc::variant_object& data,
                            fc::microseconds timeout,
                            std::optional<fc::time_point_sec>* submitted_until = nullptr,
                            batch_operator_detail::refusal_log refusal = batch_operator_detail::refusal_log::error,
                            std::shared_ptr<batch_operator_detail::async_action_completion>* result = nullptr) {
      if (submitted_until) submitted_until->reset();
      if (result) result->reset();
      if (shutting_down) return push_outcome::unconfirmed;
      const fc::time_point deadline = fc::time_point::now() + timeout;
      const bool           on_main  = std::this_thread::get_id() == app().executor().get_main_thread_id();

      std::optional<unsigned_trx> trx;
      if (on_main) {
         trx = build_unsigned(contract, action_name, by.auth, data);
      } else {
         std::shared_ptr<std::promise<std::optional<unsigned_trx>>> built =
            std::make_shared<std::promise<std::optional<unsigned_trx>>>();
         std::future<std::optional<unsigned_trx>> built_future = built->get_future();
         // Shutdown is checked again when the task runs, since chain state may be going away by then.
         app().executor().post(appbase::priority::medium, appbase::exec_queue::read_only,
                               [this, built, contract, action_name, auth = by.auth, data = fc::variant_object(data)] {
                                  if (shutting_down) {
                                     built->set_value(std::nullopt);
                                     return;
                                  }
                                  built->set_value(build_unsigned(contract, action_name, auth, data));
                               });
         if (!ready_by(built_future, deadline)) {
            if (shutting_down) wlog("batch_operator: push {}::{} abandoned on shutdown", contract, action_name);
            else elog("batch_operator: push {}::{} timed out before signing", contract, action_name);
            return push_outcome::unconfirmed;
         }
         trx = built_future.get();
      }
      if (!trx) return push_outcome::unconfirmed;
      trx->trx.signatures.push_back(by.provider->sign(trx->digest));
      const fc::time_point_sec expiration = trx->trx.expiration;

      fc::variant packed_var;
      chain::to_variant(
         chain::packed_transaction(std::move(trx->trx), chain::packed_transaction::compression_type::none),
         packed_var);
      std::shared_ptr<batch_operator_detail::async_action_completion> completion =
         std::make_shared<batch_operator_detail::async_action_completion>();
      if (result) *result = completion;
      std::future<void> future = completion->get_future();
      if (submitted_until) *submitted_until = expiration;
      if (on_main) {
         submit(completion, contract, action_name, packed_var, timeout, refusal);
      } else {
         app().executor().post(appbase::priority::medium, appbase::exec_queue::read_write,
                               [this, completion, contract, action_name, packed_var = std::move(packed_var), timeout,
                                refusal] { submit(completion, contract, action_name, packed_var, timeout, refusal); });
      }
      if (!ready_by(future, deadline)) {
         if (shutting_down) wlog("batch_operator: push {}::{} abandoned on shutdown", contract, action_name);
         else elog("batch_operator: push {}::{} timed out", contract, action_name);
         return push_outcome::unconfirmed;
      }
      if (completion->succeeded()) return push_outcome::accepted;
      return completion->refused_by_contract() ? push_outcome::refused : push_outcome::unconfirmed;
   }

   // -----------------------------------------------------------------------
   //  Sync-gated startup
   // -----------------------------------------------------------------------

   /// The startup body deferred behind the sync gate: signer resolution, the relay's outpost discovery, private
   /// cron_service creation (sized from the discovered outposts), the relay's epoch_tick and the underwriter's poll,
   /// then the per-outpost relay jobs. Runs on the main thread from {@link run_deferred_startup_or_quit} once the
   /// node is synced. Deferral exists because both read chain state LOCALLY (each role's authority and links,
   /// `sysio.chains`): on a cold-booting operator node still replaying toward the deploy blocks those reads fail
   /// spuriously.
   void run_deferred_startup() {
      if (shutting_down) {
         return;
      }

      // Each role pushes as its own account. A role whose key cannot sign for it, or whose permission may not
      // authorize its actions, would only fail every push, so stop here instead, before anything is scheduled.
      if (!resolve_signers()) {
         elog("batch_operator_plugin: a configured role cannot sign its actions, shutting down node (fail-fast)");
         app().quit();
         return;
      }

      // Discover the relayed outposts before the private cron_service starts. Later epoch
      // ticks add/remove per-outpost cron jobs as the relayed chain set changes.
      if (enabled) {
         try {
            refresh_relay();
         } catch (const fc::exception& e) {
            wlog("batch_operator_plugin: initial outpost discovery failed: {}. "
                 "Starting with 0 per-outpost jobs; refresh ticks will retry after "
                 "the chain has caught up.", e.to_string());
         }
      }

      // Size the pool for every active outpost, not only the ones relayed now: a chain this operator joins later
      // gets its relay jobs on the same queued cron service. The minimum keeps the polls viable even when no
      // outposts are known yet.
      const std::size_t outpost_count    = outposts.size();
      const std::size_t relay_jobs =
         enabled ? outpost_count * OPP_CRON_JOBS_PER_OUTPOST + EPOCH_TICK_CRON_JOBS + CRANK_CRON_JOBS +
                      (kick_crank_enabled ? KICK_CRON_JOBS : 0)
                 : 0;
      const std::size_t underwriter_jobs = underwriter_enabled ? UNDERWRITER_CRON_JOBS : 0;
      const std::size_t thread_count     = std::max(relay_jobs + underwriter_jobs, MIN_CRON_THREADS);

      sysio::services::cron_service::options svc_opts;
      svc_opts.name        = "batch_operator";
      svc_opts.num_threads = thread_count;
      svc_opts.autostart   = true;

      cron_svc = sysio::services::cron_service::create(svc_opts);
      ilog("batch_operator_plugin: cron_service started with {} thread(s) ({} active outpost(s), {} relayed)",
           thread_count, outpost_count, opp_jobs.size());

      auto schedule_poll = [&](std::string label, std::function<void()> poll, fc::microseconds interval) {
         const uint32_t interval_ms = whole_milliseconds(interval);
         sysio::services::cron_service::job_schedule sched;
         sched.milliseconds = {sysio::services::cron_service::job_schedule::step_value{interval_ms}};
         sysio::services::cron_service::job_metadata_t meta;
         meta.label          = std::move(label);
         meta.one_at_a_time  = true;
         sysio::services::cron_service::job_id_t id = cron_svc->add(sched, std::move(poll), meta);
         cron_job_ids.push_back(id);
         ilog("batch_operator_plugin: scheduled {} (id={}, every {}ms)", meta.label, id, interval_ms);
      };

      // epoch_tick: refresh every chain's epoch state and election, and the relayed set. Keeps the per-chain
      // epoch, election and window accurate for every per-outpost job. It fires often enough for the shortest
      // chain epoch and reads at the relayed chains' cadence (see poll_epoch_state).
      if (enabled) {
         schedule_poll("batch_operator_epoch_tick", [this]() { poll_epoch_state(); },
                       batch_operator_detail::epoch_tick_step(epoch_poll));
         schedule_poll("batch_operator_cranks", [this]() { crank_tick(); }, epoch_poll);
      }
      if (underwriter_enabled) {
         schedule_poll("batch_operator_underwriter", [this]() { underwriter_tick(); }, epoch_poll);
      }
      // The kick crank pushes serially and each push may wait out `DEPOT_CALL_TIMEOUT`: its own job keeps that off
      // the epoch tick.
      if (enabled && kick_crank_enabled) schedule_poll("batch_operator_kick", [this]() { kick_tick(); }, epoch_poll);

      if (enabled) schedule_opp_jobs();
   }

   /// {@link run_deferred_startup} plus the uniform fail-fast policy: the
   /// sync-gate callback is a posted channel delivery, so an escaping
   /// exception would unwind the application executor mid-task with no
   /// diagnosable trace of WHAT failed. Contain it long enough to log, then
   /// shut the node down — an operator daemon whose relay never started must
   /// be supervisor-visible (it has liveness/slashing consequences), not
   /// hidden behind a running process. Expected transient failures
   /// (outpost discovery against a not-yet-deployed registry) are already
   /// absorbed inside {@link run_deferred_startup} and retried by the refresh
   /// ticks; what reaches here is structural (cron_service creation or job
   /// scheduling failed). FC_LOG_AND_DROP deliberately rethrows
   /// boost::interprocess::bad_alloc — chainbase shared-memory exhaustion
   /// stays immediately fatal.
   void run_deferred_startup_or_quit() {
      try {
         run_deferred_startup();
         return;
      } FC_LOG_AND_DROP("batch_operator_plugin: deferred startup failed unexpectedly:");
      elog("batch_operator_plugin: deferred startup failed terminally — shutting down node (fail-fast)");
      app().quit();
   }
};

// ---------------------------------------------------------------------------
//  Plugin lifecycle
// ---------------------------------------------------------------------------
batch_operator_plugin::batch_operator_plugin()
   : _impl(std::make_unique<impl>()) {}

batch_operator_plugin::~batch_operator_plugin() = default;

signal<void(const opp::debugging::DebugEnvelopeEvent&)>& batch_operator_plugin::debugging_opp_envelope() {
   return _impl->debug_envelope_signal;
}

void batch_operator_plugin::set_program_options(options_description& cli,
                                                 options_description& cfg) {
   auto opts = cfg.add_options();
   // Help texts must stay ASCII with no " --" sequence: PerformanceHarness splits nodeop --help output on that token.
   // Presence of this option IS the enable switch (mirrors producer_plugin's
   // producer-name): the relay runs when an account is configured. Keying off
   // the account rather than the plugin being listed matters because
   // external_debugging_plugin declares this plugin as a dependency, which
   // would otherwise silently promote a debug node to a batch operator.
   opts("batch-operator-account", bpo::value<std::string>(),
        "WIRE account name for this batch operator. Configuring an account enables the relay.");
   // The relay polls each chain it serves every 1/24 of that chain's epoch (15 s at the default 360 s epoch), no
   // more often than once a second; this option caps that interval (`batch_operator_detail::derive_cadence`).
   opts("batch-epoch-poll-ms", bpo::value<uint32_t>()->default_value(whole_milliseconds(EPOCH_POLL)),
        "Longest interval between the relay's polls of a chain, which it polls every 1/24 of the chain's epoch but "
        "no more often than once a second, and the interval of the depot cranks and the underwriter's poll (ms)");
   opts("batch-outpost-follow-ms", bpo::value<uint32_t>()->default_value(whole_milliseconds(OUTPOST_FOLLOW_POLL)),
        "How often each outpost relay follows what its outpost emits, elected or not (ms). Following reads from a "
        "block cursor, so this bounds only how stale the relay's view may be; no block is skipped at any spacing. "
        "Must be at least 1");
   opts("batch-yield-tick-interval-ms",
        bpo::value<uint32_t>()->default_value(whole_milliseconds(YIELD_TICK_INTERVAL)),
        "Minimum spacing between this operator's sysio.swap::tickyield pushes per yield pool (ms)");
   // Same presence-is-the-switch rule as batch-operator-account, independently of it: a node may run the
   // underwriter, the relay, or both.
   opts("batch-underwriter-account", bpo::value<std::string>(),
        "WIRE account the underwriter bonds sysio.synd envelope requests from, as account or "
        "account@permission (default active). Configuring it enables the underwriter, with or without the relay. "
        "It signs with the one configured WIRE signature provider whose key alone satisfies that permission.");
   opts("batch-underwriter-max-exposure", bpo::value<std::vector<std::string>>()->composing(),
        "Most the underwriter may have bonded at once in one shadow token, as an asset such as "
        "100.000000000 LIQETH. Repeat for each token; cannot name the same token as unlimited exposure.");
   opts("batch-underwriter-unlimited-exposure", bpo::value<std::vector<std::string>>()->composing(),
        "Allow unlimited exposure in one shadow token, as a symbol code such as LIQETH. Repeat for each token; "
        "balance and verification checks still apply. Cannot name the same token as max exposure. "
        "Tokens without either exposure option are not bonded.");
   opts("batch-kick-crank", bpo::value<bool>()->default_value(KICK_CRANK_ENABLED),
        "Push sysio.kicker::kick for every kicker pool that could pay");
   opts("batch-kick-interval-ms", bpo::value<uint32_t>()->default_value(whole_milliseconds(KICK_INTERVAL)),
        "First spacing between this operator's sysio.kicker::kick retries of a pool that did not pay (ms); "
        "doubles per unpaid attempt, up to an hour. Must be 1 to 3600000");
}

void batch_operator_plugin::plugin_initialize(const variables_map& options) {
   if (options.count("batch-operator-account"))
      _impl->operator_account = chain::name(options["batch-operator-account"].as<std::string>());
   _impl->epoch_poll          = fc::milliseconds(options["batch-epoch-poll-ms"].as<uint32_t>());
   const auto outpost_follow_ms = options["batch-outpost-follow-ms"].as<uint32_t>();
   FC_ASSERT(outpost_follow_ms > 0, "batch-outpost-follow-ms must be at least 1, got {}", outpost_follow_ms);
   _impl->outpost_follow_poll = fc::milliseconds(outpost_follow_ms);
   _impl->yield_tick_interval = fc::milliseconds(options["batch-yield-tick-interval-ms"].as<uint32_t>());
   _impl->enabled             = _impl->operator_account.good();
   if (options.count("batch-underwriter-account")) {
      const std::string& spec = options["batch-underwriter-account"].as<std::string>();
      try {
         _impl->underwriter_auth = batch_operator_detail::parse_permission_level(spec);
      } FC_RETHROW_EXCEPTIONS(error, "invalid batch-underwriter-account '{}'", spec)
   }
   _impl->underwriter_enabled = _impl->underwriter_auth.actor.good();
   if (options.count("batch-underwriter-max-exposure") || options.count("batch-underwriter-unlimited-exposure")) {
      try {
         _impl->underwriter_exposure_policies = batch_operator_detail::parse_exposure_policies(
            options.count("batch-underwriter-max-exposure")
               ? options["batch-underwriter-max-exposure"].as<std::vector<std::string>>()
               : std::vector<std::string>{},
            options.count("batch-underwriter-unlimited-exposure")
               ? options["batch-underwriter-unlimited-exposure"].as<std::vector<std::string>>()
               : std::vector<std::string>{});
      } FC_RETHROW_EXCEPTIONS(error, "invalid batch-underwriter exposure options")
   }
   if (_impl->underwriter_enabled && _impl->underwriter_exposure_policies.empty()) {
      wlog("batch_operator_plugin: batch-underwriter-account without batch-underwriter-max-exposure or "
           "batch-underwriter-unlimited-exposure bonds nothing");
   }
   if (!_impl->underwriter_enabled && !_impl->underwriter_exposure_policies.empty()) {
      wlog("batch_operator_plugin: exposure options have no effect without batch-underwriter-account");
   }
   _impl->kick_crank_enabled = options["batch-kick-crank"].as<bool>();
   const uint32_t kick_interval_ms = options["batch-kick-interval-ms"].as<uint32_t>();
   FC_ASSERT(batch_operator_detail::kick_interval_valid(kick_interval_ms),
             "batch-kick-interval-ms must be between 1 and {} (the retry ceiling), got {}",
             whole_milliseconds(KICK_RETRY_CEILING), kick_interval_ms);
   _impl->kick_interval = fc::milliseconds(kick_interval_ms);
   _impl->chain_plug = &app().get_plugin<chain_plugin>();
   _impl->cron_plug  = &app().get_plugin<cron_plugin>();
   _impl->eth_plug   = &app().get_plugin<outpost_ethereum_client_plugin>();
   _impl->sol_plug   = &app().get_plugin<outpost_solana_client_plugin>();

   // Operator daemons are designed for read-mode = irreversible: the sync gate
   // (controller::is_synced) measures LIB recency and every local table read the
   // relay performs serves the irreversible view. Any other read mode would relay
   // envelopes derived from state that can still fork out. Together with
   // producer_plugin's inverse assert (no producer-name under irreversible
   // read-mode), this also makes co-hosting a producer with an operator daemon
   // impossible by configuration.
   FC_ASSERT(!(_impl->enabled || _impl->underwriter_enabled) ||
                _impl->chain_plug->chain().get_read_mode() == chain::db_read_mode::IRREVERSIBLE,
             "batch_operator_plugin requires read-mode = irreversible");

   // A failed push is billed subjectively to its authorizer, and both roles push on a schedule that loses some
   // pushes (a race another operator won, a dispute already resolved, an action the irreversible view does not show
   // done yet). Billed, an account would soon have every transaction refused by its own node, so the node exempts
   // the accounts it signs as.
   chain::subjective_billing& billing = _impl->chain_plug->chain().get_mutable_subjective_billing();
   for (const chain::name account : {_impl->operator_account, _impl->underwriter_auth.actor}) {
      if (!account.good()) continue;
      billing.disable_account(account);
      ilog("batch_operator_plugin: {} is exempt from subjective CPU billing on this node", account.to_string());
   }
}

void batch_operator_plugin::plugin_startup() {
   if (!_impl->enabled && !_impl->underwriter_enabled) {
      ilog("batch_operator_plugin: neither batch-operator-account nor batch-underwriter-account configured, "
           "skipping startup");
      return;
   }

   if (_impl->enabled)
      ilog("batch_operator_plugin: starting the relay for account {}", _impl->operator_account.to_string());
   if (_impl->underwriter_enabled)
      ilog("batch_operator_plugin: starting the underwriter for {}@{}", _impl->underwriter_auth.actor.to_string(),
           _impl->underwriter_auth.permission.to_string());

   // The startup body's signer resolution and outpost discovery read chain
   // state LOCALLY. On a cold-booting operator node those reads see mid-sync
   // (possibly genesis) state and fail spuriously, so the whole body (signers,
   // discovery, cron_service, the polls, relay jobs) is DEFERRED until the
   // node is synced, per
   // `controller::is_synced()`: the LAST IRREVERSIBLE block's time within
   // `controller::default_sync_recency_ms` of now (the state the reads
   // actually serve under read-mode = irreversible). The wake-up is the
   // existing `irreversible_block` channel: a LIB advance is the only event
   // that can turn the predicate true, and channel deliveries are posted to
   // the application executor — main thread, AFTER the triggering block fully
   // commits — so the callback may run the startup body directly. There is
   // deliberately no already-synced fast path: operator daemons boot with
   // genesis-stale LIB in every deployment topology (producer co-hosting is
   // impossible by configuration — see the read-mode requirement in
   // plugin_initialize), and a node that somehow is synced at startup is
   // released by the next LIB advance. That advance is also the relay's WORK
   // SUPPLY — everything here acts on newly-finalized state — so a finality
   // stall that spans startup (the classic lost-wakeup case) is one with
   // nothing to relay: the first finalized block re-arms the gate and
   // creates the first actionable state at the same instant.
   auto& chain = _impl->chain_plug->chain();
   ilog("batch_operator_plugin: waiting for chain sync before outpost discovery "
        "(head {} is {}s behind now; irreversible state is {}s behind)",
        chain.head().block_num(),
        (fc::time_point::now() - chain.head().block_time()).to_seconds(),
        chain.fork_db_has_root()
           ? std::to_string((fc::time_point::now() - chain.fork_db_root().block_time()).to_seconds())
           : "n/a");
   _impl->sync_gate_subscription =
      app().get_channel<chain::plugin_interface::channels::irreversible_block>().subscribe(
         [impl = _impl.get()](const chain::plugin_interface::channels::block_params&) {
            if (impl->shutting_down || !impl->chain_plug->chain().is_synced()) {
               return;
            }
            // One-shot consumption: unsubscribe (safe from within the slot) and
            // run the startup body directly — channel deliveries are posted to
            // the application executor, so this already runs on the main thread
            // AFTER the triggering block committed (mid block-application,
            // table reads would observe an incomplete view).
            impl->sync_gate_subscription.unsubscribe();
            ilog("batch_operator_plugin: chain synced — starting deferred startup");
            impl->run_deferred_startup_or_quit();
         });
}

void batch_operator_plugin::plugin_shutdown() {
   _impl->shutting_down = true;
   if (_impl->cron_svc) {
      _impl->cron_svc->cancel_all();
      _impl->cron_svc->stop();
      _impl->cron_svc.reset();
   }
   _impl->scheduled_opp_jobs.clear();
   _impl->cron_job_ids.clear();
   ilog("batch_operator_plugin: shutdown complete");
}

} // namespace sysio
