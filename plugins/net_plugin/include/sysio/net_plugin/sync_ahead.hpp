#pragma once

#include <sysio/chain/types.hpp>

#include <algorithm>
#include <cstdint>

namespace sysio {

/**
 * True when sync may request the next range: the range a request made now would ask for, @p fetch_span blocks from
 * @p next_expected_num capped at the peers' fork database root @p known_root_num, holds at least one block and ends
 * within two spans of the chain head @p head_num.
 *
 * Ranges hold @p fetch_span blocks, so sync then holds at most two ranges: one being applied and one being fetched. A
 * whole range that lands before any of it is applied leaves exactly one span waiting, and may still request the next.
 * Blocks from other peers can carry @p next_expected_num past the newest requested range, or past @p known_root_num;
 * judging the range that would actually be sent keeps such a request within the limit, and refuses one that would ask
 * for nothing.
 */
inline bool sync_next_range_fits(chain::block_num_type next_expected_num, chain::block_num_type known_root_num,
                                 chain::block_num_type head_num, uint32_t fetch_span) {
   if (next_expected_num > known_root_num)
      return false;
   // the end request_next_chunk sends: start + span - 1, capped at the known root; computed without wrapping
   const uint64_t past_end = uint64_t{next_expected_num} + fetch_span;
   const uint64_t end      = std::min<uint64_t>(past_end > 0 ? past_end - 1 : 0, known_root_num);
   const uint64_t ahead    = end > head_num ? end - head_num : 0;
   return ahead <= 2 * uint64_t{fetch_span};
}

} // namespace sysio
