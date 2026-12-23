#pragma once

#include <cstddef>

/// Limit of the sysio.system getpeerkeys action, shared by the contract and the host code that uses its result. Include
/// only headers that both CDT and the host provide.
namespace sysiosystem::peer_key_list {

/// Most producers getpeerkeys returns.
inline constexpr std::size_t max_producers = 50;

} // namespace sysiosystem::peer_key_list
