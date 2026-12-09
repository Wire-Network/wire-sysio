#include <sysio/chain/account_object.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/permission_object.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <sysio/chain/resource_limits_private.hpp>
#include <sysio/testing/tester.hpp>

#include <boost/test/unit_test.hpp>
#include <fc/variant_object.hpp>

#include <test_contracts.hpp>

#include "snapshot_suites.hpp"
#include "snapshot_tester.hpp"

using namespace sysio::chain;
using namespace sysio::testing;
using mvo = fc::mutable_variant_object;

namespace {
/// A privileged `sysio.*` contract, which may bill RAM to any account it names.
constexpr auto contract_account = "sysio.dtest"_n;
/// A privileged account outside `sysio.*`.
constexpr auto privileged_account = "priv"_n;
/// The system account, which authorizes most retirements and so takes over the account records.
constexpr auto pool = config::system_account_name;

constexpr auto retiremany_action = "retiremany"_n;
constexpr auto retirethen_action = "retirethen"_n;
constexpr auto setlimits_action  = "setlimits"_n;
constexpr auto checkres_action   = "checkres"_n;
constexpr auto store_action      = "store"_n;
constexpr auto erase_action      = "erase"_n;
constexpr auto setabiof_action   = "setabiof"_n;
constexpr auto ping_action       = "ping"_n;

constexpr int64_t  record_ram = config::billable_size_v<account_object>;
constexpr uint64_t row_id     = 1;

/// A chain with the retire_account_test contract on a privileged account, and no code on the system account: its
/// contract refuses the actions it does not declare, which includes `retireacct`.
class retire_account_tester : public validating_tester {
public:
   retire_account_tester() {
      create_accounts({contract_account, privileged_account});
      set_code(contract_account, test_contracts::retire_account_test_wasm());
      set_abi(contract_account, test_contracts::retire_account_test_abi());
      set_privileged(contract_account);
      // Privilege lives on the code/ABI record, which setcode creates.
      set_code(privileged_account, test_contracts::retire_account_test_wasm());
      set_privileged(privileged_account);
      set_code(config::system_account_name, std::vector<uint8_t>{});
      // An empty ABI, so create_account sends no setalimits to the system account, which no longer has code.
      set_abi(config::system_account_name, R"({"version":"sysio::abi/1.2"})");
      produce_block();
   }

   /// The native `sysio::retireacct` action for `account`, authorized by `authorizer`.
   static action retire_action(name account, name authorizer = pool) {
      return action(std::vector<permission_level>{{authorizer, config::active_name}}, retireacct{.account = account});
   }

   /// An action of the test contract, authorized by the contract.
   action contract_action(action_name act_name, const fc::variant_object& data) const {
      return get_action(contract_account, act_name, {{contract_account, config::active_name}}, data);
   }

   /// Pushes `actions` in one transaction, signed by the active keys of `signers`.
   transaction_trace_ptr push_actions(std::vector<action> actions, const std::vector<name>& signers) {
      signed_transaction trx;
      trx.actions = std::move(actions);
      set_transaction_headers(trx);
      for (const name signer : signers)
         trx.sign(get_private_key(signer, "active"), control->get_chain_id());
      return push_transaction(trx);
   }

   /// Checks that a contract reads `account`'s RAM usage and limits as these values.
   void check_resources(name account, int64_t ram_usage, int64_t ram_bytes, int64_t net_weight, int64_t cpu_weight) {
      push_action(contract_account, checkres_action, contract_account,
                  mvo()("account", account)("ram_usage", ram_usage)("ram_bytes", ram_bytes)("net_weight", net_weight)(
                     "cpu_weight", cpu_weight));
   }

   const resource_limits::resource_limits_manager& resources() const {
      return control->get_resource_limits_manager();
   }
   int64_t ram_usage(name account) const { return resources().get_account_ram_usage(account); }
   bool    has_resources(name account) const { return resources().has_account_resources(account); }

   const permission_object* find_permission(name account, name permission) const {
      return control->db().find<permission_object, by_owner>(boost::make_tuple(account, permission));
   }
   bool is_retired(name account) const {
      return control->find_account(account) != nullptr && find_permission(account, config::owner_name) == nullptr &&
             find_permission(account, config::active_name) == nullptr;
   }

   const resource_limits::resource_limits_state_object& totals() const {
      return control->db().get<resource_limits::resource_limits_state_object>();
   }

   /// The RAM delta `trace` records for `account`, summed over its action traces.
   static int64_t ram_delta(const transaction_trace_ptr& trace, name account) {
      int64_t delta = 0;
      for (const auto& at : trace->action_traces)
         for (const auto& d : at.account_ram_deltas)
            if (d.account == account)
               delta += d.delta;
      return delta;
   }

   /// Expects retiring `account` to fail with `message` and to leave it untouched.
   void require_refused(name account, const std::string& message, name authorizer = pool) {
      const bool had_owner = find_permission(account, config::owner_name) != nullptr;
      BOOST_REQUIRE_EXCEPTION(retire_account(account, authorizer), action_validate_exception,
                              fc_exception_message_contains(message));
      BOOST_REQUIRE_EQUAL(find_permission(account, config::owner_name) != nullptr, had_owner);
   }
};

/// The limits `account` has committed, before any change waiting for the end of the block.
struct committed_limits {
   int64_t ram_bytes  = 0;
   int64_t net_weight = 0;
   int64_t cpu_weight = 0;
};

committed_limits limits_of(const resource_limits::resource_limits_manager& rl, name account) {
   committed_limits l;
   rl.get_account_limits(account, l.ram_bytes, l.net_weight, l.cpu_weight);
   return l;
}

/// What a committed limit adds to its chain-wide total: nothing when it is unlimited.
uint64_t counted(int64_t value) { return value > 0 ? static_cast<uint64_t>(value) : 0; }
} // namespace

BOOST_AUTO_TEST_SUITE(retire_account_tests)

BOOST_FIXTURE_TEST_CASE(releases_an_unused_account, retire_account_tester) try {
   const auto alice = "alice"_n;
   create_account(alice);
   produce_block();

   const int64_t          usage       = ram_usage(alice);
   const int64_t          pool_usage  = ram_usage(pool);
   const committed_limits limits      = limits_of(resources(), alice);
   const auto             totals_were = totals();

   const auto trace = retire_account(alice);

   // The record stays and keeps the name; everything else is gone.
   BOOST_REQUIRE(is_retired(alice));
   BOOST_REQUIRE(!has_resources(alice));
   BOOST_REQUIRE(control->find_account_metadata(alice) == nullptr);
   BOOST_REQUIRE_THROW(create_account(alice), account_name_exists_exception);

   // The account's whole usage leaves it, and the authorizer takes over its record.
   BOOST_REQUIRE_EQUAL(ram_delta(trace, alice), -usage);
   BOOST_REQUIRE_EQUAL(ram_delta(trace, pool), record_ram);
   BOOST_REQUIRE_EQUAL(ram_usage(pool), pool_usage + record_ram);

   // Its committed limits leave the chain-wide totals at once.
   BOOST_REQUIRE_EQUAL(totals().total_ram_bytes, totals_were.total_ram_bytes - counted(limits.ram_bytes));
   BOOST_REQUIRE_EQUAL(totals().total_net_weight, totals_were.total_net_weight - counted(limits.net_weight));
   BOOST_REQUIRE_EQUAL(totals().total_cpu_weight, totals_were.total_cpu_weight - counted(limits.cpu_weight));

   // A contract reads its usage and limits as zero.
   check_resources(alice, 0, 0, 0, 0);
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(a_privileged_contract_retires_a_list, retire_account_tester) try {
   const std::vector<name> accounts{"list.a"_n, "list.b"_n, "list.c"_n};
   create_accounts(accounts);
   produce_block();

   push_action(contract_account, retiremany_action, contract_account, mvo()("accounts", accounts));
   for (const name account : accounts) {
      BOOST_REQUIRE(is_retired(account));
      BOOST_REQUIRE(!has_resources(account));
   }

   // A name listed twice fails on its second action, and the whole transaction rolls back.
   const auto twice = "list.twice"_n;
   create_account(twice);
   BOOST_REQUIRE_EXCEPTION(push_action(contract_account, retiremany_action, contract_account,
                                       mvo()("accounts", std::vector<name>{twice, twice})),
                           action_validate_exception, fc_exception_message_contains("was already retired"));
   BOOST_REQUIRE(!is_retired(twice));
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(keeps_the_row_of_an_account_paying_for_other_rows, retire_account_tester) try {
   const auto erin = "erin"_n;
   create_account(erin);
   produce_block();

   // The contract bills erin for a row in its own table.
   const int64_t usage_before_row = ram_usage(erin);
   push_action(contract_account, store_action, contract_account, mvo()("id", row_id)("payer", erin));
   const int64_t row_ram = ram_usage(erin) - usage_before_row;
   BOOST_REQUIRE_GT(row_ram, 0);

   const int64_t own_rows = resource_limits::resource_limits_manager::account_resources_billable_size();
   retire_account(erin);
   BOOST_REQUIRE(is_retired(erin));
   BOOST_REQUIRE(has_resources(erin));
   BOOST_REQUIRE_EQUAL(ram_usage(erin), own_rows + row_ram);

   // The contract still erases the row, refunding erin.
   push_action(contract_account, erase_action, contract_account, mvo()("id", row_id));
   BOOST_REQUIRE_EQUAL(ram_usage(erin), own_rows);

   // A later action releases the row. It bills no one: neither the earlier nor the later authorizer's usage moves.
   const int64_t pool_usage     = ram_usage(pool);
   const int64_t contract_usage = ram_usage(contract_account);
   retire_account(erin, contract_account);
   BOOST_REQUIRE(!has_resources(erin));
   BOOST_REQUIRE_EQUAL(ram_usage(pool), pool_usage);
   BOOST_REQUIRE_EQUAL(ram_usage(contract_account), contract_usage);

   produce_block();
   require_refused(erin, "was already retired");
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(removes_the_code_and_abi_record, retire_account_tester) try {
   const auto dave = "dave"_n;
   create_account(dave);
   set_abi(dave, test_contracts::retire_account_test_abi());
   produce_block();
   BOOST_REQUIRE(control->find_account_metadata(dave) != nullptr);

   // The record and its ABI go with the rest of the account's RAM.
   const int64_t usage = ram_usage(dave);
   const auto    trace = retire_account(dave);
   BOOST_REQUIRE(control->find_account_metadata(dave) == nullptr);
   BOOST_REQUIRE(is_retired(dave));
   BOOST_REQUIRE(!has_resources(dave));
   BOOST_REQUIRE_EQUAL(ram_delta(trace, dave), -usage);
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(drops_a_limit_change_waiting_for_the_block, retire_account_tester) try {
   const auto alice = "alice"_n;
   create_account(alice);
   produce_block();
   const committed_limits limits      = limits_of(resources(), alice);
   const auto             totals_were = totals();

   // A limit change waits for the end of the block, then the account goes in the same block.
   constexpr int64_t waiting_ram    = 5'000;
   constexpr int64_t waiting_weight = 7;
   push_action(contract_account, setlimits_action, contract_account,
               mvo()("account", alice)("ram_bytes", waiting_ram)("net_weight", waiting_weight)(
                  "cpu_weight", waiting_weight));
   retire_account(alice);
   BOOST_REQUIRE(!has_resources(alice));

   // The block finalizes, and the totals lose the committed limits only.
   produce_block();
   BOOST_REQUIRE_EQUAL(totals().total_ram_bytes, totals_were.total_ram_bytes - counted(limits.ram_bytes));
   BOOST_REQUIRE_EQUAL(totals().total_net_weight, totals_were.total_net_weight - counted(limits.net_weight));
   BOOST_REQUIRE_EQUAL(totals().total_cpu_weight, totals_were.total_cpu_weight - counted(limits.cpu_weight));
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(releases_after_limits_are_lowered_in_the_same_transaction, retire_account_tester) try {
   const auto alice = "alice"_n;
   create_account(alice);
   produce_block();

   // A zero RAM quota is below the account's usage, which the end of the transaction would refuse if it were checked.
   push_actions({contract_action(setlimits_action,
                                 mvo()("account", alice)("ram_bytes", 0)("net_weight", 0)("cpu_weight", 0)),
                 retire_action(alice)},
                {contract_account, pool});
   BOOST_REQUIRE(!has_resources(alice));
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(released_account_cannot_be_billed, retire_account_tester) try {
   const auto alice = "alice"_n;
   const auto bob   = "bob"_n;
   create_accounts({alice, bob});
   produce_block();

   // Setting limits after the release in the same transaction fails, and rolls the retirement back.
   BOOST_REQUIRE_EXCEPTION(
      push_actions({retire_action(alice), contract_action(setlimits_action, mvo()("account", alice)("ram_bytes", 0)(
                                                                               "net_weight", 0)("cpu_weight", 0))},
                   {pool, contract_account}),
      account_query_exception, fc_exception_message_contains("has no resource limits"));
   BOOST_REQUIRE(!is_retired(alice));

   // A row billed to the account fails once it is released.
   retire_account(bob);
   BOOST_REQUIRE_EXCEPTION(push_action(contract_account, store_action, contract_account,
                                       mvo()("id", row_id)("payer", bob)),
                           account_query_exception, fc_exception_message_contains("has no resource limits"));

   // Not even a privileged contract can send an action as the account, since its permissions are gone.
   BOOST_REQUIRE_EXCEPTION(push_action(contract_account, setabiof_action, contract_account, mvo()("account", bob)),
                           action_validate_exception, fc_exception_message_contains("non-existent permission"));
   BOOST_REQUIRE(control->find_account_metadata(bob) == nullptr);
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(refuses_accounts_it_cannot_retire, retire_account_tester) try {
   const auto system     = "sysio.other"_n;
   const auto coder      = "coder"_n;
   const auto leftover   = "leftover"_n;
   const auto linker     = "linker"_n;
   const auto extra      = "extra"_n;
   const auto extra_perm = "extraperm"_n;
   const auto alice      = "alice"_n;
   create_accounts({system, coder, leftover, linker, extra, alice});
   set_code(coder, test_contracts::retire_account_test_wasm());
   produce_block();

   // A contract that stored a row in its own table and then cleared its code still holds the row.
   set_code(leftover, test_contracts::retire_account_test_wasm());
   set_abi(leftover, test_contracts::retire_account_test_abi());
   push_action(leftover, store_action, leftover, mvo()("id", row_id)("payer", leftover));
   set_code(leftover, std::vector<uint8_t>{});

   link_authority(linker, contract_account, config::active_name, ping_action);
   set_authority(extra, extra_perm, authority(get_public_key(extra, extra_perm.to_string())), config::active_name);
   produce_block();

   require_refused("nobody"_n, "does not exist");
   require_refused(privileged_account, "Cannot retire privileged account");
   require_refused(system, "Cannot retire system account");
   require_refused(pool, "Cannot retire system account", privileged_account);
   require_refused(coder, "which has code");
   require_refused(leftover, "which has rows in its own tables");
   require_refused(linker, "which links");
   require_refused(extra, "which has permission");
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(refuses_an_account_that_authorizes_an_action_in_the_transaction, retire_account_tester) try {
   const auto henry = "henry"_n;
   create_account(henry);
   produce_block();

   const action ping = get_action(contract_account, ping_action, {{henry, config::active_name}},
                                  mvo()("account", henry));
   const std::string message = "which authorizes an action in this transaction";

   // An action that ran before the retirement, and one still waiting to run after it.
   BOOST_REQUIRE_EXCEPTION(push_actions({ping, retire_action(henry)}, {henry, pool}), action_validate_exception,
                           fc_exception_message_contains(message));
   BOOST_REQUIRE_EXCEPTION(push_actions({retire_action(henry), ping}, {pool, henry}), action_validate_exception,
                           fc_exception_message_contains(message));

   // An inline action queued behind the retirement, its authorization already checked.
   BOOST_REQUIRE_EXCEPTION(push_action(contract_account, retirethen_action, contract_account,
                                       mvo()("account", henry)),
                           action_validate_exception, fc_exception_message_contains(message));
   BOOST_REQUIRE(!is_retired(henry));
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(only_a_privileged_account_authorizes_it, retire_account_tester) try {
   const auto alice = "alice"_n;
   const auto bob   = "bob"_n;
   create_accounts({alice, bob});
   produce_block();

   require_refused(alice, "Only a privileged account can retire an account", bob);
   const std::vector<permission_level> two_authorizers{{pool, config::active_name},
                                                       {privileged_account, config::active_name}};
   BOOST_REQUIRE_EXCEPTION(push_actions({action(two_authorizers, retireacct{.account = alice})},
                                        {pool, privileged_account}),
                           irrelevant_auth_exception,
                           fc_exception_message_contains("should only have one declared authorization"));
   BOOST_REQUIRE(!is_retired(alice));

   // An account cannot lower the permission that authorizes it.
   BOOST_REQUIRE_EXCEPTION(link_authority(bob, config::system_account_name, config::owner_name,
                                          retireacct::get_name()),
                           action_validate_exception, fc_exception_message_contains("Cannot link sysio::retireacct"));

   // A read-only transaction cannot retire either.
   signed_transaction trx;
   trx.actions.emplace_back(std::vector<permission_level>{}, retireacct{.account = alice});
   set_transaction_headers(trx);
   BOOST_REQUIRE_EXCEPTION(push_transaction(trx, fc::time_point::maximum(), DEFAULT_BILLED_CPU_TIME_US, false,
                                            transaction_metadata::trx_type::read_only),
                           action_validate_exception,
                           fc_exception_message_contains("not allowed in read-only transaction"));
   BOOST_REQUIRE(!is_retired(alice));

   // Any privileged account may authorize it, not only the system account, and takes over the account record.
   const auto trace = retire_account(alice, privileged_account);
   BOOST_REQUIRE(is_retired(alice));
   BOOST_REQUIRE_EQUAL(ram_delta(trace, privileged_account), record_ram);
   BOOST_REQUIRE_EQUAL(ram_delta(trace, pool), 0);
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(a_link_for_every_system_action_does_not_lower_its_permission, retire_account_tester) try {
   const auto alice = "alice"_n;
   const auto low   = "low"_n;
   create_account(alice);
   // The privileged account links a permission below `active` to every action of the system account.
   set_authority(privileged_account, low, authority(get_public_key(privileged_account, low.to_string())),
                 config::active_name);
   link_authority(privileged_account, config::system_account_name, low);
   produce_block();

   signed_transaction trx;
   trx.actions.emplace_back(std::vector<permission_level>{{privileged_account, low}}, retireacct{.account = alice});
   set_transaction_headers(trx);
   trx.sign(get_private_key(privileged_account, low.to_string()), control->get_chain_id());
   BOOST_REQUIRE_EXCEPTION(push_transaction(trx), irrelevant_auth_exception,
                           fc_exception_message_contains("minimum authority is"));
   BOOST_REQUIRE(!is_retired(alice));

   retire_account(alice, privileged_account);
   BOOST_REQUIRE(is_retired(alice));
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(a_new_account_may_name_its_own_permissions, validating_tester) try {
   const auto self_named = "selfnamed"_n;
   const auto push_newaccount = [&](name account, const authority& active) {
      signed_transaction trx;
      trx.actions.emplace_back(std::vector<permission_level>{{config::system_account_name, config::active_name}},
                               newaccount{.creator = config::system_account_name,
                                          .name    = account,
                                          .owner   = authority(get_public_key(account, "owner")),
                                          .active  = active});
      set_transaction_headers(trx);
      trx.sign(get_private_key(config::system_account_name, "active"), control->get_chain_id());
      return push_transaction(trx);
   };

   // Its `active` names its own `owner`, which newaccount creates in the same action.
   push_newaccount(self_named, authority(1, {}, {permission_level_weight{{self_named, config::owner_name}, 1}}));
   BOOST_REQUIRE(control->find_account(self_named) != nullptr);

   // A permission of another account must still exist.
   const auto other = "other"_n;
   BOOST_REQUIRE_EXCEPTION(
      push_newaccount(other, authority(1, {}, {permission_level_weight{{config::system_account_name, "nosuch"_n}, 1}})),
      action_validate_exception, fc_exception_message_contains("does not exist"));
   BOOST_REQUIRE(control->find_account(other) == nullptr);
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(retired_account_is_notified_but_never_signs, retire_account_tester) try {
   const auto alice = "alice"_n;
   const auto ivan  = "ivan"_n;
   create_accounts({alice, ivan});
   // ivan's active is satisfied by its own key or by alice@active.
   set_authority(ivan, config::active_name,
                 authority(1, {key_weight{get_public_key(ivan, "active"), 1}},
                           {permission_level_weight{{alice, config::active_name}, 1}}),
                 config::owner_name);
   produce_block();

   retire_account(alice);

   // Notifications still reach it.
   push_action(contract_account, ping_action, contract_account, mvo()("account", alice));

   // Its old keys sign for nothing.
   BOOST_REQUIRE_THROW(push_action(contract_account, ping_action, alice, mvo()("account", alice)), fc::exception);

   // An authority that lists it still works through its other keys, and no new authority can list it.
   push_action(contract_account, ping_action, ivan, mvo()("account", ivan));
   BOOST_REQUIRE_EXCEPTION(set_authority(ivan, "another"_n,
                                         authority(1, {}, {permission_level_weight{{alice, config::active_name}, 1}}),
                                         config::active_name),
                           action_validate_exception, fc_exception_message_contains("does not exist"));
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE(retired_accounts_survive_a_snapshot, SNAPSHOT_SUITE, snapshot_suites) try {
   retire_account_tester chain;
   const auto released = "released"_n;
   const auto kept     = "kept"_n;
   chain.create_accounts({released, kept});
   chain.produce_block();
   chain.push_action(contract_account, store_action, contract_account, mvo()("id", row_id)("payer", kept));
   chain.retire_account(released);
   chain.retire_account(kept);
   BOOST_REQUIRE(!chain.has_resources(released));
   BOOST_REQUIRE(chain.has_resources(kept));
   chain.produce_block();
   chain.control->abort_block();

   auto writer = SNAPSHOT_SUITE::get_writer();
   chain.control->write_snapshot(writer);
   auto snapshot = SNAPSHOT_SUITE::finalize(writer);
   snapshotted_tester restored(chain.get_config(), SNAPSHOT_SUITE::get_reader(snapshot), 0);
   BOOST_REQUIRE_EQUAL(chain.control->calculate_integrity_hash().str(),
                       restored.control->calculate_integrity_hash().str());

   const auto& restored_resources   = restored.control->get_resource_limits_manager();
   const auto& restored_permissions = restored.control->db().get_index<permission_index, by_owner>();
   for (const name account : {released, kept}) {
      BOOST_REQUIRE(restored.control->find_account(account) != nullptr);
      BOOST_REQUIRE(restored_permissions.find(boost::make_tuple(account, config::owner_name)) ==
                    restored_permissions.end());
   }
   BOOST_REQUIRE(!restored_resources.has_account_resources(released));
   BOOST_REQUIRE(restored_resources.has_account_resources(kept));

   // Both chains apply the next block the same way.
   chain.push_action(contract_account, erase_action, contract_account, mvo()("id", row_id));
   chain.retire_account(kept);
   BOOST_REQUIRE(!chain.has_resources(kept));
   const auto block = chain.produce_block();
   chain.control->abort_block();
   restored.push_block(block);
   BOOST_REQUIRE_EQUAL(chain.control->calculate_integrity_hash().str(),
                       restored.control->calculate_integrity_hash().str());
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
