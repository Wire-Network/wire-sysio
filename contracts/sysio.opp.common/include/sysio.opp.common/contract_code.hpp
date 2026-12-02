#pragma once

#include <sysio/action.hpp>

namespace sysio::opp {

/// Test for a deployed contract without reading the code hash of an absent account.
inline bool has_code(name account) {
   return is_account(account) && get_code_hash(account) != checksum256{};
}

/// Require executable token code before consuming an obligation satisfied by an inline transfer.
inline void require_token_code(name account) {
   constexpr auto missing_token_code = "depot token contract has no code";
   check(has_code(account), missing_token_code);
}

} // namespace sysio::opp
