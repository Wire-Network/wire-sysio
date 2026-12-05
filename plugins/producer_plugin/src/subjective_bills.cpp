#include <sysio/producer_plugin/subjective_bills.hpp>

#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/subjective_billing.hpp>

#include <algorithm>

namespace sysio::subjective_bills {

namespace {

/// True if bill `a` ranks before bill `b`: more CPU, or as much CPU and an earlier account name.
bool ranks_before(const account_bill& a, const account_bill& b) {
   return a.cpu_us > b.cpu_us || (a.cpu_us == b.cpu_us && a.account < b.account);
}

} // namespace

ranking rank(const chain::subjective_billing& billing, const params& p, const fc::time_point& now,
             const fc::time_point& deadline) {
   ranking result;
   result.disabled          = billing.is_disabled();
   result.cpu_allowed_us    = billing.get_subjective_account_cpu_allowed().count();
   result.net_allowed_bytes = billing.get_subjective_account_net_allowed();

   // Every call scans the bills: no index ordered by CPU could hold the order. A bill decays linearly to zero over the
   // decay window from its account's last charge, so bills charged at different times cross with nothing to re-key
   // them: 100 us charged at time 0 leads 40 us charged half a window later until two thirds of the window, then trails
   // it. Pending charges do not decay at all. An index would add a re-key to every charge in the transaction
   // path, and reading it would still mean recomputing every bill.
   //
   // The best bills so far, at most `limit` of them, in a heap with the one ranked last on top, so memory follows the
   // limit rather than the number of billed accounts.
   const uint32_t             limit = p.limit.value_or(default_limit);
   std::vector<account_bill>& best  = result.bills;
   billing.for_each_subjective_bill(now, [&](const chain::account_name& account, const chain::cpu_net_bill& bill) {
      if (++result.total % deadline_check_interval == 0) {
         SYS_ASSERT(fc::time_point::now() < deadline, chain::deadline_exception,
                    "get_subjective_bills exceeded its deadline {} after reading {} bills", deadline, result.total);
      }
      const account_bill entry{.account = account, .cpu_us = bill.cpu.count(), .net_bytes = bill.net_bytes};
      if (best.size() < limit) {
         best.push_back(entry);
         std::push_heap(best.begin(), best.end(), ranks_before);
      } else if (!best.empty() && ranks_before(entry, best.front())) {
         std::pop_heap(best.begin(), best.end(), ranks_before);
         best.back() = entry;
         std::push_heap(best.begin(), best.end(), ranks_before);
      }
   });
   std::sort_heap(best.begin(), best.end(), ranks_before);
   return result;
}

} // namespace sysio::subjective_bills
