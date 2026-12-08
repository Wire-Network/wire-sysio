#pragma once
/**
 * @file require_privileged.hpp
 * @brief The privilege-boundary checks of a system contract: the gate on the actions only it may run for
 *        itself, and the one authority it may forward on another account's behalf.
 */
#include <sysio/action.hpp>
#include <sysio/check.hpp>
#include <sysio/name.hpp>
#include <sysio/privileged.hpp>
#include <sysio/system.hpp>

#include <string>
#include <string_view>

namespace sysio::opp {

/// What follows the contract's name in the refusal `require_privileged_self` raises.
inline constexpr std::string_view PRIVILEGED_REQUIRED_SUFFIX = ": privileged account required";

/// Refuse unless the contract now executing (`current_receiver()`) signed the action and is
/// privileged: the gate of the launch-ingestion and registry-seeding actions a system contract runs
/// under its own authority (`sysio.liq::regliqpool`, `sysio.synd::importsynd`). The refusal names the contract: `<account>: privileged account
/// required`. The ONE such gate; every system contract that needs it calls this.
inline void require_privileged_self() {
   const name self = current_receiver();
   require_auth(self);
   check(is_privileged(self), self.to_string() + std::string(PRIVILEGED_REQUIRED_SUFFIX));
}

/// The permission a privileged contract's inline action may carry on behalf of an account other than itself.
inline constexpr name FORWARDED_PERMISSION = "active"_n;

/// `account@FORWARDED_PERMISSION`, the authority of an inline action a privileged contract sends on behalf
/// of its caller `account`. Requires the current action to carry exactly that permission, so `owner` and
/// permissions beneath `active` are refused: the chain does not check a privileged sender's inline
/// authorizations, and `require_auth(account)` accepts any permission of `account`.
inline permission_level forwarded_authority(name account) {
   const permission_level authority{account, FORWARDED_PERMISSION};
   require_auth(authority);
   return authority;
}

} // namespace sysio::opp
