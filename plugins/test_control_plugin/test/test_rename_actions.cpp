#include <boost/test/unit_test.hpp>

#include <sysio/test_control_plugin/test_control_plugin.hpp>

using namespace sysio;
using namespace sysio::chain::literals;

namespace {

chain::transaction make_trx(std::initializer_list<chain::name> action_names) {
   chain::transaction trx;
   for (chain::name action_name : action_names)
      trx.actions.emplace_back(std::vector<chain::permission_level>{}, "payloadless"_n, action_name, chain::bytes{});
   return trx;
}

std::vector<std::string> action_names(const chain::transaction& trx) {
   std::vector<std::string> names;
   for (const chain::action& act : trx.actions)
      names.push_back(act.name.to_string());
   return names;
}

constexpr chain::name from  = "doitslow"_n;
constexpr chain::name to    = "doitforever"_n;
constexpr chain::name other = "doit"_n;

} // namespace

BOOST_AUTO_TEST_SUITE(rename_actions_tests)

BOOST_AUTO_TEST_CASE(renames_first_middle_last_and_repeated_matches) {
   chain::transaction trx = make_trx({from, other, from, other, from});
   BOOST_TEST(rename_actions(trx, from, to));
   const std::vector<std::string> expected{to.to_string(), other.to_string(), to.to_string(), other.to_string(),
                                          to.to_string()};
   BOOST_TEST(action_names(trx) == expected, boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(renames_only_the_match_ahead_of_a_kept_action) {
   chain::transaction trx = make_trx({from, other});
   BOOST_TEST(rename_actions(trx, from, to));
   const std::vector<std::string> expected{to.to_string(), other.to_string()};
   BOOST_TEST(action_names(trx) == expected, boost::test_tools::per_element());
}

BOOST_AUTO_TEST_CASE(absent_match_changes_nothing) {
   chain::transaction trx = make_trx({other, other});
   BOOST_TEST(!rename_actions(trx, from, to));
   const std::vector<std::string> expected{other.to_string(), other.to_string()};
   BOOST_TEST(action_names(trx) == expected, boost::test_tools::per_element());
}

BOOST_AUTO_TEST_SUITE_END()
