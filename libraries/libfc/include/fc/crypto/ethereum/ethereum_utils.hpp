#pragma once

#include <fc/crypto/keccak256.hpp>
#include <fc/crypto/elliptic_em.hpp>
#include <fc/crypto/signing_text.hpp>

#include <string>
#include <vector>
#include <span>

// Forward declarations in the case of circular dependencies
namespace fc::em {
   class public_key;
   class private_key;
}

/**
 * Utilities for interacting with ethereum keys
 */
namespace fc::crypto::ethereum {

/**
 * Accepted hex-string lengths for an EM public key. Bare 32-byte x-only (64
 * hex chars) is intentionally excluded: y-parity cannot be recovered from x
 * alone, so the parser has no way to select the correct curve point and
 * previously defaulted to even y — silently producing the wrong key whenever
 * the caller's real key had odd parity. Callers should supply 66-char
 * compressed (0x02/0x03 + x), 128-char uncompressed (x||y), or 130-char
 * uncompressed with 0x04 prefix.
 */
constexpr std::array public_key_string_lengths = {66,128,130};

/**
 * Standard Ethereum message prefix used for signing according to EIP-155
 */
constexpr std::string_view crc155_message_prefix{"\x19" "Ethereum Signed Message:\n"};

/**
 * Pre-EIP-155 Ethereum signature `v` offset (Yellow Paper Appendix F): the
 * recovery byte is `27 + recovery_id`. The raw signing path used by the
 * cranker / outpost client and the AWS KMS signer both pack `v` this way; the
 * EIP-1559 typed-tx encoder strips it back to the bare recovery id. Keep this
 * the single definition of the offset so the packing and unpacking sides
 * cannot drift apart.
 */
constexpr unsigned char v_offset = 27;

/**
 * Removes '0x' prefix and leading zeros from a hex string
 * @param hex The hex string to trim
 * @return The trimmed hex string
 */
std::string trim(const std::string& hex);

/**
 * Calls `trim` and then checks if the size is 66 or 130, in
 * which case it removes the first hex byte (2 characters),
 * used to denote the public key data type,
 * 0x02 - compressed, Y = even
 * 0x03 - compressed, Y = odd
 * 0x04 - uncompressed
 *
 * @param hex The public key hex string to trim
 * @return The trimmed public key hex string
 */
std::string trim_public_key(const std::string& hex);

/**
 * Converts a byte vector to its hexadecimal string representation
 * @param bytes The byte vector to convert
 * @return Hexadecimal string representation
 */
std::string bytes_to_hex(const std::vector<uint8_t>& bytes);

/**
 * Converts a hexadecimal string to its byte vector representation
 * @param hex The hex string to convert
 * @return Byte vector representation
 */
std::vector<uint8_t> hex_to_bytes(const std::string& hex);

/**
 * Converts a string view to a span of const uint8_t
 * @param sv The string view to convert
 * @return Span of const uint8_t
 */
inline std::span<const uint8_t> to_uint8_span(std::string_view sv) {
   return {reinterpret_cast<const uint8_t*>(sv.data()), sv.size()};
}

inline std::string hash_to_hex(const fc::crypto::keccak256& hash, bool add_prefix = false) {
   auto hex = hash.str();
   if (add_prefix && !hex.starts_with("0x"))
      hex = "0x" + hex;
   return hex;
}

/**
 * Creates an Ethereum signed message hash from a message payload.
 * Calls keccak256::hash(payload)
 * @param payload The message payload to hash
 * @return The message hash
 */
fc::crypto::keccak256 hash_message(std::span<const uint8_t> payload);

/**
 * Hashes a message with the EIP-191 personal-sign prefix:
 *   keccak256("\x19Ethereum Signed Message:\n" + len(payload) + payload)
 *
 * This is the standard used by eth_sign / personal_sign (e.g. MetaMask).
 *
 * @param payload The message payload to hash
 * @return The EIP-191 prefixed keccak256 hash
 */
fc::crypto::keccak256 hash_user_message(std::span<const uint8_t> payload);

/// The hash an Ethereum key signs for a WIRE digest: `hash_user_message` over the digest's `signing_text`.
fc::crypto::keccak256 hash_signing_text(signing_purpose purpose, const fc::sha256& digest);

/**
 * Parses a hexadecimal public key string into a public key object
 * @param pubkey_hex The public key in hexadecimal format
 * @return The parsed public key object
 */
fc::em::public_key to_em_public_key(const std::string& pubkey_hex);

fc::em::private_key to_em_private_key(const std::string& privkey_hex);
fc::em::compact_signature to_em_signature(const std::string& signature_hex);
}

#include <fc/crypto/elliptic_em.hpp>
