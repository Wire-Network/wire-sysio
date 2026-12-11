#pragma once

#include <fc/time.hpp>

#include <cstdint>
#include <optional>
#include <string>

namespace sysio::chain {

/**
 * Settings of deferred QC signature verification (see deferred_qc_verifier). They are not node options: nodes run
 * the defaults, and the checks run on the controller's chain thread pool, sized by chain-threads. Tests change them.
 */
struct deferred_qc_config {
   /// Default most blocks accepted past the verified point before accepting waits.
   static constexpr uint32_t default_max_unverified_blocks = 5000;
   /// Default most strong-only QCs checked in one batch.
   static constexpr uint32_t default_max_batch_size = 64;
   /// Most QCs accepted in one batch.
   static constexpr uint32_t max_batch_size_limit = 1024;
   /// Default age a block must have reached, by wall clock, for its QC check to be deferred: the age at which a block
   /// is too old for finalizers to vote on (block_state::recent_block_max_age). Newer blocks are checked before they
   /// are accepted.
   static constexpr fc::microseconds default_min_block_age = fc::seconds(30);
   /// Chain threads left for other work (transaction key recovery, voting) while QC checks run on the rest.
   static constexpr uint16_t chain_threads_kept_free = 1;

   /// QC checks that run at once on a chain thread pool of `chain_threads` threads: all but chain_threads_kept_free,
   /// and at least one.
   static constexpr uint16_t workers_for(uint16_t chain_threads) {
      return chain_threads > chain_threads_kept_free ? chain_threads - chain_threads_kept_free : 1;
   }

   /// Most blocks accepted past the verified point; accepting waits at this many. At least 1.
   uint32_t         max_unverified_blocks = default_max_unverified_blocks;
   /// Most strong-only QCs with one aggregated signer key checked together; 1 checks every QC on its own.
   uint32_t         max_batch_size        = default_max_batch_size;
   /// A block whose timestamp is at least this far behind the wall clock has its QC check deferred.
   fc::microseconds min_block_age         = default_min_block_age;

   /// What is wrong with these settings, empty if they are valid.
   std::optional<std::string> validation_error() const {
      if (max_unverified_blocks == 0)
         return std::string("the most unverified blocks must be at least 1");
      if (max_batch_size == 0 || max_batch_size > max_batch_size_limit)
         return "batch size " + std::to_string(max_batch_size) + " is outside 1 to " +
                std::to_string(max_batch_size_limit);
      if (min_block_age.count() < 0)
         return std::string("the minimum block age cannot be negative");
      return {};
   }
};

/// Counters of the deferred QC checks run so far, and the number of blocks past the verified point now.
struct deferred_qc_metrics {
   uint64_t qcs_verified      = 0; ///< QC checks that passed
   uint64_t qcs_failed        = 0; ///< QC checks that failed
   uint64_t batches           = 0; ///< batch checks of two or more QCs
   uint64_t batched_qcs       = 0; ///< QCs in those batch checks
   uint64_t batch_failures    = 0; ///< batch checks that failed, each followed by checks of its QCs one at a time
   uint64_t unbatched_qcs     = 0; ///< QCs checked on their own, not in a batch
   uint64_t unverified_blocks = 0; ///< blocks tracked now that are not failed or rejected
};

} // namespace sysio::chain
