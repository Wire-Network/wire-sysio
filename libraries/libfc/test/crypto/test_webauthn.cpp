#include <boost/test/unit_test.hpp>
#include <boost/algorithm/string.hpp>

#include <fc/crypto/public_key.hpp>
#include <fc/crypto/private_key.hpp>
#include <fc/crypto/signature.hpp>
#include <fc/crypto/base58.hpp>
#include <fc/crypto/base64.hpp>
#include <fc/utility.hpp>
#include <fc/variant.hpp>

#include <magic_enum/magic_enum.hpp>

#include "ecdsa_forms.hpp"

using namespace fc::crypto;
using namespace fc;
using namespace std::literals;

static fc::crypto::webauthn::signature make_webauthn_sig(const fc::crypto::r1::private_key& priv_key,
                                                         std::vector<uint8_t>& auth_data,
                                                         const std::string& json) {

   //webauthn signature is sha256(auth_data || client_data_hash)
   fc::sha256 client_data_hash = fc::sha256::hash(json);
   fc::sha256::encoder e;
   e.write((char*)auth_data.data(), auth_data.size());
   e.write(client_data_hash.data(), client_data_hash.data_size());

   r1::compact_signature sig = priv_key.sign_sha256(e.result());

   char buff[8192];
   datastream<char*> ds(buff, sizeof(buff));
   fc::raw::pack(ds, sig);
   fc::raw::pack(ds, auth_data);
   fc::raw::pack(ds, json);
   ds.seekp(0);

   fc::crypto::webauthn::signature ret;
   fc::raw::unpack(ds, ret);

   return ret;
}

//used for many below
static const r1::private_key priv = fc::crypto::r1::private_key::generate();
static const r1::public_key pub = priv.get_public_key();
static const fc::sha256 d = fc::sha256::hash("monkeys"s);
static const fc::sha256 origin_hash = fc::sha256::hash("fctesting.invalid"s);

BOOST_AUTO_TEST_SUITE(webauthn_suite)

//Good signature
BOOST_AUTO_TEST_CASE(good) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);

   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EQUAL(wa_pub, make_webauthn_sig(priv, auth_data, json).recover(d));
} FC_LOG_AND_RETHROW();

//A valid signature but shouldn't match public key due to presence difference
BOOST_AUTO_TEST_CASE(mismatch_presence) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_PRESENT, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));
   auth_data[32] |= 0x04; //User presence verified

   BOOST_CHECK_NE(wa_pub, make_webauthn_sig(priv, auth_data, json).recover(d));
} FC_LOG_AND_RETHROW();

//A valid signature but shouldn't match public key due to origin difference
BOOST_AUTO_TEST_CASE(mismatch_origin) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_PRESENT, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://mallory.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   fc::sha256 mallory_origin_hash = fc::sha256::hash("mallory.invalid"s);
   memcpy(auth_data.data(), mallory_origin_hash.data(), sizeof(mallory_origin_hash));

   BOOST_CHECK_NE(wa_pub, make_webauthn_sig(priv, auth_data, json).recover(d));
} FC_LOG_AND_RETHROW();

//A valid signature but shouldn't recover because http was in use instead of https
BOOST_AUTO_TEST_CASE(non_https) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"http://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::assert_exception, [](const fc::assert_exception& e) {
      return e.to_detail_string().find("webauthn origin must begin with https://") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//A valid signature but shouldn't recover because there is no origin scheme
BOOST_AUTO_TEST_CASE(lacking_scheme) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::assert_exception, [](const fc::assert_exception& e) {
      return e.to_detail_string().find("webauthn origin must begin with https://") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//A valid signature but shouldn't recover because empty origin
BOOST_AUTO_TEST_CASE(empty_origin) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::assert_exception, [](const fc::assert_exception& e) {
      return e.to_detail_string().find("webauthn origin must begin with https://") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//Good signature with a port
BOOST_AUTO_TEST_CASE(good_port) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid:123456\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EQUAL(wa_pub, make_webauthn_sig(priv, auth_data, json).recover(d));
} FC_LOG_AND_RETHROW();

//Good signature with an empty port
BOOST_AUTO_TEST_CASE(empty_port) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid:\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EQUAL(wa_pub, make_webauthn_sig(priv, auth_data, json).recover(d));
} FC_LOG_AND_RETHROW();

//valid signature but with misc junk in challenge
BOOST_AUTO_TEST_CASE(challenge_junk) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + "blahBLAH"s + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::exception, [](const fc::exception& e) {
      return e.to_detail_string().find("sha256: size mismatch") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//valid signature but with non base64 in challenge
BOOST_AUTO_TEST_CASE(challenge_non_base64) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + "hello@world$"s + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::exception, [](const fc::exception& e) {
      return e.to_detail_string().find("encountered non-base64 character") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//valid signature but replace url-safe base64 characters with the non-url safe characters
BOOST_AUTO_TEST_CASE(challenge_wrong_base64_chars) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string b64 = fc::base64url_encode(d.data(), d.data_size());

   BOOST_REQUIRE(b64[1] == '_');
   BOOST_REQUIRE(b64[18] == '_');
   BOOST_REQUIRE(b64[36] == '-');

   b64[1] = b64[18] = '/';
   b64[36] = '+';

   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + b64 + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::exception, [](const fc::exception& e) {
      return e.to_detail_string().find("encountered non-base64 character") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//valid signature but append an invalid base64url character '.'
BOOST_AUTO_TEST_CASE(challenge_base64_dot_padding) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string b64 = fc::base64url_encode(d.data(), d.data_size());

   b64.append(".");

   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + b64 + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::exception, [](const fc::exception& e) {
      return e.to_detail_string().find("encountered non-base64 character") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//valid signature but append valid paddings == to verify they are ignored
BOOST_AUTO_TEST_CASE(challenge_no_padding) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string b64 = fc::base64url_encode(d.data(), d.data_size());

   b64.append("==");

   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + b64 + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EQUAL(wa_pub, make_webauthn_sig(priv, auth_data, json).recover(d));
} FC_LOG_AND_RETHROW();

//valid signature but tack extra bytes in the challenge
BOOST_AUTO_TEST_CASE(challenge_extra_bytes) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string b64 = fc::base64url_encode(d.data(), d.data_size());

   b64.append("abcd");

   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + b64 + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::exception, [](const fc::exception& e) {
      return e.to_detail_string().find("size mismatch") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//valid signature but with some other digest in the challenge that is not the one we are recovering from
BOOST_AUTO_TEST_CASE(challenge_wrong) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   fc::sha256 other_digest = fc::sha256::hash("yo"s);
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(other_digest.data(), other_digest.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::assert_exception, [](const fc::assert_exception& e) {
      return e.to_detail_string().find("Wrong webauthn challenge") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//valid signature but wrong webauthn type
BOOST_AUTO_TEST_CASE(wrong_type) try {

   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.meh\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::assert_exception, [](const fc::assert_exception& e) {
      return e.to_detail_string().find("webauthn signature type not an assertion") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//signature if good but the auth_data rpid hash is not what is expected for origin
BOOST_AUTO_TEST_CASE(auth_data_rpid_hash_bad) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   fc::sha256 origin_hash_corrupt = fc::sha256::hash("fctesting.invalid"s);
   memcpy(auth_data.data(), origin_hash_corrupt.data(), sizeof(origin_hash_corrupt));
   auth_data[4]++;

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::assert_exception, [](const fc::assert_exception& e) {
      return e.to_detail_string().find("webauthn rpid hash doesn't match origin") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//signature if good but auth_data too short to store what needs to be stored
BOOST_AUTO_TEST_CASE(auth_data_too_short) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(1);

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::assert_exception, [](const fc::assert_exception& e) {
      return e.to_detail_string().find("auth_data not as large as required") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//Good signature but missing origin completely
BOOST_AUTO_TEST_CASE(missing_origin) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::assert_exception, [](const fc::assert_exception& e) {
      return e.to_detail_string().find("webauthn origin must begin with https://") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//Good signature but missing type completely
BOOST_AUTO_TEST_CASE(missing_type) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::assert_exception, [](const fc::assert_exception& e) {
      return e.to_detail_string().find("webauthn signature type not an assertion") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//Good signature but missing challenge completely
BOOST_AUTO_TEST_CASE(missing_challenge) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::exception, [](const fc::exception& e) {
      return e.to_detail_string().find("sha256: size mismatch") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//Good signature with some extra stuff sprinkled in the json
BOOST_AUTO_TEST_CASE(good_extrajunk) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"cool\":\"beans\",\"obj\":{\"array\":[4, 5, 6]},"
                      "\"type\":\"webauthn.get\",\"answer\": 42 ,\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EQUAL(wa_pub, make_webauthn_sig(priv, auth_data, json).recover(d));
} FC_LOG_AND_RETHROW();

//Good signature but it's not a JSON object!
BOOST_AUTO_TEST_CASE(not_json_object) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "hey man"s;

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::assert_exception, [](const fc::assert_exception& e) {
      return e.to_detail_string().find("Failed to parse client data JSON") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//damage the r/s portion of the signature
BOOST_AUTO_TEST_CASE(damage_sig) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   webauthn::signature sig = make_webauthn_sig(priv, auth_data, json);
   char buff[8192];
   datastream<char*> ds(buff, sizeof(buff));
   fc::raw::pack(ds, sig);
   buff[4]++;
   ds.seekp(0);
   fc::raw::unpack(ds, sig);

   bool failed_recovery = false;
   bool failed_compare = false;
   webauthn::public_key recovered_pub;

   try {
      recovered_pub = sig.recover(d);
      failed_compare = !(wa_pub == recovered_pub);
   }
   catch(fc::exception& e) {
      failed_recovery = e.to_detail_string().find("unable to reconstruct public key from signature") != std::string::npos;
   }

   //We can fail either by failing to recover any key, or recovering the wrong key. Check that at least one of these failed
   BOOST_CHECK_EQUAL(failed_recovery || failed_compare, true);
} FC_LOG_AND_RETHROW();

//damage the recovery index portion of the sig
BOOST_AUTO_TEST_CASE(damage_sig_idx) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   webauthn::signature sig = make_webauthn_sig(priv, auth_data, json);
   char buff[8192];
   datastream<char*> ds(buff, sizeof(buff));
   fc::raw::pack(ds, sig);
   buff[0]++;
   ds.seekp(0);
   fc::raw::unpack(ds, sig);

   bool failed_recovery = false;
   bool failed_compare = false;
   webauthn::public_key recovered_pub;

   try {
      recovered_pub = sig.recover(d);
      failed_compare = !(wa_pub == recovered_pub);
   }
   catch(fc::exception& e) {
      failed_recovery = e.to_detail_string().find("unable to reconstruct public key from signature") != std::string::npos;
   }

   //We can fail either by failing to recover any key, or recovering the wrong key. Check that at least one of these failed
   BOOST_CHECK_EQUAL(failed_recovery || failed_compare, true);
} FC_LOG_AND_RETHROW();

//Good signature but with a different private key than was expecting
BOOST_AUTO_TEST_CASE(different_priv_key) try {
   r1::private_key other_priv = fc::crypto::r1::private_key::generate();

   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_NE(wa_pub, make_webauthn_sig(other_priv, auth_data, json).recover(d));
} FC_LOG_AND_RETHROW();

//Good signature but has empty json
BOOST_AUTO_TEST_CASE(empty_json) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");
   std::string json;

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::assert_exception, [](const fc::assert_exception& e) {
      return e.to_detail_string().find("Failed to parse client data JSON") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//empty rpid not allowed for pub key
BOOST_AUTO_TEST_CASE(empty_rpid) try {
   char data[67] = {};
   datastream<char*> ds(data, sizeof(data));
   webauthn::public_key pubkey;

   BOOST_CHECK_EXCEPTION(fc::raw::unpack(ds, pubkey), fc::assert_exception, [](const fc::assert_exception& e) {
      return e.to_detail_string().find("webauthn pubkey must have non empty rpid") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//good sig but remove the trailing =, should still be accepted
BOOST_AUTO_TEST_CASE(good_no_trailing_equal) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");

   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";
   boost::erase_all(json, "=");

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EQUAL(wa_pub, make_webauthn_sig(priv, auth_data, json).recover(d));
} FC_LOG_AND_RETHROW();

//Before the base64 decoder was adjusted to throw in error (pre-webauthn-merge), it would simply stop when encountering
//a non-base64 char. This means it was possible for the following JSON & challenge to validate completely correctly. Now it
//should not pass.
BOOST_AUTO_TEST_CASE(base64_wonky) try {
   webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, "fctesting.invalid");

   std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "!@#$\"}";
   boost::erase_all(json, "=");

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   BOOST_CHECK_EXCEPTION(make_webauthn_sig(priv, auth_data, json).recover(d), fc::exception, [](const fc::exception& e) {
      return e.to_detail_string().find("encountered non-base64 character") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//The good signature, packed as an fc::crypto::signature
static std::vector<char> packed_good_signature() {
   const std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\",\"challenge\":\"" +
                            fc::base64url_encode(d.data(), d.data_size()) + "\"}";

   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));

   return fc::raw::pack(signature(signature::storage_type(make_webauthn_sig(priv, auth_data, json))));
}

//s replaced by n - s, with the other recovery id, recovers the same key
BOOST_AUTO_TEST_CASE(high_s) try {
   const webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE,
                                     "fctesting.invalid");
   const std::vector<char> packed = packed_good_signature();
   const std::vector<char> high_s = ecdsa_forms::high_s_form(packed, signature::sig_type::wa);

   //signing writes the low s, so n - s is the high one
   BOOST_TEST((ecdsa_forms::get(high_s, signature::sig_type::wa, ecdsa_forms::part::s) >
               ecdsa_forms::get(packed, signature::sig_type::wa, ecdsa_forms::part::s)));
   BOOST_CHECK_EQUAL(wa_pub, fc::raw::unpack<signature>(high_s).get<webauthn::signature>().recover(d));
} FC_LOG_AND_RETHROW();

//r and s have to be in [1, n-1]
BOOST_AUTO_TEST_CASE(signature_scalar_range) try {
   using ecdsa_forms::part;
   using ecdsa_forms::scalar;
   const std::vector<char> packed = packed_good_signature();
   const scalar one = ecdsa_forms::small_scalar(1);

   for (const part which : {part::r, part::s}) {
      BOOST_TEST_CONTEXT(magic_enum::enum_name(which)) {
         for (const scalar& outside : {scalar{}, ecdsa_forms::secp256r1_order}) {
            const std::string error =
               ecdsa_forms::recovery_error(ecdsa_forms::with(packed, signature::sig_type::wa, which, outside), d);
            BOOST_TEST(error.find(ecdsa_forms::range_error) != std::string::npos);
         }
         for (const scalar& inside : {one, ecdsa_forms::subtract(ecdsa_forms::secp256r1_order, one)}) {
            const std::string error =
               ecdsa_forms::recovery_error(ecdsa_forms::with(packed, signature::sig_type::wa, which, inside), d);
            BOOST_TEST(error.find(ecdsa_forms::range_error) == std::string::npos);
            //any s recovers some key; an r recovers one only when it is the x of a curve point
            if (which == part::s)
               BOOST_TEST(error.empty());
         }
      }
   }
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(unknown_user_presence) try {
   constexpr size_t compressed_key_size = 33;

   const auto packed_key = [](uint8_t presence) {
      std::vector<char> packed(compressed_key_size, 0);
      packed.push_back(static_cast<char>(presence));
      const std::vector<char> rpid = fc::raw::pack(std::string{"wire.network"});
      packed.insert(packed.end(), rpid.begin(), rpid.end());
      return packed;
   };

   for (const uint8_t presence : {uint8_t{0}, uint8_t{1}, uint8_t{2}})
      BOOST_CHECK_NO_THROW(fc::raw::unpack<webauthn::public_key>(packed_key(presence)));

   for (const uint8_t presence : {uint8_t{3}, uint8_t{255}}) {
      BOOST_CHECK_EXCEPTION(fc::raw::unpack<webauthn::public_key>(packed_key(presence)), fc::assert_exception,
                            [](const fc::assert_exception& e) {
                               return e.to_detail_string().find("unknown user presence") != std::string::npos;
                            });
   }
} FC_LOG_AND_RETHROW();

static bool is_rpid_too_long(const fc::exception& e) {
   return e.to_detail_string().find("webauthn pubkey rpid has 256 bytes, the maximum is 255") != std::string::npos;
}

//A packed webauthn key with an rpid of the given size
static std::vector<char> packed_key_with_rpid(size_t rpid_size) {
   std::vector<char> packed = fc::raw::pack(pub.serialize());
   packed.push_back(0); //user presence none
   const std::vector<char> rpid = fc::raw::pack(std::string(rpid_size, 'a'));
   packed.insert(packed.end(), rpid.begin(), rpid.end());
   return packed;
}

//an rpid has at most 255 bytes, however the key is made
BOOST_AUTO_TEST_CASE(rpid_size_limit_constructed_and_unpacked) try {
   const auto construct = [](size_t rpid_size) {
      return webauthn::public_key(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE,
                                  std::string(rpid_size, 'a'));
   };
   const webauthn::public_key largest = construct(255);
   BOOST_CHECK_EXCEPTION(construct(256), fc::assert_exception, is_rpid_too_long);

   BOOST_CHECK_EQUAL(largest, fc::raw::unpack<webauthn::public_key>(packed_key_with_rpid(255)));
   BOOST_CHECK_EXCEPTION(fc::raw::unpack<webauthn::public_key>(packed_key_with_rpid(256)), fc::assert_exception,
                         is_rpid_too_long);
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(rpid_size_limit_from_text) try {
   const public_key largest(public_key::storage_type(webauthn::public_key(
      pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE, std::string(255, 'a'))));
   const std::string text = largest.to_string({});
   BOOST_CHECK_EQUAL(largest, public_key::from_string(text));
   BOOST_CHECK_EQUAL(largest, fc::variant(text).as<public_key>());

   //the checksum is not reached
   std::vector<char> too_long = packed_key_with_rpid(256);
   too_long.resize(too_long.size() + sizeof(uint32_t));
   const std::string too_long_text = "PUB_WA_" + fc::to_base58(too_long, {});
   BOOST_CHECK_EXCEPTION(public_key::from_string(too_long_text), fc::assert_exception, is_rpid_too_long);
   BOOST_CHECK_EXCEPTION(fc::variant(too_long_text).as<public_key>(), fc::assert_exception, is_rpid_too_long);
} FC_LOG_AND_RETHROW();

//text longer than any key's is refused, whatever its type
BOOST_AUTO_TEST_CASE(key_text_size_limit) try {
   constexpr size_t longest = 415;
   for (const std::string prefix : {"PUB_WA_", "PUB_K1_", "PUB_R1_", "PUB_ED_", "PUB_EM_", "PUB_BLS_", "SYS"}) {
      BOOST_TEST_CONTEXT(prefix) {
         const auto refused_for_size = [](const fc::exception& e) {
            return e.to_detail_string().find("Public key text has 416 characters, the maximum is 415") !=
                   std::string::npos;
         };
         const std::string at_limit = prefix + std::string(longest - prefix.size(), '2');
         BOOST_CHECK_EXCEPTION(public_key::from_string(at_limit), fc::exception, [&](const fc::exception& e) {
            return e.to_detail_string().find("the maximum is") == std::string::npos;
         });
         BOOST_CHECK_EXCEPTION(public_key::from_string(at_limit + '2'), fc::assert_exception, refused_for_size);
         BOOST_CHECK_EXCEPTION(fc::variant(at_limit + '2').as<public_key>(), fc::assert_exception, refused_for_size);
      }
   }
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(rpid_size_limit_recovered) try {
   const auto recover = [](const std::string& rpid, const std::string& port) {
      const std::string json = "{\"origin\":\"https://" + rpid + port +
                               "\",\"type\":\"webauthn.get\",\"challenge\":\"" +
                               fc::base64url_encode(d.data(), d.data_size()) + "\"}";
      std::vector<uint8_t> auth_data(37);
      const fc::sha256 rpid_hash = fc::sha256::hash(rpid);
      memcpy(auth_data.data(), rpid_hash.data(), sizeof(rpid_hash));
      return make_webauthn_sig(priv, auth_data, json).recover(d);
   };
   for (const std::string port : {"", ":443"}) {
      const webauthn::public_key largest(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE,
                                         std::string(255, 'a'));
      BOOST_CHECK_EQUAL(largest, recover(std::string(255, 'a'), port));
      BOOST_CHECK_EXCEPTION(recover(std::string(256, 'a'), port), fc::assert_exception, is_rpid_too_long);
   }
   //a recovered key follows the lower limit too
   BOOST_CHECK_EXCEPTION(recover("", ":443"), fc::assert_exception, [](const fc::assert_exception& e) {
      return e.to_detail_string().find("webauthn pubkey must have non empty rpid") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

//Recovers the key from a good signature whose client data has the given members besides the required ones
static webauthn::public_key recover_with_members(const std::string& members) {
   const std::string json = "{\"origin\":\"https://fctesting.invalid\",\"type\":\"webauthn.get\"," + members +
                            ",\"challenge\":\"" + fc::base64url_encode(d.data(), d.data_size()) + "\"}";
   std::vector<uint8_t> auth_data(37);
   memcpy(auth_data.data(), origin_hash.data(), sizeof(origin_hash));
   return make_webauthn_sig(priv, auth_data, json).recover(d);
}

static bool is_parse_failure(const fc::exception& e) {
   return e.to_detail_string().find("Failed to parse client data JSON") != std::string::npos;
}

//an unused number in the client data is not converted, only its exponent is limited
BOOST_AUTO_TEST_CASE(client_data_numbers) try {
   const webauthn::public_key wa_pub(pub.serialize(), webauthn::public_key::user_presence_t::USER_PRESENCE_NONE,
                                     "fctesting.invalid");
   for (const std::string& number : {"0"s, "-0"s, "-1"s, "2147483648"s, "18446744073709551616"s, "0.25"s, "1E+2"s,
                                     "1e-400"s, "1e308"s, "10e308"s, "1.7976931348623157e308"s,
                                     "1.7976931348623158e308"s, "1.7976931348623159e308"s, "-1.7976931348623159e308"s,
                                     std::string(309, '1'),
                                     std::string(309, '9'), "-" + std::string(400, '9') + ".5"}) {
      BOOST_TEST_CONTEXT(number) {
         BOOST_CHECK_EQUAL(wa_pub, recover_with_members("\"n\":" + number));
         BOOST_CHECK_EQUAL(wa_pub, recover_with_members("\"n\":{\"a\":[" + number + "]}"));
      }
   }
   for (const std::string& number : {"1e309"s, "-1e309"s, "01"s, "+1"s, ".5"s, "1."s, "1e"s, "NaN"s, "Infinity"s}) {
      BOOST_TEST_CONTEXT(number) {
         BOOST_CHECK_EXCEPTION(recover_with_members("\"n\":" + number), fc::assert_exception, is_parse_failure);
      }
   }
} FC_LOG_AND_RETHROW();

//a number is not a value for a member that takes a string
BOOST_AUTO_TEST_CASE(client_data_number_for_string) try {
   for (const std::string name : {"challenge", "origin", "type"}) {
      for (const std::string number : {"1", "-1", "0.5", "1e308"}) {
         BOOST_TEST_CONTEXT(name << " " << number) {
            BOOST_CHECK_EXCEPTION(recover_with_members("\"" + name + "\":" + number), fc::assert_exception,
                                  is_parse_failure);
         }
      }
   }
} FC_LOG_AND_RETHROW();

//keys sort by the value of their bytes, then by user presence, then by rpid
BOOST_AUTO_TEST_CASE(key_order) try {
   using presence = webauthn::public_key::user_presence_t;
   const auto make_key = [](uint8_t byte, presence p, const std::string& rpid) {
      r1::public_key_data point{};
      point[0] = 0x02;
      point[1] = static_cast<char>(byte);
      return public_key(public_key::storage_type(webauthn::public_key(point, p, rpid)));
   };
   const std::vector<public_key> ascending{
      make_key(0x01, presence::USER_PRESENCE_VERIFIED, "z"), make_key(0x7f, presence::USER_PRESENCE_NONE, "a"),
      make_key(0x80, presence::USER_PRESENCE_NONE, "a"),     make_key(0x80, presence::USER_PRESENCE_NONE, "ab"),
      make_key(0x80, presence::USER_PRESENCE_NONE, "\x80"), make_key(0x80, presence::USER_PRESENCE_VERIFIED, "a"),
      make_key(0xff, presence::USER_PRESENCE_NONE, "a")};
   for (size_t i = 0; i < ascending.size(); ++i) {
      for (size_t j = 0; j < ascending.size(); ++j)
         BOOST_CHECK_EQUAL(ascending[i] < ascending[j], i < j);
   }

   //the packed form is the type, the point, the user presence and the rpid
   const std::vector<char> packed = fc::raw::pack(ascending[5]);
   std::vector<char> expected(37, 0);
   expected[0]  = 2;
   expected[1]  = 0x02;
   expected[2]  = static_cast<char>(0x80);
   expected[34] = 2;
   expected[35] = 1;
   expected[36] = 'a';
   BOOST_CHECK_EQUAL_COLLECTIONS(packed.begin(), packed.end(), expected.begin(), expected.end());
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_SUITE_END()
