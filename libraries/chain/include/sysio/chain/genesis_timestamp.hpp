#pragma once

#include <sysio/chain/config.hpp>
#include <fc/time.hpp>

namespace sysio::chain {

/// Round an explicit genesis timestamp override to the next block interval when needed.
inline fc::time_point align_genesis_timestamp_override(fc::time_point timestamp) {
   const auto remainder = timestamp.time_since_epoch().count() % config::block_interval_us;
   if (remainder > 0)
      timestamp += fc::microseconds(config::block_interval_us - remainder);
   return timestamp;
}

} // namespace sysio::chain
