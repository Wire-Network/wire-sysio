#include <sysio/chain/deferred_qc_verifier.hpp>

#include <fc/crypto/bls_utils.hpp>
#include <fc/exception/exception.hpp>
#include <fc/log/logger.hpp>
#include <fc/scoped_exit.hpp>

#include <boost/asio/post.hpp>

#include <span>

namespace sysio::chain {

deferred_qc_verifier::deferred_qc_verifier(const deferred_qc_config& config, boost::asio::io_context& executor,
                                           uint16_t max_workers, released_handler_t on_released,
                                           shutdown_handler_t on_shutdown, failed_handler_t on_failed)
   : config_(config)
   , executor_(executor)
   , max_workers_(max_workers)
   , on_released_(std::move(on_released))
   , on_shutdown_(std::move(on_shutdown))
   , min_block_age_us_(config.min_block_age.count())
   , on_failed_(std::move(on_failed)) {
   const std::optional<std::string> invalid = config_.validation_error();
   SYS_ASSERT(!invalid, misc_exception, "invalid deferred QC verification settings: {}", invalid.value_or(""));
   SYS_ASSERT(max_workers_ > 0, misc_exception, "deferred QC verification needs at least one worker");
   SYS_ASSERT(on_released_, misc_exception, "deferred QC verifier needs its released handler");
   SYS_ASSERT(on_shutdown_, misc_exception, "deferred QC verifier needs its shutdown handler");
}

void deferred_qc_verifier::set_failure_handler(failed_handler_t on_failed) {
   std::lock_guard g(mtx_);
   on_failed_ = std::move(on_failed);
}

deferred_qc_verifier::~deferred_qc_verifier() {
   try {
      finish_at_shutdown();
   }
   FC_LOG_AND_DROP("finishing deferred QC verification at shutdown")
}

void deferred_qc_verifier::finish_at_shutdown() {
   bool drain = false;
   {
      std::unique_lock lk(mtx_);
      on_failed_ = {}; // what it calls may be gone
      drain = !stopped_;
      stop_workers(lk);
      if (drain && active_nodes_ > 0)
         ilog("finishing deferred QC checks of {} blocks before shutdown", active_nodes_);
   }
   // The workers are done, and the executor may have stopped: the outstanding checks run on this thread. Whatever
   // they leave unchecked, failing to finish included, goes to the shutdown handler below.
   try {
      const fc::time_point deadline = fc::time_point::now() + shutdown_drain_limit;
      while (drain && fc::time_point::now() < deadline) {
         std::vector<work_item_t> batch;
         {
            std::lock_guard g(mtx_);
            batch = take_batch();
         }
         if (batch.empty())
            break;
         apply_outcomes(batch, check_batch(batch));
      }
   }
   FC_LOG_AND_DROP("finishing deferred QC checks at shutdown")

   std::vector<block_state_ptr> roots;
   metrics_t                    final_metrics;
   {
      std::lock_guard g(mtx_);
      roots         = tracked_roots();
      final_metrics = metrics_;
   }
   if (!roots.empty()) {
      if (final_metrics.unverified_blocks > 0)
         wlog("deferred QC checks of {} blocks did not finish before shutdown, removing the blocks past the verified "
              "point", final_metrics.unverified_blocks);
      on_shutdown_(roots);
   }
   if (final_metrics.qcs_verified + final_metrics.qcs_failed > 0)
      log_metrics(final_metrics);
}

void deferred_qc_verifier::stop_workers(std::unique_lock<std::mutex>& lk) {
   stopped_ = true;
   cv_.notify_all();
   // A worker task posted but not started returns at once when it runs; one checking a batch finishes it first. A
   // stopped executor runs no task again, and may hold posted ones forever.
   while (running_workers_ > 0 || (posted_workers_ > 0 && !executor_.stopped()))
      cv_.wait_for(lk, wait_poll_interval);
}

bool deferred_qc_verifier::should_defer(block_timestamp_type timestamp, fc::time_point now) const {
   return now - timestamp.to_time_point() >= fc::microseconds(min_block_age_us_.load());
}

void deferred_qc_verifier::set_min_block_age(fc::microseconds age) {
   SYS_ASSERT(age.count() >= 0, misc_exception, "the minimum block age cannot be negative");
   min_block_age_us_ = age.count();
}

bool deferred_qc_verifier::wait_for(const std::function<bool()>& done, const std::function<bool()>& stop_waiting) {
   std::unique_lock lk(mtx_);
   for (;;) {
      if (stopped_)
         return false;
      if (done())
         return true;
      if (stop_waiting && stop_waiting())
         return false;
      cv_.wait_for(lk, wait_poll_interval);
   }
}

bool deferred_qc_verifier::wait_for_capacity(const std::function<bool()>& stop_waiting) {
   return wait_for([this]() { return active_nodes_ < config_.max_unverified_blocks; }, stop_waiting);
}

bool deferred_qc_verifier::wait_until_drained(const std::function<bool()>& stop_waiting) {
   if (!wait_for([this]() { return active_nodes_ == 0; }, stop_waiting))
      return false;
   // A worker updates the tracker and runs the handlers within one hold of release_mtx_: once it is free, the handlers
   // of the last released blocks have returned.
   std::lock_guard release_guard(release_mtx_);
   return true;
}

std::optional<bls12_381::g1> deferred_qc_verifier::batch_key_of(const qc_check_t& check) {
   const qc_t& qc = check.qc;
   if (!qc.is_strong() || qc.pending_policy_sig || check.policies.pending_finalizer_policy ||
       !qc.active_policy_sig.strong_votes)
      return {};
   return aggregate_voter_public_keys(*check.policies.active_finalizer_policy, *qc.active_policy_sig.strong_votes);
}

deferred_qc_verifier::track_result_t deferred_qc_verifier::track(const block_state_ptr& bsp,
                                                                 std::optional<qc_check_t> check) {
   assert(bsp);
   const block_id_type& id = bsp->id();
   std::optional<work_item_t> pending;
   if (check) {
      std::optional<bls12_381::g1> key = batch_key_of(*check);
      pending.emplace(work_item_t{.id = id, .check = std::move(*check), .batch_key = std::move(key)});
   }

   std::lock_guard g(mtx_);
   if (auto same = nodes_.find(id); same != nodes_.end())
      return is_active(same->second) ? track_result_t::already_tracked : track_result_t::rejected;
   auto parent = nodes_.find(bsp->previous());
   if (parent != nodes_.end() && !is_active(parent->second))
      return track_result_t::rejected;
   if (!pending && parent == nodes_.end())
      return track_result_t::released;

   const status_t status = pending ? status_t::waiting : status_t::passed;
   if (parent != nodes_.end())
      parent->second.children.push_back(id);
   nodes_.emplace(id, node_t{.bsp = bsp, .status = status, .pending = std::move(pending), .children = {}});
   ++active_nodes_;
   metrics_.unverified_blocks = active_nodes_;
   return track_result_t::held;
}

void deferred_qc_verifier::untrack(const block_id_type& id) {
   std::lock_guard release_guard(release_mtx_);
   std::vector<block_state_ptr> released;
   {
      std::lock_guard g(mtx_);
      auto it = nodes_.find(id);
      if (it == nodes_.end())
         return;
      if (auto parent = nodes_.find(it->second.bsp->previous()); parent != nodes_.end())
         std::erase(parent->second.children, id);
      if (is_active(it->second))
         --active_nodes_;
      // A child tracked meanwhile builds on the copy of `id` that entered the fork database instead, which this
      // tracker does not hold: it waits only for its own check now.
      const std::vector<block_id_type> children = std::move(it->second.children);
      nodes_.erase(it);
      for (const block_id_type& child : children)
         release_from(child, released);
      metrics_.unverified_blocks = active_nodes_;
   }
   cv_.notify_all();
   for (const block_state_ptr& bsp : released) {
      try {
         on_released_(bsp);
      }
      FC_LOG_AND_DROP("releasing block {} {} at the deferred QC verified point", bsp->block_num(), bsp->id());
   }
}

void deferred_qc_verifier::submit(const block_id_type& id) {
   std::lock_guard g(mtx_);
   auto it = nodes_.find(id);
   if (it == nodes_.end() || !it->second.pending)
      return;
   queue_.push_back(std::move(*it->second.pending));
   it->second.pending.reset();
   maybe_start_worker();
}

bool deferred_qc_verifier::is_unverified(const block_id_type& id) const {
   std::lock_guard g(mtx_);
   return nodes_.contains(id);
}

bool deferred_qc_verifier::is_rejected(const block_id_type& id) const {
   std::lock_guard g(mtx_);
   auto it = nodes_.find(id);
   return it != nodes_.end() && !is_active(it->second);
}

std::vector<block_state_ptr> deferred_qc_verifier::tracked_roots() const {
   std::vector<block_state_ptr> roots;
   for (const auto& [id, node] : nodes_) {
      if (!nodes_.contains(node.bsp->previous()))
         roots.push_back(node.bsp);
   }
   return roots;
}

block_state_ptr deferred_qc_verifier::verified_tip() const {
   std::lock_guard g(mtx_);
   return verified_tip_;
}

std::optional<block_id_type> deferred_qc_verifier::lib_target(block_num_type lib_num,
                                                              const block_id_type& pending_lib_id) const {
   bool            tracking = false;
   block_state_ptr verified;
   {
      std::lock_guard g(mtx_);
      tracking = !nodes_.empty();
      verified = verified_tip_;
   }
   if (!tracking)
      return pending_lib_id;
   if (!verified)
      return {};
   // a block state's finality core does not change once it is built: read without the lock
   const block_num_type verified_final = verified->core.last_final_block_num();
   if (verified_final <= lib_num || verified_final >= verified->block_num())
      return {};
   if (verified_final >= block_header::num_from_id(pending_lib_id))
      return pending_lib_id;
   // Walking the head branch down to LIB costs as many steps as LIB trails the head, which grows with the blocks past
   // the verified point: move LIB by lib_step blocks at least.
   if (verified_final < lib_num + lib_step)
      return {};
   return verified->core.get_block_reference(verified_final).block_id;
}

void deferred_qc_verifier::record_verified(const block_state_ptr& bsp) {
   std::lock_guard g(mtx_);
   raise_verified_tip(bsp);
}

void deferred_qc_verifier::reset_verified_tip() {
   std::lock_guard g(mtx_);
   verified_tip_.reset();
}

void deferred_qc_verifier::raise_verified_tip(const block_state_ptr& bsp) {
   if (!verified_tip_ || bsp->block_num() > verified_tip_->block_num())
      verified_tip_ = bsp;
}

bool deferred_qc_verifier::has_failures() const {
   std::lock_guard g(mtx_);
   return !failed_.empty();
}

std::vector<block_state_ptr> deferred_qc_verifier::failed_blocks() const {
   std::lock_guard g(mtx_);
   std::vector<block_state_ptr> result;
   result.reserve(failed_.size());
   for (const auto& id : failed_) {
      if (auto it = nodes_.find(id); it != nodes_.end())
         result.push_back(it->second.bsp);
   }
   return result;
}

bool deferred_qc_verifier::forget_branch(const block_id_type& id) {
   bool forgot = false;
   {
      std::lock_guard g(mtx_);
      if (nodes_.contains(id)) {
         forgot = erase_branch(id);
      } else {
         // `id` is not tracked, but its children may be: a tracked block's parent need not be tracked
         std::vector<block_id_type> children;
         for (const auto& [child_id, node] : nodes_) {
            if (node.bsp->previous() == id)
               children.push_back(child_id);
         }
         for (const auto& child : children)
            forgot = erase_branch(child) || forgot;
      }
      std::erase(failed_, id);
      metrics_.unverified_blocks = active_nodes_;
   }
   cv_.notify_all();
   return forgot;
}

bool deferred_qc_verifier::erase_branch(const block_id_type& id) {
   auto first = nodes_.find(id);
   if (first == nodes_.end())
      return false;
   if (auto parent = nodes_.find(first->second.bsp->previous()); parent != nodes_.end())
      std::erase(parent->second.children, id);
   std::vector<block_id_type> stack{id};
   while (!stack.empty()) {
      const block_id_type cur = stack.back();
      stack.pop_back();
      auto it = nodes_.find(cur);
      if (it == nodes_.end())
         continue;
      stack.insert(stack.end(), it->second.children.begin(), it->second.children.end());
      if (is_active(it->second))
         --active_nodes_;
      if (it->second.status == status_t::failed)
         std::erase(failed_, cur);
      nodes_.erase(it);
   }
   return true;
}

deferred_qc_verifier::metrics_t deferred_qc_verifier::metrics() const {
   std::lock_guard g(mtx_);
   return metrics_;
}

void deferred_qc_verifier::testing_pause(bool pause) {
   {
      std::lock_guard g(mtx_);
      paused_ = pause;
      for (uint16_t i = 0; !paused_ && i < max_workers_; ++i)
         maybe_start_worker();
   }
   cv_.notify_all();
}

void deferred_qc_verifier::stop() {
   std::unique_lock lk(mtx_);
   queue_.clear();
   stop_workers(lk);
}

bool deferred_qc_verifier::is_waiting(const block_id_type& id) const {
   auto it = nodes_.find(id);
   return it != nodes_.end() && it->second.status == status_t::waiting;
}

void deferred_qc_verifier::maybe_start_worker() {
   if (stopped_ || paused_ || queue_.empty() || posted_workers_ >= max_workers_)
      return;
   ++posted_workers_;
   boost::asio::post(executor_, [this]() { run_worker(); });
}

void deferred_qc_verifier::run_worker() {
   std::vector<work_item_t> batch;
   {
      std::lock_guard g(mtx_);
      if (!stopped_ && !paused_)
         batch = take_batch();
      if (batch.empty()) {
         --posted_workers_;
         cv_.notify_all();
         return;
      }
      ++running_workers_;
   }
   // However this task ends, it is no longer running: the destructor waits for that. The next batch is a new task,
   // behind whatever else was posted to the shared pool meanwhile.
   auto finished = fc::make_scoped_exit([this]() {
      std::lock_guard g(mtx_);
      --running_workers_;
      --posted_workers_;
      maybe_start_worker();
      cv_.notify_all(); // under mtx_: once a waiter sees the counts, this task no longer touches the verifier
   });
   try {
      apply_outcomes(batch, check_batch(batch));
   } catch (...) {
      // e.g. bad_alloc: leave the unfinished checks queued rather than strand their blocks
      try {
         throw;
      } catch (const fc::exception& e) {
         elog("deferred QC verification worker failed, requeueing {} QC checks: {}", batch.size(), e.to_detail_string());
      } catch (const std::exception& e) {
         elog("deferred QC verification worker failed, requeueing {} QC checks: {}", batch.size(), e.what());
      } catch (...) {
         elog("deferred QC verification worker failed, requeueing {} QC checks: unknown exception", batch.size());
      }
      std::lock_guard g(mtx_);
      requeue(std::move(batch));
   }
}

void deferred_qc_verifier::requeue(std::vector<work_item_t>&& batch) {
   for (auto it = batch.rbegin(); it != batch.rend(); ++it) {
      if (is_waiting(it->id))
         queue_.push_front(std::move(*it));
   }
}

std::vector<deferred_qc_verifier::work_item_t> deferred_qc_verifier::take_batch() {
   std::vector<work_item_t> batch;
   while (!queue_.empty()) {
      work_item_t& front = queue_.front();
      if (!is_waiting(front.id)) { // its block left the tracker, or an earlier QC on its branch failed
         queue_.pop_front();
         continue;
      }
      if (!batch.empty()) {
         const bool fits = batch.size() < config_.max_batch_size && front.batch_key &&
                           front.batch_key->equal(*batch.front().batch_key);
         if (!fits)
            break;
      }
      batch.push_back(std::move(front));
      queue_.pop_front();
      if (!batch.front().batch_key || config_.max_batch_size == 1)
         break;
   }
   return batch;
}

deferred_qc_verifier::outcome_t deferred_qc_verifier::check_one(const work_item_t& item) {
   try {
      item.check.qc.verify_signatures(item.check.policies);
      return {.passed = true, .error = {}};
   } catch (const fc::exception& e) {
      return {.passed = false, .error = e.to_string()};
   } catch (const std::exception& e) {
      return {.passed = false, .error = e.what()};
   } catch (...) {
      return {.passed = false, .error = "unknown exception checking QC signatures"};
   }
}

deferred_qc_verifier::batch_outcome_t deferred_qc_verifier::check_batch(const std::vector<work_item_t>& batch) const {
   assert(!batch.empty());
   batch_outcome_t result;
   result.outcomes.reserve(batch.size());
   if (batch.size() > 1) {
      // take_batch() batches only QCs whose strong voters aggregate to one key, with no weak votes and no pending
      // policy: each verifies as the active policy's aggregated signature over its block's strong finality digest.
      std::vector<std::span<const uint8_t>> messages;
      std::vector<bls12_381::g2>            signatures;
      messages.reserve(batch.size());
      signatures.reserve(batch.size());
      for (const work_item_t& item : batch) {
         assert(item.batch_key && item.batch_key->equal(*batch.front().batch_key));
         messages.push_back(item.check.policies.finality_digest.to_uint8_span());
         signatures.push_back(item.check.qc.active_policy_sig.sig.jacobian_montgomery_le());
      }
      bool passed = false;
      try {
         passed = fc::crypto::bls::batch_verify_same_key(*batch.front().batch_key, messages, signatures);
      } FC_LOG_AND_DROP("deferred QC batch check of {} QCs failed to run, checking them one at a time", batch.size())
      // e.g. the CSPRNG failed: checking one at a time below decides every QC
      result.batch_checked = true;
      if (passed) {
         result.outcomes.assign(batch.size(), outcome_t{.passed = true, .error = {}});
         return result;
      }
      result.batch_failed = true;
   }
   for (const work_item_t& item : batch)
      result.outcomes.push_back(check_one(item));
   return result;
}

void deferred_qc_verifier::release_from(const block_id_type& id, std::vector<block_state_ptr>& released) {
   std::vector<block_id_type> stack{id};
   while (!stack.empty()) {
      const block_id_type cur = stack.back();
      stack.pop_back();
      auto it = nodes_.find(cur);
      if (it == nodes_.end() || it->second.status != status_t::passed || nodes_.contains(it->second.bsp->previous()))
         continue;
      released.push_back(it->second.bsp);
      raise_verified_tip(it->second.bsp);
      stack.insert(stack.end(), it->second.children.begin(), it->second.children.end());
      --active_nodes_;
      nodes_.erase(it);
   }
}

void deferred_qc_verifier::reject_descendants(const node_t& failed) {
   std::vector<block_id_type> stack(failed.children.begin(), failed.children.end());
   while (!stack.empty()) {
      const block_id_type cur = stack.back();
      stack.pop_back();
      auto it = nodes_.find(cur);
      if (it == nodes_.end())
         continue;
      if (is_active(it->second)) {
         --active_nodes_;
         it->second.status = status_t::rejected;
      }
      stack.insert(stack.end(), it->second.children.begin(), it->second.children.end());
   }
}

void deferred_qc_verifier::apply_outcomes(const std::vector<work_item_t>& batch, const batch_outcome_t& outcome) {
   assert(batch.size() == outcome.outcomes.size());
   std::lock_guard release_guard(release_mtx_);

   std::vector<block_state_ptr>                          released;
   std::vector<std::pair<block_state_ptr, std::string>> failed;
   std::optional<metrics_t>                              progress;
   failed_handler_t                                      on_failed;
   {
      std::lock_guard g(mtx_);
      const uint64_t verified_before = metrics_.qcs_verified;
      if (outcome.batch_checked) {
         ++metrics_.batches;
         metrics_.batched_qcs += batch.size();
         if (outcome.batch_failed)
            ++metrics_.batch_failures;
      } else {
         metrics_.unbatched_qcs += batch.size();
      }
      for (size_t i = 0; i < batch.size(); ++i) {
         auto it = nodes_.find(batch[i].id);
         if (it == nodes_.end() || it->second.status != status_t::waiting)
            continue; // forgotten, or rejected by an earlier failure while it was checked
         if (outcome.outcomes[i].passed) {
            ++metrics_.qcs_verified;
            it->second.status = status_t::passed;
            release_from(batch[i].id, released);
         } else {
            ++metrics_.qcs_failed;
            --active_nodes_;
            it->second.status = status_t::failed;
            failed_.push_back(batch[i].id);
            reject_descendants(it->second);
            failed.emplace_back(it->second.bsp, outcome.outcomes[i].error);
         }
      }
      metrics_.unverified_blocks = active_nodes_;
      if (metrics_.qcs_verified / log_interval_qcs > verified_before / log_interval_qcs)
         progress = metrics_;
      if (!failed.empty())
         on_failed = on_failed_;
   }
   cv_.notify_all();

   for (const block_state_ptr& bsp : released) {
      try {
         on_released_(bsp);
      }
      FC_LOG_AND_DROP("releasing block {} {} at the deferred QC verified point", bsp->block_num(), bsp->id());
   }
   for (const auto& [bsp, error] : failed) {
      elog("deferred QC check failed for block {} {}, its branch will be removed: {}", bsp->block_num(), bsp->id(),
           error);
      if (!on_failed)
         continue;
      try {
         on_failed(bsp->id());
      }
      FC_LOG_AND_DROP("reporting failed deferred QC check of block {} {}", bsp->block_num(), bsp->id());
   }
   if (progress)
      log_metrics(*progress);
}

void deferred_qc_verifier::log_metrics(const metrics_t& m) {
   ilog("deferred QC verification: {} QCs passed, {} failed; {} checked in {} batches (average {}), {} batch "
        "failures, {} checked unbatched; {} blocks past the verified point",
        m.qcs_verified, m.qcs_failed, m.batched_qcs, m.batches, m.batches ? m.batched_qcs / m.batches : 0,
        m.batch_failures, m.unbatched_qcs, m.unverified_blocks);
}

} // namespace sysio::chain
