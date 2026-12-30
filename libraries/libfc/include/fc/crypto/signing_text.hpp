#pragma once

#include <fc/crypto/sha256.hpp>

#include <cstdint>
#include <string>

namespace fc {
class variant;
}

namespace fc::crypto {

/// What a signature over a 256-bit digest is for. Ethereum (EM) and Solana (ED) keys sign it as part of their text, see
/// `signing_text`. Every other key type signs the digest alone.
enum class signing_purpose : uint8_t {
   transaction, ///< a WIRE transaction
   message      ///< any other digest
};

/**
 * The text an EM or ED key signs for a digest: "WIRE transaction" or "WIRE message", a line feed, and the digest as 64
 * lowercase hex characters. An ED key signs these bytes. An EM key signs them as an EIP-191 `personal_sign` message.
 *
 * Consensus: `transaction` for transaction signatures, `message` for the `recover_key` and `assert_recover_key` host
 * functions. wire-cdt's `k1_recover_uncompressed` and wire-libraries-ts build the same text.
 */
std::string signing_text(signing_purpose purpose, const sha256& digest);

/// A purpose as its name, `transaction` or `message`.
void to_variant(const signing_purpose& purpose, fc::variant& value);

/// Read a purpose from its name. Anything else is refused, including a null, a number or a bool.
void from_variant(const fc::variant& value, signing_purpose& purpose);

} // namespace fc::crypto
