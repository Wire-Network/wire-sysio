#include <boost/test/unit_test.hpp>

#include <sysio/net_plugin/peer_auth.hpp>
#include <fc/crypto/private_key.hpp>
#include <fc/crypto/public_key.hpp>
#include <cstring>

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::peer_auth;
using fc::crypto::signing_purpose;

namespace {

fc::sha256 make_node_id(uint8_t byte) {
   fc::sha256 id;
   memset(id.data(), byte, id.data_size());
   return id;
}

chain_id_type make_chain_id(uint8_t byte) {
   char buf[32];
   memset(buf, byte, sizeof(buf));
   return chain_id_type{buf, sizeof(buf)};
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Suite 1: compute_auth_digest — pure function tests
// ---------------------------------------------------------------------------
BOOST_AUTO_TEST_SUITE(peer_auth_digest)

BOOST_AUTO_TEST_CASE(deterministic) {
   auto a  = make_node_id(0x01);
   auto b  = make_node_id(0x02);
   auto ch = make_chain_id(0xAA);
   auto n  = make_node_id(0x10);
   BOOST_CHECK_EQUAL(compute_auth_digest(a, b, ch, n), compute_auth_digest(a, b, ch, n));
}

BOOST_AUTO_TEST_CASE(asymmetric) {
   auto a  = make_node_id(0x01);
   auto b  = make_node_id(0x02);
   auto ch = make_chain_id(0xAA);
   auto n  = make_node_id(0x10);
   // digest(A,B,C,N) != digest(B,A,C,N): what a peer signs is not what it verifies, even under one nonce
   BOOST_CHECK_NE(compute_auth_digest(a, b, ch, n), compute_auth_digest(b, a, ch, n));
}

BOOST_AUTO_TEST_CASE(varies_with_chain_id) {
   auto a   = make_node_id(0x01);
   auto b   = make_node_id(0x02);
   auto ch1 = make_chain_id(0xAA);
   auto ch2 = make_chain_id(0xBB);
   auto n   = make_node_id(0x10);
   BOOST_CHECK_NE(compute_auth_digest(a, b, ch1, n), compute_auth_digest(a, b, ch2, n));
}

BOOST_AUTO_TEST_CASE(varies_with_node_ids) {
   auto a  = make_node_id(0x01);
   auto b  = make_node_id(0x02);
   auto c  = make_node_id(0x03);
   auto ch = make_chain_id(0xAA);
   auto n  = make_node_id(0x10);
   BOOST_CHECK_NE(compute_auth_digest(a, b, ch, n), compute_auth_digest(a, c, ch, n));
   BOOST_CHECK_NE(compute_auth_digest(a, b, ch, n), compute_auth_digest(c, b, ch, n));
}

BOOST_AUTO_TEST_CASE(varies_with_nonce) {
   auto a  = make_node_id(0x01);
   auto b  = make_node_id(0x02);
   auto ch = make_chain_id(0xAA);
   BOOST_CHECK_NE(compute_auth_digest(a, b, ch, make_node_id(0x10)), compute_auth_digest(a, b, ch, make_node_id(0x11)));
}

BOOST_AUTO_TEST_SUITE_END()

// ---------------------------------------------------------------------------
// Suite 2: needs_auth
// ---------------------------------------------------------------------------
BOOST_AUTO_TEST_SUITE(peer_auth_needs_auth)

BOOST_AUTO_TEST_CASE(none_false) {
   peer_auth_config cfg;
   cfg.allowed_connections = None;
   BOOST_CHECK(!cfg.needs_auth());
}

BOOST_AUTO_TEST_CASE(any_false) {
   peer_auth_config cfg;
   cfg.allowed_connections = Any;
   BOOST_CHECK(!cfg.needs_auth());
}

BOOST_AUTO_TEST_CASE(producers_true) {
   peer_auth_config cfg;
   cfg.allowed_connections = Producers;
   BOOST_CHECK(cfg.needs_auth());
}

BOOST_AUTO_TEST_CASE(specified_true) {
   peer_auth_config cfg;
   cfg.allowed_connections = Specified;
   BOOST_CHECK(cfg.needs_auth());
}

BOOST_AUTO_TEST_CASE(open_modes_start_authenticated) {
   peer_auth_config cfg;

   cfg.allowed_connections = None;
   BOOST_CHECK(cfg.initial_peer_authenticated());

   cfg.allowed_connections = Any;
   BOOST_CHECK(cfg.initial_peer_authenticated());
}

BOOST_AUTO_TEST_CASE(auth_required_modes_start_unauthenticated) {
   peer_auth_config cfg;

   cfg.allowed_connections = Producers;
   BOOST_CHECK(!cfg.initial_peer_authenticated());

   cfg.allowed_connections = Specified;
   BOOST_CHECK(!cfg.initial_peer_authenticated());
}

BOOST_AUTO_TEST_SUITE_END()

// ---------------------------------------------------------------------------
// Suite 3: is_key_authorized
// ---------------------------------------------------------------------------
BOOST_AUTO_TEST_SUITE(peer_auth_key_authorization)

BOOST_AUTO_TEST_CASE(none_rejects_all) {
   peer_auth_config cfg;
   cfg.allowed_connections = None;
   auto key = fc::crypto::private_key::generate().get_public_key();
   BOOST_CHECK(!cfg.is_key_authorized(key));
}

BOOST_AUTO_TEST_CASE(any_accepts_all) {
   peer_auth_config cfg;
   cfg.allowed_connections = Any;
   auto key = fc::crypto::private_key::generate().get_public_key();
   BOOST_CHECK(cfg.is_key_authorized(key));
}

BOOST_AUTO_TEST_CASE(specified_allowed_peer) {
   auto priv = fc::crypto::private_key::generate();
   auto pub = priv.get_public_key();

   peer_auth_config cfg;
   cfg.allowed_connections = Specified;
   cfg.allowed_peers.push_back(pub);

   BOOST_CHECK(cfg.is_key_authorized(pub));

   auto unknown = fc::crypto::private_key::generate().get_public_key();
   BOOST_CHECK(!cfg.is_key_authorized(unknown));
}

BOOST_AUTO_TEST_CASE(specified_private_key) {
   auto priv = fc::crypto::private_key::generate();
   auto pub = priv.get_public_key();

   peer_auth_config cfg;
   cfg.allowed_connections = Specified;
   cfg.private_keys[pub] = priv;

   BOOST_CHECK(cfg.is_key_authorized(pub));

   auto unknown = fc::crypto::private_key::generate().get_public_key();
   BOOST_CHECK(!cfg.is_key_authorized(unknown));
}

BOOST_AUTO_TEST_CASE(producers_callback) {
   auto priv = fc::crypto::private_key::generate();
   auto pub = priv.get_public_key();

   peer_auth_config cfg;
   cfg.allowed_connections = Producers;
   cfg.is_producer_key_func = [&](const public_key_type& k) { return k == pub; };

   BOOST_CHECK(cfg.is_key_authorized(pub));

   auto unknown = fc::crypto::private_key::generate().get_public_key();
   BOOST_CHECK(!cfg.is_key_authorized(unknown));
}

BOOST_AUTO_TEST_CASE(producers_null_callback) {
   peer_auth_config cfg;
   cfg.allowed_connections = Producers;
   // No callback set, no keys configured
   auto key = fc::crypto::private_key::generate().get_public_key();
   BOOST_CHECK(!cfg.is_key_authorized(key));
}

BOOST_AUTO_TEST_SUITE_END()

// ---------------------------------------------------------------------------
// Suite 4: sign / verify round-trip
// ---------------------------------------------------------------------------
BOOST_AUTO_TEST_SUITE(peer_auth_sign_verify)

BOOST_AUTO_TEST_CASE(sign_recover_roundtrip) {
   using key_type = fc::crypto::private_key::key_type;
   for (const key_type type : {key_type::k1, key_type::em, key_type::ed}) {
      auto priv = fc::crypto::private_key::generate(type);
      auto pub  = priv.get_public_key();

      peer_auth_config cfg;
      cfg.private_keys[pub] = priv;

      auto digest = fc::sha256::hash("test_digest");
      auto sig = cfg.sign_compact(pub, digest);
      BOOST_CHECK(sig != signature_type());

      auto recovered = fc::crypto::public_key::recover(sig, digest, signing_purpose::message);
      BOOST_CHECK_EQUAL(recovered, pub);
   }
}

BOOST_AUTO_TEST_CASE(wrong_digest_no_match) {
   auto priv = fc::crypto::private_key::generate();
   auto pub  = priv.get_public_key();

   peer_auth_config cfg;
   cfg.private_keys[pub] = priv;

   auto digest1 = fc::sha256::hash("digest_one");
   auto digest2 = fc::sha256::hash("digest_two");
   auto sig = cfg.sign_compact(pub, digest1);

   auto recovered = fc::crypto::public_key::recover(sig, digest2, signing_purpose::message);
   BOOST_CHECK_NE(recovered, pub);
}

BOOST_AUTO_TEST_CASE(bidirectional_auth) {
   // A full exchange: A dials B. Each signs over the other's node id first and the other's session nonce.
   auto priv_a = fc::crypto::private_key::generate();
   auto pub_a  = priv_a.get_public_key();
   auto priv_b = fc::crypto::private_key::generate();
   auto pub_b  = priv_b.get_public_key();

   auto node_a  = make_node_id(0x0A);
   auto node_b  = make_node_id(0x0B);
   auto chain   = make_chain_id(0xCC);
   auto nonce_a = make_node_id(0x1A);
   auto nonce_b = make_node_id(0x1B);

   // A signs for B, and B verifies it with its own node id first and its own nonce
   auto sig_a = priv_a.sign(compute_auth_digest(node_b, node_a, chain, nonce_b), signing_purpose::message);
   BOOST_CHECK_EQUAL(fc::crypto::public_key::recover(sig_a, compute_auth_digest(node_b, node_a, chain, nonce_b),
                                                     signing_purpose::message),
                     pub_a);

   // B signs for A, and A verifies it
   auto sig_b = priv_b.sign(compute_auth_digest(node_a, node_b, chain, nonce_a), signing_purpose::message);
   BOOST_CHECK_EQUAL(fc::crypto::public_key::recover(sig_b, compute_auth_digest(node_a, node_b, chain, nonce_a),
                                                     signing_purpose::message),
                     pub_b);
}

BOOST_AUTO_TEST_CASE(signature_from_another_session_fails) {
   // A signature for B's earlier session does not verify in B's next one, though both claim the same node ids.
   auto priv_a = fc::crypto::private_key::generate();
   auto pub_a  = priv_a.get_public_key();
   auto node_a = make_node_id(0x0A);
   auto node_b = make_node_id(0x0B);
   auto chain  = make_chain_id(0xCC);

   auto sig_a = priv_a.sign(compute_auth_digest(node_b, node_a, chain, make_node_id(0x1B)), signing_purpose::message);
   BOOST_CHECK_NE(fc::crypto::public_key::recover(sig_a, compute_auth_digest(node_b, node_a, chain, make_node_id(0x2B)),
                                                  signing_purpose::message),
                  pub_a);
}

BOOST_AUTO_TEST_CASE(own_signature_sent_back_fails) {
   // A's signature for B, sent back to A as B's, does not verify, even when B echoed A's nonce as its own.
   auto priv_a = fc::crypto::private_key::generate();
   auto pub_a  = priv_a.get_public_key();
   auto node_a = make_node_id(0x0A);
   auto node_b = make_node_id(0x0B);
   auto chain  = make_chain_id(0xCC);
   auto nonce  = make_node_id(0x1A);

   auto sig_a = priv_a.sign(compute_auth_digest(node_b, node_a, chain, nonce), signing_purpose::message);
   BOOST_CHECK_NE(fc::crypto::public_key::recover(sig_a, compute_auth_digest(node_a, node_b, chain, nonce),
                                                  signing_purpose::message),
                  pub_a);
}

BOOST_AUTO_TEST_CASE(get_auth_key_empty) {
   peer_auth_config cfg;
   BOOST_CHECK(cfg.get_authentication_key() == public_key_type());
}

BOOST_AUTO_TEST_CASE(sign_compact_known) {
   auto priv = fc::crypto::private_key::generate();
   auto pub  = priv.get_public_key();

   peer_auth_config cfg;
   cfg.private_keys[pub] = priv;

   auto digest = fc::sha256::hash("known_key_test");
   auto sig = cfg.sign_compact(pub, digest);
   BOOST_CHECK(sig != signature_type());
}

BOOST_AUTO_TEST_CASE(sign_compact_unknown) {
   peer_auth_config cfg;
   auto unknown_key = fc::crypto::private_key::generate().get_public_key();
   auto digest = fc::sha256::hash("unknown_key_test");
   auto sig = cfg.sign_compact(unknown_key, digest);
   BOOST_CHECK(sig == signature_type());
}

BOOST_AUTO_TEST_SUITE_END()

// ---------------------------------------------------------------------------
// Suite 5: session_grace_expired
// ---------------------------------------------------------------------------
BOOST_AUTO_TEST_SUITE(peer_session_grace)

namespace {
   using steady_time = std::chrono::steady_clock::time_point;
   const steady_time session_start{std::chrono::seconds{1000}};
   constexpr std::chrono::milliseconds grace{20000};
   constexpr std::chrono::milliseconds one_ms{1};
}

BOOST_AUTO_TEST_CASE(not_expired_before_grace) {
   BOOST_CHECK(!session_grace_expired(session_start, session_start, grace));
   BOOST_CHECK(!session_grace_expired(session_start, session_start + grace - one_ms, grace));
}

BOOST_AUTO_TEST_CASE(expired_once_grace_elapses) {
   BOOST_CHECK(session_grace_expired(session_start, session_start + grace, grace));
   BOOST_CHECK(session_grace_expired(session_start, session_start + grace + one_ms, grace));
}

BOOST_AUTO_TEST_CASE(no_session_never_expires) {
   BOOST_CHECK(!session_grace_expired(steady_time::min(), session_start + grace, grace));
}

BOOST_AUTO_TEST_CASE(check_taken_before_session_start) {
   // The keepalive ticker samples its time before posting to the strand, where a reconnect may already
   // have started a newer session.
   BOOST_CHECK(!session_grace_expired(session_start, session_start - one_ms, grace));
}

BOOST_AUTO_TEST_SUITE_END()
