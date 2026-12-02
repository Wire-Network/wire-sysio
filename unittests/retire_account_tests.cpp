#include <sysio/chain/account_object.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/permission_object.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <sysio/chain/resource_limits_private.hpp>
#include <sysio/testing/tester.hpp>

#include <boost/test/unit_test.hpp>
#include <fc/io/raw.hpp>
#include <fc/variant_object.hpp>

#include <test_contracts.hpp>

#include "snapshot_suites.hpp"
#include "snapshot_tester.hpp"

using namespace sysio::chain;
using namespace sysio::testing;
using mvo = fc::mutable_variant_object;

namespace {
/// A privileged `sysio.*` account, which may bill RAM to any account it names.
constexpr auto contract_account = "sysio.dtest"_n;
/// The payer of the account record in most cases, as the pool that funds account creation.
constexpr auto pool = config::system_account_name;

constexpr auto retire_action        = "retire"_n;
constexpr auto retiremany_action    = "retiremany"_n;
constexpr auto retthenlim_action = "retthenlim"_n;
constexpr auto limthenret_action = "limthenret"_n;
constexpr auto setlimits_action  = "setlimits"_n;
constexpr auto checkres_action   = "checkres"_n;
constexpr auto retireself_action    = "retireself"_n;
constexpr auto store_action      = "store"_n;
constexpr auto erase_action      = "erase"_n;
constexpr auto setabiof_action   = "setabiof"_n;
constexpr auto ping_action       = "ping"_n;

constexpr int64_t  record_ram = config::billable_size_v<account_object>;
constexpr uint64_t row_id     = 1;

/// A chain with the retire_account_test contract on a privileged account.
class retire_account_tester : public validating_tester {
public:
   retire_account_tester() {
      create_account(contract_account);
      set_code(contract_account, test_contracts::retire_account_test_wasm());
      set_abi(contract_account, test_contracts::retire_account_test_abi());
      set_privileged(contract_account);
      produce_block();
   }

   /// Retires `account` through the contract.
   transaction_trace_ptr push_retire(name account, name payer = pool) {
      return push_action(contract_account, retire_action, contract_account, mvo()("account", account)("payer", payer));
   }

   /// What the contract's first action returned.
   static int64_t returned(const transaction_trace_ptr& trace) {
      return fc::raw::unpack<int64_t>(trace->action_traces.at(0).return_value);
   }

   /// Retires `account` through the contract and returns what retire_account returned.
   int64_t retire_account(name account, name payer = pool) { return returned(push_retire(account, payer)); }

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
   void require_refused(name account, const std::string& message, name payer = pool) {
      const bool had_owner = find_permission(account, config::owner_name) != nullptr;
      BOOST_REQUIRE_EXCEPTION(push_retire(account, payer), action_validate_exception,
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

   const auto trace = push_retire(alice);
   BOOST_REQUIRE_EQUAL(returned(trace), 0);

   // The record stays and keeps the name; everything else is gone.
   BOOST_REQUIRE(is_retired(alice));
   BOOST_REQUIRE(!has_resources(alice));
   BOOST_REQUIRE(control->find_account_metadata(alice) == nullptr);
   BOOST_REQUIRE_THROW(create_account(alice), account_name_exists_exception);

   // The account's whole usage leaves it, and the pool takes over its record.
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

BOOST_FIXTURE_TEST_CASE(retires_a_list, retire_account_tester) try {
   const std::vector<name> accounts{"list.a"_n, "list.b"_n, "list.c"_n};
   create_accounts(accounts);
   produce_block();

   const auto trace = push_action(contract_account, retiremany_action, contract_account,
                                  mvo()("accounts", accounts)("payer", pool));
   BOOST_REQUIRE_EQUAL(returned(trace), 0);
   for (const name account : accounts) {
      BOOST_REQUIRE(is_retired(account));
      BOOST_REQUIRE(!has_resources(account));
   }

   // A name listed twice fails on its second call, and the whole action rolls back.
   const auto twice = "list.twice"_n;
   create_account(twice);
   BOOST_REQUIRE_EXCEPTION(push_action(contract_account, retiremany_action, contract_account,
                                       mvo()("accounts", std::vector<name>{twice, twice})("payer", pool)),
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
   BOOST_REQUIRE_EQUAL(retire_account(erin), own_rows + row_ram);
   BOOST_REQUIRE(is_retired(erin));
   BOOST_REQUIRE(has_resources(erin));
   BOOST_REQUIRE_EQUAL(ram_usage(erin), own_rows + row_ram);

   // The contract still erases the row, refunding erin.
   push_action(contract_account, erase_action, contract_account, mvo()("id", row_id));
   BOOST_REQUIRE_EQUAL(ram_usage(erin), own_rows);

   // A later call releases the row. It does not use its payer: neither payer's usage moves.
   const int64_t pool_usage     = ram_usage(pool);
   const int64_t contract_usage = ram_usage(contract_account);
   BOOST_REQUIRE_EQUAL(retire_account(erin, contract_account), 0);
   BOOST_REQUIRE(!has_resources(erin));
   BOOST_REQUIRE_EQUAL(ram_usage(pool), pool_usage);
   BOOST_REQUIRE_EQUAL(ram_usage(contract_account), contract_usage);

   produce_block();
   require_refused(erin, "was already retired");
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(removes_an_abi_only_record, retire_account_tester) try {
   const auto dave = "dave"_n;
   create_account(dave);
   produce_block();

   // setabi bills dave for the code/ABI record and the ABI, and the system contract bills it for an abihash row.
   const int64_t usage_before_abi = ram_usage(dave);
   set_abi(dave, test_contracts::retire_account_test_abi());
   produce_block();
   const auto* metadata = control->find_account_metadata(dave);
   BOOST_REQUIRE(metadata != nullptr);
   const int64_t record_and_abi = config::billable_size_v<account_metadata_object> + metadata->abi.size();
   const int64_t abihash_row    = ram_usage(dave) - usage_before_abi - record_and_abi;
   BOOST_REQUIRE_GT(abihash_row, 0);

   // The record goes; the abihash row keeps the resource row.
   const int64_t own_rows = resource_limits::resource_limits_manager::account_resources_billable_size();
   BOOST_REQUIRE_EQUAL(retire_account(dave), own_rows + abihash_row);
   BOOST_REQUIRE(control->find_account_metadata(dave) == nullptr);
   BOOST_REQUIRE(is_retired(dave));
   BOOST_REQUIRE(has_resources(dave));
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
   BOOST_REQUIRE_EQUAL(retire_account(alice), 0);

   // The block finalizes, and the totals lose the committed limits only.
   produce_block();
   BOOST_REQUIRE_EQUAL(totals().total_ram_bytes, totals_were.total_ram_bytes - counted(limits.ram_bytes));
   BOOST_REQUIRE_EQUAL(totals().total_net_weight, totals_were.total_net_weight - counted(limits.net_weight));
   BOOST_REQUIRE_EQUAL(totals().total_cpu_weight, totals_were.total_cpu_weight - counted(limits.cpu_weight));
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(releases_after_limits_are_lowered_in_the_same_action, retire_account_tester) try {
   const auto alice = "alice"_n;
   create_account(alice);
   produce_block();

   // Zero RAM quota is below the account's usage, which the end of the transaction would refuse if it were checked.
   const auto trace = push_action(contract_account, limthenret_action, contract_account,
                                  mvo()("account", alice)("payer", pool));
   BOOST_REQUIRE_EQUAL(returned(trace), 0);
   BOOST_REQUIRE(!has_resources(alice));
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(released_account_cannot_be_billed, retire_account_tester) try {
   const auto alice = "alice"_n;
   const auto bob   = "bob"_n;
   create_accounts({alice, bob});
   produce_block();

   // Setting limits after the release in the same action fails, and rolls the retirement back.
   BOOST_REQUIRE_EXCEPTION(push_action(contract_account, retthenlim_action, contract_account,
                                       mvo()("account", alice)("payer", pool)),
                           account_query_exception, fc_exception_message_contains("has no resource limits"));
   BOOST_REQUIRE(!is_retired(alice));

   // A row billed to the account fails once it is released.
   BOOST_REQUIRE_EQUAL(retire_account(bob), 0);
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
   const auto privileged = "priv"_n;
   const auto system     = "sysio.other"_n;
   const auto coder      = "coder"_n;
   const auto leftover   = "leftover"_n;
   const auto linker     = "linker"_n;
   const auto extra      = "extra"_n;
   const auto extra_perm = "extraperm"_n;
   const auto alice      = "alice"_n;
   create_accounts({privileged, system, coder, leftover, linker, extra, alice});
   // Privilege lives on the code/ABI record, which setcode creates.
   set_code(privileged, test_contracts::retire_account_test_wasm());
   set_privileged(privileged);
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
   require_refused(privileged, "Cannot retire privileged account");
   require_refused(system, "Cannot retire system account");
   require_refused(pool, "Cannot retire system account", contract_account);
   require_refused(coder, "which has code");
   require_refused(leftover, "which has rows in its own tables");
   require_refused(linker, "which links");
   require_refused(extra, "which has permission");
   require_refused(alice, "cannot pay for its own retirement", alice);
   require_refused(alice, "does not exist", "nobody"_n);
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(refuses_accounts_the_running_action_uses, retire_account_tester) try {
   const auto pinger = "pinger"_n;
   const auto henry  = "henry"_n;
   create_accounts({pinger, henry});
   set_code(pinger, test_contracts::retire_account_test_wasm());
   set_abi(pinger, test_contracts::retire_account_test_abi());
   produce_block();

   // The receiver: the contract retiring its own account.
   BOOST_REQUIRE_EXCEPTION(push_action(contract_account, retireself_action, contract_account, mvo()("payer", pool)),
                           action_validate_exception,
                           fc_exception_message_contains("the account or receiver of the current action"));

   // The action's account: a notification handler retiring the contract that notified it.
   BOOST_REQUIRE_EXCEPTION(push_action(pinger, ping_action, pinger, mvo()("account", contract_account)),
                           action_validate_exception,
                           fc_exception_message_contains("the account or receiver of the current action"));
   BOOST_REQUIRE(!is_retired(pinger));

   // An account that authorizes an action in the same transaction.
   signed_transaction trx;
   trx.actions.emplace_back(get_action(contract_account, ping_action,
                                       std::vector<permission_level>{{henry, config::active_name}},
                                       mvo()("account", henry)));
   trx.actions.emplace_back(get_action(contract_account, retire_action,
                                       std::vector<permission_level>{{contract_account, config::active_name}},
                                       mvo()("account", henry)("payer", pool)));
   set_transaction_headers(trx);
   trx.sign(get_private_key(henry, "active"), control->get_chain_id());
   trx.sign(get_private_key(contract_account, "active"), control->get_chain_id());
   BOOST_REQUIRE_EXCEPTION(push_transaction(trx), action_validate_exception,
                           fc_exception_message_contains("which authorizes an action in this transaction"));
   BOOST_REQUIRE(!is_retired(henry));
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(only_privileged_contracts_may_retire, retire_account_tester) try {
   const auto unprivileged = "unpriv"_n;
   const auto alice        = "alice"_n;
   create_accounts({unprivileged, alice});
   set_code(unprivileged, test_contracts::retire_account_test_wasm());
   set_abi(unprivileged, test_contracts::retire_account_test_abi());
   produce_block();

   BOOST_REQUIRE_THROW(push_action(unprivileged, retire_action, unprivileged, mvo()("account", alice)("payer", pool)),
                       unaccessible_api);
   BOOST_REQUIRE(!is_retired(alice));

   // A read-only transaction cannot retire either.
   signed_transaction trx;
   trx.actions.emplace_back(get_action(contract_account, retire_action, std::vector<permission_level>{},
                                       mvo()("account", alice)("payer", pool)));
   set_transaction_headers(trx);
   BOOST_REQUIRE_EXCEPTION(push_transaction(trx, fc::time_point::maximum(), DEFAULT_BILLED_CPU_TIME_US, false,
                                            transaction_metadata::trx_type::read_only),
                           action_validate_exception,
                           fc_exception_message_contains("not allowed in a read-only transaction"));
   BOOST_REQUIRE(!is_retired(alice));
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

   BOOST_REQUIRE_EQUAL(retire_account(alice), 0);

   // Notifications still reach it.
   push_action(contract_account, ping_action, contract_account, mvo()("account", alice));

   // Its old keys sign for nothing.
   BOOST_REQUIRE_THROW(push_action(contract_account, ping_action, alice, mvo()("account", alice)), fc::exception);

   // An authority that lists it still works through its other keys.
   push_action(contract_account, ping_action, ivan, mvo()("account", ivan));
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE(retired_accounts_survive_a_snapshot, SNAPSHOT_SUITE, snapshot_suites) try {
   retire_account_tester chain;
   const auto released = "released"_n;
   const auto kept     = "kept"_n;
   chain.create_accounts({released, kept});
   chain.produce_block();
   chain.push_action(contract_account, store_action, contract_account, mvo()("id", row_id)("payer", kept));
   BOOST_REQUIRE_EQUAL(chain.retire_account(released), 0);
   BOOST_REQUIRE_GT(chain.retire_account(kept), 0);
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
   BOOST_REQUIRE_EQUAL(chain.retire_account(kept), 0);
   const auto block = chain.produce_block();
   chain.control->abort_block();
   restored.push_block(block);
   BOOST_REQUIRE_EQUAL(chain.control->calculate_integrity_hash().str(),
                       restored.control->calculate_integrity_hash().str());
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
