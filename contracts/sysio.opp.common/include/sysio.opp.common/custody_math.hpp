#pragma once

#include <sysio/sysio.hpp>
#include <sysio.opp.common/safe_ops.hpp>
#include <algorithm>

namespace sysio::opp::custody {

/// Round a positive depot amount up to a bond increment, with a checked asset bound.
inline std::optional<uint64_t> round_up_to(uint128_t total, uint64_t increment) {
   if (increment == 0 || total > safe::depot_amount_max) return std::nullopt;
   const auto rounded = (total + increment - 1) / increment * increment;
   if (rounded > safe::depot_amount_max) return std::nullopt;
   return static_cast<uint64_t>(rounded);
}

/// Refill a base-unit bucket by elapsed seconds, capped to the current burst.
inline uint64_t refill_bucket(uint64_t level, uint64_t burst, uint64_t refill, uint64_t elapsed) {
   const auto refilled = uint128_t{level} + uint128_t{refill} * elapsed;
   return static_cast<uint64_t>(std::min<uint128_t>(burst, refilled));
}

} // namespace sysio::opp::custody
