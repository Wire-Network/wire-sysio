#include <boost/test/unit_test.hpp>

#include <fc/crypto/public_key.hpp>
#include <fc/crypto/private_key.hpp>
#include <fc/crypto/signature.hpp>
#include <fc/crypto/signer.hpp>
#include <fc/crypto/elliptic_ed.hpp>
#include <fc/crypto/ethereum/ethereum_utils.hpp>
#include <fc/utility.hpp>
#include <fc/variant.hpp>

#include <fc/io/datastream.hpp>
#include <fc/io/raw.hpp>

#include <magic_enum/magic_enum.hpp>
#include <secp256k1.h>

#include "ecdsa_forms.hpp"

#include <algorithm>
#include <array>
#include <numeric>
#include <string_view>
#include <variant>

using namespace fc::crypto;
using namespace fc;

BOOST_AUTO_TEST_SUITE(cypher_suites)

BOOST_AUTO_TEST_CASE(test_parse) try {

} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_k1) try {
   auto private_key_string = std::string("5KQwrPbwdL6PhXujxW37FSSQZ1JiwsST4cqQzDeyXtP79zkvFD3");
   auto expected_public_key_string = std::string("SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV");
   auto test_private_key = private_key::from_string(private_key_string);
   auto test_public_key = test_private_key.get_public_key();
   auto expected_public_key = public_key::from_string(expected_public_key_string);

   BOOST_CHECK_EQUAL(private_key_string, test_private_key.to_string({}));
   BOOST_CHECK_EQUAL(expected_public_key_string, test_public_key.to_string({}));
   BOOST_CHECK_EQUAL(expected_public_key.to_string({}), test_public_key.to_string({}));

   fc::variant test_pubkey_variant{test_public_key};
   public_key test_public_key2 = test_pubkey_variant.as<public_key>();
   BOOST_CHECK_EQUAL(test_public_key.to_string({}), test_public_key2.to_string({}));

   fc::variant test_privkey_variant{test_private_key};
   private_key test_private_key2 = test_privkey_variant.as<private_key>();
   BOOST_CHECK_EQUAL(test_private_key.to_string({}), test_private_key2.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_k1_alt) try {
   auto private_key_string = std::string("PVT_K1_2Nb6TgdiEJopY3dCFYhrA46NzXC3DSWzznes1Dc71oWF29tJTt");
   auto expected_public_key_string = std::string("PUB_K1_8mycTeevEWPgQhjMM9QcLyGmpc93pLQrhD9hJVmMiAP9WH6jd8");
   auto test_private_key = private_key::from_string(private_key_string);
   auto test_public_key = test_private_key.get_public_key();
   auto expected_public_key = public_key::from_string(expected_public_key_string);

   // to_string generates legacy format by default
   BOOST_CHECK_EQUAL("5KBsg98ingso5YRuESzbwCoDbbM7FMJbiorS6BGMLtf9QgL2bS9", test_private_key.to_string({}));
   BOOST_CHECK_EQUAL("SYS8mycTeevEWPgQhjMM9QcLyGmpc93pLQrhD9hJVmMiAP9WyPhdD", test_public_key.to_string({}));
   BOOST_CHECK_EQUAL(expected_public_key_string, test_public_key.to_string({}, true));
   BOOST_CHECK_EQUAL(expected_public_key.to_string({}), test_public_key.to_string({}));
   BOOST_CHECK_EQUAL(expected_public_key.to_string({}, true), test_public_key.to_string({}, true));
   BOOST_CHECK_EQUAL(private_key_string, test_private_key.to_string({}, true));

   fc::variant test_pubkey_variant{test_public_key};
   public_key test_public_key2 = test_pubkey_variant.as<public_key>();
   BOOST_CHECK_EQUAL(test_public_key.to_string({}, true), test_public_key2.to_string({}, true));

   fc::variant test_privkey_variant{test_private_key};
   private_key test_private_key2 = test_privkey_variant.as<private_key>();
   BOOST_CHECK_EQUAL(test_private_key.to_string({}, true), test_private_key2.to_string({}, true));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_r1) try {
   auto private_key_string = std::string("PVT_R1_iyQmnyPEGvFd8uffnk152WC2WryBjgTrg22fXQryuGL9mU6qW");
   auto expected_public_key_string = std::string("PUB_R1_6EPHFSKVYHBjQgxVGQPrwCxTg7BbZ69H9i4gztN9deKTEXYne4");
   auto test_private_key = private_key::from_string(private_key_string);
   auto test_public_key = test_private_key.get_public_key();
   auto expected_public_key = public_key::from_string(expected_public_key_string);

   BOOST_CHECK_EQUAL(private_key_string, test_private_key.to_string({}));
   BOOST_CHECK_EQUAL(expected_public_key_string, test_public_key.to_string({}));
   BOOST_CHECK_EQUAL(expected_public_key.to_string({}), test_public_key.to_string({}));
   // always includes prefix
   BOOST_CHECK_EQUAL(private_key_string, test_private_key.to_string({}, true));
   BOOST_CHECK_EQUAL(expected_public_key_string, test_public_key.to_string({}, true));
   BOOST_CHECK_EQUAL(expected_public_key.to_string({}), test_public_key.to_string({}, true));

   fc::variant test_pubkey_variant{test_public_key};
   public_key test_public_key2 = test_pubkey_variant.as<public_key>();
   BOOST_CHECK_EQUAL(test_public_key.to_string({}), test_public_key2.to_string({}));

   fc::variant test_privkey_variant{test_private_key};
   private_key test_private_key2 = test_privkey_variant.as<private_key>();
   BOOST_CHECK_EQUAL(test_private_key.to_string({}), test_private_key2.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_k1_recovery) try {
   auto payload = "Test Cases";
   auto digest = sha256::hash(payload, const_strlen(payload));
   auto key = private_key::generate();
   auto pub = key.get_public_key();
   auto sig = key.sign(digest);

   auto recovered_pub = public_key::recover(sig, digest);

   BOOST_CHECK_EQUAL(recovered_pub.to_string({}), pub.to_string({}));
   BOOST_CHECK_EQUAL(sig.to_string({}), fc::crypto::signature::from_string(sig.to_string({})).to_string({}));
   BOOST_CHECK_EQUAL(sig.to_string({}, true), fc::crypto::signature::from_string(sig.to_string({}, true)).to_string({}, true));

   fc::variant sig_variant{sig};
   signature sig2 = sig_variant.as<signature>();
   BOOST_CHECK_EQUAL(sig.to_string({}), sig2.to_string({}));
   BOOST_CHECK_EQUAL(sig.to_string({}, true), sig2.to_string({}, true));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_r1_recovery) try {
   auto payload = "Test Cases";
   auto digest = sha256::hash(payload, const_strlen(payload));
   auto key = private_key::generate(private_key::key_type::r1);
   auto pub = key.get_public_key();
   auto sig = key.sign(digest);

   auto recovered_pub = public_key::recover(sig, digest);

   BOOST_CHECK_EQUAL(recovered_pub.to_string({}), pub.to_string({}));
   BOOST_CHECK_EQUAL(sig.to_string({}), fc::crypto::signature::from_string(sig.to_string({})).to_string({}));
   BOOST_CHECK_EQUAL(sig.to_string({}, true), fc::crypto::signature::from_string(sig.to_string({}, true)).to_string({}, true));

   fc::variant sig_variant{sig};
   signature sig2 = sig_variant.as<signature>();
   BOOST_CHECK_EQUAL(sig.to_string({}), sig2.to_string({}));
   BOOST_CHECK_EQUAL(sig.to_string({}, true), sig2.to_string({}, true));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_k1_recyle) try {
   auto key = private_key::generate();
   auto pub = key.get_public_key();
   auto pub_str = pub.to_string({});
   auto recycled_pub = public_key::from_string(pub_str);

   BOOST_CHECK_EQUAL(pub.to_string({}), recycled_pub.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_r1_recyle) try {
   auto key = private_key::generate(private_key::key_type::r1);
   auto pub = key.get_public_key();
   auto pub_str = pub.to_string({});
   auto recycled_pub = public_key::from_string(pub_str);

   BOOST_CHECK_EQUAL(pub.to_string({}), recycled_pub.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_public_key_valid_never_throws) try {
   // valid() is a predicate, and callers use it as one -- the legacy producer schedule format
   // asserts on it. R1 answers by decoding the point, and the r1::public_key constructor RAISES
   // when the point does not decode, so the shim has to absorb that rather than propagate it.
   r1::public_key_data undecodable{};
   undecodable[0] = 0x02;                                          // compressed point prefix
   std::fill(undecodable.begin() + 1, undecodable.end(), '\xff');  // x above the field prime

   public_key bad_r1{public_key::storage_type{std::in_place_index<1>, r1::public_key_shim{undecodable}}};
   BOOST_CHECK_NO_THROW(bad_r1.valid());
   BOOST_CHECK(!bad_r1.valid());

   // All-zero is rejected on both curves. This is the shape a producer that registered without
   // setting a signing key ends up holding.
   BOOST_CHECK(!public_key{}.valid()); // default storage is a zero K1 key
   public_key zero_r1{public_key::storage_type{std::in_place_index<1>, r1::public_key_shim{}}};
   BOOST_CHECK(!zero_r1.valid());

   // Real keys of both types are valid.
   BOOST_CHECK(private_key::generate().get_public_key().valid());
   BOOST_CHECK(private_key::generate(private_key::key_type::r1).get_public_key().valid());

   // K1 validity is ONLY an all-zero test: ecc::public_key's public_key_data constructor copies
   // without decoding, so the same bytes R1 rejects pass here. Asserted so the asymmetry is
   // recorded rather than rediscovered as a bug.
   public_key bad_k1{public_key::storage_type{std::in_place_index<0>, ecc::public_key_shim{undecodable}}};
   BOOST_CHECK(bad_k1.valid());
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_em) try {
   auto key = fc::crypto::private_key::generate(private_key::key_type::em);
   auto pub = key.get_public_key();
   auto priv_str = key.to_string({});
   auto pub_str = pub.to_string({});

   auto recycled_priv = fc::crypto::private_key::from_string(priv_str, private_key::key_type::em);
   auto recycled_pub = recycled_priv.get_public_key();
   auto pub_key = fc::crypto::public_key::from_string(pub_str, public_key::key_type::em);

   BOOST_CHECK_EQUAL(priv_str, recycled_priv.to_string({}));
   BOOST_CHECK_EQUAL(pub_str, recycled_pub.to_string({}));
   BOOST_CHECK_EQUAL(pub_str, pub_key.to_string({}));
   BOOST_TEST(pub.to_string({}).starts_with("0x"));
   BOOST_TEST(key.to_string({}).starts_with("0x"));

   fc::variant test_pubkey_variant{pub};
   public_key test_public_key2 = test_pubkey_variant.as<public_key>();
   BOOST_CHECK_EQUAL(pub.to_string({}), test_public_key2.to_string({}));

   fc::variant test_privkey_variant{key};
   private_key test_private_key2 = test_privkey_variant.as<private_key>();
   BOOST_CHECK_EQUAL(key.to_string({}), test_private_key2.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_em_alt) try {
   auto key = fc::crypto::private_key::generate(private_key::key_type::em);
   auto pub = key.get_public_key();
   auto priv_str = key.to_string({}, true);
   auto pub_str = pub.to_string({}, true);

   auto recycled_priv = fc::crypto::private_key::from_string(priv_str);
   auto recycled_pub = recycled_priv.get_public_key();
   auto pub_key = fc::crypto::public_key::from_string(pub_str);

   BOOST_CHECK_EQUAL(priv_str, recycled_priv.to_string({}, true));
   BOOST_CHECK_EQUAL(pub_str, recycled_pub.to_string({}, true));
   BOOST_CHECK_EQUAL(pub_str, pub_key.to_string({}, true));
   BOOST_TEST(pub.to_string({}, true).starts_with("PUB_EM_"));
   BOOST_TEST(key.to_string({}, true).starts_with("PVT_EM_"));

   fc::variant test_pubkey_variant{pub};
   public_key test_public_key2 = test_pubkey_variant.as<public_key>();
   BOOST_CHECK_EQUAL(pub.to_string({}, true), test_public_key2.to_string({}, true));

   fc::variant test_privkey_variant{key};
   private_key test_private_key2 = test_privkey_variant.as<private_key>();
   BOOST_CHECK_EQUAL(key.to_string({}, true), test_private_key2.to_string({}, true));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_em_compressed_prefix_roundtrip) try {
   // Parsing a compressed (33-byte) secp256k1 public key from hex must preserve
   // the SEC1 prefix byte (0x02 = even y, 0x03 = odd y). Normalizing 0x03 to
   // 0x02 silently flips to the wrong curve point and breaks Ethereum address
   // derivation / signature verification for roughly half of all keys.
   bool saw_02 = false;
   bool saw_03 = false;
   for (int i = 0; i < 80 && (!saw_02 || !saw_03); ++i) {
      auto priv = private_key::generate(private_key::key_type::em);
      auto pub  = priv.get_public_key();
      const auto& compressed = pub.get<em::public_key_shim>()._data;
      const uint8_t prefix = static_cast<uint8_t>(compressed[0]);
      BOOST_TEST((prefix == 0x02 || prefix == 0x03));

      const std::string compressed_hex = fc::to_hex(compressed, true); // "0x" + 66 hex chars
      BOOST_CHECK_EQUAL(compressed_hex.size(), 68u);

      auto parsed = public_key::from_string(compressed_hex, public_key::key_type::em);
      const auto& parsed_bytes = parsed.get<em::public_key_shim>()._data;

      BOOST_CHECK_EQUAL(static_cast<unsigned>(static_cast<uint8_t>(parsed_bytes[0])),
                        static_cast<unsigned>(prefix));
      BOOST_CHECK(std::equal(compressed.begin(), compressed.end(), parsed_bytes.begin()));

      if (prefix == 0x02) saw_02 = true;
      if (prefix == 0x03) saw_03 = true;
   }
   BOOST_CHECK_MESSAGE(saw_02, "did not sample any 0x02-prefix EM key in 80 iterations");
   BOOST_CHECK_MESSAGE(saw_03, "did not sample any 0x03-prefix EM key in 80 iterations");
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_em_rejects_bare_x_hex) try {
   // Bare 32-byte x-coordinate (64 hex chars) does not carry y-parity and
   // cannot identify a unique curve point, so it must be rejected rather
   // than silently defaulted to even y.
   auto priv = private_key::generate(private_key::key_type::em);
   auto pub  = priv.get_public_key();
   const auto& compressed = pub.get<em::public_key_shim>()._data;
   const std::string bare_x_hex =
      std::string("0x") + fc::to_hex(compressed.data() + 1, compressed.size() - 1);
   BOOST_CHECK_EQUAL(bare_x_hex.size(), 66u); // "0x" + 64 hex chars

   BOOST_CHECK_THROW(public_key::from_string(bare_x_hex, public_key::key_type::em),
                     fc::exception);
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_em_recovery_of_trx) try {
   auto        payload    = "Test Cases";
   auto        digest_raw = fc::sha256::hash(payload); // pretend payload is a transaction
   auto        key     = fc::crypto::private_key::generate(private_key::key_type::em);
   auto        pub     = key.get_public_key();
   auto        sig     = key.sign(digest_raw);
   std::string sig_str = sig.to_string({});
   BOOST_TEST(fc::em::public_key::is_canonical(sig.get<em::signature_shim>()._data));

   auto recovered_pub = public_key(em::public_key_shim(sig.get<em::signature_shim>().recover(digest_raw)));

   BOOST_CHECK_EQUAL(recovered_pub.to_string({}), pub.to_string({}));
   BOOST_CHECK_EQUAL(sig_str, fc::crypto::signature::from_string(sig_str, fc::crypto::signature::sig_type::em).to_string({}));
   auto alt_sig_str = sig.to_string({}, true);
   BOOST_TEST(alt_sig_str.starts_with("SIG_EM_"));
   BOOST_CHECK_EQUAL(alt_sig_str, fc::crypto::signature::from_string(alt_sig_str).to_string({}, true));

   fc::variant sig_variant{sig};
   signature sig2 = sig_variant.as<signature>();
   BOOST_CHECK_EQUAL(sig.to_string({}), sig2.to_string({}));
   BOOST_CHECK_EQUAL(sig.to_string({}, true), sig2.to_string({}, true));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_em_recovery_of_eth) try {
   auto        payload    = "Test Cases";
   auto        digest_raw = ethereum::hash_message(ethereum::to_uint8_span(payload)); // pretend payload is an eth transaction (not EIP-191)
   auto        key     = fc::crypto::private_key::generate(private_key::key_type::em);
   auto        pub     = key.get_public_key();
   auto        sig     = signature(signature::storage_type(key.get<em::private_key_shim>().sign_keccak256(digest_raw)));
   std::string sig_str = sig.to_string({});
   BOOST_TEST(fc::em::public_key::is_canonical(sig.get<em::signature_shim>()._data));

   auto recovered_pub = public_key(em::public_key_shim(sig.get<em::signature_shim>().recover_eth(digest_raw)));

   BOOST_CHECK_EQUAL(recovered_pub.to_string({}), pub.to_string({}));
   BOOST_CHECK_EQUAL(sig_str, fc::crypto::signature::from_string(sig_str, fc::crypto::signature::sig_type::em).to_string({}));
   auto alt_sig_str = sig.to_string({}, true);
   BOOST_TEST(alt_sig_str.starts_with("SIG_EM_"));
   BOOST_CHECK_EQUAL(alt_sig_str, fc::crypto::signature::from_string(alt_sig_str).to_string({}, true));

   fc::variant sig_variant{sig};
   signature sig2 = sig_variant.as<signature>();
   BOOST_CHECK_EQUAL(sig.to_string({}), sig2.to_string({}));
   BOOST_CHECK_EQUAL(sig.to_string({}, true), sig2.to_string({}, true));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_em_is_canonical) try {
   fc::sha256 msg = fc::sha256::hash(std::string("hello canonical world"));

   // Generate a private key
   auto priv = fc::crypto::private_key::generate(private_key::key_type::em);
   auto sig = priv.sign(msg);

   // Force S > n/2 to simulate a non-canonical signature
   signature non_canonical = sig;
   const_cast<em::compact_signature*>(&non_canonical.get<em::signature_shim>()._data)->at(32) ^= 0x80;  // flip highest bit of S to make it > n/2 artificially

   BOOST_TEST(em::public_key::is_canonical(sig.get<em::signature_shim>()._data));
   BOOST_TEST(!em::public_key::is_canonical(non_canonical.get<em::signature_shim>()._data));
} FC_LOG_AND_RETHROW();

namespace {
/// Header byte of a K1 compact signature by a compressed key less that of one by an uncompressed key
constexpr unsigned char k1_compressed_header_offset = 4;
/// Offsets of r and s in a K1 compact signature: the header byte, then r, then s
constexpr size_t k1_r_offset = 1;
constexpr size_t k1_s_offset = 33;
/// Size of r and of s
constexpr size_t k1_scalar_size = 32;
/// Number of digests test_k1_is_canonical signs
constexpr int k1_canonical_digests = 16;

/// @return the high-S form of the canonical K1 signature sig, which recovers the same key: s negated modulo the curve
///         order, which flips the parity of the recovery id
ecc::compact_signature k1_high_s_form(ecc::compact_signature sig) {
   static secp256k1_context* const ctx = secp256k1_context_create(SECP256K1_CONTEXT_NONE);
   // s is a scalar below the curve order, which secret key negation takes to the curve order less s
   BOOST_REQUIRE(secp256k1_ec_seckey_negate(ctx, sig.data() + k1_s_offset));
   sig[0] = ecc::compact_signature_compressed_header + ((sig[0] - ecc::compact_signature_compressed_header) ^ 1);
   return sig;
}
} // namespace

BOOST_AUTO_TEST_CASE(test_k1_is_canonical) try {
   const private_key key = private_key::from_string("5KQwrPbwdL6PhXujxW37FSSQZ1JiwsST4cqQzDeyXtP79zkvFD3");
   // headers below every compact signature header, and the first above those of a compressed key
   const std::array<unsigned char, 3> bad_headers{
      0, ecc::compact_signature_compressed_header - k1_compressed_header_offset - 1,
      ecc::compact_signature_compressed_header + ecc::compact_signature_recovery_ids };

   for (int n = 0; n < k1_canonical_digests; ++n) {
      const sha256 digest = sha256::hash("k1 canonical form " + std::to_string(n));
      const ecc::compact_signature sig = key.sign(digest).get<ecc::signature_shim>()._data;
      const ecc::public_key expected = ecc::public_key::recover(sig, digest);
      BOOST_TEST(ecc::public_key::is_canonical(sig));

      // the other forms of the signature recover the same key, and are not canonical
      const ecc::compact_signature high_s = k1_high_s_form(sig);
      BOOST_TEST((ecc::public_key::recover(high_s, digest) == expected));
      BOOST_TEST(!ecc::public_key::is_canonical(high_s));

      ecc::compact_signature uncompressed = sig;
      uncompressed[0] -= k1_compressed_header_offset;
      BOOST_TEST((ecc::public_key::recover(uncompressed, digest) == expected));
      BOOST_TEST(!ecc::public_key::is_canonical(uncompressed));

      for (const unsigned char header : bad_headers) {
         ecc::compact_signature bad_header = sig;
         bad_header[0] = header;
         BOOST_TEST(!ecc::public_key::is_canonical(bad_header));
      }

      // r or s not below the curve order
      for (const size_t offset : { k1_r_offset, k1_s_offset }) {
         ecc::compact_signature overflow = sig;
         std::fill_n(overflow.begin() + offset, k1_scalar_size, 0xff);
         BOOST_TEST(!ecc::public_key::is_canonical(overflow));
      }
   }
} FC_LOG_AND_RETHROW();

namespace {
/// The key types whose signatures are ECDSA with a recovery id.
constexpr std::array ecdsa_key_types{private_key::key_type::k1, private_key::key_type::r1, private_key::key_type::em};
} // namespace

// Recovery takes either s: n - s with the other recovery id recovers the same key.
BOOST_AUTO_TEST_CASE(test_high_s_recovers_the_signing_key) try {
   const sha256 digest = sha256::hash(std::string("high s"));
   for (const private_key::key_type type : ecdsa_key_types) {
      BOOST_TEST_CONTEXT(magic_enum::enum_name(type)) {
         const private_key key = private_key::generate(type);
         const signature sig = key.sign(digest);
         const std::vector<char> packed = fc::raw::pack(sig);
         const std::vector<char> high_s = ecdsa_forms::high_s_form(packed, sig.type());

         // signing writes the low s, so n - s is the high one
         BOOST_TEST((ecdsa_forms::get(high_s, sig.type(), ecdsa_forms::part::s) >
                     ecdsa_forms::get(packed, sig.type(), ecdsa_forms::part::s)));
         BOOST_TEST((public_key::recover(fc::raw::unpack<signature>(high_s), digest) == key.get_public_key()));
      }
   }
} FC_LOG_AND_RETHROW();

// Recovery takes r and s in [1, n-1] only. libsecp256k1 checks K1 and EM signatures.
BOOST_AUTO_TEST_CASE(test_signature_scalar_range) try {
   using ecdsa_forms::part;
   using ecdsa_forms::scalar;
   const sha256 digest = sha256::hash(std::string("scalar range"));
   for (const private_key::key_type type : ecdsa_key_types) {
      BOOST_TEST_CONTEXT(magic_enum::enum_name(type)) {
         const signature sig = private_key::generate(type).sign(digest);
         const signature::sig_type signature_type = sig.type();
         const std::vector<char> packed = fc::raw::pack(sig);
         const scalar& order = ecdsa_forms::order_of(signature_type);
         const scalar one = ecdsa_forms::small_scalar(1);

         for (const part which : {part::r, part::s}) {
            BOOST_TEST_CONTEXT(magic_enum::enum_name(which)) {
               for (const scalar& outside : {scalar{}, order}) {
                  const std::string error =
                     ecdsa_forms::recovery_error(ecdsa_forms::with(packed, signature_type, which, outside), digest);
                  BOOST_TEST(!error.empty());
                  if (signature_type == signature::sig_type::r1)
                     BOOST_TEST(error.find(ecdsa_forms::range_error) != std::string::npos);
               }
               for (const scalar& inside : {one, ecdsa_forms::subtract(order, one)}) {
                  const std::string error =
                     ecdsa_forms::recovery_error(ecdsa_forms::with(packed, signature_type, which, inside), digest);
                  BOOST_TEST(error.find(ecdsa_forms::range_error) == std::string::npos);
                  // any s recovers some key; an r recovers one only when it is the x of a curve point, as 1 is on
                  // secp256k1 (K1, EM) but not on P-256 (R1)
                  if (which == part::s || (inside == one && signature_type != signature::sig_type::r1))
                     BOOST_TEST(error.empty());
               }
            }
         }
      }
   }
} FC_LOG_AND_RETHROW();

// public_key::operator< must order key bytes UNSIGNED (it routes through
// less_comparator -> std::memcmp). authority validate() relies on this exact
// ordering, and CDT-side contract code sorts keys with the same semantics, so a
// regression to signed-char comparison here would silently disagree with the
// contract for any key byte >= 0x80 and make valid authorities look unsorted.
// Two EM keys (same variant index) differing first at a high-bit byte pin it.
BOOST_AUTO_TEST_CASE(test_em_ordering_is_unsigned) try {
   auto make_em = [](unsigned char second_byte) {
      std::array<char, 33> d{};
      d[0] = static_cast<char>(0x02);          // compressed-point prefix
      d[1] = static_cast<char>(second_byte);   // first differing byte
      return public_key(em::public_key_shim(d));
   };
   const auto k_hi = make_em(0x80);  // 128 unsigned, -128 if compared as signed char
   const auto k_lo = make_em(0x01);  //   1 unsigned,    1 signed

   // memcmp orders 0x80 (128) after 0x01 (1); signed char would invert both.
   BOOST_TEST(  (k_lo < k_hi) );
   BOOST_TEST( !(k_hi < k_lo) );
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_ed_pub_str) try {
   auto pub_str = "5oNDL3swdJJF1g9DzJiZ4ynHXgszjAEpUkxVYejchzrY";
   auto pub_key = fc::crypto::public_key::from_string(pub_str, public_key::key_type::ed);
   BOOST_CHECK_EQUAL(pub_str, pub_key.to_string({}));
   BOOST_TEST(pub_key.to_string({}, true).starts_with("PUB_ED_"));
   BOOST_TEST(pub_key.to_string({}, true).ends_with(pub_str));
   auto pub_key2 = fc::crypto::public_key::from_string(pub_key.to_string({}, true));
   BOOST_CHECK_EQUAL(pub_key.to_string({}), pub_key2.to_string({}));
   fc::variant test_pubkey_variant{pub_key};
   public_key test_public_key2 = test_pubkey_variant.as<public_key>();
   BOOST_CHECK_EQUAL(pub_key.to_string({}), test_public_key2.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_ed_priv_str) try {
   auto priv_str = "4YFq9y5f5hi77Bq8kDCE6VgqoAqKGSQN87yW9YeGybpNfqKUG4WxnwhboHGUeXjY7g8262mhL1kCCM9yy8uGvdj7";
   auto priv_key = fc::crypto::private_key::from_string(priv_str, private_key::key_type::ed);
   BOOST_CHECK_EQUAL(priv_str, priv_key.to_string({}));
   BOOST_TEST(priv_key.to_string({}, true).starts_with("PVT_ED_"));
   BOOST_TEST(priv_key.to_string({}, true).ends_with(priv_str));
   auto priv_key2 = fc::crypto::private_key::from_string(priv_key.to_string({}, true));
   BOOST_CHECK_EQUAL(priv_key.to_string({}), priv_key2.to_string({}));
   fc::variant test_privkey_variant{priv_key};
   private_key test_private_key2 = test_privkey_variant.as<private_key>();
   BOOST_CHECK_EQUAL(priv_key.to_string({}), test_private_key2.to_string({}));
} FC_LOG_AND_RETHROW();

namespace {

/// Fixed vectors shared with clio's tests (tests/clio_em_key_test.py, tests/clio_system_createlink_test.py) and
/// @wireio/sdk-core's PrivateKey tests, so libfc and sdk-core write and read one private key string form.
/// EM is the EIP-155 example secret 0x46 * 32; ED is the ed25519 seed 0x01..0x20.
constexpr std::string_view em_private_vector =
   "PVT_EM_0x4646464646464646464646464646464646464646464646464646464646464646";
constexpr std::string_view em_public_vector =
   "PUB_EM_044bc2a31265153f07e70e0bab08724e6b85e217f8cd628ceb62974247bb493382"
   "ce28cab79ad7119ee1ad3ebcdb98a16805211530ecc6cfefa1b88e6dff99232a";
constexpr std::string_view ed_private_vector =
   "PVT_ED_2Ana1pUpv2ZbMVkwF5FXapYeBEjdxDatLn7nvJkhgTSdZd8hbDHTd21as7EAsg7ypityqfsw2pMQKJcVDVcAEsd";
constexpr std::string_view ed_public_vector   = "PUB_ED_9C6hybhQ6Aycep9jaUnP6uL9ZYvDjUp1aSkFWPUFJtpj";
constexpr std::string_view em_prefix          = "PVT_EM_";
constexpr std::string_view hex_prefix         = "0x";
constexpr uint8_t          ed_first_seed_byte = 1;

} // namespace

BOOST_AUTO_TEST_CASE(test_em_priv_str_vector) try {
   const auto key = private_key::from_string(std::string{em_private_vector});
   BOOST_CHECK(key.type() == private_key::key_type::em);
   BOOST_CHECK_EQUAL(key.to_string({}, true), em_private_vector);
   BOOST_CHECK_EQUAL(key.get_public_key().to_string({}, true), em_public_vector);

   // The payload is the 0x hex secret, which also parses bare, with or without the 0x.
   const auto native = key.to_string({});
   BOOST_CHECK_EQUAL(std::string{em_prefix} + native, em_private_vector);
   BOOST_CHECK(private_key::from_string(native, private_key::key_type::em) == key);
   BOOST_CHECK(private_key::from_string(std::string{em_prefix} + native.substr(hex_prefix.size())) == key);
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_ed_priv_str_vector) try {
   const auto key = private_key::from_string(std::string{ed_private_vector});
   BOOST_CHECK(key.type() == private_key::key_type::ed);
   BOOST_CHECK_EQUAL(key.to_string({}, true), ed_private_vector);
   BOOST_CHECK_EQUAL(key.get_public_key().to_string({}, true), ed_public_vector);

   // The payload is base58 of the 64-byte secret key: the seed, then the public key.
   std::array<uint8_t, crypto_sign_SEEDBYTES> seed{};
   std::iota(seed.begin(), seed.end(), ed_first_seed_byte);
   const auto& secret = key.get<ed::private_key_shim>()._data;
   BOOST_TEST(std::equal(seed.begin(), seed.end(), secret.begin()));
   BOOST_CHECK(private_key::from_string(key.to_string({}), private_key::key_type::ed) == key);
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_ed_sig_str) try {
   // Generate a real 96-byte ED25519 signature (64 sig + 32 embedded pubkey)
   auto priv = fc::crypto::private_key::generate(private_key::key_type::ed);
   auto digest = fc::sha256::hash(std::string("test_ed_sig_str"));
   auto sig = priv.sign(digest);
   auto sig_str = sig.to_string({});
   BOOST_TEST(!sig_str.empty());
   // Roundtrip: base58 -> signature -> base58
   auto sig_rt = fc::crypto::signature::from_string(sig_str, signature::sig_type::ed);
   BOOST_CHECK_EQUAL(sig_str, sig_rt.to_string({}));
   // Prefixed form
   BOOST_TEST(sig.to_string({}, true).starts_with("SIG_ED_"));
   BOOST_TEST(sig.to_string({}, true).ends_with(sig_str));
   auto sig2 = fc::crypto::signature::from_string(sig.to_string({}, true));
   BOOST_CHECK_EQUAL(sig.to_string({}), sig2.to_string({}));
   // Variant roundtrip
   fc::variant test_sig_variant{sig};
   signature test_sig2 = test_sig_variant.as<signature>();
   BOOST_CHECK_EQUAL(sig.to_string({}), test_sig2.to_string({}));
} FC_LOG_AND_RETHROW();

// --- ed25519 recovery KAT: public_key::recover is the single verification path shared by
// transaction authorization, the recover_key intrinsic, and the assert_recover_key intrinsic.
// Pins that (a) recover returns the signer's embedded pub, (b) the payload actually signed is
// the HEX-ENCODED digest (Phantom-wallet compatibility -- see ed::private_key_shim::sign_sha256),
// not the raw 32 digest bytes, and (c) recovery against a different digest throws rather than
// returning a key. A host-side ed verify that disagrees on (b) -- as assert_recover_key once
// did by verifying over the raw bytes -- rejects every signature this path accepts.
BOOST_AUTO_TEST_CASE(test_ed_recovery) try {
   auto priv = private_key::generate(private_key::key_type::ed);
   auto pub = priv.get_public_key();
   auto digest = sha256::hash(std::string("wire ed recovery payload"));
   auto sig = priv.sign(digest);

   // (a) full-path recovery agrees with the signer's public key
   auto recovered = public_key::recover(sig, digest);
   BOOST_CHECK_EQUAL(recovered.to_string({}), pub.to_string({}));

   // (b) the signed payload is the hex-encoded digest, not the raw digest bytes
   auto& ed_sig = sig.get<ed::signature_shim>();
   auto& ed_pub = pub.get<ed::public_key_shim>();
   const std::string hex = fc::to_hex(digest.data(), digest.data_size());
   BOOST_TEST( ed_sig.verify_solana(reinterpret_cast<const uint8_t*>(hex.data()), hex.size(), ed_pub));
   BOOST_TEST(!ed_sig.verify_solana(reinterpret_cast<const uint8_t*>(digest.data()), digest.data_size(), ed_pub));

   // (c) a mismatched digest must not recover
   auto wrong_digest = sha256::hash(std::string("some other payload"));
   BOOST_CHECK_THROW(public_key::recover(sig, wrong_digest), fc::exception);
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_bls_pub_str) try {
   auto pub_str = "PUB_BLS_no1gZTuy-0iL_FVrc6q4ow5KtTtdv6ZQ3Cq73Jwl32qRNC9AEQaWsESaoN4Y9NAVRmRGnbEekzgo6YlwbztPeoWhWzvHiOALTFKegRXlRxVbM4naOg33cZOSdS25i_MXywteRA";
   auto pub_key = fc::crypto::public_key::from_string(pub_str, public_key::key_type::bls);
   BOOST_CHECK_EQUAL(pub_str, pub_key.to_string({}));
   BOOST_TEST(pub_key.to_string({}, true).starts_with("PUB_BLS_"));
   BOOST_TEST(pub_key.to_string({}, true).ends_with(pub_str));
   auto pub_key2 = fc::crypto::public_key::from_string(pub_key.to_string({}, true));
   BOOST_CHECK_EQUAL(pub_key.to_string({}), pub_key2.to_string({}));
   fc::variant test_pubkey_variant{pub_key};
   public_key test_public_key2 = test_pubkey_variant.as<public_key>();
   BOOST_CHECK_EQUAL(pub_key.to_string({}), test_public_key2.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_bls_priv_str) try {
   auto priv_str = "PVT_BLS_y_iMu9QYlZXK_Cdb-NEfSOQfJeWzm1-f-7p6V5MsiwsL1SQr";
   auto priv_key = fc::crypto::private_key::from_string(priv_str, private_key::key_type::bls);
   BOOST_CHECK_EQUAL(priv_str, priv_key.to_string({}));
   BOOST_TEST(priv_key.to_string({}, true).starts_with("PVT_BLS_"));
   BOOST_TEST(priv_key.to_string({}, true).ends_with(priv_str));
   auto priv_key2 = fc::crypto::private_key::from_string(priv_key.to_string({}, true));
   BOOST_CHECK_EQUAL(priv_key.to_string({}), priv_key2.to_string({}));
   fc::variant test_privkey_variant{priv_key};
   private_key test_private_key2 = test_privkey_variant.as<private_key>();
   BOOST_CHECK_EQUAL(priv_key.to_string({}), test_private_key2.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_bls_sig_str) try {
   auto sig_str = "SIG_BLS_Mo64VWr_Wxg6E1Tfsh0X_gTlBRce4P8qezw7-ylE6ydXDTzlzd8tmrKUMIEIN8YD2D0C68Fs0KrNuV_NVCDKn_lhnYuO6-X0WnwX6eIcQRdESO106gyTe-HPg13kAgUAV4sWdsR7ZNyEPft48-KWoTyyhpnhI0RPoy9ddooXob2jUAvICmQwwPpu_fTuJo8OQ02rBQdgux6jEw9b9TkVZCTrL3kznQvhbrbQxjhv3L-IPx6tthhiRKxgYKM8vFoF4aO-QQ";
   auto sig = fc::crypto::signature::from_string(sig_str, signature::sig_type::bls);
   BOOST_CHECK_EQUAL(sig_str, sig.to_string({}));
   BOOST_TEST(sig.to_string({}, true).starts_with("SIG_BLS_"));
   BOOST_TEST(sig.to_string({}, true).ends_with(sig_str));
   auto sig2 = fc::crypto::signature::from_string(sig.to_string({}, true));
   BOOST_CHECK_EQUAL(sig.to_string({}), sig2.to_string({}));
   fc::variant test_sig_variant{sig};
   signature test_sig2 = test_sig_variant.as<signature>();
   BOOST_CHECK_EQUAL(sig.to_string({}), test_sig2.to_string({}));
} FC_LOG_AND_RETHROW();

// --- sign_eth (shim-level): recovery round-trip with multiple messages ---
BOOST_AUTO_TEST_CASE(test_bls_absent_payload_is_rejected) try {
   // The BLS shims reflect their shared_ptr, and fc packs a presence flag ahead of it, so a false
   // flag unpacks to a null pointer that valid(), to_string() and serialize() all dereference.
   // Deserialization has to reject it: these bytes reach the node from any peer-supplied
   // signature, and a null dereference terminates the process rather than raising.
   const auto unpack_absent = [](uint8_t variant_index, auto& out) {
      const std::vector<char> bytes{static_cast<char>(variant_index), 0}; // alternative, presence = false
      fc::datastream<const char*> ds(bytes.data(), bytes.size());
      fc::raw::unpack(ds, out);
   };

   public_key key;
   BOOST_CHECK_THROW(unpack_absent(static_cast<uint8_t>(public_key::key_type::bls), key), fc::exception);

   signature sig;
   BOOST_CHECK_THROW(unpack_absent(static_cast<uint8_t>(signature::sig_type::bls), sig), fc::exception);

   // A present payload still round-trips, so the guard does not reject real BLS material.
   const auto real = public_key::from_string(
      "PUB_BLS_sGOyYNtpmmjfsNbQaiGJrPxeSg9sdx0nRtfhI_KnWoACXLL53FIf1HjpcN8wX0cYQyOE60NLSI9iPY8mIlT4GkiFMT3ez7j2IbBBzR0D1MthC0B_fYlgYWwjcbqCOowSaH48KA");
   const auto packed = fc::raw::pack(real);
   fc::datastream<const char*> ds(packed.data(), packed.size());
   public_key round_tripped;
   BOOST_CHECK_NO_THROW(fc::raw::unpack(ds, round_tripped));
   BOOST_CHECK_EQUAL(real.to_string({}), round_tripped.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_bls_small_order_point_is_rejected) try {
   // Affine (0, 2): y^2 = 4 = x^3 + 4, so it is canonical and on the curve, and it is not the
   // identity. Its order is 3 -- the tangent at (0, y) has slope 3x^2/2y = 0, so 2P = -P and
   // 3P = O -- and 3 is coprime to r, so e(P, Q) = 1 for every G2 point Q. A proof of possession
   // therefore cannot reject it, and it would carry finality weight anyone could cast. Only a
   // subgroup test catches it.
   fc::crypto::bls::public_key_data small_order{};
   small_order[48] = 2;   // x = 0, y = 2, affine little-endian

   BOOST_CHECK_EXCEPTION(fc::crypto::bls::public_key{small_order}, fc::exception,
                         [](const fc::exception& e) {
                            return e.top_message().find("r-order subgroup") != std::string::npos;
                         });
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_sign_eth_recovery_roundtrip) try {
   auto key = fc::crypto::private_key::generate(private_key::key_type::em);
   auto pub = key.get_public_key();
   auto& em_key = key.get<em::private_key_shim>();

   for (auto msg : {"hello", "world", "", "a]longer\npayload with special chars!@#$"}) {
      auto digest = ethereum::hash_message(ethereum::to_uint8_span(msg));
      auto sig = signature(signature::storage_type(em_key.sign_keccak256(digest)));

      // signature must be canonical (low-s)
      BOOST_TEST(em::public_key::is_canonical(sig.get<em::signature_shim>()._data));

      // recover via shim-level API and compare
      auto recovered = public_key(public_key::storage_type(sig.get<em::signature_shim>().recover_eth(digest)));
      BOOST_CHECK_EQUAL(recovered.to_string({}), pub.to_string({}));
   }
} FC_LOG_AND_RETHROW();

// --- sign_eth (shim-level): signing the same message twice produces the same signature (deterministic RFC-6979 nonce) ---
BOOST_AUTO_TEST_CASE(test_sign_eth_deterministic) try {
   auto key = fc::crypto::private_key::generate(private_key::key_type::em);
   auto& em_key = key.get<em::private_key_shim>();
   auto digest = ethereum::hash_message(ethereum::to_uint8_span("determinism check"));

   auto sig1 = signature(signature::storage_type(em_key.sign_keccak256(digest)));
   auto sig2 = signature(signature::storage_type(em_key.sign_keccak256(digest)));

   BOOST_CHECK_EQUAL(sig1.to_string({}), sig2.to_string({}));
} FC_LOG_AND_RETHROW();

// --- sign_solana (shim-level) + verify_solana round-trip ---
BOOST_AUTO_TEST_CASE(test_sign_solana_verify_roundtrip) try {
   auto key = fc::crypto::private_key::generate(private_key::key_type::ed);
   auto pub = key.get_public_key();
   auto& ed_key = key.get<ed::private_key_shim>();
   auto& ed_pub = pub.get<ed::public_key_shim>();

   for (auto msg : {"hello", "solana tx payload", ""}) {
      auto span = ethereum::to_uint8_span(msg);
      auto sig = ed_key.sign_raw(span.data(), span.size());
      BOOST_TEST(sig.verify_solana(span.data(), span.size(), ed_pub));
   }
} FC_LOG_AND_RETHROW();

// --- verify_solana rejects a tampered message ---
BOOST_AUTO_TEST_CASE(test_verify_solana_rejects_tampered_message) try {
   auto key = fc::crypto::private_key::generate(private_key::key_type::ed);
   auto pub = key.get_public_key();
   auto& ed_key = key.get<ed::private_key_shim>();
   auto& ed_pub = pub.get<ed::public_key_shim>();

   auto msg = ethereum::to_uint8_span("original message");
   auto sig = ed_key.sign_raw(msg.data(), msg.size());

   // Verify passes on original
   BOOST_TEST(sig.verify_solana(msg.data(), msg.size(), ed_pub));

   // Verify fails on different message
   auto bad = ethereum::to_uint8_span("tampered message");
   BOOST_TEST(!sig.verify_solana(bad.data(), bad.size(), ed_pub));
} FC_LOG_AND_RETHROW();

// --- verify_solana rejects wrong public key ---
BOOST_AUTO_TEST_CASE(test_verify_solana_rejects_wrong_key) try {
   auto key1 = fc::crypto::private_key::generate(private_key::key_type::ed);
   auto pub1 = key1.get_public_key();
   auto key2 = fc::crypto::private_key::generate(private_key::key_type::ed);
   auto pub2 = key2.get_public_key();

   auto msg = ethereum::to_uint8_span("signed by key1");
   auto sig = key1.get<ed::private_key_shim>().sign_raw(msg.data(), msg.size());

   BOOST_TEST( sig.verify_solana(msg.data(), msg.size(), pub1.get<ed::public_key_shim>()));
   BOOST_TEST(!sig.verify_solana(msg.data(), msg.size(), pub2.get<ed::public_key_shim>()));
} FC_LOG_AND_RETHROW();

// --- sign_solana (shim-level) on binary data (non-UTF8) ---
BOOST_AUTO_TEST_CASE(test_sign_solana_binary_payload) try {
   auto key = fc::crypto::private_key::generate(private_key::key_type::ed);
   auto pub = key.get_public_key();
   auto& ed_key = key.get<ed::private_key_shim>();
   auto& ed_pub = pub.get<ed::public_key_shim>();

   std::array<uint8_t, 64> binary_msg{};
   for (size_t i = 0; i < binary_msg.size(); ++i)
      binary_msg[i] = static_cast<uint8_t>(i);

   auto sig = ed_key.sign_raw(binary_msg.data(), binary_msg.size());
   BOOST_TEST(sig.verify_solana(binary_msg.data(), binary_msg.size(), ed_pub));
} FC_LOG_AND_RETHROW();

// --- Solana verify rejects non-ED key types via FC_ASSERT ---
BOOST_AUTO_TEST_CASE(test_verify_solana_rejects_non_ed_key) try {
   auto em_key = fc::crypto::private_key::generate(private_key::key_type::em);
   auto em_pub = em_key.get_public_key();

   auto ed_priv = fc::crypto::private_key::generate(private_key::key_type::ed);
   auto& ed_key = ed_priv.get<ed::private_key_shim>();
   auto msg = ethereum::to_uint8_span("test");
   auto ed_sig = ed_key.sign_raw(msg.data(), msg.size());

   // Wrap in high-level types
   auto sig = signature(signature::storage_type(ed_sig));

   // do_verify should FC_ASSERT because em_pub doesn't contain ed::public_key_shim
   using solana_traits = signer_traits<chain_kind_solana, chain_key_type_solana>;
   BOOST_CHECK_THROW(
      solana_traits::do_verify(em_pub, sig, ethereum::to_uint8_span("test")),
      fc::exception);
} FC_LOG_AND_RETHROW();

// ===========================================================================
// signer tests
// ===========================================================================

namespace {

/// Create a signature_provider_t from a private key
signature_provider_t make_provider(const private_key& key, chain_key_type_t key_type) {
   signature_provider_t p;
   p.key_type    = key_type;
   p.public_key  = key.get_public_key();
   p.private_key = key;
   p.sign        = [key](const sha256& d) { return key.sign(d); };
   return p;
}

} // anonymous namespace

BOOST_AUTO_TEST_CASE(test_eth_client_signer_sign_recover) try {
   auto key      = private_key::generate(private_key::key_type::em);
   auto pub      = key.get_public_key();
   auto provider = make_provider(key, chain_key_type_ethereum);

   eth_client_signer s(provider);

   auto payload = ethereum::to_uint8_span("eth transaction bytes");
   auto sig     = s.sign(payload);

   auto recovered = s.recover(sig, payload);
   BOOST_CHECK_EQUAL(recovered.to_string({}), pub.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_wire_eth_signer_sign_recover) try {
   auto key      = private_key::generate(private_key::key_type::em);
   auto pub      = key.get_public_key();
   auto provider = make_provider(key, chain_key_type_ethereum);

   wire_eth_signer s(provider);

   auto digest = sha256::hash("wire transaction digest");
   auto sig    = s.sign(digest);

   auto recovered = s.recover(sig, digest);
   BOOST_CHECK_EQUAL(recovered.to_string({}), pub.to_string({}));
} FC_LOG_AND_RETHROW();

// --- wire_eth_signer must produce the same signature as em::sign_sha256 (the shim-level Wire signing path) ---
BOOST_AUTO_TEST_CASE(test_wire_eth_signer_matches_sign_sha256) try {
   auto key      = private_key::generate(private_key::key_type::em);
   auto provider = make_provider(key, chain_key_type_ethereum);
   auto& em_key  = key.get<em::private_key_shim>();

   wire_eth_signer s(provider);

   for (auto msg : {"hello", "wire transaction", "deterministic signing check"}) {
      auto digest = sha256::hash(msg);

      // signer path
      auto signer_sig = s.sign(digest);

      // shim-level path (the ground truth)
      auto shim_sig = signature(signature::storage_type(em_key.sign_sha256(digest)));

      BOOST_CHECK_EQUAL(signer_sig.to_string({}), shim_sig.to_string({}));
   }
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_sol_client_signer_sign_verify) try {
   auto key      = private_key::generate(private_key::key_type::ed);
   auto pub      = key.get_public_key();
   auto provider = make_provider(key, chain_key_type_solana);

   sol_client_signer s(provider);

   auto payload = ethereum::to_uint8_span("solana transaction bytes");
   auto sig     = s.sign(payload);

   BOOST_TEST(s.verify(sig, payload));

   // Tampered message should fail
   auto bad = ethereum::to_uint8_span("tampered bytes");
   BOOST_TEST(!s.verify(sig, bad));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_sol_client_signer_signs_via_sign_raw_without_private_key) try {
   // A provider with no local key signs through `sign_raw`, as an AWS KMS Ed25519 provider does. Ed25519 is
   // deterministic, so the result must equal the local-key signature.
   const private_key               key    = private_key::generate(private_key::key_type::ed);
   const ed::private_key_shim      ed_key = key.get<ed::private_key_shim>();
   const std::span<const uint8_t>  payload = ethereum::to_uint8_span("solana transaction bytes");

   signature_provider_t remote;
   remote.key_type   = chain_key_type_solana;
   remote.public_key = key.get_public_key();
   remote.sign_raw   = [ed_key](std::span<const uint8_t> data) {
      return signature(signature::storage_type(ed_key.sign_raw(data.data(), data.size())));
   };

   const sol_client_signer s(remote);
   const signature         sig = s.sign(payload);
   BOOST_TEST(s.verify(sig, payload));
   BOOST_TEST(remote.self_verified->load());
   BOOST_CHECK_EQUAL(sig.to_string({}), sol_client_signer(make_provider(key, chain_key_type_solana)).sign(payload)
                                           .to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_sol_client_signer_rejects_sign_raw_for_another_key) try {
   const private_key              advertised = private_key::generate(private_key::key_type::ed);
   const ed::private_key_shim other =
      private_key::generate(private_key::key_type::ed).get<ed::private_key_shim>();
   const std::span<const uint8_t> payload    = ethereum::to_uint8_span("solana transaction bytes");

   signature_provider_t remote;
   remote.key_type   = chain_key_type_solana;
   remote.public_key = advertised.get_public_key();
   remote.sign_raw   = [other](std::span<const uint8_t> data) {
      return signature(signature::storage_type(other.sign_raw(data.data(), data.size())));
   };

   BOOST_CHECK_THROW(sol_client_signer(remote).sign(payload), fc::assert_exception);
   BOOST_TEST(!remote.self_verified->load());
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_sol_client_signer_requires_private_key_or_sign_raw) try {
   const private_key    key = private_key::generate(private_key::key_type::ed);
   signature_provider_t provider;
   provider.key_type   = chain_key_type_solana;
   provider.public_key = key.get_public_key();

   BOOST_CHECK_THROW(sol_client_signer(provider).sign(ethereum::to_uint8_span("bytes")), fc::assert_exception);
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_wire_signer_k1) try {
   auto key      = private_key::generate();
   auto pub      = key.get_public_key();
   auto provider = make_provider(key, chain_key_type_wire);

   wire_signer s(provider);

   auto digest = sha256::hash("wire k1 transaction");
   auto sig    = s.sign(digest);

   // K1 signatures are recoverable via the standard path
   auto recovered = public_key::recover(sig, digest);
   BOOST_CHECK_EQUAL(recovered.to_string({}), pub.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_wire_signer_ed) try {
   auto key      = private_key::generate(private_key::key_type::ed);
   auto pub      = key.get_public_key();
   auto provider = make_provider(key, chain_key_type_solana);

   wire_signer s(provider);

   auto digest = sha256::hash("wire ed transaction");
   auto sig    = s.sign(digest);

   // ED signatures use verify (not recover)
   auto& ed_sig = sig.get<ed::signature_shim>();
   auto& ed_pub = pub.get<ed::public_key_shim>();
   BOOST_TEST(ed_sig.verify(digest, ed_pub));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_wire_signer_sol) try {
   auto key      = private_key::generate(private_key::key_type::ed);
   auto pub      = key.get_public_key();
   auto provider = make_provider(key, chain_key_type_solana);

   wire_signer s(provider);

   auto digest = sha256::hash("wire sol transaction");
   auto sig    = s.sign(digest);

   // wire_signer with ED key signs hex-encoded sha256 via sign(sha256).
   // Verify using shim-level verify_solana with the same hex-encoded bytes.
   auto& ed_sig = sig.get<ed::signature_shim>();
   auto& ed_pub = pub.get<ed::public_key_shim>();
   auto hex   = digest.str();
   auto bytes = ethereum::to_uint8_span(hex);
   BOOST_TEST(ed_sig.verify_solana(bytes.data(), bytes.size(), ed_pub));

   // Tampered digest should fail
   auto bad_digest = sha256::hash("tampered");
   auto bad_hex    = bad_digest.str();
   auto bad_bytes  = ethereum::to_uint8_span(bad_hex);
   BOOST_TEST(!ed_sig.verify_solana(bad_bytes.data(), bad_bytes.size(), ed_pub));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_signer_rejects_wrong_key_type) try {
   auto key      = private_key::generate();
   auto provider = make_provider(key, chain_key_type_wire);

   // Trying to use a K1 provider with eth_client_signer should fail
   BOOST_CHECK_THROW(eth_client_signer{provider}, fc::exception);
} FC_LOG_AND_RETHROW();

// ===========================================================================
// Remote-signer support — eth_client_signer / wire_eth_signer driving a
// signature_provider_t that has no local private key (e.g. an AWS KMS key),
// where the `sign` closure is the signer.
// ===========================================================================

BOOST_AUTO_TEST_CASE(test_eth_client_signer_signs_via_closure_without_private_key) try {
   // A provider with no local private key — its `sign` closure does the
   // signing, mirroring an AWS KMS-backed provider.
   auto key    = private_key::generate(private_key::key_type::em);
   auto pub    = key.get_public_key();
   auto em_key = key.get<em::private_key_shim>();

   auto payload = ethereum::to_uint8_span("eth transaction bytes");
   auto kc      = keccak256::hash(payload);

   signature_provider_t remote;
   remote.key_type   = chain_key_type_ethereum;
   remote.public_key = pub;
   // remote.private_key intentionally left empty.
   remote.sign = [em_key, kc](const sha256&) {
      // A KMS-style raw signer: a recoverable signature over the 32-byte
      // digest it is handed (here the known keccak digest of `payload`).
      return signature(signature::storage_type(em_key.sign_keccak256(kc)));
   };
   BOOST_REQUIRE(!remote.private_key.has_value());

   eth_client_signer s(remote);
   auto sig       = s.sign(payload);
   auto recovered = s.recover(sig, payload);
   BOOST_CHECK_EQUAL(recovered.to_string({}), pub.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_eth_client_signer_closure_matches_local_key) try {
   // The remote-signer path must produce the identical signature the local-key
   // path produces — libsecp256k1 ECDSA is RFC-6979 deterministic.
   auto key    = private_key::generate(private_key::key_type::em);
   auto em_key = key.get<em::private_key_shim>();

   auto payload = ethereum::to_uint8_span("eth transaction bytes");
   auto kc      = keccak256::hash(payload);

   auto local = make_provider(key, chain_key_type_ethereum); // has private_key

   signature_provider_t remote;
   remote.key_type   = chain_key_type_ethereum;
   remote.public_key = key.get_public_key();
   remote.sign = [em_key, kc](const sha256&) {
      return signature(signature::storage_type(em_key.sign_keccak256(kc)));
   };

   auto local_sig  = eth_client_signer(local).sign(payload);
   auto remote_sig = eth_client_signer(remote).sign(payload);
   BOOST_CHECK_EQUAL(local_sig.to_string({}), remote_sig.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_eth_client_signer_rejects_remote_signature_for_wrong_key) try {
   // A remote signer whose closure signs with a different key than the provider
   // advertises must be rejected by the self-verifying recover check, rather
   // than emitting a transaction with an invalid signature.
   auto key_a = private_key::generate(private_key::key_type::em);
   auto key_b = private_key::generate(private_key::key_type::em);
   auto em_b  = key_b.get<em::private_key_shim>();

   auto payload = ethereum::to_uint8_span("eth transaction bytes");
   auto kc      = keccak256::hash(payload);

   signature_provider_t bad;
   bad.key_type   = chain_key_type_ethereum;
   bad.public_key = key_a.get_public_key();   // provider advertises key A
   bad.sign = [em_b, kc](const sha256&) {     // but the closure signs with key B
      return signature(signature::storage_type(em_b.sign_keccak256(kc)));
   };

   eth_client_signer s(bad);
   BOOST_CHECK_THROW(s.sign(payload), fc::exception);
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_wire_eth_signer_signs_via_closure_without_private_key) try {
   // wire_eth_signer shares the same remote-signer path; its EIP-191 framing is
   // applied in `prepare`, so the closure still just raw-signs the digest.
   auto key    = private_key::generate(private_key::key_type::em);
   auto pub    = key.get_public_key();
   auto em_key = key.get<em::private_key_shim>();

   auto digest   = sha256::hash("wire transaction digest");
   auto prepared = ethereum::hash_user_message(digest.to_uint8_span());

   signature_provider_t remote;
   remote.key_type   = chain_key_type_ethereum;
   remote.public_key = pub;
   remote.sign = [em_key, prepared](const sha256&) {
      return signature(signature::storage_type(em_key.sign_keccak256(prepared)));
   };

   wire_eth_signer s(remote);
   auto sig       = s.sign(digest);
   auto recovered = s.recover(sig, digest);
   BOOST_CHECK_EQUAL(recovered.to_string({}), pub.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_eth_client_signer_passes_keccak_bytes_to_closure) try {
   // Offline guard for the remote-signer path: em_sign_keccak must hand the
   // closure the exact 32 keccak bytes it is meant to sign. The other
   // remote-signer cases sign a digest they captured themselves and ignore the
   // closure's argument, so without this only the env-gated live KMS test ever
   // exercises the real argument. Capture the sha256 the closure receives and
   // assert it is byte-for-byte the keccak digest of the payload.
   auto key    = private_key::generate(private_key::key_type::em);
   auto pub    = key.get_public_key();
   auto em_key = key.get<em::private_key_shim>();

   auto payload = ethereum::to_uint8_span("eth transaction bytes");
   auto kc      = keccak256::hash(payload);

   bool   closure_called = false;
   sha256 received;
   signature_provider_t remote;
   remote.key_type   = chain_key_type_ethereum;
   remote.public_key = pub;
   remote.sign = [&closure_called, &received, em_key, kc](const sha256& d) {
      closure_called = true;
      received       = d;
      return signature(signature::storage_type(em_key.sign_keccak256(kc)));
   };

   eth_client_signer s(remote);
   auto sig = s.sign(payload);

   BOOST_TEST(closure_called);
   const auto kc_bytes  = kc.to_uint8_span();
   const auto got_bytes = received.to_uint8_span();
   BOOST_TEST(std::equal(kc_bytes.begin(), kc_bytes.end(), got_bytes.begin()));

   // The self-verifying path still returns a signature that recovers correctly.
   BOOST_CHECK_EQUAL(s.recover(sig, payload).to_string({}), pub.to_string({}));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(test_eth_client_signer_self_verify_runs_once_per_provider) try {
   // The remote-signer self-verify (recover + compare to the provider's key) is
   // gated to the first sign per provider via signature_provider_t::self_verify_once:
   // a closure's key and digest framing are fixed for the provider's lifetime, so
   // re-checking every signature is unnecessary. Pin that behavior here -- sign
   // correctly on the first call (passes the check and latches the once-flag), then
   // with the WRONG key on later calls, which must NOT throw because the check no
   // longer runs. Under the previous per-signature behavior the second sign would
   // have thrown, so this case is a regression guard for the once-per-provider gate.
   auto good    = private_key::generate(private_key::key_type::em);
   auto bad     = private_key::generate(private_key::key_type::em);
   auto em_good = good.get<em::private_key_shim>();
   auto em_bad  = bad.get<em::private_key_shim>();

   auto payload = ethereum::to_uint8_span("eth transaction bytes");
   auto kc      = keccak256::hash(payload);

   int calls = 0;
   signature_provider_t provider;
   provider.key_type   = chain_key_type_ethereum;
   provider.public_key = good.get_public_key();   // provider advertises `good`
   provider.sign = [&calls, em_good, em_bad, kc](const sha256&) {
      // First call signs with the advertised key; later calls sign with the
      // wrong key. Only the first signature is self-verified.
      const auto& key = (calls++ == 0) ? em_good : em_bad;
      return signature(signature::storage_type(key.sign_keccak256(kc)));
   };

   eth_client_signer s(provider);
   BOOST_CHECK_NO_THROW(s.sign(payload));  // first sign: verified, passes, latches
   BOOST_CHECK_NO_THROW(s.sign(payload));  // wrong key, but the check is now skipped
   BOOST_CHECK_NO_THROW(s.sign(payload));  // still skipped
   BOOST_CHECK_GE(calls, 3);
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_SUITE_END()