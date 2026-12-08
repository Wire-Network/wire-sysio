#pragma once
/**
 * @file evm_address.hpp
 * @brief Shared validation and derivation helpers for canonical EVM addresses.
 */

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include <sysio/crypto_ext.hpp>

namespace sysio::opp {

/** Number of bytes in a canonical EVM address. */
inline constexpr std::size_t evm_address_size = 20;

/** Prefix of an EVM address written as hex text. */
inline constexpr std::string_view evm_address_hex_prefix = "0x";

/** Number of bytes in an uncompressed SEC1 secp256k1 public key. */
inline constexpr std::size_t evm_uncompressed_public_key_size = 65;

/** SEC1 prefix identifying an uncompressed public key. */
inline constexpr std::uint8_t evm_uncompressed_public_key_prefix = 0x04;

/**
 * Derive the canonical EVM address from an uncompressed SEC1 secp256k1 public key.
 *
 * The address is the trailing 20 bytes of keccak256(X || Y). Invalid length or prefix returns
 * `std::nullopt` so trust-OPP callers can soft-drop malformed input without aborting dispatch.
 *
 * @param public_key Pointer to the SEC1-encoded public-key bytes.
 * @param public_key_size Number of bytes available at `public_key`.
 * @return The canonical 20-byte address, or `std::nullopt` when the key is not uncompressed SEC1.
 */
inline std::optional<std::vector<char>> evm_address_from_uncompressed_key(
   const char* public_key, std::size_t public_key_size) {
   if (public_key_size != evm_uncompressed_public_key_size
       || static_cast<std::uint8_t>(public_key[0]) != evm_uncompressed_public_key_prefix) {
      return std::nullopt;
   }

   const auto hash = keccak(public_key + 1, public_key_size - 1).extract_as_byte_array();
   return std::vector<char>(hash.end() - evm_address_size, hash.end());
}

/**
 * Decode an EVM address from `0x`-prefixed hex text of either letter case.
 *
 * @param text The address as `sysio.chains` stores it.
 * @return The 20 address bytes, or `std::nullopt` when the text is not such an address.
 */
inline std::optional<std::vector<char>> evm_address_from_hex(std::string_view text) {
   constexpr std::size_t digits_per_byte = 2;
   constexpr unsigned bits_per_digit = 4;
   if (!text.starts_with(evm_address_hex_prefix)) return std::nullopt;
   text.remove_prefix(evm_address_hex_prefix.size());
   if (text.size() != evm_address_size * digits_per_byte) return std::nullopt;

   std::vector<char> address(evm_address_size);
   for (std::size_t i = 0; i < text.size(); ++i) {
      const char digit = text[i];
      unsigned value;
      if (digit >= '0' && digit <= '9') value = digit - '0';
      else if (digit >= 'a' && digit <= 'f') value = digit - 'a' + 10;
      else if (digit >= 'A' && digit <= 'F') value = digit - 'A' + 10;
      else return std::nullopt;
      auto& byte = address[i / digits_per_byte];
      byte = static_cast<char>((static_cast<std::uint8_t>(byte) << bits_per_digit) | value);
   }
   return address;
}

} // namespace sysio::opp
