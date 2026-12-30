#include <boost/test/unit_test.hpp>

#include <fc/container/flat.hpp>
#include <fc/io/json.hpp>
#include <fc/exception/exception.hpp>
#include <fc/filesystem.hpp>
#include <fc/reflect/variant.hpp>
#include <fc/variant_object.hpp>

#include <filesystem>
#include <functional>

using namespace fc;

namespace json_log_test {
/// Counts its conversions to variant, and runs `on_convert` in each.
struct tracked {
   inline static size_t                conversions = 0;
   inline static std::function<void()> on_convert;

   uint32_t id = 0;

   friend bool operator<(const tracked& a, const tracked& b) { return a.id < b.id; }
};

inline void to_variant(const tracked& t, fc::variant& v) {
   ++tracked::conversions;
   if (tracked::on_convert)
      tracked::on_convert();
   v = t.id;
}

struct holder {
   std::string          name;
   std::vector<tracked> items;
};

/// Has a to_variant that takes a yield, as the key and signature types do. Runs `before_yield`, yields, and then sets
/// `finished`.
struct yielding {
   std::function<void()> before_yield;
   mutable bool          finished = false;
};

inline void to_variant(const yielding& y, fc::variant& v, const fc::yield_function_t& yield = {}) {
   y.before_yield();
   yield();
   y.finished = true;
   v = true;
}

/// `count` items with ids from 0, and no conversions counted yet.
std::vector<tracked> make_items(uint32_t count) {
   std::vector<tracked> items(count);
   for (uint32_t i = 0; i < count; ++i)
      items[i].id = i;
   tracked::conversions = 0;
   tracked::on_convert  = nullptr;
   return items;
}
} // namespace json_log_test

FC_REFLECT(json_log_test::holder, (name)(items))

BOOST_AUTO_TEST_SUITE(json_test_suite)

namespace json_test_util {
   constexpr size_t exception_limit_size = 250;

   const json::yield_function_t yield_deadline_exception_at_start = [](size_t s) {
      FC_CHECK_DEADLINE(fc::time_point::now() - fc::milliseconds(1));
   };

   const json::yield_function_t yield_deadline_exception_in_mid = [](size_t s) {
      if (s >= exception_limit_size) {
         throw fc::timeout_exception(fc::exception_code::timeout_exception_code, "timeout_exception", "execution timed out" );
      }
   };

   const json::yield_function_t yield_length_exception = [](size_t s) {
      FC_ASSERT( s <= exception_limit_size );
   };

   const json::yield_function_t yield_no_limitation = [](size_t s) {
      // no limitation
   };

   const auto time_except_verf_func = [](const fc::timeout_exception& ex) -> bool {
      return (static_cast<int>(ex.code_value) == static_cast<int>(fc::exception_code::timeout_exception_code));
   };

   const auto length_limit_except_verf_func = [](const fc::assert_exception& ex) -> bool {
      return (static_cast<int>(ex.code_value) == static_cast<int>(fc::exception_code::assert_exception_code));
   };

   constexpr size_t repeat_char_num = 512;
   const std::string repeat_chars(repeat_char_num, 'a');
   const std::string escape_input_str = "\\b\\f\\n\\r\\t-\\-\\\\-\\x0\\x01\\x02\\x03\\x04\\x05\\x06\\x07\\x08\\x09\\x0a\\x0b\\x0c\\x0d\\x0e\\x0f"  \
                                   "\\x10\\x11\\x12\\x13\\x14\\x15\\x16\\x17\\x18\\x19\\x1a\\x1b\\x1c\\x1d\\x1e\\x1f-" + repeat_chars;

}  // namespace json_test_util

BOOST_AUTO_TEST_CASE(to_string_test)
{
   {  // to_string( const variant& v, const fc::time_point& deadline, const uint64_t max_len = max_length_limit );
      {
         variant v(json_test_util::escape_input_str);
         std::string deadline_exception_at_start_str;
         BOOST_CHECK_EXCEPTION(deadline_exception_at_start_str = json::to_string( v, fc::time_point::min()),
                               fc::timeout_exception,
                               json_test_util::time_except_verf_func);
         BOOST_CHECK_EQUAL(deadline_exception_at_start_str.empty(), true);
      }
      {
         constexpr size_t max_len = 10;
         variant v(json_test_util::repeat_chars);
         std::string deadline_exception_at_start_str;
         BOOST_CHECK_EQUAL(deadline_exception_at_start_str.empty(), true);
         BOOST_CHECK_EXCEPTION(deadline_exception_at_start_str = json::to_string( v, fc::time_point::maximum(), max_len),
                               fc::assert_exception,
                               json_test_util::length_limit_except_verf_func);
         BOOST_CHECK_EQUAL(deadline_exception_at_start_str.empty(), true);
      }
      {
         variant v(json_test_util::repeat_chars);
         std::string length_exception_in_mid_str;
         BOOST_CHECK_NO_THROW(length_exception_in_mid_str = json::to_string( v, fc::time_point::maximum()));
         BOOST_CHECK_EQUAL(length_exception_in_mid_str, "\"" + json_test_util::repeat_chars + "\"");
      }
      {
         variant v(4294967296LL); // 0xFFFFFFFF + 1
         std::string large_int = json::to_string( v, fc::time_point::maximum());
         BOOST_CHECK_EQUAL(large_int, "\"4294967296\"");

         variant v1(4294967295LL); // 0xFFFFFFFF
         std::string normal_int = json::to_string( v1, fc::time_point::maximum());
         BOOST_CHECK_EQUAL(normal_int, "4294967295");

         variant v2(-4294967296LL);
         std::string large_int_neg = json::to_string( v2, fc::time_point::maximum());
         BOOST_CHECK_EQUAL(large_int_neg, "\"-4294967296\"");

         variant v3(-4294967295LL);
         std::string normal_int_neg = json::to_string( v3, fc::time_point::maximum());
         BOOST_CHECK_EQUAL(normal_int_neg, "-4294967295");

         variant v4(-90909090909090909LL);
         std::string super_neg = json::to_string( v4, fc::time_point::maximum());
         BOOST_CHECK_EQUAL(super_neg, "\"-90909090909090909\"");
      }
   }
   {  // to_string( const variant& v, const yield_function_t& yield );
      const variant v(json_test_util::repeat_chars);
      BOOST_CHECK_LT(json_test_util::exception_limit_size, json_test_util::repeat_chars.size());
      {
         std::string deadline_exception_at_start_str;
         BOOST_CHECK_EXCEPTION(deadline_exception_at_start_str = json::to_string( v, json_test_util::yield_deadline_exception_at_start),
                               fc::timeout_exception,
                               json_test_util::time_except_verf_func);
         BOOST_CHECK_EQUAL(deadline_exception_at_start_str.empty(), true);
      }
      {
         std::string deadline_exception_in_mid_str;
         BOOST_CHECK_EXCEPTION(deadline_exception_in_mid_str = json::to_string( v, json_test_util::yield_deadline_exception_in_mid),
                               fc::timeout_exception,
                               json_test_util::time_except_verf_func);
         BOOST_CHECK_EQUAL(deadline_exception_in_mid_str.empty(), true);
      }
      {
         std::string length_exception_in_mid_str;
         BOOST_CHECK_EXCEPTION(length_exception_in_mid_str = json::to_string( v, json_test_util::yield_length_exception),
                               fc::assert_exception,
                               json_test_util::length_limit_except_verf_func);
         BOOST_CHECK_EQUAL(length_exception_in_mid_str.empty(), true);
      }
      {
         std::string no_exception_str;
         BOOST_CHECK_NO_THROW(no_exception_str = json::to_string( v, json_test_util::yield_no_limitation));
         BOOST_CHECK_EQUAL(no_exception_str, "\"" + json_test_util::repeat_chars + "\"");
      }
   }
   { // to_string template call
      const uint16_t id = 1000;
      const uint64_t len = 3;
      const std::string id_ret_1 = json::to_string( id, fc::time_point::maximum());
      BOOST_CHECK_EQUAL(std::to_string(id), id_ret_1);

      // exceed length
      std::string id_ret_2;
      BOOST_REQUIRE_THROW(id_ret_2 = json::to_string( id, fc::time_point::maximum(), len), fc::assert_exception);
      BOOST_CHECK_EQUAL(id_ret_2.empty(), true);

      // time_out
      std::string id_ret_3;
      BOOST_REQUIRE_THROW(id_ret_3 = json::to_string( id, fc::time_point::now() - fc::milliseconds(1) ), fc::timeout_exception);
      BOOST_CHECK_EQUAL(id_ret_3.empty(), true);
   }
}

BOOST_AUTO_TEST_CASE(to_pretty_string_test)
{
   {  // to_pretty_string( const variant& v, const fc::time_point& deadline, const uint64_t max_len = max_length_limit );
      {
         variant v(json_test_util::escape_input_str);
         std::string deadline_exception_at_start_str;
         BOOST_CHECK_EXCEPTION(deadline_exception_at_start_str = json::to_pretty_string( v, fc::time_point::min()),
         fc::timeout_exception,
         json_test_util::time_except_verf_func);
         BOOST_CHECK_EQUAL(deadline_exception_at_start_str.empty(), true);
      }
      {
         constexpr size_t max_len = 10;
         variant v(json_test_util::repeat_chars);
         std::string deadline_exception_at_start_str;
         BOOST_CHECK_EQUAL(deadline_exception_at_start_str.empty(), true);
         BOOST_CHECK_EXCEPTION(deadline_exception_at_start_str = json::to_pretty_string( v, fc::time_point::maximum(), max_len),
                               fc::assert_exception,
                               json_test_util::length_limit_except_verf_func);
         BOOST_CHECK_EQUAL(deadline_exception_at_start_str.empty(), true);
      }
      {
         variant v(json_test_util::repeat_chars);
         std::string length_exception_in_mid_str;
         BOOST_CHECK_NO_THROW(length_exception_in_mid_str = json::to_pretty_string( v, fc::time_point::maximum()));
         BOOST_CHECK_EQUAL(length_exception_in_mid_str, "\"" + json_test_util::repeat_chars + "\"");
      }
   }
   {  // to_pretty_string( const variant& v, const yield_function_t& yield );
      const variant v(json_test_util::repeat_chars);
      BOOST_CHECK_LT(json_test_util::exception_limit_size, json_test_util::repeat_chars.size());
      {
         std::string deadline_exception_at_start_str;
         BOOST_CHECK_EXCEPTION(deadline_exception_at_start_str = json::to_pretty_string( v, json_test_util::yield_deadline_exception_at_start),
                               fc::timeout_exception,
                               json_test_util::time_except_verf_func);
         BOOST_CHECK_EQUAL(deadline_exception_at_start_str.empty(), true);
      }
      {
         std::string deadline_exception_in_mid_str;
         BOOST_CHECK_EXCEPTION(deadline_exception_in_mid_str = json::to_pretty_string( v, json_test_util::yield_deadline_exception_in_mid),
                               fc::timeout_exception,
                               json_test_util::time_except_verf_func);
         BOOST_CHECK_EQUAL(deadline_exception_in_mid_str.empty(), true);
      }
      {
         std::string length_exception_in_mid_str;
         BOOST_CHECK_EXCEPTION(length_exception_in_mid_str = json::to_pretty_string( v, json_test_util::yield_length_exception),
                               fc::assert_exception,
                               json_test_util::length_limit_except_verf_func);
         BOOST_CHECK_EQUAL(length_exception_in_mid_str.empty(), true);
      }
      {
         std::string no_exception_str;
         BOOST_CHECK_NO_THROW(no_exception_str = json::to_pretty_string( v, json_test_util::yield_no_limitation));
         BOOST_CHECK_EQUAL(no_exception_str, "\"" + json_test_util::repeat_chars + "\"");
      }
   }
   { // to_pretty_string template call
      const uint16_t id = 1000;
      const uint64_t len = 3;
      const std::string id_ret_1 = json::to_pretty_string( id, fc::time_point::maximum());
      BOOST_CHECK_EQUAL(std::to_string(id), id_ret_1);

      // exceed length
      std::string id_ret_2;
      BOOST_REQUIRE_THROW(id_ret_2 = json::to_pretty_string( id, fc::time_point::maximum(), len), fc::assert_exception);
      BOOST_CHECK_EQUAL(id_ret_2.empty(), true);

      // time_out
      std::string id_ret_3;
      BOOST_REQUIRE_THROW(id_ret_3 = json::to_pretty_string( id, fc::time_point::now() - fc::milliseconds(1) ), fc::timeout_exception);
      BOOST_CHECK_EQUAL(id_ret_3.empty(), true);
   }
}

BOOST_AUTO_TEST_CASE(escape_string_test)
{
   std::string escape_out_str;
   escape_out_str = fc::escape_string(json_test_util::escape_input_str, json_test_util::yield_no_limitation);
   BOOST_CHECK_LT(json_test_util::repeat_char_num, json_test_util::escape_input_str.size());
   BOOST_CHECK_LT(json_test_util::escape_input_str.size() - json_test_util::repeat_char_num, json_test_util::exception_limit_size);  // by using size_different to calculate expected string
   {
      // simulate exceed time exception at the beginning of processing
      BOOST_CHECK_EXCEPTION(escape_string(json_test_util::escape_input_str, json_test_util::yield_deadline_exception_at_start),
                            fc::timeout_exception,
                            json_test_util::time_except_verf_func);
   }
   {
      // simulate exceed time exception in the middle of processing
      BOOST_CHECK_EXCEPTION(escape_string(json_test_util::escape_input_str, json_test_util::yield_deadline_exception_in_mid),
                            fc::timeout_exception,
                            json_test_util::time_except_verf_func);
   }
   {
      // length limitation exception in the middle of processing
      BOOST_CHECK_EXCEPTION(escape_string(json_test_util::escape_input_str, json_test_util::yield_length_exception),
                            fc::assert_exception,
                            json_test_util::length_limit_except_verf_func);
   }
}

BOOST_AUTO_TEST_CASE(parse_escape_all_json_escapes) {
   // Every RFC 8259 string escape must decode correctly.
   auto parse = [](const std::string& s) {
      return json::from_string("\"" + s + "\"").as_string();
   };
   BOOST_CHECK_EQUAL(parse(R"(\")"),     "\"");
   BOOST_CHECK_EQUAL(parse(R"(\\)"),     "\\");
   BOOST_CHECK_EQUAL(parse(R"(\/)"),     "/");
   BOOST_CHECK_EQUAL(parse(R"(\b)"),     "\b");
   BOOST_CHECK_EQUAL(parse(R"(\f)"),     "\f");
   BOOST_CHECK_EQUAL(parse(R"(\n)"),     "\n");
   BOOST_CHECK_EQUAL(parse(R"(\r)"),     "\r");
   BOOST_CHECK_EQUAL(parse(R"(\t)"),     "\t");
}

BOOST_AUTO_TEST_CASE(parse_escape_unicode_ascii) {
   auto parse = [](const std::string& s) {
      return json::from_string("\"" + s + "\"").as_string();
   };
   BOOST_CHECK_EQUAL(parse(R"(\u0041)"), "A");
   BOOST_CHECK_EQUAL(parse(R"(\u0001)"), std::string(1, '\x01'));
   BOOST_CHECK_EQUAL(parse(R"(\u001f)"), std::string(1, '\x1f'));
   BOOST_CHECK_EQUAL(parse(R"(\u007f)"), std::string(1, '\x7f'));
   // case insensitivity of hex digits
   BOOST_CHECK_EQUAL(parse(R"(\u00E9)"), parse(R"(\u00e9)"));
}

BOOST_AUTO_TEST_CASE(parse_escape_unicode_multibyte) {
   auto parse = [](const std::string& s) {
      return json::from_string("\"" + s + "\"").as_string();
   };
   // U+00E9 (é)  -> 2-byte UTF-8: 0xC3 0xA9
   BOOST_CHECK_EQUAL(parse(R"(\u00E9)"), "\xC3\xA9");
   // U+20AC (€)  -> 3-byte UTF-8: 0xE2 0x82 0xAC
   BOOST_CHECK_EQUAL(parse(R"(\u20AC)"), "\xE2\x82\xAC");
   // U+D83D U+DE00 (emoji 😀) -> 4-byte UTF-8: 0xF0 0x9F 0x98 0x80
   BOOST_CHECK_EQUAL(parse(R"(\uD83D\uDE00)"), "\xF0\x9F\x98\x80");
}

BOOST_AUTO_TEST_CASE(parse_escape_unicode_errors) {
   auto parse_throws = [](const std::string& s) {
      BOOST_CHECK_THROW(json::from_string("\"" + s + "\""), fc::exception);
   };
   // invalid hex digit
   parse_throws(R"(\uZZZZ)");
   // orphan low surrogate
   parse_throws(R"(\uDE00)");
   // high surrogate not followed by \u
   parse_throws(R"(\uD83D XY)");
   // high surrogate followed by non-low-surrogate
   parse_throws(R"(\uD83D\u0041)");
   // high surrogate immediately followed by closing quote (end of string)
   parse_throws(R"(\uD83D)");
}

BOOST_AUTO_TEST_CASE(save_to_file_reports_failures) {
   const fc::temp_directory dir;
   const fc::variant value = fc::mutable_variant_object("key", 1);

   const std::filesystem::path file = dir.path() / "out.json";
   BOOST_TEST(json::save_to_file(value, file));
   BOOST_TEST(json::from_file(file)["key"].as_uint64() == 1u);

   BOOST_TEST(!json::save_to_file(value, dir.path() / "missing" / "out.json"));

   // /dev/full accepts the open and the buffered write; the error surfaces only when the file is closed
   const std::filesystem::path dev_full = "/dev/full";
   if (std::filesystem::exists(dev_full))
      BOOST_TEST(!json::save_to_file(value, dev_full));
}

BOOST_AUTO_TEST_CASE(parse_escape_lenient_fallback) {
   // Unknown escapes fall through verbatim (non-strict but preserves historical behavior).
   auto parse = [](const std::string& s) {
      return json::from_string("\"" + s + "\"").as_string();
   };
   BOOST_CHECK_EQUAL(parse(R"(\z)"), "z");
   BOOST_CHECK_EQUAL(parse(R"(\q)"), "q");
}

BOOST_AUTO_TEST_CASE(to_log_string_past_deadline_converts_nothing) {
   using namespace json_log_test;
   const std::vector<tracked> items = make_items(1000);
   const fc::flat_set<tracked> set(items.begin(), items.end());
   const fc::time_point past = fc::time_point::now() - fc::seconds(1);

   for (const std::string& text : {json::to_log_string(items, past), json::to_log_string(set, past),
                                   json::to_log_string(holder{"h", items}, past)})
      BOOST_TEST(text.starts_with("Unable to convert"));
   BOOST_TEST(tracked::conversions == 0u);
}

// The deadline passes while the third element is converted, so the fourth is not started.
BOOST_AUTO_TEST_CASE(to_log_string_stops_converting_at_deadline) {
   using namespace json_log_test;
   const auto conversions_until_stopped = [](const auto& value) {
      fc::time_point deadline = fc::time_point::maximum();
      tracked::conversions = 0;
      tracked::on_convert  = [&] {
         if (tracked::conversions == 3)
            deadline = fc::time_point::now() - fc::seconds(1);
      };
      const std::string text = json::to_log_string(value, deadline);
      tracked::on_convert = nullptr;
      BOOST_TEST(text.starts_with("Unable to convert"));
      return tracked::conversions;
   };
   const std::vector<tracked> items = make_items(1000);
   BOOST_TEST(conversions_until_stopped(items) == 3u);
   BOOST_TEST(conversions_until_stopped(fc::flat_set<tracked>(items.begin(), items.end())) == 3u);
   BOOST_TEST(conversions_until_stopped(holder{"h", items}) == 3u);
}

BOOST_AUTO_TEST_CASE(to_log_string_before_deadline) {
   using namespace json_log_test;
   const std::vector<tracked> items = make_items(3);
   const fc::time_point later = fc::time_point::maximum();
   BOOST_TEST(json::to_log_string(items, later) == "[0,1,2]");
   BOOST_TEST(json::to_log_string(holder{"h", items}, later) == R"({"name":"h","items":[0,1,2]})");
   BOOST_TEST(tracked::conversions == 6u);
}

BOOST_AUTO_TEST_CASE(to_limited_log_string_lists) {
   using strings = std::vector<std::string>;
   BOOST_TEST(json::to_limited_log_string(strings{}) == "[]");
   BOOST_TEST(json::to_limited_log_string(strings{"a", "b"}) == R"(["a","b"])");
   BOOST_TEST(json::to_limited_log_string(json_log_test::make_items(3)) == "[0,1,2]");

   // An element is listed if the text before it is below the limit, whatever its own size.
   const size_t      limit = json::max_log_list_size;
   const std::string opening = "[\"";
   const std::string below(limit - 1 - opening.size() - 1, 'x'); // ["xx" has limit - 1 characters
   BOOST_TEST(json::to_limited_log_string(strings{below, "b"}) == opening + below + R"(","b"])");
   BOOST_TEST(json::to_limited_log_string(strings{below, "b", "c", "d"}) == opening + below + R"(","b"] and 2 more)");
   BOOST_TEST(json::to_limited_log_string(strings{below + 'x', "b"}) == opening + below + R"(x"] and 1 more)");
   BOOST_TEST(json::to_limited_log_string(strings{below + 'x'}) == opening + below + R"(x"])");

   // Only the elements listed are converted.
   const std::vector<json_log_test::tracked> items = json_log_test::make_items(10000);
   const std::string text = json::to_limited_log_string(items);
   BOOST_TEST(text.size() <= limit + 20);
   BOOST_TEST(text.ends_with(fmt::format("] and {} more", items.size() - json_log_test::tracked::conversions)));
}

// The yield reaches a to_variant that takes one, and only conversions within to_log_string see it.
BOOST_AUTO_TEST_CASE(to_log_string_yield_scope) {
   using namespace json_log_test;
   fc::time_point deadline = fc::time_point::maximum();
   const yielding value{[&] { deadline = fc::time_point::now() - fc::seconds(1); }};
   BOOST_TEST(json::to_log_string(value, deadline).starts_with("Unable to convert"));
   BOOST_TEST(!value.finished);
   BOOST_TEST(fc::variant(value).as_bool());
   BOOST_TEST(value.finished);

   // A nested call has its own deadline, and the outer one holds again after it.
   const std::vector<tracked> items = make_items(1000);
   deadline = fc::time_point::maximum();
   tracked::on_convert  = [&] {
      if (tracked::conversions == 1) {
         BOOST_TEST(json::to_log_string(std::string("inner"), fc::time_point::maximum()) == "\"inner\"");
         deadline = fc::time_point::now() - fc::seconds(1);
      }
   };
   json::to_log_string(items, deadline);
   tracked::on_convert = nullptr;
   BOOST_TEST(tracked::conversions == 1u);
}

BOOST_AUTO_TEST_SUITE_END()
