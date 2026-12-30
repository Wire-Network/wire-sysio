#pragma once

#include <fc/crypto/public_key.hpp>
#include <fc/crypto/sha256.hpp>
#include <fc/crypto/signature.hpp>
#include <fc/exception/exception.hpp>
#include <fc/io/raw.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/// Rewrites r, s and the recovery header of packed ECDSA signatures (K1, R1, WebAuthn and EM), for tests of what
/// signature recovery accepts. Shared by test_fc and unit_test.
namespace ecdsa_forms {

using sig_type = fc::crypto::signature::sig_type;

/// A big-endian 256-bit scalar.
using scalar = std::array<uint8_t, 32>;

/// Group order n of secp256k1, the curve of K1 and EM signatures.
inline constexpr scalar secp256k1_order{0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
                                        0xff, 0xff, 0xff, 0xff, 0xfe, 0xba, 0xae, 0xdc, 0xe6, 0xaf, 0x48,
                                        0xa0, 0x3b, 0xbf, 0xd2, 0x5e, 0x8c, 0xd0, 0x36, 0x41, 0x41};

/// Group order n of secp256r1, the curve of R1 and WebAuthn signatures.
inline constexpr scalar secp256r1_order{0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff,
                                        0xff, 0xff, 0xff, 0xff, 0xff, 0xbc, 0xe6, 0xfa, 0xad, 0xa7, 0x17,
                                        0x9e, 0x84, 0xf3, 0xb9, 0xca, 0xc2, 0xfc, 0x63, 0x25, 0x51};

/// The recovery header less its recovery id and compressed-key flag.
inline constexpr uint8_t header_base = 27;

/// Bytes of the variant index in front of a packed signature, and of the recovery header.
inline constexpr size_t variant_index_size = 1;
inline constexpr size_t header_size        = 1;

/// Bytes of r and of s.
inline constexpr size_t scalar_size = sizeof(scalar);

/// Part of the message R1 and WebAuthn recovery fails with when r or s is outside [1, n-1].
inline constexpr std::string_view range_error = "outside [1, n-1]";

/// The two scalars of a signature.
enum class part { r, s };

/// @return the scalar @p value
constexpr scalar small_scalar(uint8_t value) {
   scalar result{};
   result.back() = value;
   return result;
}

/// @return a - b, for a not below b
constexpr scalar subtract(const scalar& a, const scalar& b) {
   constexpr int byte_range = 256;
   scalar result{};
   int borrow = 0;
   for (size_t i = a.size(); i-- > 0;) {
      int digit = int{a[i]} - int{b[i]} - borrow;
      borrow = digit < 0 ? 1 : 0;
      result[i] = static_cast<uint8_t>(digit + borrow * byte_range);
   }
   return result;
}

/// @return the group order of the curve a signature of @p type is on
inline const scalar& order_of(sig_type type) {
   switch (type) {
      case sig_type::k1:
      case sig_type::em:
         return secp256k1_order;
      case sig_type::r1:
      case sig_type::wa:
         return secp256r1_order;
      default:
         FC_THROW("not an ECDSA signature type");
   }
}

/// Where the recovery header, r and s of a packed signature start.
struct layout {
   size_t header;
   size_t r;
   size_t s;
};

/// @return the layout of a packed signature of @p type: K1, R1 and WebAuthn put the header in front of r and s,
///         EM puts it after them
inline layout layout_of(sig_type type) {
   switch (type) {
      case sig_type::k1:
      case sig_type::r1:
      case sig_type::wa:
         return {variant_index_size, variant_index_size + header_size, variant_index_size + header_size + scalar_size};
      case sig_type::em:
         return {variant_index_size + 2 * scalar_size, variant_index_size, variant_index_size + scalar_size};
      default:
         FC_THROW("not an ECDSA signature type");
   }
}

/// @return r or s of the packed signature @p packed of @p type
inline scalar get(const std::vector<char>& packed, sig_type type, part which) {
   const layout at = layout_of(type);
   const size_t offset = which == part::r ? at.r : at.s;
   scalar result{};
   for (size_t i = 0; i < result.size(); ++i)
      result[i] = static_cast<uint8_t>(packed.at(offset + i));
   return result;
}

/// @return @p packed with r or s replaced by @p value
inline std::vector<char> with(std::vector<char> packed, sig_type type, part which, const scalar& value) {
   const layout at = layout_of(type);
   const size_t offset = which == part::r ? at.r : at.s;
   for (size_t i = 0; i < value.size(); ++i)
      packed.at(offset + i) = static_cast<char>(value[i]);
   return packed;
}

/// @return the other signature by the same key over the same digest: s negated modulo the group order, with the
///         parity of the recovery id flipped
inline std::vector<char> high_s_form(const std::vector<char>& packed, sig_type type) {
   std::vector<char> result = with(packed, type, part::s, subtract(order_of(type), get(packed, type, part::s)));
   char& header = result.at(layout_of(type).header);
   header = static_cast<char>(header_base + ((static_cast<uint8_t>(header) - header_base) ^ 1));
   return result;
}

/// @return the detail of the exception recovering a key from the packed signature @p packed over @p digest throws,
///         or an empty string when a key recovers
inline std::string recovery_error(const std::vector<char>& packed, const fc::sha256& digest) {
   try {
      fc::crypto::public_key::recover(fc::raw::unpack<fc::crypto::signature>(packed), digest,
                                      fc::crypto::signing_purpose::message);
      return {};
   } catch (const fc::exception& e) {
      return e.to_detail_string();
   }
}

} // namespace ecdsa_forms
