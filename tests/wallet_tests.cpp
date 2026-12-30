#include <sysio/chain/application.hpp>
#include <sysio/chain/genesis_state.hpp>
#include <sysio/wallet_plugin/wallet.hpp>
#include <sysio/wallet_plugin/wallet_manager.hpp>

#include <fc/filesystem.hpp>

#include <algorithm>
#include <chrono>
#include <fstream>

#include <boost/test/unit_test.hpp>
#include <sysio/chain/authority.hpp>
#include <sysio/chain/exceptions.hpp>

namespace sysio {

BOOST_AUTO_TEST_SUITE(wallet_tests)

/// A failed secure save preserves keys on disk; successful replacement keeps owner-only permissions.
BOOST_AUTO_TEST_CASE(wallet_atomic_save) {
   using namespace sysio::wallet;
   fc::temp_directory directory;
   const auto path = directory.path() / "keys.wallet";
   wallet_data data;
   soft_wallet wallet(data);
   wallet.set_password("pass");
   wallet.unlock("pass");
   wallet.set_wallet_filename(path.string());
   const auto key = fc::crypto::private_key::generate();
   wallet.import_key(key.to_string({}));
   BOOST_CHECK(std::filesystem::status(path).permissions() ==
               (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));

   const auto alias = directory.path() / "alias.wallet";
   std::filesystem::create_symlink(path, alias);
   BOOST_CHECK_THROW(wallet.save_wallet_file(alias.string()), std::ios_base::failure);
   wallet_data loaded_data;
   soft_wallet loaded(loaded_data);
   BOOST_REQUIRE(loaded.load_wallet_file(path.string()));
   loaded.unlock("pass");
   BOOST_CHECK(loaded.get_private_key(key.get_public_key()) == key);
   BOOST_CHECK_EQUAL(std::distance(std::filesystem::directory_iterator(directory.path()),
                                   std::filesystem::directory_iterator()), 2);
}

/// Test creating the wallet
BOOST_AUTO_TEST_CASE(wallet_test)
{ try {
   using namespace sysio::wallet;

   wallet_data d;
   soft_wallet wallet(d);
   BOOST_CHECK(wallet.is_locked());

   wallet.set_password("pass");
   BOOST_CHECK(wallet.is_locked());

   wallet.unlock("pass");
   BOOST_CHECK(!wallet.is_locked());

   wallet.set_wallet_filename("test");
   BOOST_CHECK_EQUAL("test", wallet.get_wallet_filename());

   BOOST_CHECK_EQUAL(0u, wallet.list_keys().size());

   auto priv = fc::crypto::private_key::generate();
   auto pub = priv.get_public_key();
   auto wif = priv.to_string({});
   wallet.import_key(wif);
   BOOST_CHECK_EQUAL(1u, wallet.list_keys().size());

   auto privCopy = wallet.get_private_key(pub);
   BOOST_CHECK_EQUAL(wif, privCopy.to_string({}));

   wallet.lock();
   BOOST_CHECK(wallet.is_locked());
   wallet.unlock("pass");
   BOOST_CHECK_EQUAL(1u, wallet.list_keys().size());
   wallet.save_wallet_file("wallet_test.json");
   BOOST_CHECK(std::filesystem::exists("wallet_test.json"));

   wallet_data d2;
   soft_wallet wallet2(d2);

   BOOST_CHECK(wallet2.is_locked());
   wallet2.load_wallet_file("wallet_test.json");
   BOOST_CHECK(wallet2.is_locked());

   wallet2.unlock("pass");
   BOOST_CHECK_EQUAL(1u, wallet2.list_keys().size());

   auto privCopy2 = wallet2.get_private_key(pub);
   BOOST_CHECK_EQUAL(wif, privCopy2.to_string({}));

   std::filesystem::remove("wallet_test.json");
} FC_LOG_AND_RETHROW() }

/// Test wallet manager
BOOST_AUTO_TEST_CASE(wallet_manager_test)
{ try {
   using namespace sysio::wallet;

   if (std::filesystem::exists("test.wallet")) std::filesystem::remove("test.wallet");
   if (std::filesystem::exists("test2.wallet")) std::filesystem::remove("test2.wallet");
   if (std::filesystem::exists("testgen.wallet")) std::filesystem::remove("testgen.wallet");

   constexpr auto key1 = "5JktVNHnRX48BUdtewU7N1CyL4Z886c42x7wYW7XhNWkDQRhdcS";
   constexpr auto key2 = "5Ju5RTcVDo35ndtzHioPMgebvBM6LkJ6tvuU6LTNQv8yaz3ggZr";
   constexpr auto key3 = "5KQwrPbwdL6PhXujxW37FSSQZ1JiwsST4cqQzDeyXtP79zkvFD3";

   wallet_manager wm;
   BOOST_CHECK_EQUAL(0u, wm.list_wallets().size());
   BOOST_CHECK_THROW(wm.get_public_keys(), wallet_not_available_exception);
   BOOST_CHECK_NO_THROW(wm.lock_all());

   BOOST_CHECK_THROW(wm.lock("test"), fc::exception);
   BOOST_CHECK_THROW(wm.unlock("test", "pw"), fc::exception);
   BOOST_CHECK_THROW(wm.import_key("test", "pw"), fc::exception);

   auto pw = wm.create("test");
   BOOST_CHECK(!pw.empty());
   BOOST_CHECK_EQUAL(0u, pw.find("PW")); // starts with PW
   BOOST_CHECK_EQUAL(1u, wm.list_wallets().size());
   // wallet has no keys when it is created
   BOOST_CHECK_EQUAL(0u, wm.get_public_keys().size());
   BOOST_CHECK_EQUAL(0u, wm.list_keys("test", pw).size());
   BOOST_CHECK(wm.list_wallets().at(0).find("*") != std::string::npos);
   wm.lock("test");
   BOOST_CHECK(wm.list_wallets().at(0).find("*") == std::string::npos);
   wm.unlock("test", pw);
   BOOST_CHECK_THROW(wm.unlock("test", pw), chain::wallet_unlocked_exception);
   BOOST_CHECK(wm.list_wallets().at(0).find("*") != std::string::npos);
   wm.import_key("test", key1);
   BOOST_CHECK_EQUAL(1u, wm.get_public_keys().size());
   auto keys = wm.list_keys("test", pw);

   auto pub_pri_pair = [](const char *key) -> auto {
       private_key_type prikey = private_key_type::from_string(std::string(key));
       return std::pair<const public_key_type, private_key_type>(prikey.get_public_key(), prikey);
   };

   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key1)) != keys.cend());

   wm.import_key("test", key2);
   keys = wm.list_keys("test", pw);
   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key1)) != keys.cend());
   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key2)) != keys.cend());
   // key3 was not automatically imported
   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key3)) == keys.cend());

   wm.remove_key("test", pw, pub_pri_pair(key2).first.to_string({}, true));
   BOOST_CHECK_EQUAL(1u, wm.get_public_keys().size());
   auto keys_by_name = wm.list_keys_by_name("test", pw);
   BOOST_TEST(keys_by_name.size() == 1);
   keys = wm.list_keys("test", pw);
   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key2)) == keys.cend());
   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key1)) != keys.cend());
   wm.import_key("test", key2);
   BOOST_CHECK_EQUAL(2u, wm.get_public_keys().size());
   keys = wm.list_keys("test", pw);
   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key2)) != keys.cend());
   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key1)) != keys.cend());
   keys_by_name = wm.list_keys_by_name("test", pw);
   BOOST_TEST(keys_by_name.size() == 2);

   // Key names as saved in test.wallet, read back through a second manager.
   auto saved_key_names = [&pw]() {
      wallet_manager saved;
      saved.open("test");
      saved.unlock("test", pw);
      return saved.list_keys_by_name("test", pw);
   };

   wm.set_key_name_with_public_key("test", pw, "key2", pub_pri_pair(key2).first.to_string({}, true));
   keys_by_name = wm.list_keys_by_name("test", pw);
   BOOST_TEST(keys_by_name.size() == 2);
   BOOST_CHECK(keys_by_name.contains("key2"));
   BOOST_CHECK(saved_key_names().contains("key2"));
   wm.set_key_name_with_private_key("test", pw, "key_two", pub_pri_pair(key2).second.to_string({}, true));
   keys_by_name = wm.list_keys_by_name("test", pw);
   BOOST_TEST(keys_by_name.size() == 2);
   BOOST_CHECK(keys_by_name.contains("key_two"));
   BOOST_CHECK(!keys_by_name.contains("key2"));
   BOOST_CHECK(saved_key_names().contains("key_two"));
   wm.set_key_name("test", pw, "key_2", "key_two");
   keys_by_name = wm.list_keys_by_name("test", pw);
   BOOST_TEST(keys_by_name.size() == 2);
   BOOST_CHECK(!keys_by_name.contains("key_two"));
   BOOST_CHECK(!keys_by_name.contains("key2"));
   BOOST_CHECK(keys_by_name.contains("key_2"));
   {
      const auto saved = saved_key_names();
      BOOST_CHECK(saved.contains("key_2"));
      BOOST_CHECK(!saved.contains("key_two"));
   }
   {
      // Renaming onto a name already in use, including a key's own name, is refused and leaves every name in place.
      const auto names_of = [](const std::map<std::string, wallet_key_entry>& entries) {
         std::map<std::string, public_key_type> names;
         for (const auto& [name, entry] : entries)
            names.emplace(name, entry.public_key);
         return names;
      };
      const auto names_before = names_of(wm.list_keys_by_name("test", pw));
      const auto other_name = std::find_if(names_before.begin(), names_before.end(),
                                           [](const auto& entry) { return entry.first != "key_2"; })->first;
      BOOST_CHECK_THROW(wm.set_key_name("test", pw, "key_2", other_name), key_exist_exception);
      BOOST_CHECK_THROW(wm.set_key_name("test", pw, "key_2", "key_2"), key_exist_exception);
      BOOST_CHECK(names_of(wm.list_keys_by_name("test", pw)) == names_before);
      BOOST_CHECK(names_of(saved_key_names()) == names_before);
   }
   BOOST_CHECK_THROW(wm.remove_key("test", pw, pub_pri_pair(key3).first.to_string({})), fc::exception);
   BOOST_CHECK_EQUAL(2u, wm.get_public_keys().size());
   BOOST_CHECK_THROW(wm.remove_key("test", "PWnogood", pub_pri_pair(key2).first.to_string({})), wallet_invalid_password_exception);
   BOOST_CHECK_EQUAL(2u, wm.get_public_keys().size());
   wm.remove_name("test", pw, "key_2");
   keys_by_name = wm.list_keys_by_name("test", pw);
   BOOST_TEST(keys_by_name.size() == 1);
   BOOST_CHECK(!keys_by_name.contains("key_2"));
   wm.import_key("test", key2);

   wm.lock("test");
   BOOST_CHECK_THROW(wm.list_keys("test", pw), wallet_locked_exception);
   BOOST_CHECK_THROW(wm.get_public_keys(), wallet_locked_exception);
   wm.unlock("test", pw);
   BOOST_CHECK_EQUAL(2u, wm.get_public_keys().size());
   BOOST_CHECK_EQUAL(2u, wm.list_keys("test", pw).size());
   BOOST_CHECK_EQUAL(2u, wm.list_keys_by_name("test", pw).size());
   wm.lock_all();
   BOOST_CHECK_THROW(wm.get_public_keys(), wallet_locked_exception);
   BOOST_CHECK(wm.list_wallets().at(0).find("*") == std::string::npos);

   auto pw2 = wm.create("test2");
   BOOST_CHECK_EQUAL(2u, wm.list_wallets().size());
   // wallet has no keys when it is created
   BOOST_CHECK_EQUAL(0u, wm.get_public_keys().size());
   wm.import_key("test2", key3);
   BOOST_CHECK_EQUAL(1u, wm.get_public_keys().size());
   BOOST_CHECK_THROW(wm.import_key("test2", key3), fc::exception);
   keys = wm.list_keys("test2", pw2);
   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key1)) == keys.cend());
   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key2)) == keys.cend());
   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key3)) != keys.cend());
   wm.unlock("test", pw);
   keys = wm.list_keys("test", pw);
   auto keys2 = wm.list_keys("test2", pw2);
   keys.insert(keys2.begin(), keys2.end());
   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key1)) != keys.cend());
   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key2)) != keys.cend());
   BOOST_CHECK(std::find(keys.cbegin(), keys.cend(), pub_pri_pair(key3)) != keys.cend());
   BOOST_CHECK_EQUAL(3u, keys.size());

   BOOST_CHECK_THROW(wm.list_keys("test2", "PWnogood"), wallet_invalid_password_exception);

   private_key_type pkey1 = private_key_type::from_string(std::string(key1));
   private_key_type pkey2 = private_key_type::from_string(std::string(key2));

   chain::signed_transaction trx;
   auto chain_id = genesis_state().compute_chain_id();
   flat_set<public_key_type> pubkeys;
   pubkeys.emplace(pkey1.get_public_key());
   pubkeys.emplace(pkey2.get_public_key());
   trx = wm.sign_transaction(trx, pubkeys, chain_id );
   flat_set<public_key_type> pks;
   trx.get_signature_keys(chain_id, fc::time_point::maximum(), pks);
   BOOST_CHECK_EQUAL(2u, pks.size());
   BOOST_CHECK(std::find(pks.cbegin(), pks.cend(), pkey1.get_public_key()) != pks.cend());
   BOOST_CHECK(std::find(pks.cbegin(), pks.cend(), pkey2.get_public_key()) != pks.cend());

   BOOST_CHECK_EQUAL(3u, wm.get_public_keys().size());
   wm.set_timeout(chrono::seconds(0));
   BOOST_CHECK_THROW(wm.get_public_keys(), wallet_locked_exception);
   BOOST_CHECK_THROW(wm.list_keys("test", pw), wallet_locked_exception);

   wm.set_timeout(chrono::seconds(15));

   wm.create("testgen");
   BOOST_CHECK_THROW(wm.create_key("testgen", "xxx"), chain::wallet_exception);
   wm.lock("testgen");
   std::filesystem::remove("testgen.wallet");

   const string test_key_create_types[] = {"K1", "R1", "EM", "ED", "k1", ""};
   for(const string& key_type_to_create : test_key_create_types) {
      string pw = wm.create("testgen");

      //check that the public key returned looks legit through a string conversion
      // (would throw otherwise)
      public_key_type create_key_pub = public_key_type::from_string(wm.create_key("testgen", key_type_to_create));

      //now pluck out the private key from the wallet and see if the public key of said
      // private key matches what was returned earlier from the create_key() call
      private_key_type create_key_priv(wm.list_keys("testgen", pw).cbegin()->second);
      BOOST_CHECK_EQUAL(create_key_pub.to_string({}), create_key_priv.get_public_key().to_string({}));

      wm.lock("testgen");
      BOOST_CHECK(std::filesystem::exists("testgen.wallet"));
      std::filesystem::remove("testgen.wallet");
   }

   BOOST_CHECK(std::filesystem::exists("test.wallet"));
   BOOST_CHECK(std::filesystem::exists("test2.wallet"));
   std::filesystem::remove("test.wallet");
   std::filesystem::remove("test2.wallet");

} FC_LOG_AND_RETHROW() }

/// sign_transaction signs with EM and ED keys as signing_purpose::transaction; sign_digest as the purpose it is given.
BOOST_AUTO_TEST_CASE(wallet_manager_signing_purpose_test) { try {
   using fc::crypto::signing_purpose;
   using namespace sysio::wallet;

   fc::temp_directory  temp_dir;
   appbase::scoped_app app;
   wallet_manager      wm;
   wm.set_dir(temp_dir.path());
   wm.create("test");
   const chain_id_type chain_id = genesis_state{}.compute_chain_id();

   for (const auto type : {private_key_type::key_type::em, private_key_type::key_type::ed}) {
      const private_key_type key = private_key_type::generate(type);
      const public_key_type  pub = key.get_public_key();
      wm.import_key("test", key.to_string({}, true));

      const signed_transaction  signed_trx = wm.sign_transaction(signed_transaction{}, {pub}, chain_id);
      flat_set<public_key_type> recovered;
      signed_trx.get_signature_keys(chain_id, fc::time_point::maximum(), recovered);
      BOOST_CHECK(recovered == flat_set<public_key_type>{pub});

      const digest_type digest = digest_type::hash(std::string("wallet digest"));
      for (const signing_purpose purpose : {signing_purpose::transaction, signing_purpose::message}) {
         BOOST_CHECK(public_key_type::recover(wm.sign_digest(digest, pub, purpose), digest, purpose) == pub);
      }
   }
} FC_LOG_AND_RETHROW() }

/// Test wallet manager
BOOST_AUTO_TEST_CASE(wallet_manager_create_test) {
   try {
      using namespace sysio::wallet;

      if (std::filesystem::exists("test.wallet")) std::filesystem::remove("test.wallet");

      wallet_manager wm;
      wm.create("test");
      constexpr auto key1 = "5JktVNHnRX48BUdtewU7N1CyL4Z886c42x7wYW7XhNWkDQRhdcS";
      wm.import_key("test", key1);
      BOOST_CHECK_THROW(wm.create("test"), wallet_exist_exception);

      BOOST_CHECK_THROW(wm.create("./test"), wallet_exception);
      BOOST_CHECK_THROW(wm.create("../../test"), wallet_exception);
      BOOST_CHECK_THROW(wm.create("/tmp/test"), wallet_exception);
      BOOST_CHECK_THROW(wm.create("/tmp/"), wallet_exception);
      BOOST_CHECK_THROW(wm.create("/"), wallet_exception);
      BOOST_CHECK_THROW(wm.create(",/"), wallet_exception);
      BOOST_CHECK_THROW(wm.create(","), wallet_exception);
      BOOST_CHECK_THROW(wm.create("<<"), wallet_exception);
      BOOST_CHECK_THROW(wm.create("<"), wallet_exception);
      BOOST_CHECK_THROW(wm.create(",<"), wallet_exception);
      BOOST_CHECK_THROW(wm.create(",<<"), wallet_exception);
      BOOST_CHECK_THROW(wm.create(""), wallet_exception);

      std::filesystem::remove("test.wallet");

      wm.create(".test");
      BOOST_CHECK(std::filesystem::exists(".test.wallet"));
      std::filesystem::remove(".test.wallet");
      wm.create("..test");
      BOOST_CHECK(std::filesystem::exists("..test.wallet"));
      std::filesystem::remove("..test.wallet");
      wm.create("...test");
      BOOST_CHECK(std::filesystem::exists("...test.wallet"));
      std::filesystem::remove("...test.wallet");
      wm.create(".");
      BOOST_CHECK(std::filesystem::exists("..wallet"));
      std::filesystem::remove("..wallet");
      wm.create("__test_test");
      BOOST_CHECK(std::filesystem::exists("__test_test.wallet"));
      std::filesystem::remove("__test_test.wallet");
      wm.create("t-t");
      BOOST_CHECK(std::filesystem::exists("t-t.wallet"));
      std::filesystem::remove("t-t.wallet");

   } FC_LOG_AND_RETHROW()
}

/// Removing wallet.lock while the manager holds the wallet directory stops the application.
BOOST_AUTO_TEST_CASE(wallet_manager_lock_file_removed_test) { try {
   using namespace sysio::wallet;

   fc::temp_directory temp_dir;
   appbase::scoped_app app;
   wallet_manager wm;
   wm.set_dir(temp_dir.path());

   const auto lock_file = temp_dir.path() / "wallet.lock";
   BOOST_REQUIRE(std::filesystem::exists(lock_file));

   // The watch runs every second and keeps re-arming while the lock file exists.
   auto& ioc = app->get_io_context();
   BOOST_CHECK_NO_THROW(ioc.run_for(std::chrono::milliseconds(1500)));
   BOOST_CHECK(!app->is_quiting());

   // The next watch quits the application through the normal shutdown path instead of re-arming.
   std::filesystem::remove(lock_file);
   BOOST_CHECK_NO_THROW(ioc.run_for(std::chrono::seconds(3)));
   BOOST_CHECK(app->is_quiting());
} FC_LOG_AND_RETHROW() }


BOOST_AUTO_TEST_SUITE_END()

} // namespace sys
