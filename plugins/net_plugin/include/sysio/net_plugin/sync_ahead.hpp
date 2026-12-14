#pragma once

#include <sysio/chain/controller.hpp>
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
 * Whether irreversible read mode, whose chain head @p head_num is the LIB, may request the next range though
 * sync_ahead_check found it too far ahead: while finality pauses the head does not move, so the request is allowed
 * while fewer than @p fetch_span blocks can be applied soon, those up to the LIB @p calculated_lib_num that the fork
 * database head @p fork_db_head_num calculates, and those received up to @p blk_num that are not in the fork database.
 */
inline bool sync_ahead_while_finality_paused(chain::block_num_type blk_num, chain::block_num_type head_num,
                                             chain::block_num_type fork_db_head_num,
                                             chain::block_num_type calculated_lib_num, uint32_t fetch_span) {
   const chain::block_num_type up_to_lib      = calculated_lib_num > head_num ? calculated_lib_num - head_num : 0;
   const chain::block_num_type not_in_fork_db = blk_num > fork_db_head_num ? blk_num - fork_db_head_num : 0;
   return uint64_t{up_to_lib} + not_in_fork_db < fetch_span;
}

/**
 * The block that a notice of block @p notice_num rechecks sync-ahead from, in read mode @p read_mode.
 *
 * Outside irreversible mode the notice is of a block applied, and the recheck is from the newest block received in
 * order, `next_expected_num - 1`, so the next range is requested while the last one is applied, but never from a block
 * below the one applied, so a range whose blocks arrived out of order, leaving @p next_expected_num at its start, is
 * requested again once its end is applied. In irreversible mode the notice is of a block added to the fork database or
 * made irreversible, and the recheck is from the newest block received in order alone: a range that waits on paused
 * finality is requested again as its last block arrives (sync_ahead_while_finality_paused), not again as it is added.
 */
inline chain::block_num_type sync_recheck_num(chain::block_num_type notice_num, chain::block_num_type next_expected_num,
                                              chain::db_read_mode read_mode) {
   const chain::block_num_type received_num = next_expected_num > 0 ? next_expected_num - 1 : chain::block_num_type{0};
   return read_mode == chain::db_read_mode::IRREVERSIBLE ? received_num : std::max(notice_num, received_num);
}

} // namespace sysio
