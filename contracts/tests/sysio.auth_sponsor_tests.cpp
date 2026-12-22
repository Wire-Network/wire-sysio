#include <boost/test/unit_test.hpp>

#include <sysio/chain/authority.hpp>
#include <sysio/chain/config.hpp>
#include <sysio/chain/permission_link_object.hpp>
#include <sysio/chain/permission_object.hpp>
#include <sysio/chain/resource_limits.hpp>

#include <sysio.system/auth_sponsor_constants.hpp>

#include "sysio.system_tester.hpp"

#include <string>

using namespace sysio_system;

namespace sponsor = sysiosystem::auth_sponsor;

// The contract's copy of the chain's billing must match the chain, or a gift could exceed what is billed.
static_assert(sponsor::permission_base_ram == config::billable_size_v<permission_object>);
static_assert(sponsor::key_entry_ram == config::billable_size_v<key_weight>);
static_assert(sponsor::account_entry_ram == config::billable_size_v<permission_level_weight>);
static_assert(sponsor::shared_string_header_ram == shared_string_header_billable_size);
static_assert(sponsor::link_ram == config::billable_size_v<permission_link_object>);
static_assert(sponsor::kv_row_overhead_ram == config::kv_row_overhead_ram_bytes);
static_assert(sponsor::creation_baseline_ram == sponsor::permission_ram(1, 0, 0));
static_assert(sponsor::permission_ram(2, 0, 1) ==
              config::billable_size_v<permission_object> + 2 * config::billable_size_v<key_weight> +
                 config::billable_size_v<permission_level_weight>);

namespace {

constexpr name alice     = "alice1111111"_n;
constexpr name bob       = "bob111111111"_n;
constexpr name owner     = "owner"_n;
constexpr name active    = "active"_n;
constexpr name game1     = "game1"_n;
constexpr name game2     = "game2"_n;
constexpr name link_code = "sysio.token"_n;
constexpr name sysio_acc = config::system_account_name;

constexpr int64_t one_key_ram = sponsor::creation_baseline_ram;
constexpr int64_t link_gift   = sponsor::link_ram;

struct auth_sponsor_tester : sysio_system_tester {
   int64_t ram_limit(name account) const {
      int64_t ram = 0, net = 0, cpu = 0;
      control->get_resource_limits_manager().get_account_limits(account, ram, net, cpu);
      return ram;
   }

   int64_t ram_usage(name account) const {
      return control->get_resource_limits_manager().get_account_ram_usage(account);
   }

   int64_t free_ram(name account) const { return ram_limit(account) - ram_usage(account); }

   /// Sets `account`'s RAM quota to `ram_bytes`; CPU and NET become unlimited.
   void set_ram_limit(name account, int64_t ram_bytes) {
      base_tester::push_action(sysio_acc, "setalimits"_n, sysio_acc,
                               mvo()("account", account)("ram_bytes", ram_bytes)("net_weight", -1)("cpu_weight", -1));
      produce_block();
   }

   void set_ram_headroom(name account, int64_t headroom) { set_ram_limit(account, ram_usage(account) + headroom); }

   /// Sets sysio's free RAM to exactly `headroom`, with no block in between that could move its usage.
   void set_sysio_headroom_now(int64_t headroom) {
      base_tester::push_action(sysio_acc, "setalimits"_n, sysio_acc,
                               mvo()("account", sysio_acc)("ram_bytes", ram_usage(sysio_acc) + headroom)(
                                  "net_weight", -1)("cpu_weight", -1));
   }

   /// `data` packed back to back, as an action's arguments.
   template <typename... Ts>
   static bytes pack_all(const Ts&... data) {
      fc::datastream<size_t> size;
      (fc::raw::pack(size, data), ...);
      bytes packed(size.tellp());
      fc::datastream<char*> ds(packed.data(), packed.size());
      (fc::raw::pack(ds, data), ...);
      return packed;
   }

   /// Pushes `act` on sysio, packed from `data`, signed with `pl`'s key.
   template <typename... Ts>
   action_result push_raw(name act, permission_level pl, const Ts&... data) {
      try {
         signed_transaction trx;
         trx.actions.push_back(action{{pl}, sysio_acc, act, pack_all(data...)});
         set_transaction_headers(trx, DEFAULT_EXPIRATION_DELTA);
         trx.sign(get_private_key(pl.actor, pl.permission.to_string()), control->get_chain_id());
         push_transaction(trx);
         produce_block();
         return success();
      } catch (const fc::exception& ex) {
         return ex.top_message();
      }
   }

   action_result updateauth(name account, name permission, name parent, const authority& auth,
                            permission_level pl = {}) {
      if (pl.actor.empty())
         pl = {account, active};
      return push_raw("updateauth"_n, pl, account, permission, parent, auth);
   }

   action_result deleteauth(name account, name permission) {
      return push_raw("deleteauth"_n, {account, active}, account, permission);
   }

   action_result linkauth(name account, name code, name type, name requirement) {
      return push_raw("linkauth"_n, {account, active}, account, code, type, requirement);
   }

   action_result unlinkauth(name account, name code, name type) {
      return push_raw("unlinkauth"_n, {account, active}, account, code, type);
   }

   action_result setauthspon(name signer, uint32_t max_account_bytes) {
      return push_action(signer, name{sponsor::action_setauthspon}, mvo()("max_account_bytes", max_account_bytes));
   }

   static authority one_key(name account, const std::string& role) { return authority(get_public_key(account, role)); }

   static authority keys(name account, size_t count) {
      authority auth;
      auth.threshold = 1;
      for (size_t i = 0; i < count; ++i)
         auth.keys.push_back(key_weight{get_public_key(account, "key" + std::to_string(i)), 1});
      auth.sort_fields();
      return auth;
   }

   static authority account_only(name account) {
      authority auth;
      auth.threshold = 1;
      auth.accounts.push_back(permission_level_weight{{account, active}, 1});
      return auth;
   }

   /// `account`'s `role` key plus `extra` more, so the `role` key alone still signs for it.
   static authority with_extra_keys(name account, const std::string& role, size_t extra) {
      authority auth = keys(account, extra);
      auth.keys.push_back(key_weight{get_public_key(account, role), 1});
      auth.sort_fields();
      return auth;
   }

   fc::variant sponsorship(name account) {
      const vector<char> data = get_row_by_account(sysio_acc, sysio_acc, name{sponsor::table_accounts}, account);
      return data.empty() ? fc::variant()
                          : abi_ser.binary_to_variant("auth_sponsorship", data, fixture_abi_yield_function());
   }

   uint64_t total_sponsored() {
      const name table{sponsor::table_state};
      const vector<char> data = get_row_by_account(sysio_acc, sysio_acc, table, table);
      if (data.empty())
         return 0;
      return abi_ser.binary_to_variant("auth_sponsor_state", data, fixture_abi_yield_function())["total_bytes"]
         .as_uint64();
   }

   /// Bytes recorded for `account`'s sponsored `permission`, or 0 when it is not sponsored.
   uint32_t sponsored_bytes(name account, name permission) {
      const fc::variant row = sponsorship(account);
      if (row.is_null())
         return 0;
      for (const fc::variant& p : row["permissions"].get_array())
         if (p["permission"].as<name>() == permission)
            return p["bytes"].as<uint32_t>();
      return 0;
   }

   size_t sponsored_links(name account) {
      const fc::variant row = sponsorship(account);
      return row.is_null() ? 0 : row["links"].get_array().size();
   }

   static bool insufficient_ram(const action_result& result) {
      return result.find("insufficient ram") != std::string::npos;
   }
};

} // namespace

BOOST_AUTO_TEST_SUITE(sysio_auth_sponsor_tests)

// The contract's rule for a key's bytes outside its element matches the chain's heap_size for every key type,
// including BLS, which no authority can hold today.
BOOST_AUTO_TEST_CASE(heap_key_ram_matches_the_chain) try {
   using kt = private_key_type::key_type;
   auto heap_of = [](const public_key_type& pk) { return heap_size(shared_key_weight(key_weight{pk, 1}).key); };

   for (kt type : {kt::k1, kt::r1, kt::em, kt::ed})
      BOOST_TEST(heap_of(private_key_type::generate(type).get_public_key()) == 0u);

   const public_key_type bls = private_key_type::generate(kt::bls).get_public_key();
   BOOST_TEST(heap_of(bls) == sponsor::heap_key_ram(bls.get<fc::crypto::bls::public_key_shim>().serialize().size()));

   const public_key_type webauthn = base_tester::get_public_key<mock::webauthn_private_key>(alice, "webauthn");
   BOOST_TEST(heap_of(webauthn) ==
              sponsor::heap_key_ram(fc::raw::pack_size(webauthn.get<fc::crypto::webauthn::public_key>())));
} FC_LOG_AND_RETHROW()

// A fresh account adds a permission and a link to it without any RAM of its own; sysio's pool pays.
BOOST_FIXTURE_TEST_CASE(permission_and_link_cost_the_account_nothing, auth_sponsor_tester) try {
   const int64_t free_before = free_ram(alice);
   const int64_t pool_before = ram_limit(sysio_acc);
   BOOST_REQUIRE_LT(free_before, one_key_ram); // the account could not pay for the permission itself

   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1")));
   BOOST_REQUIRE_EQUAL(success(), linkauth(alice, link_code, ""_n, game1));

   BOOST_TEST(free_ram(alice) == free_before);
   BOOST_TEST(pool_before - ram_limit(sysio_acc) == one_key_ram + link_gift);
   BOOST_TEST(total_sponsored() == static_cast<uint64_t>(one_key_ram + link_gift));
   BOOST_TEST(sponsored_bytes(alice, game1) == one_key_ram);
   const fc::variant row = sponsorship(alice);
   BOOST_REQUIRE_EQUAL(row["links"].get_array().size(), 1u);
   BOOST_TEST(row["links"][size_t(0)]["code"].as<name>() == link_code);
   BOOST_TEST(row["links"][size_t(0)]["type"].as<name>() == name());
} FC_LOG_AND_RETHROW()

// Every key type an authority can hold costs nothing, WebAuthn's bytes outside its element included: the gift is
// what the chain bills.
BOOST_FIXTURE_TEST_CASE(key_types, auth_sponsor_tester) try {
   using kt = private_key_type::key_type;
   int idx = 0;
   for (kt type : {kt::k1, kt::r1, kt::em, kt::ed}) {
      const name perm{"fixed" + std::to_string(++idx)};
      const int64_t free_before = free_ram(alice);
      const authority auth(private_key_type::generate(type).get_public_key());
      BOOST_REQUIRE_EQUAL(success(), updateauth(alice, perm, active, auth));
      BOOST_TEST(free_ram(alice) == free_before);
      BOOST_TEST(sponsored_bytes(alice, perm) == one_key_ram);
   }

   const int64_t free_before  = free_ram(alice);
   const int64_t usage_before = ram_usage(alice);
   const authority webauthn_auth(get_public_key<mock::webauthn_private_key>(alice, "webauthn"));
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, "webauthn"_n, active, webauthn_auth));
   const int64_t billed = ram_usage(alice) - usage_before;
   BOOST_TEST(billed > one_key_ram);
   BOOST_TEST(sponsored_bytes(alice, "webauthn"_n) == billed);
   BOOST_TEST(free_ram(alice) == free_before);
} FC_LOG_AND_RETHROW()

// An authority of several key types and accounts is sponsored with exactly what the chain bills for it.
BOOST_FIXTURE_TEST_CASE(mixed_authority_sponsored_as_billed, auth_sponsor_tester) try {
   using kt = private_key_type::key_type;
   authority auth = keys(alice, 2);
   auth.keys.push_back(key_weight{private_key_type::generate(kt::r1).get_public_key(), 1});
   auth.keys.push_back(key_weight{get_public_key<mock::webauthn_private_key>(alice, "webauthn"), 1});
   auth.accounts.push_back(permission_level_weight{{bob, active}, 1});
   auth.accounts.push_back(permission_level_weight{{alice, owner}, 1});
   auth.sort_fields();

   const int64_t free_before  = free_ram(alice);
   const int64_t usage_before = ram_usage(alice);
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, auth));
   const int64_t billed = ram_usage(alice) - usage_before;
   BOOST_TEST(sponsored_bytes(alice, game1) == billed);
   BOOST_TEST(total_sponsored() == static_cast<uint64_t>(billed));
   BOOST_TEST(free_ram(alice) == free_before);
} FC_LOG_AND_RETHROW()

// Each account gets the configured bytes sponsored; past them it pays, as without sponsorship.
BOOST_FIXTURE_TEST_CASE(allowance_then_the_account_pays, auth_sponsor_tester) try {
   // The default allowance is ten one-key permissions and ten links.
   const int64_t free_before = free_ram(alice);
   for (uint32_t i = 0; i < 10; ++i)
      BOOST_REQUIRE_EQUAL(success(), updateauth(alice, name{"perm" + std::string(1, char('a' + i))}, active,
                                                one_key(alice, "perm" + std::to_string(i))));
   for (uint32_t i = 0; i < 10; ++i)
      BOOST_REQUIRE_EQUAL(success(), linkauth(alice, link_code, name{"act" + std::string(1, char('a' + i))}, active));
   BOOST_TEST(free_ram(alice) == free_before);
   BOOST_TEST(total_sponsored() == sponsor::default_max_account_bytes);

   // An eleventh permission does not fit the account's own RAM, so it fails as it would without sponsorship.
   BOOST_TEST(insufficient_ram(updateauth(alice, "extra"_n, active, one_key(alice, "extra"))));

   // With room of its own, the account pays for the eleventh permission and link.
   set_ram_headroom(alice, one_key_ram + link_gift);
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, "extra"_n, active, one_key(alice, "extra")));
   BOOST_REQUIRE_EQUAL(success(), linkauth(alice, link_code, "extra"_n, active));
   BOOST_TEST(free_ram(alice) == 0);
   BOOST_TEST(sponsored_bytes(alice, "extra"_n) == 0u);
   BOOST_TEST(sponsored_links(alice) == 10u);

   // Deleting a sponsored permission frees its bytes of the allowance; the next change to the unsponsored one takes
   // them.
   BOOST_REQUIRE_EQUAL(success(), deleteauth(alice, "perma"_n));
   BOOST_TEST(free_ram(alice) == 0);
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, "extra"_n, active, one_key(alice, "rotated")));
   BOOST_TEST(free_ram(alice) == one_key_ram);
   BOOST_TEST(sponsored_bytes(alice, "extra"_n) == one_key_ram);
} FC_LOG_AND_RETHROW()

// A permission that would cross the allowance is sponsored up to what remains and the account pays the rest; a link
// is sponsored only whole. What remains grows again when sponsored bytes are returned.
BOOST_FIXTURE_TEST_CASE(crossing_the_allowance_gifts_what_remains, auth_sponsor_tester) try {
   constexpr uint32_t allowance = one_key_ram + 100;
   BOOST_REQUIRE_EQUAL(success(), setauthspon(sysio_acc, allowance));
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1")));
   BOOST_REQUIRE_EQUAL(sponsored_bytes(alice, game1), one_key_ram);

   set_ram_headroom(alice, one_key_ram - 100 + link_gift);
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game2, active, one_key(alice, "game2")));
   BOOST_TEST(sponsored_bytes(alice, game2) == 100u);
   BOOST_TEST(free_ram(alice) == link_gift);
   BOOST_REQUIRE_EQUAL(success(), linkauth(alice, link_code, ""_n, game2));
   BOOST_TEST(sponsored_links(alice) == 0u);
   BOOST_TEST(free_ram(alice) == 0);
   BOOST_TEST(total_sponsored() == allowance);

   // Removing game1 returns its bytes, and game2 grows into them on its next change.
   BOOST_REQUIRE_EQUAL(success(), deleteauth(alice, game1));
   BOOST_TEST(free_ram(alice) == 0);
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game2, active, keys(alice, 2)));
   const uint32_t two_keys = one_key_ram + sponsor::key_entry_ram;
   BOOST_TEST(sponsored_bytes(alice, game2) == two_keys);
   BOOST_TEST(free_ram(alice) == one_key_ram - 100);
   BOOST_TEST(total_sponsored() == two_keys);
} FC_LOG_AND_RETHROW()

// A sponsored permission's gift follows its authority: a larger one is topped up and a smaller one returns the
// difference, so the account pays nothing either way.
BOOST_FIXTURE_TEST_CASE(authority_changes_settle_the_gift, auth_sponsor_tester) try {
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1")));
   const int64_t free_before = free_ram(alice);
   const int64_t pool_before = ram_limit(sysio_acc);

   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, account_only(bob)));
   const int64_t account_gift = sponsor::permission_base_ram + sponsor::account_entry_ram;
   BOOST_TEST(sponsored_bytes(alice, game1) == account_gift);
   BOOST_TEST(free_ram(alice) == free_before);
   BOOST_TEST(ram_limit(sysio_acc) - pool_before == one_key_ram - account_gift);

   constexpr size_t many = 20;
   const int64_t many_keys_ram = sponsor::permission_ram(many, 0, 0);
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, keys(alice, many)));
   BOOST_TEST(sponsored_bytes(alice, game1) == many_keys_ram);
   BOOST_TEST(free_ram(alice) == free_before);
   BOOST_TEST(pool_before - ram_limit(sysio_acc) == many_keys_ram - one_key_ram);

   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1b")));
   BOOST_TEST(sponsored_bytes(alice, game1) == one_key_ram);
   BOOST_TEST(free_ram(alice) == free_before);
   BOOST_TEST(ram_limit(sysio_acc) == pool_before);
} FC_LOG_AND_RETHROW()

// With no free RAM at all an account can still add, rotate and remove sponsored permissions and links.
BOOST_FIXTURE_TEST_CASE(no_free_ram_needed, auth_sponsor_tester) try {
   set_ram_headroom(alice, 0);
   const int64_t pool_before = ram_limit(sysio_acc);

   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1")));
   BOOST_REQUIRE_EQUAL(success(), linkauth(alice, link_code, ""_n, game1));
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1-rotated")));
   BOOST_TEST(free_ram(alice) == 0);

   BOOST_REQUIRE_EQUAL(success(), unlinkauth(alice, link_code, ""_n));
   BOOST_REQUIRE_EQUAL(success(), deleteauth(alice, game1));
   BOOST_TEST(free_ram(alice) == 0);
   BOOST_TEST(ram_limit(sysio_acc) == pool_before);
   BOOST_TEST(sponsorship(alice).is_null());
   BOOST_TEST(total_sponsored() == 0u);
} FC_LOG_AND_RETHROW()

// Removal returns exactly what was recorded, even while an earlier action in the transaction has the account over
// its quota: the bytes returned never depend on usage.
BOOST_FIXTURE_TEST_CASE(reclaim_is_exact_while_over_quota, auth_sponsor_tester) try {
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1")));
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game2, active, one_key(alice, "game2")));
   // The allowance holds no more than these two, so game1's growth below is the account's.
   BOOST_REQUIRE_EQUAL(success(), setauthspon(sysio_acc, 2 * one_key_ram));
   set_ram_headroom(alice, 0);
   const int64_t pool_before = ram_limit(sysio_acc);

   // Growing game1 puts the account over its quota until the last action shrinks it back.
   signed_transaction trx;
   trx.actions.push_back(action{{{alice, active}}, sysio_acc, "updateauth"_n,
                                pack_all(alice, game1, active, keys(alice, 20))});
   trx.actions.push_back(action{{{alice, active}}, sysio_acc, "deleteauth"_n, pack_all(alice, game2)});
   trx.actions.push_back(action{{{alice, active}}, sysio_acc, "updateauth"_n,
                                pack_all(alice, game1, active, one_key(alice, "game1"))});
   set_transaction_headers(trx, DEFAULT_EXPIRATION_DELTA);
   trx.sign(get_private_key(alice, "active"), control->get_chain_id());
   push_transaction(trx);
   produce_block();

   BOOST_TEST(free_ram(alice) == 0);
   BOOST_TEST(ram_limit(sysio_acc) - pool_before == one_key_ram);
   BOOST_TEST(sponsored_bytes(alice, game1) == one_key_ram);
   BOOST_TEST(sponsored_bytes(alice, game2) == 0u);
   BOOST_TEST(total_sponsored() == static_cast<uint64_t>(one_key_ram));
} FC_LOG_AND_RETHROW()

// Owner and active are sponsored past the one-key authority every account is created with: replacing that key gifts
// nothing, more keys cost the account nothing, and going back to one key returns the growth.
BOOST_FIXTURE_TEST_CASE(owner_and_active_growth_is_sponsored, auth_sponsor_tester) try {
   const permission_level alice_owner{alice, owner};
   const int64_t free_before = free_ram(alice);
   const int64_t pool_before = ram_limit(sysio_acc);

   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, active, owner, one_key(alice, "rotated"), alice_owner));
   BOOST_TEST(free_ram(alice) == free_before);
   BOOST_TEST(ram_limit(sysio_acc) == pool_before);
   BOOST_TEST(sponsorship(alice).is_null());

   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, active, owner, keys(alice, 3), alice_owner));
   BOOST_TEST(sponsored_bytes(alice, active) == 2 * sponsor::key_entry_ram);
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, owner, ""_n, with_extra_keys(alice, "owner", 1), alice_owner));
   BOOST_TEST(sponsored_bytes(alice, owner) == sponsor::key_entry_ram);
   BOOST_TEST(free_ram(alice) == free_before);
   BOOST_TEST(pool_before - ram_limit(sysio_acc) == 3 * sponsor::key_entry_ram);

   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, active, owner, one_key(alice, "active"), alice_owner));
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, owner, ""_n, one_key(alice, "owner"), alice_owner));
   BOOST_TEST(free_ram(alice) == free_before);
   BOOST_TEST(ram_limit(sysio_acc) == pool_before);
   BOOST_TEST(sponsorship(alice).is_null());
   BOOST_TEST(total_sponsored() == 0u);
} FC_LOG_AND_RETHROW()

// An owner or active billed below the baseline records nothing: the bytes it frees are the account's own.
BOOST_FIXTURE_TEST_CASE(owner_and_active_below_baseline_gift_nothing, auth_sponsor_tester) try {
   const permission_level alice_owner{alice, owner};
   const int64_t free_before = free_ram(alice);
   const int64_t pool_before = ram_limit(sysio_acc);
   const int64_t freed       = one_key_ram - (sponsor::permission_base_ram + sponsor::account_entry_ram);

   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, active, owner, account_only(bob), alice_owner));
   BOOST_TEST(free_ram(alice) == free_before + freed);
   BOOST_TEST(sponsorship(alice).is_null());

   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, active, owner, one_key(alice, "active"), alice_owner));
   BOOST_TEST(free_ram(alice) == free_before);
   BOOST_TEST(ram_limit(sysio_acc) == pool_before);
   BOOST_TEST(sponsorship(alice).is_null());
} FC_LOG_AND_RETHROW()

// Owner and active growth draws on the same allowance as every other permission.
BOOST_FIXTURE_TEST_CASE(owner_and_active_share_the_allowance, auth_sponsor_tester) try {
   const permission_level alice_owner{alice, owner};
   BOOST_REQUIRE_EQUAL(success(), setauthspon(sysio_acc, sponsor::key_entry_ram));
   set_ram_headroom(alice, sponsor::key_entry_ram);
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, active, owner, keys(alice, 3), alice_owner));
   BOOST_TEST(sponsored_bytes(alice, active) == sponsor::key_entry_ram);
   BOOST_TEST(free_ram(alice) == 0);

   set_ram_headroom(alice, one_key_ram);
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1"), alice_owner));
   BOOST_TEST(sponsored_bytes(alice, game1) == 0u);
   BOOST_TEST(free_ram(alice) == 0);
} FC_LOG_AND_RETHROW()

// Unlimited, privileged and sysio.* accounts are never sponsored, and an unlimited limit stays unlimited.
BOOST_FIXTURE_TEST_CASE(exempt_accounts, auth_sponsor_tester) try {
   constexpr name system_user = "sysio.user"_n;
   create_account(system_user, sysio_acc, false, false, false, false);
   const int64_t pool_before = ram_limit(sysio_acc);

   set_ram_limit(alice, -1);
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1")));
   BOOST_REQUIRE_EQUAL(success(), linkauth(alice, link_code, ""_n, game1));
   BOOST_TEST(ram_limit(alice) == -1);
   BOOST_TEST(sponsorship(alice).is_null());

   set_ram_headroom(bob, 4096);
   set_code(bob, "(module (export \"apply\" (func $apply)) (func $apply (param i64 i64 i64)))");
   set_privileged(bob);
   set_ram_headroom(bob, one_key_ram);
   BOOST_REQUIRE_EQUAL(success(), updateauth(bob, game1, active, one_key(bob, "game1")));
   BOOST_TEST(free_ram(bob) == 0);
   BOOST_TEST(sponsorship(bob).is_null());

   set_ram_headroom(system_user, one_key_ram);
   BOOST_REQUIRE_EQUAL(success(), updateauth(system_user, game1, active, one_key(system_user, "game1")));
   BOOST_TEST(free_ram(system_user) == 0);
   BOOST_TEST(sponsorship(system_user).is_null());

   BOOST_TEST(ram_limit(sysio_acc) == pool_before);
} FC_LOG_AND_RETHROW()

// Without the free RAM in sysio's pool, sponsorship is skipped and the account pays.
BOOST_FIXTURE_TEST_CASE(short_pool_skips, auth_sponsor_tester) try {
   set_ram_headroom(bob, one_key_ram);
   const int64_t sysio_limit = ram_limit(sysio_acc);
   set_ram_headroom(sysio_acc, one_key_ram - 1);
   const int64_t pool_before = ram_limit(sysio_acc);
   BOOST_REQUIRE_EQUAL(success(), updateauth(bob, game1, active, one_key(bob, "game1")));
   BOOST_TEST(free_ram(bob) == 0);
   BOOST_TEST(sponsorship(bob).is_null());
   BOOST_TEST(ram_limit(sysio_acc) == pool_before);
   BOOST_TEST(total_sponsored() == 0u);
   set_ram_limit(sysio_acc, sysio_limit);
} FC_LOG_AND_RETHROW()

// Links are keyed like the chain's: a wildcard and a named action are separate, and relinking gifts nothing more.
BOOST_FIXTURE_TEST_CASE(links_keyed_like_the_chain, auth_sponsor_tester) try {
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1")));
   BOOST_REQUIRE_EQUAL(success(), linkauth(alice, link_code, ""_n, game1));
   BOOST_REQUIRE_EQUAL(success(), linkauth(alice, link_code, "transfer"_n, game1));
   BOOST_TEST(sponsored_links(alice) == 2u);

   const int64_t pool_before = ram_limit(sysio_acc);
   BOOST_REQUIRE_EQUAL(success(), linkauth(alice, link_code, "transfer"_n, active));
   BOOST_TEST(ram_limit(sysio_acc) == pool_before);
   BOOST_TEST(sponsored_links(alice) == 2u);

   BOOST_REQUIRE_EQUAL(success(), unlinkauth(alice, link_code, ""_n));
   BOOST_TEST(ram_limit(sysio_acc) - pool_before == link_gift);
   BOOST_TEST(sponsored_links(alice) == 1u);
} FC_LOG_AND_RETHROW()

// limitauthchg still applies, and a refused change moves nothing.
BOOST_FIXTURE_TEST_CASE(limitauthchg_still_applies, auth_sponsor_tester) try {
   set_ram_headroom(alice, 1024);
   BOOST_REQUIRE_EQUAL(success(), push_raw("limitauthchg"_n, {alice, active}, alice, std::vector<name>{owner},
                                           std::vector<name>{}));
   const int64_t pool_before = ram_limit(sysio_acc);
   BOOST_TEST(updateauth(alice, game1, active, one_key(alice, "game1")) ==
              wasm_assert_msg("authorized_by is required for this account"));
   BOOST_TEST(ram_limit(sysio_acc) == pool_before);

   BOOST_REQUIRE_EQUAL(success(), push_raw("updateauth"_n, {alice, owner}, alice, game1, active,
                                           one_key(alice, "game1"), owner));
   BOOST_TEST(sponsored_bytes(alice, game1) == one_key_ram);
} FC_LOG_AND_RETHROW()

// Only sysio sets the limits, and an allowance of zero stops sponsorship.
BOOST_FIXTURE_TEST_CASE(setauthspon_requires_sysio, auth_sponsor_tester) try {
   BOOST_TEST(setauthspon(alice, 0) == error("missing authority of sysio"));
   BOOST_REQUIRE_EQUAL(success(), setauthspon(sysio_acc, 0));
   set_ram_headroom(alice, 0);
   BOOST_TEST(insufficient_ram(updateauth(alice, game1, active, account_only(bob))));
   BOOST_TEST(insufficient_ram(linkauth(alice, link_code, ""_n, active)));
   BOOST_TEST(sponsorship(alice).is_null());
} FC_LOG_AND_RETHROW()

// Registering a node owner over an account holding sponsored bytes keeps them: tier 2 adds nothing, tier 1 adds its
// personal allocation on top.
BOOST_FIXTURE_TEST_CASE(node_owner_registration_keeps_sponsored_bytes, auth_sponsor_tester) try {
   for (const auto& [owner, tier] : {std::pair{alice, 2}, std::pair{bob, 1}}) {
      BOOST_REQUIRE_EQUAL(success(), updateauth(owner, game1, active, one_key(owner, "game1")));
      const int64_t limit_before = ram_limit(owner);
      const int64_t free_before  = free_ram(owner);
      base_tester::push_action("sysio.roa"_n, "forcereg"_n, "sysio.roa"_n, mvo()("owner", owner)("tier", tier));
      produce_block();
      BOOST_TEST(ram_limit(owner) >= limit_before);
      BOOST_TEST(sponsored_bytes(owner, game1) == one_key_ram);
      const int64_t free_registered = free_ram(owner);
      BOOST_TEST(free_registered >= (tier == 2 ? free_before : 0));
      BOOST_REQUIRE_EQUAL(success(), deleteauth(owner, game1));
      BOOST_TEST(free_ram(owner) == free_registered);
   }
} FC_LOG_AND_RETHROW()

// sysio's free RAM must cover the gift and the growth of its own rows: exactly enough sponsors, one byte less skips.
BOOST_FIXTURE_TEST_CASE(funding_boundary_is_exact, auth_sponsor_tester) try {
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1"))); // the totals row exists
   set_ram_headroom(bob, one_key_ram);
   // bob's first row: 8-byte key, 112 bytes of row overhead and a 22-byte value (name, one entry, no links).
   constexpr int64_t row_growth = 8 + 112 + 22;

   set_sysio_headroom_now(one_key_ram + row_growth - 1);
   BOOST_REQUIRE_EQUAL(success(), updateauth(bob, game1, active, one_key(bob, "game1")));
   BOOST_TEST(sponsored_bytes(bob, game1) == 0u);
   BOOST_TEST(free_ram(bob) == 0);
   BOOST_REQUIRE_EQUAL(success(), deleteauth(bob, game1));

   set_sysio_headroom_now(one_key_ram + row_growth);
   BOOST_REQUIRE_EQUAL(success(), updateauth(bob, game1, active, one_key(bob, "game1")));
   BOOST_TEST(sponsored_bytes(bob, game1) == one_key_ram);
   BOOST_TEST(free_ram(bob) == one_key_ram);
} FC_LOG_AND_RETHROW()

// An account that becomes unlimited after sponsorship keeps its limit when the permission is removed, and the gift
// is written off: sysio's limit does not change.
BOOST_FIXTURE_TEST_CASE(unlimited_after_sponsorship, auth_sponsor_tester) try {
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1")));
   set_ram_limit(alice, -1);
   const int64_t pool_before = ram_limit(sysio_acc);
   BOOST_REQUIRE_EQUAL(success(), deleteauth(alice, game1));
   BOOST_TEST(ram_limit(alice) == -1);
   BOOST_TEST(ram_limit(sysio_acc) == pool_before);
   BOOST_TEST(sponsorship(alice).is_null());
   BOOST_TEST(total_sponsored() == 0u);
} FC_LOG_AND_RETHROW()

// A top-up sysio cannot fund leaves the recorded gift as it was; the account pays the difference.
BOOST_FIXTURE_TEST_CASE(top_up_skipped_when_pool_is_short, auth_sponsor_tester) try {
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, account_only(bob)));
   const uint32_t account_gift = sponsor::permission_base_ram + sponsor::account_entry_ram;
   BOOST_REQUIRE_EQUAL(sponsored_bytes(alice, game1), account_gift);
   const int64_t free_before = free_ram(alice);
   const int64_t sysio_limit = ram_limit(sysio_acc);

   set_sysio_headroom_now(0);
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1")));
   BOOST_TEST(sponsored_bytes(alice, game1) == account_gift);
   BOOST_TEST(free_before - free_ram(alice) == one_key_ram - account_gift);
   set_ram_limit(sysio_acc, sysio_limit);

   // With room again, the next change tops it up.
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1b")));
   BOOST_TEST(sponsored_bytes(alice, game1) == one_key_ram);
   BOOST_TEST(free_ram(alice) == free_before);
} FC_LOG_AND_RETHROW()

// Lowering the allowance stops new sponsorship; what is already sponsored stays, settles and returns.
BOOST_FIXTURE_TEST_CASE(lowered_allowance_keeps_existing_entries, auth_sponsor_tester) try {
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1")));
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game2, active, one_key(alice, "game2")));
   BOOST_REQUIRE_EQUAL(success(), setauthspon(sysio_acc, one_key_ram));
   const int64_t free_before = free_ram(alice);

   BOOST_REQUIRE_EQUAL(success(), deleteauth(alice, game2));
   BOOST_TEST(free_ram(alice) == free_before);
   BOOST_TEST(sponsored_bytes(alice, game1) == one_key_ram);

   set_ram_headroom(alice, one_key_ram);
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game2, active, one_key(alice, "game2")));
   BOOST_TEST(sponsored_bytes(alice, game2) == 0u);
   BOOST_TEST(free_ram(alice) == 0);

   // Below what is recorded, the allowance takes nothing back: a rotation keeps the gift, growth is the account's.
   BOOST_REQUIRE_EQUAL(success(), setauthspon(sysio_acc, 0));
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, one_key(alice, "game1b")));
   BOOST_TEST(sponsored_bytes(alice, game1) == one_key_ram);
   set_ram_headroom(alice, sponsor::key_entry_ram);
   BOOST_REQUIRE_EQUAL(success(), updateauth(alice, game1, active, keys(alice, 2)));
   BOOST_TEST(sponsored_bytes(alice, game1) == one_key_ram);
   BOOST_TEST(free_ram(alice) == 0);
} FC_LOG_AND_RETHROW()

// Several hooks in one transaction: create and link together, then unlink and delete together.
BOOST_FIXTURE_TEST_CASE(several_changes_in_one_transaction, auth_sponsor_tester) try {
   const int64_t free_before = free_ram(alice);
   const int64_t pool_before = ram_limit(sysio_acc);
   auto push = [&](std::vector<action> actions) {
      signed_transaction trx;
      trx.actions = std::move(actions);
      set_transaction_headers(trx, DEFAULT_EXPIRATION_DELTA);
      trx.sign(get_private_key(alice, "active"), control->get_chain_id());
      push_transaction(trx);
      produce_block();
   };
   const permission_level alice_active{alice, active};

   push({action{{alice_active}, sysio_acc, "updateauth"_n, pack_all(alice, game1, active, one_key(alice, "game1"))},
         action{{alice_active}, sysio_acc, "linkauth"_n, pack_all(alice, link_code, name(), game1)}});
   BOOST_TEST(free_ram(alice) == free_before);
   BOOST_TEST(pool_before - ram_limit(sysio_acc) == one_key_ram + link_gift);

   push({action{{alice_active}, sysio_acc, "unlinkauth"_n, pack_all(alice, link_code, name())},
         action{{alice_active}, sysio_acc, "deleteauth"_n, pack_all(alice, game1)}});
   BOOST_TEST(free_ram(alice) == free_before);
   BOOST_TEST(ram_limit(sysio_acc) == pool_before);
   BOOST_TEST(sponsorship(alice).is_null());
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
