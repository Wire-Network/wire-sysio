#pragma once

#include <sysio/chain/qc.hpp>
#include <sysio/chain/qc_batch_config.hpp>

#include <boost/asio/io_context.hpp>

#include <bls12-381/bls12-381.hpp>

#include <atomic>
#include <cstdint>
#include <deque>
#include <exception>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace sysio::chain {

/**
 * Checks the QC signatures of a run of blocks together, on a thread pool it shares (the controller's chain thread
 * pool), for blocks staged during sync (controller::accept_block).
 *
 * Consecutive strong-only QCs with no pending finalizer policy whose voters aggregate to the same public key are
 * checked together, up to max_batch_size at a time, with fc::crypto::bls::batch_verify_same_key. Every other QC, and
 * every QC of a batch that fails, is checked on its own with qc_t::verify_signatures, the check accepting a block does
 * without staging. The batches of every check started wait in one queue, in order, for at most `workers` tasks on the
 * pool, each checking one batch, so other work on the pool waits for at most one batch and always finds a thread when
 * `workers` is below the pool's size.
 *
 * Thread safe. The pool must be stopped, its threads joined, before the verifier is destroyed: a worker still uses
 * the verifier after setting a check's result, and tasks it posted may be queued on the pool.
 */
class qc_batch_verifier {
public:
   /// A QC to check, with the finality digest and finalizer policies of the block it claims.
   struct qc_check_t {
      qc_t                 qc;
      finalizer_policies_t policies;
   };

   /**
    * @param max_batch_size most QCs checked together, 1 to qc_batch_config::max_batch_size_limit
    * @param pool the thread pool the checks run on
    * @param workers most batches checked at once on `pool`, at least 1
    */
   qc_batch_verifier(uint32_t max_batch_size, boost::asio::io_context& pool, uint16_t workers);

   /**
    * Starts checking every QC of `checks`, in batches on the pool, and returns at once.
    * @return the index of the first QC that fails, empty if every QC passes, once the checks finish
    */
   std::future<std::optional<size_t>> start(std::vector<qc_check_t> checks);

   /// The counters so far: each includes every run whose result is ready, though while checks run they may not agree
   /// with each other.
   qc_batch_metrics metrics() const;

   /// Logs the counters so far at info level.
   void log_summary() const;

private:
   /// Consecutive checks checked together: one, or several with the same batch key.
   struct batch_t {
      size_t                       first = 0; ///< index of its first check
      size_t                       count = 0; ///< number of checks
      std::optional<bls12_381::g1> key;       ///< the voters' aggregated key when count > 1
   };

   /// Outcome of one batch: whether each of its QCs passed, and how it was checked.
   struct batch_outcome_t {
      std::vector<char> passed;               ///< one per QC of the batch
      bool              batch_failed = false; ///< several QCs were checked together and that check failed
   };

   /// One start() call, shared by its queued batches.
   struct run_t {
      std::vector<qc_check_t>             checks;
      std::vector<batch_t>                batches;
      std::vector<batch_outcome_t>        outcomes;        ///< one per batch
      std::atomic<size_t>                 batches_left{0}; ///< batches not checked yet
      std::mutex                          error_mtx;
      std::exception_ptr                  error;           ///< the first exception checking a batch, guarded by error_mtx
      std::promise<std::optional<size_t>> result;
   };

   /// A batch of a run, queued for a worker.
   struct queued_batch_t {
      std::shared_ptr<run_t> run;
      size_t                 batch = 0; ///< index in run->batches
   };

   /// Aggregated public key of the strong voters of a QC that can be batched (strong votes only, no pending policy),
   /// empty for any other QC.
   static std::optional<bls12_381::g1> batch_key_of(const qc_check_t& check);
   /// Splits `checks` into batches: runs of consecutive QCs with one batch key, at most max_batch_size_ long.
   std::vector<batch_t> make_batches(std::span<const qc_check_t> checks) const;
   /// Checks one batch: together, then one at a time if that fails or it holds one QC.
   static batch_outcome_t check_batch(std::span<const qc_check_t> checks, const batch_t& batch);
   /// Checks one QC with qc_t::verify_signatures, catching every exception as a failure.
   static bool check_one(const qc_check_t& check);
   /// A worker task: checks the next queued batch, reporting its run's result if it is the run's last, then posts the
   /// next task while batches remain.
   void work();
   /// The index of the first QC of `run` that failed, after adding its counts to counters_.
   std::optional<size_t> tally(const run_t& run);

   const uint32_t           max_batch_size_;
   boost::asio::io_context& pool_;
   const uint16_t           workers_;

   std::mutex                 queue_mtx_;          ///< guards queue_ and posted_workers_
   std::deque<queued_batch_t> queue_;
   uint16_t                   posted_workers_ = 0; ///< worker tasks posted and not finished

   /// The counters of qc_batch_metrics, each added to on its own when a run is tallied, before its result is set.
   struct counters_t {
      std::atomic<uint64_t> qcs_verified{0};
      std::atomic<uint64_t> qcs_failed{0};
      std::atomic<uint64_t> batches{0};
      std::atomic<uint64_t> batched_qcs{0};
      std::atomic<uint64_t> batch_failures{0};
      std::atomic<uint64_t> unbatched_qcs{0};
   };
   counters_t counters_;
};

} // namespace sysio::chain
