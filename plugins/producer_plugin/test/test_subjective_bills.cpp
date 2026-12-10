#include <boost/test/unit_test.hpp>

#include <sysio/chain/config.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/subjective_billing.hpp>
#include <sysio/producer_plugin/subjective_bills.hpp>

#include <fc/io/json.hpp>
#include <fc/time.hpp>
#include <fc/variant.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

using namespace sysio;
using namespace sysio::chain;

namespace {

/// The time of every charge and every ranking, so that nothing decays between them. Any time after the epoch would do.
const fc::time_point now{fc::days(1)};

/// Charges `account` a failed transaction of `cpu_us` and `net_bytes` at `now`.
void charge(subjective_billing& billing, account_name account, int64_t cpu_us, uint64_t net_bytes) {
   billing.subjective_bill_failure({}, {{account, {.cpu = fc::microseconds{cpu_us}, .net_bytes = net_bytes}}}, now);
}

/// The `limit` largest bills of `billing` at `now`.
subjective_bills::ranking rank(const subjective_billing& billing, uint32_t limit) {
   return subjective_bills::rank(billing, {.limit = limit}, now);
}

/// The accounts of `bills`, in order.
std::vector<account_name> accounts_of(const std::vector<subjective_bills::account_bill>& bills) {
   std::vector<account_name> accounts;
   for (const auto& b : bills)
      accounts.push_back(b.account);
   return accounts;
}

/// Five accounts whose ranking has a tie and an account billed NET only.
struct ranked_billing {
   static constexpr account_name alice = "alice"_n;
   static constexpr account_name bob   = "bob"_n;
   static constexpr account_name carol = "carol"_n;
   static constexpr account_name dave  = "dave"_n;
   static constexpr account_name erin  = "erin"_n;
   /// dave's whole bill, which is NET only.
   static constexpr uint64_t dave_net_bytes = 40;

   subjective_billing billing;

   /// The ranking: most CPU first, alice before carol at equal CPU, dave (NET only) last.
   const std::vector<account_name> ranking{bob, erin, alice, carol, dave};

   ranked_billing() {
      charge(billing, alice, 100, 10);
      charge(billing, bob, 300, 30);
      charge(billing, carol, 100, 5);
      charge(billing, dave, 0, dave_net_bytes);
      charge(billing, erin, 200, 20);
   }
};

} // namespace

BOOST_AUTO_TEST_SUITE(subjective_bills_tests)

BOOST_AUTO_TEST_CASE(empty_billing_reports_the_allowances) {
   subjective_billing billing;
   auto result = rank(billing, subjective_bills::default_limit);
   BOOST_TEST(!result.disabled);
   BOOST_TEST(result.cpu_allowed_us == config::default_subjective_cpu_us);
   BOOST_TEST(result.net_allowed_bytes == config::default_subjective_net_bytes);
   BOOST_TEST(result.total == 0u);
   BOOST_TEST(result.bills.empty());

   constexpr fc::microseconds cpu_allowed{config::default_subjective_cpu_us / 2};
   constexpr uint32_t         net_allowed = config::default_subjective_net_bytes / 2;
   billing.set_subjective_account_cpu_allowed(cpu_allowed);
   billing.set_subjective_account_net_allowed(net_allowed);
   result = rank(billing, subjective_bills::default_limit);
   BOOST_TEST(result.cpu_allowed_us == cpu_allowed.count());
   BOOST_TEST(result.net_allowed_bytes == net_allowed);
}

BOOST_FIXTURE_TEST_CASE(ranks_by_cpu_then_account, ranked_billing) {
   const auto result = rank(billing, subjective_bills::default_limit);
   BOOST_TEST(result.total == ranking.size());
   BOOST_TEST(accounts_of(result.bills) == ranking, boost::test_tools::per_element());

   // Each bill is the account's whole bill, NET included.
   for (const auto& b : result.bills) {
      const cpu_net_bill expected = billing.get_subjective_bill(b.account, now);
      BOOST_TEST(b.cpu_us == expected.cpu.count());
      BOOST_TEST(b.net_bytes == expected.net_bytes);
   }
   BOOST_TEST(result.bills.back().net_bytes == dave_net_bytes);
}

BOOST_FIXTURE_TEST_CASE(limit_keeps_the_largest_bills, ranked_billing) {
   auto result = rank(billing, 2);
   BOOST_TEST(result.total == ranking.size());
   BOOST_TEST(accounts_of(result.bills) == (std::vector{bob, erin}), boost::test_tools::per_element());

   // A limit inside the tie keeps the account ranked first in it.
   result = rank(billing, 3);
   BOOST_TEST(accounts_of(result.bills) == (std::vector{bob, erin, alice}), boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(an_unset_limit_is_the_default_limit) {
   subjective_billing billing;
   for (uint64_t i = 1; i <= subjective_bills::default_limit + 1; ++i)
      charge(billing, account_name{i}, static_cast<int64_t>(i), i);
   const auto result = subjective_bills::rank(billing, {}, now);
   BOOST_TEST(result.total == subjective_bills::default_limit + 1u);
   BOOST_TEST(result.bills.size() == subjective_bills::default_limit);

   // A request with no limit, or a null one, leaves it unset; a client sending null for "no preference" gets the
   // default rather than 0.
   for (const std::string_view body : {R"({})", R"({"limit": null})"})
      BOOST_TEST(!fc::json::from_string(std::string{body}).as<subjective_bills::params>().limit.has_value());
   BOOST_TEST((fc::json::from_string(R"({"limit": 0})").as<subjective_bills::params>().limit == 0u));
}

BOOST_FIXTURE_TEST_CASE(limit_zero_returns_only_the_totals, ranked_billing) {
   const auto result = rank(billing, 0);
   BOOST_TEST(result.total == ranking.size());
   BOOST_TEST(result.bills.empty());
   BOOST_TEST(result.cpu_allowed_us == config::default_subjective_cpu_us);
}

BOOST_FIXTURE_TEST_CASE(the_largest_limit_returns_every_bill, ranked_billing) {
   const auto result = rank(billing, subjective_bills::max_limit);
   BOOST_TEST(result.total == ranking.size());
   BOOST_TEST(accounts_of(result.bills) == ranking, boost::test_tools::per_element());
}

BOOST_FIXTURE_TEST_CASE(a_limit_above_the_maximum_is_rejected, ranked_billing) {
   for (const uint32_t limit : {subjective_bills::max_limit + 1, std::numeric_limits<uint32_t>::max()})
      BOOST_CHECK_THROW(rank(billing, limit), invalid_http_request);
}

BOOST_AUTO_TEST_CASE(more_bills_than_the_maximum_limit_rank_in_full) {
   // Every billed account is read, however many there are: the limit bounds the bills returned, not the bills ranked.
   constexpr uint64_t accounts = subjective_bills::max_limit * 2;
   subjective_billing billing;
   for (uint64_t i = 1; i <= accounts; ++i)
      charge(billing, account_name{i}, static_cast<int64_t>(i), i);
   const auto result = rank(billing, subjective_bills::max_limit);
   BOOST_TEST(result.total == accounts);
   BOOST_REQUIRE(result.bills.size() == subjective_bills::max_limit);
   // The largest bills are those of the accounts charged last, the largest first.
   BOOST_TEST(result.bills.front().account == account_name{accounts});
   BOOST_TEST(result.bills.back().account == account_name{accounts - subjective_bills::max_limit + 1});
}

BOOST_FIXTURE_TEST_CASE(exempt_accounts_and_disabled_billing_have_no_bills, ranked_billing) {
   billing.disable_account(bob);
   auto result = rank(billing, subjective_bills::default_limit);
   BOOST_TEST(!result.disabled);
   BOOST_TEST(result.total == ranking.size() - 1);
   BOOST_TEST(accounts_of(result.bills) == (std::vector{erin, alice, carol, dave}), boost::test_tools::per_element());

   billing.set_disabled(true);
   result = rank(billing, subjective_bills::default_limit);
   BOOST_TEST(result.disabled);
   BOOST_TEST(result.total == 0u);
   BOOST_TEST(result.bills.empty());
   BOOST_TEST(result.cpu_allowed_us == config::default_subjective_cpu_us);
}

BOOST_AUTO_TEST_CASE(every_limit_returns_the_top_of_an_independent_sort) {
   constexpr uint64_t accounts   = 200;
   constexpr int64_t  max_cpu_us = 20; // few amounts, so many ties
   constexpr uint64_t account_step = 7919; // spreads the account values, so their order is not the charging order

   std::mt19937                           rng(42);
   std::uniform_int_distribution<int64_t> cpu_us(0, max_cpu_us);

   subjective_billing                         billing;
   std::vector<std::tuple<int64_t, uint64_t>> expected; // (CPU, account value), sorted below into the ranking
   for (uint64_t i = 1; i <= accounts; ++i) {
      // A bill of 0 CPU needs NET to be a bill at all.
      const int64_t cpu = cpu_us(rng);
      charge(billing, account_name{i * account_step}, cpu, 1);
      expected.emplace_back(cpu, i * account_step);
   }
   std::ranges::sort(expected, [](const auto& a, const auto& b) {
      return std::get<0>(a) != std::get<0>(b) ? std::get<0>(a) > std::get<0>(b) : std::get<1>(a) < std::get<1>(b);
   });
   std::vector<account_name> ranking;
   for (const auto& [cpu, account] : expected)
      ranking.emplace_back(account);

   for (uint32_t limit = 0; limit <= accounts + 1; ++limit) {
      const auto result = rank(billing, limit);
      BOOST_TEST(result.total == accounts);
      const std::vector<account_name> top(ranking.begin(), ranking.begin() + std::min<uint64_t>(limit, accounts));
      BOOST_TEST(accounts_of(result.bills) == top, boost::test_tools::per_element());
   }
}

BOOST_AUTO_TEST_SUITE_END()
