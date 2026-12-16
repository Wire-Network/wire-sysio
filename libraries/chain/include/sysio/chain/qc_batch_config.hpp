#pragma once

#include <fc/time.hpp>

#include <cstdint>

namespace sysio::chain {

/**
 * Settings of staged QC verification during sync (see qc_batch_verifier and controller::accept_block). They are not
 * node options: nodes run the defaults, and the checks run on the controller's chain thread pool, sized by
 * chain-threads. Tests change them.
 */
struct qc_batch_config {
   /// Default most strong-only QCs checked in one batch.
   static constexpr uint32_t default_max_batch_size = 16;
   /// Most QCs accepted in one batch.
   static constexpr uint32_t max_batch_size_limit = 1024;
   /// Default age a block must have reached, by wall clock, to be staged: the age at which a block is too old for
   /// finalizers to vote on (block_state::recent_block_max_age). Newer blocks have their QC checked as they are
   /// accepted.
   static constexpr fc::microseconds default_min_block_age = fc::seconds(30);
   /// Chain threads left for other work (transaction key recovery, voting) while QC checks run on the rest.
   static constexpr uint16_t chain_threads_kept_free = 1;
   /// Chunks of staged blocks, a batch's worth each, whose QCs are checked at once, per QC worker; staging waits for
   /// the oldest beyond that.
   static constexpr size_t chunks_checking_per_worker = 2;

   /// QC checks that run at once on a chain thread pool of `chain_threads` threads: all but chain_threads_kept_free,
   /// and at least one.
   static constexpr uint16_t workers_for(uint16_t chain_threads) {
      return chain_threads > chain_threads_kept_free ? chain_threads - chain_threads_kept_free : 1;
   }

   /// Most strong-only QCs with one aggregated signer key checked together; 1 checks every QC on its own.
   uint32_t         max_batch_size = default_max_batch_size;
   /// A block whose timestamp is at least this far behind the wall clock may be staged.
   fc::microseconds min_block_age  = default_min_block_age;
};

/// Counters of the QC checks run so far.
struct qc_batch_metrics {
   uint64_t qcs_verified   = 0; ///< QC checks that passed
   uint64_t qcs_failed     = 0; ///< QC checks that failed
   uint64_t batches        = 0; ///< batch checks of two or more QCs
   uint64_t batched_qcs    = 0; ///< QCs in those batch checks
   uint64_t batch_failures = 0; ///< batch checks that failed, each followed by checks of its QCs one at a time
   uint64_t unbatched_qcs  = 0; ///< QCs checked on their own, not in a batch
};

} // namespace sysio::chain
