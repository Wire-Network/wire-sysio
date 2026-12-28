// Copyright (c) 2014-2024 The Bitcoin Core developers
// Copyright (c) 2009-2010 Satoshi Nakamoto
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.
//
// Base58 encode/decode without OpenSSL BIGNUM. The text format, whitespace
// handling and leading zeros follow Bitcoin Core's src/base58.cpp. The
// conversions work on limbs of several digits or bytes.

#include <fc/crypto/base58.hpp>
#include <fc/exception/exception.hpp>
#include <fc/int128.hpp>

#include <boost/container/small_vector.hpp>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

/// Alphabet used for base58 encoding (no 0OIl to avoid visually similar glyphs).
constexpr const char* b58_alphabet =
   "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";

/// Limbs held without touching the heap: enough for 128 bytes in either direction. Signatures have 65 bytes, public
/// keys 33 and private keys 32, each with a 4-byte checksum.
constexpr size_t inline_limbs = 40;

/// Digits converted at a time when decoding: 58^10 is the largest power of 58 a uint64_t holds.
constexpr size_t digits_per_chunk = 10;

/// Digits in one 32-bit limb when encoding, and the base such limbs have.
constexpr size_t   digits_per_limb = 5;
constexpr uint64_t limb_base       = 58ull * 58 * 58 * 58 * 58;

/// Bytes converted at a time when encoding, and those between two yields.
constexpr size_t bytes_per_chunk = 4;
constexpr size_t bytes_per_yield = 64;

/// Reverse lookup table: maps an ASCII byte to its base58 digit value, or -1
/// if the byte is not a valid base58 character. Sized at 256 so any unsigned
/// byte indexes safely.
constexpr int8_t b58_reverse[256] = {
   -1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,
   -1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,
   -1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,
   -1, 0, 1, 2, 3, 4, 5, 6,  7, 8,-1,-1,-1,-1,-1,-1,
   -1, 9,10,11,12,13,14,15, 16,-1,17,18,19,20,21,-1,
   22,23,24,25,26,27,28,29, 30,31,32,-1,-1,-1,-1,-1,
   -1,33,34,35,36,37,38,39, 40,41,42,43,-1,44,45,46,
   47,48,49,50,51,52,53,54, 55,56,57,-1,-1,-1,-1,-1,
   -1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,
   -1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,
   -1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,
   -1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,
   -1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,
   -1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,
   -1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,
   -1,-1,-1,-1,-1,-1,-1,-1, -1,-1,-1,-1,-1,-1,-1,-1,
};

/// Encode the byte range [pbegin, pend) as a base58 string.
///
/// The bytes are read as a big-endian integer into limbs of base 58^5, least significant first, four bytes at a time.
/// Leading zero bytes become leading '1' characters.
///
/// `yield` is called on entry, every bytes_per_yield input bytes, and after the conversion.
std::string encode_base58(const char* pbegin, const char* pend, const fc::yield_function_t& yield) {
   yield();
   const char* first = std::find_if(pbegin, pend, [](char c) { return c != 0; });
   const size_t zeroes = static_cast<size_t>(first - pbegin);

   boost::container::small_vector<uint32_t, inline_limbs> limbs;
   limbs.reserve(fc::max_base58_size(static_cast<size_t>(pend - first)) / digits_per_limb + 1);
   size_t since_yield = 0;
   while (first != pend) {
      const size_t bytes = std::min(bytes_per_chunk, static_cast<size_t>(pend - first));
      uint64_t carry = 0;
      for (size_t i = 0; i < bytes; ++i)
         carry = carry << 8 | static_cast<unsigned char>(*first++);
      // limbs = limbs * 256^bytes + chunk; a limb is below 2^30, so no step passes 64 bits.
      for (uint32_t& limb : limbs) {
         carry += static_cast<uint64_t>(limb) << (8 * bytes);
         limb = static_cast<uint32_t>(carry % limb_base);
         carry /= limb_base;
      }
      for (; carry != 0; carry /= limb_base)
         limbs.push_back(static_cast<uint32_t>(carry % limb_base));

      since_yield += bytes;
      if (since_yield >= bytes_per_yield) {
         yield();
         since_yield = 0;
      }
   }
   yield();

   std::string str;
   str.reserve(zeroes + limbs.size() * digits_per_limb);
   for (uint32_t limb : limbs) {
      for (size_t i = 0; i < digits_per_limb; ++i, limb /= 58)
         str += b58_alphabet[limb % 58];
   }
   str.resize(str.find_last_not_of(b58_alphabet[0]) + 1);
   str.append(zeroes, b58_alphabet[0]);
   std::reverse(str.begin(), str.end());
   return str;
}

/// Decode a base58-encoded NUL-terminated string into a byte vector. Whitespace around the digits is skipped.
/// Returns false on invalid input (unknown character, trailing garbage).
///
/// The digits are read into 64-bit limbs, least significant first, ten at a time.
bool decode_base58(const char* psz, std::vector<unsigned char>& vch) {
   vch.clear();
   while (*psz && std::isspace(static_cast<unsigned char>(*psz)))
      ++psz;
   size_t zeroes = 0;
   while (*psz == b58_alphabet[0]) {
      ++zeroes;
      ++psz;
   }

   boost::container::small_vector<uint64_t, inline_limbs> limbs;
   while (*psz && !std::isspace(static_cast<unsigned char>(*psz))) {
      uint64_t scale = 1;
      uint64_t chunk = 0;
      for (size_t i = 0; i < digits_per_chunk && *psz && !std::isspace(static_cast<unsigned char>(*psz)); ++i, ++psz) {
         const int digit = b58_reverse[static_cast<unsigned char>(*psz)];
         if (digit < 0)
            return false;
         scale *= 58;
         chunk = chunk * 58 + static_cast<uint64_t>(digit);
      }
      // limbs = limbs * scale + chunk
      fc::uint128 carry = chunk;
      for (uint64_t& limb : limbs) {
         carry += static_cast<fc::uint128>(limb) * scale;
         limb = static_cast<uint64_t>(carry);
         carry >>= 64;
      }
      if (carry != 0)
         limbs.push_back(static_cast<uint64_t>(carry));
   }
   while (std::isspace(static_cast<unsigned char>(*psz)))
      ++psz;
   if (*psz != 0)
      return false;

   // Least significant byte first, then reversed.
   vch.reserve(limbs.size() * sizeof(uint64_t) + zeroes);
   for (uint64_t limb : limbs) {
      for (size_t i = 0; i < sizeof(uint64_t); ++i, limb >>= 8)
         vch.push_back(static_cast<unsigned char>(limb));
   }
   while (!vch.empty() && vch.back() == 0)
      vch.pop_back();
   vch.insert(vch.end(), zeroes, 0);
   std::ranges::reverse(vch);
   return true;
}

} // namespace

namespace fc {

std::string to_base58(const char* d, size_t s, const fc::yield_function_t& yield) {
   // Empty input encodes to an empty string. Return directly rather than
   // forming d + s: that is undefined behavior when d is null (an empty
   // std::vector's data() is permitted to return nullptr), and there is no
   // work to interrupt, so no yield is needed. A null pointer paired with a
   // non-zero length is a caller bug and is rejected rather than turned into
   // an invalid [d, d + s) range.
   if (s == 0)
      return std::string();
   FC_ASSERT(d != nullptr, "to_base58 called with null data pointer and non-zero length {}", s);
   return encode_base58(d, d + s, yield);
}

std::string to_base58(const std::vector<char>& d, const fc::yield_function_t& yield) {
   if (d.empty())
      return std::string();
   return to_base58(d.data(), d.size(), yield);
}

std::vector<char> from_base58(const std::string& base58_str) {
   std::vector<unsigned char> out;
   if (!decode_base58(base58_str.c_str(), out)) {
      FC_THROW_EXCEPTION(parse_error_exception, "Unable to decode base58 string {}", base58_str);
   }
   // Range constructor converts each unsigned char to char value-by-value,
   // avoiding a reinterpret_cast of the underlying pointer.
   return std::vector<char>(out.begin(), out.end());
}

size_t from_base58(const std::string& base58_str, char* out_data, size_t out_data_len) {
   std::vector<unsigned char> out;
   if (!decode_base58(base58_str.c_str(), out)) {
      FC_THROW_EXCEPTION(parse_error_exception, "Unable to decode base58 string {}", base58_str);
   }
   FC_ASSERT(out.size() <= out_data_len);
   std::memcpy(out_data, out.data(), out.size());
   return out.size();
}

} // namespace fc
