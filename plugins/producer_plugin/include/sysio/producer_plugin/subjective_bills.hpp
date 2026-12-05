#pragma once

#include <sysio/chain/types.hpp>

#include <fc/reflect/reflect.hpp>
#include <fc/time.hpp>

#include <cstdint>
#include <optional>
#include <vector>

namespace sysio::chain {
class subjective_billing;
}

/**
 * The accounts a node bills most subjective CPU, for `/v1/producer/get_subjective_bills`.
 */
namespace sysio::subjective_bills {

/// Bills a ranking holds when the request names no limit.
inline constexpr uint32_t default_limit = 100;

/// The largest limit a request may name. Ranking reads every billed account whatever the limit, but the bills it keeps
/// are sorted, and converted for the response, on the thread that ranks them, so a limit of every account would add a
/// sort and a conversion of every bill to the time the node spends not processing transactions.
inline constexpr uint32_t max_limit = 1000;
static_assert(default_limit <= max_limit, "a request naming no limit must be one rank() accepts");

/// A request for the accounts a node bills most subjective CPU.
struct params {
   /// The most bills to return, at most max_limit: default_limit when unset or null. 0 returns an empty `bills`, the
   /// other fields filled.
   std::optional<uint32_t> limit;
};

/// One account's subjective bill on this node.
struct account_bill {
   chain::account_name account;
   int64_t             cpu_us    = 0; ///< CPU charged, pending plus still decaying, in microseconds
   uint64_t            net_bytes = 0; ///< NET charged, pending plus still decaying, in bytes
};

/// The bills of the accounts a node bills most subjective CPU, all read at one time.
struct ranking {
   /// True if this node has subjective billing off, so that no account has a bill.
   bool                      disabled          = false;
   int64_t                   cpu_allowed_us    = 0; ///< this node's `subjective-account-cpu-allowed-us`
   uint64_t                  net_allowed_bytes = 0; ///< this node's `subjective-account-net-allowed-bytes`
   uint64_t                  total             = 0; ///< accounts with a bill, listed or not
   std::vector<account_bill> bills; ///< the `limit` largest, most CPU first and, among equal CPU, by account name
};

/**
 * The largest bills of `billing` at `now`, as many as `p.limit` names, of those
 * subjective_billing::for_each_subjective_bill visits, ranked most CPU first and, among equal CPU, by account name.
 *
 * Ranking reads every billed account, so its time grows with their number, not with `p.limit`; it keeps only the bills
 * it returns. It has no deadline: stopping part way would return the wrong bills, and a smaller limit would take as
 * long.
 * @throws chain::invalid_http_request if `p.limit` is above max_limit
 */
ranking rank(const chain::subjective_billing& billing, const params& p, const fc::time_point& now);

} // namespace sysio::subjective_bills

FC_REFLECT(sysio::subjective_bills::params, (limit))
FC_REFLECT(sysio::subjective_bills::account_bill, (account)(cpu_us)(net_bytes))
FC_REFLECT(sysio::subjective_bills::ranking, (disabled)(cpu_allowed_us)(net_allowed_bytes)(total)(bills))
