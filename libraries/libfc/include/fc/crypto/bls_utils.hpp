#pragma once
#include <fc/crypto/bls_private_key.hpp>
#include <fc/crypto/bls_public_key.hpp>
#include <fc/crypto/bls_signature.hpp>

#include <bls12-381/bls12-381.hpp>

#include <cstddef>
#include <span>

namespace fc::crypto::bls {

   bool verify(const public_key& pubkey,
               std::span<const uint8_t> message,
               const signature& signature);

   /// Bits in the random scalar that batch_verify_same_key weights each signature by. A batch holding an invalid
   /// signature passes with probability at most 2^-batch_verify_scalar_bits. 64, as Ethereum consensus clients use
   /// with blst: an attacker gets one try per batch, each with fresh secret scalars, and the weighted sums cost half
   /// what 128-bit scalars would.
   inline constexpr std::size_t batch_verify_scalar_bits = 64;

   /**
    * Checks several signatures made with one public key, each over its own message, with one two-pair pairing.
    *
    * For signatures sig_i over messages m_i it draws scalars r_i of batch_verify_scalar_bits bits from OpenSSL's
    * CSPRNG (fc::rand_bytes) and checks e(pubkey, Σ r_i·H(m_i)) · e(−G1, Σ r_i·sig_i) == 1, where H hashes to G2
    * with the ciphersuite bls12_381::verify uses. That holds when every sig_i is valid for m_i. When any is not, it
    * holds with probability at most 2^-batch_verify_scalar_bits, because the scalars are secret and uniform and both
    * sums lie in a group of prime order r > 2^batch_verify_scalar_bits.
    *
    * That bound needs every point in the prime-order subgroup: a signature with a small-order component could cancel
    * against another under some scalars. So `pubkey` and every signature is checked to be on the curve and in the
    * r-order subgroup before it enters the sums, as bls12_381::aggregate_verify checks its inputs. H(m_i) lies in the
    * subgroup by construction (bls12_381::fromMessage clears the cofactor).
    *
    * This is the small-exponents batch test (Bellare, Garay and Rabin, "Fast Batch Verification for Modular
    * Exponentiation and Digital Signatures", EUROCRYPT 1998). Ethereum consensus clients batch-verify BLS12-381
    * signatures the same way through blst's verify_multiple_aggregate_signatures, with 64-bit random scalars:
    * - Lighthouse, verify_signature_sets and RAND_BITS:
    *   https://github.com/sigp/lighthouse/blob/stable/crypto/bls/src/impls/blst.rs
    * - Prysm, VerifyMultipleSignatures and randBitsEntropy:
    *   https://github.com/OffchainLabs/prysm/blob/develop/crypto/bls/blst/signature.go
    * Their security conditions (secret scalars, subgroup checks first):
    *   https://ethresear.ch/t/security-of-bls-batch-verification/10748
    *
    * A batch of one signature is bls12_381::verify of it.
    *
    * @param pubkey public key every signature was made with, in Jacobian Montgomery form
    * @param messages message of each signature
    * @param signatures signatures, in Jacobian Montgomery form, signatures[i] over messages[i]
    * @return true if every signature verifies; false if any does not, if a point fails its curve or subgroup check,
    *         or if the spans are empty or differ in size. False does not say which signature failed: check them one
    *         at a time to find it.
    */
   bool batch_verify_same_key(const bls12_381::g1& pubkey,
                              std::span<const std::span<const uint8_t>> messages,
                              std::span<const bls12_381::g2> signatures);

} // fc::crypto::bls
