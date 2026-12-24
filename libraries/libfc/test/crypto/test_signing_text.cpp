/// Tests of the text an EM or ED key signs for a WIRE digest (fc/crypto/signing_text.hpp).
///
/// The reference signatures come from libraries that share no code with libfc: ethers 6.15 `Wallet.signMessage` for EM,
/// and tweetnacl and Python's `cryptography`, which agree, for ED. Both schemes are deterministic, so the vectors pin
/// whole signatures. wire-libraries-ts tests against the same vectors. Regenerate them only from a reference
/// implementation, never from this code.
///
///   digest:  sha256("wire-sysio metamask external-signer KAT v1")
///   EM key:  the secret 0x46 * 32 (the EIP-155 example key)
///   ED key:  the ed25519 seed 0x01..0x20

#include <boost/test/unit_test.hpp>

#include <fc/crypto/ethereum/ethereum_utils.hpp>
#include <fc/crypto/private_key.hpp>
#include <fc/crypto/public_key.hpp>
#include <fc/crypto/signature.hpp>
#include <fc/crypto/signing_text.hpp>
#include <fc/exception/exception.hpp>
#include <fc/variant.hpp>

#include <array>
#include <span>
#include <string>
#include <string_view>

using fc::crypto::private_key;
using fc::crypto::public_key;
using fc::crypto::signature;
using fc::crypto::signing_purpose;
using fc::crypto::signing_text;

namespace {

const fc::sha256 digest{"7358248b67726c147e6b100d188dec3b5be0bdc08735378b6146ec0207cf58c4"};

constexpr std::string_view em_private = "PVT_EM_0x4646464646464646464646464646464646464646464646464646464646464646";
constexpr std::string_view em_public =
   "PUB_EM_044bc2a31265153f07e70e0bab08724e6b85e217f8cd628ceb62974247bb493382"
   "ce28cab79ad7119ee1ad3ebcdb98a16805211530ecc6cfefa1b88e6dff99232a";
constexpr std::string_view ed_private =
   "PVT_ED_2Ana1pUpv2ZbMVkwF5FXapYeBEjdxDatLn7nvJkhgTSdZd8hbDHTd21as7EAsg7ypityqfsw2pMQKJcVDVcAEsd";
constexpr std::string_view ed_public = "PUB_ED_9C6hybhQ6Aycep9jaUnP6uL9ZYvDjUp1aSkFWPUFJtpj";

/// One label: its text and what the two reference keys sign for it.
struct label_vector {
   signing_purpose  purpose;
   signing_purpose  other_purpose;
   std::string_view text;
   std::string_view eip191_hash;
   std::string_view em_signature;
   std::string_view ed_signature;
};

constexpr std::array label_vectors{
   label_vector{.purpose       = signing_purpose::transaction,
                .other_purpose = signing_purpose::message,
                .text = "WIRE transaction\n7358248b67726c147e6b100d188dec3b5be0bdc08735378b6146ec0207cf58c4",
                .eip191_hash = "a3a9918668cd9a2c1fa246c75dd9f88e19a3b88375602cda597d928e55a5df69",
                .em_signature =
                   "SIG_EM_0xd962b9cf1af63191b44224bb555cd6d973361648e247ebf2a9bdcad4170dc45e"
                   "5d6958e0ecc6cc790ee54dbd57afbf26ccf9a99eb8580460669dfce61ff6122f1c",
                .ed_signature =
                   "SIG_ED_ivgGc8ismkQ6a83ZZQbDcigJvHZd8vpuDcjDsQUAGXe99tgT2NmHJkiJhAS95BmALusek9M6WMa7ZuyrUgrdYgt1t9cL"
                   "a45ZahfQByiMsyisZdjHree6t8UJxRSjPvZPgC3"},
   label_vector{.purpose       = signing_purpose::message,
                .other_purpose = signing_purpose::transaction,
                .text = "WIRE message\n7358248b67726c147e6b100d188dec3b5be0bdc08735378b6146ec0207cf58c4",
                .eip191_hash = "6956a2ba63528fe07255e587a194f89b6e256b87a9b2563c30fccee72fa73d10",
                .em_signature =
                   "SIG_EM_0xef4e7f26570668c7d6fd922c877b7047bcc7f485d9b4a0e75056a01739dc2992"
                   "1e92eca8cf378b35cda2b775f715c6325de003bb38bcdf8ed06cad17faad97181c",
                .ed_signature =
                   "SIG_ED_ivgGc8ismkQ6a83ZZQbDcigJvHZd8vpuDcjDsQUAGXeCRVoJ1ewST5DxXTaLCzi3rZwqmEhAXZ491bkFoR4Zku2rLSkG"
                   "pXc9UpKzHiQXB2xVEkGSNo3LBPhdSdBBapbVUct"},
};

private_key parse_private(std::string_view key) { return private_key::from_string(std::string{key}); }

/// `value` in its prefixed string form.
template <typename T>
std::string prefixed(const T& value) {
   return value.to_string({}, true);
}

} // namespace

BOOST_AUTO_TEST_SUITE(signing_text_tests)

BOOST_AUTO_TEST_CASE(text_is_the_label_a_line_feed_and_the_digest_hex) {
   for (const label_vector& v : label_vectors) {
      BOOST_CHECK_EQUAL(v.text, signing_text(v.purpose, digest));
      BOOST_CHECK_EQUAL(v.eip191_hash, fc::crypto::ethereum::hash_signing_text(v.purpose, digest).str());
   }
}

BOOST_AUTO_TEST_CASE(an_unknown_purpose_is_refused) {
   BOOST_CHECK_THROW(signing_text(signing_purpose{2}, digest), fc::invalid_arg_exception);
}

BOOST_AUTO_TEST_CASE(purpose_is_read_only_from_its_name) {
   for (const label_vector& v : label_vectors) {
      const fc::variant as_variant{v.purpose};
      BOOST_CHECK(as_variant.is_string());
      BOOST_CHECK(as_variant.as<signing_purpose>() == v.purpose);
   }
   for (const fc::variant& other :
        {fc::variant{}, fc::variant{false}, fc::variant{true}, fc::variant{0}, fc::variant{1}, fc::variant{256},
         fc::variant{""}, fc::variant{"0"}, fc::variant{"block"}}) {
      BOOST_CHECK_THROW(other.as<signing_purpose>(), fc::invalid_arg_exception);
   }
}

BOOST_AUTO_TEST_CASE(em_and_ed_signatures_match_the_reference_wallets) {
   const private_key em = parse_private(em_private);
   const private_key ed = parse_private(ed_private);
   for (const label_vector& v : label_vectors) {
      BOOST_CHECK_EQUAL(v.em_signature, prefixed(em.sign(digest, v.purpose)));
      BOOST_CHECK_EQUAL(v.ed_signature, prefixed(ed.sign(digest, v.purpose)));
   }
}

BOOST_AUTO_TEST_CASE(a_signature_recovers_only_for_its_own_purpose) {
   for (const label_vector& v : label_vectors) {
      const signature em = signature::from_string(std::string{v.em_signature});
      const signature ed = signature::from_string(std::string{v.ed_signature});
      BOOST_CHECK_EQUAL(em_public, prefixed(public_key::recover(em, digest, v.purpose)));
      BOOST_CHECK_EQUAL(ed_public, prefixed(public_key::recover(ed, digest, v.purpose)));

      // ECDSA recovery over another text gives another key; an ED signature embeds its key and fails to verify.
      BOOST_CHECK_NE(em_public, prefixed(public_key::recover(em, digest, v.other_purpose)));
      BOOST_CHECK_THROW(public_key::recover(ed, digest, v.other_purpose), fc::assert_exception);
   }
}

BOOST_AUTO_TEST_CASE(a_signature_over_the_bare_digest_is_refused) {
   const fc::em::private_key_shim         em  = parse_private(em_private).get<fc::em::private_key_shim>();
   const fc::crypto::ed::private_key_shim ed  = parse_private(ed_private).get<fc::crypto::ed::private_key_shim>();
   const std::string                      hex = digest.str();

   const signature em_bare{signature::storage_type{
      em.sign_keccak256(fc::crypto::ethereum::hash_user_message(digest.to_uint8_span()))}};
   const signature ed_bare{
      signature::storage_type{ed.sign_raw(reinterpret_cast<const uint8_t*>(hex.data()), hex.size())}};
   for (const label_vector& v : label_vectors) {
      BOOST_CHECK_NE(em_public, prefixed(public_key::recover(em_bare, digest, v.purpose)));
      BOOST_CHECK_THROW(public_key::recover(ed_bare, digest, v.purpose), fc::assert_exception);
   }
}

BOOST_AUTO_TEST_CASE(k1_and_r1_keys_sign_the_digest_alone) {
   for (const private_key::key_type type : {private_key::key_type::k1, private_key::key_type::r1}) {
      const private_key key = private_key::generate(type);
      const signature   sig = key.sign(digest, signing_purpose::transaction);
      BOOST_CHECK(public_key::recover(sig, digest, signing_purpose::transaction) == key.get_public_key());
      BOOST_CHECK(public_key::recover(sig, digest, signing_purpose::message) == key.get_public_key());
   }
}

BOOST_AUTO_TEST_SUITE_END()
