#include <sysio/chain/qc_batch_verifier.hpp>

#include <sysio/chain/exceptions.hpp>

#include <fc/crypto/bls_utils.hpp>
#include <fc/exception/exception.hpp>
#include <fc/log/logger.hpp>
#include <fc/thread_utils.hpp>

#include <boost/asio/post.hpp>

#include <algorithm>
#include <atomic>
#include <future>

namespace sysio::chain {

qc_batch_verifier::qc_batch_verifier(uint32_t max_batch_size, boost::asio::io_context& pool, uint16_t workers)
   : max_batch_size_(max_batch_size)
   , pool_(pool)
   , workers_(workers) {
   SYS_ASSERT(max_batch_size_ > 0 && max_batch_size_ <= qc_batch_config::max_batch_size_limit, misc_exception,
              "QC batch size {} is outside 1 to {}", max_batch_size_, qc_batch_config::max_batch_size_limit);
   SYS_ASSERT(workers_ > 0, misc_exception, "QC batch verification needs at least one worker");
}

std::optional<bls12_381::g1> qc_batch_verifier::batch_key_of(const qc_check_t& check) {
   const qc_t& qc = check.qc;
   if (!qc.is_strong() || qc.pending_policy_sig || check.policies.pending_finalizer_policy ||
       !qc.active_policy_sig.strong_votes)
      return {};
   return aggregate_voter_public_keys(*check.policies.active_finalizer_policy, *qc.active_policy_sig.strong_votes);
}

std::vector<qc_batch_verifier::batch_t> qc_batch_verifier::make_batches(std::span<const qc_check_t> checks) const {
   std::vector<batch_t> batches;
   for (size_t i = 0; i < checks.size(); ++i) {
      std::optional<bls12_381::g1> key = max_batch_size_ > 1 ? batch_key_of(checks[i]) : std::nullopt;
      if (key && !batches.empty()) {
         batch_t& last = batches.back();
         if (last.key && last.count < max_batch_size_ && last.key->equal(*key)) {
            ++last.count;
            continue;
         }
      }
      batches.push_back(batch_t{.first = i, .count = 1, .key = std::move(key)});
   }
   return batches;
}

bool qc_batch_verifier::check_one(const qc_check_t& check) {
   try {
      check.qc.verify_signatures(check.policies);
      return true;
   } catch (const fc::exception& e) {
      dlog("QC of block {} failed its signature check: {}", check.qc.block_num, e.to_string());
   } catch (const std::exception& e) {
      dlog("QC of block {} failed its signature check: {}", check.qc.block_num, e.what());
   } catch (...) {
      dlog("QC of block {} failed its signature check: unknown exception", check.qc.block_num);
   }
   return false;
}

qc_batch_verifier::batch_outcome_t qc_batch_verifier::check_batch(std::span<const qc_check_t> checks,
                                                                  const batch_t& batch) {
   batch_outcome_t outcome;
   const std::span<const qc_check_t> qcs = checks.subspan(batch.first, batch.count);
   if (qcs.size() > 1) {
      // make_batches() puts only QCs whose strong voters aggregate to one key together, with no weak votes and no
      // pending policy: each verifies as the active policy's aggregated signature over its block's strong digest.
      std::vector<std::span<const uint8_t>> messages;
      std::vector<bls12_381::g2>            signatures;
      messages.reserve(qcs.size());
      signatures.reserve(qcs.size());
      for (const qc_check_t& check : qcs) {
         messages.push_back(check.policies.finality_digest.to_uint8_span());
         signatures.push_back(check.qc.active_policy_sig.sig.jacobian_montgomery_le());
      }
      bool passed = false;
      try {
         passed = fc::crypto::bls::batch_verify_same_key(*batch.key, messages, signatures);
      } FC_LOG_AND_DROP("batch check of {} QCs failed to run, checking them one at a time", qcs.size())
      // e.g. the CSPRNG failed: checking one at a time below decides every QC
      if (passed) {
         outcome.passed.assign(qcs.size(), true);
         return outcome;
      }
      outcome.batch_failed = true;
   }
   outcome.passed.reserve(qcs.size());
   for (const qc_check_t& check : qcs)
      outcome.passed.push_back(check_one(check));
   return outcome;
}

std::future<std::optional<size_t>> qc_batch_verifier::start(std::vector<qc_check_t> checks) {
   auto run     = std::make_shared<run_t>();
   run->checks  = std::move(checks);
   run->batches = make_batches(run->checks);
   run->outcomes.resize(run->batches.size());
   std::future<std::optional<size_t>> result = run->result.get_future();
   if (run->batches.empty()) {
      run->result.set_value(std::nullopt);
      return result;
   }
   run->batches_left = run->batches.size();

   std::lock_guard g(queue_mtx_);
   for (size_t b = 0; b < run->batches.size(); ++b)
      queue_.push_back(queued_batch_t{.run = run, .batch = b});
   // a worker task for each new batch, up to workers_ posted at once
   for (size_t b = 0; b < run->batches.size() && posted_workers_ < workers_; ++b, ++posted_workers_)
      boost::asio::post(pool_, [this]() { work(); });
   return result;
}

void qc_batch_verifier::work() {
   queued_batch_t item;
   {
      std::lock_guard g(queue_mtx_);
      if (queue_.empty()) {
         --posted_workers_;
         return;
      }
      item = std::move(queue_.front());
      queue_.pop_front();
   }
   run_t& run = *item.run;
   try {
      run.outcomes[item.batch] = check_batch(run.checks, run.batches[item.batch]);
   } catch (...) { // e.g. bad_alloc
      std::lock_guard g(run.error_mtx);
      if (!run.error)
         run.error = std::current_exception();
   }
   if (--run.batches_left == 0) { // the run's last batch: report
      if (run.error)
         run.result.set_exception(run.error);
      else
         run.result.set_value(tally(run));
   }

   // the next batch is a new task, behind whatever else was posted to the pool meanwhile
   std::lock_guard g(queue_mtx_);
   if (queue_.empty())
      --posted_workers_;
   else
      boost::asio::post(pool_, [this]() { work(); });
}

std::optional<size_t> qc_batch_verifier::tally(const run_t& run) {
   std::optional<size_t> first_failed;
   qc_batch_metrics      counts;
   for (size_t b = 0; b < run.batches.size(); ++b) {
      const batch_t&         batch   = run.batches[b];
      const batch_outcome_t& outcome = run.outcomes[b];
      if (batch.count > 1) {
         ++counts.batches;
         counts.batched_qcs += batch.count;
         counts.batch_failures += outcome.batch_failed ? 1 : 0;
      } else {
         ++counts.unbatched_qcs;
      }
      for (size_t i = 0; i < batch.count; ++i) {
         if (outcome.passed[i]) {
            ++counts.qcs_verified;
         } else {
            ++counts.qcs_failed;
            if (!first_failed)
               first_failed = batch.first + i;
         }
      }
   }

   // relaxed: a reader that waited for this run's result sees these through the future that carries it
   counters_.qcs_verified.fetch_add(counts.qcs_verified, std::memory_order_relaxed);
   counters_.qcs_failed.fetch_add(counts.qcs_failed, std::memory_order_relaxed);
   counters_.batches.fetch_add(counts.batches, std::memory_order_relaxed);
   counters_.batched_qcs.fetch_add(counts.batched_qcs, std::memory_order_relaxed);
   counters_.batch_failures.fetch_add(counts.batch_failures, std::memory_order_relaxed);
   counters_.unbatched_qcs.fetch_add(counts.unbatched_qcs, std::memory_order_relaxed);
   return first_failed;
}

qc_batch_metrics qc_batch_verifier::metrics() const {
   return qc_batch_metrics{
      .qcs_verified   = counters_.qcs_verified.load(std::memory_order_relaxed),
      .qcs_failed     = counters_.qcs_failed.load(std::memory_order_relaxed),
      .batches        = counters_.batches.load(std::memory_order_relaxed),
      .batched_qcs    = counters_.batched_qcs.load(std::memory_order_relaxed),
      .batch_failures = counters_.batch_failures.load(std::memory_order_relaxed),
      .unbatched_qcs  = counters_.unbatched_qcs.load(std::memory_order_relaxed),
   };
}

void qc_batch_verifier::log_summary() const {
   const qc_batch_metrics m = metrics();
   ilog("staged QC verification: {} QCs passed, {} failed; {} checked in {} batches (average {}), {} batch "
        "failures, {} checked unbatched",
        m.qcs_verified, m.qcs_failed, m.batched_qcs, m.batches, m.batches ? m.batched_qcs / m.batches : 0,
        m.batch_failures, m.unbatched_qcs);
}

} // namespace sysio::chain
