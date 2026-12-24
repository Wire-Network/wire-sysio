#pragma once

#include <fc-lite/crypto/chain_types.hpp>
#include <fc/exception/exception.hpp>
#include <fc/crypto/signature_provider.hpp>
#include <fc/crypto/ethereum/ethereum_utils.hpp>
#include <fc/crypto/keccak256.hpp>
#include <fc/crypto/sha256.hpp>

#include <magic_enum/magic_enum.hpp>

#include <atomic>
#include <span>

namespace fc::crypto {

// ===========================================================================
// signer_traits -- compile-time signing dispatch per (TargetChain, KeyType)
// ===========================================================================

/// Primary template -- must be specialized for each valid (TargetChain, KeyType) pair
template<chain_kind_t TargetChain, chain_key_type_t KeyType>
struct signer_traits;

namespace detail {

/// Sign a keccak digest with an Ethereum key: in-process with the provider's local `em` private key, or through
/// `sign_keccak` for a remote signer such as AWS KMS. Preparing the digest (plain keccak or EIP-191) is the caller's
/// job, done in `signer_traits::prepare`.
///
/// A remote signer's first signature is recovered and compared with the provider's key, so a signer that signs with the
/// wrong key or frames the digest itself is rejected before its signature is used.
inline signature em_sign_keccak(const signature_provider_t& p, const keccak256& digest) {
   if (p.private_key) {
      FC_ASSERT(p.private_key->contains<em::private_key_shim>(),
                "ETH signing requires an EM private key");
      const auto& em_key = p.private_key->get<em::private_key_shim>();
      return signature(signature::storage_type(em_key.sign_keccak256(digest)));
   }

   FC_ASSERT(static_cast<bool>(p.sign_keccak),
             "ETH signing requires a local EM private key or a keccak sign function");
   const signature sig = p.sign_keccak(digest);

   if (!p.self_verified->load(std::memory_order_acquire)) {
      FC_ASSERT(sig.contains<em::signature_shim>(),
                "remote signer returned a non-Ethereum signature");
      const auto recovered = public_key(public_key::storage_type(
         sig.get<em::signature_shim>().recover_eth(digest)));
      FC_ASSERT(recovered == p.public_key,
                "remote signer produced a signature that does not recover to the "
                "provider's public key -- the signer's key or digest framing is wrong");
      p.self_verified->store(true, std::memory_order_release);
   }
   return sig;
}

} // namespace detail

// ---------------------------------------------------------------------------
// (ethereum, ethereum) -- ETH client transaction signing
// Signs: keccak256(raw_bytes) via EM (secp256k1)
// ---------------------------------------------------------------------------
template<>
struct signer_traits<chain_kind_ethereum, chain_key_type_ethereum> {
   using input_type    = std::span<const uint8_t>;
   using prepared_type = keccak256;
   static constexpr bool recoverable = true;

   static prepared_type prepare(input_type data) {
      return keccak256::hash(data);
   }

   static signature do_sign(const signature_provider_t& p, const prepared_type& digest) {
      // Sign with a local em key, or delegate to a remote signer's closure.
      return detail::em_sign_keccak(p, digest);
   }

   static public_key do_recover(const signature& sig, const prepared_type& digest) {
      FC_ASSERT(sig.contains<em::signature_shim>(), "ETH recovery requires an EM signature");
      auto& em_sig = sig.get<em::signature_shim>();
      return public_key(public_key::storage_type(em_sig.recover_eth(digest)));
   }
};

// ---------------------------------------------------------------------------
// (wire, ethereum) -- Wire transactions signed via MetaMask / personal_sign
// Signs: the digest's `signing_text` for a transaction, as an EIP-191 message, via EM (secp256k1)
// ---------------------------------------------------------------------------
template<>
struct signer_traits<chain_kind_wire, chain_key_type_ethereum> {
   using input_type    = sha256;
   using prepared_type = keccak256;
   static constexpr bool recoverable = true;

   static prepared_type prepare(const sha256& digest) {
      return ethereum::hash_signing_text(signing_purpose::transaction, digest);
   }

   static signature do_sign(const signature_provider_t& p, const prepared_type& digest) {
      // Sign with a local em key, or delegate to a remote signer's closure.
      return detail::em_sign_keccak(p, digest);
   }

   static public_key do_recover(const signature& sig, const prepared_type& digest) {
      FC_ASSERT(sig.contains<em::signature_shim>(), "ETH recovery requires an EM signature");
      auto& em_sig = sig.get<em::signature_shim>();
      return public_key(public_key::storage_type(em_sig.recover_eth(digest)));
   }
};

// ---------------------------------------------------------------------------
// (solana, solana) -- Solana client transaction signing
// Signs: raw_bytes via ED25519, with a local key or a remote signer's `sign_raw`
// ---------------------------------------------------------------------------
template<>
struct signer_traits<chain_kind_solana, chain_key_type_solana> {
   using input_type    = std::span<const uint8_t>;
   using prepared_type = std::span<const uint8_t>;
   static constexpr bool recoverable = false;

   static prepared_type prepare(input_type data) {
      return data;
   }

   static signature do_sign(const signature_provider_t& p, prepared_type data) {
      if (p.private_key) {
         FC_ASSERT(p.private_key->contains<ed::private_key_shim>(), "Solana signing requires an ED private key");
         auto& ed_key = p.private_key->get<ed::private_key_shim>();
         return signature(signature::storage_type(ed_key.sign_raw(data.data(), data.size())));
      }

      FC_ASSERT(static_cast<bool>(p.sign_raw),
                "Solana signing requires a local ED private key or a raw sign function");
      const signature sig = p.sign_raw(data);

      // Verify a remote signer's first signature against the provider's key, as `em_sign_keccak` does, so a signer
      // wired to the wrong key or message is rejected before its transaction is sent.
      if (!p.self_verified->load(std::memory_order_acquire)) {
         FC_ASSERT(do_verify(p.public_key, sig, data),
                   "remote signer produced a signature that does not verify against the provider's public key");
         p.self_verified->store(true, std::memory_order_release);
      }
      return sig;
   }

   static bool do_verify(const public_key& pub, const signature& sig, prepared_type data) {
      FC_ASSERT(sig.contains<ed::signature_shim>(), "Solana verification requires an ED signature");
      FC_ASSERT(pub.contains<ed::public_key_shim>(), "Solana verification requires an ED public key");
      auto& ed_sig = sig.get<ed::signature_shim>();
      auto& ed_pub = pub.get<ed::public_key_shim>();
      return ed_sig.verify_solana(data.data(), data.size(), ed_pub);
   }
};

// ===========================================================================
// signer<TargetChain, KeyType> -- typed cross-chain signing wrapper
// ===========================================================================

template<chain_kind_t TargetChain, chain_key_type_t KeyType>
struct signer {
   using traits = signer_traits<TargetChain, KeyType>;

   const signature_provider_t& provider;

   explicit signer(const signature_provider_t& p) : provider(p) {
      FC_ASSERT(p.key_type == KeyType,
         "signer: provider key_type mismatch (expected {}, got {})",
         magic_enum::enum_name(KeyType), magic_enum::enum_name(p.key_type));
   }

   signature sign(typename traits::input_type data) const {
      auto prepared = traits::prepare(data);
      return traits::do_sign(provider, prepared);
   }

   /// Recover public key from signature (recoverable key types only)
   public_key recover(const signature& sig, typename traits::input_type data) const
      requires (traits::recoverable)
   {
      auto prepared = traits::prepare(data);
      return traits::do_recover(sig, prepared);
   }

   /// Verify signature against provider's public key (non-recoverable key types only)
   bool verify(const signature& sig, typename traits::input_type data) const
      requires (!traits::recoverable)
   {
      auto prepared = traits::prepare(data);
      return traits::do_verify(provider.public_key, sig, prepared);
   }
};

// ===========================================================================
// wire_signer -- key-type agnostic signing of WIRE digests
// ===========================================================================

/// Signs a WIRE digest with the provider's key, whatever its type. For an Ethereum key and
/// `signing_purpose::transaction` it makes the signature `wire_eth_signer` makes.
struct wire_signer {
   const signature_provider_t& provider;

   explicit wire_signer(const signature_provider_t& p) : provider(p) {}

   signature sign(const sha256& digest, signing_purpose purpose) const {
      return provider.sign(digest, purpose);
   }
};

// ===========================================================================
// Type aliases
// ===========================================================================

/// Signs Ethereum transactions (keccak256 hash of raw bytes)
using eth_client_signer = signer<chain_kind_ethereum, chain_key_type_ethereum>;

/// Signs Wire transactions with EM keys (`signing_text` as an EIP-191 message)
using wire_eth_signer = signer<chain_kind_wire, chain_key_type_ethereum>;

/// Signs Solana transactions (ED25519 over raw bytes)
using sol_client_signer = signer<chain_kind_solana, chain_key_type_solana>;

} // namespace fc::crypto
