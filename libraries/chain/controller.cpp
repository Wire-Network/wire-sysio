#include <sysio/chain/controller.hpp>
#include <sysio/chain/transaction_context.hpp>

#include <sysio/chain/block_log.hpp>
#include <sysio/chain/fork_database.hpp>
#include <sysio/chain/exceptions.hpp>

#include <sysio/chain/account_object.hpp>
#include <sysio/chain/code_object.hpp>
#include <sysio/chain/block_summary_object.hpp>
#include <sysio/chain/sysio_contract.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/chain/protocol_state_object.hpp>
#include <sysio/chain/kv_table_objects.hpp>
#include <sysio/chain/transaction_dedup.hpp>
#include <sysio/chain/transaction_dedup_undo_index.hpp>
#include <sysio/chain/genesis_intrinsics.hpp>
#include <sysio/chain/whitelisted_intrinsics.hpp>
#include <sysio/chain/database_header_object.hpp>

#include <sysio/chain/protocol_feature_manager.hpp>
#include <sysio/chain/authorization_manager.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <sysio/chain/block_root_processor.hpp>
#include <sysio/chain/subjective_billing.hpp>
#include <sysio/chain/chain_snapshot.hpp>
#include <sysio/chain/snapshot_detail.hpp>
#include <sysio/chain/platform_timer.hpp>
#include <sysio/chain/deep_mind.hpp>
#include <sysio/chain/contract_action_match.hpp>
#include <sysio/chain/root_txn_identification.hpp>
#include <sysio/chain/finalizer.hpp>
#include <sysio/chain/finalizer_policy.hpp>
#include <sysio/chain/qc.hpp>
#include <sysio/chain/qc_batch_verifier.hpp>
#include <sysio/chain/vote_message.hpp>
#include <sysio/chain/vote_processor.hpp>
#include <sysio/chain/peer_keys_db.hpp>

#include <chainbase/chainbase.hpp>
#include <sysio/vm/allocator.hpp>
#include <fc/io/json.hpp>
#include <fc/log/logger_config.hpp>
#include <fc/scoped_exit.hpp>
#include <fc/thread_utils.hpp>
#include <fc/variant_object.hpp>

#include <fmt/format.h>

#include <deque>
#include <exception>
#include <future>
#include <new>
#include <shared_mutex>
#include <utility>

namespace sysio::chain {

namespace {
constexpr auto missing_database_header_message =
   "State database has no version header: the launch that created it did not complete startup. "
   "Rerun once with --delete-all-blocks.";
}

static_assert(qc_batch_config::default_min_block_age == block_state::recent_block_max_age,
              "blocks are staged exactly when they are too old to vote on");

using resource_limits::resource_limits_manager;

using controller_index_set = index_set<
   account_index,
   account_metadata_index,
   global_property_multi_index,
   protocol_state_multi_index,
   dynamic_global_property_multi_index,
   block_summary_multi_index,
   code_index,
   database_header_multi_index
>;

// Legacy contract_database_index_set removed — all contract data uses kv_database_index_set.

using kv_database_index_set = index_set<
   kv_index,
   kv_index_index
>;

namespace detail {
   /// The snapshot form of a KV row. A row with an empty key would write a snapshot that cannot be read back.
   snapshot_kv_object to_snapshot_row(const kv_row& row) {
      SYS_ASSERT(!row.key.empty(), snapshot_exception, "kv_object has empty key during snapshot write");
      return {row.code,
              row.payer,
              {row.key.begin(), row.key.end()},
              {row.value.begin(), row.value.end()},
              row.table_id};
   }

   snapshot_kv_index_object to_snapshot_row(const kv_index_entry& entry) {
      SYS_ASSERT(!entry.sec_key.empty(), snapshot_exception,
                 "kv_index_object has empty secondary key during snapshot write");
      SYS_ASSERT(!entry.pri_key.empty(), snapshot_exception,
                 "kv_index_object has empty primary key during snapshot write");
      return {entry.code, entry.payer, {entry.sec_key.begin(), entry.sec_key.end()},
              {entry.pri_key.begin(), entry.pri_key.end()}, entry.table_id};
   }

   void store_snapshot_row(kv_store& store, const snapshot_kv_object& row) {
      SYS_ASSERT(!row.key.empty(), snapshot_validation_exception, "kv_object has empty key");
      SYS_ASSERT(row.key.size() <= config::max_kv_key_size_limit, snapshot_validation_exception,
                 "kv_object key size ({}) exceeds absolute limit ({})", row.key.size(), config::max_kv_key_size_limit);
      SYS_ASSERT(row.value.size() <= config::max_kv_value_size_limit, snapshot_validation_exception,
                 "kv_object value size ({}) exceeds absolute limit ({})", row.value.size(),
                 config::max_kv_value_size_limit);
      const bool stored = store
                             .insert_row(row.code, row.table_id, row.payer, {row.key.data(), row.key.size()},
                                         {row.value.data(), row.value.size()})
                             .has_value();
      SYS_ASSERT(stored, snapshot_validation_exception, "kv_object key appears twice in table {}", row.table_id);
   }

   void store_snapshot_row(kv_store& store, const snapshot_kv_index_object& row) {
      SYS_ASSERT(!row.sec_key.empty(), snapshot_validation_exception, "kv_index_object has empty secondary key");
      SYS_ASSERT(!row.pri_key.empty(), snapshot_validation_exception, "kv_index_object has empty primary key");
      SYS_ASSERT(row.sec_key.size() <= config::max_kv_key_size_limit, snapshot_validation_exception,
                 "kv_index_object secondary key size ({}) exceeds absolute limit ({})", row.sec_key.size(),
                 config::max_kv_key_size_limit);
      SYS_ASSERT(row.pri_key.size() <= config::max_kv_key_size_limit, snapshot_validation_exception,
                 "kv_index_object primary key size ({}) exceeds absolute limit ({})", row.pri_key.size(),
                 config::max_kv_key_size_limit);
      const bool stored = store.insert_index_entry(row.code, row.table_id, row.payer,
                                                   {row.sec_key.data(), row.sec_key.size()},
                                                   {row.pri_key.data(), row.pri_key.size()});
      SYS_ASSERT(stored, snapshot_validation_exception, "kv_index_object position appears twice in table {}",
                 row.table_id);
   }
} // namespace detail

class maybe_session {
   public:
      maybe_session() = default;

      maybe_session( maybe_session&& other) noexcept
         :_session(std::move(other._session))
      {
      }

      explicit maybe_session(database& db) {
         _session.emplace(db.start_undo_session(true));
      }

      maybe_session(const maybe_session&) = delete;

      void squash() {
         if (_session)
            _session->squash();
      }

      void undo() {
         if (_session)
            _session->undo();
      }

      void push() {
         if (_session)
            _session->push();
      }

      maybe_session& operator=( maybe_session&& mv )  noexcept {
         if (mv._session) {
            _session.emplace(std::move(*mv._session));
            mv._session.reset();
         } else {
            _session.reset();
         }

         return *this;
      };

   private:
      std::optional<database::session>     _session;
};

struct completed_block {
   block_state_ptr bsp;

   deque<transaction_metadata_ptr> extract_trx_metas() {
      return bsp->extract_trxs_metas();
   }

   const flat_set<digest_type>& get_activated_protocol_features() const {
      return bsp->get_activated_protocol_features()->protocol_features;
   }

   const block_id_type& id() const { return bsp->id(); }
   uint32_t block_num() const { return bsp->block_num(); }
   block_timestamp_type timestamp() const { return bsp->timestamp(); }
   account_name producer() const { return bsp->producer(); }

   const producer_authority_schedule& active_producers() const {
      return bsp->active_schedule_auth();
   }

   const producer_authority_schedule* pending_producers() const {
      return bsp->pending_producers();
   }

   bool is_protocol_feature_activated(const digest_type& digest) const {
      const auto& activated_features = get_activated_protocol_features();
      return (activated_features.find(digest) != activated_features.end());
   }

   const block_signing_authority& pending_block_signing_authority() const {
      // this should never be called on completed_block because `controller::is_building_block()` returns false
      assert(0); 
      static block_signing_authority bsa; return bsa; // just so it builds
   }
};

struct assembled_block {
   struct assembled_block_if {
      producer_authority                active_producer_authority; 
      block_header_state                bhs;
      deque<transaction_metadata_ptr>   trx_metas;                 // Comes from building_block::pending_trx_metas
                                                                   // Carried over to put into block_state (optimization for fork reorgs)
      deque<transaction_receipt>        trx_receipts;              // Comes from building_block::pending_trx_receipts
      std::optional<valid_t>            valid;                     // Comes from assemble_block
      std::optional<qc_t>               qc;                        // QC to add as block extension to new block
      digest_type                       action_mroot;

      block_header_state& get_bhs() { return bhs; }
   };

   assembled_block_if ab;

   deque<transaction_metadata_ptr> extract_trx_metas() {
      return std::move(ab.trx_metas);
   }

   bool is_protocol_feature_activated(const digest_type& digest) const {
      // Calling is_protocol_feature_activated during the assembled_block stage is not efficient.
      // We should avoid doing it.
      // In fact for now it isn't even implemented.
      SYS_THROW( misc_exception,
                 "checking if protocol feature is activated in the assembled_block stage is not yet supported" );
      // TODO: implement this
   }

   const block_id_type& id() const {
      return ab.bhs.id();
   }
   
   block_timestamp_type timestamp() const {
      return ab.bhs.header.timestamp;
   }

   uint32_t block_num() const {
      return ab.bhs.block_num();
   }

   account_name producer() const {
      return ab.active_producer_authority.producer_name;
   }

   const block_header& header() const {
      return ab.bhs.header;
   }

   const producer_authority_schedule& active_producers() const {
      return ab.bhs.active_schedule_auth();
   }

   const producer_authority_schedule* pending_producers() const {
      return ab.bhs.pending_producers();
   }

   const block_signing_authority& pending_block_signing_authority() const {
      return ab.active_producer_authority.authority;
   }

   completed_block complete_block(const protocol_feature_set& pfs, validator_t validator,
                                  const signer_callback_type& signer, const block_signing_authority& valid_block_signing_authority) {
      auto bsp = std::make_shared<block_state>(ab.bhs, std::move(ab.trx_metas),
                                               std::move(ab.trx_receipts), ab.valid, ab.qc, signer,
                                               valid_block_signing_authority, ab.action_mroot);
      return completed_block{std::move(bsp)};
   }
};

struct building_block {
   // --------------------------------------------------------------------------------
   struct building_block_common {
      using checksum_or_digests = std::variant<checksum256_type, digests_t>;

      const vector<digest_type>           new_protocol_feature_activations;
      size_t                              num_new_protocol_features_that_have_activated = 0;
      deque<transaction_metadata_ptr>     pending_trx_metas;
      deque<transaction_receipt>          pending_trx_receipts;
      checksum_or_digests                 trx_mroot_or_receipt_digests {digests_t{}};
      action_digests_t                    action_receipt_digests;
      deque<s_header>                     s_headers; // Added new functionality to pass many state headers to be included in block header extension
      trx_block_context                   trx_blk_context;

      explicit building_block_common(const vector<digest_type>& new_protocol_feature_activations) :
         new_protocol_feature_activations(new_protocol_feature_activations)
      {
      }
      
      bool is_protocol_feature_activated(const digest_type& digest, const flat_set<digest_type>& activated_features) const {
         if (activated_features.find(digest) != activated_features.end())
            return true;
         if (num_new_protocol_features_that_have_activated == 0)
            return false;
         auto end = new_protocol_feature_activations.begin() + num_new_protocol_features_that_have_activated;
         return (std::find(new_protocol_feature_activations.begin(), end, digest) != end);
      }

      auto make_block_restore_point() {
         auto orig_trx_receipts_size           = pending_trx_receipts.size();
         auto orig_trx_metas_size              = pending_trx_metas.size();
         auto orig_trx_receipt_digests_size    = std::holds_alternative<digests_t>(trx_mroot_or_receipt_digests) ?
                                                 std::get<digests_t>(trx_mroot_or_receipt_digests).size() : 0;
         auto orig_action_receipt_digests_size = action_receipt_digests.size();
         return [this,
                 orig_trx_receipts_size,
                 orig_trx_metas_size,
                 orig_trx_receipt_digests_size,
                 orig_action_receipt_digests_size]()
         {
            pending_trx_receipts.resize(orig_trx_receipts_size);
            pending_trx_metas.resize(orig_trx_metas_size);
            if (std::holds_alternative<digests_t>(trx_mroot_or_receipt_digests))
               std::get<digests_t>(trx_mroot_or_receipt_digests).resize(orig_trx_receipt_digests_size);
            action_receipt_digests.resize(orig_action_receipt_digests_size);
         };
      }
   };
   
   // --------------------------------------------------------------------------------
   struct building_block_if : public building_block_common {
      const block_state&                         parent;
      const block_timestamp_type                 timestamp;                        // Comes from building_block_input::timestamp
      const producer_authority                   active_producer_authority;        // Comes from parent.get_scheduled_producer(timestamp)
      const protocol_feature_activation_set_ptr  prev_activated_protocol_features; // Cached: parent.activated_protocol_features()
      const proposer_policy_ptr                  active_proposer_policy;           // Cached: parent.get_next_active_proposer_policy(timestamp)
      const uint32_t                             block_num;                        // Cached: parent.block_num() + 1

      building_block_if(const block_state& parent, const building_block_input& input)
         : building_block_common(input.new_protocol_feature_activations)
         , parent (parent)
         , timestamp(input.timestamp)
         , active_producer_authority{input.producer,
                              [&]() -> block_signing_authority {
                                 const auto& pas = parent.get_active_proposer_policy_for_block_at(input.timestamp)->proposer_schedule;
                                 for (const auto& pa : pas.producers)
                                    if (pa.producer_name == input.producer)
                                       return pa.authority;
                                 assert(0); // we should find the authority
                                 return {};
                              }()}
         , prev_activated_protocol_features(parent.activated_protocol_features)
         , active_proposer_policy(parent.get_active_proposer_policy_for_block_at(input.timestamp))
         , block_num(parent.block_num() + 1) {}

      bool is_protocol_feature_activated(const digest_type& digest) const {
         return building_block_common::is_protocol_feature_activated(digest, prev_activated_protocol_features->protocol_features);
      }

      uint32_t get_block_num() const { return block_num; }

      // returns the next proposer schedule version if producers should be proposed in block
      // if producers is not different then returns empty optional
      std::optional<uint32_t> get_next_proposer_schedule_version(const std::vector<producer_authority>& producers) const {
         assert(active_proposer_policy);

         // returns the last proposed policy to use for comparison
         auto get_next_sched = [&]() -> const producer_authority_schedule& {
            // latest_proposed_proposer_policy is the last if it is present
            if (parent.latest_proposed_proposer_policy) {
               return parent.latest_proposed_proposer_policy->proposer_schedule;
            }
            // then the last is latest_pending_proposer_policy
            if (parent.latest_pending_proposer_policy) {
               return parent.latest_pending_proposer_policy->proposer_schedule;
            }
            // none currently in-flight, use active
            return active_proposer_policy->proposer_schedule;
         };

         const producer_authority_schedule& lhs = get_next_sched();
         auto v = lhs.version;
         if (lhs.producers != producers) {
            ++v;
            return std::optional<uint32_t>{v};
         }
         return std::nullopt;
      }

   };

   building_block_if bb;

   // if constructor
   building_block(const block_state& prev, const building_block_input& input) :
      bb(prev, input)
   {}

   deque<transaction_metadata_ptr> extract_trx_metas() {
      return std::move(bb.pending_trx_metas);
   }

   bool is_protocol_feature_activated(const digest_type& digest) const {
      return bb.is_protocol_feature_activated(digest);
   }

   std::function<void()> make_block_restore_point() {
      return bb.make_block_restore_point();
   }

   uint32_t block_num() const {
      return bb.get_block_num();
   }

   block_timestamp_type timestamp() const {
      return bb.timestamp;
   }

   account_name producer() const {
      return bb.active_producer_authority.producer_name;
   }

   const vector<digest_type>& new_protocol_feature_activations() {
      return bb.new_protocol_feature_activations;
   }

   const block_signing_authority& pending_block_signing_authority() const {
      return bb.active_producer_authority.authority;
   }

   std::optional<uint32_t> get_next_proposer_schedule_version(const std::vector<producer_authority>& producers) const {
      return bb.get_next_proposer_schedule_version(producers);
   }

   size_t& num_new_protocol_features_activated() {
      return bb.num_new_protocol_features_that_have_activated;
   }

   deque<transaction_metadata_ptr>& pending_trx_metas() {
      return bb.pending_trx_metas;
   }

   deque<transaction_receipt>& pending_trx_receipts() {
      return bb.pending_trx_receipts;
   }

   building_block_common::checksum_or_digests& trx_mroot_or_receipt_digests() {
      return bb.trx_mroot_or_receipt_digests;
   }

   action_digests_t& action_receipt_digests() {
       return bb.action_receipt_digests;
   }

   deque<s_header>& s_headers() {
      return bb.s_headers;
   }

   const producer_authority_schedule& active_producers() const {
      return bb.active_proposer_policy->proposer_schedule;
   }

   const producer_authority_schedule* pending_producers() const {
      return bb.parent.pending_producers();
   }

   /// QC data for a block built on `parent`: the best QC of the nearest ancestor that has one, when it advances
   /// the parent's claim and passes the structural checks receiving nodes apply; otherwise the parent's claim with
   /// no QC.
   qc_data_t get_qc_data(fork_database_t& fork_db, const block_state& parent) {
      // find most recent ancestor block that has a QC by traversing fork db
      // branch from parent

      auto branch = fork_db.fetch_branch(parent.id());

      for( auto it = branch.begin(); it != branch.end(); ++it ) {
         if( auto qc = (*it)->get_best_qc(); qc ) {
            SYS_ASSERT( qc->block_num <= block_header::num_from_id(parent.id()), block_validate_exception,
                        "most recent ancestor QC block number ({}) cannot be greater than parent's block number ({})",
                        qc->block_num, block_header::num_from_id(parent.id()) );
            auto qc_claim = qc->to_qc_claim();
            if( parent.is_needed(qc_claim) ) {
               // receiving nodes run the same check against the same parent
               try {
                  parent.verify_qc_basic(*qc);
               } catch( const fc::exception& e ) {
                  elog( "Omitting QC for block #{} from block #{}, QC fails basic verification: {}",
                        qc->block_num, parent.block_num() + 1, e.to_detail_string() );
                  return qc_data_t{ {},  parent.core.latest_qc_claim() };
               }
               return qc_data_t{ *qc, qc_claim };
            } else {
               // no new qc info, repeat existing
               return qc_data_t{ {},  parent.core.latest_qc_claim() };
            }
         }
      }

      // This only happens when parent block is the IF genesis block or starting from snapshot.
      // There is no ancestor block which has a QC. Construct a default QC claim.
      return qc_data_t{ {}, parent.core.latest_qc_claim() };
   }

   assembled_block assemble_block(boost::asio::io_context& ioc,
                                  const protocol_feature_set& pfs,
                                  fork_database_t& fork_db,
                                  std::optional<proposer_policy> new_proposer_policy,
                                  std::optional<finalizer_policy> new_finalizer_policy,
                                  bool validating,
                                  const qc_data_t& validating_qc_data,
                                  const block_state_ptr& validating_bsp) {
      auto& action_receipts = action_receipt_digests();
      // compute the action_mroot and transaction_mroot
      auto [transaction_mroot, action_mroot] = std::visit(
         overloaded{[&](digests_t& trx_receipts) {
                       // calculate_merkle takes 3.2ms for 50,000 digests (legacy version took 11.1ms)
                       auto trx_f = fc::post_async_task(ioc, [&]() { return calculate_merkle(trx_receipts); });
                       auto act_mroot = calculate_merkle(action_receipts.digests_s);
                       return std::make_pair(trx_f.get(), act_mroot);
                    },
                    [&](const checksum256_type& trx_checksum) {
                       return std::make_pair(trx_checksum, calculate_merkle(action_receipts.digests_s));
                    }},
         trx_mroot_or_receipt_digests());

      // if validating then we are simulating a block received from the network. Use the embedded qc from the block.
      // if validating Use the finality_mroot from received block's header for finality_mroot_claim at the first stage
      // such that the next block's header and block id can be built. The actual finality_mroot will be validated by
      // apply_block at the second stage
      const qc_data_t& qc_data = validating ? validating_qc_data : get_qc_data(fork_db, bb.parent);
      const digest_type&  finality_mroot_claim = validating ? validating_bsp->header.finality_mroot : bb.parent.get_finality_mroot_claim(qc_data.qc_claim);

      building_block_input bb_input {
         .parent_id = bb.parent.id(),
         .parent_timestamp = bb.parent.timestamp(),
         .timestamp = timestamp(),
         .producer  = producer(),
         .new_protocol_feature_activations = new_protocol_feature_activations()
      };

      block_header_state_input bhs_input{
         bb_input,
         transaction_mroot,
         std::move(new_proposer_policy),
         std::move(new_finalizer_policy),
         qc_data.qc_claim,
         finality_mroot_claim,
         std::move(bb.s_headers)
      };

      auto bhs = bb.parent.next(bhs_input, bb.parent.make_block_ref());

      std::optional<valid_t> valid; // used for producing

      if (validating) {
         // Create the valid structure for validating_bsp if it does not
         // have one.
         if (!validating_bsp->valid) {
            validating_bsp->valid = bb.parent.new_valid(bhs, action_mroot, validating_bsp->strong_digest);
            validating_bsp->action_mroot = action_mroot; // caching for constructing finality_data. Only needed when block is commited.
         }
      } else {
         // Create the valid structure for producing
         valid = bb.parent.new_valid(bhs, action_mroot, bhs.compute_finality_digest());
      }

      assembled_block::assembled_block_if ab{
         bb.active_producer_authority,
         std::move(bhs),
         std::move(bb.pending_trx_metas),
         std::move(bb.pending_trx_receipts),
         std::move(valid),
         qc_data.qc,
         action_mroot // caching for constructing finality_data.
      };

      return assembled_block{.ab = std::move(ab)};
   }
};


using block_stage_type = std::variant<building_block, assembled_block, completed_block>;
      
struct block_report {
   size_t             total_net_usage = 0;
   size_t             total_cpu_usage_us = 0;
   fc::microseconds   total_elapsed_time;
   fc::time_point     start_time{fc::time_point::now()};
};

struct pending_state {
   maybe_session                  _db_session;
   block_stage_type               _block_stage;
   controller::block_status       _block_status = controller::block_status::ephemeral;
   std::optional<block_id_type>   _producer_block_id;
   block_report                   _block_report;

   // Savanna
   pending_state(maybe_session&& s,
                 const block_state& prev,
                 const building_block_input& input) :
      _db_session(std::move(s)),
      _block_stage(building_block(prev, input))
   {}

   deque<transaction_metadata_ptr> extract_trx_metas() {
      return std::visit([](auto& stage) { return stage.extract_trx_metas(); }, _block_stage);
   }

   bool is_protocol_feature_activated(const digest_type& digest) const {
      return std::visit([&](const auto& stage) { return stage.is_protocol_feature_activated(digest); }, _block_stage);
   }

   block_timestamp_type timestamp() const {
      return std::visit([](const auto& stage) { return stage.timestamp(); }, _block_stage);
   }
   
   uint32_t block_num() const {
      return std::visit([](const auto& stage) { return stage.block_num(); }, _block_stage);
   }

   account_name producer() const {
      return std::visit([](const auto& stage) { return stage.producer(); }, _block_stage);
   }

   void push() {
      _db_session.push();
   }

   const block_signing_authority& pending_block_signing_authority() const {
      return std::visit(
         [](const auto& stage) -> const block_signing_authority& { return stage.pending_block_signing_authority(); },
         _block_stage);
   }

   const producer_authority_schedule& active_producers() const {
      return std::visit(
         [](const auto& stage) -> const producer_authority_schedule& { return stage.active_producers(); },
         _block_stage);
   }

   const producer_authority_schedule* pending_producers()const {
      return std::visit(
         [](const auto& stage) -> const producer_authority_schedule* { return stage.pending_producers(); },
         _block_stage);
   }

   std::optional<uint32_t> get_next_proposer_schedule_version(const std::vector<producer_authority>& producers) const {
      return std::visit(overloaded{
                           [&](const building_block& stage) -> std::optional<uint32_t> {
                              return stage.get_next_proposer_schedule_version(producers);
                           },
                           [](const assembled_block&) -> std::optional<uint32_t> { assert(false); return std::nullopt; },
                           [](const completed_block&) -> std::optional<uint32_t> { assert(false); return std::nullopt; }
                        },
                        _block_stage);
   }
};

struct controller_impl {
   using block_root_processor_ptr = std::shared_ptr<block_root_processor>;
   enum class app_window_type {
      write, // Only main thread is running; read-only threads are not running.
             // All read-write and read-only tasks are sequentially executed.
      read   // Main thread and read-only threads are running read-ony tasks in parallel.
             // Read-write tasks are not being executed.
   };

   /**
    *  Plugins / observers listening to signals emitted might trigger
    *  errors and throw exceptions. Unless those exceptions are caught it could impact consensus and/or
    *  cause a node to fork.
    *
    *  Initiate shutdown and rethrow controller_emit_signal_exception transactions as these exeception are
    *  critical errors where a node should abort the current block and shutdown.
    */
   template<typename Signal, typename Arg>
   void emit( const Signal& s, Arg&& a, const char* file, uint32_t line ) {
      try {
         s( std::forward<Arg>( a ));
      } catch (std::bad_alloc& e) {
         wlog( "{}:{} std::bad_alloc: {}", file, line, e.what() );
         throw e;
      } catch (boost::interprocess::bad_alloc& e) {
         wlog( "{}:{} boost::interprocess::bad alloc: {}", file, line, e.what() );
         throw e;
      } catch ( controller_emit_signal_exception& e ) {
         wlog( "{}:{} controller_emit_signal_exception: {}", file, line, e.to_detail_string() );
         wlog( "Shutting down due to controller_emit_signal_exception" );
         shutdown();
         throw e;
      } catch ( fc::exception& e ) {
         wlog( "{}:{} fc::exception: {}", file, line, e.to_detail_string() );
      } catch ( std::exception& e ) {
         wlog( "{}:{} std::exception: {}", file, line, e.what() );
      } catch ( ... ) {
         wlog( "{}:{} signal handler threw exception", file, line );
      }
   }

#if LLVM_VERSION_MAJOR < 9
   // LLVM versions prior to 9 do a set_new_handler() in a static global initializer. Reset LLVM's custom handler
   // back to the default behavior of throwing bad_alloc so we can possibly exit cleanly and not just abort as LLVM's
   // handler does.
   // LLVM 9+ doesn't install this handler unless calling InitLLVM(), which we don't.
   // See https://reviews.llvm.org/D64505
   struct reset_new_handler {
      reset_new_handler() { std::set_new_handler([](){ throw std::bad_alloc(); }); }
   };

   reset_new_handler               rnh; // placed here to allow for this to be set before constructing the other fields
#endif
   controller&                     self;
   std::function<void()>           shutdown;
   std::function<bool()>           check_shutdown;
   chainbase::database             db;
   std::shared_ptr<kv_store>       kv;
   block_log                       blog;
   std::optional<pending_state>    pending;
   block_handle                    chain_head;
   fork_database_t                 fork_db_;
   resource_limits_manager         resource_limits;
   subjective_billing              subjective_bill;
   authorization_manager           authorization;
   protocol_feature_manager        protocol_features;
   controller::config              conf;
   // persist chain_head after vote_processor shutdown, avoids concurrent access, after chain_head & conf since this uses them
   fc::scoped_exit<std::function<void()>> write_chain_head = [&]() { chain_head.write(conf.state_dir / config::chain_head_filename); };
   // Set true by init() once trx_dedup has been registered as an undo participant and is consistent
   // with the database. Until then trx_dedup is empty at revision 0; writing it over a good file
   // would brick the next existing_state restart (the empty range no longer matches the database).
   bool                            okay_to_persist_dedup = false;
   transaction_dedup               trx_dedup;
   // Persist the dedup undo stack only after a successful start (see okay_to_persist_dedup). A
   // startup that aborts before init() registers the dedup -- e.g. a corrupt SHiP log failing
   // state_history_plugin::plugin_initialize before chain_plugin::plugin_startup runs -- must NOT
   // overwrite the previous good file with the still-empty revision-0 dedup.
   fc::scoped_exit<std::function<void()>> write_trx_dedup = [&]() {
      if( !okay_to_persist_dedup ) return;
      const auto path = conf.state_dir / config::transaction_dedup_filename;
      try {
         trx_dedup.write_to_file(path);
      } catch (const fc::exception& e) {
         elog("Unable to persist transaction dedup to {}: {}. Restore from a snapshot before restarting.",
              path.string(), e.to_detail_string());
      } catch (const std::exception& e) {
         elog("Unable to persist transaction dedup to {}: {}. Restore from a snapshot before restarting.",
              path.string(), e.what());
      } catch (...) {
         elog("Unable to persist transaction dedup to {}: unknown error. Restore from a snapshot before restarting.",
              path.string());
      }
   };
   const chain_id_type             chain_id; // read by thread_pool threads, value will not be changed
   std::atomic<bool>               replaying = false;
   bool                            is_producer_node = false; // true if node is configured as a block producer
   block_num_type                  pause_at_block_num = std::numeric_limits<block_num_type>::max();
   const db_read_mode              read_mode;
   bool                            in_trx_requiring_checks = false; ///< if true, checks that are normally skipped on replay (e.g. auth checks) cannot be skipped
   std::optional<fc::microseconds> subjective_cpu_leeway;
   bool                            trusted_producer_light_validation = false;
   uint32_t                        snapshot_head_block = 0;
   struct chain; // chain is a namespace so use an embedded type for the named_thread_pool tag
   fc::named_thread_pool<chain>    thread_pool;
   deep_mind_handler*              deep_mind_logger = nullptr;
   bool                            okay_to_print_integrity_hash_on_stop = false;
   bool                            testing_allow_voting = false; // used in unit tests to create long forks or simulate not getting votes
   async_t                         async_voting = async_t::yes;  // by default we post `create_and_send_vote_msg()` calls, used in tester
   async_t                         async_aggregation = async_t::yes; // by default we process incoming votes asynchronously
   my_finalizers_t                 my_finalizers;
   std::atomic<bool>               writing_snapshot = false;
   block_root_processor_ptr        merkle_processor;
   std::atomic<bool>               applying_block = false;
   /// Set by an all_trx or apply_block_trx interrupt, cleared when the pending block is aborted and when
   /// apply_blocks() returns or throws. While it is set, every block trx that starts is interrupted.
   std::atomic<bool>               apply_block_interrupt_requested = false;
   /// The deadline given to the apply_blocks() call in progress, maximum outside one. A block trx that starts once it
   /// has passed is interrupted. Main thread only.
   fc::time_point                  apply_deadline = fc::time_point::maximum();
   /// Set while a failed fork switch re-applies the branch it popped. Those blocks were validated before, and neither
   /// an apply-block interrupt request nor the deadline stops their trxs. Main thread only.
   bool                            restoring_branch = false;
   platform_timer&                 main_thread_timer;
   peer_keys_db_t                  peer_keys_db;

   thread_local static platform_timer timer; // a copy for main thread and each read-only thread
#if defined(SYSIO_SYS_VM_RUNTIME_ENABLED) || defined(SYSIO_SYS_VM_JIT_RUNTIME_ENABLED)
   thread_local static vm::wasm_allocator wasm_alloc; // a copy for main thread and each read-only thread
#endif
   wasm_interface wasmif;
   app_window_type app_window = app_window_type::write;

   typedef pair<scope_name,action_name>                   handler_key;
   map< account_name, map<handler_key, apply_handler> >   apply_handlers;
   unordered_map< builtin_protocol_feature_t, std::function<void(controller_impl&)>, enum_hash<builtin_protocol_feature_t> > protocol_feature_activation_handlers;

   bool are_multiple_state_roots_supported() const;

   void set_s_headers( uint32_t block_num );

   signal<void(uint32_t)>                    block_start;
   signal<void(const block_signal_params&)>  accepted_block_header;
   signal<void(const block_signal_params&)>  accepted_block;
   signal<void(const block_signal_params&)>  irreversible_block;
   signal<void(std::tuple<const transaction_trace_ptr&, const packed_transaction_ptr&>)> applied_transaction;
   vote_signal_t                             voted_block;     // emitted when a local finalizer votes on a block
   vote_signal_t                             aggregated_vote; // emitted when a vote received from the network is aggregated

   std::function<void(produced_block_metrics)> _update_produced_block_metrics;
   std::function<void(incoming_block_metrics)> _update_incoming_block_metrics;

   vote_processor_t vote_processor{[this](const vote_signal_params& p) {
                                      emit(aggregated_vote, p, __FILE__, __LINE__);
                                   },
                                   [this](const block_id_type& id) -> block_state_ptr {
                                      return fork_db_.get_block(id);
                                   }};

   /// Checks the QCs of staged blocks together, on the chain thread pool (conf.qc_batch). Destroyed after
   /// ~controller stops thread_pool, as qc_batch_verifier requires.
   qc_batch_verifier qc_verifier{conf.qc_batch.max_batch_size, thread_pool.get_executor(),
                                 qc_batch_config::workers_for(conf.chain_thread_pool_size)};

   /// A block accept_block staged: checked and built as on accept but for its QC signature and its producer
   /// signatures, which wait for its chunk, and not in the fork database yet.
   struct staged_block_t {
      block_state_ptr                                bsp;
      block_state_ptr                                prev;  ///< the block it builds on, for block_state::verify_signee
      std::optional<qc_batch_verifier::qc_check_t> check; ///< its QC, if it carries one
   };
   /// The first block of a chunk whose producer signatures failed their check, and what the check threw.
   struct signee_failure_t {
      size_t             block; ///< index in the chunk's blocks
      std::exception_ptr error;
   };
   /// A chunk of staged blocks whose QCs and producer signatures are being checked on the thread pool.
   struct checking_chunk_t {
      std::vector<staged_block_t>                  blocks;
      std::vector<size_t>                          check_block;    ///< index in blocks of the block of each QC checked
      std::future<std::optional<size_t>>           verdict;        ///< the first QC that failed, if any
      std::future<std::optional<signee_failure_t>> signee_verdict; ///< the first block whose signatures failed, if any
   };
   /// Serializes accepting blocks while blocks are staged. The staged blocks form one chain, each building on the one
   /// before: first the chunks being checked, oldest first, then the blocks staged since; the first builds on a block
   /// in the fork database.
   std::mutex                   staged_mtx;
   std::deque<checking_chunk_t> checking; ///< guarded by staged_mtx
   std::vector<staged_block_t>  staged;   ///< guarded by staged_mtx

   protocol_feature_activation_set_ptr head_activated_protocol_features() const {
      return chain_head.internal()->get_activated_protocol_features();
   }

   const producer_authority_schedule& head_active_schedule_auth() const {
      return chain_head.internal()->active_schedule_auth();
   }

   const producer_authority_schedule& head_active_producers(block_timestamp_type next_block_timestamp) const {
      return chain_head.internal()->get_active_proposer_policy_for_block_at(next_block_timestamp)->proposer_schedule;
   }

   const producer_authority_schedule* pending_producers() {
      return chain_head.internal()->pending_producers();
   }

   void replace_producer_keys( const public_key_type& key ) {
      ilog("Replace producer keys with {}", fc::json::to_log_string(key));

      // TODO IF: add instant-finality implementation, will need to replace finalizers as well
   }

   // --------------- access fork_db head ----------------------------------------------------------------------
   block_handle fork_db_head()const {
      return block_handle{fork_db_.head(include_root_t::yes)};
   }

   uint32_t fork_db_head_block_num() const {
      assert(fork_db_has_root());
      return fork_db_.head(include_root_t::yes)->block_num();
   }

   block_id_type fork_db_head_block_id() const {
      assert(fork_db_has_root());
      return fork_db_.head(include_root_t::yes)->id();
   }

   // --------------- access fork_db root ----------------------------------------------------------------------
   bool fork_db_has_root() const {
      return !!fork_db_.has_root();
   }

   size_t fork_db_size() const {
      return fork_db_.size();
   }

   block_handle fork_db_root()const {
      return block_handle{fork_db_.root()};
   }

   block_id_type fork_db_root_block_id() const {
      assert(fork_db_has_root());
      return fork_db_.root()->id();
   }

   uint32_t fork_db_root_block_num() const {
      assert(fork_db_has_root());
      return fork_db_.root()->block_num();
   }

   // ---------------  fork_db APIs ----------------------------------------------------------------------
   uint32_t pop_prev_block() {
      assert(fork_db_has_root());
      block_state_ptr prev = fork_db_.get_block( chain_head.previous() );

      if( !prev ) {
         SYS_ASSERT( fork_db_.root()->id() == chain_head.previous(), block_validate_exception,
                     "attempt to pop beyond last irreversible block" );
         prev = fork_db_.root();
      }

      SYS_ASSERT( chain_head.block(), block_validate_exception,
                  "attempting to pop a block that was sparsely loaded from a snapshot");
      chain_head = block_handle{prev};

      return prev->block_num();
   }

   bool fork_db_block_exists( const block_id_type& id ) const {
      return fork_db_.block_exists(id);
   }

   bool fork_db_validated_block_exists( const block_id_type& id ) const {
      auto bsp = fork_db_.get_block(id);
      return bsp ? bsp->is_valid() : false;
   }

   // precondition: claimed_id is either id, or an ancestor of id
   // returns true if block `id`, or one of its ancestors not older than claimed_id, is found in fork_db
   // and `is_valid()`
   // ------------------------------------------------------------------------------------------------------
   bool fork_db_validated_block_exists( const block_id_type& id, const block_id_type& claimed_id ) const {
      return fork_db_.validated_block_exists(id, claimed_id);
   }

   signed_block_ptr fork_db_fetch_block_by_id( const block_id_type& id ) const {
      auto bsp = fork_db_.get_block(id, include_root_t::yes);
      return bsp ? bsp->block : signed_block_ptr{};
   }

   signed_block_ptr fork_db_fetch_block_on_best_branch_by_num(uint32_t block_num) const {
      auto bsp = fork_db_.search_on_head_branch(block_num, include_root_t::yes);
      if (bsp) return bsp->block;
      return signed_block_ptr{};
   }

   std::optional<block_id_type> fork_db_fetch_block_id_on_best_branch_by_num(uint32_t block_num) const {
      auto bsp = fork_db_.search_on_head_branch(block_num, include_root_t::yes);
      if (bsp)
         return std::optional<block_id_type>{bsp->id()};
      return {};
   }

   // not thread-safe
   std::optional<block_id_type> fork_db_fetch_block_id_on_chain_head_branch_by_num(uint32_t block_num) const {
      auto bsp = fork_db_.search_on_branch(chain_head.id(), block_num, include_root_t::yes);
      if (bsp)
         return std::optional<block_id_type>{bsp->id()};
      return {};
   }

   // search on the branch of given id
   block_state_ptr fork_db_fetch_bsp_on_branch_by_num(const block_id_type& id, uint32_t block_num) const {
      return fork_db_.search_on_branch(id, block_num, include_root_t::yes);
   }

   void pop_block() {
      uint32_t prev_block_num = pop_prev_block();
      db.undo();   // drives the registered dedup participant to revert this block's reversible changes
      protocol_features.popped_blocks_to(prev_block_num);
   }

   // -------------------------------------------

   template<builtin_protocol_feature_t F>
   void on_activation();

   template<builtin_protocol_feature_t F>
   inline void set_activation_handler() {
      auto res = protocol_feature_activation_handlers.emplace( F, &controller_impl::on_activation<F> );
      SYS_ASSERT( res.second, misc_exception, "attempting to set activation handler twice" );
   }

   inline void trigger_activation_handler( builtin_protocol_feature_t f ) {
      auto itr = protocol_feature_activation_handlers.find( f );
      if( itr == protocol_feature_activation_handlers.end() ) return;
      (itr->second)( *this );
   }

   void set_apply_handler( account_name receiver, account_name contract, action_name action, apply_handler v ) {
      apply_handlers[receiver][make_pair(contract,action)] = v;
   }

   void set_trx_expiration(signed_transaction& trx) {
      trx.expiration       = time_point_sec();
      trx.ref_block_num    = 0;
      trx.ref_block_prefix = 0;
   }

   getpeerkeys_res_t get_top_producer_keys() {
      try {
         auto get_getpeerkeys_transaction = [&]() {
            auto perms = vector<permission_level>{};
            action act(perms, sysio::chain::config::system_account_name, "getpeerkeys"_n, {});
            signed_transaction trx;

            trx.actions.emplace_back(std::move(act));
            set_trx_expiration(trx);
            return trx;
         };

         auto metadata = transaction_metadata::create_no_recover_keys(
            std::make_shared<packed_transaction>(get_getpeerkeys_transaction()),
            transaction_metadata::trx_type::read_only);

         // allow a max of 20ms for getpeerkeys
         auto trace = push_transaction(metadata, fc::time_point::maximum(), fc::milliseconds(20), cpu_usage_t{}, false);

         if( trace->except_ptr )
            std::rethrow_exception(trace->except_ptr);
         if( trace->except)
            assert(trace->except_ptr); // except/except_ptr always set together
         getpeerkeys_res_t res;
         if (!trace->action_traces.empty()) {
            const auto& act_trace = trace->action_traces[0];
            const auto& retval = act_trace.return_value;
            if (!retval.empty()) {
               // in some tests, the system contract is not set and the return value is empty.
               fc::datastream<const char*> ds(retval.data(), retval.size());
               fc::raw::unpack(ds, res);
            } else {
               // Action executed but returned no value: deployed system contract on `sysio`
               // does not handle getpeerkeys (or its dispatcher doesn't propagate the return).
               // BP peer-key gossip cannot bootstrap without this; warn once so the cause is
               // visible (this path is otherwise silent and update_peer_keys() will keep retrying).
               static std::atomic<bool> warned{false};
               if (!warned.exchange(true)) {
                  wlog("getpeerkeys inline read-only action returned empty payload. "
                       "Deployed system contract on `sysio` may be missing the getpeerkeys handler "
                       "or its return value. BP peer-key updates and BP-gossip peering will not function.");
               }
            }
         }

         return res;
      }
      FC_LOG_AND_RETHROW()
   }

   controller_impl( const controller::config& cfg, controller& s, protocol_feature_set&& pfs, const chain_id_type& chain_id )
   :rnh(),
    self(s),
    db( cfg.state_dir,
        cfg.read_only ? database::read_only : database::read_write,
        cfg.state_size, false, cfg.db_map_mode ),
    kv( make_chainbase_kv_store(db) ),
    blog( cfg.blocks_dir, cfg.blog ),
    fork_db_(cfg.blocks_dir / config::reversible_blocks_dir_name),
    resource_limits( db, [&s](bool is_trx_transient) { return s.get_deep_mind_logger(is_trx_transient); }),
    authorization( s, db ),
    protocol_features( std::move(pfs), [&s](bool is_trx_transient) { return s.get_deep_mind_logger(is_trx_transient); } ),
    conf( cfg ),
    chain_id( chain_id ),
    read_mode( cfg.read_mode ),
    thread_pool(),
    my_finalizers(cfg.finalizers_dir / config::safety_filename),
    main_thread_timer(timer), // assumes constructor is called from main thread
    wasmif( conf.wasm_runtime, conf.sysvmoc_tierup, db, main_thread_timer, conf.state_dir, conf.sysvmoc_config, !conf.profile_accounts.empty() )
   {
      assert(cfg.chain_thread_pool_size > 0);
      thread_pool.start( cfg.chain_thread_pool_size, [this]( const fc::exception& e ) {
         elog( "Exception in chain thread pool, exiting: {}", e.to_detail_string() );
         if( shutdown ) shutdown();
      } );
      vote_processor.start(cfg.vote_thread_pool_size, [this]( const fc::exception& e ) {
         elog( "Exception in vote thread pool, exiting: {}", e.to_detail_string() );
         if( shutdown ) shutdown();
      } );

      set_activation_handler<builtin_protocol_feature_t::reserved_first_protocol_feature>();

      irreversible_block.connect([this](const block_signal_params& t) {
         const auto& [ block, id] = t;
         wasmif.current_lib(block->block_num());
         vote_processor.notify_lib(block->block_num());
      });

#define SET_APP_HANDLER( receiver, contract, action) \
   set_apply_handler( account_name(#receiver), account_name(#contract), action_name(#action), \
                      &BOOST_PP_CAT(apply_, BOOST_PP_CAT(contract, BOOST_PP_CAT(_,action) ) ) )

   SET_APP_HANDLER( sysio, sysio, newaccount );
   SET_APP_HANDLER( sysio, sysio, setcode );
   SET_APP_HANDLER( sysio, sysio, setabi );
   SET_APP_HANDLER( sysio, sysio, updateauth );
   SET_APP_HANDLER( sysio, sysio, deleteauth );
   SET_APP_HANDLER( sysio, sysio, linkauth );
   SET_APP_HANDLER( sysio, sysio, unlinkauth );
   SET_APP_HANDLER( sysio, sysio, retireacct );

   }

   void open_fork_db() {
      fork_db_.open([this](block_timestamp_type timestamp, const flat_set<digest_type>& cur_features,
                          const vector<digest_type>& new_features) {
         check_protocol_features(timestamp, cur_features, new_features);
      });
   }

   void dmlog_applied_transaction(const transaction_trace_ptr& t, const signed_transaction* trx = nullptr) {
      // dmlog_applied_transaction is called by push_transaction only when the
      // transaction is not transient
      if (auto dm_logger = get_deep_mind_logger(false)) {
         if (trx && is_onblock(*t))
            dm_logger->on_onblock(*trx);
         dm_logger->on_applied_transaction(chain_head.block_num() + 1, t);
      }
   }

   controller::apply_blocks_result_t log_irreversible() {
      SYS_ASSERT( fork_db_has_root(), fork_database_exception, "fork database not properly initialized" );

      const std::optional<block_id_type> log_head_id = blog.head_id();
      const bool valid_log_head = !!log_head_id;

      const auto lib_num = valid_log_head ? block_header::num_from_id(*log_head_id) : (blog.first_block_num() - 1);

      auto root_id = fork_db_root_block_id();

      if( valid_log_head ) {
         SYS_ASSERT( root_id == log_head_id, fork_database_exception,
                     "fork database root {} does not match block log head {}", root_id, *log_head_id );
      } else {
         SYS_ASSERT( fork_db_root_block_num() == lib_num, fork_database_exception,
                     "The first block {} when starting with an empty block log should be the block after fork database root {}.",
                     lib_num, fork_db_root_block_num() );
      }

      const block_id_type new_lib_id = fork_db_.pending_savanna_lib().first;
      const block_num_type new_lib_num = block_header::num_from_id(new_lib_id);

      if( new_lib_num <= lib_num )
         return controller::apply_blocks_result_t{};

      const fc::time_point start = fc::time_point::now();

      controller::apply_blocks_result_t result;
      assert(!irreversible_mode() || fork_db_.head());
      const auto& head_id = irreversible_mode() ? fork_db_.head()->id() : chain_head.id();
      const auto head_num = block_header::num_from_id(head_id);
      // verifies lib is on head branch, otherwise returns an empty branch
      //   The new lib needs to be on the head branch because the forkdb.advance_root() below could purge blocks that
      //   would be needed to be re-applied on a fork switch from the exiting chain_head.
      // Pending LIB can be greater than chain head, for example when syncing, in that case fetch branch from the
      // pending LIB. If the pending LIB not found on the head branch then fetch_branch returns an empty branch.
      // Otherwise fetch_branch will return from chain_head to root iff chain_head on pending LIB branch.
      auto branch = new_lib_num <= head_num ? fork_db_.fetch_branch(head_id, new_lib_id) : fork_db_.fetch_branch(new_lib_id, head_id);
      try { try {
         auto should_process = [&](auto& bsp) {
            // Only make irreversible blocks that have been validated. Blocks in the fork database may not be on our current best head
            // and therefore have not been validated.
            // An alternative more complex implementation would be to do a fork switch here and validate all blocks so they can be then made
            // irreversible. Instead, this moves irreversible as much as possible and allows the next maybe_switch_forks call to apply these
            // non-validated blocks. After the maybe_switch_forks call (before next produced block or on next received block), irreversible
            // can then move forward on the then validated blocks.
            return irreversible_mode() || bsp->is_valid();
         };

         for( auto bitr = branch.rbegin(); bitr != branch.rend() && should_process(*bitr); ++bitr ) {
            if (irreversible_mode()) {
               assert((*bitr)->block);
               // When in IRREVERSIBLE mode fork_db blocks are applied and marked valid when they become irreversible
               controller::apply_blocks_result_t::status_t r = apply_block(*bitr, controller::block_status::complete, trx_meta_cache_lookup{});
               if (r != controller::apply_blocks_result_t::status_t::complete) {
                  result.status = r;
                  break;
               }
               ++result.num_blocks_applied;
            }

            emit( irreversible_block, std::tie((*bitr)->block, (*bitr)->id()), __FILE__, __LINE__ );

            // blog.append could fail due to failures like running out of space.
            // Do it before commit so that in case it throws, DB can be rolled back.
            blog.append( (*bitr)->block, (*bitr)->id(), (*bitr)->block->packed_signed_block() );

            db.commit( (*bitr)->block_num() );   // drives the dedup participant's commit (revision == block num)
            root_id = (*bitr)->id();

            if (irreversible_mode()) {
               // In irreversible mode, break every ~500ms to allow other tasks (e.g. get_info, SHiP) opportunity to run
               const bool more_blocks_to_process = bitr + 1 != branch.rend();
               if (!replaying && more_blocks_to_process && fc::time_point::now() - start > fc::milliseconds(500)) {
                  result.status = controller::apply_blocks_result_t::status_t::incomplete;
                  break;
               }
            }
         }
      } FC_CAPTURE_AND_RETHROW("") } catch ( const fc::exception& e ) {
         try {
            if (e.code() != interrupt_exception::code_value)
               elog("Caught exception while logging irreversible: {}", e.to_detail_string());
            if (root_id != fork_db_.root()->id()) {
               fork_db_.advance_root(root_id);
            }
         } catch( const fc::exception& e2 ) {
            elog("Caught exception {}, while processing exception {}", e2.to_detail_string(), e.what());
         } catch( const std::exception& e2 ) {
            elog("Caught exception {}, while processing exception {}", e2.what(), e.what());
         }
         throw;
      }

      //db.commit( new_lib ); // redundant

      if( root_id != fork_db_.root()->id() ) {
         branch.emplace_back(fork_db_.root());
         fork_db_.advance_root( root_id );
      }

      // delete branch in thread pool
      boost::asio::post( thread_pool.get_executor(), [branch{std::move(branch)}]() {} );

      return result;
   }

   void initialize_blockchain_state(const genesis_state& genesis) {
      ilog( "Initializing new blockchain with genesis state" );

      auto g = block_state::create_genesis_block(genesis);
      chain_head = block_handle{g};

      db.set_revision( chain_head.block_num() );
      initialize_database(genesis);
   }

   enum class startup_t { genesis, snapshot, existing_state };

   bool should_replay_block_log() const {
      auto blog_head = blog.head();
      if (!blog_head) {
         ilog( "no block log found" );
         return false;
      }

      auto start_block_num = chain_head.block_num() + 1;

      bool should_replay = start_block_num <= blog_head->block_num();
      if (!should_replay) {
         ilog( "no irreversible blocks need to be replayed from block log" );
      }
      return should_replay;
   }

   /// Replay irreversible blocks and report the work completed even on shutdown or failure.
   void replay_block_log() {
      auto blog_head = blog.head();
      assert(blog_head);

      const block_num_type initial_head = chain_head.block_num();
      const block_num_type start_block_num = initial_head + 1;
      const fc::time_point start = fc::time_point::now();

      assert(start_block_num <= blog_head->block_num());

      std::exception_ptr except_ptr;
      ilog( "existing block log, attempting to replay from {} to {} blocks", start_block_num, blog_head->block_num() );
      try {
         while( auto next = blog.read_block_by_num( chain_head.block_num() + 1 ) ) {
            replay_irreversible_block( next );
            if( check_shutdown() ) {  // needed on every loop for terminate-at-block
               ilog( "quitting from replay_block_log because of shutdown" );
               break;
            }
            if( next->block_num() % 500 == 0 ) {
               ilog( "{} of {}", next->block_num(), blog_head->block_num() );
            }
         }
      } catch( const std::exception& e ) {
         wlog("Exception caught while replaying block log: {}", e.what());
         except_ptr = std::current_exception();
      }
      const block_num_type replayed = chain_head.block_num() - initial_head;
      const fc::microseconds elapsed = fc::time_point::now() - start;
      const int64_t us_per_block = replayed ? elapsed.count() / replayed : 0;
      ilog("{} irreversible blocks replayed from block log, chain head {}", replayed, chain_head.block_num());
      ilog("replayed {} blocks in {} seconds, {} us/block", replayed, elapsed.to_seconds(), us_per_block);

      // if the irreverible log is played without undo sessions enabled, we need to sync the
      // revision ordinal to the appropriate expected value here.
      if( skip_db_sessions( controller::block_status::irreversible ) ) {
         ilog( "Setting chainbase revision to {}", chain_head.block_num() );
         db.set_revision( chain_head.block_num() );
      }

      if (except_ptr)
         std::rethrow_exception(except_ptr);
   }

   void replay(startup_t startup) {
      bool replay_block_log_needed = should_replay_block_log();

      auto blog_head = blog.head();
      auto start_block_num = chain_head.block_num() + 1;
      std::exception_ptr except_ptr;

      if (replay_block_log_needed)
         replay_block_log();

      if( check_shutdown() ) {
         ilog( "quitting from replay because of shutdown" );
         return;
      }

      try {
         open_fork_db();
      } catch (const fc::exception& e) {
         elog( "Unable to open fork database, continuing without reversible blocks: {}", e.to_string());
      }

      if (startup == startup_t::existing_state) {
         if (!replay_block_log_needed) {
            SYS_ASSERT(fork_db_has_root(), fork_database_exception,
                       "No existing fork database despite existing chain state. Replay required." );
            uint32_t lib_num = fork_db_root_block_num();
            auto first_block_num = blog.first_block_num();
            if(blog_head) {
               SYS_ASSERT( first_block_num <= lib_num && lib_num <= blog_head->block_num(),
                           block_log_exception,
                           "block log (ranging from {} to {}) does not contain the last irreversible block ({})",
                           first_block_num, blog_head->block_num(), lib_num
               );
               lib_num = blog_head->block_num();
            } else {
               if( first_block_num != (lib_num + 1) ) {
                  blog.reset( chain_id, lib_num + 1 );
               }
            }

            if( read_mode == db_read_mode::IRREVERSIBLE) {
               auto root = fork_db_.root();
               if (root && chain_head.id() != root->id()) {
                  chain_head = block_handle{fork_db_.root()};
                  // rollback db to LIB
                  while( db.revision() > chain_head.block_num() ) {
                     db.undo();
                  }
               }
            }
         }
      }

      auto fork_db_reset_root_to_chain_head = [&]() {
         fork_db_.reset_root(chain_head.internal());
      };

      if (startup == startup_t::genesis) {
         if( fork_db_.head() ) {
            wlog( "No existing chain state. Initializing fresh blockchain state." );
         } else {
            wlog( "No existing chain state or fork database. Initializing fresh blockchain state and resetting fork database.");
            fork_db_reset_root_to_chain_head();
         }
      }

      if( !fork_db_has_root() ) {
         fork_db_reset_root_to_chain_head();
      }

      auto pending_head = fork_db_.head();
      auto root = fork_db_.root();
      if( pending_head ) {
         ilog("fork database size {} head {} : {}, root {} : {}",
              fork_db_.size(), pending_head->block_num(), pending_head->id(), root->block_num(), root->id());
      } else if (root) {
         ilog("fork database has no pending blocks root {} : {}", root->block_num(), root->id());
      } else {
         ilog("fork database empty, no pending or root");
      }
      if( pending_head && blog_head && start_block_num <= blog_head->block_num() ) {
         if( pending_head->block_num() < chain_head.block_num() || chain_head.block_num() < fork_db_.root()->block_num() ) {
            ilog( "resetting fork database with new last irreversible block as the new root: {}", chain_head.id() );
            fork_db_reset_root_to_chain_head();
         } else if( chain_head.block_num() != fork_db_.root()->block_num() ) {
            auto new_root = fork_db_.search_on_branch( pending_head->id(), chain_head.block_num() );
            SYS_ASSERT( new_root, fork_database_exception,
                        "unexpected error: could not find new LIB in fork database" );
            ilog( "advancing fork database root to new last irreversible block within existing fork database: {}", new_root->id() );
            new_root->set_valid(true);
            fork_db_.advance_root( new_root->id() );
         }
      }

      if (snapshot_head_block != 0 && !blog.head()) {
         // loading from snapshot without a block log so fork_db can't be considered valid
         fork_db_reset_root_to_chain_head();
      } else if( !check_shutdown() && !irreversible_mode() ) {
         if (auto fork_db_head = fork_db_.head()) {
            ilog("fork database contains {} blocks after head from {} to {}",
                 fork_db_head->block_num() - chain_head.block_num(), chain_head.block_num(), fork_db_head->block_num());
         }
      }

      if( !fork_db_.head() ) {
         fork_db_reset_root_to_chain_head();
      }
   }

   void startup(std::function<void()> shutdown, std::function<bool()> check_shutdown,
                const snapshot_reader_ptr& snapshot,
                std::function<void()> on_snapshot_loaded) {
      SYS_ASSERT( snapshot, snapshot_exception, "No snapshot reader provided" );
      this->shutdown = std::move(shutdown);
      assert(this->shutdown);
      this->check_shutdown = std::move(check_shutdown);
      assert(this->check_shutdown);
      try {
         auto snapshot_load_start_time = fc::time_point::now();
         snapshot->validate();
         if( auto blog_head = blog.head() ) {
            ilog( "Starting initialization from snapshot and block log {}-{}, this may take a significant amount of time",
                   blog.first_block_num(), blog_head->block_num() );
            read_from_snapshot( snapshot, blog.first_block_num(), blog_head->block_num() );
         } else {
            SYS_ASSERT( !fork_db_.file_exists(), fork_database_exception,
                        "When starting from a snapshot with no block log, we shouldn't have a fork database either" );
            ilog( "Starting initialization from snapshot and no block log, this may take a significant amount of time" );
            read_from_snapshot( snapshot, 0, std::numeric_limits<uint32_t>::max() );
            SYS_ASSERT( chain_head.block_num() > 0, snapshot_exception,
                        "Snapshot indicates controller head at block number 0, but that is not allowed. "
                        "Snapshot is invalid." );
            blog.reset( chain_id, chain_head.block_num() + 1 );
         }
         if (on_snapshot_loaded)
            on_snapshot_loaded();
         ilog( "Snapshot loaded, head: {} : {}", chain_head.block_num(), chain_head.id() );

         init(startup_t::snapshot);
         auto snapshot_load_time = (fc::time_point::now() - snapshot_load_start_time).to_seconds();
         auto db_size = db.get_segment_manager()->get_size();
         auto db_free_size = db.get_segment_manager()->get_free_memory();
         ilog( "Finished initialization from snapshot (snapshot load time was {}s), db total size {}, db free size {}, db used size {}",
               snapshot_load_time, db_size, db_free_size, db_size - db_free_size );
      } catch (boost::interprocess::bad_alloc& e) {
         elog( "Failed initialization from snapshot - db storage not configured to have enough storage for the provided snapshot, please increase and retry snapshot" );
         shutdown();
      }
   }

   void startup(std::function<void()> shutdown, std::function<bool()> check_shutdown, const genesis_state& genesis) {
      SYS_ASSERT( db.revision() < 1, database_exception, "This version of controller::startup only works with a fresh state database." );
      const auto& genesis_chain_id = genesis.compute_chain_id();
      SYS_ASSERT( genesis_chain_id == chain_id, chain_id_type_exception,
                  "genesis state provided to startup corresponds to a chain ID ({}) that does not match the chain ID that controller was constructed with ({})",
                   genesis_chain_id, chain_id
      );

      this->shutdown = std::move(shutdown);
      assert(this->shutdown);
      this->check_shutdown = std::move(check_shutdown);
      assert(this->check_shutdown);

      initialize_blockchain_state(genesis); // sets chain_head to genesis state

      if( blog.head() ) {
         SYS_ASSERT( blog.first_block_num() == 1, block_log_exception, "block log does not start with genesis block" );
      } else {
         blog.reset( genesis, chain_head.block() );
      }

      init(startup_t::genesis);
   }

   void startup(std::function<void()> shutdown, std::function<bool()> check_shutdown) {
      SYS_ASSERT( db.revision() >= 1, database_exception,
                  "This version of controller::startup does not work with a fresh state database." );

      this->shutdown = std::move(shutdown);
      assert(this->shutdown);
      this->check_shutdown = std::move(check_shutdown);
      assert(this->check_shutdown);

      bool valid = chain_head.read(conf.state_dir / config::chain_head_filename);
      SYS_ASSERT( valid, database_exception, "No existing chain_head.dat file");

      const auto dedup_path = conf.state_dir / config::transaction_dedup_filename;
      bool dedup_loaded = false;
      try {
         dedup_loaded = trx_dedup.read_from_file(dedup_path);
      } catch (const fc::exception& e) {
         SYS_THROW(database_exception, "Unable to read transaction dedup file {}: {}. Restore from a snapshot.",
                   dedup_path.string(), e.to_detail_string());
      } catch (const std::exception& e) {
         SYS_THROW(database_exception, "Unable to read transaction dedup file {}: {}. Restore from a snapshot.",
                   dedup_path.string(), e.what());
      }
      SYS_ASSERT(dedup_loaded, database_exception,
                 "Missing or unreadable transaction dedup file {}. Restore from a snapshot.", dedup_path.string());

      SYS_ASSERT(db.revision() == chain_head.block_num(), database_exception,
                 "chain_head block num {} does not match chainbase revision {}",
                 chain_head.block_num(), db.revision());

      init(startup_t::existing_state);
   }


   static auto validate_db_version( const chainbase::database& db ) {
      // check database version
      const auto& header_idx = db.get_index<database_header_multi_index>().indices().get<by_id>();

      SYS_ASSERT(header_idx.begin() != header_idx.end(), bad_database_version_exception,
                 missing_database_header_message);

      auto header_itr = header_idx.begin();
      header_itr->validate();

      return header_itr;
   }

   void init(startup_t startup) {
      auto header_itr = validate_db_version( db );

      {
         const auto& state_chain_id = db.get<global_property_object>().chain_id;
         SYS_ASSERT( state_chain_id == chain_id, chain_id_type_exception,
                     "chain ID in state ({}) does not match the chain ID that controller was constructed with ({})",
                     state_chain_id, chain_id
         );
      }

      // upgrade to the latest compatible version
      if (header_itr->version != database_header_object::current_version) {
         db.modify(*header_itr, [](auto& header) {
            header.version = database_header_object::current_version;
         });
      }

      // At this point chain_head != nullptr
      SYS_ASSERT( db.revision() >= chain_head.block_num(), fork_database_exception,
                  "chain head ({}) is inconsistent with state ({})",
                  chain_head.block_num(), db.revision() );

      if( db.revision() > chain_head.block_num() ) {
         wlog( "database revision ({}) is greater than head block number ({}), "
               "attempting to undo pending changes",
               db.revision(), chain_head.block_num() );
      }
      while( db.revision() > chain_head.block_num() ) {
         db.undo();
      }

      // Register the transaction dedup as a chainbase undo participant, so the database drives its
      // undo lifecycle (add_undo_session / squash / undo / commit) in lockstep with the segment
      // indices -- the controller no longer hand-pairs dedup undo calls with the database's. The db
      // is now at head revision and is the authoritative source of the reversible revision range;
      // align the dedup to it before registering:
      //  - genesis/snapshot loaded membership only (revision 0); a snapshot is an irreversible root,
      //    so the db has no reversible undo sessions and a plain set_revision matches it.
      //  - existing_state must restore the exact revision range and membership. Starting with an
      //    empty or stale dedup would accept duplicate transactions and diverge from chain state.
      if (startup == startup_t::existing_state) {
         const auto db_range = db.undo_stack_revision_range();
         const auto dedup_range = trx_dedup.undo_stack_revision_range();
         SYS_ASSERT(dedup_range == db_range, database_exception,
                    "Transaction dedup file {} revision range [{},{}] does not match database [{},{}]. "
                    "Restore from a snapshot.",
                    (conf.state_dir / config::transaction_dedup_filename).string(),
                    dedup_range.first, dedup_range.second, db_range.first, db_range.second);
      } else {
         trx_dedup.set_revision(static_cast<uint64_t>(db.revision()));
      }
      db.add_undo_participant(std::make_unique<dedup_undo_index>(trx_dedup));
      kv->join_undo_sessions(db);
      // The dedup is now registered and consistent with the database; from here a clean shutdown (or
      // an abort after this point) may safely persist it. Before this point trx_dedup is empty at
      // revision 0 and must never be written over a good file.
      okay_to_persist_dedup = true;

      SYS_ASSERT(conf.terminate_at_block == 0 || conf.terminate_at_block > chain_head.block_num(),
                 plugin_config_exception, "--terminate-at-block {} not greater than chain head {}",
                 conf.terminate_at_block, chain_head.block_num());

      protocol_features.init( db );

      // At startup, no transaction specific logging is possible
      if (auto dm_logger = get_deep_mind_logger(false)) {
         dm_logger->on_startup(db, chain_head.block_num());
      }

      if( conf.integrity_hash_on_start )
         ilog( "chain database started with hash: {}", calculate_integrity_hash().str() );
      okay_to_print_integrity_hash_on_stop = true;

      replaying = true;
      auto replay_reset = fc::make_scoped_exit([&](){ replaying = false; });
      replay( startup ); // replay any irreversible and reversible blocks ahead of current head

      if( check_shutdown() ) return;

      // At this point chain_head != nullptr && fork_db.head() != nullptr && fork_db.root() != nullptr.
      // Furthermore, fork_db.root()->block_num() <= lib_num.
      // Also, even though blog.head() may still be nullptr, blog.first_block_num() is guaranteed to be lib_num + 1.

      auto lib = fork_db_.root();
      // Seed the vote processor with LIB and the fork database head: they bound the votes it parks and size its limits.
      vote_processor.notify_lib(lib->block_num());
      vote_processor.notify_new_block(fork_db_.head(include_root_t::yes), async_t::no);

      // Local finalizers without safety information of their own start locked on LIB.
      my_finalizers.set_default_safety_information(
         finalizer_safety_information{.last_vote                = {},
                                      .lock                     = lib->make_block_ref(),
                                      .other_branch_latest_time = block_timestamp_type{} });
   }

   ~controller_impl() {
      pending.reset();

      if (conf.truncate_at_block > 0 && chain_head.is_valid()) {
         if (chain_head.block_num() == conf.truncate_at_block && fork_db_has_root()) {
            if (auto head = fork_db_.head(); head && head->block_num() > conf.truncate_at_block) {
               ilog("Removing blocks past truncate-at-block {} from fork database with head at {}",
                     conf.truncate_at_block, head->block_num());
               fork_db_.remove(conf.truncate_at_block + 1);
            }
         }
      }

      if (const qc_batch_metrics m = qc_verifier.metrics(); m.qcs_verified + m.qcs_failed > 0)
         qc_verifier.log_summary();

      //only log this not just if configured to, but also if initialization made it to the point we'd log the startup too
      if(okay_to_print_integrity_hash_on_stop && conf.integrity_hash_on_stop)
         ilog( "chain database stopped with hash: {}", calculate_integrity_hash().str() );
   }

   void add_indices() {
      controller_index_set::add_indices(db);
      kv_database_index_set::add_indices(db);

      authorization.add_indices();
      resource_limits.add_indices();
      if (merkle_processor) {
         merkle_processor->add_indices();
      }
   }

   void clear_all_undo() {
      // Rewind the database to the last irreversible block
      db.undo_all();
   }

   /// Writes one KV section in key order, so that the hashes covering it do not depend on insertion history or on the
   /// storage engine. A row's id only records that history: two chains can hold the same rows under different ids.
   template<typename Object, typename Cursor>
   void add_kv_section_to_snapshot( const snapshot_writer_ptr& snapshot, Cursor&& cursor,
                                    snapshot_written_row_counter& row_counter ) const {
      snapshot->write_section<Object>([&]( auto& section ) {
         typename std::remove_cvref_t<decltype(*cursor)>::row_type row;
         for (bool more = cursor->seek_lower({}, row); more; more = cursor->next(row)) {
            section.add_row(detail::to_snapshot_row(row));
            row_counter.progress();
         }
      });
   }

   void add_kv_rows_to_snapshot(const snapshot_writer_ptr& snapshot, snapshot_written_row_counter& row_counter) const {
      add_kv_section_to_snapshot<kv_object>(snapshot, kv->open_row_cursor(), row_counter);
      add_kv_section_to_snapshot<kv_index_object>(snapshot, kv->open_index_cursor(), row_counter);
   }

   /// Each section loads in its own task, so an engine must take row and index entry writes at once during a load.
   void read_kv_rows_from_snapshot( const snapshot_reader_ptr& snapshot, std::atomic_size_t& read_row_count, boost::asio::io_context& ctx ) {
      kv_database_index_set::walk_indices_via_post(ctx, [this, &snapshot, &read_row_count]( auto utils ) {
         using value_t = typename decltype(utils)::index_t::value_type;
         using row_t =
            std::conditional_t<std::is_same_v<value_t, kv_object>, snapshot_kv_object, snapshot_kv_index_object>;
         snapshot->read_section<value_t>([this, &read_row_count]( auto& section ) {
            if constexpr (std::is_same_v<value_t, kv_object>) kv->reserve_rows(section.row_count());
            else                                              kv->reserve_index_entries(section.row_count());
            bool more = !section.empty();
            while (more) {
               row_t row;
               more = section.read_row(row);
               detail::store_snapshot_row(*kv, row);
               read_row_count.fetch_add(1u, std::memory_order_relaxed);
            }
         });
      });
   }

   size_t expected_snapshot_row_count() const {
      size_t ret = 0;

      controller_index_set::walk_indices([this, &ret](auto utils){
         ret += db.get_index<typename decltype(utils)::index_t>().size();
      });
      ret += kv->row_count() + kv->index_entry_count();

      ret += authorization.expected_snapshot_row_count();
      ret += resource_limits.expected_snapshot_row_count();
      if (merkle_processor) {
         ret += merkle_processor->expected_snapshot_row_count();
      }

      return ret;
   }

   void add_to_snapshot( const snapshot_writer_ptr& snapshot ) {
      snapshot_written_row_counter row_counter(expected_snapshot_row_count(), snapshot->name());

      snapshot->write_section<chain_snapshot_header>([this]( auto &section ){
         section.add_row(chain_snapshot_header(), db);
      });

      snapshot->write_section("sysio::chain::block_state", [&]( auto& section ) {
         FC_ASSERT(chain_head.internal(), "Cannot create snapshot without chain head block state");
         section.add_row(snapshot_detail::snapshot_block_state_data_v1(*chain_head.internal()), db);
      });

      controller_index_set::walk_indices([this, &snapshot, &row_counter]( auto utils ){
         using value_t = typename decltype(utils)::index_t::value_type;

         // skip the database_header as it is only relevant to in-memory database
         if (std::is_same<value_t, database_header_object>::value) {
            return;
         }

         snapshot->write_section<value_t>([this, &row_counter]( auto& section ){
            decltype(utils)::walk(db, [this, &section, &row_counter]( const auto &row ) {
               section.add_row(row, db);
               row_counter.progress();
            });
         });
      });

      trx_dedup.add_to_snapshot(snapshot);

      add_kv_rows_to_snapshot(snapshot, row_counter);

      authorization.add_to_snapshot(snapshot, row_counter);
      resource_limits.add_to_snapshot(snapshot, row_counter);
      if (merkle_processor) {
         merkle_processor->add_to_snapshot(snapshot, row_counter);
      }
   }

   block_state_ptr read_from_snapshot( const snapshot_reader_ptr& snapshot, uint32_t blog_start, uint32_t blog_end ) {
      const size_t total_snapshot_rows = snapshot->total_row_count();
      std::atomic_size_t rows_loaded;

      chain_snapshot_header header;
      snapshot->read_section<chain_snapshot_header>([this, &header]( auto &section ){
         section.read_row(header, db);
         header.validate();
      });

      using namespace snapshot_detail;
      using v1 = snapshot_block_state_data_v1;

      block_state_ptr result;
      if (header.version >= v1::minimum_version) {
         if (std::clamp(header.version, v1::minimum_version, v1::maximum_version) == header.version ) {
            snapshot->read_section("sysio::chain::block_state", [this, &result]( auto &section ){
               v1 block_state_data;
               section.read_row(block_state_data, db);
               auto bs_ptr = std::make_shared<block_state>(std::move(block_state_data.bs));
               chain_head = block_handle{bs_ptr};
               result = std::move(bs_ptr);
            });
         } else {
            SYS_THROW(snapshot_exception, "Unsupported block_state version");
         }
      } else {
         SYS_THROW(snapshot_exception, "Unsupported block_header_state version {}", header.version);
      }

      snapshot_head_block = chain_head.block_num();
      SYS_ASSERT( blog_start <= (snapshot_head_block + 1) && snapshot_head_block <= blog_end,
                  block_log_exception,
                  "Block log is provided with snapshot {} but does not contain the head block {} from the snapshot nor a block right after it {}",
                  snapshot_head_block, blog_start, blog_end
      );

      fc::sync_threaded_work<struct snapload> snapshot_load_workqueue;
      boost::asio::io_context& snapshot_load_ctx = snapshot_load_workqueue.io_context();

      controller_index_set::walk_indices_via_post(snapshot_load_ctx, [this, &snapshot, &rows_loaded]( auto utils ){
         using value_t = typename decltype(utils)::index_t::value_type;

         // skip the database_header as it is only relevant to in-memory database
         if (std::is_same_v<value_t, database_header_object>) {
            return;
         }

         // special case for in-place upgrade of global_property_object
         if (std::is_same_v<value_t, global_property_object>) {
            // TODO:
         }
         snapshot->read_section<value_t>([this,&rows_loaded]( auto& section ) {
            decltype(utils)::preallocate(db, section.row_count());
            bool more = !section.empty();
            while(more) {
               decltype(utils)::create(db, [this, &section, &more]( auto &row ) {
                  more = section.read_row(row, db);
               });
               rows_loaded.fetch_add(1u, std::memory_order_relaxed);
            }
         });
      });

      read_kv_rows_from_snapshot(snapshot, rows_loaded, snapshot_load_ctx);

      trx_dedup.read_from_snapshot(snapshot);

      authorization.read_from_snapshot(snapshot, rows_loaded, snapshot_load_ctx);
      resource_limits.read_from_snapshot(snapshot, rows_loaded, snapshot_load_ctx);

      if (merkle_processor) {
         merkle_processor->read_from_snapshot(snapshot);
      }

      const unsigned snapshot_load_threads = snapshot->supports_threading() ? snapshot_writer::max_threads : 1;

      snapshot_load_workqueue.run(snapshot_load_threads, std::chrono::seconds(5), [&]() {
         ilog("Snapshot initialization {}% complete", (unsigned)(((double)rows_loaded/total_snapshot_rows)*100));
      });

      db.set_revision( chain_head.block_num() );
      db.create<database_header_object>([](const auto& header){
         // nothing to do
      });

      // --- Snapshot state validation ---
      // Singleton enforcement
      SYS_ASSERT(db.get_index<global_property_multi_index>().size() == 1, snapshot_exception,
                 "Expected exactly 1 global_property_object, found {}", db.get_index<global_property_multi_index>().size());
      SYS_ASSERT(db.get_index<dynamic_global_property_multi_index>().size() == 1, snapshot_exception,
                 "Expected exactly 1 dynamic_global_property_object, found {}", db.get_index<dynamic_global_property_multi_index>().size());
      SYS_ASSERT(db.get_index<protocol_state_multi_index>().size() == 1, snapshot_exception,
                 "Expected exactly 1 protocol_state_object, found {}", db.get_index<protocol_state_multi_index>().size());

      // block_summary must be exactly 65536 rows
      SYS_ASSERT(db.get_index<block_summary_multi_index>().size() == 0x10000, snapshot_exception,
                 "Expected 65536 block_summary_object rows, found {}", db.get_index<block_summary_multi_index>().size());

      const auto& gpo = db.get<global_property_object>();
      SYS_ASSERT( gpo.chain_id == chain_id, chain_id_type_exception,
                  "chain ID in snapshot ({}) does not match the chain ID that controller was constructed with ({})",
                  gpo.chain_id, chain_id
      );

      // Resource limits validation (denominators, window sizes, virtual limits)
      resource_limits.validate_snapshot_state();

      // preactivated_protocol_features should be empty in a finalized snapshot
      const auto& pso = db.get<protocol_state_object>();
      SYS_ASSERT(pso.preactivated_protocol_features.empty(), snapshot_exception,
                 "Snapshot contains {} preactivated protocol features; finalized snapshots must have none",
                 pso.preactivated_protocol_features.size());

      return result;
   }

   digest_type get_strong_digest_by_id( const block_id_type& id ) const {
      auto bsp = fork_db_.get_block(id);
      return bsp ? bsp->strong_digest : digest_type{};
   }

   fc::crypto::blake3 calculate_integrity_hash() {
      auto hash_writer = std::make_shared<integrity_hash_snapshot_writer>();
      add_to_snapshot(hash_writer);
      hash_writer->finalize();

      return hash_writer->get_integrity_hash();
   }

   void create_native_account( const fc::time_point& initial_timestamp, account_name name, const authority& owner, const authority& active, bool is_privileged = false ) {
      int64_t ram_delta = 0;
      db.create<account_object>([&](auto& a) {
         a.name = name;
      });
      ram_delta += config::billable_size_v<account_object>;

      if (is_privileged) {
         db.create<account_metadata_object>([&](auto & a) {
            a.name = name;
            a.set_privileged( is_privileged );

            if( name == sysio::chain::config::system_account_name ) {
               a.abi.assign(sysio_abi_bin, sizeof(sysio_abi_bin));
               ram_delta += sizeof(sysio_abi_bin);
            }
         });
         ram_delta += config::billable_size_v<account_metadata_object>;
      }

      const auto& owner_permission  = authorization.create_permission(name, config::owner_name, 0,
                                                                      owner, false, initial_timestamp );
      const auto& active_permission = authorization.create_permission(name, sysio::chain::config::active_name, owner_permission.id,
                                                                      active, false, initial_timestamp );

      ram_delta += billable_ram_size(owner_permission) + billable_ram_size(active_permission);

      ram_delta += resource_limits.initialize_account(name, false);

      // This is only called at startup, no transaction specific logging is possible
      if (auto dm_logger = get_deep_mind_logger(false)) {
         dm_logger->on_ram_trace(RAM_EVENT_ID("${name}", ("name", name)), "account", "add", "newaccount");
      }

      resource_limits.add_pending_ram_usage(name, ram_delta, false); // false for doing dm logging
      resource_limits.verify_account_ram_usage(name);
   }

   void initialize_database(const genesis_state& genesis) {
      // create the database header sigil
      db.create<database_header_object>([&]( auto& header ){
         // nothing to do for now
      });

      // Initialize block summary index
      for (int i = 0; i < 0x10000; i++)
         db.create<block_summary_object>([&](block_summary_object&) {});

      const auto& tapos_block_summary = db.get<block_summary_object>(1);
      db.modify( tapos_block_summary, [&]( auto& bs ) {
         bs.block_id = chain_head.id();
      });

      genesis.initial_configuration.validate();
      db.create<global_property_object>([&genesis,&chain_id=this->chain_id](auto& gpo ){
         gpo.configuration = genesis.initial_configuration;
         // TODO: Update this when genesis protocol features are enabled.
         gpo.wasm_configuration = genesis_state::default_initial_wasm_configuration;
         gpo.chain_id = chain_id;
      });

      db.create<protocol_state_object>([&](auto& pso ){
         for( const auto& i : genesis_intrinsics ) {
            add_intrinsic_to_whitelist( pso.whitelisted_intrinsics, i );
         }
      });

      db.create<dynamic_global_property_object>([](auto&){});

      authorization.initialize_database();
      resource_limits.initialize_database();
      if (merkle_processor) {
         merkle_processor->initialize_database();
      }

      authority system_auth(genesis.initial_key);
      create_native_account( genesis.initial_timestamp, sysio::chain::config::system_account_name, system_auth, system_auth, true );

      auto empty_authority = genesis_empty_authority();
      auto active_producers_authority = authority(1, {}, {});
      active_producers_authority.accounts.push_back({{sysio::chain::config::system_account_name, sysio::chain::config::active_name}, 1});

      create_native_account( genesis.initial_timestamp, config::null_account_name, empty_authority, empty_authority );
      create_native_account( genesis.initial_timestamp, config::producers_account_name, empty_authority, active_producers_authority );
      const auto& active_permission       = authorization.get_permission({config::producers_account_name, sysio::chain::config::active_name});
      const auto& majority_permission     = authorization.create_permission( config::producers_account_name,
                                                                             config::majority_producers_permission_name,
                                                                             active_permission.id,
                                                                             active_producers_authority,
                                                                             false,
                                                                             genesis.initial_timestamp );
                                            authorization.create_permission( config::producers_account_name,
                                                                             config::minority_producers_permission_name,
                                                                             majority_permission.id,
                                                                             active_producers_authority,
                                                                             false,
                                                                             genesis.initial_timestamp );
   }

   // The returned scoped_exit should not exceed the lifetime of the pending which existed when make_block_restore_point was called.
   auto make_block_restore_point( bool is_read_only = false ) {
      if ( is_read_only ) {
         std::function<void()> callback = []() { };
         return fc::make_scoped_exit( std::move(callback) );
      }

      auto& bb = std::get<building_block>(pending->_block_stage);
      return fc::make_scoped_exit(bb.make_block_restore_point());
   }

   bool failure_is_subjective( const fc::exception& e ) const {
      auto code = e.code();
      return    (code == subjective_block_production_exception::code_value)
             || (code == block_net_usage_exceeded::code_value)
             || (code == greylist_net_usage_exceeded::code_value)
             || (code == block_cpu_usage_exceeded::code_value)
             || (code == greylist_cpu_usage_exceeded::code_value)
             || (code == deadline_exception::code_value)
             || (code == actor_whitelist_exception::code_value)
             || (code == actor_blacklist_exception::code_value)
             || (code == contract_whitelist_exception::code_value)
             || (code == contract_blacklist_exception::code_value)
             || (code == action_blacklist_exception::code_value)
             || (code == key_blacklist_exception::code_value);
   }

   bool scheduled_failure_is_subjective( const fc::exception& e ) const {
      auto code = e.code();
      return    (code == tx_cpu_usage_exceeded::code_value)
             || failure_is_subjective(e);
   }

   /**
    *  Adds the transaction receipt to the pending block and returns it.
    */
   const transaction_receipt& push_receipt( const packed_transaction& trx, const cpu_usage_t& cpu_usage_us ) {
      auto& bb = std::get<building_block>(pending->_block_stage);
      auto& receipts = bb.pending_trx_receipts();
      receipts.emplace_back( trx );
      transaction_receipt& r = receipts.back();
      r.cpu_usage_us         = cpu_usage_us;
      auto& mroot_or_digests = bb.trx_mroot_or_receipt_digests();
      if( std::holds_alternative<digests_t>(mroot_or_digests) )
         std::get<digests_t>(mroot_or_digests).emplace_back( r.digest() );
      return r;
   }

   /**
    *  This is the entry point for new transactions to the block state. It will check authorization and
    *  determine whether to execute it now or to delay it. Lastly it inserts a transaction receipt into
    *  the pending block.
    *
    *  A run that a completed sys-vm-oc compile interrupts leaves nothing behind: its transaction_context undoes it. The
    *  transaction then runs once more, from the start.
    */
   transaction_trace_ptr push_transaction( const transaction_metadata_ptr& trx,
                                           fc::time_point block_deadline,
                                           fc::microseconds max_transaction_time,
                                           const cpu_usage_t& billed_cpu_us,
                                           bool explicit_billed_cpu_time )
   {
      const fc::time_point start = fc::time_point::now();
      auto run = [&]( bool restarted ) {
         return run_transaction( trx, start, block_deadline, max_transaction_time, billed_cpu_us,
                                 explicit_billed_cpu_time, restarted );
      };
      try {
         return run( false );
      } catch( const interrupt_oc_exception& ) {
         // run again below, once the interrupted run's exception is gone
      }
      return run( true );
   }

   /**
    *  Runs a transaction for push_transaction, in a transaction_context of its own.
    *  @param start when push_transaction was called: the transaction's elapsed time includes an interrupted run
    *  @param restarted whether this run follows an interrupted one. interrupt_oc_exception is thrown to push_transaction
    *                   from the first run, and fails the transaction like any other exception in the second.
    */
   transaction_trace_ptr run_transaction( const transaction_metadata_ptr& trx,
                                          fc::time_point start,
                                          fc::time_point block_deadline,
                                          fc::microseconds max_transaction_time,
                                          const cpu_usage_t& billed_cpu_us,
                                          bool explicit_billed_cpu_time,
                                          bool restarted )
   {
      SYS_ASSERT(block_deadline != fc::time_point(), transaction_exception, "deadline cannot be uninitialized");

      transaction_trace_ptr trace;
      try {
         const bool check_auth = !skip_auth_check() && !trx->implicit() && !trx->is_read_only();
         if( check_auth ) {
            // Cleared per attempt: a trx retried from the unapplied queue may name a permission
            // updated since. Guarded so this unsynchronized field is never written from the
            // read-only thread pool.
            assert( !trx->is_read_only() );
            trx->auth_verified = false;
         }
         const fc::microseconds sig_cpu_usage = trx->signature_cpu_usage();

         if( !explicit_billed_cpu_time ) {
            fc::microseconds already_consumed_time( SYS_PERCENT(sig_cpu_usage.count(), conf.sig_cpu_bill_pct) );

            if( start.time_since_epoch() <  already_consumed_time ) {
               start = fc::time_point();
            } else {
               start -= already_consumed_time;
            }
         }

         auto& bb = std::get<building_block>(pending->_block_stage);

         const signed_transaction& trn = trx->packed_trx()->get_signed_transaction();
         // a requested apply-block interrupt and the apply_blocks() deadline stop the block's trxs, not the read-only
         // ones run during its setup or those of a branch restored after a failed fork switch
         const bool interruptible = applying_block && !trx->is_read_only() && !restoring_branch;
         transaction_checktime_timer trx_timer(timer, interruptible ? &apply_block_interrupt_requested : nullptr,
                                               interruptible ? apply_deadline : fc::time_point::maximum());
         transaction_context trx_context(self,
                                         *trx->packed_trx(),
                                         std::move(trx_timer),
                                         start,
                                         trx->get_trx_type(),
                                         subjective_cpu_leeway,
                                         block_deadline,
                                         max_transaction_time,
                                         explicit_billed_cpu_time,
                                         trx->prev_accounts_billing,
                                         billed_cpu_us
                                         );
         trace = trx_context.trace;

         auto handle_exception =[&](const auto& e)
         {
            trace->error_code = controller::convert_exception_to_error_code( e );
            trace->except = e.dynamic_copy_exception(); // virtual copy preserves the dynamic exception type
            trace->except_ptr = std::current_exception();
            auto now = fc::time_point::now();
            trx_context.update_billed_cpu_time(now);
            trx->prev_accounts_billing = trx_context.accounts_billing;
            trace->elapsed = now - trx_context.start;
            trx->elapsed = std::max(trx->elapsed, trace->elapsed);
         };

         try {
            if( trx->implicit() ) {
               trx_context.init_for_implicit_trx();
               trx_context.enforce_whiteblacklist = false;
            } else {
               trx_context.init_for_input_trx();
            }

            if( check_auth ) {
               authorization.check_authorization(
                       trn.actions,
                       trx->recovered_keys(),
                       {},
                       [&trx_context](){ trx_context.checktime(); },
                       false,
                       trx->is_dry_run()
               );
               trx->auth_verified = true;
            }
            trx_context.exec();
            trx_context.finalize(); // Automatically rounds up network and CPU usage in trace and bills payers if successful

            auto restore = make_block_restore_point( trx->is_read_only() );

            trx->prev_accounts_billing = trx_context.accounts_billing;
            trx->elapsed = std::max(trx->elapsed, trace->elapsed);
            trx->prev_succeeded = true;
            if (!trx->implicit() && !trx->is_read_only()) {
               trace->receipt = push_receipt(*trx->packed_trx(), trx_context.billed_cpu_us);
               bb.pending_trx_metas().emplace_back(trx);
            } else {
               transaction_receipt_header r;
               r.cpu_usage_us = trx_context.billed_cpu_us;
               trace->receipt = r;
            }

            if ( !trx->is_read_only() ) {
               bb.action_receipt_digests().append(std::move(trx_context.executed_action_receipts));

               if ( !trx->is_dry_run() ) {
                  dmlog_applied_transaction(trace, &trn);
                  emit( applied_transaction, std::tie(trace, trx->packed_trx()), __FILE__, __LINE__ );
               }
            }

            if ( trx->is_transient() ) {
               // remove trx from pending block by not canceling 'restore'
               trx_context.undo(); // this will happen automatically in destructor, but make it more explicit
            } else if ( read_mode != db_read_mode::SPECULATIVE && pending->_block_status == controller::block_status::ephemeral ) {
               // An ephemeral block will never become a full block, but on a producer node the trxs should be saved
               // in the un-applied transaction queue for execution during block production. For a non-producer node
               // save the trxs in the un-applied transaction queue for use during block validation to skip signature
               // recovery.
               restore.cancel();   // maintain trx metas for abort block
               trx_context.undo(); // this will happen automatically in destructor, but make it more explicit
            } else {
               restore.cancel();
               trx_context.squash();
            }

            if( !trx->is_transient() ) {
               pending->_block_report.total_net_usage += trace->net_usage;
               pending->_block_report.total_cpu_usage_us += trace->total_cpu_usage_us;
               pending->_block_report.total_elapsed_time += trace->elapsed;
            }

            return trace;
         } catch( const disallowed_transaction_extensions_bad_block_exception& ) {
            throw;
         } catch( const protocol_feature_bad_block_exception& ) {
            throw;
         } catch ( const std::bad_alloc& ) {
            throw;
         } catch ( const boost::interprocess::bad_alloc& ) {
            throw;
         } catch ( const controller_emit_signal_exception& e ) {
            wlog( "on block transaction failed due to controller_emit_signal_exception: {}", e.to_detail_string() );
            throw;
         } catch ( const interrupt_oc_exception& e ) {
            if( !restarted )
               throw;
            handle_exception(e);
         } catch (const fc::exception& e) {
            handle_exception(e);
         } catch (const std::exception& e) {
            auto wrapper = fc::std_exception_wrapper::from_current_exception(e);
            handle_exception(wrapper);
         }

         // this code is hit if an exception was thrown, and handled by `handle_exception`
         // ------------------------------------------------------------------------------
         // _block_report describes block contents on both producer (log_applied + produced_block_metrics) and
         // receiver (Received log + incoming_block_metrics) paths.  A rejected trx is dropped from the block,
         // so do not roll its net/cpu/elapsed in -- producer and receiver totals must agree.
         if (!trx->is_transient()) {
            dmlog_applied_transaction(trace);
            emit( applied_transaction, std::tie(trace, trx->packed_trx()), __FILE__, __LINE__ );
         }

         return trace;
      } FC_CAPTURE_AND_RETHROW("trace: {}", trace ? trace->id.str() : "null")
   } /// run_transaction

   transaction_trace_ptr start_block( block_timestamp_type when,
                                      const vector<digest_type>& new_protocol_feature_activations,
                                      controller::block_status s,
                                      const std::optional<block_id_type>& producer_block_id,
                                      const fc::time_point& deadline )
   {
      SYS_ASSERT( !pending, block_validate_exception, "pending block already exists" );

      emit( block_start, chain_head.block_num() + 1, __FILE__, __LINE__ );

      // at block level, no transaction specific logging is possible
      if (auto dm_logger = get_deep_mind_logger(false)) {
         // The head block represents the block just before this one that is about to start, so add 1 to get this block num
         dm_logger->on_start_block(chain_head.block_num() + 1);
      }

      auto guard_pending = fc::make_scoped_exit([this, head_block_num=chain_head.block_num()]() {
         pending.reset();   // destroying the unpushed block session drives the dedup participant's undo
         protocol_features.popped_blocks_to( head_block_num );
      });

      SYS_ASSERT( skip_db_sessions(s) || db.revision() == chain_head.block_num(), database_exception,
                  "db revision {} is not on par with head block {}, fork db head {}",
                  db.revision(), chain_head.block_num(), fork_db_head().block_num() );

      // Opening the block's db undo session drives the dedup participant's add_undo_session; for
      // skip_db_sessions blocks (irreversible/ephemeral) there is no session and the dedup records
      // permanently, matching the database.
      maybe_session        session = skip_db_sessions(s) ? maybe_session() : maybe_session(db);
      building_block_input bbi{chain_head.id(), chain_head.timestamp(), when, chain_head.internal()->get_producer_for_block_at(when).producer_name,
                               new_protocol_feature_activations};
      pending.emplace(std::move(session), *chain_head.internal(), bbi);

      pending->_block_status = s;
      pending->_producer_block_id = producer_block_id;

      auto& bb = std::get<building_block>(pending->_block_stage);

      // limit to complete type to avoid multiple calls per block number due to speculative blocks
      if (pending->_block_status == controller::block_status::complete) {
         update_peer_keys();
      }

      transaction_trace_ptr onblock_trace;

      // block status is either ephemeral or incomplete. Modify state of speculative block only if we are building a
      // speculative incomplete block (otherwise we need clean state for head mode, ephemeral block)
      if ( pending->_block_status != controller::block_status::ephemeral ) {
         const auto& pso = db.get<protocol_state_object>();

         auto num_preactivated_protocol_features = pso.preactivated_protocol_features.size();
         bool handled_all_preactivated_features = (num_preactivated_protocol_features == 0);

         if( new_protocol_feature_activations.size() > 0 ) {
            flat_map<digest_type, bool> activated_protocol_features;
            activated_protocol_features.reserve( std::max( num_preactivated_protocol_features,
                                                           new_protocol_feature_activations.size() ) );
            for( const auto& feature_digest : pso.preactivated_protocol_features ) {
               activated_protocol_features.emplace( feature_digest, false );
            }

            size_t num_preactivated_features_that_have_activated = 0;

            const auto& pfs = protocol_features.get_protocol_feature_set();
            for( const auto& feature_digest : new_protocol_feature_activations ) {
               const auto& f = pfs.get_protocol_feature( feature_digest );

               auto res = activated_protocol_features.emplace( feature_digest, true );
               if( res.second ) {
                  // feature_digest was not preactivated
                  SYS_ASSERT( !f.preactivation_required, protocol_feature_exception,
                              "attempted to activate protocol feature without prior required preactivation: {}",
                              feature_digest
                  );
               } else {
                  SYS_ASSERT( !res.first->second, block_validate_exception,
                              "attempted duplicate activation within a single block: {}",
                              feature_digest
                  );
                  // feature_digest was preactivated
                  res.first->second = true;
                  ++num_preactivated_features_that_have_activated;
               }

               if( f.builtin_feature ) {
                  trigger_activation_handler( *f.builtin_feature );
               }

               protocol_features.activate_feature( feature_digest, bb.block_num() );

               ++bb.num_new_protocol_features_activated();
            }

            if( num_preactivated_features_that_have_activated == num_preactivated_protocol_features ) {
               handled_all_preactivated_features = true;
            }
         }

         SYS_ASSERT( handled_all_preactivated_features, block_validate_exception,
                     "There are pre-activated protocol features that were not activated at the start of this block"
         );

         if( new_protocol_feature_activations.size() > 0 ) {
            db.modify( pso, [&]( auto& ps ) {
               ps.preactivated_protocol_features.clear();

               for (const auto& digest : new_protocol_feature_activations)
                  ps.activated_protocol_features.emplace_back(digest, bb.block_num());
            });
         }

         const auto& gpo = db.get<global_property_object>();

         try {
            transaction_metadata_ptr onbtrx =
                  transaction_metadata::create_no_recover_keys( std::make_shared<packed_transaction>( get_on_block_transaction() ),
                                                                transaction_metadata::trx_type::implicit );
            auto reset_in_trx_requiring_checks = fc::make_scoped_exit([old_value=in_trx_requiring_checks,this](){
                  in_trx_requiring_checks = old_value;
               });
            in_trx_requiring_checks = true;
            onblock_trace = push_transaction( onbtrx, fc::time_point::maximum(), fc::microseconds::maximum(),
                                              cpu_usage_t{{gpo.configuration.min_transaction_cpu_usage}}, true );
            if( onblock_trace->except ) {
               if (onblock_trace->except->code() == interrupt_exception::code_value) {
                  ilog("Interrupt of onblock {}", chain_head.block_num() + 1);
                  assert(onblock_trace->except_ptr); // always set together
                  std::rethrow_exception(onblock_trace->except_ptr);
               }
               wlog("onblock {} is REJECTING: {}", chain_head.block_num() + 1, fc::json::to_log_string(*onblock_trace));
            }
         } catch( const std::bad_alloc& e ) {
            elog( "on block transaction failed due to a std::bad_alloc" );
            throw;
         } catch( const boost::interprocess::bad_alloc& e ) {
            elog( "on block transaction failed due to a bad allocation" );
            throw;
         } catch ( const controller_emit_signal_exception& e ) {
            wlog( "on block transaction failed due to controller_emit_signal_exception: {}", e.to_detail_string() );
            throw;
         } catch( const fc::exception& e ) {
            if (e.code() == interrupt_exception::code_value)
               throw;
            wlog( "on block transaction failed due to unexpected fc::exception: {}", e.to_detail_string() );
         } catch( const std::exception& e ) {
            wlog( "on block transaction failed due to unexpected std::exception: {}", e.what() );
         } catch( ... ) {
            elog( "on block transaction failed due to unknown exception" );
         }

         clear_expired_input_transactions();
         update_producers_authority();
      }

      guard_pending.cancel();

      return onblock_trace;
   } /// start_block

   void update_peer_keys() {
      if (!peer_keys_db.is_active())
         return;
      // if syncing or replaying old blocks don't bother updating peer keys.
      if (fc::time_point::now() - chain_head.timestamp() > fc::minutes(5))
         return;

      try {
         auto block_num = chain_head.block_num() + 1;
         if (peer_keys_db.should_update(block_num)) { // update once/minute
            // update peer public keys from chainbase db using a readonly trx
            peer_keys_db.update_peer_keys(block_num, get_top_producer_keys());
         }
      } FC_LOG_AND_DROP()
   }

   void assemble_block(bool validating, const qc_data_t& validating_qc_data, const block_state_ptr& validating_bsp)
   {
      SYS_ASSERT( pending, block_validate_exception, "it is not valid to finalize when there is no pending block");
      SYS_ASSERT( std::holds_alternative<building_block>(pending->_block_stage), block_validate_exception, "already called finish_block");

      try {
         auto& bb = std::get<building_block>(pending->_block_stage);

         set_s_headers( bb.block_num() );

         // Update resource limits:
         resource_limits.process_account_limit_updates();
         const auto& chain_config = db.get<global_property_object>().configuration;
         resource_limits.set_block_parameters(
            { SYS_PERCENT(chain_config.max_block_cpu_usage, chain_config.target_block_cpu_usage_pct),
              chain_config.max_block_cpu_usage,
              config::block_cpu_usage_average_window_ms / config::block_interval_ms,
              config::maximum_elastic_resource_multiplier, {99, 100}, {1000, 999}},
            { SYS_PERCENT(chain_config.max_block_net_usage, chain_config.target_block_net_usage_pct),
              chain_config.max_block_net_usage,
              config::block_size_average_window_ms / config::block_interval_ms,
              config::maximum_elastic_resource_multiplier, {99, 100}, {1000, 999}}
            );
         resource_limits.process_block_usage(bb.block_num());

         // Any proposer policy or finalizer policy?
         std::optional<finalizer_policy> new_finalizer_policy;
         std::optional<proposer_policy> new_proposer_policy;
         if (bb.bb.trx_blk_context.proposed_fin_pol_block_num) {
            new_finalizer_policy = std::move(bb.bb.trx_blk_context.proposed_fin_pol);
            new_finalizer_policy->generation = bb.bb.parent.finalizer_policy_generation + 1;
         }
         if (bb.bb.trx_blk_context.proposed_schedule_block_num) {
            std::optional<uint32_t> version = pending->get_next_proposer_schedule_version(bb.bb.trx_blk_context.proposed_schedule.producers);
            if (version) {
               new_proposer_policy.emplace();
               new_proposer_policy->proposal_time     = bb.bb.timestamp;
               new_proposer_policy->proposer_schedule = std::move(bb.bb.trx_blk_context.proposed_schedule);
               new_proposer_policy->proposer_schedule.version = *version;
               ilog("Scheduling proposer schedule {}, proposed at: {}",
                    fc::json::to_log_string(new_proposer_policy->proposer_schedule), new_proposer_policy->proposal_time);
            }
         }

         auto assembled_block =
            bb.assemble_block(thread_pool.get_executor(),
                              protocol_features.get_protocol_feature_set(),
                              fork_db_, std::move(new_proposer_policy),
                              std::move(new_finalizer_policy),
                              validating, validating_qc_data, validating_bsp);

         // Update TaPoS table:
         create_block_summary(  assembled_block.id() );

         pending->_block_stage = std::move(assembled_block);
      }
      FC_CAPTURE_AND_RETHROW("")
   }

   /**
    * @post regardless of the success of commit block there is no active pending block
    */
   void commit_block( controller::block_status s ) {
      auto reset_pending_on_exit = fc::make_scoped_exit([this]{
         pending.reset();
      });

      try {
         SYS_ASSERT( std::holds_alternative<completed_block>(pending->_block_stage), block_validate_exception,
                     "cannot call commit_block until pending block is completed" );

         auto& cb = std::get<completed_block>(pending->_block_stage);

         if (s != controller::block_status::irreversible) {
            const auto& bsp = cb.bsp;
            if( s == controller::block_status::incomplete ) {
               bsp->set_valid(true);
               fork_db_.add( bsp, ignore_duplicate_t::no );
               emit( accepted_block_header, std::tie(bsp->block, bsp->id()), __FILE__, __LINE__ );
               vote_processor.notify_new_block(bsp, async_aggregation);
            } else {
               assert(s != controller::block_status::irreversible);
               auto existing = fork_db_.get_block(bsp->id());
               assert(existing);
               existing->set_valid(true);
            }
         }

         // if an exception is thrown, reset chain_head to prior value
         fc::scoped_exit ch = fc::make_scoped_exit([org=chain_head, this]() { chain_head = org; });
         chain_head = block_handle{cb.bsp};

         emit( accepted_block, std::tie(chain_head.block(), chain_head.id()), __FILE__, __LINE__ );

         if ( s == controller::block_status::incomplete || s == controller::block_status::complete || s == controller::block_status::validated ) {
            if (!irreversible_mode()) {
               log_irreversible();
            }

            if (!my_finalizers.empty()) {
               if (chain_head.internal()->is_recent() || testing_allow_voting) {
                  if (async_voting == async_t::no) {
                     create_and_send_vote_msg(chain_head.internal());
                  } else {
                     boost::asio::post(thread_pool.get_executor(), [this, head=chain_head]() {
                        create_and_send_vote_msg(head.internal()); });
                  }
               }
            }
         }

         if (auto* dm_logger = get_deep_mind_logger(false)) {
            assert(chain_head.internal()->active_finalizer_policy);
            dm_logger->on_accepted_block_v2(chain_head.id(), chain_head.irreversible_blocknum(), chain_head.block(),
                                            chain_head.internal()->get_finality_data(),
                                            chain_head.internal()->active_proposer_policy,
                                            finalizer_policy_with_string_key{*chain_head.internal()->active_finalizer_policy});
         }

         log_applied(s);

         ch.cancel(); // don't reset chain_head if no exception
      } catch (...) {
         // dont bother resetting pending, instead abort the block
         reset_pending_on_exit.cancel();
         abort_block();
         throw;
      }

      // push the state for pending. The block's db undo session is kept (not undone), so the dedup
      // participant's matching undo session likewise remains on its stack until LIB advances.
      pending->push();
   }

   void log_applied(controller::block_status s) const {
      fc::time_point now = fc::time_point::now();
      // * if syncing and not current block, then only report every 1000 blocks;
      // * if replaying, do not report.
      if ((now - chain_head.timestamp() > fc::minutes(5) && chain_head.block_num() % 1000 != 0) || replaying)
         return;

      const auto& br = pending->_block_report;
      if (s == controller::block_status::incomplete) {
         const auto& new_b = chain_head.block();
         ilog("Produced block {}... #{} @ {} signed by {} "
              "[trxs: {}, lib: {}, net: {}, cpu: {} us, elapsed: {} us, producing time: {} us]",
              chain_head.id().short_id(), new_b->block_num(), new_b->timestamp, new_b->producer,
              new_b->transactions.size(), chain_head.irreversible_blocknum(),
              br.total_net_usage, br.total_cpu_usage_us, br.total_elapsed_time, now - br.start_time);

         if (_update_produced_block_metrics) {
            produced_block_metrics metrics;
            metrics.subjective_bill_account_size_total = subjective_bill.get_account_cache_size();
            metrics.trxs_produced_total = new_b->transactions.size();
            metrics.cpu_usage = fc::microseconds(br.total_cpu_usage_us);
            metrics.total_elapsed_time = br.total_elapsed_time;
            metrics.total_time = now - br.start_time;
            metrics.net_usage_bytes = br.total_net_usage;
            metrics.last_irreversible = chain_head.irreversible_blocknum();
            metrics.head_block_num = chain_head.block_num();
            _update_produced_block_metrics(metrics);
         }
         return;
      }

      // wire latency is block_timestamp -> first network arrival at this node (received_time, set by net_plugin),
      // distinct from latency which is block_timestamp -> apply complete. Their difference is the local apply-queue
      // / in-producing-mode delay. wire latency is 0 when received_time is unset (replay, loaded from disk).
      const auto& received_time = chain_head.internal()->received_time;
      ilog("Received block {}... #{} @ {} signed by {} " // "Received" instead of "Applied" so it matches existing log output
           "[trxs: {}, lib: {}, net: {}, cpu: {} us, elapsed: {} us, applying time: {} us, wire latency: {} ms, latency: {} ms]",
           chain_head.id().short_id(), chain_head.block_num(), chain_head.timestamp(), chain_head.producer(),
           chain_head.block()->transactions.size(), chain_head.irreversible_blocknum(),
           br.total_net_usage, br.total_cpu_usage_us, br.total_elapsed_time, now - br.start_time,
           received_time != fc::time_point() ? (received_time - chain_head.block_time()).count() / 1000 : 0,
           (now - chain_head.timestamp()).count() / 1000);

      if (_update_incoming_block_metrics) {
         _update_incoming_block_metrics({.trxs_incoming_total = chain_head.block()->transactions.size(),
                                         .cpu_usage           = fc::microseconds(br.total_cpu_usage_us),
                                         .total_elapsed_time  = br.total_elapsed_time,
                                         .total_time          = now - br.start_time,
                                         .net_usage_bytes     = br.total_net_usage,
                                         .block_latency       = now - chain_head.block()->timestamp,
                                         .last_irreversible   = chain_head.irreversible_blocknum(),
                                         .head_block_num      = chain_head.block_num()});
      }
   }

   void apply_trx_block_context(trx_block_context& trx_blk_context) {
      assert(pending); // has to exist and be building_block since called from host function
      assert(std::holds_alternative<building_block>(pending->_block_stage));
      auto& bb = std::get<building_block>(pending->_block_stage);

      // Savanna uses new algorithm for proposer schedule change

      bb.bb.trx_blk_context.apply(std::move(trx_blk_context));
   }

   /**
    *  This method is called from other threads. The controller_impl should outlive those threads.
    *  However, to avoid race conditions, it means that the behavior of this function should not change
    *  after controller_impl construction.

    *  This should not be an issue since the purpose of this function is to ensure all of the protocol features
    *  in the supplied vector are recognized by the software, and the set of recognized protocol features is
    *  determined at startup and cannot be changed without a restart.
    */
   void check_protocol_features( block_timestamp_type timestamp,
                                 const flat_set<digest_type>& currently_activated_protocol_features,
                                 const vector<digest_type>& new_protocol_features )
   {
      const auto& pfs = protocol_features.get_protocol_feature_set();

      // Track digests seen earlier in this activation list so duplicates fail here rather than
      // later in start_block (which only catches duplicates of preactivated features). A duplicate
      // that wasn't preactivated would otherwise re-run trigger_activation_handler and increment
      // num_new_protocol_features_activated twice, diverging side effects from a legitimate block.
      flat_set<digest_type> seen_in_this_activation;
      seen_in_this_activation.reserve( new_protocol_features.size() );

      for( auto itr = new_protocol_features.begin(); itr != new_protocol_features.end(); ++itr ) {
         const auto& f = *itr;

         auto status = pfs.is_recognized( f, timestamp );
         switch( status ) {
            case protocol_feature_set::recognized_t::unrecognized:
               SYS_THROW( protocol_feature_exception,
                          "protocol feature with digest '{}' is unrecognized", f );
            break;
            case protocol_feature_set::recognized_t::disabled:
               SYS_THROW( protocol_feature_exception,
                          "protocol feature with digest '{}' is disabled", f );
            break;
            case protocol_feature_set::recognized_t::too_early:
               SYS_THROW( protocol_feature_exception,
                          "{} is too early for the earliest allowed activation time of the protocol feature with digest '{}'",
                          timestamp, f );
            break;
            case protocol_feature_set::recognized_t::ready:
            break;
            default:
               SYS_THROW( protocol_feature_exception, "unexpected recognized_t status" );
            break;
         }

         SYS_ASSERT( currently_activated_protocol_features.find( f ) == currently_activated_protocol_features.end(),
                     protocol_feature_exception,
                     "protocol feature with digest '{}' has already been activated", f
         );

         SYS_ASSERT( seen_in_this_activation.insert( f ).second, protocol_feature_exception,
                     "protocol feature with digest '{}' appears more than once in the activation list", f
         );

         auto dependency_checker = [&currently_activated_protocol_features, &new_protocol_features, &itr]
                                   ( const digest_type& f ) -> bool
         {
            if( currently_activated_protocol_features.find( f ) != currently_activated_protocol_features.end() )
               return true;

            return (std::find( new_protocol_features.begin(), itr, f ) != itr);
         };

         SYS_ASSERT( pfs.validate_dependencies( f, dependency_checker ), protocol_feature_exception,
                     "not all dependencies of protocol feature with digest '{}' have been activated", f
         );
      }
   }

   void report_block_header_diff( const block_header& b, const block_header& ab ) {

#define SYS_REPORT(DESC,A,B) \
      if( A != B ) {                                                    \
         elog("{}: {} != {}", DESC, A, B); \
      }

      SYS_REPORT( "timestamp", b.timestamp, ab.timestamp )
      SYS_REPORT( "producer", b.producer, ab.producer )
      SYS_REPORT( "previous", b.previous, ab.previous )
      SYS_REPORT( "transaction_mroot", b.transaction_mroot, ab.transaction_mroot )
      SYS_REPORT( "finality_mroot", b.finality_mroot, ab.finality_mroot )
      SYS_REPORT( "qc_claim", fc::json::to_log_string(b.qc_claim), fc::json::to_log_string(ab.qc_claim) )
      SYS_REPORT( "new_finalizer_policy_diff", fc::json::to_log_string(b.new_finalizer_policy_diff), fc::json::to_log_string(ab.new_finalizer_policy_diff) )
      SYS_REPORT( "new_proposer_policy_diff", fc::json::to_log_string(b.new_proposer_policy_diff), fc::json::to_log_string(ab.new_proposer_policy_diff) )
      SYS_REPORT( "header_extensions", fc::json::to_log_string(b.header_extensions), fc::json::to_log_string(ab.header_extensions) )

#undef SYS_REPORT
   }

   static qc_data_t extract_qc_data(const signed_block_ptr& b) {
      // qc_claim is now a direct header field, always present
      return qc_data_t{ b->qc, b->qc_claim };
   }

   controller::apply_blocks_result_t::status_t apply_block( const block_state_ptr& bsp, controller::block_status s,
                                                            const trx_meta_cache_lookup& trx_lookup ) {
      try {
         try {
            if (should_terminate()) {
               shutdown();
               return controller::apply_blocks_result_t::status_t::incomplete;
            }
            if (should_pause()) {
               return controller::apply_blocks_result_t::status_t::paused;
            }

            auto start = fc::time_point::now(); // want to report total time of applying a block

            applying_block = true;
            auto apply = fc::make_scoped_exit([&](){ applying_block = false; });

            const signed_block_ptr& b = bsp->block;
            fc::scoped_set_value prod_light_validation(trusted_producer_light_validation, is_trusted_producer(b->producer));

            const bool already_valid = bsp->is_valid();
            if (!already_valid || replaying) {
               // Only emit accepted_block_header if we have not already emitted it. If already valid then we emitted
               // it before it was validated. Maintain behavior that we emit accepte_block_header on replay.
               emit( accepted_block_header, std::tie(bsp->block, bsp->id()), __FILE__, __LINE__ );
            }
            if (!already_valid && !replaying) {
               // Only need to consider voting if not already validated, if already validated then we have already voted
               consider_voting(bsp, use_thread_pool_t::yes);
            }

            const auto& new_protocol_feature_activations = bsp->get_new_protocol_feature_activations();
            const auto& producer_block_id = bsp->id();

            start_block( b->timestamp, new_protocol_feature_activations, s, producer_block_id, fc::time_point::maximum() );
            assert(pending); // created by start_block

            pending->_block_report.start_time = start;

            // validated in accept_block()
            std::get<building_block>(pending->_block_stage).trx_mroot_or_receipt_digests() = b->transaction_mroot;

            const bool existing_trxs_metas = !bsp->trxs_metas().empty();
            const bool pub_keys_recovered = bsp->is_pub_keys_recovered();
            const bool skip_auth_checks = self.skip_auth_check();
            std::vector<std::tuple<transaction_metadata_ptr, recover_keys_future>> trx_metas;
            bool use_bsp_cached = false;
            if( pub_keys_recovered || (skip_auth_checks && existing_trxs_metas) ) {
               use_bsp_cached = true;
            } else {
               trx_metas.reserve( b->transactions.size() );
               for( const auto& receipt : b->transactions ) {
                  const auto& pt = receipt.trx;
                  transaction_metadata_ptr trx_meta_ptr = trx_lookup ? trx_lookup( pt.id() ) : transaction_metadata_ptr{};
                  if( trx_meta_ptr && *trx_meta_ptr->packed_trx() != pt ) trx_meta_ptr = nullptr;
                  if( trx_meta_ptr && ( skip_auth_checks || !trx_meta_ptr->recovered_keys().empty() ) ) {
                     trx_metas.emplace_back( std::move( trx_meta_ptr ), recover_keys_future{} );
                  } else if( skip_auth_checks ) {
                     packed_transaction_ptr ptrx( b, &pt ); // alias signed_block_ptr
                     trx_metas.emplace_back(
                        transaction_metadata::create_no_recover_keys( std::move(ptrx), transaction_metadata::trx_type::input ),
                        recover_keys_future{} );
                  } else {
                     packed_transaction_ptr ptrx( b, &pt ); // alias signed_block_ptr
                     auto fut = transaction_metadata::start_recover_keys(
                        std::move( ptrx ), thread_pool.get_executor(), chain_id, fc::microseconds::maximum(),
                        transaction_metadata::trx_type::input  );
                     trx_metas.emplace_back( transaction_metadata_ptr{}, std::move( fut ) );
                  }
               }
            }

            transaction_trace_ptr trace;

            size_t packed_idx = 0;
            const auto& trx_receipts = std::get<building_block>(pending->_block_stage).pending_trx_receipts();
            for( const auto& receipt : b->transactions ) {
               auto num_pending_receipts = trx_receipts.size();
               const auto& trx_meta = (use_bsp_cached ? bsp->trxs_metas().at(packed_idx)
                                                      : (!!std::get<0>(trx_metas.at(packed_idx))
                                                            ? std::get<0>(trx_metas.at(packed_idx))
                                                            : std::get<1>(trx_metas.at(packed_idx)).get()));
               trace = push_transaction(trx_meta, fc::time_point::maximum(), fc::microseconds::maximum(),
                                        receipt.cpu_usage_us, true);
               ++packed_idx;

               bool transaction_failed = trace && trace->except;
               if( transaction_failed) {
                  if (trace->except->code() == interrupt_exception::code_value) {
                     ilog("Interrupt of trx id: {}", trace->id);
                  } else {
                     elog("{}", fc::json::to_log_string(*trace));
                  }
                  assert(trace->except_ptr); // always set together
                  std::rethrow_exception(trace->except_ptr);
               }

               SYS_ASSERT(trx_receipts.size() > 0, block_validate_exception,
                          "expected a receipt, block_num {}, block_id {}, receipt {}",
                          b->block_num(), producer_block_id, fc::json::to_log_string(receipt));
               SYS_ASSERT(trx_receipts.size() == num_pending_receipts + 1, block_validate_exception,
                          "expected receipt was not added, block_num {}, block_id {}, receipt {}",
                          b->block_num(), producer_block_id, fc::json::to_log_string(receipt));
               const transaction_receipt_header& r = trx_receipts.back();
               SYS_ASSERT(r == static_cast<const transaction_receipt_header&>(receipt), block_validate_exception,
                          "receipt does not match, {} != {}",
                          fc::json::to_log_string(r), fc::json::to_log_string(static_cast<const transaction_receipt_header&>(receipt)));
            }

            // assemble_block will mutate bsp by setting the valid structure
            assemble_block(true, extract_qc_data(b), bsp);

            // verify received finality_mroot in block header is the same as the actual one

            // For proper IF blocks that do not have an associated Finality Tree defined,
            // its finality_mroot is empty
            digest_type actual_finality_mroot;

            if (!bsp->core.is_genesis_block_num(bsp->core.latest_qc_claim().block_num)) {
               actual_finality_mroot = bsp->get_validation_mroot(bsp->core.latest_qc_claim().block_num);
            }

            SYS_ASSERT(bsp->finality_mroot() == actual_finality_mroot, block_validate_exception,
               "finality_mroot does not match, received finality_mroot: {} != actual_finality_mroot: {} for block {} {}",
               bsp->finality_mroot(), actual_finality_mroot, bsp->block_num(), bsp->id());

            auto& ab = std::get<assembled_block>(pending->_block_stage);

            if( producer_block_id != ab.id() ) {
               elog( "Validation block id does not match producer block id" );

               report_block_header_diff(*b, ab.header());

               // this implicitly asserts that all header fields (less the signature) are identical
               SYS_ASSERT(producer_block_id == ab.id(), block_validate_exception, "Block ID does not match, {} != {}",
                          producer_block_id, ab.id());
            }

            if( are_multiple_state_roots_supported() ) {
               validate_s_root_extensions_match(b->header_extensions, ab.header().header_extensions);
            }

            if( !use_bsp_cached ) {
               bsp->set_trxs_metas( ab.extract_trx_metas(), !skip_auth_checks );
            }
            // create completed_block with the existing block_state as we just verified it is the same as assembled_block
            pending->_block_stage = completed_block{ bsp };

            commit_block(s);

            return controller::apply_blocks_result_t::status_t::complete;
         } catch ( const std::bad_alloc& ) {
            throw;
         } catch ( const boost::interprocess::bad_alloc& ) {
            throw;
         } catch ( const fc::exception& e ) {
            if (e.code() != interrupt_exception::code_value)
               elog("{}", e.to_detail_string());
            abort_block();
            throw;
         } catch ( const std::exception& e ) {
            elog("{}", e.what());
            abort_block();
            throw;
         }
      } FC_CAPTURE_AND_RETHROW("")
   } /// apply_block


   // called from net threads and controller's thread pool
   void process_vote_message( uint32_t connection_id, const vote_message_ptr& vote ) {
      vote_processor.process_vote_message(connection_id, vote, async_aggregation);
   }

   bool is_block_missing_finalizer_votes(const block_handle& bh) const {
      if (my_finalizers.empty())
         return false;

      return bh.block() && my_finalizers.any_of_public_keys([&bh](const auto& k) {
         return bh.internal()->has_voted(k) == vote_status_t::not_voted;
      });
   }

   std::optional<finalizer_policy> active_finalizer_policy(const block_id_type& id) const {
      auto bsp = fork_db_.get_block(id);
      if (bsp)
         return *bsp->active_finalizer_policy;
      return {};
   }

   qc_vote_metrics_t vote_metrics(const block_id_type& id, const qc_t& qc) const {
      block_state_ptr bsp = fork_db_fetch_bsp_on_branch_by_num(id, qc.block_num);
      if (!bsp)
         return {};

      // Get voting metrics from QC
      auto result =  bsp->aggregating_qc.vote_metrics(qc);

      // Populate block related information
      result.voted_for_block_id        = bsp->id();
      result.voted_for_block_timestamp = bsp->timestamp();

      return result;
   }


   qc_vote_metrics_t::fin_auth_set_t missing_votes(const block_id_type& id, const qc_t& qc) const {
      block_state_ptr bsp = fork_db_fetch_bsp_on_branch_by_num(id, qc.block_num);
      if (!bsp)
         return {};
      return bsp->aggregating_qc.missing_votes(qc);
   }

   // thread safe
   void create_and_send_vote_msg(const block_state_ptr& bsp) {
      // Each finalizer configured on the node which is present in the active finalizer policy may create and sign a vote.
      my_finalizers.maybe_vote(bsp, [&](const my_finalizers_t::vote_t& vote) {
              const auto& [vote_msg, active_auth, pending_auth] = vote;
              // net plugin subscribed to this signal. it will broadcast the vote message on receiving the signal
              emit(voted_block,
                   vote_signal_params{uint32_t{0}, vote_result_t::success,
                                      std::cref(vote_msg), std::cref(active_auth), std::cref(pending_auth)},
                   __FILE__, __LINE__);

              // also aggregate our own vote into the aggregating_qc for this block, 0 connection_id indicates our own vote
              process_vote_message(0, vote_msg);
          });
   }

   // Verify basic proper_block invariants.
   // Called from net-threads. It is thread safe as signed_block is never modified after creation.
   // -----------------------------------------------------------------------------
   std::optional<qc_t> verify_basic_proper_block_invariants( const block_id_type& id, const signed_block_ptr& b,
                                                             const block_state& prev ) {
      SYS_ASSERT( b->block_extensions.empty(), invalid_block_extension, "No block extensions currently supported");

      const auto  new_qc_claim = b->qc_claim;
      const bool qc_present = b->qc.has_value();
      uint32_t block_num = b->block_num();

      if (!replaying && fc::logger::default_logger().is_enabled(fc::log_level::debug)) {
         fc::time_point now = fc::time_point::now();
         if (now - b->timestamp < fc::minutes(5) || (b->block_num() % 1000 == 0)) {
            dlog("received block: #{} {} {} {}, qc claim: {}, qc {}, previous: {}",
                 b->block_num(), b->timestamp, b->producer, id, new_qc_claim,
                 qc_present ? "present" : "not present", b->previous);
         }
      }

      // Use prev.core.latest_qc_claim() rather than prev.header.qc_claim: for every non-genesis
      // block they are equal by construction (finality_core::next sets latest_qc_claim from the
      // header's claim), but genesis intentionally differs (core is {1, false}, header is {0, false}).
      // The core is the authoritative source, so block 2 can validate cleanly with this reference.
      // Snapshot-loaded block_state enforces this invariant in block_state(snapshot).
      const qc_claim_t prev_qc_claim = prev.core.latest_qc_claim();

      // validate QC claim against previous block QC info

      // new claimed QC block number cannot be less than previous block's
      // claimed QC block number
      SYS_ASSERT( new_qc_claim.block_num >= prev_qc_claim.block_num, invalid_qc_claim,
                  "Block #{} claims a block_num ({}) less than the previous block's ({})",
                  block_num, new_qc_claim.block_num, prev_qc_claim.block_num );

      // new claimed QC block number cannot be greater than previous block number
      SYS_ASSERT( new_qc_claim.block_num <= prev.block_num(), invalid_qc_claim,
                  "Block #{} claims a block_num ({}) that is greater than the previous block number ({})",
                  block_num, new_qc_claim.block_num, prev.block_num() );

      if( new_qc_claim.block_num == prev_qc_claim.block_num ) {
         if( new_qc_claim.is_strong_qc == prev_qc_claim.is_strong_qc ) {
            // QC is redundant
            SYS_ASSERT( !qc_present, invalid_qc_claim,
                        "Block #{} should not provide a QC since its QC claim is the same as the previous block's",
                        block_num );

            // if previous block's header has the same claim, just return
            // (previous block already validated the claim)
            return {};
         }

         // new claimed QC must be stronger than previous if the claimed block number is the same
         SYS_ASSERT( new_qc_claim.is_strong_qc, invalid_qc_claim,
                     "claimed QC ({}) must be stricter than previous block's ({}) if block number is the same. Block number: {}",
                     new_qc_claim.is_strong_qc, prev_qc_claim.is_strong_qc, block_num );
      }

      // At this point, we are making a new claim in this block, so it must include a QC to justify this claim.
      SYS_ASSERT( qc_present, block_validate_exception,
                  "Block #{} is making a new finality claim, but doesn't include a qc to justify this claim", block_num );

      const auto& qc_proof = *b->qc;

      // Check QC information in header and block match
      SYS_ASSERT( qc_proof.block_num == new_qc_claim.block_num, block_validate_exception,
                  "Block #{}: Mismatch between qc.block_num ({}) and qc_claim.block_num ({})",
                  block_num, qc_proof.block_num, new_qc_claim.block_num );

      // Verify claimed strength is the same as in proof
      SYS_ASSERT( qc_proof.is_strong() == new_qc_claim.is_strong_qc, block_validate_exception,
                  "QC is_strong ({}) does not match qc_claim.is_strong_qc ({}). Block number: {}",
                  qc_proof.is_strong(), new_qc_claim.is_strong_qc, block_num );

      // `valid` structure can be modified while this function is running on net thread.
      // Use is_valid() instead. It uses atomic `validated` and when it is true, `valid`
      // has been constructed.
      if (prev.is_valid()) {
         assert(prev.valid);

         // compute finality mroot using previous block state and new qc claim
         auto        computed_finality_mroot = prev.get_finality_mroot_claim(new_qc_claim);
         const auto& supplied_finality_mroot  = b->finality_mroot;
         SYS_ASSERT( computed_finality_mroot == supplied_finality_mroot, block_validate_exception,
                     "computed finality mroot ({}) does not match supplied finality mroot {} by header. Block number: {}, block id: {}",
                     computed_finality_mroot, supplied_finality_mroot, block_num, id );
      }

      return std::optional{qc_proof};
   }

   // verify basic_block invariants
   std::optional<qc_t> verify_basic_block_invariants(const block_id_type& id, const signed_block_ptr& b, const block_state& prev) {
      return verify_basic_proper_block_invariants(id, b, prev);
   }

   /// When make_block_state checks the block's producer signatures.
   enum class signee_check_t {
      now,     ///< as it builds the block state
      deferred ///< later, by block_state::verify_signee, before the block enters the fork database (staged blocks)
   };

   /// Checks the transaction merkle root and builds the block state, which checks the protocol features and, unless
   /// `signee` defers it, the producer signatures. Thread safe.
   block_state_ptr make_block_state( const block_id_type& id, const signed_block_ptr& b, const block_state& prev,
                                     fc::time_point received_time, signee_check_t signee ) {
      auto trx_mroot = calculate_trx_merkle( b->transactions );
      SYS_ASSERT( b->transaction_mroot == trx_mroot,
                  block_validate_exception,
                  "invalid block transaction merkle root {} != {}", b->transaction_mroot, trx_mroot );

      const bool skip_validate_signee = signee == signee_check_t::deferred;
      auto bsp = std::make_shared<block_state>(
            prev,
            b,
            protocol_features.get_protocol_feature_set(),
            [this]( block_timestamp_type timestamp,
                    const flat_set<digest_type>& cur_features,
                    const vector<digest_type>& new_features )
            { check_protocol_features( timestamp, cur_features, new_features ); },
            skip_validate_signee,
            prev.make_block_ref()
      );

      SYS_ASSERT( id == bsp->id(), block_validate_exception,
                  "provided id {} does not match block id {}", id, bsp->id() );

      bsp->received_time = received_time;
      return bsp;
   }

   /// Adds a block whose QC has been checked to the fork database, after recording its QC as received and
   /// considering voting on it. Thread safe.
   fork_db_add_t add_checked_block( const block_state_ptr& bsp ) {
      integrate_received_qc_to_block(bsp); // Save the received QC as soon as possible, no matter whether the block itself is valid or not

      if (async_voting == async_t::yes) {
         boost::asio::post(thread_pool.get_executor(), [this, bsp=bsp]() {
            try {
               consider_voting(bsp, use_thread_pool_t::no);
            } FC_LOG_AND_DROP()
         });
      } else {
         consider_voting(bsp, use_thread_pool_t::no);
      }

      fork_db_add_t add_result = fork_db_.add(bsp, ignore_duplicate_t::yes);
      // When the fork database already holds this block id, bsp is a second copy that it did not keep; the call that
      // added the kept copy notifies the vote processor.
      if (add_result != fork_db_add_t::duplicate)
         vote_processor.notify_new_block(bsp, async_aggregation);
      return add_result;
   }

   // thread safe, expected to be called from thread other than the main thread
   // tuple<bool best_head, block_handle new_block_handle>
   controller::accepted_block_result create_block_state_i( const block_id_type& id, const signed_block_ptr& b, const block_state& prev,
                                                           fc::time_point received_time ) {
      std::optional<qc_t> qc = verify_basic_block_invariants(id, b, prev);
      fc::log_and_drop_future<void> verify_qc_future;
      if (qc) {
         verify_qc_future = fc::post_async_task(thread_pool.get_executor(), [&qc, &prev] {
            // do both signature verification and basic checks in the async task
            prev.verify_qc(*qc);
         });
      }

      auto bsp = make_block_state(id, b, prev, received_time, signee_check_t::now);

      assert(!!qc == verify_qc_future.valid());
      if (qc) {
         verify_qc_future.get();
      }

      fork_db_add_t add_result = add_checked_block(bsp);
      return controller::accepted_block_result{add_result, block_handle{std::move(bsp)}};
   }

   /// Whether a block with `timestamp` is old enough to be staged now (conf.qc_batch.min_block_age).
   bool is_old_enough_to_stage( block_timestamp_type timestamp ) const {
      return fc::time_point::now() - timestamp.to_time_point() >= conf.qc_batch.min_block_age;
   }

   /// Staged blocks whose QCs are checked together: a batch's worth.
   size_t staged_chunk_size() const { return conf.qc_batch.max_batch_size; }

   /// Most chunks checked at once: qc_batch_config::chunks_checking_per_worker for each QC worker.
   size_t max_chunks_checking() const {
      return qc_batch_config::chunks_checking_per_worker * qc_batch_config::workers_for(conf.chain_thread_pool_size);
   }

   /// The last block staged, in a chunk being checked or after them; null if none.
   block_state_ptr last_staged() const {
      if (!staged.empty())
         return staged.back().bsp;
      return checking.empty() ? block_state_ptr{} : checking.back().blocks.back().bsp;
   }

   /// Staged block `id`, in a chunk being checked or after them; null if not staged.
   block_state_ptr find_staged( const block_id_type& id ) const {
      auto in = [&id](const std::vector<staged_block_t>& blocks) -> block_state_ptr {
         for (const staged_block_t& s : blocks) {
            if (s.bsp->id() == id)
               return s.bsp;
         }
         return {};
      };
      if (block_state_ptr bsp = in(staged))
         return bsp;
      for (const checking_chunk_t& chunk : checking) {
         if (block_state_ptr bsp = in(chunk.blocks))
            return bsp;
      }
      return {};
   }

   /// Stages a block: checks and builds it as create_block_state_i does, but for its QC signature and its producer
   /// signatures, and holds it out of the fork database. Once a chunk is staged, its QCs and producer signatures start
   /// being checked. The chunks whose checks have finished are added, oldest first, waiting for the oldest while more
   /// than max_chunks_checking() are checked. Requires staged_mtx.
   /// @return fork_db_add_t::staged, also for a block staged already, or the outcome of a block in the fork database
   ///         already or that does not link
   controller::accepted_block_result stage_block( const block_id_type& id, const signed_block_ptr& b,
                                                  fc::time_point received_time ) {
      if (auto bsp = fork_db_.get_block(id, include_root_t::yes))
         return controller::accepted_block_result{.add_result = fork_db_add_t::duplicate, .block{block_handle{std::move(bsp)}}};
      if (block_state_ptr bsp = find_staged(id)) // staged already: not added yet, its checks not finished
         return controller::accepted_block_result{.add_result = fork_db_add_t::staged, .block{block_handle{std::move(bsp)}}};
      // the staged blocks form one chain: a block that does not extend it goes after them
      block_state_ptr prev = last_staged();
      if (prev && prev->id() != b->previous) {
         commit_staged();
         prev.reset();
      }
      if (!prev)
         prev = fork_db_.get_block(b->previous, include_root_t::yes);
      if (!prev) // unlinkable
         return controller::accepted_block_result{.add_result = fork_db_add_t::failure, .block{}};

      std::optional<qc_batch_verifier::qc_check_t> check;
      if (std::optional<qc_t> qc = verify_basic_block_invariants(id, b, *prev)) {
         finalizer_policies_t policies = prev->get_finalizer_policies(qc->block_num); // policies at the claimed block
         qc->verify_basic(policies);
         check.emplace(qc_batch_verifier::qc_check_t{.qc = std::move(*qc), .policies = std::move(policies)});
      }
      // recovering the producer keys is most of the cost of accepting a block: deferred to the chunk's checks, it
      // runs on the thread pool, in parallel with other chunks, instead of in the caller (net_plugin's one dispatcher
      // strand)
      block_state_ptr bsp = make_block_state(id, b, *prev, received_time, signee_check_t::deferred);
      staged.push_back(staged_block_t{.bsp = bsp, .prev = prev, .check = std::move(check)});
      if (staged.size() >= staged_chunk_size())
         checking.push_back(start_checking(std::exchange(staged, {})));
      while (!checking.empty() && (checking.size() > max_chunks_checking() || is_checked(checking.front())))
         add_checked_chunk(take_checking());
      return controller::accepted_block_result{.add_result = fork_db_add_t::staged, .block{block_handle{std::move(bsp)}}};
   }

   /// Starts checking the producer signatures and the QCs of `blocks` on the thread pool.
   checking_chunk_t start_checking( std::vector<staged_block_t> blocks ) {
      checking_chunk_t chunk{.blocks = std::move(blocks), .check_block = {}, .verdict = {}, .signee_verdict = {}};
      std::vector<qc_batch_verifier::qc_check_t> checks;
      std::vector<std::pair<block_state_ptr, block_state_ptr>> signees; // block and the one before; the task owns them,
                                                                          // see drop_staged()
      signees.reserve(chunk.blocks.size());
      for (size_t i = 0; i < chunk.blocks.size(); ++i) {
         staged_block_t& s = chunk.blocks[i];
         if (s.check) {
            checks.push_back(std::move(*s.check));
            chunk.check_block.push_back(i);
         }
         signees.emplace_back(s.bsp, s.prev);
      }
      // one task for the chunk's signatures, posted first: it is short beside the QC checks it queues ahead of
      chunk.signee_verdict = fc::post_async_task(thread_pool.get_executor(),
                                                 [signees = std::move(signees)]() -> std::optional<signee_failure_t> {
         for (size_t i = 0; i < signees.size(); ++i) {
            try {
               signees[i].first->verify_signee(*signees[i].second);
            } catch (...) {
               return signee_failure_t{.block = i, .error = std::current_exception()};
            }
         }
         return std::nullopt;
      });
      chunk.verdict = qc_verifier.start(std::move(checks));
      return chunk;
   }

   /// Whether the checks of `chunk` have all finished.
   static bool is_checked( const checking_chunk_t& chunk ) {
      auto ready = [](const auto& verdict) {
         return verdict.wait_for(std::chrono::seconds(0)) == std::future_status::ready;
      };
      return ready(chunk.signee_verdict) && ready(chunk.verdict);
   }

   /// The oldest chunk being checked, which stops being held. Requires staged_mtx.
   checking_chunk_t take_checking() {
      checking_chunk_t chunk = std::move(checking.front());
      checking.pop_front();
      return chunk;
   }

   /// Waits for the checks of `chunk`, the oldest, and adds its blocks to the fork database in order, up to the first
   /// whose producer signatures or QC failed; that block, the rest of the chunk and every block staged after it are
   /// dropped, and what the signature check threw (wrong_signing_key, ...) or invalid_qc_signature is thrown. A block
   /// failing both is laid to its signatures. Requires staged_mtx.
   /// @return the most consequential add result (a fork switch, else a new head) and the last block added
   controller::accepted_block_result add_checked_chunk( checking_chunk_t chunk ) {
      std::optional<size_t>           failed_qc;
      std::optional<signee_failure_t> failed_signee;
      try {
         failed_signee = chunk.signee_verdict.get();
         failed_qc     = chunk.verdict.get();
      } catch (...) {
         drop_staged(); // they build on the chunk, which is dropped
         throw;
      }
      const size_t signee_failed_at = failed_signee ? failed_signee->block : chunk.blocks.size();
      const size_t qc_failed_at     = failed_qc ? chunk.check_block[*failed_qc] : chunk.blocks.size();
      const size_t added            = std::min(signee_failed_at, qc_failed_at);

      fork_db_add_t result = fork_db_add_t::duplicate;
      try {
         for (size_t i = 0; i < added; ++i)
            result = more_consequential(result, add_checked_block(chunk.blocks[i].bsp));
      } catch (...) {
         drop_staged(); // they build on the chunk, which was not all added
         throw;
      }
      if (added < chunk.blocks.size()) {
         const size_t dropped = chunk.blocks.size() - added - 1 + drop_staged();
         const block_state_ptr& bad = chunk.blocks[added].bsp;
         if (added == signee_failed_at) {
            try {
               std::rethrow_exception(failed_signee->error);
            } catch (fc::exception& e) { // anything else propagates as thrown
               const std::string failure = fmt::format(
                  "producer signatures of staged block {} {} failed their check; dropped it and the {} blocks staged "
                  "after it", bad->block_num(), bad->id(), dropped);
               // to_string() of what is thrown shows only the check's own message, which names no block
               wlog("{}: {}", failure, e.to_string());
               FC_RETHROW_EXCEPTION( e, warn, "{}", failure );
            }
         }
         SYS_THROW( invalid_qc_signature,
                    "QC of staged block {} {} failed its signature check; dropped it and the {} blocks staged after it",
                    bad->block_num(), bad->id(), dropped );
      }
      return controller::accepted_block_result{.add_result = result, .block{block_handle{chunk.blocks.back().bsp}}};
   }

   /// Drops every staged block, whatever its checks. Requires staged_mtx. @return the number dropped
   size_t drop_staged() {
      size_t dropped = staged.size();
      for (const checking_chunk_t& chunk : checking)
         dropped += chunk.blocks.size();
      staged.clear();
      checking.clear(); // their checks finish on the pool unheeded
      return dropped;
   }

   /// Of two add results, the one that matters more to the caller: a fork switch, then a new head.
   static fork_db_add_t more_consequential( fork_db_add_t a, fork_db_add_t b ) {
      if (a == fork_db_add_t::fork_switch || b == fork_db_add_t::fork_switch)
         return fork_db_add_t::fork_switch;
      if (a == fork_db_add_t::appended_to_head || b == fork_db_add_t::appended_to_head)
         return fork_db_add_t::appended_to_head;
      return a == fork_db_add_t::duplicate ? b : a;
   }

   /// Adds every staged block: the chunks being checked, then the blocks staged after them, checked now. A failed QC or
   /// producer signature throws as add_checked_chunk() does. Requires staged_mtx.
   /// @return the most consequential add result and the last block added; duplicate with no block if none was staged
   controller::accepted_block_result commit_staged() {
      fork_db_add_t               result = fork_db_add_t::duplicate;
      std::optional<block_handle> last;
      auto add = [&](checking_chunk_t chunk) {
         controller::accepted_block_result r = add_checked_chunk(std::move(chunk));
         result = more_consequential(result, r.add_result);
         last   = std::move(r.block);
      };
      while (!checking.empty())
         add(take_checking());
      if (!staged.empty())
         add(start_checking(std::exchange(staged, {})));
      return controller::accepted_block_result{.add_result = result, .block = std::move(last)};
   }

   // thread safe, expected to be called from thread other than the main thread
   controller::accepted_block_result create_block_handle( const block_id_type& id, const signed_block_ptr& b,
                                                          fc::time_point received_time, bool stage ) {
      SYS_ASSERT( b, block_validate_exception, "null block" );

      std::lock_guard g( staged_mtx );
      if (stage && is_old_enough_to_stage(b->timestamp))
         return stage_block( id, b, received_time );
      // The staged blocks go first, checked and added. If one fails, this throws for the block being accepted: its
      // caller stages blocks of one sender at a time (net_plugin commits on a change of sender).
      controller::accepted_block_result committed = commit_staged();

      if (auto bsp = fork_db_.get_block(id, include_root_t::yes)) {
         if (committed.block && committed.block->id() == id) // staged, and added just now
            return committed;
         return controller::accepted_block_result{.add_result = fork_db_add_t::duplicate, .block{std::optional<block_handle>{std::move(bsp)}}};
      }
      // previous not found, means it is unlinkable
      auto prev = fork_db_.get_block( b->previous, include_root_t::yes );
      if( !prev )
         return controller::accepted_block_result{.add_result = fork_db_add_t::failure, .block{}};

      return create_block_state_i( id, b, *prev, received_time );
   }

   // thread safe, QC already verified by verify_proper_block_exts
   void integrate_received_qc_to_block(const block_state_ptr& bsp_in) {
      // extract QC from block
      assert(bsp_in->block);
      if (!bsp_in->block->qc)
         return;

      const qc_t& received_qc = *bsp_in->block->qc;

      block_state_ptr claimed_bsp = fork_db_fetch_bsp_on_branch_by_num( bsp_in->previous(), received_qc.block_num );
      if( !claimed_bsp ) {
         dlog("block state of claimed qc not found in fork_db, qc: {} for block {} {}, previous {}",
              received_qc.to_qc_claim(), bsp_in->block_num(), bsp_in->id(), bsp_in->previous());
         return;
      }

      // Don't save the QC from block if the claimed block has a better or same received_qc
      if (claimed_bsp->set_received_qc(received_qc)) {
         dlog("set received qc: {} into claimed block {} {}",
               received_qc.to_qc_claim(), claimed_bsp->block_num(), claimed_bsp->id());
      } else {
         dlog("qc not better, claimed->received: {} {}, strong={}, received: {}, for block {} {}",
              claimed_bsp->block_num(), claimed_bsp->id(),
              !received_qc.is_weak(), // use is_weak() to avoid mutex on received_qc_is_strong()
              received_qc.to_qc_claim(), bsp_in->block_num(), bsp_in->id());
      }

      if (received_qc.is_strong()) {
         // Update finalizer safety information based on vote evidence
         my_finalizers.maybe_update_fsi(claimed_bsp, received_qc);
      }
   }

   enum class use_thread_pool_t { no, yes };
   // thread safe
   void consider_voting(const block_state_ptr& bsp, use_thread_pool_t use_thread_pool) {
      // 1. Get the `core.latest_qc_claim().block_num` for the block you are considering to vote on and use that to find the actual block ID
      //    of the ancestor block that has that block number.
      // 2. If that block ID is for a non validated block, then do not vote for that block.
      // 3. Otherwise, consider voting for that block according to the decide_vote rules.

      if (!my_finalizers.empty() && bsp->core.latest_qc_claim().block_num > 0) {
         if (bsp->is_recent() || testing_allow_voting) {
            if (use_thread_pool == use_thread_pool_t::yes && async_voting == async_t::yes) {
               boost::asio::post(thread_pool.get_executor(), [this, bsp=bsp]() {
                  const auto& latest_qc_claim__block_ref = bsp->core.get_block_reference(bsp->core.latest_qc_claim().block_num);
                  if (fork_db_validated_block_exists(bsp->previous(), latest_qc_claim__block_ref.block_id)) {
                     create_and_send_vote_msg(bsp);
                  }
               });
            } else {
               // bsp can be used directly instead of copy needed for post
               const auto& latest_qc_claim__block_ref = bsp->core.get_block_reference(bsp->core.latest_qc_claim().block_num);
               if (fork_db_validated_block_exists(bsp->previous(), latest_qc_claim__block_ref.block_id)) {
                  create_and_send_vote_msg(bsp);
               }
            }
         }
      }
   }

   void replay_irreversible_block( const signed_block_ptr& b ) {
      validate_db_available_size();

      assert(!pending); // should not be pending block

      try {
         SYS_ASSERT( b, block_validate_exception, "trying to replay an empty block" );

         const bool skip_validate_signee = !conf.force_all_checks;
         validator_t validator = [this](block_timestamp_type timestamp, const flat_set<digest_type>& cur_features,
                                        const vector<digest_type>& new_features) {
            check_protocol_features(timestamp, cur_features, new_features);
         };

         std::optional<qc_t> qc = verify_basic_block_invariants({}, b, *chain_head.internal());

         // do basic checks always (excluding signature verification)
         if (qc) {
            chain_head.internal()->verify_qc_basic(*qc);

            if (conf.force_all_checks) {
               // verify signatures only if `conf.force_all_checks`
               chain_head.internal()->verify_qc_signatures(*qc);
            }
         }

         auto bsp = std::make_shared<block_state>(*chain_head.internal(), b, protocol_features.get_protocol_feature_set(), validator, skip_validate_signee, chain_head.internal()->make_block_ref());

         if (apply_block(bsp, controller::block_status::irreversible, trx_meta_cache_lookup{}) == controller::apply_blocks_result_t::status_t::complete) {
            // On replay, log_irreversible is not called and so no irreversible_block signal is emitted.
            // So emit it explicitly here.
            emit( irreversible_block, std::tie(bsp->block, bsp->id()), __FILE__, __LINE__ );

            if (!skip_db_sessions(controller::block_status::irreversible)) {
               db.commit(bsp->block_num());   // drives the dedup participant's commit (revision == block num)
            }
         }

      } FC_LOG_AND_RETHROW( )
   }

   controller::apply_blocks_result_t apply_blocks(const forked_callback_t& cb, const trx_meta_cache_lookup& trx_lookup,
                                                  fc::time_point deadline) {
      // clear interrupt request on exit, interrupted or not, so it does not carry over to the next call
      auto clear_interrupt = fc::make_scoped_exit([this]() { apply_block_interrupt_requested = false; });
      fc::scoped_set_value set_deadline(apply_deadline, deadline);
      try {
         if( !irreversible_mode() ) {
            return maybe_apply_blocks( cb, trx_lookup );
         }

         auto result = log_irreversible();
         return result;
      } catch (fc::exception& e) {
         if (e.code() != interrupt_exception::code_value) {
            wlog("{}", e.to_detail_string());
            FC_RETHROW_EXCEPTION(e, warn, "rethrow");
         }
         throw;
      } catch (...) {
         try { throw; } FC_LOG_AND_RETHROW()
      }
   }

   controller::apply_blocks_result_t maybe_apply_blocks( const forked_callback_t& forked_cb, const trx_meta_cache_lookup& trx_lookup )
   {
      controller::apply_blocks_result_t result;
      auto new_head = fork_db_.head(); // use best head
      if (!new_head)
         return result;// nothing to do, fork_db at root
      auto [new_head_branch, old_head_branch] = fork_db_.fetch_branch_from( new_head->id(), chain_head.id() );

      bool switch_fork = !old_head_branch.empty();
      if( switch_fork ) {
         // checked before the current branch is popped, so an interrupt requested already, or a deadline already
         // passed, leaves the head in place
         if (apply_block_interrupt_requested || fc::time_point::now() >= apply_deadline)
            SYS_THROW(interrupt_exception, "interrupt before switching forks from {} to {}",
                      chain_head.id(), new_head->id());
         auto head_fork_comp_str = log_fork_comparison(*chain_head.internal());
         ilog("switching forks from {} (block number {} {}) {} to {} (block number {} {}) {}",
              chain_head.id(), chain_head.block_num(), chain_head.producer(), head_fork_comp_str,
              new_head->id(), new_head->block_num(), new_head->producer(),
              log_fork_comparison(*new_head));
         if (chain_head.block_num() == new_head->block_num() && chain_head.producer() == new_head->producer()) {
            wlog("{} double produced block {}", new_head->producer(), new_head->block_num());
         }

         // not possible to log transaction specific info when switching forks
         if (auto dm_logger = get_deep_mind_logger(false)) {
            dm_logger->on_switch_forks(chain_head.id(), new_head->id());
         }

         for( auto itr = old_head_branch.begin(); itr != old_head_branch.end(); ++itr ) {
            pop_block();
         }
         SYS_ASSERT( chain_head.id() == old_head_branch.back()->header.previous, fork_database_exception,
                     "loss of sync between fork_db and chainbase during fork switch" ); // _should_ never fail

         if( forked_cb ) {
            // forked_branch is in reverse order, maintain execution order
            for( auto ritr = old_head_branch.rbegin(), rend = old_head_branch.rend(); ritr != rend; ++ritr ) {
               const auto& bsptr = *ritr;
               for( auto itr = bsptr->trxs_metas().begin(), end = bsptr->trxs_metas().end(); itr != end; ++itr ) {
                  forked_cb(*itr);
               }
            }
         }
      } else if (!new_head_branch.empty()) {
         if (fc::time_point::now() - new_head->timestamp() < fc::minutes(5)) {
            dlog("applying {} fork db blocks from {}:{} to {}:{}",
                 new_head_branch.size(), (*new_head_branch.rbegin())->block_num(), (*new_head_branch.rbegin())->id(),
                 new_head->block_num(), new_head->id());
         }
      }

      const auto start_apply_blocks_loop = fc::time_point::now();
      for( auto ritr = new_head_branch.rbegin(); ritr != new_head_branch.rend(); ++ritr ) {
         auto except = std::exception_ptr{};
         const auto& bsp = *ritr;
         try {
            controller::apply_blocks_result_t::status_t r =
               apply_block( bsp, bsp->is_valid() ? controller::block_status::validated
                                                 : controller::block_status::complete, trx_lookup );
            if (r == controller::apply_blocks_result_t::status_t::complete)
               ++result.num_blocks_applied;

            if (!switch_fork) {
               if (check_shutdown()) {
                  shutdown();
                  result.status = controller::apply_blocks_result_t::status_t::incomplete; // doesn't really matter since we are shutting down
                  break;
               }
               if (r == controller::apply_blocks_result_t::status_t::complete) {
                  // Break every ~500ms to allow other tasks (e.g. get_info, SHiP) opportunity to run. User expected
                  // to call apply_blocks again if this returns incomplete.
                  const bool more_blocks_to_process = ritr + 1 != new_head_branch.rend();
                  if (!replaying && more_blocks_to_process && fc::time_point::now() - start_apply_blocks_loop > fc::milliseconds(500)) {
                     result.status = controller::apply_blocks_result_t::status_t::incomplete;
                     break;
                  }
               }
            }
            if (r != controller::apply_blocks_result_t::status_t::complete) {
               break;
            }
         } catch ( const std::bad_alloc& ) {
            throw;
         } catch ( const boost::interprocess::bad_alloc& ) {
            throw;
         } catch (const fc::exception& e) {
            if (e.code() == interrupt_exception::code_value) {
               // do not want to remove block from fork_db if interrupted
               ilog("interrupt while applying block {} : {}", bsp->block_num(), bsp->id());
               throw;
            } else {
               elog("exception thrown while applying block {} : {}, previous {}, error: {}",
                    bsp->block_num(), bsp->id(), bsp->previous(), e.to_detail_string());
            }
            except = std::current_exception();
         } catch (const std::exception& e) {
            elog("exception thrown while applying block {} : {}, previous {}, error: {}",
                 bsp->block_num(), bsp->id(), bsp->previous(), e.what());
            except = std::current_exception();
         }

         if( except ) {
            // ritr currently points to the block that threw
            // Remove the block that threw and all forks built off it.
            fork_db_.remove( (*ritr)->id() );

            if (switch_fork) {
               // pop all blocks from the bad fork, discarding their transactions
               // ritr base is a forward itr to the last block successfully applied
               auto applied_itr = ritr.base();
               for( auto itr = applied_itr; itr != new_head_branch.end(); ++itr ) {
                  pop_block();
               }
               SYS_ASSERT( chain_head.id() == old_head_branch.back()->header.previous, fork_database_exception,
                           "loss of sync between fork_db and chainbase during fork switch reversal" ); // _should_ never fail

               // re-apply good blocks
               fc::scoped_set_value restoring(restoring_branch, true);
               for( auto ritr = old_head_branch.rbegin(); ritr != old_head_branch.rend(); ++ritr ) {
                  apply_block( *ritr, controller::block_status::validated /* we previously validated these blocks*/, trx_lookup );
               }
            }
            std::rethrow_exception(except);
         } // end if exception
      } /// end for each block in branch

      if (switch_fork && fc::logger::default_logger().is_enabled(fc::log_level::info)) {
         auto get_ids = [&](auto& container)->std::string {
            std::string ids;
            for(auto ritr = container.rbegin(), e = container.rend(); ritr != e; ++ritr) {
               ids += std::to_string((*ritr)->block_num()) + ":" + (*ritr)->id().str() + ",";
            }
            if (!ids.empty()) ids.resize(ids.size()-1);
            return ids;
         };
         ilog("successfully switched fork to new head {}, removed {{}}, applied {{}}",
              new_head->id(), get_ids(old_head_branch), get_ids(new_head_branch));
      }

      // irreversible can change even if block not applied to head, integrated qc can move LIB
      log_irreversible();

      return result;
   }

   deque<transaction_metadata_ptr> abort_block() {
      // clear interrupt request, since block is aborting
      apply_block_interrupt_requested = false;
      deque<transaction_metadata_ptr> applied_trxs;
      if( pending ) {
         applied_trxs = pending->extract_trx_metas();
         pending.reset();   // destroying the unpushed block session drives the dedup participant's undo
         protocol_features.popped_blocks_to( chain_head.block_num() );
      }
      return applied_trxs;
   }

   void interrupt_transaction(controller::interrupt_t interrupt) {
      // Do not interrupt during replay. ctrl-c during replay is handled at block boundaries.
      // Interrupt both speculative trxs and trxs while applying a block.
      // This is to allow killing a long-running transaction in a block being validated during apply block.
      // This also allows killing a trx when a block is received to prioritize block validation.
      if (!replaying) {
         const bool apply_block_interrupt = interrupt == controller::interrupt_t::all_trx ||
                                            interrupt == controller::interrupt_t::apply_block_trx;
         // Set before the timer is interrupted, for a block trx that starts its timer after this point: an interrupt
         // between block trxs, or before the block application starts, is not lost.
         if (apply_block_interrupt)
            apply_block_interrupt_requested = true;
         if (applying_block) {
            if (apply_block_interrupt || interrupt == controller::interrupt_t::running_trx) {
               dlog("Interrupting apply block trx...");
               main_thread_timer.interrupt_timer();
            }
         } else {
            if (interrupt == controller::interrupt_t::all_trx ||
                interrupt == controller::interrupt_t::speculative_block_trx ||
                interrupt == controller::interrupt_t::running_trx) {
               dlog("Interrupting speculative block trx...");
               main_thread_timer.interrupt_timer();
            }
         }
      }
   }

   // @param if_active true if instant finality is active
   static checksum256_type calc_merkle( deque<digest_type>&& digests ) {
      return calculate_merkle( digests );
   }

   static checksum256_type calculate_trx_merkle( const deque<transaction_receipt>& trxs) {
      deque<digest_type> trx_digests;
      for( const auto& a : trxs ) {
         trx_digests.emplace_back( a.digest() );
      }

      return calc_merkle(std::move(trx_digests));
   }

   void update_producers_authority() {
      auto& bb = std::get<building_block>(pending->_block_stage);
      const auto& producers = bb.active_producers().producers;

      auto update_permission = [&](auto& permission, auto threshold) {
         auto auth = authority(threshold, {}, {});
         for (auto& p : producers) {
            auth.accounts.push_back({
               {p.producer_name, sysio::chain::config::active_name},
               1
            });
         }
         // Schedule order is production order, not the ascending order validate() requires of an
         // authority; snapshot load rejects an unsorted one.
         auth.sort_fields();

         if (permission.auth != auth) {
            db.modify(permission, [&](auto& po) { po.auth = auth; });
         }
      };

      uint32_t num_producers       = producers.size();
      auto     calculate_threshold = [=](uint32_t numerator, uint32_t denominator) {
         return ((num_producers * numerator) / denominator) + 1;
      };

      update_permission(authorization.get_permission({config::producers_account_name, sysio::chain::config::active_name}),
                        calculate_threshold(2, 3) /* more than two-thirds */);

      update_permission(
         authorization.get_permission({config::producers_account_name, config::majority_producers_permission_name}),
         calculate_threshold(1, 2) /* more than one-half */);

      update_permission(
         authorization.get_permission({config::producers_account_name, config::minority_producers_permission_name}),
         calculate_threshold(1, 3) /* more than one-third */);
   }

   void create_block_summary(const block_id_type& id) {
      auto block_num = block_header::num_from_id(id);
      auto sid = block_num & 0xffff;
      db.modify( db.get<block_summary_object,by_id>(sid), [&](block_summary_object& bso ) {
          bso.block_id = id;
      });
   }


   void clear_expired_input_transactions() {
      fc::time_point block_time = is_building_block()
         ? pending_block_time()
         : chain_head.timestamp().to_time_point();
      auto [num_removed, total] = trx_dedup.clear_expired(block_time);
      if (!replaying && total > 0) {
         dlog("removed {} expired transactions of the {} input dedup list, block time {}",
              num_removed, total, block_time);
      }
   }

   bool sender_avoids_whitelist_blacklist_enforcement( account_name sender )const {
      if( conf.sender_bypass_whiteblacklist.size() > 0 &&
          ( conf.sender_bypass_whiteblacklist.find( sender ) != conf.sender_bypass_whiteblacklist.end() ) )
      {
         return true;
      }

      return false;
   }

   void check_actor_list( const flat_set<account_name>& actors )const {
      if( actors.size() == 0 ) return;

      if( conf.actor_whitelist.size() > 0 ) {
         // throw if actors is not a subset of whitelist
         const auto& whitelist = conf.actor_whitelist;
         bool is_subset = true;

         // quick extents check, then brute force the check actors
         if (*actors.cbegin() >= *whitelist.cbegin() && *actors.crbegin() <= *whitelist.crbegin() ) {
            auto lower_bound = whitelist.cbegin();
            for (const auto& actor: actors) {
               lower_bound = std::lower_bound(lower_bound, whitelist.cend(), actor);

               // if the actor is not found, this is not a subset
               if (lower_bound == whitelist.cend() || *lower_bound != actor ) {
                  is_subset = false;
                  break;
               }

               // if the actor was found, we are guaranteed that other actors are either not present in the whitelist
               // or will be present in the range defined as [next actor,end)
               lower_bound = std::next(lower_bound);
            }
         } else {
            is_subset = false;
         }

         // helper lambda to lazily calculate the actors for error messaging
         static auto generate_missing_actors = [](const flat_set<account_name>& actors, const flat_set<account_name>& whitelist) -> vector<account_name> {
            vector<account_name> excluded;
            excluded.reserve( actors.size() );
            set_difference( actors.begin(), actors.end(),
                            whitelist.begin(), whitelist.end(),
                            std::back_inserter(excluded) );
            return excluded;
         };

         SYS_ASSERT( is_subset,  actor_whitelist_exception,
                     "authorizing actor(s) in transaction are not on the actor whitelist: {}",
                     generate_missing_actors(actors, whitelist)
                   );
      } else if( conf.actor_blacklist.size() > 0 ) {
         // throw if actors intersects blacklist
         const auto& blacklist = conf.actor_blacklist;
         bool intersects = false;

         // quick extents check then brute force check actors
         if( *actors.cbegin() <= *blacklist.crbegin() && *actors.crbegin() >= *blacklist.cbegin() ) {
            auto lower_bound = blacklist.cbegin();
            for (const auto& actor: actors) {
               lower_bound = std::lower_bound(lower_bound, blacklist.cend(), actor);

               // if the lower bound in the blacklist is at the end, all other actors are guaranteed to
               // not exist in the blacklist
               if (lower_bound == blacklist.cend()) {
                  break;
               }

               // if the lower bound of an actor IS the actor, then we have an intersection
               if (*lower_bound == actor) {
                  intersects = true;
                  break;
               }
            }
         }

         // helper lambda to lazily calculate the actors for error messaging
         static auto generate_blacklisted_actors = [](const flat_set<account_name>& actors, const flat_set<account_name>& blacklist) -> vector<account_name> {
            vector<account_name> blacklisted;
            blacklisted.reserve( actors.size() );
            set_intersection( actors.begin(), actors.end(),
                              blacklist.begin(), blacklist.end(),
                              std::back_inserter(blacklisted)
                            );
            return blacklisted;
         };

         SYS_ASSERT( !intersects, actor_blacklist_exception,
                     "authorizing actor(s) in transaction are on the actor blacklist: {}",
                     generate_blacklisted_actors(actors, blacklist)
                   );
      }
   }

   void check_contract_list( account_name code )const {
      if( conf.contract_whitelist.size() > 0 ) {
         SYS_ASSERT( conf.contract_whitelist.find( code ) != conf.contract_whitelist.end(),
                     contract_whitelist_exception,
                     "account '{}' is not on the contract whitelist", code
                   );
      } else if( conf.contract_blacklist.size() > 0 ) {
         SYS_ASSERT( conf.contract_blacklist.find( code ) == conf.contract_blacklist.end(),
                     contract_blacklist_exception,
                     "account '{}' is on the contract blacklist", code
                   );
      }
   }

   void check_action_list( account_name code, action_name action )const {
      if( conf.action_blacklist.size() > 0 ) {
         SYS_ASSERT( conf.action_blacklist.find( std::make_pair(code, action) ) == conf.action_blacklist.end(),
                     action_blacklist_exception,
                     "action '{}::{}' is on the action blacklist", code, action );
      }
   }

   void check_key_list( const public_key_type& key )const {
      if( conf.key_blacklist.size() > 0 ) {
         SYS_ASSERT( conf.key_blacklist.find( key ) == conf.key_blacklist.end(),
                     key_blacklist_exception,
                     "public key '{}' is on the key blacklist", fc::json::to_log_string(key)
                   );
      }
   }

   /**
    *  At the start of each block we notify the system contract with a transaction that passes in
    *  the block header of the prior block (which is currently our head block)
    */
   signed_transaction get_on_block_transaction()
   {
      action on_block_act;
      on_block_act.account = sysio::chain::config::system_account_name;
      on_block_act.name = sysio::chain::config::onblock_action_name;
      on_block_act.authorization = vector<permission_level>{{sysio::chain::config::system_account_name, sysio::chain::config::active_name}};
      on_block_act.data = fc::raw::pack(chain_head.header());

      signed_transaction trx;
      trx.actions.emplace_back(std::move(on_block_act));
      set_trx_expiration(trx);

      return trx;
   }

   inline deep_mind_handler* get_deep_mind_logger(bool is_trx_transient) const {
      // do not perform deep mind logging for read-only and dry-run transactions
      return is_trx_transient ? nullptr : deep_mind_logger;
   }

   bool is_head_descendant_of_pending_lib() const {
      // True if pending_savanna_lib is on the chain from chain_head back to fork_db root: pending_savanna_lib is an
      // ancestor of chain_head, or is chain_head itself. Answered from the head's finality_core, which tracks the
      // canonical block_ref at each height across [last_final, head). No fork_db walk or mutex required.
      const auto [pending_id, pending_timestamp] = fork_db_.pending_savanna_lib();
      if (chain_head.id() == pending_id) return true;
      return chain_head.extends(pending_id);
   }

   void set_savanna_lib(const block_id_type& id, block_timestamp_type timestamp) {
      fork_db_.set_pending_savanna_lib(id, timestamp);
   }

   finality_data_t head_finality_data() const {
      return chain_head.internal()->get_finality_data();
   }

   uint32_t earliest_available_block_num() const {
      return (blog.first_block_num() != 0) ? blog.first_block_num() : fork_db_root_block_num();
   }

   void set_to_write_window() {
      app_window = app_window_type::write;
   }
   void set_to_read_window() {
      app_window = app_window_type::read;
   }
   bool is_write_window() const {
      return app_window == app_window_type::write;
   }

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
   bool is_sys_vm_oc_enabled() const {
      return wasmif.is_sys_vm_oc_enabled();
   }
#endif

   // Only called from read-only trx execution threads when producer_plugin
   // starts them. Only OC requires initialize thread specific data.
   void init_thread_local_data() {
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
      if ( is_sys_vm_oc_enabled() ) {
         wasmif.init_thread_local_data();
      }
#endif
   }

   wasm_interface& get_wasm_interface() {
      return wasmif;
   }

   void code_block_num_last_used(const digest_type& code_hash, uint8_t vm_type, uint8_t vm_version,
                                 block_num_type first_used_block_num, block_num_type block_num_last_used)
   {
      wasmif.code_block_num_last_used(code_hash, vm_type, vm_version, first_used_block_num, block_num_last_used);
   }

   void set_node_finalizer_keys(const bls_pub_key_sig_provider_map_t& finalizer_keys, bool enforce_startup_constraints) {
      my_finalizers.set_keys(finalizer_keys, enforce_startup_constraints);
   }

   bool irreversible_mode() const { return read_mode == db_read_mode::IRREVERSIBLE; }

   bool light_validation_allowed() const {
      if (!pending || in_trx_requiring_checks) {
         return false;
      }

      const auto pb_status = pending->_block_status;

      // in a pending irreversible or previously validated block and we have forcing all checks
      const bool consider_skipping_on_replay =
            (pb_status == controller::block_status::irreversible || pb_status == controller::block_status::validated) && !conf.force_all_checks;

      // OR in a signed block and in light validation mode
      const bool consider_skipping_on_validate = pb_status == controller::block_status::complete &&
                                                 (conf.block_validation_mode == validation_mode::LIGHT || trusted_producer_light_validation);

      return consider_skipping_on_replay || consider_skipping_on_validate;
   }


   bool skip_auth_check() const {
      return light_validation_allowed();
   }

   bool skip_trx_checks() const {
      return light_validation_allowed();
   }

   bool skip_db_sessions( controller::block_status bs ) const {
      bool consider_skipping = bs == controller::block_status::irreversible;
      return consider_skipping
         && !conf.disable_replay_opts
         && !in_trx_requiring_checks;
   }

   bool skip_db_sessions() const {
      if (pending) {
         return skip_db_sessions(pending->_block_status);
      } else {
         return false;
      }
   }

   bool is_trusted_producer( const account_name& producer) const {
      return conf.block_validation_mode == validation_mode::LIGHT || conf.trusted_producers.count(producer);
   }

   bool should_terminate(block_num_type reversible_block_num) const {
      assert(reversible_block_num > 0);
      if (conf.terminate_at_block > 0 && conf.terminate_at_block <= reversible_block_num) {
         ilog("Block {} reached configured maximum block {}; terminating",
              reversible_block_num, conf.terminate_at_block);
         return true;
      }
      return false;
   }

   bool should_terminate() const {
      return should_terminate(chain_head.block_num()) || check_shutdown();
   }

   bool should_pause() const {
      if (chain_head.block_num() == pause_at_block_num) {
         // when paused new blocks can come in which causes check if we are still paused, do not spam the log
         static fc::time_point log_time;
         fc::time_point now = fc::time_point::now();
         if (log_time < now - fc::seconds(1)) {
            ilog("Pausing at block #{}", pause_at_block_num);
            log_time = now;
         }
         return true;
      }
      return false;
   }

   bool is_builtin_activated( builtin_protocol_feature_t f )const {
      uint32_t current_block_num = chain_head.block_num();

      if( pending ) {
         ++current_block_num;
      }

      return protocol_features.is_builtin_activated( f, current_block_num );
   }

   block_timestamp_type pending_block_timestamp()const {
      SYS_ASSERT( pending, block_validate_exception, "no pending block" );

      return pending->timestamp();
   }

   time_point pending_block_time()const {
      return pending_block_timestamp();
   }

   bool is_building_block()const {
      return pending.has_value() && !std::holds_alternative<completed_block>(pending->_block_stage);
   }

   bool is_speculative_block()const {
      if( !pending ) return false;
      return (pending->_block_status == controller::block_status::incomplete || pending->_block_status == controller::block_status::ephemeral );
   }

   bool is_producing_block()const {
      if( !pending ) return false;
      return pending->_block_status == controller::block_status::incomplete;
   }

   std::optional<block_id_type> pending_producer_block_id()const {
      SYS_ASSERT( pending, block_validate_exception, "no pending block" );
      return pending->_producer_block_id;
   }

   void validate_db_available_size() const {
      const auto free = db.get_free_memory();
      const auto guard = conf.state_guard_size;
      SYS_ASSERT(free >= guard, database_guard_exception, "database free: {}, guard size: {}", free, guard);
   }

   const producer_authority_schedule& active_producers()const {
      if( !(pending) )
         return head_active_schedule_auth();

      return pending->active_producers();
   }

}; /// controller_impl

thread_local platform_timer controller_impl::timer;
#if defined(SYSIO_SYS_VM_RUNTIME_ENABLED) || defined(SYSIO_SYS_VM_JIT_RUNTIME_ENABLED)
thread_local sysio::vm::wasm_allocator controller_impl::wasm_alloc;
#endif

const resource_limits_manager&   controller::get_resource_limits_manager()const
{
   return my->resource_limits;
}
resource_limits_manager&         controller::get_mutable_resource_limits_manager()
{
   return my->resource_limits;
}

const authorization_manager&   controller::get_authorization_manager()const
{
   return my->authorization;
}
authorization_manager&         controller::get_mutable_authorization_manager()
{
   return my->authorization;
}

const protocol_feature_manager& controller::get_protocol_feature_manager()const
{
   return my->protocol_features;
}

const subjective_billing& controller::get_subjective_billing()const {
   return my->subjective_bill;
}

subjective_billing& controller::get_mutable_subjective_billing() {
   return my->subjective_bill;
}

std::tuple<int64_t, bool, bool> controller::get_cpu_limit(account_name a, const std::optional<block_timestamp_type>& current_time) const {
   static constexpr int64_t large_number_no_overflow = std::numeric_limits<int64_t>::max()/2;
   // Calculate the new highest network usage and CPU time that the billed account can afford to be billed
   const auto& rl = get_resource_limits_manager();
   int64_t account_cpu_limit = large_number_no_overflow;
   bool greylisted_cpu = false;

   uint32_t specified_greylist_limit = get_greylist_limit();
   uint32_t greylist_limit = chain::config::maximum_elastic_resource_multiplier;
   if( is_speculative_block() ) {
      if( is_resource_greylisted(a) ) {
         greylist_limit = 1;
      } else {
         greylist_limit = specified_greylist_limit;
      }
   }
   auto [cpu_limit, cpu_was_greylisted] = rl.get_account_cpu_limit(a, greylist_limit, current_time);
   if( cpu_limit >= 0 ) {
      account_cpu_limit = cpu_limit;
      greylisted_cpu = cpu_was_greylisted;
   }

   SYS_ASSERT( is_speculative_block() || !greylisted_cpu,
               transaction_exception, "greylisted when not producing block" );

   return {account_cpu_limit, greylisted_cpu, cpu_limit == -1};
}

controller::controller( const controller::config& cfg, const chain_id_type& chain_id )
:my( new controller_impl( cfg, *this, protocol_feature_set{}, chain_id ) )
{
}

controller::controller( const config& cfg, protocol_feature_set&& pfs, const chain_id_type& chain_id )
:my( new controller_impl( cfg, *this, std::move(pfs), chain_id ) )
{
}

controller::~controller() {
   my->abort_block();
   // controller_impl (my) holds a reference to controller (controller_impl.self).
   // The self is passed to transaction_context which passes it on to apply_context.
   // Currently nothing posted to the thread_pool accesses the `self` reference, but to make
   // sure it is safe in case something is added to the thread pool that does access self,
   // stop the thread pool before the unique_ptr (my) destructor runs.
   my->thread_pool.stop();
}

void controller::add_indices() {
   my->add_indices();
}

void controller::startup( std::function<void()> shutdown, std::function<bool()> check_shutdown,
                          const snapshot_reader_ptr& snapshot,
                          std::function<void()> on_snapshot_loaded ) {
   my->startup(shutdown, check_shutdown, snapshot, std::move(on_snapshot_loaded));
}

void controller::startup( std::function<void()> shutdown, std::function<bool()> check_shutdown, const genesis_state& genesis ) {
   my->startup(shutdown, check_shutdown, genesis);
}

void controller::startup(std::function<void()> shutdown, std::function<bool()> check_shutdown) {
   my->startup(shutdown, check_shutdown);
}

const chainbase::database& controller::db()const { return my->db; }

const kv_store& controller::kv()const { return *my->kv; }

kv_store& controller::mutable_kv()const { return *my->kv; }

void controller::testing_set_kv_store(std::shared_ptr<kv_store> store) { my->kv = std::move(store); }

chainbase::database& controller::mutable_db()const { return my->db; }

void controller::preactivate_feature( const digest_type& feature_digest, bool is_trx_transient ) {
   const auto& pfs = my->protocol_features.get_protocol_feature_set();
   auto cur_time = pending_block_time();

   auto status = pfs.is_recognized( feature_digest, cur_time );
   switch( status ) {
      case protocol_feature_set::recognized_t::unrecognized:
         if( is_speculative_block() ) {
            SYS_THROW( subjective_block_production_exception,
                       "protocol feature with digest '{}' is unrecognized", feature_digest );
         } else {
            SYS_THROW( protocol_feature_bad_block_exception,
                       "protocol feature with digest '{}' is unrecognized", feature_digest );
         }
      break;
      case protocol_feature_set::recognized_t::disabled:
         if( is_speculative_block() ) {
            SYS_THROW( subjective_block_production_exception,
                       "protocol feature with digest '{}' is disabled", feature_digest );
         } else {
            SYS_THROW( protocol_feature_bad_block_exception,
                       "protocol feature with digest '{}' is disabled", feature_digest );
         }
      break;
      case protocol_feature_set::recognized_t::too_early:
         if( is_speculative_block() ) {
            SYS_THROW( subjective_block_production_exception,
                       "{} is too early for the earliest allowed activation time of the protocol feature with digest '{}'",
                       cur_time, feature_digest );
         } else {
            SYS_THROW( protocol_feature_bad_block_exception,
                       "{} is too early for the earliest allowed activation time of the protocol feature with digest '{}'",
                       cur_time, feature_digest );
         }
      break;
      case protocol_feature_set::recognized_t::ready:
      break;
      default:
         if( is_speculative_block() ) {
            SYS_THROW( subjective_block_production_exception, "unexpected recognized_t status" );
         } else {
            SYS_THROW( protocol_feature_bad_block_exception, "unexpected recognized_t status" );
         }
      break;
   }

   // The above failures depend on subjective information.
   // Because of deferred transactions, this complicates things considerably.

   // If producing a block, we throw a subjective failure if the feature is not properly recognized in order
   // to try to avoid retiring into a block a deferred transacton driven by subjective information.

   // But it is still possible for a producer to retire a deferred transaction that deals with this subjective
   // information. If they recognized the feature, they would retire it successfully, but a validator that
   // does not recognize the feature should reject the entire block (not just fail the deferred transaction).
   // Even if they don't recognize the feature, the producer could change their nodeop code to treat it like an
   // objective failure thus leading the deferred transaction to retire with soft_fail or hard_fail.
   // In this case, validators that don't recognize the feature would reject the whole block immediately, and
   // validators that do recognize the feature would likely lead to a different retire status which would
   // ultimately cause a validation failure and thus rejection of the block.
   // In either case, it results in rejection of the block which is the desired behavior in this scenario.

   // If the feature is properly recognized by producer and validator, we have dealt with the subjectivity and
   // now only consider the remaining failure modes which are deterministic and objective.
   // Thus the exceptions that can be thrown below can be regular objective exceptions
   // that do not cause immediate rejection of the block.

   SYS_ASSERT( !is_protocol_feature_activated( feature_digest ),
               protocol_feature_exception,
               "protocol feature with digest '{}' is already activated",
               feature_digest
   );

   const auto& pso = my->db.get<protocol_state_object>();

   SYS_ASSERT( std::find( pso.preactivated_protocol_features.begin(),
                          pso.preactivated_protocol_features.end(),
                          feature_digest
               ) == pso.preactivated_protocol_features.end(),
               protocol_feature_exception,
               "protocol feature with digest '{}' is already pre-activated",
               feature_digest
   );

   auto dependency_checker = [&]( const digest_type& d ) -> bool
   {
      if( is_protocol_feature_activated( d ) ) return true;

      return ( std::find( pso.preactivated_protocol_features.begin(),
                          pso.preactivated_protocol_features.end(),
                          d ) != pso.preactivated_protocol_features.end() );
   };

   SYS_ASSERT( pfs.validate_dependencies( feature_digest, dependency_checker ),
               protocol_feature_exception,
               "not all dependencies of protocol feature with digest '{}' have been activated or pre-activated",
               feature_digest
   );

   if (auto dm_logger = get_deep_mind_logger(is_trx_transient)) {
      const auto feature = pfs.get_protocol_feature(feature_digest);

      dm_logger->on_preactivate_feature(feature);
   }

   my->db.modify( pso, [&]( auto& ps ) {
      ps.preactivated_protocol_features.emplace_back(feature_digest);
   } );
}

vector<digest_type> controller::get_preactivated_protocol_features()const {
   const auto& pso = my->db.get<protocol_state_object>();

   if( pso.preactivated_protocol_features.size() == 0 ) return {};

   vector<digest_type> preactivated_protocol_features;

   for( const auto& f : pso.preactivated_protocol_features ) {
      preactivated_protocol_features.emplace_back( f );
   }

   return preactivated_protocol_features;
}

void controller::validate_protocol_features( const vector<digest_type>& features_to_activate )const {
   my->check_protocol_features( my->chain_head.block_time(),
                                my->head_activated_protocol_features()->protocol_features,
                                features_to_activate );
}

transaction_trace_ptr controller::start_block( block_timestamp_type when,
                                               const vector<digest_type>& new_protocol_feature_activations,
                                               block_status bs,
                                               const fc::time_point& deadline )
{
   validate_db_available_size();

   if( new_protocol_feature_activations.size() > 0 ) {
      validate_protocol_features( new_protocol_feature_activations );
   }

   SYS_ASSERT( bs == block_status::incomplete || bs == block_status::ephemeral, block_validate_exception, "speculative block type required" );

   return my->start_block( when, new_protocol_feature_activations,
                           bs, std::optional<block_id_type>(), deadline );
}

void controller::assemble_and_complete_block( const signer_callback_type& signer_callback ) {
   validate_db_available_size();

   my->assemble_block(false, {}, nullptr);

   auto& ab = std::get<assembled_block>(my->pending->_block_stage);
   const auto& valid_block_signing_authority = my->head_active_producers(ab.timestamp()).get_scheduled_producer(ab.timestamp()).authority;
   my->pending->_block_stage = ab.complete_block(
      my->protocol_features.get_protocol_feature_set(),
      [](block_timestamp_type timestamp, const flat_set<digest_type>& cur_features, const vector<digest_type>& new_features) {},
      signer_callback,
      valid_block_signing_authority);
}

void controller::commit_block() {
   validate_db_available_size();
   my->commit_block(block_status::incomplete);
}

void controller::testing_allow_voting(bool val) {
   my->testing_allow_voting = val;
}

bool controller::get_testing_allow_voting_flag() {
   return my->testing_allow_voting;
}

void controller::set_async_voting(async_t val) {
   my->async_voting = val;
}

void controller::set_async_aggregation(async_t val) {
   my->async_aggregation = val;
}

controller::apply_blocks_result_t controller::apply_blocks(const forked_callback_t& cb,
                                                           const trx_meta_cache_lookup& trx_lookup,
                                                           fc::time_point deadline) {
   validate_db_available_size();
   return my->apply_blocks(cb, trx_lookup, deadline);
}


deque<transaction_metadata_ptr> controller::abort_block() {
   return my->abort_block();
}

void controller::interrupt_transaction(interrupt_t interrupt) {
   my->interrupt_transaction(interrupt);
}

boost::asio::io_context& controller::get_thread_pool() {
   return my->thread_pool.get_executor();
}

controller::accepted_block_result controller::accept_block( const block_id_type& id, const signed_block_ptr& b,
                                                             fc::time_point received_time, bool stage ) const {
   return my->create_block_handle( id, b, received_time, stage );
}

controller::accepted_block_result controller::commit_staged_blocks() {
   std::lock_guard g( my->staged_mtx );
   return my->commit_staged();
}

qc_batch_metrics controller::qc_batch_metrics() const {
   return my->qc_verifier.metrics();
}

transaction_trace_ptr controller::push_transaction( const transaction_metadata_ptr& trx,
                                                    fc::time_point block_deadline, fc::microseconds max_transaction_time ) {
   validate_db_available_size();
   SYS_ASSERT( trx && !trx->implicit(), transaction_type_exception, "Implicit transaction not allowed" );
   constexpr bool explicit_billed_cpu_time = false;
   return my->push_transaction(trx, block_deadline, max_transaction_time, cpu_usage_t{}, explicit_billed_cpu_time );
}

transaction_trace_ptr controller::test_push_transaction( const transaction_metadata_ptr& trx,
                                                         fc::time_point block_deadline, fc::microseconds max_transaction_time,
                                                         const cpu_usage_t& billed_cpu_us, bool explicit_billed_cpu_time ) {
   validate_db_available_size();
   SYS_ASSERT( trx && !trx->implicit(), transaction_type_exception, "Implicit transaction not allowed" );
   return my->push_transaction(trx, block_deadline, max_transaction_time, billed_cpu_us, explicit_billed_cpu_time );
}

const flat_set<account_name>& controller::get_actor_whitelist() const {
   return my->conf.actor_whitelist;
}
const flat_set<account_name>& controller::get_actor_blacklist() const {
   return my->conf.actor_blacklist;
}
const flat_set<account_name>& controller::get_contract_whitelist() const {
   return my->conf.contract_whitelist;
}
const flat_set<account_name>& controller::get_contract_blacklist() const {
   return my->conf.contract_blacklist;
}
const flat_set< pair<account_name, action_name> >& controller::get_action_blacklist() const {
   return my->conf.action_blacklist;
}
const flat_set<public_key_type>& controller::get_key_blacklist() const {
   return my->conf.key_blacklist;
}

void controller::set_actor_whitelist( const flat_set<account_name>& new_actor_whitelist ) {
   my->conf.actor_whitelist = new_actor_whitelist;
}
void controller::set_actor_blacklist( const flat_set<account_name>& new_actor_blacklist ) {
   my->conf.actor_blacklist = new_actor_blacklist;
}
void controller::set_contract_whitelist( const flat_set<account_name>& new_contract_whitelist ) {
   my->conf.contract_whitelist = new_contract_whitelist;
}
void controller::set_contract_blacklist( const flat_set<account_name>& new_contract_blacklist ) {
   my->conf.contract_blacklist = new_contract_blacklist;
}
void controller::set_action_blacklist( const flat_set< pair<account_name, action_name> >& new_action_blacklist ) {
   for (auto& act: new_action_blacklist) {
      SYS_ASSERT(act.first != account_name(), name_type_exception, "Action blacklist - contract name should not be empty");
      SYS_ASSERT(act.second != action_name(), action_type_exception, "Action blacklist - action name should not be empty");
   }
   my->conf.action_blacklist = new_action_blacklist;
}
void controller::set_key_blacklist( const flat_set<public_key_type>& new_key_blacklist ) {
   my->conf.key_blacklist = new_key_blacklist;
}

bool controller_impl::are_multiple_state_roots_supported() const {
   if ( merkle_processor ) {
      return true;
   }

   return false;
}

void controller_impl::set_s_headers( uint32_t block_num ) {
   if( !are_multiple_state_roots_supported() ) {
      return; // No need to set s_headers if multiple state roots are not supported
   }
   SYS_ASSERT( pending, block_validate_exception, "it is not valid to set_s_headers when there is no pending block");
   SYS_ASSERT( std::holds_alternative<building_block>(pending->_block_stage), block_validate_exception, "already called finalize_block");
   // Try to set it first in the pending block
   auto& bb = std::get<building_block>(pending->_block_stage);
   bb.s_headers() = merkle_processor->get_s_headers( block_num );
}

void controller::set_disable_replay_opts( bool v ) {
   my->conf.disable_replay_opts = v;
}

bool controller::is_replaying() const {
   return my->replaying;
}

block_handle controller::head()const {
   return my->chain_head;
}

uint32_t controller::head_block_num()const {
   return my->chain_head.block_num();
}
block_timestamp_type controller::head_block_timestamp()const {
   return my->chain_head.block_time();
}
time_point controller::head_block_time()const {
   return my->chain_head.block_time();
}
block_id_type controller::head_block_id()const {
   return my->chain_head.id();
}

account_name  controller::head_block_producer()const {
   return my->chain_head.producer();
}

const block_header& controller::head_block_header()const {
   return my->chain_head.header();
}

 const signed_block_ptr& controller::head_block()const {
   return my->chain_head.block();
}

finality_data_t controller::head_finality_data() const {
   return my->head_finality_data();
}

block_handle controller::fork_db_head()const {
   return my->fork_db_head();
}

uint32_t controller::fork_db_head_block_num()const {
   return my->fork_db_head_block_num();
}

block_id_type controller::fork_db_head_block_id()const {
   return my->fork_db_head_block_id();
}

block_timestamp_type controller::pending_block_timestamp()const {
   return my->pending_block_timestamp();
}

time_point controller::pending_block_time()const {
   return my->pending_block_time();
}

uint32_t controller::pending_block_num()const {
   SYS_ASSERT( my->pending, block_validate_exception, "no pending block" );
   return my->pending->block_num();
}

account_name controller::pending_block_producer()const {
   SYS_ASSERT( my->pending, block_validate_exception, "no pending block" );
   return my->pending->producer();
}

const block_signing_authority& controller::pending_block_signing_authority() const {
   SYS_ASSERT( my->pending, block_validate_exception, "no pending block" );
   return my->pending->pending_block_signing_authority();
}

std::optional<block_id_type> controller::pending_producer_block_id()const {
   return my->pending_producer_block_id();
}

bool controller::is_head_descendant_of_pending_lib() const {
   return my->is_head_descendant_of_pending_lib();
}


void controller::set_savanna_lib(const block_id_type& id, block_timestamp_type timestamp) {
   my->set_savanna_lib(id, timestamp);
}

bool controller::fork_db_has_root() const {
   return my->fork_db_has_root();
}

block_handle controller::fork_db_root()const {
   return my->fork_db_root();
}

size_t controller::fork_db_size() const {
   return my->fork_db_size();
}

bool controller::is_synced(fc::time_point now, fc::microseconds recency_window) const {
   return fork_db_has_root() && fork_db_root().block_time() >= now - recency_window;
}

bool controller::is_synced() const {
   return is_synced(fc::time_point::now(), fc::milliseconds(default_sync_recency_ms));
}

const dynamic_global_property_object& controller::get_dynamic_global_properties()const {
  return my->db.get<dynamic_global_property_object>();
}
const global_property_object& controller::get_global_properties()const {
  return my->db.get<global_property_object>();
}

signed_block_ptr controller::fetch_block_by_id( const block_id_type& id )const {
   auto sb_ptr = my->fork_db_fetch_block_by_id(id);
   if( sb_ptr ) return sb_ptr;
   auto bptr = my->blog.read_block_by_num( block_header::num_from_id(id) );
   if( bptr && bptr->calculate_id() == id ) return bptr;
   return signed_block_ptr();
}

bool controller::block_exists(const block_id_type& id) const {
   bool exists = my->fork_db_block_exists(id);
   if( exists ) return true;
   std::optional<signed_block_header> sbh = my->blog.read_block_header_by_num( block_header::num_from_id(id) );
   return sbh && sbh->calculate_id() == id;
}

bool controller::validated_block_exists(const block_id_type& id) const {
   bool exists = my->fork_db_validated_block_exists(id);
   if( exists ) return true;
   std::optional<signed_block_header> sbh = my->blog.read_block_header_by_num( block_header::num_from_id(id) );
   return sbh && sbh->calculate_id() == id;
}

std::optional<signed_block_header> controller::fetch_block_header_by_id( const block_id_type& id )const {
   auto sb_ptr = my->fork_db_fetch_block_by_id(id);
   if( sb_ptr ) return std::optional<signed_block_header>{*static_cast<const signed_block_header*>(sb_ptr.get())};
   auto result = my->blog.read_block_header_by_num( block_header::num_from_id(id) );
   if( result && result->calculate_id() == id ) return result;
   return {};
}

signed_block_ptr controller::fetch_block_by_number( uint32_t block_num )const  { try {
   if (signed_block_ptr b = my->fork_db_fetch_block_on_best_branch_by_num(block_num))
      return b;

   return my->blog.read_block_by_num(block_num);
} FC_CAPTURE_AND_RETHROW( "{}", block_num ) }

std::vector<char> controller::fetch_serialized_block_by_number( uint32_t block_num)const  { try {
   if (signed_block_ptr b = my->fork_db_fetch_block_on_best_branch_by_num(block_num)) {
      return b->packed_signed_block();
   }

   return my->blog.read_serialized_block_by_num(block_num);
} FC_CAPTURE_AND_RETHROW( "{}", block_num ) }

std::vector<std::vector<char>> controller::fetch_serialized_blocks_by_number( uint32_t first_block_num, uint32_t count,
                                                                              uint64_t max_bytes )const  { try {
   auto result = my->blog.read_serialized_blocks_by_num(first_block_num, count, max_bytes);
   // Carry the block log's byte budget into the fork_db fill
   serialized_block_batch_budget budget(max_bytes);
   for (const auto& block : result)
      budget.admit(block.size());
   // Fill remainder from fork_db (near-head blocks during catchup)
   for (uint32_t i = result.size(); i < count; ++i) {
      signed_block_ptr b = my->fork_db_fetch_block_on_best_branch_by_num(first_block_num + i);
      if (!b)
         break;
      std::vector<char> packed = b->packed_signed_block();
      if (!budget.admit(packed.size()))
         break;
      result.push_back(std::move(packed));
   }
   return result;
} FC_CAPTURE_AND_RETHROW( "{}, {}, {}", first_block_num, count, max_bytes ) }

std::optional<signed_block_header> controller::fetch_block_header_by_number( uint32_t block_num )const  { try {
   auto b = my->fork_db_fetch_block_on_best_branch_by_num(block_num);
   if (b)
      return std::optional<signed_block_header>{*b};

   return my->blog.read_block_header_by_num(block_num);
} FC_CAPTURE_AND_RETHROW( "{}", block_num ) }


std::optional<block_id_type> controller::fork_block_id_for_num( uint32_t block_num )const { try {
   if (std::optional<block_id_type> id = my->fork_db_fetch_block_id_on_best_branch_by_num(block_num))
      return id;
   return my->blog.read_block_id_by_num(block_num);
} FC_CAPTURE_AND_RETHROW( "{}", block_num ) }

// not thread-safe
std::optional<block_id_type> controller::chain_block_id_for_num( uint32_t block_num )const { try {
   if (std::optional<block_id_type> id = my->fork_db_fetch_block_id_on_chain_head_branch_by_num(block_num))
      return id;
   return my->blog.read_block_id_by_num(block_num);
} FC_CAPTURE_AND_RETHROW( "{}", block_num ) }

digest_type controller::get_strong_digest_by_id( const block_id_type& id ) const {
   return my->get_strong_digest_by_id(id);
}

fc::crypto::blake3 controller::calculate_integrity_hash() { try {
   return my->calculate_integrity_hash();
} FC_LOG_AND_RETHROW() }

void controller::write_snapshot( const snapshot_writer_ptr& snapshot ) {
   SYS_ASSERT( !my->pending, block_validate_exception, "cannot take a consistent snapshot with a pending block" );
   my->writing_snapshot.store(true, std::memory_order_release);
   auto e = fc::make_scoped_exit([&] {
      my->writing_snapshot.store(false, std::memory_order_release);
   });
   my->add_to_snapshot(snapshot);
}

bool controller::is_writing_snapshot() const {
   return my->writing_snapshot.load(std::memory_order_acquire);
}

void controller::set_proposed_producers( transaction_context& trx_context, vector<producer_authority> producers ) {
   assert(my->pending);
   assert(std::holds_alternative<building_block>(my->pending->_block_stage));
   trx_context.set_proposed_producers(std::move(producers));
}

void controller::apply_trx_block_context(trx_block_context& trx_blk_context) {
   my->apply_trx_block_context(trx_blk_context);
}

// called from net threads
void controller::process_vote_message( uint32_t connection_id, const vote_message_ptr& vote ) {
   my->process_vote_message( connection_id, vote );
};

void controller::notify_vote_connection_closed( uint32_t connection_id ) {
   my->vote_processor.notify_connection_closed( connection_id );
}

bool controller::is_block_missing_finalizer_votes(const block_handle& bh) const {
   return my->is_block_missing_finalizer_votes(bh);
}

std::optional<finalizer_policy> controller::active_finalizer_policy(const block_id_type& id) const {
   return my->active_finalizer_policy(id);
}

const producer_authority_schedule& controller::active_producers()const {
   return my->active_producers();
}

const producer_authority_schedule& controller::head_active_producers(block_timestamp_type next_block_timestamp)const {
   return my->head_active_producers(next_block_timestamp);
}

const producer_authority_schedule& controller::head_active_producers()const {
   return my->head_active_schedule_auth();
}

const producer_authority_schedule* controller::pending_producers()const {
   if( !(my->pending) )
      return my->pending_producers();

   return my->pending->pending_producers();
}

finalizer_policy_ptr controller::head_active_finalizer_policy()const {
   return my->chain_head.internal()->active_finalizer_policy;
}

finalizer_policy_ptr controller::head_pending_finalizer_policy()const {
   const auto& head = my->chain_head.internal();
   return (head->pending_finalizer_policy ? head->pending_finalizer_policy->second : nullptr);
}

qc_vote_metrics_t controller::vote_metrics(const block_id_type& id, const qc_t& qc) const {
   return my->vote_metrics(id, qc);
}

qc_vote_metrics_t::fin_auth_set_t controller::missing_votes(const block_id_type& id, const qc_t& qc) const {
   return my->missing_votes(id, qc);
}

bool controller::light_validation_allowed() const {
   return my->light_validation_allowed();
}

bool controller::skip_auth_check() const {
   return my->skip_auth_check();
}

bool controller::skip_trx_checks() const {
   return my->skip_trx_checks();
}

bool controller::skip_db_sessions( block_status bs ) const {
   return my->skip_db_sessions( bs );
}

bool controller::skip_db_sessions() const {
   return my->skip_db_sessions();
}

bool controller::is_trusted_producer( const account_name& producer) const {
   return my->is_trusted_producer( producer );
}

bool controller::contracts_console()const {
   return my->conf.contracts_console;
}

bool controller::is_profiling(account_name account) const {
   return my->conf.profile_accounts.find(account) != my->conf.profile_accounts.end();
}

bool controller::is_sys_vm_oc_whitelisted(const account_name& n) const {
   return my->conf.sys_vm_oc_whitelist_suffixes.count(n.suffix()) > 0;
}

chain_id_type controller::get_chain_id()const {
   return my->chain_id;
}

void controller::set_peer_keys_retrieval_active(name_set_t configured_bp_peers) {
   my->peer_keys_db.set_active(std::move(configured_bp_peers));
}

std::optional<peer_info_t> controller::get_peer_info(name n) const {
   return my->peer_keys_db.get_peer_info(n);
}

bool controller::configured_peer_keys_updated() {
   return my->peer_keys_db.is_active() && my->peer_keys_db.configured_peer_keys_updated();
}

getpeerkeys_res_t controller::get_top_producer_keys() {
   return my->get_top_producer_keys();
}

db_read_mode controller::get_read_mode()const {
   return my->read_mode;
}

validation_mode controller::get_validation_mode()const {
   return my->conf.block_validation_mode;
}

bool controller::should_terminate() const {
   return my->should_terminate();
}

const apply_handler* controller::find_apply_handler( account_name receiver, account_name scope, action_name act ) const
{
   auto native_handler_scope = my->apply_handlers.find( receiver );
   if( native_handler_scope != my->apply_handlers.end() ) {
      auto handler = native_handler_scope->second.find( make_pair( scope, act ) );
      if( handler != native_handler_scope->second.end() )
         return &handler->second;
   }
   return nullptr;
}
wasm_interface& controller::get_wasm_interface() {
   return my->get_wasm_interface();
}

const account_object& controller::get_account( account_name name )const
{ try {
   return my->db.get<account_object, by_name>(name);
} FC_CAPTURE_AND_RETHROW( "{}", name ) }

const account_object* controller::find_account( account_name name )const
{ try {
   return my->db.find<account_object, by_name>(name);
} FC_CAPTURE_AND_RETHROW( "{}", name ) }

const account_metadata_object* controller::find_account_metadata( account_name name )const
{ try {
   return my->db.find<account_metadata_object, by_name>(name);
} FC_CAPTURE_AND_RETHROW( "{}", name ) }

bool controller::sender_avoids_whitelist_blacklist_enforcement( account_name sender )const {
   return my->sender_avoids_whitelist_blacklist_enforcement( sender );
}

void controller::check_actor_list( const flat_set<account_name>& actors )const {
   my->check_actor_list( actors );
}

void controller::check_contract_list( account_name code )const {
   my->check_contract_list( code );
}

void controller::check_action_list( account_name code, action_name action )const {
   my->check_action_list( code, action );
}

void controller::check_key_list( const public_key_type& key )const {
   my->check_key_list( key );
}

bool controller::is_building_block()const {
   return my->is_building_block();
}

bool controller::is_speculative_block()const {
   return my->is_speculative_block();
}

bool controller::is_producing_block() const {
   return my->is_producing_block();
}

void controller::validate_expiration( const transaction& trx )const { try {
   const auto& chain_configuration = get_global_properties().configuration;

   SYS_ASSERT( trx.expiration.to_time_point() >= pending_block_time(),
               expired_tx_exception,
               "transaction has expired, expiration is {} and pending block time is {}",
               trx.expiration, pending_block_time() );
   SYS_ASSERT( trx.expiration.to_time_point() <= pending_block_time() + fc::seconds(chain_configuration.max_transaction_lifetime),
               tx_exp_too_far_exception,
               "Transaction expiration is too far in the future relative to the reference time of {}, "
               "expiration is {} and the maximum transaction lifetime is {} seconds",
               pending_block_time(), trx.expiration, chain_configuration.max_transaction_lifetime );
} FC_CAPTURE_AND_RETHROW("{}", trx.id()) }

void controller::validate_tapos( const transaction& trx )const { try {
   const auto& tapos_block_summary = db().get<block_summary_object>((uint16_t)trx.ref_block_num);

   //Verify TaPoS block summary has correct ID prefix, and that this block's time is not past the expiration
   SYS_ASSERT(trx.verify_reference_block(tapos_block_summary.block_id), invalid_ref_block_exception,
              "Transaction's reference block {} did not match {}. Is this transaction from a different fork?",
              trx.ref_block_num, tapos_block_summary.block_id);
} FC_CAPTURE_AND_RETHROW("") }

void controller::validate_db_available_size() const {
   return my->validate_db_available_size();
}

bool controller::is_protocol_feature_activated( const digest_type& feature_digest )const {
   if( my->pending )
      return my->pending->is_protocol_feature_activated( feature_digest );

   const auto& activated_features = my->head_activated_protocol_features()->protocol_features;
   return (activated_features.find( feature_digest ) != activated_features.end());
}

bool controller::is_builtin_activated( builtin_protocol_feature_t f )const {
   return my->is_builtin_activated( f );
}

bool controller::is_known_unexpired_transaction( const transaction_id_type& id) const {
   return my->trx_dedup.is_known(id);
}

void controller::record_transaction( const transaction_id_type& id, fc::time_point_sec expire ) {
   my->trx_dedup.record(id, expire);
}


void controller::set_subjective_cpu_leeway(fc::microseconds leeway) {
   my->subjective_cpu_leeway = leeway;
}

std::optional<fc::microseconds> controller::get_subjective_cpu_leeway() const {
    return my->subjective_cpu_leeway;
}

void controller::set_greylist_limit( uint32_t limit ) {
   SYS_ASSERT( 0 < limit && limit <= chain::config::maximum_elastic_resource_multiplier,
               misc_exception,
               "Invalid limit ({}) passed into set_greylist_limit. Must be between 1 and {}.",
               limit, chain::config::maximum_elastic_resource_multiplier
   );
   my->conf.greylist_limit = limit;
}

uint32_t controller::get_greylist_limit()const {
   return my->conf.greylist_limit;
}

void controller::add_resource_greylist(const account_name &name) {
   my->conf.resource_greylist.insert(name);
}

void controller::remove_resource_greylist(const account_name &name) {
   my->conf.resource_greylist.erase(name);
}

bool controller::is_resource_greylisted(const account_name &name) const {
   return my->conf.resource_greylist.find(name) !=  my->conf.resource_greylist.end();
}

const flat_set<account_name> &controller::get_resource_greylist() const {
   return  my->conf.resource_greylist;
}

deep_mind_handler* controller::get_deep_mind_logger(bool is_trx_transient)const {
   return my->get_deep_mind_logger(is_trx_transient);
}

void controller::enable_deep_mind(deep_mind_handler* logger) {
   SYS_ASSERT( logger != nullptr, misc_exception, "Invalid logger passed into enable_deep_mind, must be set" );
   my->deep_mind_logger = logger;
}

uint32_t controller::earliest_available_block_num() const{
   return my->earliest_available_block_num();
}
#if defined(SYSIO_SYS_VM_RUNTIME_ENABLED) || defined(SYSIO_SYS_VM_JIT_RUNTIME_ENABLED)
vm::wasm_allocator& controller::get_wasm_allocator() {
   return my->wasm_alloc;
}
#endif
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
bool controller::is_sys_vm_oc_enabled() const {
   return my->is_sys_vm_oc_enabled();
}
#endif

std::optional<uint64_t> controller::convert_exception_to_error_code( const fc::exception& e ) {
   const chain_exception* e_ptr = dynamic_cast<const chain_exception*>( &e );

   if( e_ptr == nullptr ) return {};

   if( !e_ptr->error_code ) return static_cast<uint64_t>(system_error_code::generic_system_error);

   return e_ptr->error_code;
}

signal<void(uint32_t)>&                    controller::block_start() { return my->block_start; }
signal<void(const block_signal_params&)>&  controller::accepted_block_header() { return my->accepted_block_header; }
signal<void(const block_signal_params&)>&  controller::accepted_block() { return my->accepted_block; }
signal<void(const block_signal_params&)>&  controller::irreversible_block() { return my->irreversible_block; }
signal<void(std::tuple<const transaction_trace_ptr&, const packed_transaction_ptr&>)>& controller::applied_transaction() { return my->applied_transaction; }
vote_signal_t&                             controller::voted_block()     { return my->voted_block; }
vote_signal_t&                             controller::aggregated_vote() { return my->aggregated_vote; }

chain_id_type controller::extract_chain_id(snapshot_reader& snapshot) {
   chain_snapshot_header header;
   snapshot.read_section<chain_snapshot_header>([&header]( auto &section ){
      section.read_row(header);
      header.validate();
   });

   chain_id_type chain_id;

   snapshot.read_section<global_property_object>([&chain_id]( auto &section ){
      snapshot_global_property_object global_properties;
      section.read_row(global_properties);
      chain_id = global_properties.chain_id;
   });

   return chain_id;
}

std::optional<chain_id_type> controller::extract_chain_id_from_db( const path& state_dir ) {
   try {
      chainbase::database db( state_dir, chainbase::database::read_only );

      db.add_index<database_header_multi_index>();
      db.add_index<global_property_multi_index>();

      controller_impl::validate_db_version( db );

      if( db.revision() < 1 ) return {};

      auto * gpo = db.find<global_property_object>();
      if (gpo==nullptr) return {};

      return gpo->chain_id;
   } catch( const std::system_error& e ) {
      // do not propagate db_error_code::not_found for absent db, so it will be created
      if( e.code().value() != chainbase::db_error_code::not_found )
         throw;
   }

   return {};
}

void controller::replace_producer_keys( const public_key_type& key ) {
   ilog("Replace producer keys with {}", fc::json::to_log_string(key));
   my->replace_producer_keys(key);
}

void controller::replace_account_keys( name account, name permission, const public_key_type& key ) {
   auto& rlm = get_mutable_resource_limits_manager();
   auto* perm = db().find<permission_object, by_owner>(boost::make_tuple(account, permission));
   if (!perm)
      return;
   int64_t old_size = billable_ram_size(*perm);
   mutable_db().modify(*perm, [&](auto& p) {
      p.auth = authority(key);
   });
   int64_t new_size = billable_ram_size(*perm);
   rlm.add_pending_ram_usage(account, new_size - old_size, false); // false for doing dm logging
   rlm.verify_account_ram_usage(account);
}

void controller::set_producer_node(bool is_producer_node) {
   my->is_producer_node = is_producer_node;
}

bool controller::is_producer_node()const {
   return my->is_producer_node;
}

bool controller::is_finalizer_node() const {
   return !my->my_finalizers.empty();
}

void controller::set_pause_at_block_num(block_num_type block_num) {
   my->pause_at_block_num = block_num;
}

block_num_type controller::get_pause_at_block_num()const {
   return my->pause_at_block_num;
}


void controller::set_db_read_only_mode() {
   mutable_db().set_read_only_mode();
}

void controller::unset_db_read_only_mode() {
   mutable_db().unset_read_only_mode();
}

void controller::init_thread_local_data() {
   my->init_thread_local_data();
}

void controller::set_to_write_window() {
   my->set_to_write_window();
}
void controller::set_to_read_window() {
   my->set_to_read_window();
}
bool controller::is_write_window() const {
   return my->is_write_window();
}

void controller::code_block_num_last_used(const digest_type& code_hash, uint8_t vm_type, uint8_t vm_version,
                                          block_num_type first_used_block_num, block_num_type block_num_last_used) {
   return my->code_block_num_last_used(code_hash, vm_type, vm_version, first_used_block_num, block_num_last_used);
}

platform_timer& controller::get_thread_local_timer() {
    return my->timer;
}

void controller::set_node_finalizer_keys(const bls_pub_key_sig_provider_map_t& finalizer_keys) {
   my->set_node_finalizer_keys(finalizer_keys, true);
}

void controller::test_set_node_finalizer_keys(const bls_pub_key_sig_provider_map_t& finalizer_keys) {
   my->set_node_finalizer_keys(finalizer_keys, false);
}

bool controller::is_node_finalizer_key(const bls_public_key& key) const {
   return my->my_finalizers.contains(key);
}

const my_finalizers_t& controller::get_node_finalizers() const {
   return my->my_finalizers;
}

void controller::register_update_produced_block_metrics(std::function<void(produced_block_metrics)>&& fun) {
   my->_update_produced_block_metrics = std::move(fun);
}

void controller::register_update_incoming_block_metrics(std::function<void(incoming_block_metrics)>&& fun) {
   my->_update_incoming_block_metrics = std::move(fun);
}

void controller::initialize_root_extensions(contract_action_matches&& matches) {
      auto root_txn_ident = std::make_shared<root_txn_identification>(
         std::move(matches)
      );
      applied_transaction().connect(
         [root_txn_ident]( std::tuple<const transaction_trace_ptr&, const packed_transaction_ptr&> t ) {
               root_txn_ident->signal_applied_transaction(std::get<0>(t), std::get<1>(t));
         } );
      accepted_block().connect(
         [root_txn_ident]( const block_signal_params& t ) {
               const auto& [ block, id ] = t;
               root_txn_ident->signal_accepted_block(block, id);
         } ) ;
      block_start().connect(
         [root_txn_ident]( uint32_t block_num ) {
               root_txn_ident->signal_block_start(block_num);
         } ) ;
      my->merkle_processor = std::make_shared<block_root_processor>(my->db, std::move(root_txn_ident));
}

/// Protocol feature activation handlers:

template<>
void controller_impl::on_activation<builtin_protocol_feature_t::reserved_first_protocol_feature>() {
   // any initialization needed for protocol feature
}

// example:
// template<>
// void controller_impl::on_activation<builtin_protocol_feature_t::get_block_num>() {
//    db.modify( db.get<protocol_state_object>(), [&]( auto& ps ) {
//       add_intrinsic_to_whitelist( ps.whitelisted_intrinsics, "get_block_num" );
//    } );
// }


/// End of protocol feature activation handlers

} /// sysio::chain
