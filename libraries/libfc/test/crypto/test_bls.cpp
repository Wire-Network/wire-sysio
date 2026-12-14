#include <boost/test/unit_test.hpp>

#include <bls12-381/bls12-381.hpp>
#include <fc/crypto/bls_utils.hpp>
#include <fc/exception/exception.hpp>

#include <random>

using namespace std;
using namespace bls12_381;

namespace {

/// Seed of the generator the pairing tests draw their points from.
constexpr uint64_t pairing_seed = 0x5eed;

/// Pair counts the pairing yield tests run with.
constexpr array<size_t, 5> pairing_sizes = {1, 2, 7, 20, 33};

/// Thrown by a yield to stop a pairing computation.
struct yield_stop {};

/// `count` pairs of random multiples of the G1 and G2 generators, as pairing::add_pair stores them.
vector<tuple<g1, g2>> random_pairs(size_t count, mt19937_64& rng) {
   vector<tuple<g1, g2>> pairs;
   for (size_t i = 0; i < count; ++i) {
      const array<uint64_t, 4> s1 = {rng(), rng(), rng(), rng()};
      const array<uint64_t, 4> s2 = {rng(), rng(), rng(), rng()};
      pairing::add_pair(pairs, g1::one().scale(s1), g2::one().scale(s2));
   }
   return pairs;
}

/// Seed of the generator the batch verification tests draw their keys and messages from.
constexpr uint64_t batch_seed = 0xba7c4;

/// Batch sizes the batch verification tests run with: small ones, and 64 and 65, past the QC batch size.
constexpr array<size_t, 6> batch_sizes = {1, 2, 3, 7, 64, 65};

/// Bytes in each message the batch verification tests sign, the size of a finality digest.
constexpr size_t batch_message_size = 32;

/// Signatures by one key over distinct random messages, as the batch verification tests check them.
struct signed_batch {
   array<uint64_t, 4>      sk;
   g1                      pk;
   vector<vector<uint8_t>> messages;
   vector<g2>              signatures;

   signed_batch(size_t count, mt19937_64& rng) {
      vector<uint8_t> seed(batch_message_size);
      for (auto& b : seed)
         b = static_cast<uint8_t>(rng());
      sk = secret_key(seed);
      pk = public_key(sk);
      for (size_t i = 0; i < count; ++i) {
         vector<uint8_t> message(batch_message_size);
         for (auto& b : message)
            b = static_cast<uint8_t>(rng());
         signatures.push_back(sign(sk, message));
         messages.push_back(std::move(message));
      }
   }

   /// The messages as the spans batch_verify_same_key takes.
   vector<span<const uint8_t>> message_spans() const {
      return {messages.begin(), messages.end()};
   }

   bool verify_batch() const {
      const vector<span<const uint8_t>> spans = message_spans();
      return fc::crypto::bls::batch_verify_same_key(pk, spans, signatures);
   }
};

/// A point on the G2 curve outside the r-order subgroup: half of hashing to G2 (the simplified SWU map and the
/// isogeny), before fromMessage clears the cofactor.
g2 point_outside_subgroup() {
   const auto [x, y] = g2::swuMapG2(fp2::one());
   const g2 p = g2({x, y, fp2::one()}).isogenyMap();
   BOOST_REQUIRE(p.isOnCurve());
   BOOST_REQUIRE(!p.inCorrectSubgroup());
   return p;
}

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(bls)

// sample seeds
vector<uint8_t> seed_1 = { 0, 50, 6, 244, 24, 199, 1, 25, 52, 88, 192, 19, 18, 12, 89, 6, 220, 18, 102, 58, 209, 82, 12, 62, 89, 110, 182, 9, 44, 20, 254, 22};
vector<uint8_t> seed_2 = { 6, 51, 22, 89, 11, 15, 4, 61, 127, 241, 79, 26, 88, 52, 1, 6, 18, 79, 10, 8, 36, 182, 154, 35, 75, 156, 215, 41, 29, 90, 125, 233};
vector<uint8_t> seed_3 = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 21, 20, 19, 18, 17, 16, 15, 14, 13, 12};
// sample messages
vector<uint8_t> message_1 = { 51, 23, 56, 93, 212, 129, 128, 27, 251, 12, 42, 129, 210, 9, 34, 98};
vector<uint8_t> message_2 = { 16, 38, 54, 125, 71, 214, 217, 78, 73, 23, 127, 235, 8, 94, 41, 53};
vector<uint8_t> message_3 = { 12, 4, 1, 64, 127, 86, 2, 8, 145, 25, 27, 5, 88, 4, 42, 58};

// test a single key signature + verification
BOOST_AUTO_TEST_CASE(bls_sig_verify) try {
    array<uint64_t, 4> sk = secret_key(seed_1);
    g1 pk = public_key(sk);
    g2 signature = sign(sk, message_1);

    bool ok = verify(pk, message_1, signature);
    BOOST_CHECK_EQUAL(ok, true);
} FC_LOG_AND_RETHROW();

// test serialization / deserialization of private key, public key and signature
BOOST_AUTO_TEST_CASE(bls_serialization_test) try {
    array<uint64_t, 4> sk = secret_key(seed_1);
    g1 pk = public_key(sk);
    g2 signature = sign(sk, message_1);

    const array<uint8_t, 144> pk_string = pk.toJacobianBytesBE();
    const array<uint8_t, 288> signature_string = signature.toJacobianBytesBE();
    cout << bytesToHex<144>(pk_string) <<  std::endl;
    cout << bytesToHex<288>(signature_string) << std::endl;

    g1 pk2 = g1::fromJacobianBytesBE(pk_string).value();
    g2 signature2 = g2::fromJacobianBytesBE(signature_string).value();
    bool ok = verify(pk2, message_1, signature2);
    BOOST_CHECK_EQUAL(ok, true);
} FC_LOG_AND_RETHROW();

// test public keys + signatures aggregation + verification
BOOST_AUTO_TEST_CASE(bls_agg_sig_verify) try {
    array<uint64_t, 4> sk1 = secret_key(seed_1);
    g1 pk1 = public_key(sk1);
    g2 sig1 = sign(sk1, message_1);

    array<uint64_t, 4> sk2 = secret_key(seed_2);
    g1 pk2 = public_key(sk2);
    g2 sig2 = sign(sk2, message_2);

    g2 aggSig = aggregate_signatures(vector<g2> {sig1, sig2});

    bool ok = aggregate_verify(vector<g1>{pk1, pk2}, vector<vector<uint8_t>>{message_1, message_2}, aggSig);
    BOOST_CHECK_EQUAL(ok, true);
} FC_LOG_AND_RETHROW();

// test signature aggregation + aggregate tree verification
BOOST_AUTO_TEST_CASE(bls_agg_tree_verify) try {
    array<uint64_t, 4> sk1 = secret_key(seed_1);
    g1 pk1 = public_key(sk1);
    g2 sig1 = sign(sk1, message_1);

    array<uint64_t, 4> sk2 = secret_key(seed_2);
    g1 pk2 = public_key(sk2);
    g2 sig2 = sign(sk2, message_2);

    g2 aggSig = aggregate_signatures(vector<g2> {sig1, sig2});

    array<uint64_t, 4> sk3 = secret_key(seed_3);
    g1 pk3 = public_key(sk3);
    g2 sig3 = sign(sk3, message_3);

    g2 aggSigFinal = aggregate_signatures(vector<g2> {aggSig, sig3});

    bool ok = aggregate_verify(vector<g1>{pk1, pk2, pk3}, vector<vector<uint8_t>>{message_1, message_2, message_3}, aggSigFinal);
    BOOST_CHECK_EQUAL(ok, true);
} FC_LOG_AND_RETHROW();

// test public key aggregation
BOOST_AUTO_TEST_CASE(bls_agg_pk_verify) try {
    array<uint64_t, 4> sk1 = secret_key(seed_1);
    g1 pk1 = public_key(sk1);
    g2 sig1 = sign(sk1, message_1);

    array<uint64_t, 4> sk2 = secret_key(seed_2);
    g1 pk2 = public_key(sk2);
    g2 sig2 = sign(sk2, message_1);

    array<uint64_t, 4> sk3 = secret_key(seed_3);
    g1 pk3 = public_key(sk3);
    g2 sig3 = sign(sk3, message_1);

    g2 sigAgg = aggregate_signatures(vector<g2> {sig1, sig2, sig3});
    g1 pkAgg = aggregate_public_keys(vector<g1> {pk1, pk2, pk3});

    bool ok = verify(pkAgg, message_1, sigAgg);
    BOOST_CHECK_EQUAL(ok, true);
} FC_LOG_AND_RETHROW();

// test wrong key and wrong signature
BOOST_AUTO_TEST_CASE(bls_bad_sig_verify) try {
    array<uint64_t, 4> sk1 = secret_key(seed_1);
    g1 pk1 = public_key(sk1);
    g2 sig1 = sign(sk1, message_1);

    array<uint64_t, 4> sk2 = secret_key(seed_2);
    g1 pk2 = public_key(sk2);
    g2 sig2 = sign(sk2, message_1);

    bool ok1 = verify(pk1, message_1, sig2); // wrong signature
    bool ok2 = verify(pk2, message_1, sig1); // wrong key
    BOOST_CHECK_EQUAL(ok1, false);
    BOOST_CHECK_EQUAL(ok2, false);
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(bls_pop_verify) try {
    array<uint64_t, 4> sk1 = secret_key(seed_1);
    g1 pk1 = public_key(sk1);
    g2 sig1 = sign(sk1, message_1);

    array<uint64_t, 4> sk2 = secret_key(seed_2);
    g1 pk2 = public_key(sk2);
    g2 sig2 = sign(sk2, message_1);

    g2 aggsig = aggregate_signatures(vector<g2> {sig1, sig2});
    bool ok = pop_fast_aggregate_verify(vector<g1>{pk1, pk2}, message_1, aggsig);
    BOOST_CHECK_EQUAL(ok, true);
} FC_LOG_AND_RETHROW();

/// The pairing calls its yield at least once per pair, and the yield leaves the result unchanged.
BOOST_AUTO_TEST_CASE(pairing_yields_per_pair) try {
   mt19937_64 rng(pairing_seed);
   for (const size_t size : pairing_sizes) {
      BOOST_TEST_CONTEXT("pairs " << size) {
         const vector<tuple<g1, g2>> pairs = random_pairs(size, rng);
         BOOST_REQUIRE_EQUAL(pairs.size(), size);
         size_t yields = 0;
         const fp12 yielding = pairing::calculate(pairs, [&]() { ++yields; });
         BOOST_CHECK_GE(yields, size);
         BOOST_CHECK(yielding.equal(pairing::calculate(pairs)));
      }
   }
} FC_LOG_AND_RETHROW();

/// What the yield throws leaves the pairing wherever the yield is called: at the first call, after the line
/// coefficients of the last pair, at the first call after them, and at the last call.
BOOST_AUTO_TEST_CASE(pairing_yield_exception_propagates) try {
   mt19937_64 rng(pairing_seed);
   for (const size_t size : pairing_sizes) {
      const vector<tuple<g1, g2>> pairs = random_pairs(size, rng);
      size_t yields = 0;
      pairing::calculate(pairs, [&]() { ++yields; });
      for (const size_t stop_at : {size_t{1}, size, size + 1, yields}) {
         BOOST_TEST_CONTEXT("pairs " << size << ", stop at yield " << stop_at << " of " << yields) {
            size_t calls = 0;
            const auto stop = [&]() {
               if (++calls == stop_at)
                  throw yield_stop{};
            };
            BOOST_CHECK_THROW(pairing::calculate(pairs, stop), yield_stop);
            BOOST_CHECK_EQUAL(calls, stop_at);
         }
      }
   }
} FC_LOG_AND_RETHROW();

/// A batch of valid signatures by one key over distinct messages verifies, at every batch size.
BOOST_AUTO_TEST_CASE(batch_verify_same_key_valid) try {
   mt19937_64 rng(batch_seed);
   for (const size_t size : batch_sizes) {
      BOOST_TEST_CONTEXT("batch " << size) {
         const signed_batch batch(size, rng);
         BOOST_CHECK(batch.verify_batch());
      }
   }
} FC_LOG_AND_RETHROW();

/// One wrong signature anywhere in a batch fails the batch: a signature over another message, and one by another key.
BOOST_AUTO_TEST_CASE(batch_verify_same_key_one_bad_signature) try {
   mt19937_64 rng(batch_seed);
   for (const size_t size : batch_sizes) {
      const signed_batch batch(size, rng);
      const signed_batch other_key(1, rng);
      for (const size_t bad : {size_t{0}, size / 2, size - 1}) {
         BOOST_TEST_CONTEXT("batch " << size << ", bad signature at " << bad) {
            signed_batch wrong_message = batch;
            wrong_message.signatures[bad] = sign(batch.sk, other_key.messages.front());
            BOOST_CHECK(!wrong_message.verify_batch());

            signed_batch wrong_key = batch;
            wrong_key.signatures[bad] = sign(other_key.sk, batch.messages[bad]);
            BOOST_CHECK(!wrong_key.verify_batch());
         }
      }
   }
} FC_LOG_AND_RETHROW();

/// Valid signatures paired with the wrong messages fail, though their sum equals the sum of the right pairing.
BOOST_AUTO_TEST_CASE(batch_verify_same_key_swapped_signatures) try {
   mt19937_64 rng(batch_seed);
   signed_batch batch(2, rng);
   std::swap(batch.signatures[0], batch.signatures[1]);
   BOOST_CHECK(!batch.verify_batch());
} FC_LOG_AND_RETHROW();

/// Two invalid signatures whose errors cancel in a plain sum fail the batch. The aggregate of the batch, checked
/// against the sum of the message hashes without random weights, passes: the random scalars are what catch them.
BOOST_AUTO_TEST_CASE(batch_verify_same_key_cancelling_errors) try {
   mt19937_64 rng(batch_seed);
   signed_batch batch(3, rng);
   const g2 error = g2::one().scale(array<uint64_t, 4>{rng(), rng(), 0, 0});
   batch.signatures[0] = batch.signatures[0].add(error);
   batch.signatures[2] = batch.signatures[2].subtract(error);

   g2 hash_sum = g2::zero();
   for (const auto& message : batch.messages)
      hash_sum = hash_sum.add(fromMessage(message, CIPHERSUITE_ID));
   vector<tuple<g1, g2>> pairs;
   pairing::add_pair(pairs, g1::one().negate(), aggregate_signatures(batch.signatures));
   pairing::add_pair(pairs, batch.pk, hash_sum);
   BOOST_REQUIRE(fp12::one().equal(pairing::calculate(pairs)));

   BOOST_CHECK(!batch.verify_batch());
} FC_LOG_AND_RETHROW();

/// A signature outside the r-order subgroup fails the batch before it enters the sums, as aggregate_verify rejects it.
BOOST_AUTO_TEST_CASE(batch_verify_same_key_signature_outside_subgroup) try {
   mt19937_64 rng(batch_seed);
   const g2 outside = point_outside_subgroup();
   for (const size_t size : {size_t{1}, size_t{2}, size_t{7}}) {
      BOOST_TEST_CONTEXT("batch " << size) {
         signed_batch batch(size, rng);
         batch.signatures.back() = batch.signatures.back().add(outside);
         BOOST_REQUIRE(batch.signatures.back().isOnCurve());
         BOOST_CHECK(!batch.verify_batch());
         BOOST_CHECK(!aggregate_verify(vector<g1>{batch.pk}, vector<vector<uint8_t>>{batch.messages.back()},
                                       batch.signatures.back()));
      }
   }
} FC_LOG_AND_RETHROW();

/// Valid signatures over one message repeated in a batch verify, as QCs on one block would.
BOOST_AUTO_TEST_CASE(batch_verify_same_key_repeated_message) try {
   mt19937_64 rng(batch_seed);
   signed_batch batch(4, rng);
   batch.messages[3]   = batch.messages[1];
   batch.signatures[3] = batch.signatures[1];
   BOOST_CHECK(batch.verify_batch());
} FC_LOG_AND_RETHROW();

/// An empty batch, and spans that differ in size, fail.
BOOST_AUTO_TEST_CASE(batch_verify_same_key_malformed) try {
   mt19937_64 rng(batch_seed);
   const signed_batch batch(3, rng);
   const vector<span<const uint8_t>> spans = batch.message_spans();
   BOOST_CHECK(!fc::crypto::bls::batch_verify_same_key(batch.pk, {}, {}));
   BOOST_CHECK(!fc::crypto::bls::batch_verify_same_key(batch.pk, span(spans).first(2), batch.signatures));
   BOOST_CHECK(!fc::crypto::bls::batch_verify_same_key(batch.pk, spans, span(batch.signatures).first(2)));
} FC_LOG_AND_RETHROW();

/// The Miller loop and the pairing of no pairs are one, and call no yield.
BOOST_AUTO_TEST_CASE(pairing_of_no_pairs) try {
   size_t yields = 0;
   const auto count = [&]() { ++yields; };
   BOOST_CHECK(pairing::miller_loop({}, count).equal(fp12::one()));
   BOOST_CHECK(pairing::calculate({}, count).equal(fp12::one()));
   BOOST_CHECK_EQUAL(yields, 0u);
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_SUITE_END()

