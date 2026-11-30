#include <boost/test/unit_test.hpp>

#include <sysio/chain/abi_serializer.hpp>
#include <sysio/trace_api/abi_data_handler.hpp>

#include <sysio/trace_api/test_common.hpp>
#include <fc/io/raw.hpp>

using namespace sysio;
using namespace sysio::trace_api;
using namespace sysio::trace_api::test_common;

namespace {
   // Pack an abi_def into raw bytes that abi_data_handler can unpack
   std::vector<char> pack_abi(const chain::abi_def& abi) {
      return fc::raw::pack(abi);
   }

   // Resolver half of the two-phase lookup: the account has exactly one ABI version, recorded at
   // effective_global_seq 0, so the handler's cache key becomes (account, 0) regardless of the
   // action's global_seq.
   abi_data_handler::abi_seq_resolver_fn make_resolver(chain::name account) {
      return [account](chain::name a, uint64_t) -> std::optional<uint64_t> {
         if (a == account) return uint64_t{0};
         return std::nullopt;
      };
   }

   // Fetcher half: returns the packed ABI bytes for the (account, 0) version the resolver names.
   abi_data_handler::abi_blob_fetcher_fn make_fetcher(chain::name account, std::vector<char> abi_bytes) {
      return [account, bytes = std::move(abi_bytes)](chain::name a, uint64_t effective_seq) -> std::optional<std::vector<char>> {
         if (a == account && effective_seq == 0) return bytes;
         return std::nullopt;
      };
   }
}

BOOST_AUTO_TEST_SUITE(abi_data_handler_tests)
   BOOST_AUTO_TEST_CASE(empty_data)
   {
      action_trace_v0 action;
      action.global_sequence = 0;
      action.receiver = "alice"_n;
      action.account  = "alice"_n;
      action.action   = "foo"_n;
      std::variant<action_trace_v0> action_trace_t = action;
      abi_data_handler handler(exception_handler{});

      auto expected = fc::variant();
      auto actual = handler.serialize_to_variant(action_trace_t);

      BOOST_TEST(to_kv(expected) == to_kv(std::get<0>(actual)), boost::test_tools::per_element());
      BOOST_REQUIRE(!std::get<1>(actual));
   }

   BOOST_AUTO_TEST_CASE(no_abi)
   {
      // Without return_value
      {
         action_trace_v0 action;
         action.global_sequence = 0;
         action.receiver = "alice"_n;
         action.account  = "alice"_n;
         action.action   = "foo"_n;
         action.data     = {0x00, 0x01, 0x02, 0x03};
         std::variant<action_trace_v0> action_trace_t = action;
         abi_data_handler handler(exception_handler{});

         auto expected = fc::variant();
         auto actual = handler.serialize_to_variant(action_trace_t);

         BOOST_TEST(to_kv(expected) == to_kv(std::get<0>(actual)), boost::test_tools::per_element());
         BOOST_REQUIRE(!std::get<1>(actual));
      }

      // With return_value
      {
         action_trace_v0 action;
         action.global_sequence = 0;
         action.receiver      = "alice"_n;
         action.account       = "alice"_n;
         action.action        = "foo"_n;
         action.data          = {0x00, 0x01, 0x02, 0x03};
         action.return_value  = {0x04, 0x05, 0x06, 0x07};
         std::variant<action_trace_v0> action_trace_t = action;
         abi_data_handler handler(exception_handler{});

         auto expected = fc::variant();
         auto actual = handler.serialize_to_variant(action_trace_t);

         BOOST_TEST(to_kv(expected) == to_kv(std::get<0>(actual)), boost::test_tools::per_element());
         BOOST_REQUIRE(!std::get<1>(actual));
      }
   }

   BOOST_AUTO_TEST_CASE(basic_abi)
   {
      action_trace_v0 action;
      action.global_sequence = 0;
      action.receiver = "alice"_n;
      action.account  = "alice"_n;
      action.action   = "foo"_n;
      action.data     = {0x00, 0x01, 0x02, 0x03};

      std::variant<action_trace_v0> action_trace_t = action;

      auto abi = chain::abi_def ( {},
         {
            { "foo", "", { {"a", "varuint32"}, {"b", "varuint32"}, {"c", "varuint32"}, {"d", "varuint32"} } }
         },
         {
            { "foo"_n, "foo", ""}
         },
         {}, {}, {}
      );
      abi.version = "sysio::abi/1.";

      abi_data_handler handler(exception_handler{}, make_resolver("alice"_n), make_fetcher("alice"_n, pack_abi(abi)));

      fc::variant expected = fc::mutable_variant_object()
         ("a", 0)
         ("b", 1)
         ("c", 2)
         ("d", 3);

      auto actual = handler.serialize_to_variant(action_trace_t);

      BOOST_TEST(to_kv(expected) == to_kv(std::get<0>(actual)), boost::test_tools::per_element());
      BOOST_REQUIRE(!std::get<1>(actual));
   }

   BOOST_AUTO_TEST_CASE(basic_abi_with_return_value)
   {
      action_trace_v0 action;
      action.global_sequence = 0;
      action.receiver      = "alice"_n;
      action.account       = "alice"_n;
      action.action        = "foo"_n;
      action.data          = {0x00, 0x01, 0x02, 0x03};
      action.return_value  = {0x04, 0x05, 0x06};

      std::variant<action_trace_v0> action_trace_t = action;

      auto abi = chain::abi_def ( {},
         {
            { "foo", "", { {"a", "varuint32"}, {"b", "varuint32"}, {"c", "varuint32"}, {"d", "varuint32"} } },
            { "foor", "", { {"e", "varuint32"}, {"f", "varuint32"}, {"g", "varuint32"} } }
         },
         {
            { "foo"_n, "foo", ""}
         },
         {}, {}, {}
      );
      abi.version = "sysio::abi/1.";
      abi.action_results = { std::vector<chain::action_result_def>{ chain::action_result_def{ "foo"_n, "foor"} } };

      abi_data_handler handler(exception_handler{}, make_resolver("alice"_n), make_fetcher("alice"_n, pack_abi(abi)));

      fc::variant expected = fc::mutable_variant_object()
            ("a", 0)
            ("b", 1)
            ("c", 2)
            ("d", 3);
      fc::variant expected_return = fc::mutable_variant_object()
            ("e", 4)
            ("f", 5)
            ("g", 6);

      auto actual = handler.serialize_to_variant(action_trace_t);

      BOOST_TEST(to_kv(expected) == to_kv(std::get<0>(actual)), boost::test_tools::per_element());
      BOOST_REQUIRE(std::get<1>(actual));
      BOOST_TEST(to_kv(expected_return) == to_kv(*std::get<1>(actual)), boost::test_tools::per_element());
   }

   BOOST_AUTO_TEST_CASE(basic_abi_wrong_type)
   {
      action_trace_v0 action;
      action.global_sequence = 0;
      action.receiver      = "alice"_n;
      action.account       = "alice"_n;
      action.action        = "foo"_n;
      action.data          = {0x00, 0x01, 0x02, 0x03};
      action.return_value  = {0x04, 0x05, 0x06, 0x07};

      std::variant<action_trace_v0> action_trace_t = action;

      auto abi = chain::abi_def ( {},
         {
            { "foo", "", { {"a", "varuint32"}, {"b", "varuint32"}, {"c", "varuint32"}, {"d", "varuint32"} } }
         },
         {
            { "bar"_n, "foo", ""}
         },
         {}, {}, {}
      );
      abi.version = "sysio::abi/1.";

      abi_data_handler handler(exception_handler{}, make_resolver("alice"_n), make_fetcher("alice"_n, pack_abi(abi)));

      auto expected = fc::variant();

      auto actual = handler.serialize_to_variant(action_trace_t);

      BOOST_TEST(to_kv(expected) == to_kv(std::get<0>(actual)), boost::test_tools::per_element());
      BOOST_REQUIRE(!std::get<1>(actual));
   }

   BOOST_AUTO_TEST_CASE(basic_abi_insufficient_data)
   {
      action_trace_v0 action;
      action.global_sequence = 0;
      action.receiver = "alice"_n;
      action.account  = "alice"_n;
      action.action   = "foo"_n;
      action.data     = {0x00, 0x01, 0x02};

      std::variant<action_trace_v0> action_trace_t = action;

      auto abi = chain::abi_def ( {},
         {
            { "foo", "", { {"a", "varuint32"}, {"b", "varuint32"}, {"c", "varuint32"}, {"d", "varuint32"} } }
         },
         {
            { "foo"_n, "foo", ""}
         },
         {}, {}, {}
      );
      abi.version = "sysio::abi/1.";

      bool log_called = false;
      abi_data_handler handler(
         [&log_called](const exception_with_context& ){log_called = true;},
         make_resolver("alice"_n),
         make_fetcher("alice"_n, pack_abi(abi))
      );

      auto expected = fc::variant();

      auto actual = handler.serialize_to_variant(action_trace_t);

      BOOST_TEST(to_kv(expected) == to_kv(std::get<0>(actual)), boost::test_tools::per_element());
      BOOST_TEST(log_called);
      BOOST_REQUIRE(!std::get<1>(actual));
   }

   // If no ABI provided for return type then do not attempt to decode it
   BOOST_AUTO_TEST_CASE(basic_abi_no_return_abi_when_return_value_provided)
   {
      action_trace_v0 action;
      action.global_sequence = 0;
      action.receiver      = "alice"_n;
      action.account       = "alice"_n;
      action.action        = "foo"_n;
      action.data          = {0x00, 0x01, 0x02, 0x03};
      action.return_value  = {0x04, 0x05, 0x06};

      std::variant<action_trace_v0> action_trace_t = action;

      auto abi = chain::abi_def ( {},
         {
            { "foo", "", { {"a", "varuint32"}, {"b", "varuint32"}, {"c", "varuint32"}, {"d", "varuint32"} } },
         },
         {
            { "foo"_n, "foo", ""}
         },
         {}, {}, {}
      );
      abi.version = "sysio::abi/1.";

      abi_data_handler handler(exception_handler{}, make_resolver("alice"_n), make_fetcher("alice"_n, pack_abi(abi)));

      fc::variant expected = fc::mutable_variant_object()
            ("a", 0)
            ("b", 1)
            ("c", 2)
            ("d", 3);

      auto actual = handler.serialize_to_variant(action_trace_t);

      BOOST_TEST(to_kv(expected) == to_kv(std::get<0>(actual)), boost::test_tools::per_element());
      BOOST_REQUIRE(!std::get<1>(actual));
   }

   /// Decoding has no deadline here, so an array of elements that decode from no bytes must still be bounded:
   /// a count far past the bytes left fails the decode instead of looping over it.
   BOOST_AUTO_TEST_CASE(zero_size_array_count_is_bounded)
   {
      auto abi = chain::abi_def( { {"nothing", "int8[0]"} },
         {
            { "foo", "", { {"items", "nothing[]"} } }
         },
         {
            { "foo"_n, "foo", ""}
         },
         {}, {}, {}
      );
      abi.version = "sysio::abi/1.";
      abi_data_handler handler(exception_handler{}, make_resolver("alice"_n), make_fetcher("alice"_n, pack_abi(abi)));

      action_trace_v0 action;
      action.global_sequence = 0;
      action.receiver = "alice"_n;
      action.account  = "alice"_n;
      action.action   = "foo"_n;

      action.data = fc::raw::pack(fc::unsigned_int(2));
      const abi_data_handler::decode_result small = handler.decode(action);
      BOOST_REQUIRE(small.status == abi_data_handler::decode_status::ok);
      BOOST_TEST(small.params["items"].get_array().size() == 2u);

      constexpr uint32_t oversized_count = 200000;
      action.data = fc::raw::pack(fc::unsigned_int(oversized_count));
      const abi_data_handler::decode_result oversized = handler.decode(action);
      BOOST_CHECK(oversized.status == abi_data_handler::decode_status::failed);
      BOOST_TEST(!oversized.error_message.empty());
   }


   /// Params and return data share the decoded-output budget, including inside a built-in array.
   BOOST_AUTO_TEST_CASE(decoded_output_budget_applies_to_params_and_return_values)
   {
      auto abi = chain::abi_def(
         {}, {{"payload", "", {{"items", "uint8[]"}}}}, {{"foo"_n, "payload", ""}}, {}, {}, {});
      abi.version = "sysio::abi/1.2";
      abi.action_results.value.emplace_back(chain::action_result_def{"foo"_n, "payload"});
      size_t decode_errors = 0;
      abi_data_handler handler([&](const exception_with_context&) { ++decode_errors; },
                               make_resolver("alice"_n), make_fetcher("alice"_n, pack_abi(abi)));
      action_trace_v0 action{};
      action.account = "alice"_n;
      action.action = "foo"_n;
      const auto small = fc::raw::pack(std::vector<uint8_t>{1, 2});
      const auto large = fc::raw::pack(std::vector<uint8_t>(512, 1));
      constexpr size_t limit = 4 * 1024;
      for (bool oversized_return : {false, true}) {
         action.data = oversized_return ? small : large;
         action.return_value = oversized_return ? large : small;
         fc::variant_size_budget budget(limit);
         fc::json_fragments fragments;
         BOOST_CHECK_THROW(handler.decode(action, budget, fragments), fc::variant_size_limit_exceeded);
         BOOST_TEST(budget.remaining() < limit);
      }
      BOOST_TEST(decode_errors == 0u);

      action.data = action.return_value = small;
      fc::variant_size_budget budget(limit);
      fc::json_fragments fragments;
      const auto decoded = handler.decode(action, budget, fragments);
      BOOST_REQUIRE(decoded.status == abi_data_handler::decode_status::ok);
      BOOST_TEST(decoded.params["items"].get_array().size() == 2u);
      BOOST_REQUIRE(decoded.return_data);
      BOOST_TEST((*decoded.return_data)["items"].get_array().size() == 2u);
   }

   /// Bounded Protobuf decoding preserves the legacy field names and aborts oversized output.
   BOOST_AUTO_TEST_CASE(protobuf_output_obeys_decode_budget)
   {
      constexpr auto message_type = "protobuf::test.Payload";
      constexpr auto any_type = "protobuf::google.protobuf.Any";
      constexpr auto payload_type_url = "type.googleapis.com/test.Payload";
      chain::abi_def abi;
      abi.version = "sysio::abi/1.3";
      abi.actions.emplace_back(chain::action_def{"foo"_n, message_type, ""});
      abi.actions.emplace_back(chain::action_def{"wrap"_n, any_type, ""});
      abi.protobuf_types.value = R"({"file":[{"name":"test.proto","package":"test","syntax":"proto3",
         "messageType":[{"name":"Payload","field":[{"name":"test_values","number":1,
         "label":"LABEL_REPEATED","type":"TYPE_UINT32"}]}]},
         {"name":"google/protobuf/any.proto","package":"google.protobuf","syntax":"proto3",
         "messageType":[{"name":"Any","field":[{"name":"type_url","number":1,"type":"TYPE_STRING"},
         {"name":"value","number":2,"type":"TYPE_BYTES"}]}]}]})";
      const auto yield = chain::abi_serializer::create_depth_yield_function();
      chain::abi_serializer serializer(abi, yield);
      abi_data_handler handler(exception_handler{}, make_resolver("alice"_n), make_fetcher("alice"_n, pack_abi(abi)));
      action_trace_v0 action{};
      action.account = "alice"_n;
      constexpr size_t limit = 4 * 1024;
      constexpr size_t large_count = 200;
      constexpr size_t larger_limit = 64 * 1024;
      for (bool wrap : {false, true}) {
         auto input = fc::mutable_variant_object()("test_values", std::vector<uint32_t>(large_count, 100));
         if (wrap)
            input("@type", payload_type_url);
         action.action = wrap ? "wrap"_n : "foo"_n;
         action.data = serializer.variant_to_binary(wrap ? any_type : message_type, input, yield);
         fc::variant_size_budget small_budget(limit);
         fc::json_fragments oversized_fragments;
         BOOST_CHECK_THROW(handler.decode(action, small_budget, oversized_fragments), fc::variant_size_limit_exceeded);

         fc::variant_size_budget large_budget(larger_limit);
         fc::json_fragments fragments;
         const auto bounded = handler.decode(action, large_budget, fragments);
         BOOST_REQUIRE(bounded.status == abi_data_handler::decode_status::ok);
         BOOST_REQUIRE(fragments.find(bounded.params));
         std::string json;
         fc::json::append_to(json, bounded.params, fragments);
         const auto unbounded = handler.decode(action);
         BOOST_TEST(json == fc::json::to_string(unbounded.params, fc::json::yield_function_t{}));
      }
   }

BOOST_AUTO_TEST_SUITE_END()
