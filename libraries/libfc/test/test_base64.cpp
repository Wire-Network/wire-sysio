#include <boost/test/unit_test.hpp>

#include <fc/crypto/base64.hpp>
#include <fc/exception/exception.hpp>

#include <array>
#include <climits>
#include <string>
#include <string_view>
#include <vector>

using namespace fc;
using namespace std::literals;

namespace {
/// Bytes whose unpadded URL encoding is longer than every input the length tests decode.
constexpr std::string_view decoded_bytes = "abcdefg";

/// Longest input the length tests decode.
constexpr size_t max_tested_length = 9;

/// Characters of a base64 group, and the bits one character holds.
constexpr size_t group_size    = 4;
constexpr size_t bits_per_char = 6;

/// A character neither alphabet has.
constexpr char invalid_char = '$';

constexpr auto truncated_error = "encountered truncated base64 group";
constexpr auto character_error = "encountered non-base64 character";

std::vector<char> decode_standard(const std::string& s) { return base64_decode(s); }
std::vector<char> decode_standard_view(const std::string& s) { return base64_decode(std::string_view{s}); }
std::vector<char> decode_url(const std::string& s) { return base64url_decode(s); }

/// Every decoder; decoded_bytes encodes to the same characters in both alphabets.
constexpr std::array decoders{decode_standard, decode_standard_view, decode_url};

/// @return whether @p e is an fc::exception whose detail has @p message
bool has_message(const fc::exception& e, std::string_view message) {
   return e.to_detail_string().find(message) != std::string::npos;
}
} // namespace

BOOST_AUTO_TEST_SUITE(base64)

BOOST_AUTO_TEST_CASE(base64enc) try {
   auto input = "abc123$&()'?\xb4\xf5\x01\xfa~a"s;
   auto expected_output = "YWJjMTIzJCYoKSc/tPUB+n5h"s;

   BOOST_CHECK_EQUAL(expected_output, base64_encode(input));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(base64urlenc) try {
   auto input = "abc123$&()'?\xb4\xf5\x01\xfa~a"s;
   auto expected_output = "YWJjMTIzJCYoKSc_tPUB-n5h"s;

   BOOST_CHECK_EQUAL(expected_output, base64url_encode(input));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(base64dec) try {
   auto input = "YWJjMTIzJCYoKSc/tPUB+n5h"s;
   auto expected_output = "abc123$&()'?\xb4\xf5\x01\xfa~a"s;

   std::vector<char> b64 = base64_decode(input);
   BOOST_CHECK_EQUAL(expected_output, std::string_view(b64.begin(), b64.end()));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(base64urldec) try {
   auto input = "YWJjMTIzJCYoKSc_tPUB-n5h"s;
   auto expected_output = "abc123$&()'?\xb4\xf5\x01\xfa~a"s;

   std::vector<char> b64 = base64url_decode(input);
   BOOST_CHECK_EQUAL(expected_output, std::string_view(b64.begin(), b64.end()));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(base64dec_extraequals) try {
   auto input = "YWJjMTIzJCYoKSc/tPUB+n5h========="s;
   auto expected_output = "abc123$&()'?\xb4\xf5\x01\xfa~a"s;

   std::vector<char> b64 = base64_decode(input);
   BOOST_CHECK_EQUAL(expected_output, std::string_view(b64.begin(), b64.end()));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(base64dec_bad_stuff) try {
   auto input = "YWJjMTIzJCYoKSc/tPU$B+n5h="s;

   BOOST_CHECK_EXCEPTION(base64_decode(input), fc::exception, [](const fc::exception& e) {
      return e.to_detail_string().find("encountered non-base64 character") != std::string::npos;
   });
} FC_LOG_AND_RETHROW();

// A lone character in the last group holds six bits, less than a byte, so a length of 1 modulo 4 is refused. Every
// other length decodes to the bytes its characters hold.
BOOST_AUTO_TEST_CASE(base64dec_every_length) try {
   const std::string encoded = base64url_encode(std::string{decoded_bytes});
   BOOST_REQUIRE_GT(encoded.size(), max_tested_length);

   for (size_t length = 0; length <= max_tested_length; ++length) {
      const std::string input = encoded.substr(0, length);
      for (size_t d = 0; d < decoders.size(); ++d) {
         BOOST_TEST_CONTEXT("\"" << input << "\", decoder " << d) {
            if (length % group_size == 1) {
               BOOST_CHECK_EXCEPTION(decoders[d](input), fc::exception,
                                     [](const fc::exception& e) { return has_message(e, truncated_error); });
            } else {
               const std::vector<char> decoded = decoders[d](input);
               BOOST_CHECK_EQUAL(std::string_view(decoded.data(), decoded.size()),
                                 decoded_bytes.substr(0, length * bits_per_char / CHAR_BIT));
            }
         }
      }
   }
} FC_LOG_AND_RETHROW();

// A character outside the alphabet is refused at every position of every length, except where it is the lone
// character of the last group, which is refused as a truncated group.
BOOST_AUTO_TEST_CASE(base64dec_invalid_character_at_every_position) try {
   const std::string encoded = base64url_encode(std::string{decoded_bytes});

   for (size_t length = 1; length <= max_tested_length; ++length) {
      for (size_t position = 0; position < length; ++position) {
         std::string input = encoded.substr(0, length);
         input[position] = invalid_char;
         const bool lone_last = length % group_size == 1 && position == length - 1;
         const std::string_view expected = lone_last ? truncated_error : character_error;
         for (size_t d = 0; d < decoders.size(); ++d) {
            BOOST_TEST_CONTEXT("\"" << input << "\", decoder " << d) {
               BOOST_CHECK_EXCEPTION(decoders[d](input), fc::exception,
                                     [&](const fc::exception& e) { return has_message(e, expected); });
            }
         }
      }
   }
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_SUITE_END()