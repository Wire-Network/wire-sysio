#include <boost/test/unit_test.hpp>

#include <sysio/chain/abi_def.hpp>
#include <sysio/chain/config.hpp>
#include <sysio/chain/contract_types.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <sysio/chain/wast_to_wasm.hpp>

#include "sysio.system_tester.hpp"

#include <string>

using namespace sysio_system;

namespace {

constexpr name alice     = "alice1111111"_n;
constexpr name link_code = "sysio.token"_n;

constexpr char small_wast[] = R"=====((module (export "apply" (func $apply)) (func $apply (param i64 i64 i64))))=====";

/**
 * sysio.system's setcode and setabi handlers require the account to be within its RAM quota once the chain has
 * stored the code or ABI. Links, which the chain checks only at the end of the transaction, put the account over its
 * quota for the rest of a transaction.
 */
struct ram_quota_tester : sysio_system_tester {
   int64_t ram_usage() const { return control->get_resource_limits_manager().get_account_ram_usage(alice); }

   /// Sets alice's RAM quota to `ram_bytes`; CPU and NET become unlimited.
   void set_ram_limit(int64_t ram_bytes) {
      base_tester::push_action(config::system_account_name, "setalimits"_n, config::system_account_name,
                               mvo()("account", alice)("ram_bytes", ram_bytes)("net_weight", -1)("cpu_weight", -1));
      produce_block();
   }

   void set_ram_headroom(int64_t headroom) { set_ram_limit(ram_usage() + headroom); }

   /// Pushes `actions` as one transaction signed with alice's active key.
   action_result push_actions(vector<action> actions) {
      try {
         signed_transaction trx;
         trx.actions = std::move(actions);
         set_transaction_headers(trx);
         trx.sign(get_private_key(alice, "active"), control->get_chain_id());
         push_transaction(trx);
         produce_block();
         return success();
      } catch (const fc::exception& ex) {
         return ex.top_message();
      }
   }

   static vector<permission_level> active_auth() { return {{alice, config::active_name}}; }

   static action setcode_action(const vector<uint8_t>& wasm) {
      return action(active_auth(), setcode{.account = alice, .code = bytes(wasm.begin(), wasm.end())});
   }

   static action setabi_action(const bytes& abi) { return action(active_auth(), setabi{.account = alice, .abi = abi}); }

   static action linkauth_action(name type) {
      linkauth link;
      link.account     = alice;
      link.code        = link_code;
      link.type        = type;
      link.requirement = config::active_name;
      return action(active_auth(), link);
   }

   /// `count` links, each billed to alice only at the end of the transaction.
   static vector<action> links(size_t count) {
      vector<action> actions;
      for (size_t i = 0; i < count; ++i)
         actions.push_back(linkauth_action(name{"act" + std::string(1, static_cast<char>('a' + i))}));
      return actions;
   }

   /// A valid packed ABI of at least `min_size` bytes.
   static bytes abi_of_size(size_t min_size) {
      abi_def abi;
      abi.version = "sysio::abi/1.2";
      abi.ricardian_clauses.push_back(clause_pair{"padding", std::string(min_size, 'x')});
      return fc::raw::pack(abi);
   }

   static int64_t code_ram(const vector<uint8_t>& wasm) {
      return static_cast<int64_t>(wasm.size()) * static_cast<int64_t>(config::setcode_ram_bytes_multiplier);
   }

   /// Whether sysio.system's check refused the transaction, as opposed to the chain's end-of-transaction check,
   /// whose message has no assertion prefix.
   static bool contract_refused(const action_result& result) {
      return result.starts_with(wasm_assert_msg("account " + alice.to_string() + " has insufficient ram"));
   }
};

} // namespace

BOOST_AUTO_TEST_SUITE(sysio_system_ram_quota_tests)

// Code that does not fit fails even though the next action clears it again.
BOOST_FIXTURE_TEST_CASE(setcode_must_fit_when_it_runs, ram_quota_tester) try {
   const vector<uint8_t> wasm = contracts::token_wasm();
   set_ram_headroom(code_ram(wasm) - 1);
   const int64_t usage_before = ram_usage();
   BOOST_TEST(contract_refused(push_actions({setcode_action(wasm), setcode_action({})})));
   BOOST_TEST(ram_usage() == usage_before);
} FC_LOG_AND_RETHROW()

// An ABI that does not fit fails even though the next action clears it again.
BOOST_FIXTURE_TEST_CASE(setabi_must_fit_when_it_runs, ram_quota_tester) try {
   constexpr int64_t headroom = 1024;
   set_ram_headroom(headroom);
   const int64_t usage_before = ram_usage();
   BOOST_TEST(contract_refused(push_actions({setabi_action(abi_of_size(2 * headroom)), setabi_action({})})));
   BOOST_TEST(ram_usage() == usage_before);
} FC_LOG_AND_RETHROW()

// Code and ABIs that fit deploy, grow and shrink.
BOOST_FIXTURE_TEST_CASE(changes_within_quota_succeed, ram_quota_tester) try {
   const vector<uint8_t> large = contracts::token_wasm();
   const vector<uint8_t> small = wast_to_wasm(small_wast);
   const bytes abi = abi_of_size(1024);
   constexpr int64_t slack = 4096; // the account metadata and the hash rows sysio.system records
   set_ram_headroom(code_ram(large) + static_cast<int64_t>(abi.size()) + slack);

   BOOST_REQUIRE_EQUAL(success(), push_actions({setcode_action(small), setabi_action(abi)}));
   BOOST_REQUIRE_EQUAL(success(), push_actions({setcode_action(large)}));
   BOOST_REQUIRE_EQUAL(success(), push_actions({setcode_action(small)}));
   BOOST_REQUIRE_EQUAL(success(), push_actions({setabi_action({})}));
} FC_LOG_AND_RETHROW()

// Clearing code earlier in the transaction makes room for an ABI.
BOOST_FIXTURE_TEST_CASE(ram_freed_earlier_counts, ram_quota_tester) try {
   const vector<uint8_t> wasm = contracts::token_wasm();
   constexpr int64_t slack = 1024;
   set_ram_headroom(code_ram(wasm) + slack);
   BOOST_REQUIRE_EQUAL(success(), push_actions({setcode_action(wasm)}));
   set_ram_headroom(0);

   const bytes abi = abi_of_size(static_cast<size_t>(code_ram(wasm) / 2));
   BOOST_REQUIRE_EQUAL(success(), push_actions({setcode_action({}), setabi_action(abi)}));
} FC_LOG_AND_RETHROW()

// The account must be within its quota once setcode or setabi finishes, whatever earlier actions billed it.
BOOST_FIXTURE_TEST_CASE(over_quota_mid_transaction, ram_quota_tester) try {
   const vector<uint8_t> wasm = contracts::token_wasm();
   constexpr size_t abi_size = 2048;
   constexpr int64_t slack = 4096;
   set_ram_headroom(code_ram(wasm) + static_cast<int64_t>(abi_size) + slack);
   BOOST_REQUIRE_EQUAL(success(), push_actions({setcode_action(wasm), setabi_action(abi_of_size(abi_size))}));
   set_ram_headroom(0);

   // The links leave the account over its quota, which they bill only while sysio does not sponsor them; clearing
   // the code at the end frees more than they take, so the end of the transaction fits and only the setcode / setabi
   // check can refuse it.
   base_tester::push_action(config::system_account_name, "setauthspon"_n, config::system_account_name,
                            mvo()("max_permissions", 0)("max_links", 0)("max_total_bytes", fc::variant()));
   constexpr size_t link_count = 4;
   auto after_links = [&](vector<action> changes) {
      vector<action> actions = links(link_count);
      for (action& change : changes)
         actions.push_back(std::move(change));
      return actions;
   };

   // Growing while over the quota fails.
   BOOST_TEST(contract_refused(
      push_actions(after_links({setabi_action(abi_of_size(abi_size + 64)), setcode_action({})}))));

   // A shrink too small to bring the account back within its quota fails as well.
   BOOST_TEST(contract_refused(
      push_actions(after_links({setabi_action(abi_of_size(abi_size - 64)), setcode_action({})}))));

   // Clearing the code first brings the account back within its quota, so it passes.
   BOOST_REQUIRE_EQUAL(success(), push_actions(after_links({setcode_action({})})));
} FC_LOG_AND_RETHROW()

// An account with unlimited RAM always passes.
BOOST_FIXTURE_TEST_CASE(unlimited_account_passes, ram_quota_tester) try {
   set_ram_limit(-1);
   BOOST_REQUIRE_EQUAL(success(), push_actions({setcode_action(contracts::token_wasm())}));
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
