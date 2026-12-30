#pragma once

#include <sysio/chain_plugin/chain_plugin.hpp>
#include <sysio/chain/snapshot_scheduler.hpp>
#include <sysio/producer_plugin/subjective_bills.hpp>
#include <sysio/signature_provider_manager_plugin/signature_provider_manager_plugin.hpp>

#include <sysio/chain/application.hpp>

namespace sysio {

using boost::signals2::signal;

class producer_plugin : public appbase::plugin<producer_plugin> {
public:
   APPBASE_PLUGIN_REQUIRES((chain_plugin)(signature_provider_manager_plugin))

   struct runtime_options {
      std::optional<int32_t>   max_transaction_time;
      std::optional<int32_t>   max_irreversible_block_age;
      // minimum time to reserve at the end of a production round for blocks to propagate to the next block producer.
      std::optional<int32_t>   produce_block_offset_ms;
      std::optional<int32_t>   subjective_cpu_leeway_us;
      std::optional<uint32_t>  greylist_limit;
   };

   struct whitelist_blacklist {
      std::optional< flat_set<account_name> > actor_whitelist;
      std::optional< flat_set<account_name> > actor_blacklist;
      std::optional< flat_set<account_name> > contract_whitelist;
      std::optional< flat_set<account_name> > contract_blacklist;
      std::optional< flat_set< std::pair<account_name, action_name> > > action_blacklist;
      std::optional< flat_set<public_key_type> > key_blacklist;
   };

   struct greylist_params {
      std::vector<account_name> accounts;
   };

   struct integrity_hash_information {
      chain::block_id_type  head_block_id;
      fc::crypto::blake3    integrity_hash;
   };

   struct scheduled_protocol_feature_activations {
      std::vector<chain::digest_type> protocol_features_to_activate;
   };

   struct get_supported_protocol_features_params {
      bool exclude_disabled = false;
      bool exclude_unactivatable = false;
   };

   /// Where the time went while this node built one block, reported when the block is produced or aborted.
   struct block_time_metrics {
      account_name     block_producer;
      uint32_t         block_num = 0;
      fc::microseconds block_total_time{};    ///< from block start to produce or abort
      fc::microseconds block_idle_time{};     ///< waiting for work
      std::size_t      num_success_trx = 0;   ///< transactions that executed, transient ones excluded
      fc::microseconds success_trx_time{};
      std::size_t      num_fail_trx = 0;      ///< transactions that failed, transient ones excluded
      fc::microseconds fail_trx_time{};
      std::size_t      num_transient_trx = 0; ///< read-only and dry-run transactions, whatever their result
      fc::microseconds transient_trx_time{};
      fc::microseconds block_other_time{};    ///< everything else
   };

   template<typename T>
   using next_function = sysio::chain::next_function<T>;

   producer_plugin();
   virtual ~producer_plugin();

   virtual void set_program_options(
      boost::program_options::options_description &command_line_options,
      boost::program_options::options_description &config_file_options
      ) override;

   bool                   is_producer_key(const chain::public_key_type& key) const;
   /// Sign a p2p digest with a configured key, as `fc::crypto::signing_purpose::message`.
   chain::signature_type  sign_compact(const chain::public_key_type& key, const fc::sha256& digest) const;

   virtual void plugin_initialize(const boost::program_options::variables_map& options);
   virtual void plugin_startup();
   virtual void plugin_shutdown();
   void handle_sighup() override;

   controller::apply_blocks_result_t on_incoming_block();

   struct pause_at_block_params {
      chain::block_num_type block_num{0}; // block height to pause block evaluation/production
   };

   void pause();
   void pause_at_block(const pause_at_block_params& params);
   void resume();
   bool paused() const;
   /// Vote timeout that pauses production, set by production-pause-vote-timeout-ms. Empty when that pause is
   /// disabled: the option is 0 or no producer is configured. Fixed after initialization.
   std::optional<fc::microseconds> get_production_pause_vote_timeout() const;
   void update_runtime_options(const runtime_options& options);
   runtime_options get_runtime_options() const;

   /// Time budget enforced on one read-only transaction: the smaller of max-transaction-time and the
   /// effective read-only read window less its minimum, fixed during initialization. Zero when no
   /// read-only threads are configured.
   fc::microseconds get_read_only_max_transaction_time() const;
   /// End of the current read-only window. Meaningful on a read-only thread inside that window, where
   /// it is the deadline push_read_only_transaction applies to a read-only transaction; exposed so other
   /// read-exclusive work stops at the window's end as well.
   fc::time_point get_read_only_window_deadline() const;

   /// Byte limit on the incoming transaction queue, set by incoming-transaction-queue-size-mb.
   uint64_t get_max_incoming_transaction_queue_size() const;

   void add_greylist_accounts(const greylist_params& params);
   void remove_greylist_accounts(const greylist_params& params);
   greylist_params get_greylist() const;

   whitelist_blacklist get_whitelist_blacklist() const;
   void set_whitelist_blacklist(const whitelist_blacklist& params);

   integrity_hash_information get_integrity_hash() const;

   void create_snapshot(next_function<chain::snapshot_scheduler::snapshot_information> next);
   chain::snapshot_scheduler::snapshot_schedule_result schedule_snapshot(const chain::snapshot_scheduler::snapshot_request_params& srp);
   chain::snapshot_scheduler::snapshot_schedule_result unschedule_snapshot(const chain::snapshot_scheduler::snapshot_request_id_information& schedule);
   chain::snapshot_scheduler::get_snapshot_requests_result get_snapshot_requests() const;

   /// Register a callback invoked on each snapshot finalization (for snapshot_api_plugin catalog updates)
   void add_snapshot_finalized_callback(chain::snapshot_scheduler::snapshot_finalized_callback_t cb);

   /// Get the configured snapshots directory
   std::filesystem::path get_snapshots_dir() const;

   scheduled_protocol_feature_activations get_scheduled_protocol_feature_activations() const;
   void schedule_protocol_feature_activations(const scheduled_protocol_feature_activations& schedule);

   fc::variants get_supported_protocol_features( const get_supported_protocol_features_params& params ) const;

   struct get_unapplied_transactions_params {
      string      lower_bound;  /// transaction id
      std::optional<uint32_t>    limit = 100;
      std::optional<uint32_t>    time_limit_ms; // defaults to http-max-response-time-ms
   };

   struct unapplied_trx {
      transaction_id_type       trx_id;
      fc::time_point_sec        expiration;
      string                    trx_type; // sysio::chain::trx_enum_type values or "read_only"
      account_name              first_auth;
      account_name              first_receiver;
      action_name               first_action;
      uint16_t                  total_actions = 0;
      chain::accounts_billing_t accounts_billing;
      size_t                    size = 0;
   };

   struct get_unapplied_transactions_result {
      size_t                     unapplied_size = 0;
      size_t                     queued_size = 0;
      std::vector<unapplied_trx> unapplied_trxs;
      std::vector<unapplied_trx> queued_trxs; ///< returned in priority order
      string                     more; ///< fill lower_bound with trx id to fetch next set of unapplied trxs
   };

   get_unapplied_transactions_result get_unapplied_transactions( const get_unapplied_transactions_params& params, const fc::time_point& deadline ) const;

   /**
    * The accounts this node bills most subjective CPU, as their bills stand now: see subjective_bills::rank.
    * Call from the main thread or from the read-only window, where subjective billing does not change.
    *
    * The ranking always finishes, since ranking reads every billed account whatever the limit: one cut off at
    * `deadline` would return the wrong bills, and a retry with a smaller limit would take as long. A ranking that
    * runs past `deadline` logs a warning with how long it took and how many accounts it read.
    * @throws chain::invalid_http_request if `params.limit` is above subjective_bills::max_limit
    */
   subjective_bills::ranking get_subjective_bills( const subjective_bills::params& params,
                                                   const fc::time_point& deadline ) const;


   void log_failed_transaction(const transaction_id_type& trx_id, const chain::packed_transaction_ptr& packed_trx_ptr, const char* reason) const;

   // initiate calls to process_incoming_block to process all queued blocks
   void process_blocks();

   // thread-safe, called when a new block is received
   void received_block(uint32_t block_num, chain::fork_db_add_t fork_db_add_result);
   // thread-safe, called when ctrl-c/SIGINT/SIGTERM/SIGPIPE is received
   void interrupt();

   const std::set<account_name>& producer_accounts() const;

   static void set_test_mode(bool m) { test_mode_ = m; }

   /// Registers the callback that receives, on the main thread, the time metrics of each block this node produces.
   void register_update_produced_block_time_metrics(std::function<void(const block_time_metrics&)>&&);
   /// Registers the callback that receives, on the main thread, the time metrics of each block this node aborts.
   void register_update_speculative_block_metrics(std::function<void(const block_time_metrics&)>&&);

   inline static bool test_mode_{false}; // to be moved into appbase (application_base)

 private:
   std::shared_ptr<class producer_plugin_impl> my;
};

} //sysio

FC_REFLECT(sysio::producer_plugin::runtime_options, (max_transaction_time)(max_irreversible_block_age)(produce_block_offset_ms)(subjective_cpu_leeway_us)(greylist_limit));
FC_REFLECT(sysio::producer_plugin::greylist_params, (accounts));
FC_REFLECT(sysio::producer_plugin::whitelist_blacklist, (actor_whitelist)(actor_blacklist)(contract_whitelist)(contract_blacklist)(action_blacklist)(key_blacklist) )
FC_REFLECT(sysio::producer_plugin::integrity_hash_information, (head_block_id)(integrity_hash))
FC_REFLECT(sysio::producer_plugin::scheduled_protocol_feature_activations, (protocol_features_to_activate))
FC_REFLECT(sysio::producer_plugin::get_supported_protocol_features_params, (exclude_disabled)(exclude_unactivatable))
FC_REFLECT(sysio::producer_plugin::get_unapplied_transactions_params, (lower_bound)(limit)(time_limit_ms))
FC_REFLECT(sysio::producer_plugin::unapplied_trx, (trx_id)(expiration)(trx_type)(first_auth)(first_receiver)(first_action)(total_actions)(accounts_billing)(size))
FC_REFLECT(sysio::producer_plugin::get_unapplied_transactions_result, (unapplied_size)(queued_size)(unapplied_trxs)(queued_trxs)(more))
FC_REFLECT(sysio::producer_plugin::pause_at_block_params, (block_num));
