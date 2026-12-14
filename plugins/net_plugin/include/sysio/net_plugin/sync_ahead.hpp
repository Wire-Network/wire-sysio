#pragma once

#include <sysio/chain/types.hpp>

#include <algorithm>
#include <cstdint>

namespace sysio {

/// Outcome of the check whether sync may request its next range.
enum class sync_ahead_t {
   not_due,       ///< blocks have not arrived up to the last request, or nothing is left to request
   allowed,       ///< fewer than a span of received blocks wait to be applied: request the next range
   too_far_ahead, ///< a span or more of received blocks wait to be applied
};

/**
 * Whether sync may request its next range, judged from block @p blk_num with the chain head at @p head_num.
 *
 * A request is due once blocks have arrived up to the last one requested, @p last_requested_num, while blocks remain to
 * request: the last request ended below the known root @p known_root_num, and the next expected block
 * @p next_expected_num has not passed it, where a request for an empty range would reset catch-up. It is allowed while
 * fewer than @p fetch_span blocks up to @p blk_num wait to be applied, so one range is applied while the next is
 * fetched.
 */
inline sync_ahead_t sync_ahead_check(chain::block_num_type blk_num, chain::block_num_type last_requested_num,
                                     chain::block_num_type known_root_num, chain::block_num_type next_expected_num,
                                     chain::block_num_type head_num, uint32_t fetch_span) {
   if (blk_num < last_requested_num || last_requested_num >= known_root_num || next_expected_num > known_root_num)
      return sync_ahead_t::not_due;
   const chain::block_num_type waiting = blk_num > head_num ? blk_num - head_num : 0;
   return waiting < fetch_span ? sync_ahead_t::allowed : sync_ahead_t::too_far_ahead;
}

/**
 * The block that applying block @p applied_num rechecks sync-ahead from: the newest block received in order,
 * `next_expected_num - 1`, so the next range is requested while the last one is applied, but never a block below the
 * one applied, so a range whose blocks arrived out of order, leaving @p next_expected_num at its start, is requested
 * again once its end is applied.
 */
inline chain::block_num_type sync_recheck_num(chain::block_num_type applied_num,
                                              chain::block_num_type next_expected_num) {
   return std::max(applied_num, next_expected_num > 0 ? next_expected_num - 1 : chain::block_num_type{0});
}

} // namespace sysio
