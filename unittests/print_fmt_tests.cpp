#include <sysio/chain/webassembly/print_args.hpp>
#include <sysio/testing/tester.hpp>

#include "test_utils.hpp"

#include <fmt/format.h>
#include <magic_enum/magic_enum.hpp>

#include <boost/test/unit_test.hpp>

#include <bit>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::testing;
using sysio::chain::webassembly::print_arg_type;
using sysio::test_utils::to_wast_string;

// print_fmt formats only on nodes with contracts_console. A validating_tester's producer prints and its validating node
// does not, so every case here also checks that the call's outcome does not depend on the console.
namespace {

constexpr auto contract = "printer"_n;

/// Where the format string and the packed arguments sit in linear memory. Data segments must end within the initial
/// memory the wasm config allows to be initialized (64 KiB by default).
constexpr uint32_t fmt_offset  = 1024;
constexpr uint32_t args_offset = 2048;

/// The marker print_fmt appends after what it formatted, when the content is malformed.
constexpr std::string_view error_marker = "<print_fmt error: ";

/// Builds packed print_fmt arguments.
class print_args {
 public:
   print_args& i64(int64_t v) { return tagged(print_arg_type::i64, static_cast<uint64_t>(v)); }
   print_args& u64(uint64_t v) { return tagged(print_arg_type::u64, v); }
   print_args& i128(__int128 v) { return tagged(print_arg_type::i128, static_cast<unsigned __int128>(v)); }
   print_args& u128(unsigned __int128 v) { return tagged(print_arg_type::u128, v); }
   print_args& f32(float v) { return tagged(print_arg_type::f32, std::bit_cast<uint32_t>(v)); }
   print_args& f64(double v) { return tagged(print_arg_type::f64, std::bit_cast<uint64_t>(v)); }
   print_args& boolean(uint8_t v) { return tagged(print_arg_type::boolean, v); }
   print_args& character(char v) { return tagged(print_arg_type::character, static_cast<uint8_t>(v)); }
   print_args& str(std::string_view v) { return sized(print_arg_type::string, v); }
   print_args& nm(name v) { return tagged(print_arg_type::name, v.to_uint64_t()); }
   print_args& raw_bytes(std::string_view v) { return sized(print_arg_type::bytes, v); }

   /// A 128-bit float, as its little-endian binary128 bits.
   print_args& f128(uint64_t low, uint64_t high) {
      tag(print_arg_type::f128);
      le(low);
      le(high);
      return *this;
   }

   /// Appends bytes as they are, for malformed input.
   print_args& junk(std::string_view v) {
      data.insert(data.end(), v.begin(), v.end());
      return *this;
   }

   bytes data;

 private:
   void tag(print_arg_type t) { data.push_back(static_cast<char>(magic_enum::enum_integer(t))); }

   template <typename T>
   void le(T v) {
      for (size_t i = 0; i < sizeof(T); ++i)
         data.push_back(static_cast<char>(static_cast<uint8_t>(v >> (8 * i))));
   }

   template <typename T>
   print_args& tagged(print_arg_type t, T v) {
      tag(t);
      le(v);
      return *this;
   }

   print_args& sized(print_arg_type t, std::string_view v) {
      tag(t);
      uint32_t length = static_cast<uint32_t>(v.size());
      do {
         uint8_t b = length & 0x7f;
         length >>= 7;
         if (length)
            b |= 0x80;
         data.push_back(static_cast<char>(b));
      } while (length);
      return junk(v);
   }
};

/// A contract that prints `fmt` with `args` once per action.
std::string print_wast(std::string_view fmt, const bytes& args) {
   const bytes fmt_bytes(fmt.begin(), fmt.end());
   return fmt::format(R"=====(
(module
 (import "env" "print_fmt" (func $print_fmt (param i32 i32 i32 i32)))
 (memory $0 2)
 (data (i32.const {}) "{}")
 (data (i32.const {}) "{}")
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
  (call $print_fmt (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}))
 )
)
)=====",
                      fmt_offset, to_wast_string(fmt_bytes), args_offset, to_wast_string(args), fmt_offset,
                      fmt.size(), args_offset, args.size());
}

struct print_tester : validating_tester {
   print_tester() {
      create_accounts({contract});
      produce_block();
   }

   /// Deploys a contract that prints fmt with args, runs it once, and returns the console text.
   std::string print(std::string_view fmt, const print_args& args = {}) {
      return run(print_wast(fmt, args.data));
   }

   /// Deploys `wast`, runs it once, and returns the console text.
   std::string run(const std::string& wast) {
      set_code(contract, wast.c_str());
      produce_block();
      signed_transaction trx;
      trx.actions.emplace_back(vector<permission_level>{{contract, config::active_name}}, contract, ""_n, bytes{});
      set_transaction_headers(trx);
      trx.sign(get_private_key(contract, "active"), get_chain_id());
      const auto trace = push_transaction(trx);
      produce_block();
      return trace->action_traces.front().console;
   }

   /// Prints, and checks the output is the marker carrying `reason`, after `prefix`.
   void check_error(std::string_view fmt, const print_args& args, std::string_view reason,
                    std::string_view prefix = {}) {
      const std::string out = print(fmt, args);
      BOOST_TEST_CONTEXT("output: " << out) {
         BOOST_CHECK(out.starts_with(prefix));
         const auto marker = out.find(error_marker, prefix.size());
         BOOST_REQUIRE(marker != std::string::npos);
         BOOST_CHECK(out.find(reason, marker) != std::string::npos);
      }
   }
};

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(print_fmt_tests)

BOOST_FIXTURE_TEST_CASE(formats_every_argument_type, print_tester) { try {
   BOOST_CHECK_EQUAL(print("{} {} {} {}", print_args{}.i64(-42).u64(42).i128(-(__int128{1} << 100)).u128(
                                             (static_cast<unsigned __int128>(1) << 127))),
                     "-42 42 -1267650600228229401496703205376 170141183460469231731687303715884105728");
   BOOST_CHECK_EQUAL(print("{} {} {}", print_args{}.f64(1.5).f32(0.25f).f64(-0.0)), "1.5 0.25 -0");
   // 1.5 as binary128: sign 0, exponent 0x3fff, fraction 0x8000... in the high word.
   BOOST_CHECK_EQUAL(print("{}", print_args{}.f128(0, 0x3fff800000000000ULL)), "1.5");
   BOOST_CHECK_EQUAL(print("{} {} {}", print_args{}.boolean(1).boolean(0).character('x')), "true false x");
   BOOST_CHECK_EQUAL(print("{}|{}", print_args{}.str("hello").nm("alice"_n)), "hello|alice");
   BOOST_CHECK_EQUAL(print("{}", print_args{}.raw_bytes(std::string_view("\x01\xab\xff", 3))), "01abff");
   BOOST_CHECK_EQUAL(print("{}", print_args{}.str("")), "");
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(applies_std_format_specs, print_tester) { try {
   BOOST_CHECK_EQUAL(print("[{:>6}] [{:<4}] [{:^7}]", print_args{}.i64(42).nm("bob"_n).str("mid")),
                     "[    42] [bob ] [  mid  ]");
   BOOST_CHECK_EQUAL(print("{:#x} {:08.3f} {:+} {:e}", print_args{}.u64(255).f64(3.14159).i64(7).f64(1500.0)),
                     "0xff 0003.142 +7 1.500000e+03");
   BOOST_CHECK_EQUAL(print("{1}-{0}-{1}", print_args{}.str("a").str("b")), "b-a-b");
   BOOST_CHECK_EQUAL(print("[{:{}}]", print_args{}.i64(5).u64(4)), "[   5]");
   BOOST_CHECK_EQUAL(print("{:?}", print_args{}.str("a\nb")), "\"a\\nb\"");
   BOOST_CHECK_EQUAL(print("{{}} {}", print_args{}.u64(1)), "{} 1");
   BOOST_CHECK_EQUAL(print("plain text"), "plain text");
   // Arguments the format does not use are allowed, as std::format allows them.
   BOOST_CHECK_EQUAL(print("{}", print_args{}.u64(1).u64(2)), "1");
} FC_LOG_AND_RETHROW() }

// The locale flag is dropped, so output never depends on a node's locale.
BOOST_FIXTURE_TEST_CASE(drops_the_locale_flag, print_tester) { try {
   BOOST_CHECK_EQUAL(print("{:L} {:>8L}", print_args{}.u64(1234567).f64(1234.5)), "1234567   1234.5");
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(malformed_arguments_print_a_marker, print_tester) { try {
   check_error("{}", print_args{}.junk("\x7f"), "unknown argument tag 127");
   check_error("{}", print_args{}.junk(std::string_view("\x01\x02\x03", 3)), "truncated arguments");
   check_error("{}", print_args{}.str("abc").junk(std::string_view("\x09\x05", 2)), "truncated arguments");
   check_error("{}", print_args{}.boolean(2), "bool argument must be 0 or 1");
   check_error("{}", print_args{}.junk("\x09\xff\xff\xff\xff\xff"), "argument length is not a varuint32");

   print_args many;
   for (size_t i = 0; i <= webassembly::max_print_args; ++i)
      many.u64(i);
   check_error("{}", many, "more than 128 arguments");

   // The cap is on the bytes arguments of a call together.
   const std::string at_cap(webassembly::max_print_bytes_total, 'b');
   const std::string out = print("{}", print_args{}.raw_bytes(at_cap));
   BOOST_CHECK_EQUAL(out.size(), 2 * webassembly::max_print_bytes_total);
   BOOST_CHECK(out.find(error_marker) == std::string::npos);
   const std::string above(webassembly::max_print_bytes_total + 1, 'b');
   check_error("{}", print_args{}.raw_bytes(above), "bytes arguments above");
   const std::string half(webassembly::max_print_bytes_total / 2 + 1, 'b');
   check_error("{}{}", print_args{}.raw_bytes(half).raw_bytes(half), "bytes arguments above");
} FC_LOG_AND_RETHROW() }

// The format string is capped before any argument is decoded. Zeroed memory reads as plain text, so a format of any
// length can come from memory no data segment fills.
BOOST_FIXTURE_TEST_CASE(format_length_is_capped, print_tester) { try {
   const auto zero_format = [](size_t size) {
      return fmt::format(R"=====(
(module
 (import "env" "print_fmt" (func $print_fmt (param i32 i32 i32 i32)))
 (memory $0 2)
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
  (call $print_fmt (i32.const 0) (i32.const {}) (i32.const 0) (i32.const 0))
 )
)
)=====",
                         size);
   };
   const std::string at_cap = run(zero_format(webassembly::max_print_format));
   BOOST_CHECK_EQUAL(at_cap.size(), webassembly::max_print_format);
   BOOST_CHECK(at_cap.find(error_marker) == std::string::npos);
   const std::string above = run(zero_format(webassembly::max_print_format + 1));
   BOOST_CHECK(above.starts_with(error_marker));
   BOOST_CHECK(above.find("format string above") != std::string::npos);
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(malformed_formats_print_a_marker, print_tester) { try {
   check_error("{", print_args{}.u64(1), "invalid replacement field");
   check_error("a}b", {}, "unmatched '}'");
   check_error("{:d}", print_args{}.str("text"), "invalid");
   check_error("{} {}", print_args{}.u64(1), "argument not found");
   check_error("{:.2}", print_args{}.u64(1), "invalid format specifier");
   check_error("{:Q}", print_args{}.u64(1), "unsupported format spec");
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(widths_and_precisions_are_capped, print_tester) { try {
   const std::string at_cap = print("{:1024}", print_args{}.u64(1));
   BOOST_CHECK_EQUAL(at_cap.size(), webassembly::max_print_width);
   check_error("{:1025}", print_args{}.u64(1), "above 1024");
   check_error("{:.2000f}", print_args{}.f64(1.0), "above 1024");
   check_error("{:{}}", print_args{}.u64(1).u64(1025), "dynamic width or precision");
   check_error("{:{}}", print_args{}.u64(1).str("x"), "dynamic width or precision");
   check_error("{:{}}", print_args{}.u64(1).i64(-1), "dynamic width or precision");
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(output_is_capped, print_tester) { try {
   // Exactly the limit prints whole.
   const std::string half(webassembly::max_print_output / 2, 'x');
   const std::string at_limit = half + half;
   BOOST_CHECK(print("{0}{0}", print_args{}.str(half)) == at_limit);

   // Past it, and when a later field fails with the limit already reached, the text is cut so that it and the marker
   // together stay at the limit.
   const auto check_capped = [](const std::string& out, std::string_view reason) {
      const std::string marker = fmt::format("{}{}>", error_marker, reason);
      BOOST_CHECK_EQUAL(out.size(), webassembly::max_print_output);
      BOOST_REQUIRE(out.ends_with(marker));
      BOOST_CHECK(out.find_first_not_of('x') == out.size() - marker.size());
   };
   check_capped(print("{0}{0}x", print_args{}.str(half)),
                fmt::format("output above {} bytes", webassembly::max_print_output));
   check_capped(print("{0}{0}{1}", print_args{}.str(half)), "argument not found");
} FC_LOG_AND_RETHROW() }

// A string far past the output limit, aligned or not, prints what fits and the marker, and a precision still prints its
// start; quoted with a precision, it counts twice the output limit and prints only the field-work marker. The string is
// 1 MiB of zeroed memory behind its tag and length.
BOOST_FIXTURE_TEST_CASE(oversized_strings_are_capped, print_tester) { try {
   const auto print_oversized = [&](std::string_view format) {
      constexpr uint32_t string_size = 1024 * 1024;
      // The tag and the length, as a varuint32; the string itself is the memory after them.
      const bytes header{static_cast<char>(magic_enum::enum_integer(print_arg_type::string)), '\x80', '\x80', '\x40'};
      return run(fmt::format(R"=====(
(module
 (import "env" "print_fmt" (func $print_fmt (param i32 i32 i32 i32)))
 (memory $0 17)
 (data (i32.const {}) "{}")
 (data (i32.const {}) "{}")
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
  (call $print_fmt (i32.const {}) (i32.const {}) (i32.const {}) (i32.const {}))
 )
)
)=====",
                             fmt_offset, to_wast_string(bytes(format.begin(), format.end())), args_offset,
                             to_wast_string(header), fmt_offset, format.size(), args_offset,
                             header.size() + string_size));
   };
   const std::string marker =
      fmt::format("{}output above {} bytes>", error_marker, webassembly::max_print_output);
   const size_t room = webassembly::max_print_output - marker.size();
   for (const std::string_view format : {"[{}]", "[{:>10}]", "[{:*^70}]"}) {
      BOOST_TEST_CONTEXT("format " << format) {
         BOOST_CHECK(print_oversized(format) == "[" + std::string(room - 1, '\0') + marker);
      }
   }
   const std::string quoted = print_oversized("[{:?}]");
   BOOST_CHECK_EQUAL(quoted.size(), webassembly::max_print_output);
   BOOST_CHECK(quoted.starts_with("[\"\\x00\\x00"));
   BOOST_CHECK(quoted.ends_with(marker));
   BOOST_CHECK(print_oversized("[{:>4.2}]") == std::string_view("[  \0\0]", 6));
   BOOST_CHECK_EQUAL(print_oversized("[{:>6.3?}]"),
                     fmt::format("{}quoted text and float digits above {} bytes in total>", error_marker,
                                 webassembly::max_print_field_work));
} FC_LOG_AND_RETHROW() }

// fmt escapes all of a quoted text even when a precision cuts it, and measures it again for a width or a precision, so
// the text such fields name is limited: each field counts its argument in full, twice with a width or a precision, also
// when fields share one, and also the hex form of a bytes argument. The CDT's print_tests has the same cases for its
// native tester.
BOOST_FIXTURE_TEST_CASE(quoted_text_is_capped, print_tester) { try {
   const auto repeat = [](std::string_view field, size_t count) {
      std::string result;
      for (size_t i = 0; i < count; ++i)
         result += field;
      return result;
   };
   const std::string marker = fmt::format("{}quoted text and float digits above {} bytes in total>", error_marker,
                                          webassembly::max_print_field_work);
   constexpr size_t text_size = 64;
   constexpr size_t most      = webassembly::max_print_field_work / (2 * text_size); // fields with a precision
   const std::string text(text_size, 'w');
   const std::string quoted = "\"" + text + "\"";

   BOOST_CHECK_EQUAL(print("{:.5?}", print_args{}.str(text)), "\"wwww");
   BOOST_CHECK_EQUAL(print(repeat("{0:.2?}", most), print_args{}.str(text)), repeat("\"w", most));
   BOOST_CHECK_EQUAL(print(repeat("{0:.2?}", most + 1), print_args{}.str(text)), marker);
   BOOST_CHECK_EQUAL(print(repeat("{0:.0?}", most + 1), print_args{}.str(text)), marker);
   BOOST_CHECK_EQUAL(print(repeat("{0:.2?}", most) + "{0:1?}", print_args{}.str(text)), marker);
   BOOST_CHECK_EQUAL(print(repeat("{0:>3.{1}?}", most + 1), print_args{}.str(text).u64(1)), marker);
   // Without a width or a precision a quoted field counts its argument once.
   BOOST_CHECK_EQUAL(print(repeat("{0:.0?}", most - 1) + "{0:?}{0:?}", print_args{}.str(text)), quoted + quoted);
   BOOST_CHECK_EQUAL(print(repeat("{0:.0?}", most - 1) + "{0:?}{0:?}{0:?}", print_args{}.str(text)), marker);
   // A width alone also makes a quoted field count twice.
   BOOST_CHECK_EQUAL(print(repeat("{0:.0?}", most - 1) + "{0:1?}", print_args{}.str(text)), quoted);
   BOOST_CHECK_EQUAL(print(repeat("{0:.0?}", most - 1) + "{0:1?}{0:?}", print_args{}.str(text)), marker);
   // Half as many bytes print as that many hex digits.
   BOOST_CHECK_EQUAL(print(repeat("{0:.2?}", most), print_args{}.raw_bytes(std::string(text_size / 2, '\x11'))),
                     repeat("\"1", most));
   BOOST_CHECK_EQUAL(print(repeat("{0:.2?}", most + 1), print_args{}.raw_bytes(std::string(text_size / 2, '\x11'))),
                     marker);
   // Text longer than the output limit counts as 4 KiB, so one quoted field without a width or a precision prints its
   // start; with a precision, 2 KiB of text is the most a field takes.
   const std::string half(webassembly::max_print_field_work / 2, 'w');
   BOOST_CHECK_EQUAL(print("{:.3?}", print_args{}.str(half)), "\"ww");
   BOOST_CHECK_EQUAL(print("{:.3?}", print_args{}.str(half + "w")), marker);
   BOOST_CHECK_EQUAL(print("{:.3?}", print_args{}.str(std::string(5000, 'w'))), marker);

   // Without `?` a field costs no more than it prints, so the output limit is enough.
   BOOST_CHECK_EQUAL(print(repeat("{0:.0}", 2 * most + 1), print_args{}.str(text)), "");
   BOOST_CHECK_EQUAL(print(repeat("{0:.1}", 2 * most + 1), print_args{}.str(text)), std::string(2 * most + 1, 'w'));
   BOOST_CHECK_EQUAL(print("{0:?}{0:.1?}", print_args{}.str("ab")), "\"ab\"\"");
} FC_LOG_AND_RETHROW() }

// A floating-point field counts its precision toward the same limit, whether it is literal or dynamic, and in `f`
// notation also its digits before the point, with 6 for no precision. The CDT's print_tests has the same cases for its
// native tester.
BOOST_FIXTURE_TEST_CASE(float_digits_are_capped_in_total, print_tester) { try {
   const auto repeat = [](std::string_view field, size_t count) {
      std::string result;
      for (size_t i = 0; i < count; ++i)
         result += field;
      return result;
   };
   const auto has_marker = [](const std::string& out) { return out.find(error_marker) != std::string::npos; };
   const std::string marker = fmt::format("{}quoted text and float digits above {} bytes in total>", error_marker,
                                          webassembly::max_print_field_work);
   static_assert(webassembly::max_print_field_work == 4 * webassembly::max_print_width);
   constexpr uint64_t f128_one_high = 0x3fff000000000000; // 1.0
   for (const print_args& one : {print_args{}.f32(1.0f), print_args{}.f64(1.0), print_args{}.f128(0, f128_one_high)}) {
      const print_args args = print_args{one}.u64(webassembly::max_print_width).str("ab");
      BOOST_CHECK_EQUAL(print("{0:.1024}{0:.1024}{0:.1024}{0:.{1}}", args), "1111");
      BOOST_CHECK_EQUAL(print("{0:.1024}{0:.1024}{0:.1024}{0:.{1}}{0:.1}", args), marker);
      BOOST_CHECK_EQUAL(print("{0:.1024}{0:.1024}{0:.1024}{0:.1023}{2:.1?}", args), marker);
      // A field without a precision outside `f` notation, and text that is cut but not quoted, count nothing.
      BOOST_CHECK_EQUAL(print("{0:.1024}{0:.1024}{0:.1024}{0:.{1}}{0}{2:.1}", args), "11111a");
      // In `f` notation the digits before the point count too, and a field without a precision counts 6.
      BOOST_CHECK_EQUAL(print("{0:.1024}{0:.1024}{0:.1024}{0:.1017}{0:f}{0:e}", args), "11111.0000001.000000e+00");
      BOOST_CHECK_EQUAL(print("{0:.1024}{0:.1024}{0:.1024}{0:.1017}{0:F}", args), "11111.000000");
      BOOST_CHECK_EQUAL(print("{0:.1024}{0:.1024}{0:.1024}{0:.1018}{0:f}", args), marker);
      BOOST_CHECK_EQUAL(print("{0:.1024}{0:.1024}{0:.1024}{0:.1022}{0:.0f}{0:.0F}", args), "111111");
      BOOST_CHECK_EQUAL(print("{0:.1024}{0:.1024}{0:.1024}{0:.1023}{0:.0f}{0:.0F}", args), marker);
   }
   // 1e308 has 309 digits before the point: thirteen `{:.0f}` fields count 4017, fourteen 4326.
   constexpr size_t largest_double_digits = 309;
   BOOST_CHECK_EQUAL(print(repeat("{0:.0f}", 13), print_args{}.f64(1e308)).size(), 13 * largest_double_digits);
   BOOST_CHECK_EQUAL(print(repeat("{0:.0f}", 14), print_args{}.f64(1e308)), marker);
   BOOST_CHECK(!has_marker(print(repeat("{0:.1000f}", 4), print_args{}.f64(1.0))));
   BOOST_CHECK_EQUAL(print(repeat("{0:.1000f}", 4), print_args{}.f64(1e30)), marker);
   // The largest float has 39, and infinity none.
   const print_args with_float = print_args{}.f64(1.0).f32(std::numeric_limits<float>::max());
   BOOST_CHECK(!has_marker(print("{0:.1024}{0:.1024}{0:.1024}{1:.985f}", with_float)));
   BOOST_CHECK_EQUAL(print("{0:.1024}{0:.1024}{0:.1024}{1:.986f}", with_float), marker);
   BOOST_CHECK_EQUAL(print("{0:.1024}{0:.1024}{0:.1024}{0:.1024f}",
                           print_args{}.f64(std::numeric_limits<double>::infinity())),
                     "infinfinfinf");
} FC_LOG_AND_RETHROW() }

// `{:c}` takes an integer from 0 to 255 and refuses any other. A quoted char above 0x7f prints as an escape on every
// target, and counts as one column like any char.
BOOST_FIXTURE_TEST_CASE(char_presentations, print_tester) { try {
   BOOST_CHECK_EQUAL(print("{:c}|{:04c}|{:c}{:c}", print_args{}.i64(255).u64(65).i128(66).u128(67)), "\xff|000A|BC");
   const std::string marker = fmt::format("{}{{:c}} needs an integer in [0, {}]>", error_marker,
                                          webassembly::max_print_char_code);
   for (const print_args& outside : {print_args{}.i64(-1), print_args{}.i64(256), print_args{}.u64(321),
                                     print_args{}.i128(-1), print_args{}.u128(256)})
      BOOST_CHECK_EQUAL(print("{:c}", outside), marker);
   BOOST_CHECK_EQUAL(print("{:?}|{:>3?}|{:*<3?}|{:?}",
                           print_args{}.character('\xa1').character('\x80').character('\xff').character('\x7f')),
                     "'\\xa1'|  '\\x80'|'\\xff'**|'\\x7f'");
} FC_LOG_AND_RETHROW() }

// The two spans are bounds-checked by the VM on every node, so a bad pointer aborts whether or not the node prints.
BOOST_FIXTURE_TEST_CASE(out_of_bounds_spans_abort, print_tester) { try {
   set_code(contract, R"=====(
(module
 (import "env" "print_fmt" (func $print_fmt (param i32 i32 i32 i32)))
 (memory $0 1)
 (export "apply" (func $apply))
 (func $apply (param $0 i64) (param $1 i64) (param $2 i64)
  (call $print_fmt (i32.const 65530) (i32.const 64) (i32.const 0) (i32.const 0))
 )
)
)=====");
   produce_block();
   signed_transaction trx;
   trx.actions.emplace_back(vector<permission_level>{{contract, config::active_name}}, contract, ""_n, bytes{});
   set_transaction_headers(trx);
   trx.sign(get_private_key(contract, "active"), get_chain_id());
   BOOST_CHECK_THROW(push_transaction(trx), wasm_exception);
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_SUITE_END()
