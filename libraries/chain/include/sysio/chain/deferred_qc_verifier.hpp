#pragma once

#include <sysio/chain/block_state.hpp>
#include <sysio/chain/deferred_qc_config.hpp>
#include <sysio/chain/qc.hpp>

#include <fc/time.hpp>

#include <boost/asio/io_context.hpp>

#include <bls12-381/bls12-381.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace sysio::chain {

static_assert(deferred_qc_config::default_min_block_age == block_state::recent_block_max_age,
              "QC checks are deferred exactly for blocks too old to vote on");

/**
 * Checks the QC signatures of blocks accepted during sync on a thread pool it shares (the controller's chain thread
 * pool), off the serial accept path, and keeps the verified point: the blocks whose QC, and every earlier QC on their
 * branch, has passed.
 *
 * A block handed to track() is "unverified" (past the verified point) until its own QC check passes and its parent
 * is verified. The controller keeps unverified blocks reversible (log_irreversible() stops before the first one) and
 * holds their side effects (recording their QC as received, voting, relaying) until they are released; the
 * released handler runs those, in block order, on a verification thread.
 *
 * Strong-only QCs with no pending finalizer policy whose voters aggregate to the same public key are checked
 * together, up to max_batch_size at a time, with fc::crypto::bls::batch_verify_same_key. Every other QC, and every QC
 * of a batch that fails, is checked on its own with qc_t::verify_signatures, the check accepting a block does
 * without deferral. A failed QC marks its block failed and every tracked descendant rejected; they stay unverified
 * until forget_branch() is called for the failed block, after the controller has removed its branch from the fork
 * database.
 *
 * The destructor finishes the checks still outstanding, for up to shutdown_drain_limit, and hands the branches still
 * past the verified point (failed, or not checked in time) to the shutdown handler, so the fork database persisted
 * for the next start holds no block whose QC was not checked. The owner destroys the verifier before what the
 * handlers use.
 *
 * All public member functions are thread safe.
 */
class deferred_qc_verifier {
public:
   /// A QC to check, with the finality digest and finalizer policies of the block it claims.
   struct qc_check_t {
      qc_t                 qc;
      finalizer_policies_t policies;
   };

   /// What track() did with a block.
   enum class track_result_t {
      held,           ///< tracked: unverified until its QC, if it has one, and its parent are verified
      released,       ///< not tracked: it has no QC and no unverified parent, so it is verified already
      rejected,       ///< not tracked: its branch failed a QC check (an earlier block's, or a block with its id); reject
                      ///< the block
      already_tracked ///< not tracked again: another accept of its id holds it; the block is a duplicate
   };

   /// Counters of the checks run so far.
   using metrics_t = deferred_qc_metrics;

   /// Called on a verification thread for each block reaching the verified point, parents before children.
   using released_handler_t = std::function<void(const block_state_ptr&)>;
   /// Called on a verification thread with the id of a block whose QC check failed.
   using failed_handler_t = std::function<void(const block_id_type&)>;
   /// Called by the destructor with the first block of each branch still past the verified point, failed or not
   /// checked in time: the branches to remove from the fork database before it is persisted.
   using shutdown_handler_t = std::function<void(const std::vector<block_state_ptr>&)>;

   /// Fewest blocks LIB moves at a time while blocks are past the verified point (lib_target()), since each move walks
   /// the head branch down to LIB.
   static constexpr block_num_type lib_step = 128;
   /// Longest the destructor checks the outstanding QCs before it gives the blocks still unchecked to the shutdown
   /// handler.
   static constexpr fc::microseconds shutdown_drain_limit = fc::minutes(2);

   /**
    * @param config the settings
    * @param executor the thread pool the checks run on. It may stop before the destructor runs, which then checks
    *                 the outstanding QCs on its own thread
    * @param max_workers most checks running at once on `executor`, at least 1. A worker checks one batch per task, so
    *                    other work on a shared pool waits for at most one batch
    * @param on_released called for each block reaching the verified point
    * @param on_shutdown called by the destructor with the branches still past the verified point, if any
    * @param on_failed called for each block whose QC check fails, if set; see set_failure_handler()
    */
   deferred_qc_verifier(const deferred_qc_config& config, boost::asio::io_context& executor, uint16_t max_workers,
                        released_handler_t on_released, shutdown_handler_t on_shutdown,
                        failed_handler_t on_failed = {});
   /**
    * Finishes the outstanding checks and hands the branches still past the verified point to the shutdown handler.
    * The failure handler is not called: what it calls may be gone. Workers checking a batch finish it first; then the
    * rest is checked on this thread, as the executor may have stopped, until shutdown_drain_limit has passed. Nothing
    * is checked after stop().
    */
   ~deferred_qc_verifier();

   deferred_qc_verifier(const deferred_qc_verifier&)            = delete;
   deferred_qc_verifier& operator=(const deferred_qc_verifier&) = delete;

   /// Whether a block with `timestamp` has its QC check deferred at wall-clock time `now`: the block is at least the
   /// minimum block age old.
   bool should_defer(block_timestamp_type timestamp, fc::time_point now) const;

   /// Changes the minimum block age of should_defer(). For tests, which make the blocks they produce count as near
   /// the head or far behind it.
   void set_min_block_age(fc::microseconds age);

   /// Sets the handler called with the id of each block whose QC check fails; empty for none. A call already under
   /// way may still finish after it is replaced.
   void set_failure_handler(failed_handler_t on_failed);

   /**
    * Waits while max_unverified_blocks blocks are unverified (failed and rejected blocks do not count).
    * @param stop_waiting polled while waiting; returning true ends the wait
    * @return true when there is room for another block, false if stop() or stop_waiting ended the wait
    */
   bool wait_for_capacity(const std::function<bool()>& stop_waiting);

   /**
    * Waits until no block is unverified other than failed and rejected ones: every QC queued has been checked, every
    * block whose checks passed has been released, and the released and failed handlers have returned.
    * @param stop_waiting polled while waiting; returning true ends the wait
    * @return true when drained, false if stop() or stop_waiting ended the wait
    */
   bool wait_until_drained(const std::function<bool()>& stop_waiting);

   /**
    * Starts tracking a block about to be added to the fork database. Call submit() once it is added, or untrack() if
    * adding it fails or finds it is there already.
    * @param bsp the block
    * @param check its QC to check, empty if the block carries none
    */
   track_result_t track(const block_state_ptr& bsp, std::optional<qc_check_t> check);

   /// Stops tracking a block that track() held and that did not enter the fork database. A tracked child it gained
   /// meanwhile (a copy of the block with its id entered instead) no longer waits for it.
   void untrack(const block_id_type& id);

   /// Queues the QC check of a held block for the verification threads. A block held without a QC needs no call.
   void submit(const block_id_type& id);

   /// Whether the block is tracked: unverified, failed or rejected. It is past the verified point.
   bool is_unverified(const block_id_type& id) const;

   /// Whether the block's QC check failed or an earlier one on its branch did.
   bool is_rejected(const block_id_type& id) const;

   /// The verified block with the highest block number: released by this verifier, or reported by record_verified().
   /// Its finality core names blocks made final by QCs that have all been checked. Empty before any.
   block_state_ptr verified_tip() const;

   /**
    * The block LIB moves toward from `lib_num`: the fork database's pending savanna LIB while no block is tracked.
    * The pending savanna LIB moves on the QC claims of blocks as they enter the fork database, before their QCs are
    * checked, so while blocks are tracked only the finality the verified blocks establish counts: LIB moves no
    * further than the last final block of verified_tip(), whose QC and every earlier one passed, and by lib_step
    * blocks at least. A block it makes final that is not on the head branch is not found by log_irreversible(), and
    * LIB stays.
    * @param lib_num the current LIB
    * @param pending_lib_id the fork database's pending savanna LIB
    * @return the block id, or empty when LIB stays where it is for now
    */
   std::optional<block_id_type> lib_target(block_num_type lib_num, const block_id_type& pending_lib_id) const;

   /// Reports a block whose QC, and every earlier QC on its branch, has been checked outside this verifier (before
   /// the block was accepted), for verified_tip().
   void record_verified(const block_state_ptr& bsp);

   /// Forgets verified_tip(), when its block left the fork database; the next release or record_verified() sets it.
   void reset_verified_tip();

   /// Whether a failed block awaits forget_branch().
   bool has_failures() const;

   /// The blocks whose QC check failed and that await forget_branch(), oldest failure first.
   std::vector<block_state_ptr> failed_blocks() const;

   /**
    * Stops tracking block `id`, if tracked, and every tracked block descending from it, once they have left the fork
    * database: the branch of a failed block, or a branch removed for another reason. Tracked blocks whose parent is
    * `id` are forgotten even when `id` itself is not tracked.
    * @return whether any tracked block was forgotten
    */
   bool forget_branch(const block_id_type& id);

   /// The counters so far.
   metrics_t metrics() const;

   /// Holds (true) or resumes (false) starting new checks. Checks in progress finish. For tests of back-pressure.
   void testing_pause(bool pause);

   /// Stops checking: queued checks are dropped, waits end, and it returns once no check is running and no worker task
   /// is left to run. Blocks stay tracked as they were. For tests of a shutdown whose checks cannot finish.
   void stop();

private:
   /// Where a tracked block stands.
   enum class status_t {
      waiting, ///< its QC check is queued or running
      passed,  ///< its QC passed, or it has none; it waits for its parent
      failed,  ///< its QC check failed
      rejected ///< an earlier block on its branch failed
   };

   /// A QC check, queued or about to be.
   struct work_item_t {
      block_id_type                id;
      qc_check_t                   check;
      /// Aggregated public key of the strong voters when the QC can be batched: strong votes only, with no pending
      /// finalizer policy. Empty otherwise.
      std::optional<bls12_381::g1> batch_key;
   };

   /// A tracked block.
   struct node_t {
      block_state_ptr            bsp;
      status_t                   status = status_t::waiting;
      std::optional<work_item_t> pending;  ///< its QC check, until submit() queues it
      std::vector<block_id_type> children; ///< tracked children
   };

   /// Outcome of the check of one work item.
   struct outcome_t {
      bool        passed = false;
      std::string error;
   };

   /// Outcomes of the checks of one batch taken by a worker.
   struct batch_outcome_t {
      std::vector<outcome_t> outcomes;             ///< one per work item, in order
      bool                   batch_checked = false; ///< two or more QCs were checked together
      bool                   batch_failed  = false; ///< that check failed, so each QC was then checked on its own
   };

   /// Wait between checks of a stop_waiting predicate.
   static constexpr std::chrono::milliseconds wait_poll_interval{100};
   /// Passed QC checks between progress log lines.
   static constexpr uint64_t log_interval_qcs = 100000;

   /// Aggregated public key of the strong voters of a QC that can be batched (strong votes only, no pending policy),
   /// empty for any other QC.
   static std::optional<bls12_381::g1> batch_key_of(const qc_check_t& check);
   /// Logs counters at info level: after every log_interval_qcs passed checks, and at shutdown.
   static void log_metrics(const metrics_t& m);

   /// The destructor's work: stops the workers, checks the outstanding QCs on this thread until shutdown_drain_limit
   /// has passed, unless stop() was called, then calls the shutdown handler and logs the counters.
   void finish_at_shutdown();
   /// Sets stopped_, so no worker starts a batch, and waits until no worker is checking one and no worker task is
   /// left to run, unless the executor has stopped, so none ever runs. Requires `lk` to hold mtx_.
   void stop_workers(std::unique_lock<std::mutex>& lk);
   /// The tracked blocks whose parent is not tracked: the first block past the verified point on each branch. Requires
   /// mtx_.
   std::vector<block_state_ptr> tracked_roots() const;

   /// Whether a node counts against max_unverified_blocks: its check is outstanding or its parent's is.
   static bool is_active(const node_t& node) {
      return node.status == status_t::waiting || node.status == status_t::passed;
   }
   /// Whether block `id` is tracked and its check is queued or running. Requires mtx_.
   bool is_waiting(const block_id_type& id) const;
   /// Waits under mtx_ until `done` holds, stop() is called or `stop_waiting` returns true. @return whether `done` held
   bool wait_for(const std::function<bool()>& done, const std::function<bool()>& stop_waiting);
   /// Posts a worker task to the executor when checks are queued and fewer than max_workers_ are posted. Requires
   /// mtx_.
   void maybe_start_worker();
   /// Worker task: takes one batch, checks it and applies the outcomes, then posts the next task if checks remain.
   void run_worker();
   /// Puts the work items whose blocks still wait back at the front of the queue, after a worker failed to finish
   /// them. Requires mtx_.
   void requeue(std::vector<work_item_t>&& batch);
   /// Takes the next batch from the queue: one QC, or consecutive QCs with one batch key up to max_batch_size.
   /// Drops queued items whose blocks no longer wait. Requires mtx_.
   std::vector<work_item_t> take_batch();
   /// Checks a batch together, then one at a time if that fails or it holds one QC.
   batch_outcome_t check_batch(const std::vector<work_item_t>& batch) const;
   /// Checks one QC with qc_t::verify_signatures, catching every exception as a failure.
   static outcome_t check_one(const work_item_t& item);
   /// Applies a batch's outcomes to the tracked blocks, then runs the released and failed handlers.
   void apply_outcomes(const std::vector<work_item_t>& batch, const batch_outcome_t& outcome);
   /// Releases block `id` if it passed and its parent is not tracked, then its children likewise, appending each
   /// released block to `released` parents first. Requires mtx_.
   void release_from(const block_id_type& id, std::vector<block_state_ptr>& released);
   /// Marks every tracked descendant of a failed block rejected. Requires mtx_.
   void reject_descendants(const node_t& failed);
   /// Erases block `id` and its tracked descendants from the tracker, unlinking it from a tracked parent. Requires
   /// mtx_. @return whether anything was erased
   bool erase_branch(const block_id_type& id);
   /// Makes `bsp` verified_tip() if it is higher. Requires mtx_.
   void raise_verified_tip(const block_state_ptr& bsp);

   const deferred_qc_config config_;
   boost::asio::io_context& executor_;
   const uint16_t           max_workers_;
   const released_handler_t on_released_;
   const shutdown_handler_t on_shutdown_;
   std::atomic<int64_t>     min_block_age_us_;

   /// Guards every member below it but release_mtx_.
   mutable std::mutex                          mtx_;
   std::condition_variable                     cv_;
   failed_handler_t                            on_failed_; ///< see set_failure_handler()
   std::unordered_map<block_id_type, node_t>   nodes_;
   std::deque<work_item_t>                     queue_;
   std::vector<block_id_type>                  failed_;
   block_state_ptr                             verified_tip_; ///< see verified_tip()
   uint64_t                                    active_nodes_    = 0; ///< nodes waiting or passed
   uint32_t                                    posted_workers_  = 0; ///< worker tasks posted and not finished
   uint32_t                                    running_workers_ = 0; ///< worker tasks checking a batch now
   bool                                        paused_         = false;
   bool                                        stopped_        = false;
   metrics_t                                   metrics_;

   /// Serializes applying outcomes and running the handlers, so blocks are released in block order across threads.
   std::mutex release_mtx_;
};

} // namespace sysio::chain
