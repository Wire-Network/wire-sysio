#pragma once

#include <sysio/chain/types.hpp>

#include <cstdint>

namespace sysio {

/**
 * True when at most @p fetch_span received blocks, through @p received_num, are waiting to be applied beyond the
 * chain head @p head_num, so that the next sync range may be requested.
 *
 * Ranges hold @p fetch_span blocks, so requesting one then holds at most two ranges: one being applied and one being
 * fetched. A whole range that lands before any of it is applied leaves exactly one span waiting, and may still request
 * the next.
 */
inline bool sync_ahead_within_span(chain::block_num_type received_num, chain::block_num_type head_num,
                                   uint32_t fetch_span) {
   const chain::block_num_type waiting = received_num > head_num ? received_num - head_num : 0;
   return waiting <= fetch_span;
}

} // namespace sysio
