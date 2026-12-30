#include <sysio/chain/block_state.hpp>
#include <sysio/chain/block_header_state_utils.hpp>
#include <sysio/chain/finalizer.hpp>
#include <sysio/chain/snapshot_detail.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/genesis_state.hpp>

#include <fc/crypto/bls_utils.hpp>
#include <fc/io/json.hpp>

namespace sysio::chain {

namespace detail {

   inline void verify_signee(const std::vector<signature_type>& producer_signatures, const block_id_type& block_id,
                             const block_signing_authority& valid_block_signing_authority)
   {
      auto num_keys_in_authority = std::visit([](const auto& a) { return a.keys.size(); },
                                              valid_block_signing_authority);
      SYS_ASSERT(producer_signatures.size() <= num_keys_in_authority, wrong_signing_key,
                 "number of block signatures ({}) exceeds number of keys ({}) in block signing authority: {}",
                 producer_signatures.size(), num_keys_in_authority, fc::json::to_log_string(valid_block_signing_authority));

      using key_type = fc::crypto::public_key::key_type;
      std::set<public_key_type> keys;

      for (const auto& s : producer_signatures) {
         auto [iter, inserted] = keys.emplace(fc::crypto::public_key::recover(s, block_id));
         SYS_ASSERT(inserted, wrong_signing_key, "block signed by same key twice: {}", fc::json::to_log_string(*iter));
         SYS_ASSERT(iter->contains_type(key_type::k1, key_type::r1), unactivated_key_type, "Block signed with invalid key type, only R1 & K1 allowed");
      }

      auto [is_satisfied, relevant_sig_count] = producer_authority::keys_satisfy_and_relevant(keys, valid_block_signing_authority);

      SYS_ASSERT(relevant_sig_count == keys.size(), wrong_signing_key,
                 "block signed by unexpected key: {}, expected: {}. {} != {}",
                 fc::json::to_log_string(keys), fc::json::to_log_string(valid_block_signing_authority),
                 relevant_sig_count, keys.size());

      SYS_ASSERT(is_satisfied, wrong_signing_key,
                 "block signatures {} do not satisfy the block signing authority: {}",
                 fc::json::to_log_string(keys), fc::json::to_log_string(valid_block_signing_authority));
   }

   /// Checks the producer signatures of `block`, whose id is `block_id`, against the signing authority of the producer
   /// that `prev`, the state of the block before it, schedules for its timestamp. The one place that picks the
   /// authority, for the check as a block state is built and for the check deferred to block_state::verify_signee.
   inline void verify_scheduled_signee(const block_header_state& prev, const signed_block& block,
                                       const block_id_type& block_id) {
      verify_signee(block.producer_signatures, block_id, prev.get_producer_for_block_at(block.timestamp).authority);
   }

   // SYS_ASSERTs if signature does not validate
   inline bool verify_block_sig(const block_header_state& prev, const signed_block_ptr& block, bool skip_validate_signee) {
      if (!skip_validate_signee)
         verify_scheduled_signee(prev, *block, block->calculate_id());
      return true;
   };

   void sign(signed_block& block, const block_id_type& block_id,
             const signer_callback_type& signer, const block_signing_authority& valid_block_signing_authority) {
      auto sigs = signer(block_id);

      SYS_ASSERT(!sigs.empty(), no_block_signatures, "Signer returned no signatures");
      block.producer_signatures = std::move(sigs);

      verify_signee(block.producer_signatures, block_id, valid_block_signing_authority);
   }

} // namespace detail

using namespace sysio::chain::detail;

// ASSUMPTION FROM controller_impl::apply_block = all untrusted blocks will have their signatures pre-validated here,
// or, for a block staged during sync (controller::accept_block), by verify_signee in its chunk's checks before it
// enters the fork database
block_state::block_state(const block_header_state& prev, signed_block_ptr b, const protocol_feature_set& pfs,
                         const validator_t& validator, bool skip_validate_signee, const block_ref& parent_block_ref)
   : block_header_state((verify_block_sig(prev, b, skip_validate_signee), prev.next(*b, validator, parent_block_ref)))
   , block(std::move(b))
   , strong_digest(compute_finality_digest())
   , weak_digest(create_weak_digest(strong_digest))
   , aggregating_qc(active_finalizer_policy, pending_finalizer_policy ? pending_finalizer_policy->second : finalizer_policy_ptr{})
{
}

block_state::block_state(const block_header_state&                bhs,
                         deque<transaction_metadata_ptr>&&        trx_metas,
                         deque<transaction_receipt>&&             trx_receipts,
                         const std::optional<valid_t>&            valid,
                         const std::optional<qc_t>&               qc,
                         const signer_callback_type&              signer,
                         const block_signing_authority&           valid_block_signing_authority,
                         const digest_type&                       action_mroot)
   : block_header_state(bhs)
   , block()
   , strong_digest(compute_finality_digest())
   , weak_digest(create_weak_digest(strong_digest))
   , aggregating_qc(active_finalizer_policy, pending_finalizer_policy ? pending_finalizer_policy->second : finalizer_policy_ptr{})
   , valid(valid)
   , pub_keys_recovered(true) // called by produce_block so signature recovery of trxs must have been done
   , cached_trxs(std::move(trx_metas))
   , action_mroot(action_mroot)
{
   mutable_block_ptr new_block = signed_block::create_mutable_block(signed_block_header{bhs.header});
   new_block->transactions = std::move(trx_receipts);

   if( qc ) {
      fc_dlog(vote_logger, "integrate qc {} into block {} {}", qc->to_qc_claim(), block_num(), id());
      new_block->qc = *qc;
   }

   sign(*new_block, block_id, signer, valid_block_signing_authority);

   block = signed_block::create_signed_block(std::move(new_block));
}

std::shared_ptr<block_state> block_state::create_genesis_block(const genesis_state& g) {
   auto result_ptr = std::make_shared<block_state>();
   auto& result = *result_ptr;

   // set block_header_state data ----
   result.header.qc_claim = {0, false};

   result.activated_protocol_features = std::make_shared<protocol_feature_activation_set>(); // no activated protocol features in genesis
   result.header.timestamp = g.initial_timestamp;
   result.block_id = result.header.calculate_id();

   ilog("Using initial finalizer key: {}", g.initial_finalizer_key.to_string());
   result.active_finalizer_policy = std::make_shared<finalizer_policy>( 1u, 1u, std::vector<finalizer_authority>{{"sysio", 1u, g.initial_finalizer_key}} );
   result.core = finality_core::create_core_for_genesis_block(result.block_id, result.timestamp());
   result.last_pending_finalizer_policy_digest = fc::sha256::hash(*result.active_finalizer_policy);
   result.last_pending_finalizer_policy_start_timestamp = result.timestamp();

   result.active_proposer_policy = std::make_shared<proposer_policy>(proposer_policy{g.initial_timestamp, { 0, { producer_authority{sysio::chain::config::system_account_name, block_signing_authority_v0{ 1, {{g.initial_key, 1}} } } } }});
   result.latest_proposed_proposer_policy = {}; // none pending at IF genesis block
   result.latest_pending_proposer_policy = {}; // none pending at IF genesis block
   result.proposed_finalizer_policies = {}; // none proposed at IF genesis block
   result.pending_finalizer_policy = std::nullopt; // none pending at IF genesis block
   result.finalizer_policy_generation = 1;
   result.header_exts = result.header.validate_and_extract_header_extensions();


   // set block_state data ----
   result.block = signed_block::create_signed_block(signed_block::create_mutable_block(signed_block_header{result.header}));
   result.strong_digest = result.compute_finality_digest(); // all block_header_state data populated in result at this point
   result.weak_digest = create_weak_digest(result.strong_digest);

   // aggregating_qc will not be used in the genesis block as finalizers will not vote on it, but still create it for consistency.
   result.aggregating_qc = aggregating_qc_t{result.active_finalizer_policy, finalizer_policy_ptr{}};

   // build leaf_node and validation_tree
   valid_t::finality_leaf_node_t leaf_node {
      .block_num        = result.block_num(),
      .timestamp        = result.timestamp(),
      .parent_timestamp = block_timestamp_type(), // for the genesis block, the parent_timestamp is the the earliest representable timestamp.
      .finality_digest  = result.strong_digest,
      .action_mroot     = {}
   };

   // construct valid structure
   incremental_merkle_tree validation_tree;
   validation_tree.append(fc::sha256::hash(leaf_node));
   result.valid = valid_t {
      .validation_tree   = validation_tree,
      .validation_mroots = { validation_tree.get_root() }
   };

   result.validated.store(true);
   result.pub_keys_recovered = true;
   result.cached_trxs = {};
   result.action_mroot = {};
   result.base_digest = {}; // calculated on demand in get_finality_data()

   return result_ptr;
};

block_state::block_state(snapshot_detail::snapshot_block_state_v1&& sbs)
   : block_header_state {
         .block_id                        = sbs.block_id,
         .header                          = std::move(sbs.header),
         .activated_protocol_features     = std::move(sbs.activated_protocol_features),
         .core                            = std::move(sbs.core),
         .active_finalizer_policy         = std::move(sbs.active_finalizer_policy),
         .active_proposer_policy          = std::move(sbs.active_proposer_policy),
         .latest_proposed_proposer_policy = std::move(sbs.latest_proposed_proposer_policy),
         .latest_pending_proposer_policy  = std::move(sbs.latest_pending_proposer_policy),
         .proposed_finalizer_policies     = std::move(sbs.proposed_finalizer_policies),
         .pending_finalizer_policy        = std::move(sbs.pending_finalizer_policy),
         .latest_qc_claim_block_active_finalizer_policy = std::move(sbs.latest_qc_claim_block_active_finalizer_policy),
         .finalizer_policy_generation     = sbs.finalizer_policy_generation,
         .last_pending_finalizer_policy_digest = sbs.last_pending_finalizer_policy_digest,
         .last_pending_finalizer_policy_start_timestamp = sbs.last_pending_finalizer_policy_start_timestamp
      }
   // strong_digest / weak_digest / aggregating_qc are value-initialized here and
   // assigned their real values in the body after null-guards. compute_finality_digest()
   // and aggregating_qc_sig_t's ctor both dereference active_finalizer_policy; a
   // tampered snapshot with null pointers would crash inside the member init list
   // before we could SYS_ASSERT on them. Explicit {} forces value-init (matters for
   // weak_digest_t = std::array<uint8_t,N>, whose default-init leaves bytes
   // indeterminate).
   , strong_digest{}
   , weak_digest{}
   , aggregating_qc{}
   , valid(std::move(sbs.valid))
{
   // The stored block_id is taken from the snapshot bytes. calculate_id() is a pure
   // function of header content (excluding producer_signature), so the two MUST agree
   // for a well-formed block_state. Without this check a tampered snapshot can plant
   // a block_id that disagrees with the header, and downstream fork_db indexing and
   // any id() consumer would then treat the forged value as authoritative.
   {
      const auto computed_id = header.calculate_id();
      SYS_ASSERT(block_id == computed_id, snapshot_exception,
                 "snapshot block_id {} does not match header.calculate_id() {}",
                 block_id, computed_id);
   }

   // A snapshot restores the header directly, so its finalizer diff never goes through apply_diff().
   if (const auto& diff = header.new_finalizer_policy_diff) {
      for (const auto& [index, finalizer] : diff->finalizers_diff.insert_indexes) {
         try {
            FC_ASSERT(finalizer.check_key().public_key.valid(), "public_key must not be the identity point");
         } catch (const fc::exception& e) {
            SYS_THROW(snapshot_exception, "snapshot: invalid finalizer key at header diff index {}: {}",
                      index, e.top_message());
         }
      }
   }

   // Snapshots are never taken of the genesis block: the genesis state is reconstructable
   // from genesis_state via controller::initialize_blockchain_state, so the snapshot-load
   // path is reserved for resuming from a running chain head. Rejecting block_num() == 1
   // here also closes a class of bypass attacks where a tampered snapshot installs a
   // synthetic "genesis-shaped" core (refs={}, single src==tgt link) on a non-genesis
   // block to make the qc_claim consistency check below indistinguishable from genesis.
   // controller asserts blog.first_block_num() == 1 at block-log load time, so block 1 is
   // the canonical genesis block number.
   SYS_ASSERT(block_num() != 1, snapshot_exception,
              "snapshots of the genesis block are not supported; initialize from genesis_state instead");

   // fc::raw::unpack<shared_ptr<T>> permits null via a leading bool; a tampered
   // snapshot can plant nulls in any of these slots. Null-check BEFORE any code
   // dereferences them (compute_finality_digest / aggregating_qc construction /
   // policy validate() calls all require non-null pointers). activated_protocol_features
   // is reached through compute_base_digest() from compute_finality_digest() below.
   SYS_ASSERT(activated_protocol_features, snapshot_exception, "activated_protocol_features must not be null");
   SYS_ASSERT(active_finalizer_policy, snapshot_exception, "active_finalizer_policy must not be null");
   SYS_ASSERT(active_proposer_policy, snapshot_exception, "active_proposer_policy must not be null");
   if (pending_finalizer_policy) {
      SYS_ASSERT(pending_finalizer_policy->second, snapshot_exception,
                 "pending_finalizer_policy must not contain a null policy");
   }
   for (const auto& [_, pol] : proposed_finalizer_policies) {
      SYS_ASSERT(pol, snapshot_exception, "proposed_finalizer_policies entry must not be null");
   }

   // Snapshot hardening: validate finality_core invariants BEFORE computing digests.
   // compute_finality_digest() calls core.latest_qc_claim() (asserts !links.empty()) and
   // core.get_block_reference() (asserts bounds on refs); an empty or malformed core
   // would assert/segfault inside the digest path before we could throw snapshot_exception.
   core.validate_snapshot();

   // Now safe to compute state that depends on active_finalizer_policy / activated_protocol_features / core.
   strong_digest  = compute_finality_digest();
   weak_digest    = create_weak_digest(strong_digest);
   aggregating_qc = aggregating_qc_t{
      active_finalizer_policy,
      pending_finalizer_policy ? pending_finalizer_policy->second : finalizer_policy_ptr{}
   };

   header_exts = header.validate_and_extract_header_extensions();

   // Verify the core agrees with the header on which block this state represents.
   // finality_core::current_block_num() comes from links.back().source_block_num, while
   // block_num() comes from the header. validate_snapshot only enforces the core's internal
   // invariants; without this check a tampered snapshot can pair a block-N header/id with a
   // structurally valid core for block M. The valid_t size check below uses
   // core.current_block_num(), so a matching-sized validation_mroots vector silently agrees
   // with the tampered core and the disagreement with the header goes undetected.
   SYS_ASSERT(core.current_block_num() == block_num(), snapshot_exception,
              "snapshot block_state core.current_block_num {} does not match header.block_num {}",
              core.current_block_num(), block_num());

   // core.latest_qc_claim() is the authoritative reference for downstream QC-claim checks
   // (see verify_basic_proper_block_invariants). For every non-genesis block it equals
   // header.qc_claim by construction (finality_core::next sets latest_qc_claim from the
   // header's claim). The genesis case (core {1,false} vs header {0,false}) is already
   // rejected above as block_num() == 1.
   SYS_ASSERT(core.latest_qc_claim() == header.qc_claim, snapshot_exception,
              "snapshot block_state core.latest_qc_claim {} does not match header.qc_claim {}",
              core.latest_qc_claim(), header.qc_claim);

   // Snapshot hardening: validate finalizer and proposer policies.
   // Uses the shared validate() methods (same checks the set_finalizers /
   // set_proposed_producers intrinsics enforce); rewraps as snapshot_exception.
   auto validate_fin_pol = [](const finalizer_policy& p, const char* which) {
      try { p.validate(); }
      catch (const invalid_finalizer_policy_exception& e) {
         SYS_THROW(snapshot_exception, "snapshot: {} finalizer policy invalid: {}", which, e.top_message());
      }
   };
   auto validate_prop_pol = [](const proposer_policy& p, const char* which) {
      try { p.validate(); }
      catch (const producer_schedule_exception& e) {
         SYS_THROW(snapshot_exception, "snapshot: {} proposer policy invalid: {}", which, e.top_message());
      }
   };
   validate_fin_pol(*active_finalizer_policy, "active");
   if (pending_finalizer_policy) {
      validate_fin_pol(*pending_finalizer_policy->second, "pending");
   }
   for (const auto& [_, pol] : proposed_finalizer_policies) {
      validate_fin_pol(*pol, "proposed");
   }
   if (latest_qc_claim_block_active_finalizer_policy) {
      validate_fin_pol(*latest_qc_claim_block_active_finalizer_policy, "latest_qc_claim_block_active");
   }
   validate_prop_pol(*active_proposer_policy, "active");
   if (latest_proposed_proposer_policy) {
      validate_prop_pol(*latest_proposed_proposer_policy, "latest_proposed");
   }
   if (latest_pending_proposer_policy) {
      validate_prop_pol(*latest_pending_proposer_policy, "latest_pending");
   }

   // Snapshot hardening: validate valid_t. A snapshot is never taken at genesis, so
   // every snapshot block_state must carry a valid_t (finality-tree) structure. A null
   // valid is a tampered or truncated snapshot; without this check get_validation_mroot()
   // would later return an empty digest (after a debug-only assert) and the corruption
   // would surface only indirectly as a finality_mroot mismatch in apply_block.
   SYS_ASSERT(valid, snapshot_exception, "snapshot block_state must have a valid_t finality structure");
   valid->validation_tree.validate_snapshot();
   auto expected_size = core.current_block_num() - core.last_final_block_num() + 1;
   SYS_ASSERT(valid->validation_mroots.size() == expected_size, snapshot_exception,
              "valid_t.validation_mroots size ({}) != expected ({})",
              valid->validation_mroots.size(), expected_size);
}

deque<transaction_metadata_ptr> block_state::extract_trxs_metas() {
   pub_keys_recovered = false;
   auto result = std::move(cached_trxs);
   cached_trxs.clear();
   return result;
}

void block_state::set_trxs_metas( deque<transaction_metadata_ptr>&& trxs_metas, bool keys_recovered ) {
   pub_keys_recovered = keys_recovered;
   cached_trxs = std::move( trxs_metas );
}

// Called from vote threads
aggregate_vote_result_t block_state::aggregate_vote(uint32_t connection_id, const vote_message& vote) {
   auto finalizer_digest = vote.strong ? strong_digest.to_uint8_span() : std::span<const uint8_t>(weak_digest);
   return aggregating_qc.aggregate_vote(connection_id, vote, block_id, finalizer_digest);
}

// Only used for testing
vote_status_t block_state::has_voted(const bls_public_key& key) const {
   return aggregating_qc.has_voted(key);
}

// Called from net threads
void block_state::verify_qc_signatures(const qc_t& qc) const {
   finalizer_policies_t policies = get_finalizer_policies(qc.block_num); // get policies active at claimed block number
   qc.verify_signatures(policies);
}

// Called from net threads
void block_state::verify_qc_basic(const qc_t& qc) const {
   finalizer_policies_t policies = get_finalizer_policies(qc.block_num); // get policies active at claimed block number
   qc.verify_basic(policies);
}

void block_state::verify_qc(const qc_t& qc) const {
   finalizer_policies_t policies = get_finalizer_policies(qc.block_num); // get policies active at claimed block number
   qc.verify_basic(policies);
   qc.verify_signatures(policies);
}

void block_state::verify_signee(const block_header_state& prev) const {
   detail::verify_scheduled_signee(prev, *block, id());
}

qc_claim_t block_state::extract_qc_claim() const {
   return header.qc_claim;
}

valid_t block_state::new_valid(const block_header_state& next_bhs, const digest_type& action_mroot, const digest_type& strong_digest) const {
   assert(valid);
   assert(next_bhs.core.last_final_block_num() >= core.last_final_block_num());
   assert(!strong_digest.empty());

   // Copy parent's validation_tree and validation_mroots.
   auto start = next_bhs.core.last_final_block_num() - core.last_final_block_num();
   valid_t next_valid {
      .validation_tree = valid->validation_tree,
      // Trim roots from the front end, up to block number `next_bhs.core.last_final_block_num()`
      .validation_mroots = { valid->validation_mroots.cbegin() + start, valid->validation_mroots.cend() }
   };

   // construct block's finality leaf node.
   valid_t::finality_leaf_node_t leaf_node{
      .block_num        = next_bhs.block_num(),
      .timestamp        = next_bhs.timestamp(),
      .parent_timestamp = timestamp(),
      .finality_digest  = strong_digest,
      .action_mroot     = action_mroot
   };

   auto leaf_node_digest = fc::sha256::hash(leaf_node);

   // append new finality leaf node digest to validation_tree
   next_valid.validation_tree.append(leaf_node_digest);

   // append the root of the new Validation Tree to validation_mroots.
   next_valid.validation_mroots.emplace_back(next_valid.validation_tree.get_root());

   // post condition of validation_mroots
   assert(next_valid.validation_mroots.size() == (next_bhs.block_num() - next_bhs.core.last_final_block_num() + 1));

   return next_valid;
}

digest_type block_state::get_validation_mroot(block_num_type target_block_num) const {
   if (!valid) {
      // The only legitimate case where a block_state has no valid structure is
      // the Savanna genesis core (created without a finality tree). Any other
      // null-valid is a construction or serialization bug; catching it here
      // produces a clearer failure than the downstream finality_mroot mismatch
      // apply_block would report.
      assert(core.is_genesis_core());
      return digest_type{};
   }

   assert(valid->validation_mroots.size() > 0);
   auto low  = core.last_final_block_num();
   auto high = low + valid->validation_mroots.size();
   SYS_ASSERT(low <= target_block_num && target_block_num < high, block_validate_exception,
              "target_block_num {} is outside of range of {} and {}",
              target_block_num, low, high);

   return valid->validation_mroots[target_block_num - low];
}

digest_type block_state::get_finality_mroot_claim(const qc_claim_t& qc_claim) const {
   auto next_core_metadata = core.next_metadata(qc_claim);

   // For proper IF blocks that do not have an associated Finality Tree defined
   if (core.is_genesis_block_num(next_core_metadata.latest_qc_claim_block_num)) {
      return digest_type{};
   }

   return get_validation_mroot(next_core_metadata.latest_qc_claim_block_num);
}

finality_data_t block_state::get_finality_data() {
   if (!base_digest) {
      base_digest = compute_base_digest(); // cache it
   }

   auto latest_qc_claim_block_num = core.latest_qc_claim().block_num;
   block_ref blk_ref{};  // Savanna Genesis does not have block_ref
   std::optional<finalizer_policy_with_string_key> pending_fin_pol;

   if (is_savanna_genesis_block()) {
      // For Genesis Block, use the active finalizer policy which went through
      // proposed to pending to active in the single block.
      pending_fin_pol = finalizer_policy_with_string_key(*active_finalizer_policy);
   } else {
      // Check if there is a finalizer policy promoted to pending in the block
      if (pending_finalizer_policy.has_value() && pending_finalizer_policy->first == block_num()) {
         // The `first` element of `pending_finalizer_policy` pair is the block number
         // when the policy becomes pending
         pending_fin_pol = finalizer_policy_with_string_key(*pending_finalizer_policy->second);
      }

      blk_ref = core.get_block_reference(latest_qc_claim_block_num);
   }

   return {
      // major_version and minor_version take the default values set by finality_data_t definition
      .active_finalizer_policy_generation       = active_finalizer_policy->generation,
      .action_mroot                             = action_mroot,
      .reversible_blocks_mroot                  = core.get_reversible_blocks_mroot(),
      .latest_qc_claim_block_num                = latest_qc_claim_block_num,
      .latest_qc_claim_finality_digest          = blk_ref.finality_digest,
      .latest_qc_claim_timestamp                = blk_ref.timestamp,
      .base_digest                              = *base_digest,
      .pending_finalizer_policy                 = std::move(pending_fin_pol),
      .last_pending_finalizer_policy_generation = get_last_pending_finalizer_policy().generation
   };
}

} /// sysio::chain
