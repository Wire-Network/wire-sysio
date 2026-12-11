#include <boost/test/unit_test.hpp>
#include "contracts.hpp"
#include "contract_test_support.hpp"

#include <array>
#include <utility>

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::testing;
using mvo = fc::mutable_variant_object;
namespace support = sysio_system::test_support;

/// Exercise native updateauth/linkauth with distinct signer keys, rather than bypassing authorization.
class sysio_andon_tester : public tester {
public:
   static constexpr auto ANDON = "sysio.andon"_n;
   static constexpr auto PANIC = "panic"_n;
   static constexpr auto PULLER = "puller"_n;
   static constexpr auto ALICE = "alice"_n;
   /// A permission a delegate adds beneath an action's permission to keep its hold on the action.
   static constexpr auto KEPT_PERMISSION = "kept"_n;
   abi_serializer ser;

   sysio_andon_tester() {
      create_accounts({ANDON, PANIC, PULLER, ALICE});
      support::andon::deploy(*this, ser, contracts::andon_wasm(), contracts::andon_abi());
   }

   /// Replace one permission's delegates; updateauth is signed by the account owner.
   void grant(name permission, std::vector<name> delegates) {
      std::sort(delegates.begin(), delegates.end());
      authority auth{1, {}, {}};
      for (auto delegate : delegates) auth.accounts.push_back({{delegate, config::active_name}, 1});
      set_authority(ANDON, permission, auth, config::active_name);
      produce_block();
   }

   /// Each action and the permission bootstrap links it to: both cords' pulls share `pull`, and both clears `clear`.
   static constexpr std::array<std::pair<name, name>, 4> LINKS{{{"pull"_n, "pull"_n},
                                                                {"clear"_n, "clear"_n},
                                                                {"pullacct"_n, "pull"_n},
                                                                {"clearacct"_n, "clear"_n}}};

   /// Link each action independently using the account owner's native authority.
   void configure() {
      grant("pull"_n, {PANIC, PULLER, config::system_account_name});
      grant("clear"_n, {PANIC, config::system_account_name});
      signed_transaction trx;
      for (auto [action_name, permission] : LINKS)
         trx.actions.emplace_back(std::vector<permission_level>{{ANDON, config::owner_name}},
                                   linkauth{ANDON, ANDON, action_name, permission});
      set_transaction_headers(trx);
      trx.sign(get_private_key(ANDON, "owner"), control->get_chain_id());
      push_transaction(trx);
      produce_block();
   }

   /// Declare an Andon permission while signing with the delegated account's key.
   action_result call(name action_name, name signer, name permission, const std::string& text = "test") {
      return support::push_contract_action_and_produce_block(*this, ANDON, ser, signer, action_name,
         mvo()(action_name == "pull"_n || action_name == "pullacct"_n ? "reason" : "note", text), {{ANDON, permission}});
   }

   /// Push one native permission action declared by `sysio.andon@declared` and signed with `signer`'s
   /// key: what a delegate can do to the account through the permission it satisfies.
   template <typename NativeAction>
   action_result push_native_through(name signer, name declared, NativeAction&& native_action) {
      return support::push_native_action_and_produce_block(*this, ANDON, declared, signer,
                                                           std::forward<NativeAction>(native_action));
   }

   /// Raw singleton bytes make idempotence checks exact.
   std::vector<char> bytes() { return get_row_by_account(ANDON, ANDON, "cord"_n, "cord"_n); }
   /// Decode the public three-field emergency-stop state.
   fc::variant cord() {
      return ser.binary_to_variant("cord_state", bytes(), fixture_abi_yield_function());
   }

   /// Raw account-creation singleton bytes; empty until that cord is first pulled.
   std::vector<char> account_cord_bytes() { return get_row_by_account(ANDON, ANDON, "acctcord"_n, "acctcord"_n); }
   /// Decode the account-creation cord, which has the custody cord's three fields.
   fc::variant account_cord() {
      return ser.binary_to_variant("account_cord_state", account_cord_bytes(), fixture_abi_yield_function());
   }
};

BOOST_AUTO_TEST_SUITE(sysio_andon_tests)

/// Before custom links exist, only the account's governance delegate can call the actions.
BOOST_FIXTURE_TEST_CASE(default_authority_is_governance_only, sysio_andon_tester) {
   BOOST_REQUIRE_NE(success(), call("pull"_n, PANIC, config::active_name));
   BOOST_REQUIRE_NE(success(), call("pull"_n, ALICE, config::active_name));
   BOOST_REQUIRE(bytes().empty());
   BOOST_REQUIRE_EQUAL(success(), call("pull"_n, config::system_account_name, config::active_name));
   BOOST_REQUIRE(cord()["pulled"].as_bool());
   BOOST_REQUIRE_NE(success(), call("clear"_n, PANIC, config::active_name));
   BOOST_REQUIRE_EQUAL(success(), call("clear"_n, config::system_account_name, config::active_name));
   BOOST_REQUIRE(!cord()["pulled"].as_bool());
}

/// Native authority enforces separate pull/clear delegates and rejects actor-only declarations.
BOOST_FIXTURE_TEST_CASE(linked_permissions_separate_pull_from_clear, sysio_andon_tester) {
   configure();
   BOOST_REQUIRE_NE(success(), call("pull"_n, ALICE, "pull"_n));
   BOOST_REQUIRE_EQUAL(success(), call("pull"_n, PULLER, "pull"_n));
   BOOST_REQUIRE_NE(success(), call("clear"_n, PULLER, "clear"_n));
   BOOST_REQUIRE_NE(success(), call("clear"_n, PULLER, "pull"_n));
   BOOST_REQUIRE_EQUAL(success(), call("clear"_n, PANIC, "clear"_n));
   BOOST_REQUIRE_EQUAL(success(), call("pull"_n, PANIC, "pull"_n));
   BOOST_REQUIRE_EQUAL(success(), call("clear"_n, config::system_account_name, "clear"_n));
   BOOST_REQUIRE_NE(success(), support::push_contract_action_and_produce_block(*this, ANDON, ser,
      PANIC, "pull"_n, mvo()("reason", "wrong declared account")));
}

/// Updating native authorities rotates panic keys/accounts and revokes pullers without a contract list.
BOOST_FIXTURE_TEST_CASE(updateauth_rotates_and_revokes_delegates, sysio_andon_tester) {
   configure();
   grant("pull"_n, {ALICE, config::system_account_name});
   grant("clear"_n, {ALICE, config::system_account_name});
   BOOST_REQUIRE_NE(success(), call("pull"_n, PANIC, "pull"_n));
   BOOST_REQUIRE_NE(success(), call("pull"_n, PULLER, "pull"_n));
   BOOST_REQUIRE_EQUAL(success(), call("pull"_n, ALICE, "pull"_n));
   BOOST_REQUIRE_NE(success(), call("clear"_n, PANIC, "clear"_n));
   BOOST_REQUIRE_EQUAL(success(), call("clear"_n, ALICE, "clear"_n));
}

/// A panic account can add a permission beneath the one it satisfies and link its action there.
/// Replacing it on the action's permission leaves that permission and the link in place, so it still
/// pulls until `sysio.andon`'s own authority puts the action back on the permission of its own name.
/// What is left then authorizes nothing and is deleted.
BOOST_FIXTURE_TEST_CASE(replacing_a_delegate_requires_restoring_the_action_link, sysio_andon_tester) {
   configure();

   // The panic account keeps a permission of its own under pull and moves pull onto it. A stranger
   // cannot, and pull's permission does not reach clear's link.
   support::require_refusal(push_native_through(ALICE, "pull"_n,
                               updateauth{ANDON, KEPT_PERMISSION, "pull"_n, support::delegated_authority({ALICE})}),
                            support::unsatisfied_authority_msg);
   BOOST_REQUIRE_EQUAL(success(), push_native_through(PANIC, "pull"_n,
                          updateauth{ANDON, KEPT_PERMISSION, "pull"_n, support::delegated_authority({PANIC})}));
   support::require_refusal(push_native_through(PANIC, "pull"_n, linkauth{ANDON, ANDON, "clear"_n, KEPT_PERMISSION}),
                            support::irrelevant_authority_msg);
   BOOST_REQUIRE_EQUAL(success(),
                       push_native_through(PANIC, "pull"_n, linkauth{ANDON, ANDON, "pull"_n, KEPT_PERMISSION}));

   // Governance replaces the panic account on both permissions and does nothing else.
   grant("pull"_n, {ALICE, config::system_account_name});
   grant("clear"_n, {ALICE, config::system_account_name});
   support::require_refusal(call("pull"_n, PANIC, "pull"_n), support::unsatisfied_authority_msg);
   // The former panic account still pulls through the permission it kept.
   BOOST_REQUIRE_EQUAL(success(), call("pull"_n, PANIC, KEPT_PERMISSION));
   BOOST_REQUIRE(cord()["pulled"].as_bool());
   BOOST_REQUIRE_EQUAL(success(), call("clear"_n, ALICE, "clear"_n));
   BOOST_REQUIRE(!cord()["pulled"].as_bool());

   // Governance restoring the link through `sysio.andon@active` is what revokes it: the kept
   // permission no longer meets pull's requirement, and cannot move the link back.
   BOOST_REQUIRE_EQUAL(success(), push_native_through(config::system_account_name, config::active_name,
                                                      linkauth{ANDON, ANDON, "pull"_n, "pull"_n}));
   support::require_refusal(call("pull"_n, PANIC, KEPT_PERMISSION), support::irrelevant_authority_msg);
   support::require_refusal(push_native_through(PANIC, KEPT_PERMISSION,
                               linkauth{ANDON, ANDON, "pull"_n, KEPT_PERMISSION}),
                            support::irrelevant_authority_msg);
   BOOST_REQUIRE(!cord()["pulled"].as_bool());
   BOOST_REQUIRE_EQUAL(success(), call("pull"_n, ALICE, "pull"_n));
   BOOST_REQUIRE(cord()["pulled"].as_bool());

   // Governance removes what the former panic account left behind.
   BOOST_REQUIRE_EQUAL(success(), push_native_through(config::system_account_name, config::active_name,
                                                      deleteauth{ANDON, KEPT_PERMISSION}));
   support::require_refusal(call("clear"_n, PANIC, KEPT_PERMISSION), support::missing_permission_msg);
   BOOST_REQUIRE(cord()["pulled"].as_bool());
}

/// The playbook's rotation runs as one transaction, as a multisig proposal executes it, from wherever the
/// panic account left the pull link. Only an absent link refuses it, and then pull is already out of the
/// panic account's reach; the rotation without that unlink completes.
BOOST_AUTO_TEST_CASE(panic_rotation_is_one_transaction_from_any_link_state) {
   using support::delegated_link;
   using T = sysio_andon_tester;
   const auto actions = std::vector<name>{"pull"_n, "clear"_n};
   for (auto state : magic_enum::enum_values<delegated_link>()) {
      BOOST_TEST_CONTEXT("pull link " << magic_enum::enum_name(state)) {
         T t;
         t.configure();
         // The cord row exists only once the cord has been pulled.
         const auto pulled = [&t] { return !t.bytes().empty() && t.cord()["pulled"].as_bool(); };
         switch (state) {
            case delegated_link::in_place: break;
            case delegated_link::moved_beneath:
               BOOST_REQUIRE_EQUAL(t.success(), t.push_native_through(T::PANIC, "pull"_n,
                  updateauth{T::ANDON, T::KEPT_PERMISSION, "pull"_n, support::delegated_authority({T::PANIC})}));
               BOOST_REQUIRE_EQUAL(t.success(), t.push_native_through(T::PANIC, "pull"_n,
                  linkauth{T::ANDON, T::ANDON, "pull"_n, T::KEPT_PERMISSION}));
               break;
            case delegated_link::any:
               BOOST_REQUIRE_EQUAL(t.success(), t.push_native_through(T::PANIC, "pull"_n,
                  linkauth{T::ANDON, T::ANDON, "pull"_n, config::sysio_any_name}));
               break;
            case delegated_link::owner:
               BOOST_REQUIRE_EQUAL(t.success(), t.push_native_through(T::PANIC, "pull"_n,
                  linkauth{T::ANDON, T::ANDON, "pull"_n, config::owner_name}));
               break;
            case delegated_link::absent:
               BOOST_REQUIRE_EQUAL(t.success(), t.push_native_through(T::PANIC, "pull"_n,
                  unlinkauth{T::ANDON, T::ANDON, "pull"_n}));
               break;
         }

         const auto auth = support::delegated_authority({T::ALICE, config::system_account_name});
         if (state == delegated_link::absent) {
            // Refused whole: the panic account still holds clear.
            support::require_refusal(support::rotate_delegate(t, T::ANDON, actions, auth), support::no_link_msg);
            BOOST_REQUIRE_EQUAL(t.success(), t.call("pull"_n, config::system_account_name, config::active_name));
            BOOST_REQUIRE_EQUAL(t.success(), t.call("clear"_n, T::PANIC, "clear"_n));
            BOOST_REQUIRE_EQUAL(t.success(), support::rotate_delegate(t, T::ANDON, actions, auth, {"pull"_n}));
         } else {
            BOOST_REQUIRE_EQUAL(t.success(), support::rotate_delegate(t, T::ANDON, actions, auth));
         }

         // The former panic account and puller reach neither action; the new panic account reaches both.
         support::require_refusal(t.call("pull"_n, T::PANIC, "pull"_n), support::unsatisfied_authority_msg);
         support::require_refusal(t.call("pull"_n, T::PULLER, "pull"_n), support::unsatisfied_authority_msg);
         if (state == delegated_link::moved_beneath)
            support::require_refusal(t.call("pull"_n, T::PANIC, T::KEPT_PERMISSION), support::irrelevant_authority_msg);
         BOOST_REQUIRE(!pulled());
         BOOST_REQUIRE_EQUAL(t.success(), t.call("pull"_n, T::ALICE, "pull"_n));
         BOOST_REQUIRE(pulled());
         support::require_refusal(t.call("clear"_n, T::PANIC, "clear"_n), support::unsatisfied_authority_msg);
         BOOST_REQUIRE_EQUAL(t.success(), t.call("clear"_n, T::ALICE, "clear"_n));
         BOOST_REQUIRE(!pulled());
      }
   }
}

/// Repeated requests do not change timestamps or notes, and recorded text is bounded.
BOOST_FIXTURE_TEST_CASE(transitions_are_idempotent_and_text_is_bounded, sysio_andon_tester) {
   configure();
   BOOST_REQUIRE_EQUAL(success(), call("clear"_n, PANIC, "clear"_n));
   BOOST_REQUIRE(bytes().empty());
   BOOST_REQUIRE_EQUAL(success(), call("pull"_n, PANIC, "pull"_n, std::string(300, 'p')));
   BOOST_REQUIRE_EQUAL(std::string(256, 'p'), cord()["reason"].as_string());
   BOOST_REQUIRE_EQUAL(3u, cord().get_object().size());
   const auto pulled = bytes();
   BOOST_REQUIRE_EQUAL(success(), call("pull"_n, PULLER, "pull"_n, "ignored"));
   BOOST_REQUIRE(pulled == bytes());
   BOOST_REQUIRE_EQUAL(success(), call("clear"_n, PANIC, "clear"_n, std::string(300, 'c')));
   BOOST_REQUIRE(!cord()["pulled"].as_bool());
   BOOST_REQUIRE_EQUAL(std::string(256, 'c'), cord()["reason"].as_string());
   const auto cleared = bytes();
   BOOST_REQUIRE_EQUAL(success(), call("clear"_n, PANIC, "clear"_n, "ignored"));
   BOOST_REQUIRE(cleared == bytes());
}

/// Before custom links exist, only governance pulls and clears the account-creation cord.
BOOST_FIXTURE_TEST_CASE(account_cord_default_authority_is_governance_only, sysio_andon_tester) {
   support::require_refusal(call("pullacct"_n, PANIC, config::active_name), support::unsatisfied_authority_msg);
   BOOST_REQUIRE(account_cord_bytes().empty());
   BOOST_REQUIRE_EQUAL(success(), call("pullacct"_n, config::system_account_name, config::active_name));
   BOOST_REQUIRE(account_cord()["pulled"].as_bool());
   support::require_refusal(call("clearacct"_n, PANIC, config::active_name), support::unsatisfied_authority_msg);
   BOOST_REQUIRE_EQUAL(success(), call("clearacct"_n, config::system_account_name, config::active_name));
   BOOST_REQUIRE(!account_cord()["pulled"].as_bool());
}

/// The account-creation cord follows the custody cord's permission model: whoever satisfies `sysio.andon@pull`
/// pulls it and whoever satisfies `sysio.andon@clear` clears it, and nobody else does either.
BOOST_FIXTURE_TEST_CASE(account_cord_uses_the_pull_and_clear_permissions, sysio_andon_tester) {
   configure();
   support::require_refusal(call("pullacct"_n, ALICE, "pull"_n), support::unsatisfied_authority_msg);
   BOOST_REQUIRE_EQUAL(success(), call("pullacct"_n, PULLER, "pull"_n));
   BOOST_REQUIRE(account_cord()["pulled"].as_bool());
   support::require_refusal(call("clearacct"_n, PULLER, "clear"_n), support::unsatisfied_authority_msg);
   support::require_refusal(call("clearacct"_n, PULLER, "pull"_n), support::irrelevant_authority_msg);
   BOOST_REQUIRE_EQUAL(success(), call("clearacct"_n, PANIC, "clear"_n));
   BOOST_REQUIRE(!account_cord()["pulled"].as_bool());
   BOOST_REQUIRE_EQUAL(success(), call("pullacct"_n, PANIC, "pull"_n));
   BOOST_REQUIRE_EQUAL(success(), call("clearacct"_n, config::system_account_name, "clear"_n));
   BOOST_REQUIRE(!account_cord()["pulled"].as_bool());

   // Rotating the delegates on the shared permissions rotates them for both cords.
   grant("pull"_n, {ALICE, config::system_account_name});
   grant("clear"_n, {ALICE, config::system_account_name});
   support::require_refusal(call("pullacct"_n, PANIC, "pull"_n), support::unsatisfied_authority_msg);
   BOOST_REQUIRE_EQUAL(success(), call("pullacct"_n, ALICE, "pull"_n));
   support::require_refusal(call("clearacct"_n, PANIC, "clear"_n), support::unsatisfied_authority_msg);
   BOOST_REQUIRE_EQUAL(success(), call("clearacct"_n, ALICE, "clear"_n));
}

/// Pulling or clearing one cord leaves the other exactly as it was.
BOOST_FIXTURE_TEST_CASE(cords_are_independent, sysio_andon_tester) {
   configure();
   BOOST_REQUIRE_EQUAL(success(), call("pull"_n, PANIC, "pull"_n));
   BOOST_REQUIRE(account_cord_bytes().empty());
   BOOST_REQUIRE_EQUAL(success(), call("pullacct"_n, PANIC, "pull"_n, "accounts"));
   BOOST_REQUIRE_EQUAL(success(), call("clear"_n, PANIC, "clear"_n));
   BOOST_REQUIRE(!cord()["pulled"].as_bool());
   BOOST_REQUIRE(account_cord()["pulled"].as_bool());
   BOOST_REQUIRE_EQUAL("accounts", account_cord()["reason"].as_string());
   const auto custody = bytes();
   BOOST_REQUIRE_EQUAL(success(), call("clearacct"_n, PANIC, "clear"_n));
   BOOST_REQUIRE(!account_cord()["pulled"].as_bool());
   BOOST_REQUIRE(custody == bytes());
}

/// Repeated account-creation pulls and clears keep the first transition, and recorded text is bounded.
BOOST_FIXTURE_TEST_CASE(account_cord_transitions_are_idempotent_and_text_is_bounded, sysio_andon_tester) {
   configure();
   BOOST_REQUIRE_EQUAL(success(), call("clearacct"_n, PANIC, "clear"_n));
   BOOST_REQUIRE(account_cord_bytes().empty());
   BOOST_REQUIRE_EQUAL(success(), call("pullacct"_n, PANIC, "pull"_n, std::string(300, 'p')));
   BOOST_REQUIRE_EQUAL(std::string(256, 'p'), account_cord()["reason"].as_string());
   BOOST_REQUIRE_EQUAL(4u, account_cord().get_object().size());
   BOOST_REQUIRE_EQUAL(0u, account_cord()["clears"].as_uint64());
   const auto pulled = account_cord_bytes();
   BOOST_REQUIRE_EQUAL(success(), call("pullacct"_n, PULLER, "pull"_n, "ignored"));
   BOOST_REQUIRE(pulled == account_cord_bytes());
   BOOST_REQUIRE_EQUAL(success(), call("clearacct"_n, PANIC, "clear"_n, std::string(300, 'c')));
   BOOST_REQUIRE(!account_cord()["pulled"].as_bool());
   BOOST_REQUIRE_EQUAL(std::string(256, 'c'), account_cord()["reason"].as_string());
   BOOST_REQUIRE_EQUAL(1u, account_cord()["clears"].as_uint64());
   const auto cleared = account_cord_bytes();
   BOOST_REQUIRE_EQUAL(success(), call("clearacct"_n, PANIC, "clear"_n, "ignored"));
   BOOST_REQUIRE(cleared == account_cord_bytes());
   // Each clear counts once: a pull adds nothing, the next clear adds one.
   BOOST_REQUIRE_EQUAL(success(), call("pullacct"_n, PANIC, "pull"_n));
   BOOST_REQUIRE_EQUAL(1u, account_cord()["clears"].as_uint64());
   BOOST_REQUIRE_EQUAL(success(), call("clearacct"_n, PANIC, "clear"_n));
   BOOST_REQUIRE_EQUAL(2u, account_cord()["clears"].as_uint64());
}
BOOST_AUTO_TEST_SUITE_END()
