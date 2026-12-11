#include <fc/crypto/bls_utils.hpp>
#include <fc/crypto/rand.hpp>

#include <array>
#include <cstring>
#include <tuple>
#include <vector>

namespace fc::crypto::bls {

namespace {

/// 64-bit limbs in a bls12-381 scalar; limb 0 is the least significant.
constexpr std::size_t scalar_limbs = 4;
/// Bits in one scalar limb.
constexpr std::size_t limb_bits = 64;
/// Random limbs in each batch scalar; the rest of the scalar is zero.
constexpr std::size_t random_limbs = batch_verify_scalar_bits / limb_bits;
static_assert(batch_verify_scalar_bits % limb_bits == 0 && random_limbs > 0 && random_limbs < scalar_limbs,
              "batch scalars must fill whole limbs and stay below the 255-bit group order");

using scalar_t = std::array<uint64_t, scalar_limbs>;

/// One nonzero random scalar of batch_verify_scalar_bits bits per signature, drawn from OpenSSL's CSPRNG.
std::vector<scalar_t> random_batch_scalars(std::size_t count) {
   std::vector<uint64_t> limbs(count * random_limbs);
   fc::rand_bytes(reinterpret_cast<char*>(limbs.data()), static_cast<int>(limbs.size() * sizeof(uint64_t)));
   std::vector<scalar_t> scalars(count, scalar_t{});
   for (std::size_t i = 0; i < count; ++i) {
      std::memcpy(scalars[i].data(), &limbs[i * random_limbs], random_limbs * sizeof(uint64_t));
      bool zero = true;
      for (std::size_t l = 0; l < random_limbs; ++l)
         zero = zero && scalars[i][l] == 0;
      // A zero scalar would drop its signature from the check. It comes up with probability
      // 2^-batch_verify_scalar_bits; one is as random as any other nonzero value for the bound that matters.
      if (zero)
         scalars[i][0] = 1;
   }
   return scalars;
}

} // anonymous namespace

bool verify(const bls::public_key& pubkey,
            std::span<const uint8_t> message,
            const bls::signature& signature) {
   return bls12_381::verify(pubkey.jacobian_montgomery_le(), message, signature.jacobian_montgomery_le());
};

bool batch_verify_same_key(const bls12_381::g1& pubkey,
                           std::span<const std::span<const uint8_t>> messages,
                           std::span<const bls12_381::g2> signatures) {
   if (messages.empty() || messages.size() != signatures.size())
      return false;
   if (signatures.size() == 1)
      return bls12_381::verify(pubkey, messages.front(), signatures.front());

   if (!pubkey.isOnCurve() || !pubkey.inCorrectSubgroup())
      return false;
   for (const auto& sig : signatures) {
      if (!sig.isOnCurve() || !sig.inCorrectSubgroup())
         return false;
   }

   std::vector<bls12_381::g2> hashes;
   hashes.reserve(messages.size());
   for (const auto& message : messages)
      hashes.emplace_back(bls12_381::fromMessage(message, bls12_381::CIPHERSUITE_ID));

   const std::vector<scalar_t> scalars = random_batch_scalars(signatures.size());
   const bls12_381::g2 weighted_hashes     = bls12_381::g2::weightedSum(hashes, scalars);
   const bls12_381::g2 weighted_signatures = bls12_381::g2::weightedSum(signatures, scalars);

   std::vector<std::tuple<bls12_381::g1, bls12_381::g2>> pairs;
   bls12_381::pairing::add_pair(pairs, bls12_381::g1::one().negate(), weighted_signatures);
   bls12_381::pairing::add_pair(pairs, pubkey, weighted_hashes);
   // 1 =? e(pubkey, Σ r_i·H(m_i)) · e(−G1, Σ r_i·sig_i)
   return bls12_381::fp12::one().equal(bls12_381::pairing::calculate(pairs));
}

} // fc::crypto::bls
