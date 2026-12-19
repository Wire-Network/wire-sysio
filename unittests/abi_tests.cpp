#include <algorithm>
#include <bit>
#include <cmath>
#include <vector>
#include <iterator>
#include <cstdlib>
#include <limits>
#include <filesystem>

#include <boost/test/unit_test.hpp>

#include <fc/variant.hpp>
#include <fc/io/json.hpp>
#include <fc/io/json_stream.hpp>
#include <fc/reflect/json_stream.hpp>
#include <fc/exception/exception.hpp>
#include <fc/log/logger.hpp>
#include <fc/mock_time.hpp>
#include <fc/time.hpp>

#include <sysio/chain/contract_types.hpp>
#include <sysio/chain/abi_serializer.hpp>
#include <sysio/chain/sysio_contract.hpp>
#include <sysio/testing/tester.hpp>

#include <boost/test/framework.hpp>

#include <deep_nested.abi.hpp>
#include <large_nested.abi.hpp>

using namespace sysio;
using namespace chain;

struct act_sig {
   sysio::chain::signature_type sig;

   static account_name get_account() {
      return "hello"_n;
   }

   static action_name get_name() {
      return "act"_n;
   }
};
FC_REFLECT(act_sig, (sig) )


BOOST_AUTO_TEST_SUITE(abi_tests)

#ifdef NDEBUG
fc::microseconds max_serialization_time = fc::seconds(1); // some test machines are very slow
#else
fc::microseconds max_serialization_time = fc::microseconds::maximum(); // don't check in debug builds
#endif

static fc::time_point get_deadline() {
   return fc::time_point::now().safe_add(max_serialization_time);
}

static auto yield_fn() { return abi_serializer::create_yield_function( max_serialization_time ); }

/// Publication remains opaque: native setabi must accept ABI formats unrelated to packed abi_def.
BOOST_AUTO_TEST_CASE(setabi_keeps_abi_bytes_opaque)
{ try {
   testing::tester chain;
   const auto account = "abiformat"_n;
   chain.create_account(account);
   const std::string json = R"({"version":"future::abi/2.0","types":[]})";
   const bytes protobuf{0x0a, 0x03, 0x0a, 0x01, 'x'}; // FileDescriptorSet containing a file named x.
   const auto forged = fc::raw::pack(std::string{"sysio::abi/1.2"}, fc::unsigned_int{MAX_NUM_ARRAY_ELEMENTS});
   for (const auto& blob : {bytes(json.begin(), json.end()), protobuf, bytes{char(0xff)}, forged, bytes{}}) {
      signed_transaction trx;
      trx.actions.emplace_back(std::vector<permission_level>{{account, config::active_name}},
                               setabi{.account = account, .abi = blob});
      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key(account, "active"), chain.control->get_chain_id());
      BOOST_REQUIRE_NO_THROW(chain.push_transaction(trx));
      const auto* metadata = chain.control->find_account_metadata(account);
      BOOST_REQUIRE(metadata != nullptr);
      BOOST_CHECK_EQUAL(metadata->abi.size(), blob.size());
      if (!blob.empty())
         BOOST_CHECK(std::equal(blob.begin(), blob.end(), metadata->abi.data()));
   }
} FC_LOG_AND_RETHROW() }

/// Shared raw decoding must reject a forged count without allocating the declared ABI containers.
BOOST_AUTO_TEST_CASE(forged_abi_counts_do_not_bulk_allocate)
{
   const auto tiny = fc::raw::pack(std::string{"sysio::abi/1.2"}, fc::unsigned_int{MAX_NUM_ARRAY_ELEMENTS});
   BOOST_REQUIRE_EQUAL(tiny.size(), 18u);
   abi_def decoded;
   fc::datastream<const char*> stream(tiny.data(), tiny.size());
   BOOST_CHECK_THROW(fc::raw::unpack(stream, decoded), fc::exception);
   BOOST_CHECK_LE(decoded.types.capacity(), 1u);

   const auto nested = fc::raw::pack(std::string{"sysio::abi/1.2"}, fc::unsigned_int{0}, fc::unsigned_int{1},
                                    std::string{"entry"}, std::string{}, fc::unsigned_int{MAX_NUM_ARRAY_ELEMENTS});
   decoded = {};
   fc::datastream<const char*> nested_stream(nested.data(), nested.size());
   BOOST_CHECK_THROW(fc::raw::unpack(nested_stream, decoded), fc::exception);
   BOOST_REQUIRE_EQUAL(decoded.structs.size(), 1u);
   BOOST_CHECK_LE(decoded.structs.front().fields.capacity(), 1u);
}

/// Keep existing packed ABI values, legacy varint behavior and large complete definitions accepted.
BOOST_AUTO_TEST_CASE(abi_raw_decoding_preserves_existing_encodings)
{
   const bytes aliased_zero{char(0x80), char(0x80), char(0x80), char(0x80), char(0x10), 0, 0, 0, 0, 0, 0, 0};
   BOOST_CHECK_NO_THROW(fc::raw::unpack<abi_def>(aliased_zero));

   abi_def large;
   constexpr size_t typedef_count = 262000;
   large.types.resize(typedef_count);
   const auto packed = fc::raw::pack(large);
   const auto decoded = fc::raw::unpack<abi_def>(packed);
   BOOST_CHECK_EQUAL(decoded.types.size(), typedef_count);
   BOOST_CHECK(fc::raw::pack(decoded) == packed);

   const auto contracts = std::filesystem::path(__FILE__).parent_path().parent_path() / "contracts";
   size_t checked = 0;
   for (const auto& entry : std::filesystem::recursive_directory_iterator(contracts)) {
      if (!entry.is_regular_file() || entry.path().extension() != ".abi")
         continue;
      BOOST_TEST_CONTEXT(entry.path().string()) {
         const auto abi = fc::json::from_file(entry.path()).as<abi_def>();
         const auto bytes = fc::raw::pack(abi);
         BOOST_CHECK(fc::raw::pack(fc::raw::unpack<abi_def>(bytes)) == bytes);
         ++checked;
      }
   }
   BOOST_CHECK_GT(checked, 0u);
}

// Exercise the real fixture path, including account ABI lookup, validation,
// action packing, and excessive input recursion rejection.
BOOST_AUTO_TEST_CASE(fixture_action_serialization_preserves_recursion_guard)
{ try {
   const std::string abi_json = R"({
      "version":"sysio::abi/1.0",
      "structs":[{"name":"entry","base":"","fields":[{"name":"children","type":"entry[]"}]}],
      "actions":[{"name":"visit","type":"entry","ricardian_contract":""}]
   })";
   testing::tester chain;
   const auto account = "abifixture"_n;
   chain.create_account(account);
   chain.set_abi(account, abi_json);
   const auto input = fc::json::from_string(R"({"children":[{"children":[]}]})");
   const auto action = chain.get_action(account, "visit"_n, {{account, config::active_name}}, input.get_object());
   BOOST_CHECK_EQUAL(action.account, account);
   BOOST_CHECK_EQUAL(action.name, "visit"_n);
   BOOST_CHECK_EQUAL(fc::to_hex(action.data), "0100");
   abi_serializer serializer(fc::json::from_string(abi_json).as<abi_def>(),
                             abi_serializer::create_depth_yield_function());
   const auto decoded = serializer.binary_to_variant("entry", action.data,
                                                     abi_serializer::create_depth_yield_function());
   const auto& children = decoded.get_object()["children"].get_array();
   BOOST_REQUIRE_EQUAL(children.size(), 1u);
   BOOST_CHECK(children.front().get_object()["children"].get_array().empty());

   fc::variant nested = fc::mutable_variant_object()("children", fc::variants{});
   for (size_t depth = 0; depth <= abi_serializer::max_recursion_depth; ++depth)
      nested = fc::mutable_variant_object()("children", fc::variants{std::move(nested)});
   BOOST_CHECK_THROW(chain.get_action(account, "visit"_n, {{account, config::active_name}}, nested.get_object()),
                     abi_recursion_depth_exception);
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_yield_guards_are_independent)
{
   auto depth_only = abi_serializer::create_depth_yield_function();
   BOOST_CHECK_NO_THROW(depth_only(abi_serializer::max_recursion_depth - 1));
   BOOST_CHECK_THROW(depth_only(abi_serializer::max_recursion_depth), abi_recursion_depth_exception);
   // An expired production budget must still fail with the exact deadline error.
   auto expired = abi_serializer::create_yield_function(fc::microseconds(0));
   BOOST_CHECK_THROW(expired(0), abi_serialization_deadline_exception);
}

// Verify the streaming `binary_to_json_stream` path emits byte-identical JSON to
// `to_string(binary_to_variant(...))` for the same packed bytes.  Called from the
// round-trip helpers below so every type already exercised by abi_tests gets a
// parity check on the streaming path for free.
void verify_stream_matches_variant( const abi_serializer& abis, const type_name& type, const bytes& packed, const std::string& variant_json )
{
   std::string stream_json;
   {
      fc::json_writer w(stream_json);
      abis.binary_to_json_stream(type, packed, w, yield_fn());
      BOOST_REQUIRE( w.balanced() );
   }
   BOOST_TEST( stream_json == variant_json );
}

/// A yield function made from an absolute deadline throws from that deadline on, however late it is made or first
/// called, and still checks the recursion depth. fc::time_point::maximum() sets no deadline.
BOOST_AUTO_TEST_CASE(abi_yield_until_absolute_deadline) try {
   const fc::time_point  start    = fc::time_point::now();
   fc::scoped_mock_clock clock(start);
   const fc::time_point  deadline = start + fc::microseconds(100);
   const abi_serializer::yield_function_t yield = abi_serializer::create_yield_function(deadline);

   fc::mock_time_traits::set_now(deadline - fc::microseconds(1));
   BOOST_CHECK_NO_THROW(yield(0));
   BOOST_CHECK_THROW(yield(abi_serializer::max_recursion_depth), abi_recursion_depth_exception);
   fc::mock_time_traits::set_now(deadline);
   BOOST_CHECK_THROW(yield(0), abi_serialization_deadline_exception);
   BOOST_CHECK_THROW(abi_serializer::create_yield_function(deadline)(0), abi_serialization_deadline_exception);

   const abi_serializer::yield_function_t unbounded = abi_serializer::create_yield_function(fc::time_point::maximum());
   fc::mock_time_traits::set_now(start + fc::hours(24 * 365));
   BOOST_CHECK_NO_THROW(unbounded(0));
} FC_LOG_AND_RETHROW()

// verify that round trip conversion, via bytes, reproduces the exact same data
fc::variant verify_byte_round_trip_conversion( const abi_serializer& abis, const type_name& type, const fc::variant& var )
{
   auto bytes = abis.variant_to_binary(type, var, yield_fn());
   auto b = abis.variant_to_binary(type, var, max_serialization_time );
   BOOST_TEST( b == bytes );

   auto var2 = abis.binary_to_variant(type, bytes, yield_fn());
   auto var3 = abis.binary_to_variant(type, b, max_serialization_time);

   std::string r2 = fc::json::to_string(var2, get_deadline());
   std::string r3 = fc::json::to_string(var3, get_deadline());
   BOOST_TEST( r2 == r3 );

   verify_stream_matches_variant( abis, type, bytes, r2 );

   auto bytes2 = abis.variant_to_binary(type, var2, yield_fn());
   auto bytes3 = abis.variant_to_binary(type, var3, max_serialization_time);
   BOOST_TEST( bytes2 == bytes3 );

   BOOST_TEST( fc::to_hex(bytes) == fc::to_hex(bytes2) );

   return var2;
}

void verify_round_trip_conversion( const abi_serializer& abis, const type_name& type, const std::string& json, const std::string& hex, const std::string& expected_json )
{
   auto var = fc::json::from_string(json);
   auto bytes = abis.variant_to_binary(type, var, yield_fn());
   BOOST_REQUIRE_EQUAL(fc::to_hex(bytes), hex);
   auto b = abis.variant_to_binary(type, var, max_serialization_time);
   BOOST_REQUIRE_EQUAL(fc::to_hex(b), hex);
   auto var2 = abis.binary_to_variant(type, bytes, yield_fn());
   BOOST_REQUIRE_EQUAL(fc::json::to_string(var2, get_deadline()), expected_json);
   auto var3 = abis.binary_to_variant(type, b, max_serialization_time );
   BOOST_REQUIRE_EQUAL(fc::json::to_string(var3, get_deadline()), expected_json);
   verify_stream_matches_variant(abis, type, bytes, expected_json);
   auto bytes2 = abis.variant_to_binary(type, var2, yield_fn());
   BOOST_REQUIRE_EQUAL(fc::to_hex(bytes2), hex);
   auto b2 = abis.variant_to_binary(type, var3, max_serialization_time);
   BOOST_REQUIRE_EQUAL(fc::to_hex(b2), hex);
}

void verify_round_trip_conversion( const abi_serializer& abis, const type_name& type, const std::string& json, const std::string& hex )
{
   verify_round_trip_conversion( abis, type, json, hex, json );
}

auto get_resolver(const abi_def& abi = abi_def())
{
   return [&abi](const account_name &name) -> std::optional<abi_serializer> {
      return abi_serializer(sysio_contract_abi(abi), yield_fn());
   };
}

// verify that round trip conversion, via actual class, reproduces the exact same data
template<typename T>
fc::variant verify_type_round_trip_conversion( const abi_serializer& abis, const type_name& type, const fc::variant& var )
{ try {

   auto bytes = abis.variant_to_binary(type, var, yield_fn());
   auto b = abis.variant_to_binary(type, var, max_serialization_time);

   T obj;
   abi_serializer::from_variant(var, obj, get_resolver(), yield_fn());

   T obj2;
   abi_serializer::from_variant(var, obj2, get_resolver(), max_serialization_time);

   fc::variant var2;
   abi_serializer::to_variant(obj, var2, get_resolver(), yield_fn());

   fc::variant var3;
   abi_serializer::to_variant(obj2, var3, get_resolver(), max_serialization_time);

   std::string r2 = fc::json::to_string(var2, get_deadline());
   std::string r3 = fc::json::to_string(var3, get_deadline());
   BOOST_TEST( r2 == r3 );

   // Each streaming path against its variant counterpart: an ABI decode leaves an absent binary extension out, while
   // the reflected struct shows it as null.
   verify_stream_matches_variant( abis, type, bytes,
                                  fc::json::to_string(abis.binary_to_variant(type, bytes, yield_fn()), get_deadline()) );
   BOOST_TEST( fc::to_json_string(obj) == r2 );

   auto bytes2 = abis.variant_to_binary(type, var2, yield_fn());
   auto b3 = abis.variant_to_binary(type, var3, max_serialization_time);
   BOOST_TEST( bytes2 == b3 );
   BOOST_TEST( b == b3 );

   BOOST_TEST( fc::to_hex(bytes) == fc::to_hex(bytes2) );

   return var2;
} FC_LOG_AND_RETHROW() }


    const char* my_abi = R"=====(
{
   "version": "sysio::abi/1.0",
   "types": [{
      "new_type_name": "type_name",
      "type": "string"
   },{
      "new_type_name": "field_name",
      "type": "string"
   },{
      "new_type_name": "fields",
      "type": "field_def[]"
   },{
      "new_type_name": "scope_name",
      "type": "name"
   }],
   "structs": [{
      "name": "abi_extension",
      "base": "",
      "fields": [{
         "name": "type",
         "type": "uint16"
      },{
         "name": "data",
         "type": "bytes"
      }]
   },{
      "name": "type_def",
      "base": "",
      "fields": [{
         "name": "new_type_name",
         "type": "type_name"
      },{
         "name": "type",
         "type": "type_name"
      }]
   },{
      "name": "field_def",
      "base": "",
      "fields": [{
         "name": "name",
         "type": "field_name"
      },{
         "name": "type",
         "type": "type_name"
      }]
   },{
      "name": "struct_def",
      "base": "",
      "fields": [{
         "name": "name",
         "type": "type_name"
      },{
         "name": "base",
         "type": "type_name"
      }{
         "name": "fields",
         "type": "field_def[]"
      }]
   },{
      "name": "action_def",
      "base": "",
      "fields": [{
         "name": "name",
         "type": "action_name"
      },{
         "name": "type",
         "type": "type_name"
      },{
         "name": "ricardian_contract",
         "type": "string"
      }]
   },{
      "name": "table_def",
      "base": "",
      "fields": [{
         "name": "name",
         "type": "table_name"
      },{
         "name": "index_type",
         "type": "type_name"
      },{
         "name": "key_names",
         "type": "field_name[]"
      },{
         "name": "key_types",
         "type": "type_name[]"
      },{
         "name": "type",
         "type": "type_name"
      }]
   },{
     "name": "clause_pair",
     "base": "",
     "fields": [{
         "name": "id",
         "type": "string"
     },{
         "name": "body",
         "type": "string"
     }]
   },{
      "name": "abi_def",
      "base": "",
      "fields": [{
         "name": "version",
         "type": "string"
      },{
         "name": "types",
         "type": "type_def[]"
      },{
         "name": "structs",
         "type": "struct_def[]"
      },{
         "name": "actions",
         "type": "action_def[]"
      },{
         "name": "tables",
         "type": "table_def[]"
      },{
         "name": "ricardian_clauses",
         "type": "clause_pair[]"
      },{
         "name": "abi_extensions",
         "type": "abi_extension[]"
      }]
   },{
      "name"  : "A",
      "base"  : "PublicKeyTypes",
      "fields": []
   },{
      "name": "signed_transaction",
      "base": "transaction",
      "fields": [{
         "name": "signatures",
         "type": "signature[]"
      },{
         "name": "context_free_data",
         "type": "bytes[]"
      }]
   },{
      "name": "PublicKeyTypes",
      "base" : "AssetTypes",
      "fields": [{
         "name": "publickey",
         "type": "public_key"
      },{
         "name": "publickey_arr",
         "type": "public_key[]"
      }]
    },{
      "name": "AssetTypes",
      "base" : "NativeTypes",
      "fields": [{
         "name": "asset",
         "type": "asset"
      },{
         "name": "asset_arr",
         "type": "asset[]"
      }]
    },{
      "name": "NativeTypes",
      "fields" : [{
         "name": "string",
         "type": "string"
      },{
         "name": "string_arr",
         "type": "string[]"
      },{
         "name": "block_timestamp_type",
         "type": "block_timestamp_type"
      },{
         "name": "time_point",
         "type": "time_point"
      },{
         "name": "time_point_arr",
         "type": "time_point[]"
      },{
         "name": "time_point_sec",
         "type": "time_point_sec"
      },{
         "name": "time_point_sec_arr",
         "type": "time_point_sec[]"
      },{
         "name": "signature",
         "type": "signature"
      },{
         "name": "signature_arr",
         "type": "signature[]"
      },{
         "name": "checksum256",
         "type": "checksum256"
      },{
         "name": "checksum256_arr",
         "type": "checksum256[]"
      },{
         "name": "fieldname",
         "type": "field_name"
      },{
         "name": "fieldname_arr",
         "type": "field_name[]"
      },{
         "name": "typename",
         "type": "type_name"
      },{
         "name": "typename_arr",
         "type": "type_name[]"
      },{
         "name": "uint8",
         "type": "uint8"
      },{
         "name": "uint8_arr",
         "type": "uint8[]"
      },{
         "name": "uint16",
         "type": "uint16"
      },{
         "name": "uint16_arr",
         "type": "uint16[]"
      },{
         "name": "uint32",
         "type": "uint32"
      },{
         "name": "uint32_arr",
         "type": "uint32[]"
      },{
         "name": "uint64",
         "type": "uint64"
      },{
         "name": "uint64_arr",
         "type": "uint64[]"
      },{
         "name": "uint128",
         "type": "uint128"
      },{
         "name": "uint128_arr",
         "type": "uint128[]"
      },{
         "name": "int8",
         "type": "int8"
      },{
         "name": "int8_arr",
         "type": "int8[]"
      },{
         "name": "int16",
         "type": "int16"
      },{
         "name": "int16_arr",
         "type": "int16[]"
      },{
         "name": "int32",
         "type": "int32"
      },{
         "name": "int32_arr",
         "type": "int32[]"
      },{
         "name": "int64",
         "type": "int64"
      },{
         "name": "int64_arr",
         "type": "int64[]"
      },{
         "name": "int128",
         "type": "int128"
      },{
         "name": "int128_arr",
         "type": "int128[]"
      },{
         "name": "name",
         "type": "name"
      },{
         "name": "name_arr",
         "type": "name[]"
      },{
         "name": "field",
         "type": "field_def"
      },{
         "name": "field_arr",
         "type": "field_def[]"
      },{
         "name": "struct",
         "type": "struct_def"
      },{
         "name": "struct_arr",
         "type": "struct_def[]"
      },{
         "name": "fields",
         "type": "fields"
      },{
         "name": "fields_arr",
         "type": "fields[]"
      },{
         "name": "accountname",
         "type": "account_name"
      },{
         "name": "accountname_arr",
         "type": "account_name[]"
      },{
         "name": "permname",
         "type": "permission_name"
      },{
         "name": "permname_arr",
         "type": "permission_name[]"
      },{
         "name": "actionname",
         "type": "action_name"
      },{
         "name": "actionname_arr",
         "type": "action_name[]"
      },{
         "name": "scopename",
         "type": "scope_name"
      },{
         "name": "scopename_arr",
         "type": "scope_name[]"
      },{
         "name": "permlvl",
         "type": "permission_level"
      },{
         "name": "permlvl_arr",
         "type": "permission_level[]"
      },{
         "name": "action",
         "type": "action"
      },{
         "name": "action_arr",
         "type": "action[]"
      },{
         "name": "permlvlwgt",
         "type": "permission_level_weight"
      },{
         "name": "permlvlwgt_arr",
         "type": "permission_level_weight[]"
      },{
         "name": "transaction",
         "type": "transaction"
      },{
         "name": "transaction_arr",
         "type": "transaction[]"
      },{
         "name": "strx",
         "type": "signed_transaction"
      },{
         "name": "strx_arr",
         "type": "signed_transaction[]"
      },{
         "name": "keyweight",
         "type": "key_weight"
      },{
         "name": "keyweight_arr",
         "type": "key_weight[]"
      },{
         "name": "authority",
         "type": "authority"
      },{
         "name": "authority_arr",
         "type": "authority[]"
      },{
         "name": "typedef",
         "type": "type_def"
      },{
         "name": "typedef_arr",
         "type": "type_def[]"
      },{
         "name": "actiondef",
         "type": "action_def"
      },{
         "name": "actiondef_arr",
         "type": "action_def[]"
      },{
         "name": "tabledef",
         "type": "table_def"
      },{
         "name": "tabledef_arr",
         "type": "table_def[]"
      },{
         "name": "abidef",
         "type": "abi_def"
      },{
         "name": "abidef_arr",
         "type": "abi_def[]"
      }]
    }
  ],
  "actions": [],
  "tables": [],
  "ricardian_clauses": [{"id":"clause A","body":"clause body A"},
              {"id":"clause B","body":"clause body B"}],
  "abi_extensions": []
}
)=====";

BOOST_AUTO_TEST_CASE(std_array_types)
{ try {

   const char* test_abi = R"=====(
   {
       "version": "sysio::abi/1.0",
       "types": [],
       "structs": [{
           "name": "test",
           "base": "",
           "fields": [{
               "name": "a",
               "type": "uint8[5]"
           }]
       }],
       "actions": [],
       "tables": [],
       "ricardian_clauses": []
   }
   )=====";

   auto abi = fc::json::from_string(test_abi).as<abi_def>();

   abi_serializer abis(sysio_contract_abi(abi), yield_fn());

   const char* test_data = R"=====(
   {
     "a" : [1, 2, 3, 4, 5]
   }
   )=====";


   auto var = fc::json::from_string(test_data);
   verify_byte_round_trip_conversion(abi_serializer{std::move(abi), yield_fn()}, "test", var);

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(std_array_types_short)
{ try {

   const char* test_abi = R"=====(
   {
       "version": "sysio::abi/1.0",
       "types": [],
       "structs": [{
           "name": "test",
           "base": "",
           "fields": [{
               "name": "a",
               "type": "uint8[5]"
           }]
       }],
       "actions": [],
       "tables": [],
       "ricardian_clauses": []
   }
   )=====";

   auto abi = fc::json::from_string(test_abi).as<abi_def>();

   abi_serializer abis(sysio_contract_abi(abi), yield_fn());

   const char* test_data = R"=====(
   {
     "a" : [1, 2, 3, 4]
   }
   )=====";

   // Check that providing the wrong number of values for a fixed size array type triggers an exception
   // -------------------------------------------------------------------------------------------------
   auto is_assert_exception = [](const auto& e) -> bool {
      wlog("{}", e.to_string()); return true;
   };

   auto var = fc::json::from_string(test_data);

   BOOST_CHECK_EXCEPTION( verify_byte_round_trip_conversion(abi_serializer{std::move(abi), yield_fn()}, "test", var),
                          pack_exception, is_assert_exception );

   BOOST_CHECK_EXCEPTION( abis.variant_to_binary("test", var, yield_fn()), pack_exception,
                          sysio::testing::fc_exception_message_is(
                             "Incorrect number of values provided (4) for fixed-size (5) array type") );

} FC_LOG_AND_RETHROW() }

/// The size of a fixed-size array type is all digits and fits 32 bits; any other size makes the type invalid.
BOOST_AUTO_TEST_CASE(std_array_malformed_sizes)
{ try {

   // An ABI whose struct `test` has one field `a` of `field_type`.
   const auto make_abi = [](const std::string& field_type) -> abi_def {
      abi_def abi;
      abi.version = "sysio::abi/1.0";
      abi.structs.push_back(struct_def{"test", "", {field_def{"a", field_type}}});
      return abi;
   };

   for( const std::string type : {"uint8[0]", "uint8[1]", "uint8[4294967295]"} ) {
      BOOST_TEST_CONTEXT(type) {
         abi_serializer abis;
         BOOST_CHECK_NO_THROW( abis.set_abi(sysio_contract_abi(make_abi(type)), yield_fn()) );
      }
   }

   for( const std::string type : {"uint8[4294967296]", "uint8[4294967301]", "uint8[18446744073709551616]",
                                  "uint8[99999999999999999999999999]", "uint8[-1]", "uint8[+1]", "uint8[ 1]",
                                  "uint8[1 ]", "uint8[1a]", "uint8[0x10]", "uint8[1][", "uint8[[1]", "uint8[1]]",
                                  "uint8[1]?"} ) {
      BOOST_TEST_CONTEXT(type) {
         abi_serializer abis;
         BOOST_CHECK_THROW( abis.set_abi(sysio_contract_abi(make_abi(type)), yield_fn()), invalid_type_inside_abi );
      }
   }

   // A type name cannot take a spelling whose array size does not fit.
   {
      const std::string oversized = "uint8[4294967297]";
      abi_def abi = make_abi(oversized);
      abi.types.push_back(type_def{oversized, "uint16"});
      abi_serializer abis;
      BOOST_CHECK_THROW( abis.set_abi(sysio_contract_abi(abi), yield_fn()), invalid_type_inside_abi );
   }

   // An array size that does not fit is an error, not an unknown type whose value is taken as hex bytes.
   {
      const abi_serializer abis;
      const std::string oversized = "uint8[4294967297]";
      BOOST_CHECK_THROW( abis.variant_to_binary(oversized, fc::variant("aabb"), yield_fn()), invalid_type_inside_abi );
      BOOST_CHECK_THROW( abis.binary_to_variant(oversized, bytes{1}, yield_fn()), invalid_type_inside_abi );
   }

   // A zero-length array packs to no bytes, and the field after it starts where the array would.
   {
      abi_def abi = make_abi("uint8[0]");
      abi.structs[0].fields.push_back(field_def{"b", "uint8"});
      const abi_serializer abis(sysio_contract_abi(abi), yield_fn());
      const std::string json = R"({"a":[],"b":5})";
      const bytes bin = abis.variant_to_binary("test", fc::json::from_string(json), yield_fn());
      BOOST_TEST(bin == bytes{5});
      BOOST_TEST(fc::json::to_string(abis.binary_to_variant("test", bin, yield_fn()), get_deadline()) == json);
   }

   // Fewer bytes than the array holds.
   {
      const abi_serializer abis(sysio_contract_abi(make_abi("uint8[3]")), yield_fn());
      const bytes short_bin{1, 2};
      BOOST_CHECK_THROW( abis.binary_to_variant("test", short_bin, yield_fn()), unpack_exception );
   }

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(optional_std_array)
{ try {

   const char* test_abi = R"=====(
   {
       "version": "sysio::abi/1.0",
       "types": [],
       "structs": [{
           "name": "test",
           "base": "",
           "fields": [{
               "name": "a",
               "type": "uint8[2]?"
           }]
       }],
       "actions": [],
       "tables": [],
       "ricardian_clauses": []
   }
   )=====";

   auto abi = fc::json::from_string(test_abi).as<abi_def>();

   auto log_exception = [](const auto& e) -> bool {
      wlog("{}", e.to_string()); return true;
   };
   abi_serializer abis;

   // As optional fixed size arrays are not supported in the abi, verify that they are rejected.
   // ------------------------------------------------------------------------------------------
   BOOST_CHECK_EXCEPTION( abis.set_abi(sysio_contract_abi(abi), yield_fn()), invalid_type_inside_abi, log_exception );

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(optional_vector)
{ try {

   const char* test_abi = R"=====(
   {
       "version": "sysio::abi/1.0",
       "types": [],
       "structs": [{
           "name": "test",
           "base": "",
           "fields": [{
               "name": "a",
               "type": "uint8[]?"
           }]
       }],
       "actions": [],
       "tables": [],
       "ricardian_clauses": []
   }
   )=====";

   auto abi = fc::json::from_string(test_abi).as<abi_def>();

   auto log_exception = [](const auto& e) -> bool {
      wlog("{}", e.to_string()); return true;
   };
   abi_serializer abis;

   // As optional variable size arrays are not supported in the abi, verify that they are rejected.
   // ---------------------------------------------------------------------------------------------
   BOOST_CHECK_EXCEPTION( abis.set_abi(sysio_contract_abi(abi), yield_fn()), invalid_type_inside_abi, log_exception );

} FC_LOG_AND_RETHROW() }



BOOST_AUTO_TEST_CASE(slug_name_builtin_type)
{ try {
   // Guards the `slug_name` entry in configure_built_in_types(). Without it the
   // spelling resolves as neither builtin nor struct and set_abi's validate()
   // throws invalid_type_inside_abi; with a same-named ABI struct present it
   // would instead serialize as {"value":N}. The converted table-read sweep in
   // contracts/tests cannot catch either case, because fc::slug_name's
   // from_variant accepts the string, the integer AND the object form, so those
   // reads pass identically whether or not this registration exists.
   // The `slug_name` struct_def below is NOT filler. The five registry ABIs on this
   // branch no longer emit it -- abigen stopped once slug_name became a real builtin --
   // so this fixture now stands in for a DEPLOYED or legacy ABI that still carries the
   // shadowed definition, which set_abi must keep resolving the same way. And
   // `slug_name` is the ONLY builtin name so shadowed (`symbol`, `name`,
   // `asset` appear in no `structs[]`). `set_abi` has no collision check, so
   // the ABI is genuinely ambiguous and is resolved only by LOOKUP ORDER —
   // `built_in_types` at abi_serializer.cpp:706 before `structs` at :778. If
   // the struct ever won, the field would still encode to 8 bytes but
   // `binary_to_variant` would yield `{"value":N}`, so the `is_string()`
   // assertions below are what pin the precedence.
   const char* test_abi = R"=====(
   {
       "version": "sysio::abi/1.0",
       "types": [],
       "structs": [{
           "name": "slug_name",
           "base": "",
           "fields": [{
               "name": "value",
               "type": "uint64"
           }]
       },{
           "name": "regrow",
           "base": "",
           "fields": [{
               "name": "code",
               "type": "slug_name"
           }]
       }],
       "actions": [],
       "tables": [],
       "ricardian_clauses": []
   }
   )=====";

   auto abi = fc::json::from_string(test_abi).as<abi_def>();
   abi_serializer abis(sysio_contract_abi(abi), yield_fn());

   // Both lookups resolve, and the BUILTIN is the one that wins. Asserting the
   // serializer's own post-`set_abi` view is stronger than inspecting the input
   // `abi_def`: it proves `set_abi` KEPT the struct_def rather than dropping or
   // rejecting it, which is what makes the ambiguity real. Note that if the
   // struct won instead, the inputs below would not merely render differently —
   // they would not encode at all, because the struct branch throws
   // `pack_exception` for a non-object/array input (abi_serializer.cpp:831).
   BOOST_REQUIRE( abis.is_builtin_type("slug_name") );
   BOOST_REQUIRE( abis.is_struct("slug_name") );

   // A canonical slug is carried as its STRING spelling, in 8 bytes.
   auto bytes = abis.variant_to_binary(
      "regrow", fc::json::from_string(R"({"code":"ETH"})"), yield_fn());
   BOOST_REQUIRE_EQUAL(bytes.size(), 8u);
   auto back = abis.binary_to_variant("regrow", bytes, yield_fn());
   BOOST_REQUIRE(back.get_object()["code"].is_string());
   BOOST_CHECK_EQUAL(back.get_object()["code"].as_string(), "ETH");

   // A JSON number is never a slug carrier: the field carries a SPELLING, so a number
   // is refused rather than read as a packed value. (`from_variant` also takes the
   // transitional `{"value": N}` object; a bare number is not that.)
   BOOST_CHECK_THROW(
      abis.variant_to_binary("regrow", fc::json::from_string(R"({"code":7})"), yield_fn()),
      fc::exception);

   // A value with no canonical spelling renders anyway — you get what you get. Every value
   // below 2^42 has a zero in the leading symbol slot, so `to_string` truncates
   // it to "", the same text zero renders. The conversion is TOTAL, exactly like
   // `name` (`database_utils.hpp`: `name(raw).to_string()`): a read path that
   // throws costs the whole scan, and a raw uint64 that spells nothing is
   // self-inflicted — nothing validates the raw ctor for either type.
   const std::vector<char> planted{ 7, 0, 0, 0, 0, 0, 0, 0 };  // packed LE uint64 7
   auto rendered = abis.binary_to_variant("regrow", planted, yield_fn());
   BOOST_CHECK_EQUAL(rendered.get_object()["code"].as_string(), "");

} FC_LOG_AND_RETHROW() }

// A JSON value outside the range of a 64-bit integer type is rejected, not packed as its two's complement.
BOOST_AUTO_TEST_CASE(integer_64_bit_types_reject_out_of_range_values)
{ try {

   const char* test_abi = R"=====(
   {
       "version": "sysio::abi/1.1",
       "types": [],
       "structs": [{
           "name": "wide",
           "base": "",
           "fields": [{
               "name": "unsigned64",
               "type": "uint64"
           },{
               "name": "signed64",
               "type": "int64"
           }]
       }],
       "actions": [],
       "tables": [],
       "ricardian_clauses": [],
       "enums": [{
           "name": "level",
           "type": "uint64",
           "values": [{"name": "low", "value": 0}, {"name": "high", "value": 9223372036854775807}]
       }]
   }
   )=====";

   abi_serializer abis(fc::json::from_string(test_abi).as<abi_def>(), yield_fn());

   // The hex of `json` packed as `type`, or the name of the exception packing it threw.
   const auto pack = [&](const std::string& type, const std::string& json) -> std::string {
      try {
         return fc::to_hex(abis.variant_to_binary(type, fc::json::from_string(json), yield_fn()));
      } catch( const fc::exception& e ) {
         return e.name();
      }
   };
   const std::string rejected = "parse_error_exception";

   // Each type holds its whole range. The values past either end used to pack as the bytes in the comments.
   for( const std::string type : {"uint64", "varint_uint64"} ) {
      BOOST_TEST_CONTEXT(type) {
         BOOST_TEST(pack(type, "0") == "0000000000000000");
         BOOST_TEST(pack(type, "9223372036854775807") == "ffffffffffffff7f");
         BOOST_TEST(pack(type, "9223372036854775808") == "0000000000000080");
         BOOST_TEST(pack(type, "18446744073709551615") == "ffffffffffffffff");
         BOOST_TEST(pack(type, "-1") == rejected);                     // ffffffffffffffff
         BOOST_TEST(pack(type, "-9223372036854775808") == rejected);   // 0000000000000080
      }
   }
   for( const std::string type : {"int64", "varint_int64"} ) {
      BOOST_TEST_CONTEXT(type) {
         BOOST_TEST(pack(type, "-9223372036854775808") == "0000000000000080");
         BOOST_TEST(pack(type, "-1") == "ffffffffffffffff");
         BOOST_TEST(pack(type, "0") == "0000000000000000");
         BOOST_TEST(pack(type, "9223372036854775807") == "ffffffffffffff7f");
         BOOST_TEST(pack(type, "9223372036854775808") == rejected);    // 0000000000000080
         BOOST_TEST(pack(type, "18446744073709551615") == rejected);   // ffffffffffffffff
      }
   }

   // A number given as a string is held to the same range. A leading '+' is accepted, and "-0" is zero.
   BOOST_TEST(pack("uint64", R"("18446744073709551615")") == "ffffffffffffffff");
   BOOST_TEST(pack("uint64", R"("+1")") == "0100000000000000");
   BOOST_TEST(pack("uint64", R"("-0")") == "0000000000000000");
   BOOST_TEST(pack("uint64", R"("-1")") == rejected);                      // ffffffffffffffff
   BOOST_TEST(pack("uint64", R"("-18446744073709551361")") == rejected);   // ff00000000000000
   BOOST_TEST(pack("uint64", R"("18446744073709551616")") == rejected);
   BOOST_TEST(pack("int64", R"("-9223372036854775808")") == "0000000000000080");
   BOOST_TEST(pack("int64", R"("+1")") == "0100000000000000");
   BOOST_TEST(pack("int64", R"("9223372036854775808")") == rejected);
   BOOST_TEST(pack("int64", R"("-9223372036854775809")") == rejected);

   // A number with a fraction truncates toward zero before it is range-checked.
   BOOST_TEST(pack("uint64", "1.9") == "0100000000000000");
   BOOST_TEST(pack("uint64", "-0.9") == "0000000000000000");
   BOOST_TEST(pack("uint64", "-1.0") == rejected);
   BOOST_TEST(pack("uint64", "18446744073709551616.0") == rejected);
   BOOST_TEST(pack("uint64", "1000000000000000000000000000000.0") == rejected);
   BOOST_TEST(pack("int64", "-1.9") == "ffffffffffffffff");
   BOOST_TEST(pack("int64", "9223372036854775808.0") == rejected);
   BOOST_TEST(pack("int64", "-1000000000000000000000000000000.0") == rejected);

   // Arrays, optionals, struct fields and an enum's integer form pack through the element type.
   BOOST_TEST(pack("uint64[]", "[0,18446744073709551615]") == "020000000000000000ffffffffffffffff");
   BOOST_TEST(pack("uint64[]", "[0,-1]") == rejected);
   BOOST_TEST(pack("int64[]", "[-1,18446744073709551615]") == rejected);
   BOOST_TEST(pack("uint64?", "null") == "00");
   BOOST_TEST(pack("uint64?", "-1") == rejected);
   BOOST_TEST(pack("int64?", "18446744073709551615") == rejected);
   BOOST_TEST(pack("wide", R"({"unsigned64":18446744073709551615,"signed64":-9223372036854775808})") ==
              "ffffffffffffffff0000000000000080");
   BOOST_TEST(pack("wide", R"({"unsigned64":-1,"signed64":0})") == rejected);
   BOOST_TEST(pack("wide", R"({"unsigned64":0,"signed64":18446744073709551615})") == rejected);
   BOOST_TEST(pack("level", R"("high")") == "ffffffffffffff7f");
   BOOST_TEST(pack("level", "9223372036854775807") == "ffffffffffffff7f");
   BOOST_TEST(pack("level", "-1") == rejected);

   // The narrower integer types read through the same 64-bit conversions. `bool` packs as a uint8.
   for( const std::string type : {"uint8", "uint16", "uint32", "varuint32", "bool"} )
      BOOST_TEST(pack(type, "-1") == rejected, type);
   for( const std::string type : {"int8", "int16", "int32", "varint32"} )
      BOOST_TEST(pack(type, "18446744073709551615") == rejected, type);

   // Both serialization entry points reject.
   BOOST_CHECK_THROW(abis.variant_to_binary("uint64", fc::json::from_string("-1"), max_serialization_time),
                     fc::parse_error_exception);
   BOOST_CHECK_THROW(abis.variant_to_binary("int64", fc::json::from_string("18446744073709551615"),
                                            max_serialization_time),
                     fc::parse_error_exception);

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(uint_types)
{ try {

   const char* test_abi = R"=====(
   {
       "version": "sysio::abi/1.0",
       "types": [],
       "structs": [{
           "name": "transfer",
           "base": "",
           "fields": [{
               "name": "amount64",
               "type": "uint64"
           },{
               "name": "amount32",
               "type": "uint32"
           },{
               "name": "amount16",
               "type": "uint16"
           },{
               "name": "amount8",
               "type": "uint8"
           }]
       }],
       "actions": [],
       "tables": [],
       "ricardian_clauses": []
   }
   )=====";

   auto abi = fc::json::from_string(test_abi).as<abi_def>();

   abi_serializer abis(sysio_contract_abi(abi), yield_fn());

   const char* test_data = R"=====(
   {
     "amount64" : 64,
     "amount32" : 32,
     "amount16" : 16,
     "amount8"  : 8,
   }
   )=====";


   auto var = fc::json::from_string(test_data);
   verify_byte_round_trip_conversion(abi_serializer{std::move(abi), yield_fn()}, "transfer", var);

} FC_LOG_AND_RETHROW() }

// A JSON value outside the range of an integer type narrower than 64 bits is rejected, not packed modulo the type's
// width. `bool` packs as a uint8.
BOOST_AUTO_TEST_CASE(narrow_integer_types_reject_out_of_range_values)
{ try {

   const char* test_abi = R"=====(
   {
       "version": "sysio::abi/1.1",
       "types": [],
       "structs": [{
           "name": "narrow",
           "base": "",
           "fields": [{
               "name": "flag",
               "type": "bool"
           },{
               "name": "amount8",
               "type": "uint8"
           },{
               "name": "amount32",
               "type": "int32"
           }]
       }],
       "actions": [],
       "tables": [],
       "ricardian_clauses": [],
       "enums": [{
           "name": "color",
           "type": "uint8",
           "values": [{"name": "red", "value": 0}, {"name": "green", "value": 255}]
       }]
   }
   )=====";

   abi_serializer abis(fc::json::from_string(test_abi).as<abi_def>(), yield_fn());

   // The hex of `json` packed as `type`, or the name of the exception packing it threw.
   const auto pack = [&](const std::string& type, const std::string& json) -> std::string {
      try {
         return fc::to_hex(abis.variant_to_binary(type, fc::json::from_string(json), yield_fn()));
      } catch( const fc::exception& e ) {
         return e.name();
      }
   };
   const std::string rejected = "parse_error_exception";

   // Each type holds its whole range, and nothing one past either end.
   BOOST_TEST(pack("uint8", "0") == "00");
   BOOST_TEST(pack("uint8", "255") == "ff");
   BOOST_TEST(pack("uint8", "-1") == rejected);
   BOOST_TEST(pack("uint8", "256") == rejected);

   BOOST_TEST(pack("int8", "-128") == "80");
   BOOST_TEST(pack("int8", "127") == "7f");
   BOOST_TEST(pack("int8", "-129") == rejected);
   BOOST_TEST(pack("int8", "128") == rejected);

   BOOST_TEST(pack("uint16", "0") == "0000");
   BOOST_TEST(pack("uint16", "65535") == "ffff");
   BOOST_TEST(pack("uint16", "-1") == rejected);
   BOOST_TEST(pack("uint16", "65536") == rejected);

   BOOST_TEST(pack("int16", "-32768") == "0080");
   BOOST_TEST(pack("int16", "32767") == "ff7f");
   BOOST_TEST(pack("int16", "-32769") == rejected);
   BOOST_TEST(pack("int16", "32768") == rejected);

   BOOST_TEST(pack("uint32", "0") == "00000000");
   BOOST_TEST(pack("uint32", "4294967295") == "ffffffff");
   BOOST_TEST(pack("uint32", "-1") == rejected);
   BOOST_TEST(pack("uint32", "4294967296") == rejected);

   BOOST_TEST(pack("int32", "-2147483648") == "00000080");
   BOOST_TEST(pack("int32", "2147483647") == "ffffff7f");
   BOOST_TEST(pack("int32", "-2147483649") == rejected);
   BOOST_TEST(pack("int32", "2147483648") == rejected);

   // Values that an unchecked narrowing wraps back into range.
   BOOST_TEST(pack("uint8", "260") == rejected);                    // 4
   BOOST_TEST(pack("uint8", "18446744073709551615") == rejected);   // 255
   BOOST_TEST(pack("int8", "255") == rejected);                     // -1
   BOOST_TEST(pack("int8", "18446744073709551615") == rejected);    // -1
   BOOST_TEST(pack("int8", "-9223372036854775808") == rejected);    // 0
   BOOST_TEST(pack("uint16", "65540") == rejected);                 // 4
   BOOST_TEST(pack("int16", "65535") == rejected);                  // -1
   BOOST_TEST(pack("uint32", "4294967300") == rejected);            // 4
   BOOST_TEST(pack("uint32", "9223372036854775807") == rejected);   // 4294967295
   BOOST_TEST(pack("int32", "4294967295") == rejected);             // -1
   BOOST_TEST(pack("int32", "18446744073709551615") == rejected);   // -1

   // A number given as a string is held to the same range.
   BOOST_TEST(pack("uint8", R"("255")") == "ff");
   BOOST_TEST(pack("uint8", R"("256")") == rejected);
   BOOST_TEST(pack("uint8", R"("-1")") == rejected);
   BOOST_TEST(pack("uint8", R"("-18446744073709551361")") == rejected);   // 255 when parsed as a uint64
   BOOST_TEST(pack("int8", R"("-128")") == "80");
   BOOST_TEST(pack("int8", R"("128")") == rejected);
   BOOST_TEST(pack("uint16", R"("65536")") == rejected);
   BOOST_TEST(pack("int16", R"("-32769")") == rejected);
   BOOST_TEST(pack("uint32", R"("4294967295")") == "ffffffff");
   BOOST_TEST(pack("uint32", R"("4294967296")") == rejected);
   BOOST_TEST(pack("uint32", R"("-1")") == rejected);
   BOOST_TEST(pack("int32", R"("-2147483648")") == "00000080");
   BOOST_TEST(pack("int32", R"("2147483648")") == rejected);

   // A fractional number truncates toward zero before it is range-checked.
   BOOST_TEST(pack("uint8", "255.9") == "ff");
   BOOST_TEST(pack("uint8", "256.0") == rejected);
   BOOST_TEST(pack("uint8", "-1.0") == rejected);
   BOOST_TEST(pack("int8", "-128.9") == "80");
   BOOST_TEST(pack("int8", "-129.0") == rejected);

   BOOST_TEST(pack("bool", "true") == "01");
   BOOST_TEST(pack("bool", "false") == "00");
   BOOST_TEST(pack("bool", "1") == "01");
   BOOST_TEST(pack("bool", "0") == "00");
   BOOST_TEST(pack("bool", "256") == rejected);   // 0, false
   BOOST_TEST(pack("bool", "257") == rejected);   // 1, true
   BOOST_TEST(pack("bool", "-1") == rejected);

   // Arrays, optionals, struct fields and an enum's integer form all pack through the element type.
   BOOST_TEST(pack("uint8[]", "[0,255]") == "0200ff");
   BOOST_TEST(pack("uint8[]", "[0,256]") == rejected);
   BOOST_TEST(pack("int16[]", "[-32768,32768]") == rejected);
   BOOST_TEST(pack("uint16?", "65535") == "01ffff");
   BOOST_TEST(pack("uint16?", "null") == "00");
   BOOST_TEST(pack("uint16?", "65536") == rejected);
   BOOST_TEST(pack("narrow", R"({"flag":true,"amount8":255,"amount32":-2147483648})") == "01ff00000080");
   BOOST_TEST(pack("narrow", R"({"flag":256,"amount8":0,"amount32":0})") == rejected);
   BOOST_TEST(pack("narrow", R"({"flag":true,"amount8":260,"amount32":0})") == rejected);
   BOOST_TEST(pack("narrow", R"({"flag":true,"amount8":0,"amount32":2147483648})") == rejected);
   BOOST_TEST(pack("color", R"("green")") == "ff");
   BOOST_TEST(pack("color", "255") == "ff");
   BOOST_TEST(pack("color", "256") == rejected);   // red
   BOOST_TEST(pack("color", "511") == rejected);   // green

   // Both serialization entry points reject.
   BOOST_CHECK_THROW(abis.variant_to_binary("uint8", fc::json::from_string("260"), max_serialization_time),
                     fc::parse_error_exception);

} FC_LOG_AND_RETHROW() }


// int64/uint64 quoting boundaries through the ABI paths: values with magnitude past
// fc::json_integer_quote_magnitude (0xffffffff) emit as quoted JSON strings, values at the
// boundary stay bare -- and binary_to_json_stream must agree byte-for-byte with
// binary_to_variant + json::to_string (verify_byte_round_trip_conversion runs
// verify_stream_matches_variant on every case).
BOOST_AUTO_TEST_CASE(large_int_quoting_boundaries)
{ try {

   const char* test_abi = R"=====(
   {
       "version": "sysio::abi/1.0",
       "types": [],
       "structs": [{
           "name": "int_boundaries",
           "base": "",
           "fields": [{
               "name": "i64_bare_max",
               "type": "int64"
           },{
               "name": "i64_quoted",
               "type": "int64"
           },{
               "name": "i64_neg_bare",
               "type": "int64"
           },{
               "name": "i64_neg_quoted",
               "type": "int64"
           },{
               "name": "u64_bare",
               "type": "uint64"
           },{
               "name": "u64_quoted",
               "type": "uint64"
           }]
       }],
       "actions": [],
       "tables": [],
       "ricardian_clauses": []
   }
   )=====";

   abi_serializer abis(fc::json::from_string(test_abi).as<abi_def>(), yield_fn());

   const char* test_data = R"=====(
   {
     "i64_bare_max"   : 4294967295,
     "i64_quoted"     : "4294967296",
     "i64_neg_bare"   : -4294967295,
     "i64_neg_quoted" : "-4294967296",
     "u64_bare"       : 4294967295,
     "u64_quoted"     : "18446744073709551615"
   }
   )=====";

   auto var2 = verify_byte_round_trip_conversion(abis, "int_boundaries", fc::json::from_string(test_data));

   // Pin the emitted shapes: at the quote magnitude stays bare, one past it emits quoted.
   const std::string json = fc::json::to_string(var2, get_deadline());
   BOOST_CHECK(json.find("\"i64_bare_max\":4294967295") != std::string::npos);
   BOOST_CHECK(json.find("\"i64_quoted\":\"4294967296\"") != std::string::npos);
   BOOST_CHECK(json.find("\"i64_neg_bare\":-4294967295") != std::string::npos);
   BOOST_CHECK(json.find("\"i64_neg_quoted\":\"-4294967296\"") != std::string::npos);
   BOOST_CHECK(json.find("\"u64_bare\":4294967295") != std::string::npos);
   BOOST_CHECK(json.find("\"u64_quoted\":\"18446744073709551615\"") != std::string::npos);

} FC_LOG_AND_RETHROW() }

// Non-finite float32/float64 bit patterns through the ABI paths: the variant path
// (s_fc_to_string) formats non-finite doubles explicitly as "nan" / "-nan" / "inf" /
// "-inf" -- platform-independent, unlike the C library formatting it bypasses (glibc
// prints "-nan" where Apple prints "nan") -- and binary_to_json_stream must agree
// byte-for-byte.  NaN never compares, so its sign only survives via signbit -- and
// since no JSON input can produce a NaN, the packed bytes are built directly from raw
// bit patterns, exactly as an arbitrary on-chain payload could.
BOOST_AUTO_TEST_CASE(non_finite_float_sign_parity)
{ try {

   const char* test_abi = R"=====(
   {
       "version": "sysio::abi/1.0",
       "types": [],
       "structs": [{
           "name": "floats",
           "base": "",
           "fields": [{
               "name": "f64_pos_nan",
               "type": "float64"
           },{
               "name": "f64_neg_nan",
               "type": "float64"
           },{
               "name": "f64_neg_inf",
               "type": "float64"
           },{
               "name": "f32_neg_nan",
               "type": "float32"
           }]
       }],
       "actions": [],
       "tables": [],
       "ricardian_clauses": []
   }
   )=====";

   abi_serializer abis(fc::json::from_string(test_abi).as<abi_def>(), yield_fn());

   const double f64_pos_nan = std::bit_cast<double>(uint64_t{0x7FF8000000000000ULL});
   const double f64_neg_nan = std::bit_cast<double>(uint64_t{0xFFF8000000000000ULL});
   const double f64_neg_inf = -std::numeric_limits<double>::infinity();
   const float  f32_neg_nan = std::bit_cast<float>(uint32_t{0xFFC00000u});

   bytes packed(3 * sizeof(double) + sizeof(float));
   fc::datastream<char*> ds(packed.data(), packed.size());
   fc::raw::pack(ds, f64_pos_nan);
   fc::raw::pack(ds, f64_neg_nan);
   fc::raw::pack(ds, f64_neg_inf);
   fc::raw::pack(ds, f32_neg_nan);

   const std::string variant_json =
      fc::json::to_string(abis.binary_to_variant("floats", packed, yield_fn()), get_deadline());

   // Pin the legacy shapes, sign included.
   BOOST_CHECK(variant_json.find("\"f64_pos_nan\":\"nan\"") != std::string::npos);
   BOOST_CHECK(variant_json.find("\"f64_neg_nan\":\"-nan\"") != std::string::npos);
   BOOST_CHECK(variant_json.find("\"f64_neg_inf\":\"-inf\"") != std::string::npos);
   BOOST_CHECK(variant_json.find("\"f32_neg_nan\":\"-nan\"") != std::string::npos);

   verify_stream_matches_variant(abis, "floats", packed, variant_json);

} FC_LOG_AND_RETHROW() }

// Built-in arrays stream through their own unpack helper, which must cap the element count at
// MAX_NUM_ARRAY_ELEMENTS like the variant path's fc::raw vector unpack. The payload carries
// every element, so only the cap can reject it.
BOOST_AUTO_TEST_CASE(stream_built_in_array_limit)
{ try {
   const char* test_abi = R"=====(
   {
      "version": "sysio::abi/1.0",
      "types": [],
      "structs": [{ "name": "arr", "base": "", "fields": [{ "name": "items", "type": "uint8[]" }] }],
      "actions": [], "tables": [], "ricardian_clauses": []
   }
   )=====";
   abi_serializer abis(fc::json::from_string(test_abi).as<abi_def>(), yield_fn());

   constexpr uint32_t over_limit = MAX_NUM_ARRAY_ELEMENTS + 1;
   bytes packed = fc::raw::pack(fc::unsigned_int(over_limit));
   packed.resize(packed.size() + over_limit);

   BOOST_CHECK_THROW(abis.binary_to_variant("arr", packed, yield_fn()), unpack_exception);
   std::string stream_json;
   fc::json_writer w(stream_json);
   BOOST_CHECK_THROW(abis.binary_to_json_stream("arr", packed, w, yield_fn()), unpack_exception);
} FC_LOG_AND_RETHROW() }

// A built-in optional's presence flag is a bool: like the variant path's fc::raw optional
// unpack, the stream path rejects any byte but 0 or 1 instead of reading it as present.
BOOST_AUTO_TEST_CASE(stream_built_in_optional_presence_flag)
{ try {
   const char* test_abi = R"=====(
   {
      "version": "sysio::abi/1.0",
      "types": [],
      "structs": [{ "name": "opt", "base": "", "fields": [{ "name": "maybe", "type": "uint32?" }] }],
      "actions": [], "tables": [], "ricardian_clauses": []
   }
   )=====";
   abi_serializer abis(fc::json::from_string(test_abi).as<abi_def>(), yield_fn());

   constexpr char invalid_presence = 2;
   bytes packed{invalid_presence};
   const auto value = fc::raw::pack(uint32_t{1});
   packed.insert(packed.end(), value.begin(), value.end());

   BOOST_CHECK_THROW(abis.binary_to_variant("opt", packed, yield_fn()), unpack_exception);
   std::string stream_json;
   fc::json_writer w(stream_json);
   BOOST_CHECK_THROW(abis.binary_to_json_stream("opt", packed, w, yield_fn()), unpack_exception);
} FC_LOG_AND_RETHROW() }

namespace {
   // An ABI of structs named <prefix>0 .. <prefix><levels>: <prefix>0 holds a uint8, and each further struct
   // derives from (inherit) or wraps (nest) the one below it.
   abi_def make_depth_chain_abi(const std::string& prefix, size_t levels, bool inherit) {
      abi_def abi;
      abi.version = "sysio::abi/1.0";
      abi.structs.push_back(struct_def{prefix + "0", "", {{"value", "uint8"}}});
      for (size_t i = 1; i <= levels; ++i) {
         const std::string below = prefix + std::to_string(i - 1);
         if (inherit)
            abi.structs.push_back(struct_def{prefix + std::to_string(i), below, {}});
         else
            abi.structs.push_back(struct_def{prefix + std::to_string(i), "", {{"inner", below}}});
      }
      return abi;
   }

   // Decode `packed` as `type` through both sinks and require they agree: both succeed with the same JSON, or
   // both reject it as too deep.  Returns whether the decode succeeded.
   bool decodes_within_depth(const abi_serializer& abis, const std::string& type, const bytes& packed) {
      const auto yield = abi_serializer::create_depth_yield_function();
      std::optional<std::string> variant_json;
      try {
         variant_json = fc::json::to_string(abis.binary_to_variant(type, packed, yield), get_deadline());
      } catch (const abi_recursion_depth_exception&) {}

      std::string stream_json;
      fc::json_writer w(stream_json);
      if (!variant_json) {
         BOOST_CHECK_THROW(abis.binary_to_json_stream(type, packed, w, yield), abi_recursion_depth_exception);
         return false;
      }
      abis.binary_to_json_stream(type, packed, w, yield);
      BOOST_TEST(stream_json == *variant_json);
      return true;
   }
}

// Every base struct counts toward max_recursion_depth, so a long inheritance chain is rejected like deep nesting.
// The traversal starts at depth 1, and decoding layer<levels> adds the bytes boundary, the walk into it, one scope
// per struct in the chain and the uint8 field: levels + 5 in all, which must stay below max_recursion_depth.
BOOST_AUTO_TEST_CASE(struct_inheritance_counts_toward_recursion_depth)
{ try {
   constexpr size_t deepest = abi_serializer::max_recursion_depth - 6;
   constexpr size_t longest = 64;
   abi_serializer abis(make_depth_chain_abi("layer", longest, true), yield_fn());
   const bytes packed{7};

   for (size_t levels = 0; levels <= longest; ++levels) {
      BOOST_TEST_INFO("inheritance levels " << levels);
      BOOST_TEST(decodes_within_depth(abis, "layer" + std::to_string(levels), packed) == (levels <= deepest));
   }
} FC_LOG_AND_RETHROW() }

// A nested struct counts two levels: the walk into the field's type and the struct itself.  Decoding nest<levels>
// reaches depth 2 * levels + 5.
BOOST_AUTO_TEST_CASE(nested_structs_count_toward_recursion_depth)
{ try {
   constexpr size_t deepest = (abi_serializer::max_recursion_depth - 6) / 2;
   constexpr size_t longest = deepest + 3;
   abi_serializer abis(make_depth_chain_abi("nest", longest, false), yield_fn());
   const bytes packed{7};

   for (size_t levels = 0; levels <= longest; ++levels) {
      BOOST_TEST_INFO("nesting levels " << levels);
      BOOST_TEST(decodes_within_depth(abis, "nest" + std::to_string(levels), packed) == (levels <= deepest));
   }
} FC_LOG_AND_RETHROW() }

// Action data inside an action decodes at the same depth whether the action streams or becomes a variant: at the
// depth where the decode stops fitting, both fall back to the same hex output.
BOOST_AUTO_TEST_CASE(action_data_stream_depth_matches_variant)
{ try {
   // Deeper than any limit, so the range also covers every depth where the two outputs could diverge.
   constexpr size_t longest = abi_serializer::max_recursion_depth + 4;
   const auto abidef = make_depth_chain_abi("nest", longest, false);
   size_t decoded = 0;

   for (size_t levels = 0; levels <= longest; ++levels) {
      BOOST_TEST_INFO("nesting levels " << levels);
      auto abi = abidef;
      abi.actions.push_back(action_def{"acttest"_n, "nest" + std::to_string(levels), ""});
      const auto abi_resolver = [&abi](const account_name&) -> std::optional<abi_serializer> {
         return abi_serializer(abi_def(abi), yield_fn());
      };
      const action act({{"acctest"_n, config::active_name}}, "acctest"_n, "acttest"_n, bytes{7});

      fc::variant var;
      abi_serializer::to_variant(act, var, abi_resolver, abi_serializer::create_depth_yield_function());
      std::string stream_json;
      {
         fc::json_writer w(stream_json);
         abi_serializer::to_json_stream(act, w, abi_resolver, abi_serializer::create_depth_yield_function());
      }
      BOOST_TEST(stream_json == fc::json::to_string(var, get_deadline()));
      if (var.get_object()["data"].is_object())
         ++decoded;
   }
   // The range crosses the depth limit: the shallow levels decode, the deep ones fall back to hex.
   BOOST_TEST(decoded > 0u);
   BOOST_TEST(decoded <= longest);
} FC_LOG_AND_RETHROW() }


// Shared fixture for `general` and the streaming-parity test.  Top-level fields
// cover every built-in plus inherited base structs, large-int quoting boundaries,
// optional/array containers, and the ABI-described meta-types.
static const char* my_other_json = R"=====(
    {
      "publickey"     :  "SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV",
      "publickey_arr" :  ["SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV","SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV","SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV"],
      "asset"         : "100.0000 SYS",
      "asset_arr"     : ["100.0000 SYS","100.0000 SYS"],

      "string"            : "ola ke ase",
      "string_arr"        : ["ola ke ase","ola ke desi"],
      "block_timestamp_type" : "2021-12-20T15",
      "time_point"        : "2021-12-20T15:30",
      "time_point_arr"    : ["2021-12-20T15:30","2021-12-20T15:31"],
      "time_point_sec"    : "2021-12-20T15:30:21",
      "time_point_sec_arr": ["2021-12-20T15:30:21","2021-12-20T15:31:21"],
      "signature"         : "SIG_K1_Jzdpi5RCzHLGsQbpGhndXBzcFs8vT5LHAtWLMxPzBdwRHSmJkcCdVu6oqPUQn1hbGUdErHvxtdSTS1YA73BThQFwV1v4G5",
      "signature_arr"     : ["SIG_K1_Jzdpi5RCzHLGsQbpGhndXBzcFs8vT5LHAtWLMxPzBdwRHSmJkcCdVu6oqPUQn1hbGUdErHvxtdSTS1YA73BThQFwV1v4G5","SIG_K1_Jzdpi5RCzHLGsQbpGhndXBzcFs8vT5LHAtWLMxPzBdwRHSmJkcCdVu6oqPUQn1hbGUdErHvxtdSTS1YA73BThQFwV1v4G5"],
      "checksum256"       : "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
      "checksum256_arr"      : ["ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad","ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"],
      "fieldname"         : "name1",
      "fieldname_arr"     : ["name1","name2"],
      "typename"          : "name3",
      "typename_arr"      : ["name4","name5"],
      "bytes"             : "010203",
      "bytes_arr"         : ["010203","","040506"],
      "uint8"             : 8,
      "uint8_arr"         : [8,9],
      "uint16"            : 16,
      "uint16_arr"        : [16,17],
      "uint32"            : 32,
      "uint32_arr"        : [32,33],
      "uint64"            : 64,
      "uint64_arr"        : [64,65],
      "uint128"           : 128,
      "uint128_arr"       : ["0x00000000000000000000000000000080",129],
      "int8"              : 108,
      "int8_arr"          : [108,109],
      "int16"             : 116,
      "int16_arr"         : [116,117],
      "int32"             : 132,
      "int32_arr"         : [132,133],
      "int64"             : 164,
      "int64_arr"         : [164,165],
      "int128"            : -128,
      "int128_arr"        : ["0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF80",-129],
      "name"              : "xname1",
      "name_arr"          : ["xname2","xname3"],
      "field"             : {"name":"name1", "type":"type1"},
      "field_arr"         : [{"name":"name1", "type":"type1"}, {"name":"name2", "type":"type2"}],
      "struct"            : {"name":"struct1", "base":"base1", "fields": [{"name":"name1", "type":"type1"}, {"name":"name2", "type":"type2"}]},
      "struct_arr"        : [{"name":"struct1", "base":"base1", "fields": [{"name":"name1", "type":"type1"}, {"name":"name2", "type":"type2"}]},{"name":"struct1", "base":"base1", "fields": [{"name":"name1", "type":"type1"}, {"name":"name2", "type":"type2"}]}],
      "fields"            : [{"name":"name1", "type":"type1"}, {"name":"name2", "type":"type2"}],
      "fields_arr"        : [[{"name":"name1", "type":"type1"}, {"name":"name2", "type":"type2"}],[{"name":"name3", "type":"type3"}, {"name":"name4", "type":"type4"}]],
      "accountname"       : "acc1",
      "accountname_arr"   : ["acc1","acc2"],
      "permname"          : "pername",
      "permname_arr"      : ["pername1","pername2"],
      "actionname"        : "actionname",
      "actionname_arr"    : ["actionname1","actionname2"],
      "scopename"         : "acc1",
      "scopename_arr"     : ["acc1","acc2"],
      "permlvl"           : {"actor":"acc1","permission":"permname1"},
      "permlvl_arr"       : [{"actor":"acc1","permission":"permname1"},{"actor":"acc2","permission":"permname2"}],
      "action"            : {"account":"acc1", "name":"actionname1", "authorization":[{"actor":"acc1","permission":"permname1"}], "data":"445566"},
      "action_arr"        : [{"account":"acc1", "name":"actionname1", "authorization":[{"actor":"acc1","permission":"permname1"}], "data":"445566"},{"account":"acc2", "name":"actionname2", "authorization":[{"actor":"acc2","permission":"permname2"}], "data":""}],
      "permlvlwgt"        : {"permission":{"actor":"acc1","permission":"permname1"},"weight":"1"},
      "permlvlwgt_arr"    : [{"permission":{"actor":"acc1","permission":"permname1"},"weight":"1"},{"permission":{"actor":"acc2","permission":"permname2"},"weight":"2"}],
      "transaction"       : {
        "ref_block_num":"1",
        "ref_block_prefix":"2",
        "expiration":"2021-12-20T15:30",
        "context_free_actions":[{"account":"contextfree1", "name":"cfactionname1", "authorization":[{"actor":"cfacc1","permission":"cfpermname1"}], "data":"778899"}],
        "actions":[{"account":"accountname1", "name":"actionname1", "authorization":[{"actor":"acc1","permission":"permname1"}], "data":"445566"}],
        "max_net_usage_words":15,
        "max_cpu_usage_ms":43,
        "delay_sec":0,
        "transaction_extensions": []
      },
      "transaction_arr": [{
        "ref_block_num":"1",
        "ref_block_prefix":"2",
        "expiration":"2021-12-20T15:30",
        "context_free_actions":[{"account":"contextfree1", "name":"cfactionname1", "authorization":[{"actor":"cfacc1","permission":"cfpermname1"}], "data":"778899"}],
        "actions":[{"account":"acc1", "name":"actionname1", "authorization":[{"actor":"acc1","permission":"permname1"}], "data":"445566"}],
        "max_net_usage_words":15,
        "max_cpu_usage_ms":43,
        "delay_sec":0,
        "transaction_extensions": []
      },{
        "ref_block_num":"2",
        "ref_block_prefix":"3",
        "expiration":"2021-12-20T15:40",
        "context_free_actions":[{"account":"contextfree1", "name":"cfactionname1", "authorization":[{"actor":"cfacc1","permission":"cfpermname1"}], "data":"778899"}],
        "actions":[{"account":"acc2", "name":"actionname2", "authorization":[{"actor":"acc2","permission":"permname2"}], "data":""}],
        "max_net_usage_words":21,
        "max_cpu_usage_ms":87,
        "delay_sec":0,
        "transaction_extensions": []
      }],
      "strx": {
        "ref_block_num":"1",
        "ref_block_prefix":"2",
        "expiration":"2021-12-20T15:30",
        "region": "1",
        "signatures" : ["SIG_K1_Jzdpi5RCzHLGsQbpGhndXBzcFs8vT5LHAtWLMxPzBdwRHSmJkcCdVu6oqPUQn1hbGUdErHvxtdSTS1YA73BThQFwV1v4G5"],
        "context_free_data" : ["abcdef","0123456789","ABCDEF0123456789abcdef"],
        "context_free_actions":[{"account":"contextfree1", "name":"cfactionname1", "authorization":[{"actor":"cfacc1","permission":"cfpermname1"}], "data":"778899"}],
        "actions":[{"account":"accountname1", "name":"actionname1", "authorization":[{"actor":"acc1","permission":"permname1"}], "data":"445566"}],
        "max_net_usage_words":15,
        "max_cpu_usage_ms":43,
        "delay_sec":0,
        "transaction_extensions": []
      },
      "strx_arr": [{
        "ref_block_num":"1",
        "ref_block_prefix":"2",
        "expiration":"2021-12-20T15:30",
        "region": "1",
        "signatures" : ["SIG_K1_Jzdpi5RCzHLGsQbpGhndXBzcFs8vT5LHAtWLMxPzBdwRHSmJkcCdVu6oqPUQn1hbGUdErHvxtdSTS1YA73BThQFwV1v4G5"],
        "context_free_data" : ["abcdef","0123456789","ABCDEF0123456789abcdef"],
        "context_free_actions":[{"account":"contextfree1", "name":"cfactionname1", "authorization":[{"actor":"cfacc1","permission":"cfpermname1"}], "data":"778899"}],
        "actions":[{"account":"acc1", "name":"actionname1", "authorization":[{"actor":"acc1","permission":"permname1"}], "data":"445566"}],
        "max_net_usage_words":15,
        "max_cpu_usage_ms":43,
        "delay_sec":0,
        "transaction_extensions": []
      },{
        "ref_block_num":"2",
        "ref_block_prefix":"3",
        "expiration":"2021-12-20T15:40",
        "region": "1",
        "signatures" : ["SIG_K1_Jzdpi5RCzHLGsQbpGhndXBzcFs8vT5LHAtWLMxPzBdwRHSmJkcCdVu6oqPUQn1hbGUdErHvxtdSTS1YA73BThQFwV1v4G5"],
        "context_free_data" : ["abcdef","0123456789","ABCDEF0123456789abcdef"],
        "context_free_actions":[{"account":"contextfree2", "name":"cfactionname2", "authorization":[{"actor":"cfacc2","permission":"cfpermname2"}], "data":"667788"}],
        "actions":[{"account":"acc2", "name":"actionname2", "authorization":[{"actor":"acc2","permission":"permname2"}], "data":""}],
        "max_net_usage_words":15,
        "max_cpu_usage_ms":43,
        "delay_sec":0,
        "transaction_extensions": []
      }],
      "keyweight": {"key":"SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV", "weight":"100"},
      "keyweight_arr": [{"key":"SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV", "weight":"100"},{"key":"SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV", "weight":"200"}],
      "authority": {
         "threshold":"10",
         "keys":[{"key":"SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV", "weight":100},{"key":"SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV", "weight":200}],
         "accounts":[{"permission":{"actor":"acc1","permission":"permname1"},"weight":"1"},{"permission":{"actor":"acc2","permission":"permname2"},"weight":"2"}]
       },
      "authority_arr": [{
         "threshold":"10",
         "keys":[{"key":"SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV", "weight":"100"},{"key":"SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV", "weight":"200"}],
         "accounts":[{"permission":{"actor":"acc1","permission":"permname1"},"weight":"1"},{"permission":{"actor":"acc2","permission":"permname2"},"weight":"2"}]
       },{
         "threshold":"10",
         "keys":[{"key":"SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV", "weight":"100"},{"key":"SYS6MRyAjQq8ud7hVNYcfnVPJqcVpscN5So8BhtHuGYqET5GDW5CV", "weight":"200"}],
         "accounts":[{"permission":{"actor":"acc1","permission":"permname1"},"weight":"1"},{"permission":{"actor":"acc2","permission":"permname2"},"weight":"2"}]
       }],
      "typedef" : {"new_type_name":"new", "type":"old"},
      "typedef_arr": [{"new_type_name":"new", "type":"old"},{"new_type_name":"new", "type":"old"}],
      "actiondef"       : {"name":"actionname1", "type":"type1", "ricardian_contract":"ricardian1"},
      "actiondef_arr"   : [{"name":"actionname1", "type":"type1","ricardian_contract":"ricardian1"},{"name":"actionname2", "type":"type2","ricardian_contract":"ricardian2"}],
      "tabledef": {"name":"table1","index_type":"indextype1","key_names":["keyname1"],"key_types":["typename1"],"type":"type1"},
      "tabledef_arr": [
         {"name":"table1","index_type":"indextype1","key_names":["keyname1"],"key_types":["typename1"],"type":"type1"},
         {"name":"table2","index_type":"indextype2","key_names":["keyname2"],"key_types":["typename2"],"type":"type2"}
      ],
      "abidef":{
        "version": "sysio::abi/1.0",
        "types" : [{"new_type_name":"new", "type":"old"}],
        "structs" : [{"name":"struct1", "base":"base1", "fields": [{"name":"name1", "type": "type1"}, {"name":"name2", "type": "type2"}] }],
        "actions" : [{"name":"action1","type":"type1", "ricardian_contract":""}],
        "tables" : [{"name":"table1","index_type":"indextype1","key_names":["keyname1"],"key_types":["typename1"],"type":"type1"}],
        "ricardian_clauses": [],
        "abi_extensions": []
      },
      "abidef_arr": [{
        "version": "sysio::abi/1.0",
        "types" : [{"new_type_name":"new", "type":"old"}],
        "structs" : [{"name":"struct1", "base":"base1", "fields": [{"name":"name1", "type": "type1"}, {"name":"name2", "type": "type2"}] }],
        "actions" : [{"name":"action1","type":"type1", "ricardian_contract":""}],
        "tables" : [{"name":"table1","index_type":"indextype1","key_names":["keyname1"],"key_types":["typename1"],"type":"type1"}],
        "ricardian_clauses": [],
        "abi_extensions": []
      },{
        "version": "sysio::abi/1.0",
        "types" : [{"new_type_name":"new", "type":"old"}],
        "structs" : [{"name":"struct1", "base":"base1", "fields": [{"name":"name1", "type": "type1"}, {"name":"name2", "type": "type2"}] }],
        "actions" : [{"name":"action1","type":"type1", "ricardian_contract": ""}],
        "tables" : [{"name":"table1","index_type":"indextype1","key_names":["keyname1"],"key_types":["typename1"],"type":"type1"}],
        "ricardian_clauses": [],
        "abi_extensions": []
      }]
    }
   )=====";

BOOST_AUTO_TEST_CASE(general)
{ try {

   auto abi = sysio_contract_abi(fc::json::from_string(my_abi).as<abi_def>());

   abi_serializer abis(abi_def(abi), yield_fn());

   auto var = fc::json::from_string(my_other_json);
   verify_byte_round_trip_conversion(abi_serializer{std::move(abi), yield_fn()}, "A", var);

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_cycle)
{ try {

   const char* typedef_cycle_abi = R"=====(
   {
       "types": [{
          "new_type_name": "A",
          "type": "name"
        },{
          "new_type_name": "name",
          "type": "A"
        }],
       "structs": [],
       "actions": [],
       "tables": [],
       "ricardian_clauses": []
   }
   )=====";

   const char* struct_cycle_abi = R"=====(
   {
       "version": "sysio::abi/1.0",
       "types": [],
       "structs": [{
         "name": "A",
         "base": "B",
         "fields": []
       },{
         "name": "B",
         "base": "C",
         "fields": []
       },{
         "name": "C",
         "base": "A",
         "fields": []
       }],
       "actions": [],
       "tables": [],
       "ricardian_clauses": []
   }
   )=====";

   auto abi = sysio_contract_abi(fc::json::from_string(typedef_cycle_abi).as<abi_def>());

   auto is_assert_exception = [](const auto& e) -> bool {
      wlog("{}", e.to_string()); return true;
   };
   BOOST_CHECK_EXCEPTION( abi_serializer abis(std::move(abi), yield_fn()), duplicate_abi_type_def_exception, is_assert_exception);

   abi = fc::json::from_string(struct_cycle_abi).as<abi_def>();
   abi_serializer abis;
   BOOST_CHECK_EXCEPTION( abis.set_abi(std::move(abi), yield_fn()), abi_circular_def_exception, is_assert_exception );

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(linkauth_test)
{ try {

   abi_serializer abis(sysio_contract_abi(abi_def()), yield_fn());

   BOOST_CHECK(true);
   const char* test_data = R"=====(
   {
     "account" : "lnkauth.acct",
     "code" : "lnkauth.code",
     "type" : "lnkauth.type",
     "requirement" : "lnkauth.rqm",
   }
   )=====";

   auto var = fc::json::from_string(test_data);

   auto lauth = var.as<linkauth>();
   BOOST_TEST(name("lnkauth.acct") == lauth.account);
   BOOST_TEST(name("lnkauth.code") == lauth.code);
   BOOST_TEST(name("lnkauth.type") == lauth.type);
   BOOST_TEST(name("lnkauth.rqm") == lauth.requirement);

   auto var2 = verify_byte_round_trip_conversion( abis, "linkauth", var );
   auto linkauth2 = var2.as<linkauth>();
   BOOST_TEST(lauth.account == linkauth2.account);
   BOOST_TEST(lauth.code == linkauth2.code);
   BOOST_TEST(lauth.type == linkauth2.type);
   BOOST_TEST(lauth.requirement == linkauth2.requirement);

   verify_type_round_trip_conversion<linkauth>( abis, "linkauth", var);

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(unlinkauth_test)
{ try {

   abi_serializer abis(sysio_contract_abi(abi_def()), yield_fn());

   BOOST_CHECK(true);
   const char* test_data = R"=====(
   {
     "account" : "lnkauth.acct",
     "code" : "lnkauth.code",
     "type" : "lnkauth.type",
   }
   )=====";

   auto var = fc::json::from_string(test_data);

   auto unlauth = var.as<unlinkauth>();
   BOOST_TEST(name("lnkauth.acct") == unlauth.account);
   BOOST_TEST(name("lnkauth.code") == unlauth.code);
   BOOST_TEST(name("lnkauth.type") == unlauth.type);

   auto var2 = verify_byte_round_trip_conversion( abis, "unlinkauth", var );
   auto unlinkauth2 = var2.as<unlinkauth>();
   BOOST_TEST(unlauth.account == unlinkauth2.account);
   BOOST_TEST(unlauth.code == unlinkauth2.code);
   BOOST_TEST(unlauth.type == unlinkauth2.type);

   verify_type_round_trip_conversion<unlinkauth>( abis, "unlinkauth", var);

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(updateauth_test)
{ try {

   abi_serializer abis(sysio_contract_abi(abi_def()), yield_fn());

   BOOST_CHECK(true);
   const char* test_data = R"=====(
   {
     "account" : "updauth.acct",
     "permission" : "updauth.prm",
     "parent" : "updauth.prnt",
     "auth" : {
        "threshold" : "2147483145",
        "keys" : [ {"key" : "SYS65rXebLhtk2aTTzP4e9x1AQZs7c5NNXJp89W8R3HyaA6Zyd4im", "weight" : 57005},
                   {"key" : "SYS5eVr9TVnqwnUBNwf9kwMTbrHvX5aPyyEG97dz2b2TNeqWRzbJf", "weight" : 57605} ],
        "accounts" : [ {"permission" : {"actor" : "prm.acct1", "permission" : "prm.prm1"}, "weight" : 53005 },
                       {"permission" : {"actor" : "prm.acct2", "permission" : "prm.prm2"}, "weight" : 53405 } ]
     }
   }
   )=====";

   auto var = fc::json::from_string(test_data);

   auto updauth = var.as<updateauth>();
   BOOST_TEST(name("updauth.acct") == updauth.account);
   BOOST_TEST(name("updauth.prm") == updauth.permission);
   BOOST_TEST(name("updauth.prnt") == updauth.parent);
   BOOST_TEST(2147483145u == updauth.auth.threshold);

   BOOST_TEST_REQUIRE(2u == updauth.auth.keys.size());
   BOOST_TEST("SYS65rXebLhtk2aTTzP4e9x1AQZs7c5NNXJp89W8R3HyaA6Zyd4im" == updauth.auth.keys[0].key.to_string({}));
   BOOST_TEST(57005u == updauth.auth.keys[0].weight);
   BOOST_TEST("SYS5eVr9TVnqwnUBNwf9kwMTbrHvX5aPyyEG97dz2b2TNeqWRzbJf" == updauth.auth.keys[1].key.to_string({}));
   BOOST_TEST(57605u == updauth.auth.keys[1].weight);

   BOOST_TEST_REQUIRE(2u == updauth.auth.accounts.size());
   BOOST_TEST(name("prm.acct1") == updauth.auth.accounts[0].permission.actor);
   BOOST_TEST(name("prm.prm1") == updauth.auth.accounts[0].permission.permission);
   BOOST_TEST(53005u == updauth.auth.accounts[0].weight);
   BOOST_TEST(name("prm.acct2") == updauth.auth.accounts[1].permission.actor);
   BOOST_TEST(name("prm.prm2") == updauth.auth.accounts[1].permission.permission);
   BOOST_TEST(53405u == updauth.auth.accounts[1].weight);

   auto var2 = verify_byte_round_trip_conversion( abis, "updateauth", var );
   auto updateauth2 = var2.as<updateauth>();
   BOOST_TEST(updauth.account == updateauth2.account);
   BOOST_TEST(updauth.permission == updateauth2.permission);
   BOOST_TEST(updauth.parent == updateauth2.parent);

   BOOST_TEST(updauth.auth.threshold == updateauth2.auth.threshold);

   BOOST_TEST_REQUIRE(updauth.auth.keys.size() == updateauth2.auth.keys.size());
   BOOST_TEST(updauth.auth.keys[0].key == updateauth2.auth.keys[0].key);
   BOOST_TEST(updauth.auth.keys[0].weight == updateauth2.auth.keys[0].weight);
   BOOST_TEST(updauth.auth.keys[1].key == updateauth2.auth.keys[1].key);
   BOOST_TEST(updauth.auth.keys[1].weight == updateauth2.auth.keys[1].weight);

   BOOST_TEST_REQUIRE(updauth.auth.accounts.size() == updateauth2.auth.accounts.size());
   BOOST_TEST(updauth.auth.accounts[0].permission.actor == updateauth2.auth.accounts[0].permission.actor);
   BOOST_TEST(updauth.auth.accounts[0].permission.permission == updateauth2.auth.accounts[0].permission.permission);
   BOOST_TEST(updauth.auth.accounts[0].weight == updateauth2.auth.accounts[0].weight);
   BOOST_TEST(updauth.auth.accounts[1].permission.actor == updateauth2.auth.accounts[1].permission.actor);
   BOOST_TEST(updauth.auth.accounts[1].permission.permission == updateauth2.auth.accounts[1].permission.permission);
   BOOST_TEST(updauth.auth.accounts[1].weight == updateauth2.auth.accounts[1].weight);

   verify_type_round_trip_conversion<updateauth>( abis, "updateauth", var);

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(deleteauth_test)
{ try {

   abi_serializer abis(sysio_contract_abi(abi_def()), yield_fn());

   BOOST_CHECK(true);
   const char* test_data = R"=====(
   {
     "account" : "delauth.acct",
     "permission" : "delauth.prm"
   }
   )=====";

   auto var = fc::json::from_string(test_data);

   auto delauth = var.as<deleteauth>();
   BOOST_TEST(name("delauth.acct") == delauth.account);
   BOOST_TEST(name("delauth.prm") == delauth.permission);

   auto var2 = verify_byte_round_trip_conversion( abis, "deleteauth", var );
   auto deleteauth2 = var2.as<deleteauth>();
   BOOST_TEST(delauth.account == deleteauth2.account);
   BOOST_TEST(delauth.permission == deleteauth2.permission);

   verify_type_round_trip_conversion<deleteauth>( abis, "deleteauth", var);

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(newaccount_test)
{ try {

   abi_serializer abis(sysio_contract_abi(abi_def()), yield_fn());

   BOOST_CHECK(true);
   const char* test_data = R"=====(
   {
     "creator" : "newacct.crtr",
     "name" : "newacct.name",
     "owner" : {
        "threshold" : 2147483145,
        "keys" : [ {"key" : "SYS65rXebLhtk2aTTzP4e9x1AQZs7c5NNXJp89W8R3HyaA6Zyd4im", "weight" : 57005},
                   {"key" : "SYS5eVr9TVnqwnUBNwf9kwMTbrHvX5aPyyEG97dz2b2TNeqWRzbJf", "weight" : 57605} ],
        "accounts" : [ {"permission" : {"actor" : "prm.acct1", "permission" : "prm.prm1"}, "weight" : 53005 },
                       {"permission" : {"actor" : "prm.acct2", "permission" : "prm.prm2"}, "weight" : 53405 }]
     },
     "active" : {
        "threshold" : 2146483145,
        "keys" : [ {"key" : "SYS65rXebLhtk2aTTzP4e9x1AQZs7c5NNXJp89W8R3HyaA6Zyd4im", "weight" : 57005},
                   {"key" : "SYS5eVr9TVnqwnUBNwf9kwMTbrHvX5aPyyEG97dz2b2TNeqWRzbJf", "weight" : 57605} ],
        "accounts" : [ {"permission" : {"actor" : "prm.acct1", "permission" : "prm.prm1"}, "weight" : 53005 },
                       {"permission" : {"actor" : "prm.acct2", "permission" : "prm.prm2"}, "weight" : 53405 }]
     }   }
   )=====";

   auto var = fc::json::from_string(test_data);

   auto newacct = var.as<newaccount>();
   BOOST_TEST(name("newacct.crtr") == newacct.creator);
   BOOST_TEST(name("newacct.name") == newacct.name);

   BOOST_TEST(2147483145u == newacct.owner.threshold);

   BOOST_TEST_REQUIRE(2u == newacct.owner.keys.size());
   BOOST_TEST("SYS65rXebLhtk2aTTzP4e9x1AQZs7c5NNXJp89W8R3HyaA6Zyd4im" == newacct.owner.keys[0].key.to_string({}));
   BOOST_TEST(57005u == newacct.owner.keys[0].weight);
   BOOST_TEST("SYS5eVr9TVnqwnUBNwf9kwMTbrHvX5aPyyEG97dz2b2TNeqWRzbJf" == newacct.owner.keys[1].key.to_string({}));
   BOOST_TEST(57605u == newacct.owner.keys[1].weight);

   BOOST_TEST_REQUIRE(2u == newacct.owner.accounts.size());
   BOOST_TEST(name("prm.acct1") == newacct.owner.accounts[0].permission.actor);
   BOOST_TEST(name("prm.prm1") == newacct.owner.accounts[0].permission.permission);
   BOOST_TEST(53005u == newacct.owner.accounts[0].weight);
   BOOST_TEST(name("prm.acct2") == newacct.owner.accounts[1].permission.actor);
   BOOST_TEST(name("prm.prm2") == newacct.owner.accounts[1].permission.permission);
   BOOST_TEST(53405u == newacct.owner.accounts[1].weight);

   BOOST_TEST(2146483145u == newacct.active.threshold);

   BOOST_TEST_REQUIRE(2u == newacct.active.keys.size());
   BOOST_TEST("SYS65rXebLhtk2aTTzP4e9x1AQZs7c5NNXJp89W8R3HyaA6Zyd4im" == newacct.active.keys[0].key.to_string({}));
   BOOST_TEST(57005u == newacct.active.keys[0].weight);
   BOOST_TEST("SYS5eVr9TVnqwnUBNwf9kwMTbrHvX5aPyyEG97dz2b2TNeqWRzbJf" == newacct.active.keys[1].key.to_string({}));
   BOOST_TEST(57605u == newacct.active.keys[1].weight);

   BOOST_TEST_REQUIRE(2u == newacct.active.accounts.size());
   BOOST_TEST(name("prm.acct1") == newacct.active.accounts[0].permission.actor);
   BOOST_TEST(name("prm.prm1") == newacct.active.accounts[0].permission.permission);
   BOOST_TEST(53005u == newacct.active.accounts[0].weight);
   BOOST_TEST(name("prm.acct2") == newacct.active.accounts[1].permission.actor);
   BOOST_TEST(name("prm.prm2") == newacct.active.accounts[1].permission.permission);
   BOOST_TEST(53405u == newacct.active.accounts[1].weight);


   auto var2 = verify_byte_round_trip_conversion( abis, "newaccount", var );
   auto newaccount2 = var2.as<newaccount>();
   BOOST_TEST(newacct.creator == newaccount2.creator);
   BOOST_TEST(newacct.name == newaccount2.name);

   BOOST_TEST(newacct.owner.threshold == newaccount2.owner.threshold);

   BOOST_TEST_REQUIRE(newacct.owner.keys.size() == newaccount2.owner.keys.size());
   BOOST_TEST(newacct.owner.keys[0].key == newaccount2.owner.keys[0].key);
   BOOST_TEST(newacct.owner.keys[0].weight == newaccount2.owner.keys[0].weight);
   BOOST_TEST(newacct.owner.keys[1].key == newaccount2.owner.keys[1].key);
   BOOST_TEST(newacct.owner.keys[1].weight == newaccount2.owner.keys[1].weight);

   BOOST_TEST_REQUIRE(newacct.owner.accounts.size() == newaccount2.owner.accounts.size());
   BOOST_TEST(newacct.owner.accounts[0].permission.actor == newaccount2.owner.accounts[0].permission.actor);
   BOOST_TEST(newacct.owner.accounts[0].permission.permission == newaccount2.owner.accounts[0].permission.permission);
   BOOST_TEST(newacct.owner.accounts[0].weight == newaccount2.owner.accounts[0].weight);
   BOOST_TEST(newacct.owner.accounts[1].permission.actor == newaccount2.owner.accounts[1].permission.actor);
   BOOST_TEST(newacct.owner.accounts[1].permission.permission == newaccount2.owner.accounts[1].permission.permission);
   BOOST_TEST(newacct.owner.accounts[1].weight == newaccount2.owner.accounts[1].weight);

   BOOST_TEST(newacct.active.threshold == newaccount2.active.threshold);

   BOOST_TEST_REQUIRE(newacct.active.keys.size() == newaccount2.active.keys.size());
   BOOST_TEST(newacct.active.keys[0].key == newaccount2.active.keys[0].key);
   BOOST_TEST(newacct.active.keys[0].weight == newaccount2.active.keys[0].weight);
   BOOST_TEST(newacct.active.keys[1].key == newaccount2.active.keys[1].key);
   BOOST_TEST(newacct.active.keys[1].weight == newaccount2.active.keys[1].weight);

   BOOST_TEST_REQUIRE(newacct.active.accounts.size() == newaccount2.active.accounts.size());
   BOOST_TEST(newacct.active.accounts[0].permission.actor == newaccount2.active.accounts[0].permission.actor);
   BOOST_TEST(newacct.active.accounts[0].permission.permission == newaccount2.active.accounts[0].permission.permission);
   BOOST_TEST(newacct.active.accounts[0].weight == newaccount2.active.accounts[0].weight);
   BOOST_TEST(newacct.active.accounts[1].permission.actor == newaccount2.active.accounts[1].permission.actor);
   BOOST_TEST(newacct.active.accounts[1].permission.permission == newaccount2.active.accounts[1].permission.permission);
   BOOST_TEST(newacct.active.accounts[1].weight == newaccount2.active.accounts[1].weight);


   verify_type_round_trip_conversion<newaccount>( abis, "newaccount", var);

} FC_LOG_AND_RETHROW() }


BOOST_AUTO_TEST_CASE(setcode_test)
{ try {

   abi_serializer abis(sysio_contract_abi(abi_def()), yield_fn());

   const char* test_data = R"=====(
   {
     "account" : "setcode.acc",
     "vmtype" : "0",
     "vmversion" : "0",
     "code" : "0061736d0100000001390a60037e7e7f017f60047e7e7f7f017f60017e0060057e7e7e7f7f"
   }
   )=====";

   auto var = fc::json::from_string(test_data);

   auto set_code = var.as<setcode>();
   BOOST_TEST(name("setcode.acc") == set_code.account);
   BOOST_TEST(0 == set_code.vmtype);
   BOOST_TEST(0 == set_code.vmversion);
   BOOST_TEST("0061736d0100000001390a60037e7e7f017f60047e7e7f7f017f60017e0060057e7e7e7f7f" == fc::to_hex(set_code.code.data(), set_code.code.size()));

   auto var2 = verify_byte_round_trip_conversion( abis, "setcode", var );
   auto setcode2 = var2.as<setcode>();
   BOOST_TEST(set_code.account == setcode2.account);
   BOOST_TEST(set_code.vmtype == setcode2.vmtype);
   BOOST_TEST(set_code.vmversion == setcode2.vmversion);
   BOOST_TEST(set_code.code == setcode2.code);

   verify_type_round_trip_conversion<setcode>( abis, "setcode", var);

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(setabi_test)
{ try {

   const char* abi_def_abi = R"=====(
      {
         "version": "sysio::abi/1.0",
         "types": [{
            "new_type_name": "type_name",
            "type": "string"
         },{
            "new_type_name": "field_name",
            "type": "string"
         }],
         "structs": [{
            "name": "abi_extension",
            "base": "",
            "fields": [{
               "name": "type",
               "type": "uint16"
            },{
               "name": "data",
               "type": "bytes"
            }]
         },{
            "name": "type_def",
            "base": "",
            "fields": [{
               "name": "new_type_name",
               "type": "type_name"
            },{
               "name": "type",
               "type": "type_name"
            }]
         },{
            "name": "field_def",
            "base": "",
            "fields": [{
               "name": "name",
               "type": "field_name"
            },{
               "name": "type",
               "type": "type_name"
            }]
         },{
            "name": "struct_def",
            "base": "",
            "fields": [{
               "name": "name",
               "type": "type_name"
            },{
               "name": "base",
               "type": "type_name"
            }{
               "name": "fields",
               "type": "field_def[]"
            }]
         },{
               "name": "action_def",
               "base": "",
               "fields": [{
                  "name": "name",
                  "type": "action_name"
               },{
                  "name": "type",
                  "type": "type_name"
               },{
                  "name": "ricardian_contract",
                  "type": "string"
               }]
         },{
               "name": "table_def",
               "base": "",
               "fields": [{
                  "name": "name",
                  "type": "table_name"
               },{
                  "name": "index_type",
                  "type": "type_name"
               },{
                  "name": "key_names",
                  "type": "field_name[]"
               },{
                  "name": "key_types",
                  "type": "type_name[]"
               },{
                  "name": "type",
                  "type": "type_name"
               }]
         },{
            "name": "clause_pair",
            "base": "",
            "fields": [{
               "name": "id",
               "type": "string"
            },{
               "name": "body",
               "type": "string"
            }]
         },{
               "name": "abi_def",
               "base": "",
               "fields": [{
                  "name": "version",
                  "type": "string"
               },{
                  "name": "types",
                  "type": "type_def[]"
               },{
                  "name": "structs",
                  "type": "struct_def[]"
               },{
                  "name": "actions",
                  "type": "action_def[]"
               },{
                  "name": "tables",
                  "type": "table_def[]"
               },{
                  "name": "ricardian_clauses",
                  "type": "clause_pair[]"
               },{
                  "name": "abi_extensions",
                  "type": "abi_extension[]"
               }]
         }],
         "actions": [],
         "tables": [],
         "ricardian_clauses": [],
         "abi_extensions": []
      }
   )=====";

   auto v = fc::json::from_string(abi_def_abi);

   abi_serializer abis(sysio_contract_abi(v.as<abi_def>()), yield_fn());

   const char* abi_string = R"=====(
      {
        "version": "sysio::abi/1.0",
        "types": [{
            "new_type_name": "account_name",
            "type": "name"
          }
        ],
        "structs": [{
            "name": "transfer_base",
            "base": "",
            "fields": [{
               "name": "memo",
               "type": "string"
            }]
          },{
            "name": "transfer",
            "base": "transfer_base",
            "fields": [{
               "name": "from",
               "type": "account_name"
            },{
               "name": "to",
               "type": "account_name"
            },{
               "name": "amount",
               "type": "uint64"
            }]
          },{
            "name": "account",
            "base": "",
            "fields": [{
               "name": "account",
               "type": "name"
            },{
               "name": "balance",
               "type": "uint64"
            }]
          }
        ],
        "actions": [{
            "name": "transfer",
            "type": "transfer",
            "ricardian_contract": "transfer contract"
          }
        ],
        "tables": [{
            "name": "account",
            "type": "account",
            "index_type": "i64",
            "key_names" : ["account"],
            "key_types" : ["name"]
          }
        ],
       "ricardian_clauses": [],
       "abi_extensions": []
      }
   )=====";

   auto var = fc::json::from_string(abi_string);
   auto abi = var.as<abi_def>();

   BOOST_TEST_REQUIRE(1u == abi.types.size());

   BOOST_TEST("account_name" == abi.types[0].new_type_name);
   BOOST_TEST("name" == abi.types[0].type);

   BOOST_TEST_REQUIRE(3u == abi.structs.size());

   BOOST_TEST("transfer_base" == abi.structs[0].name);
   BOOST_TEST("" == abi.structs[0].base);
   BOOST_TEST_REQUIRE(1u == abi.structs[0].fields.size());
   BOOST_TEST("memo" == abi.structs[0].fields[0].name);
   BOOST_TEST("string" == abi.structs[0].fields[0].type);

   BOOST_TEST("transfer" == abi.structs[1].name);
   BOOST_TEST("transfer_base" == abi.structs[1].base);
   BOOST_TEST_REQUIRE(3u == abi.structs[1].fields.size());
   BOOST_TEST("from" == abi.structs[1].fields[0].name);
   BOOST_TEST("account_name" == abi.structs[1].fields[0].type);
   BOOST_TEST("to" == abi.structs[1].fields[1].name);
   BOOST_TEST("account_name" == abi.structs[1].fields[1].type);
   BOOST_TEST("amount" == abi.structs[1].fields[2].name);
   BOOST_TEST("uint64" == abi.structs[1].fields[2].type);

   BOOST_TEST("account" == abi.structs[2].name);
   BOOST_TEST("" == abi.structs[2].base);
   BOOST_TEST_REQUIRE(2u == abi.structs[2].fields.size());
   BOOST_TEST("account" == abi.structs[2].fields[0].name);
   BOOST_TEST("name" == abi.structs[2].fields[0].type);
   BOOST_TEST("balance" == abi.structs[2].fields[1].name);
   BOOST_TEST("uint64" == abi.structs[2].fields[1].type);

   BOOST_TEST_REQUIRE(1u == abi.actions.size());
   BOOST_TEST(name("transfer") == abi.actions[0].name);
   BOOST_TEST("transfer" == abi.actions[0].type);

   BOOST_TEST_REQUIRE(1u == abi.tables.size());
   BOOST_TEST(std::string("account") == abi.tables[0].name);
   BOOST_TEST("account" == abi.tables[0].type);
   BOOST_TEST("i64" == abi.tables[0].index_type);
   BOOST_TEST_REQUIRE(1u == abi.tables[0].key_names.size());
   BOOST_TEST("account" == abi.tables[0].key_names[0]);
   BOOST_TEST_REQUIRE(1u == abi.tables[0].key_types.size());
   BOOST_TEST("name" == abi.tables[0].key_types[0]);

   auto var2 = verify_byte_round_trip_conversion( abis, "abi_def", var );
   auto abi2 = var2.as<abi_def>();

   BOOST_TEST_REQUIRE(abi.types.size() == abi2.types.size());

   BOOST_TEST(abi.types[0].new_type_name == abi2.types[0].new_type_name);
   BOOST_TEST(abi.types[0].type == abi2.types[0].type);

   BOOST_TEST_REQUIRE(abi.structs.size() == abi2.structs.size());

   BOOST_TEST(abi.structs[0].name == abi2.structs[0].name);
   BOOST_TEST(abi.structs[0].base == abi2.structs[0].base);
   BOOST_TEST_REQUIRE(abi.structs[0].fields.size() == abi2.structs[0].fields.size());
   BOOST_TEST(abi.structs[0].fields[0].name == abi2.structs[0].fields[0].name);
   BOOST_TEST(abi.structs[0].fields[0].type == abi2.structs[0].fields[0].type);

   BOOST_TEST(abi.structs[1].name == abi2.structs[1].name);
   BOOST_TEST(abi.structs[1].base == abi2.structs[1].base);
   BOOST_TEST_REQUIRE(abi.structs[1].fields.size() == abi2.structs[1].fields.size());
   BOOST_TEST(abi.structs[1].fields[0].name == abi2.structs[1].fields[0].name);
   BOOST_TEST(abi.structs[1].fields[0].type == abi2.structs[1].fields[0].type);
   BOOST_TEST(abi.structs[1].fields[1].name == abi2.structs[1].fields[1].name);
   BOOST_TEST(abi.structs[1].fields[1].type == abi2.structs[1].fields[1].type);
   BOOST_TEST(abi.structs[1].fields[2].name == abi2.structs[1].fields[2].name);
   BOOST_TEST(abi.structs[1].fields[2].type == abi2.structs[1].fields[2].type);

   BOOST_TEST(abi.structs[2].name == abi2.structs[2].name);
   BOOST_TEST(abi.structs[2].base == abi2.structs[2].base);
   BOOST_TEST_REQUIRE(abi.structs[2].fields.size() == abi2.structs[2].fields.size());
   BOOST_TEST(abi.structs[2].fields[0].name == abi2.structs[2].fields[0].name);
   BOOST_TEST(abi.structs[2].fields[0].type == abi2.structs[2].fields[0].type);
   BOOST_TEST(abi.structs[2].fields[1].name == abi2.structs[2].fields[1].name);
   BOOST_TEST(abi.structs[2].fields[1].type == abi2.structs[2].fields[1].type);

   BOOST_TEST_REQUIRE(abi.actions.size() == abi2.actions.size());
   BOOST_TEST(abi.actions[0].name == abi2.actions[0].name);
   BOOST_TEST(abi.actions[0].type == abi2.actions[0].type);

   BOOST_TEST_REQUIRE(abi.tables.size() == abi2.tables.size());
   BOOST_TEST(abi.tables[0].name == abi2.tables[0].name);
   BOOST_TEST(abi.tables[0].type == abi2.tables[0].type);
   BOOST_TEST(abi.tables[0].index_type == abi2.tables[0].index_type);
   BOOST_TEST_REQUIRE(abi.tables[0].key_names.size() == abi2.tables[0].key_names.size());
   BOOST_TEST(abi.tables[0].key_names[0] == abi2.tables[0].key_names[0]);
   BOOST_TEST_REQUIRE(abi.tables[0].key_types.size() == abi2.tables[0].key_types.size());
   BOOST_TEST(abi.tables[0].key_types[0] == abi2.tables[0].key_types[0]);

} FC_LOG_AND_RETHROW() }




struct action1 {
   action1() = default;
   action1(uint64_t b1, uint32_t b2, uint8_t b3) : blah1(b1), blah2(b2), blah3(b3) {}
   uint64_t blah1;
   uint32_t blah2;
   uint8_t blah3;
   static account_name get_account() { return "acount1"_n; }
   static account_name get_name() { return "action1"_n; }

   template<typename Stream>
   friend Stream& operator<<( Stream& ds, const action1& act ) {
     ds << act.blah1 << act.blah2 << act.blah3;
     return ds;
   }

   template<typename Stream>
   friend Stream& operator>>( Stream& ds, action1& act ) {
      ds >> act.blah1 >> act.blah2 >> act.blah3;
     return ds;
   }
};

struct action2 {
   action2() = default;
   action2(uint32_t b1, uint64_t b2, uint8_t b3) : blah1(b1), blah2(b2), blah3(b3) {}
   uint32_t blah1;
   uint64_t blah2;
   uint8_t blah3;
   static account_name get_account() { return "acount2"_n; }
   static account_name get_name() { return "action2"_n; }

   template<typename Stream>
   friend Stream& operator<<( Stream& ds, const action2& act ) {
     ds << act.blah1 << act.blah2 << act.blah3;
     return ds;
   }

   template<typename Stream>
   friend Stream& operator>>( Stream& ds, action2& act ) {
      ds >> act.blah1 >> act.blah2 >> act.blah3;
     return ds;
   }
};

template<typename T>
void verify_action_equal(const chain::action& exp, const chain::action& act)
{
   BOOST_REQUIRE_EQUAL(exp.account.to_string(), act.account.to_string());
   BOOST_REQUIRE_EQUAL(exp.name.to_string(), act.name.to_string());
   BOOST_REQUIRE_EQUAL(exp.authorization.size(), act.authorization.size());
   for(unsigned int i = 0; i < exp.authorization.size(); ++i)
   {
      BOOST_REQUIRE_EQUAL(exp.authorization[i].actor.to_string(), act.authorization[i].actor.to_string());
      BOOST_REQUIRE_EQUAL(exp.authorization[i].permission.to_string(), act.authorization[i].permission.to_string());
   }
   BOOST_REQUIRE_EQUAL(exp.data.size(), act.data.size());
   BOOST_REQUIRE(!memcmp(exp.data.data(), act.data.data(), exp.data.size()));
}

private_key_type get_private_key( name keyname, string role ) {
   return private_key_type::regenerate<fc::ecc::private_key_shim>(fc::sha256::hash(keyname.to_string()+role).to_uint64_array());
}

public_key_type  get_public_key( name keyname, string role ) {
   return get_private_key( keyname, role ).get_public_key();
}

// This test causes the pack logic performed using the FC_REFLECT defined packing (because of
// packed_transaction::data), to be combined with the unpack logic performed using the abi_serializer,
// and thus the abi_def for non-built-in-types.  This test will expose if any of the transaction and
// its sub-types have different packing/unpacking orders in FC_REFLECT vs. their abi_def
BOOST_AUTO_TEST_CASE(packed_transaction)
{ try {

   chain::signed_transaction txn;
   txn.ref_block_num = 1;
   txn.ref_block_prefix = 2;
   txn.expiration.from_iso_string("2021-12-20T15:30");
   name a = "alice"_n;
   txn.context_free_actions.emplace_back(
         vector<permission_level>{{"testapi1"_n, config::active_name}},
         newaccount{
               .creator  = config::system_account_name,
               .name     = a,
               .owner    = authority( get_public_key( a, "owner" )),
               .active   = authority( get_public_key( a, "active" ) )
         });
   txn.context_free_data.emplace_back(fc::raw::pack(42));
   txn.context_free_actions.emplace_back(
         vector<permission_level>{{"testapi2"_n, config::active_name}},
         action1{ 15, 23, (uint8_t)3});
   txn.context_free_data.emplace_back();
   txn.actions.emplace_back(
         vector<permission_level>{{"testapi3"_n, config::active_name}},
         action2{ 42, 67, (uint8_t)1});
   txn.actions.emplace_back(
         vector<permission_level>{{"testapi4"_n, config::active_name}},
         action2{ 61, 23, (uint8_t)2});
   txn.max_net_usage_words = 15;
   txn.max_cpu_usage_ms = 43;

   // pack the transaction to verify that the var unpacking logic is correct
   auto packed_txn = chain::packed_transaction(txn);

   const char* packed_transaction_abi = R"=====(
   {
       "version": "sysio::abi/1.0",
       "types": [{
          "new_type_name": "compression_type",
          "type": "int64"
        }],
       "structs": [{
          "name": "packed_transaction",
          "base": "",
          "fields": [{
             "name": "signatures",
             "type": "signature[]"
          },{
             "name": "compression",
             "type": "compression_type"
          },{
             "name": "data",
             "type": "bytes"
          }]
       },{
          "name": "action1",
          "base": "",
          "fields": [{
             "name": "blah1",
             "type": "uint64"
          },{
             "name": "blah2",
             "type": "uint32"
          },{
             "name": "blah3",
             "type": "uint8"
          }]
       },{
          "name": "action2",
          "base": "",
          "fields": [{
             "name": "blah1",
             "type": "uint32"
          },{
             "name": "blah2",
             "type": "uint64"
          },{
             "name": "blah3",
             "type": "uint8"
          }]
       }]
       "actions": [{
           "name": "action1",
           "type": "action1"
         },{
           "name": "action2",
           "type": "action2"
         }
       ],
       "tables": [],
       "ricardian_clauses": []
   }
   )=====";
   fc::variant var;
   abi_serializer::to_variant(packed_txn, var, get_resolver(fc::json::from_string(packed_transaction_abi).as<abi_def>()), yield_fn());
   fc::variant var2;
   abi_serializer::to_variant(packed_txn, var2, get_resolver(fc::json::from_string(packed_transaction_abi).as<abi_def>()), max_serialization_time);

   chain::packed_transaction packed_txn2;
   abi_serializer::from_variant(var, packed_txn2, get_resolver(fc::json::from_string(packed_transaction_abi).as<abi_def>()), yield_fn());
   chain::packed_transaction packed_txn3;
   abi_serializer::from_variant(var2, packed_txn3, get_resolver(fc::json::from_string(packed_transaction_abi).as<abi_def>()), max_serialization_time);

   const auto txn2 = packed_txn2.get_transaction();
   const auto txn3 = packed_txn3.get_transaction();

   BOOST_REQUIRE_EQUAL(txn.ref_block_num, txn2.ref_block_num);
   BOOST_REQUIRE_EQUAL(txn.ref_block_prefix, txn2.ref_block_prefix);
   BOOST_REQUIRE(txn.expiration == txn2.expiration);
   BOOST_REQUIRE_EQUAL(txn.context_free_actions.size(), txn2.context_free_actions.size());
   for (unsigned int i = 0; i < txn.context_free_actions.size(); ++i)
      verify_action_equal<action1>(txn.context_free_actions[i], txn2.context_free_actions[i]);
   BOOST_REQUIRE_EQUAL(txn.actions.size(), txn2.actions.size());
   for (unsigned int i = 0; i < txn.actions.size(); ++i)
      verify_action_equal<action2>(txn.actions[i], txn2.actions[i]);
   BOOST_REQUIRE_EQUAL(txn.max_net_usage_words.value, txn2.max_net_usage_words.value);
   BOOST_REQUIRE_EQUAL(txn.max_cpu_usage_ms, txn2.max_cpu_usage_ms);

   BOOST_REQUIRE_EQUAL(txn.ref_block_num, txn3.ref_block_num);
   BOOST_REQUIRE_EQUAL(txn.ref_block_prefix, txn3.ref_block_prefix);
   BOOST_REQUIRE(txn.expiration == txn3.expiration);
   BOOST_REQUIRE_EQUAL(txn.context_free_actions.size(), txn3.context_free_actions.size());
   for (unsigned int i = 0; i < txn.context_free_actions.size(); ++i)
      verify_action_equal<action1>(txn.context_free_actions[i], txn3.context_free_actions[i]);
   BOOST_REQUIRE_EQUAL(txn.actions.size(), txn3.actions.size());
   for (unsigned int i = 0; i < txn.actions.size(); ++i)
      verify_action_equal<action2>(txn.actions[i], txn3.actions[i]);
   BOOST_REQUIRE_EQUAL(txn.max_net_usage_words.value, txn3.max_net_usage_words.value);
   BOOST_REQUIRE_EQUAL(txn.max_cpu_usage_ms, txn3.max_cpu_usage_ms);

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_type_repeat)
{ try {

   const char* repeat_abi = R"=====(
   {
     "version": "sysio::abi/1.0",
     "types": [{
         "new_type_name": "actor_name",
         "type": "name"
       },{
         "new_type_name": "actor_name",
         "type": "name"
       }
     ],
     "structs": [{
         "name": "transfer",
         "base": "",
         "fields": [{
            "name": "from",
            "type": "actor_name"
         },{
            "name": "to",
            "type": "actor_name"
         },{
            "name": "amount",
            "type": "uint64"
         }]
       },{
         "name": "account",
         "base": "",
         "fields": [{
            "name": "account",
            "type": "name"
         },{
            "name": "balance",
            "type": "uint64"
         }]
       }
     ],
     "actions": [{
         "name": "transfer",
         "type": "transfer"
       }
     ],
     "tables": [{
         "name": "account",
         "type": "account",
         "index_type": "i64",
         "key_names" : ["account"],
         "key_types" : ["name"]
       }
     ],
    "ricardian_clauses": []
   }
   )=====";

   auto abi = sysio_contract_abi(fc::json::from_string(repeat_abi).as<abi_def>());
   auto is_table_exception = [](fc::exception const & e) -> bool { return e.to_detail_string().find("type already exists") != std::string::npos; };
   BOOST_CHECK_EXCEPTION( abi_serializer abis(std::move(abi), yield_fn()), duplicate_abi_type_def_exception, is_table_exception );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_struct_repeat)
{ try {

   const char* repeat_abi = R"=====(
   {
     "version": "sysio::abi/1.0",
     "types": [{
         "new_type_name": "actor_name",
         "type": "name"
       }
     ],
     "structs": [{
         "name": "transfer",
         "base": "",
         "fields": [{
            "name": "from",
            "type": "actor_name"
         },{
            "name": "to",
            "type": "actor_name"
         },{
            "name": "amount",
            "type": "uint64"
         }]
       },{
         "name": "transfer",
         "base": "",
         "fields": [{
            "name": "account",
            "type": "name"
         },{
            "name": "balance",
            "type": "uint64"
         }]
       }
     ],
     "actions": [{
         "name": "transfer",
         "type": "transfer"
       }
     ],
     "tables": [{
         "name": "account",
         "type": "account",
         "index_type": "i64",
         "key_names" : ["account"],
         "key_types" : ["name"]
       }
     ],
     "ricardian_clauses": []
   }
   )=====";

   auto abi = sysio_contract_abi(fc::json::from_string(repeat_abi).as<abi_def>());
   BOOST_CHECK_THROW( abi_serializer abis(std::move(abi), yield_fn()), duplicate_abi_struct_def_exception );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_action_repeat)
{ try {

   const char* repeat_abi = R"=====(
   {
     "version": "sysio::abi/1.0",
     "types": [{
         "new_type_name": "actor_name",
         "type": "name"
       }
     ],
     "structs": [{
         "name": "transfer",
         "base": "",
         "fields": [{
            "name": "from",
            "type": "actor_name"
         },{
            "name": "to",
            "type": "actor_name"
         },{
            "name": "amount",
            "type": "uint64"
         }]
       },{
         "name": "account",
         "base": "",
         "fields": [{
            "name": "account",
            "type": "name"
         },{
            "name": "balance",
            "type": "uint64"
         }]
       }
     ],
     "actions": [{
         "name": "transfer",
         "type": "transfer"
       },{
         "name": "transfer",
         "type": "transfer"
       }
     ],
     "tables": [{
         "name": "account",
         "type": "account",
         "index_type": "i64",
         "key_names" : ["account"],
         "key_types" : ["name"]
       }
     ],
    "ricardian_clauses": []
   }
   )=====";

   auto abi = sysio_contract_abi(fc::json::from_string(repeat_abi).as<abi_def>());
   BOOST_CHECK_THROW( abi_serializer abis(std::move(abi), yield_fn()), duplicate_abi_action_def_exception );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_table_repeat)
{ try {

   const char* repeat_abi = R"=====(
   {
     "version": "sysio::abi/1.0",
     "types": [{
         "new_type_name": "actor_name",
         "type": "name"
       }
     ],
     "structs": [{
         "name": "transfer",
         "base": "",
         "fields": [{
            "name": "from",
            "type": "actor_name"
         },{
            "name": "to",
            "type": "actor_name"
         },{
            "name": "amount",
            "type": "uint64"
         }]
       },{
         "name": "account",
         "base": "",
         "fields": [{
            "name": "account",
            "type": "name"
         },{
            "name": "balance",
            "type": "uint64"
         }]
       }
     ],
     "actions": [{
         "name": "transfer",
         "type": "transfer",
         "ricardian_contract": "transfer contract"
       }
     ],
     "tables": [{
         "name": "account",
         "type": "account",
         "index_type": "i64",
         "key_names" : ["account"],
         "key_types" : ["name"]
       },{
         "name": "account",
         "type": "account",
         "index_type": "i64",
         "key_names" : ["account"],
         "key_types" : ["name"]
       }
     ]
   }
   )=====";

   auto abi = sysio_contract_abi(fc::json::from_string(repeat_abi).as<abi_def>());
   BOOST_CHECK_THROW( abi_serializer abis(std::move(abi), yield_fn()), duplicate_abi_table_def_exception );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_type_def)
{ try {
   // inifinite loop in types
   const char* repeat_abi = R"=====(
   {
     "version": "sysio::abi/1.0",
     "types": [{
         "new_type_name": "account_name",
         "type": "name"
       }
     ],
     "structs": [{
         "name": "transfer",
         "base": "",
         "fields": [{
            "name": "from",
            "type": "account_name"
         },{
            "name": "to",
            "type": "name"
         },{
            "name": "amount",
            "type": "uint64"
         }]
       }
     ],
     "actions": [{
         "name": "transfer",
         "type": "transfer",
         "ricardian_contract": "transfer contract"
       }
     ],
     "tables": []
   }
   )=====";

   abi_serializer abis(fc::json::from_string(repeat_abi).as<abi_def>(), yield_fn());
   BOOST_CHECK(abis.is_type("name", yield_fn()));
   BOOST_CHECK(abis.is_type("account_name", yield_fn()));

   const char* test_data = R"=====(
   {
     "from" : "kevin",
     "to" : "dan",
     "amount" : 16
   }
   )=====";

   auto var = fc::json::from_string(test_data);
   verify_byte_round_trip_conversion(abis, "transfer", var);

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_type_loop)
{ try {
   // inifinite loop in types
   const char* repeat_abi = R"=====(
   {
     "version": "sysio::abi/1.0",
     "types": [{
         "new_type_name": "account_name",
         "type": "name"
       },{
         "new_type_name": "name",
         "type": "account_name"
       }
     ],
     "structs": [{
         "name": "transfer",
         "base": "",
         "fields": [{
            "name": "from",
            "type": "account_name"
         },{
            "name": "to",
            "type": "name"
         },{
            "name": "amount",
            "type": "uint64"
         }]
       }
     ],
     "actions": [{
         "name": "transfer",
         "type": "transfer",
         "ricardian_contract": "transfer contract"
       }
     ],
     "tables": []
   }
   )=====";

   auto is_type_exception = [](fc::exception const & e) -> bool { return e.to_detail_string().find("type already exists") != std::string::npos; };
   BOOST_CHECK_EXCEPTION( abi_serializer abis(fc::json::from_string(repeat_abi).as<abi_def>(), yield_fn()), duplicate_abi_type_def_exception, is_type_exception );

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_std_optional)
{ try {
   const char* repeat_abi = R"=====(
   {
    "version": "sysio::abi/1.2",
    "types": [],
    "structs": [
        {
            "name": "fees",
            "base": "",
            "fields": [
                {
                    "name": "gas_price",
                    "type": "uint64?"
                },
                {
                    "name": "miner_cut",
                    "type": "uint32?"
                },
                {
                    "name": "bridge_fee",
                    "type": "uint32?"
                }
            ]
        }
    ],
    "actions": [
        {
            "name": "fees",
            "type": "fees",
            "ricardian_contract": ""
        }
    ],
    "tables": [],
    "ricardian_clauses": [],
    "variants": [],
    "action_results": []
   }
   )=====";

   abi_serializer abis(fc::json::from_string(repeat_abi).as<abi_def>(), yield_fn());
   {
      // check conversion when all optional members are provided
      std::string test_data = R"=====(
      {
        "gas_price" : "42",
        "miner_cut" : "2",
        "bridge_fee" : "2"
      }
      )=====";

      auto var = fc::json::from_string(test_data);
      verify_byte_round_trip_conversion(abis, "fees", var);
   }

   {
      // check conversion when the first optional member is missing
      std::string test_data = R"=====(
      {
        "miner_cut" : "2",
        "bridge_fee" : "2"
      }
      )=====";

      auto var = fc::json::from_string(test_data);
      verify_byte_round_trip_conversion(abis, "fees", var);
   }

   {
      // check conversion when the second optional member is missing
      std::string test_data = R"=====(
      {
        "gas_price" : "42",
        "bridge_fee" : "2"
      }
      )=====";

      auto var = fc::json::from_string(test_data);
      verify_byte_round_trip_conversion(abis, "fees", var);
   }

   {
      // check conversion when the last optional member is missing
      std::string test_data = R"=====(
      {
        "gas_price" : "42",
        "miner_cut" : "2",
      }
      )=====";

      auto var = fc::json::from_string(test_data);
      verify_byte_round_trip_conversion(abis, "fees", var);
   }

   {
      // check conversion when all optional members are missing
      std::string test_data = R"=====(
      {
      }
      )=====";

      auto var = fc::json::from_string(test_data);
      verify_byte_round_trip_conversion(abis, "fees", var);
   }

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_type_redefine)
{ try {
   // inifinite loop in types
   const char* repeat_abi = R"=====(
   {
     "version": "sysio::abi/1.0",
     "types": [{
         "new_type_name": "account_name",
         "type": "account_name"
       }
     ],
     "structs": [{
         "name": "transfer",
         "base": "",
         "fields": [{
            "name": "from",
            "type": "account_name"
         },{
            "name": "to",
            "type": "name"
         },{
            "name": "amount",
            "type": "uint64"
         }]
       }
     ],
     "actions": [{
         "name": "transfer",
         "type": "transfer",
         "ricardian_contract": "transfer contract"
       }
     ],
     "tables": []
   }
   )=====";

   auto is_type_exception = [](fc::exception const & e) -> bool { return e.to_detail_string().find("Circular reference in type account_name") != std::string::npos; };
   BOOST_CHECK_EXCEPTION( abi_serializer abis(fc::json::from_string(repeat_abi).as<abi_def>(), yield_fn()), abi_circular_def_exception, is_type_exception );

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_type_redefine_to_name)
{ try {
      // inifinite loop in types
      const char* repeat_abi = R"=====(
   {
     "version": "sysio::abi/1.0",
     "types": [{
         "new_type_name": "name",
         "type": "name"
       }
     ],
     "structs": [],
     "actions": [],
     "tables": []
   }
   )=====";

   auto is_type_exception = [](fc::exception const & e) -> bool { return e.to_detail_string().find("type already exists") != std::string::npos; };
   BOOST_CHECK_EXCEPTION( abi_serializer abis(fc::json::from_string(repeat_abi).as<abi_def>(), yield_fn()), duplicate_abi_type_def_exception, is_type_exception );

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_type_nested_in_vector)
{ try {
      // inifinite loop in types
      const char* repeat_abi = R"=====(
   {
     "version": "sysio::abi/1.0",
     "types": [],
     "structs": [{
         "name": "store_t",
         "base": "",
         "fields": [{
            "name": "id",
            "type": "uint64"
         },{
            "name": "childs",
            "type": "store_t[]"
         }],
     "actions": [],
     "tables": []
   }
   )=====";

   BOOST_CHECK_THROW( abi_serializer abis(fc::json::from_string(repeat_abi).as<abi_def>(), yield_fn()), parse_error_exception );

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_account_name_in_sysio_abi)
{ try {
   // inifinite loop in types
   const char* repeat_abi = R"=====(
   {
     "version": "sysio::abi/1.0",
     "types": [{
         "new_type_name": "account_name",
         "type": "name"
       }
     ],
     "structs": [{
         "name": "transfer",
         "base": "",
         "fields": [{
            "name": "from",
            "type": "account_name"
         },{
            "name": "to",
            "type": "name"
         },{
            "name": "amount",
            "type": "uint64"
         }]
       }
     ],
     "actions": [{
         "name": "transfer",
         "type": "transfer",
         "ricardian_contract": "transfer contract"
       }
     ],
     "tables": []
   }
   )=====";

   auto abi = sysio_contract_abi(fc::json::from_string(repeat_abi).as<abi_def>());
   auto is_type_exception = [](fc::assert_exception const & e) -> bool { return e.to_detail_string().find("type already exists") != std::string::npos; };
   BOOST_CHECK_EXCEPTION( abi_serializer abis(std::move(abi), yield_fn()), duplicate_abi_type_def_exception, is_type_exception );

} FC_LOG_AND_RETHROW() }


// Unlimited array size during abi serialization can exhaust memory and crash the process
BOOST_AUTO_TEST_CASE(abi_large_array)
{
   try {
      const char* abi_str = R"=====(
      {
        "version": "sysio::abi/1.0",
        "types": [],
        "structs": [{
           "name": "hi",
           "base": "",
           "fields": [
           ]
         }
       ],
       "actions": [{
           "name": "hi",
           "type": "hi[]",
           "ricardian_contract": ""
         }
       ],
       "tables": []
      }
      )=====";

      abi_serializer abis( fc::json::from_string( abi_str ).as<abi_def>(), yield_fn() );
      // indicate a very large array, but don't actually provide a large array
      bytes bin = {static_cast<char>(0xff),
                   static_cast<char>(0xff),
                   static_cast<char>(0xff),
                   static_cast<char>(0xff),
                   static_cast<char>(0x08)};
      BOOST_CHECK_THROW( abis.binary_to_variant( "hi[]", bin, yield_fn() );, fc::exception );
      BOOST_CHECK_THROW( abis.binary_to_variant( "hi[]", bin, max_serialization_time );, fc::exception );

   } FC_LOG_AND_RETHROW()
}

// Infinite recursion of abi_serializer is_type
BOOST_AUTO_TEST_CASE(abi_is_type_recursion)
{
   try {
      const char* abi_str = R"=====(
      {
       "version": "sysio::abi/1.0",
       "types": [
        {
            "new_type_name": "a[]",
            "type": "a[][]",
        },
        ],
        "structs": [
         {
            "name": "a[]",
            "base": "",
            "fields": []
         },
         {
            "name": "hi",
            "base": "",
            "fields": [{
                "name": "user",
                "type": "name"
              }
            ]
          }
        ],
        "actions": [{
            "name": "hi",
            "type": "hi",
            "ricardian_contract": ""
          }
        ],
        "tables": []
      }
      )=====";

      BOOST_CHECK_THROW( abi_serializer abis(fc::json::from_string(abi_str).as<abi_def>(), yield_fn()), fc::exception );

   } FC_LOG_AND_RETHROW()
}

// Infinite recursion of abi_serializer in struct definitions
BOOST_AUTO_TEST_CASE(abi_recursive_structs)
{
   try {
      const char* abi_str = R"=====(
      {
        "version": "sysio::abi/1.0",
        "types": [],
        "structs": [
          {
            "name": "a"
            "base": "",
            "fields": [
              {
              "name": "user",
              "type": "b"
              }
            ]
          },
          {
            "name": "b"
            "base": "",
            "fields": [
             {
               "name": "user",
               "type": "a"
             }
            ]
          },
          {
            "name": "hi",
            "base": "",
            "fields": [{
                "name": "user",
                "type": "name"
              },
              {
                "name": "arg2",
                "type": "a"
              }
            ]
         },
         {
           "name": "hi2",
           "base": "",
           "fields": [{
               "name": "user",
               "type": "name"
             }
           ]
         }
        ],
        "actions": [{
            "name": "hi",
            "type": "hi",
            "ricardian_contract": ""
          }
        ],
        "tables": []
      }
      )=====";

      abi_serializer abis(fc::json::from_string(abi_str).as<abi_def>(), yield_fn());
      string hi_data = "{\"user\":\"sysio\"}";
      auto bin = abis.variant_to_binary("hi2", fc::json::from_string(hi_data), yield_fn());
      auto bin2 = abis.variant_to_binary("hi2", fc::json::from_string(hi_data), max_serialization_time);
      BOOST_CHECK_THROW( abis.binary_to_variant("hi", bin, yield_fn());, fc::exception );
      BOOST_CHECK_THROW( abis.binary_to_variant("hi", bin2, max_serialization_time);, fc::exception );

   } FC_LOG_AND_RETHROW()
}

// Infinite recursion of abi_serializer in struct definitions
BOOST_AUTO_TEST_CASE(abi_very_deep_structs)
{
   try {
      abi_serializer abis( fc::json::from_string( large_nested_abi ).as<abi_def>(), yield_fn() );
      string hi_data = "{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":{\"f1\":0}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}}";
      BOOST_CHECK_THROW( abis.variant_to_binary( "s98", fc::json::from_string( hi_data ), yield_fn() ), fc::exception );
      BOOST_CHECK_THROW( abis.variant_to_binary( "s98", fc::json::from_string( hi_data ), max_serialization_time ), fc::exception );
   } FC_LOG_AND_RETHROW()
}

// Infinite recursion of abi_serializer in struct definitions
BOOST_AUTO_TEST_CASE(abi_very_deep_structs_1us)
{
   try {
      BOOST_CHECK_THROW(
            abi_serializer abis( fc::json::from_string( large_nested_abi ).as<abi_def>(), abi_serializer::create_yield_function( fc::microseconds( 1 ) ) ),
            fc::exception );
   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(abi_deep_structs_validate)
{
   try {
      BOOST_CHECK_THROW(
            abi_serializer abis( fc::json::from_string( deep_nested_abi ).as<abi_def>(), yield_fn() ),
            fc::exception );
   } FC_LOG_AND_RETHROW()
}

// Large signature
BOOST_AUTO_TEST_CASE(abi_large_signature)
{
   try {
      const char* abi_str = R"=====(
    {
    "version": "sysio::abi/1.1",
    "types": [],
    "structs": [
        {
            "name": "act",
            "base": "",
            "fields": [
                {
                    "name": "sig",
                    "type": "signature"
                }
            ]
        }
    ],
    "actions": [
        {
            "name": "act",
            "type": "act",
            "ricardian_contract": ""
        }
    ],
    "tables": [],
    "ricardian_clauses": [],
    "variants": []
    }
    )=====";

      std::string big_json(1 << 18, 'a');
      signature_type::storage_type webauth_sig = fc::crypto::webauthn::signature(fc::crypto::r1::compact_signature{}, {}, big_json);
      signature_type sig;

      // signature( storage_type&& other_storage ) is private, pack/unpack as a way to convert from webauthn sig
      auto size = big_json.size() + 1024;
      std::vector<char> buff( size );
      datastream<char*> ds(&buff[0], size);
      fc::raw::pack(ds, webauth_sig);
      ds.seekp(0);
      fc::raw::unpack(ds, sig);

      name a = "hello"_n;
      authority owner_auth =  authority( get_public_key( a, "owner" ) );
      chain::action large_act( vector<permission_level>{{config::system_account_name,config::active_name}},
                               act_sig{
                                  .sig = sig
                               });

      {
         fc::variant var;
         auto start = fc::time_point::now();
         bool check_data = true;
         try {
            abi_serializer::to_variant( large_act, var, get_resolver( fc::json::from_string( abi_str ).as<abi_def>() ),
                                        abi_serializer::create_yield_function( fc::milliseconds( 1 ) ) );
         } catch( abi_serialization_deadline_exception& ) {
            // can be thrown if check_deadline is tripped after deadline in to_base58 is tripped
            check_data = false;
         }
         auto stop = fc::time_point::now();
         // Give it a leaway of 50ms
         BOOST_CHECK_LE( (stop - start).count(), 51 * 1000 );
         if( check_data ) {
            BOOST_CHECK( var.get_object().contains( "data" ) );
            BOOST_CHECK( var.get_object().contains( "hex_data" ) );
         }
      }
      {
         fc::variant var;
         auto start = fc::time_point::now();
         abi_serializer::to_variant( large_act, var, get_resolver( fc::json::from_string( abi_str ).as<abi_def>() ), fc::milliseconds(1) );
         auto stop = fc::time_point::now();
         // Give it a leaway of 50ms
         BOOST_CHECK_LE( (stop - start).count(), 51 * 1000 );
         BOOST_CHECK( var.get_object().contains( "data" ) );
         BOOST_CHECK( var.get_object().contains( "hex_data" ) );
      }
   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(variants)
{
   using sysio::testing::fc_exception_message_starts_with;

   auto duplicate_variant_abi = R"({
      "version": "sysio::abi/1.1",
      "variants": [
         {"name": "v1", "types": ["int8", "string", "bool"]},
         {"name": "v1", "types": ["int8", "string", "bool"]},
      ],
   })";

   auto variant_abi_invalid_type = R"({
      "version": "sysio::abi/1.1",
      "variants": [
         {"name": "v1", "types": ["int91", "string", "bool"]},
      ],
   })";

   auto variant_abi = R"({
      "version": "sysio::abi/1.1",
      "types": [
         {"new_type_name": "foo", "type": "s"},
         {"new_type_name": "bar", "type": "s"},
      ],
      "structs": [
         {"name": "s", "base": "", "fields": [
            {"name": "i0", "type": "int8"},
            {"name": "i1", "type": "int8"},
         ]}
      ],
      "variants": [
         {"name": "v1", "types": ["int8", "string", "int16"]},
         {"name": "v2", "types": ["foo", "bar"]},
      ],
   })";

   try {
      // round-trip abi through multiple formats
      // json -> variant -> abi_def -> bin
      auto bin = fc::raw::pack(fc::json::from_string(variant_abi).as<abi_def>());
      // bin -> abi_def -> variant -> abi_def
      abi_serializer abis(fc::variant(fc::raw::unpack<abi_def>(bin)).as<abi_def>(), yield_fn() );

      // duplicate variant definition detected
      BOOST_CHECK_THROW( abi_serializer( fc::json::from_string(duplicate_variant_abi).as<abi_def>(), yield_fn() ), duplicate_abi_variant_def_exception );

      // invalid_type_inside_abi
      BOOST_CHECK_THROW( abi_serializer( fc::json::from_string(variant_abi_invalid_type).as<abi_def>(), yield_fn() ), invalid_type_inside_abi );

      // expected array containing variant
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"(9)"), yield_fn()),
                             pack_exception, fc_exception_message_starts_with("Expected input to be an array of two items while processing variant 'v1'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"([4])"), yield_fn()),
                             pack_exception, fc_exception_message_starts_with("Expected input to be an array of two items while processing variant 'v1") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"([4, 5])"), yield_fn()),
                             pack_exception, fc_exception_message_starts_with("Encountered non-string as first item of input array while processing variant 'v1") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"(["4", 5, 6])"), yield_fn()),
                             pack_exception, fc_exception_message_starts_with("Expected input to be an array of two items while processing variant 'v1'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"(9)"), max_serialization_time),
                             pack_exception, fc_exception_message_starts_with("Expected input to be an array of two items while processing variant 'v1'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"([4])"), max_serialization_time),
                             pack_exception, fc_exception_message_starts_with("Expected input to be an array of two items while processing variant 'v1") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"([4, 5])"), max_serialization_time),
                             pack_exception, fc_exception_message_starts_with("Encountered non-string as first item of input array while processing variant 'v1") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"(["4", 5, 6])"), max_serialization_time),
                             pack_exception, fc_exception_message_starts_with("Expected input to be an array of two items while processing variant 'v1'") );

      // type is not valid within this variant
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"(["int9", 21])"), yield_fn()),
                             pack_exception, fc_exception_message_starts_with("Specified type 'int9' in input array is not valid within the variant 'v1'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"(["int9", 21])"), max_serialization_time),
                             pack_exception, fc_exception_message_starts_with("Specified type 'int9' in input array is not valid within the variant 'v1'") );

      verify_round_trip_conversion(abis, "v1", R"(["int8",21])", "0015");
      verify_round_trip_conversion(abis, "v1", R"(["string","abcd"])", "010461626364");
      verify_round_trip_conversion(abis, "v1", R"(["int16",3])", "020300");
      verify_round_trip_conversion(abis, "v1", R"(["int16",4])", "020400");
      verify_round_trip_conversion(abis, "v2", R"(["foo",{"i0":5,"i1":6}])", "000506");
      verify_round_trip_conversion(abis, "v2", R"(["bar",{"i0":5,"i1":6}])", "010506");
   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(aliased_variants)
{
   using sysio::testing::fc_exception_message_starts_with;

   auto aliased_variant = R"({
      "version": "sysio::abi/1.1",
      "types": [
         { "new_type_name": "foo", "type": "foo_variant" }
      ],
      "variants": [
         {"name": "foo_variant", "types": ["int8", "string"]}
      ],
   })";

   try {
      // round-trip abi through multiple formats
      // json -> variant -> abi_def -> bin
      auto bin = fc::raw::pack(fc::json::from_string(aliased_variant).as<abi_def>());
      // bin -> abi_def -> variant -> abi_def
      abi_serializer abis(fc::variant(fc::raw::unpack<abi_def>(bin)).as<abi_def>(), yield_fn() );

      verify_round_trip_conversion(abis, "foo", R"(["int8",21])", "0015");
   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(variant_of_aliases)
{
   using sysio::testing::fc_exception_message_starts_with;

   auto aliased_variant = R"({
      "version": "sysio::abi/1.1",
      "types": [
         { "new_type_name": "foo_0", "type": "int8" },
         { "new_type_name": "foo_1", "type": "string" }
      ],
      "variants": [
         {"name": "foo", "types": ["foo_0", "foo_1"]}
      ],
   })";

   try {
      // round-trip abi through multiple formats
      // json -> variant -> abi_def -> bin
      auto bin = fc::raw::pack(fc::json::from_string(aliased_variant).as<abi_def>());
      // bin -> abi_def -> variant -> abi_def
      abi_serializer abis(fc::variant(fc::raw::unpack<abi_def>(bin)).as<abi_def>(), yield_fn() );

      verify_round_trip_conversion(abis, "foo", R"(["foo_0",21])", "0015");
   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(extend)
{
   using sysio::testing::fc_exception_message_starts_with;

   auto abi = R"({
      "version": "sysio::abi/1.1",
      "structs": [
         {"name": "s", "base": "", "fields": [
            {"name": "i0", "type": "int8"},
            {"name": "i1", "type": "int8"},
            {"name": "i2", "type": "int8$"},
            {"name": "a", "type": "int8[]$"},
            {"name": "o", "type": "int8?$"},
            {"name": "fa", "type": "int8[2]$"},
         ]},
         {"name": "s2", "base": "", "fields": [
            {"name": "i0", "type": "int8"},
            {"name": "i1", "type": "int8$"},
            {"name": "i2", "type": "int8"},
         ]}
      ],
   })";
   // NOTE: Ideally this ABI would be rejected during validation for an improper definition for struct "s2".
   //       Such a check is not yet implemented during validation, but it can check during serialization.

   try {
      abi_serializer abis(fc::json::from_string(abi).as<abi_def>(), yield_fn() );

      // missing i1
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s", fc::json::from_string(R"({"i0":5})"), yield_fn()),
                             pack_exception, fc_exception_message_starts_with("Missing field 'i1' in input object while processing struct") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s", fc::json::from_string(R"({"i0":5})"), max_serialization_time),
                             pack_exception, fc_exception_message_starts_with("Missing field 'i1' in input object while processing struct") );

      // Unexpected 'a'
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s", fc::json::from_string(R"({"i0":5,"i1":6,"a":[8,9,10]})"), yield_fn()),
                             pack_exception, fc_exception_message_starts_with("Unexpected field 'a' found in input object while processing struct") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s", fc::json::from_string(R"({"i0":5,"i1":6,"a":[8,9,10]})"), max_serialization_time),
                             pack_exception, fc_exception_message_starts_with("Unexpected field 'a' found in input object while processing struct") );

      verify_round_trip_conversion(abis, "s", R"({"i0":5,"i1":6})", "0506");
      verify_round_trip_conversion(abis, "s", R"({"i0":5,"i1":6,"i2":7})", "050607");
      verify_round_trip_conversion(abis, "s", R"({"i0":5,"i1":6,"i2":7,"a":[8,9,10]})", "0506070308090a");
      verify_round_trip_conversion(abis, "s", R"({"i0":5,"i1":6,"i2":7,"a":[8,9,10],"o":null})", "0506070308090a00");
      verify_round_trip_conversion(abis, "s", R"({"i0":5,"i1":6,"i2":7,"a":[8,9,10],"o":31})", "0506070308090a011f");
      verify_round_trip_conversion(abis, "s", R"({"i0":5,"i1":6,"i2":7,"a":[8,9,10],"o":31,"fa":[1,2]})", "0506070308090a011f0102");

      verify_round_trip_conversion(abis, "s", R"([5,6])", "0506", R"({"i0":5,"i1":6})");
      verify_round_trip_conversion(abis, "s", R"([5,6,7])", "050607", R"({"i0":5,"i1":6,"i2":7})");
      verify_round_trip_conversion(abis, "s", R"([5,6,7,[8,9,10]])", "0506070308090a", R"({"i0":5,"i1":6,"i2":7,"a":[8,9,10]})");
      verify_round_trip_conversion(abis, "s", R"([5,6,7,[8,9,10],null])", "0506070308090a00", R"({"i0":5,"i1":6,"i2":7,"a":[8,9,10],"o":null})");
      verify_round_trip_conversion(abis, "s", R"([5,6,7,[8,9,10],31])", "0506070308090a011f", R"({"i0":5,"i1":6,"i2":7,"a":[8,9,10],"o":31})");

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s2", fc::json::from_string(R"({"i0":1})"), yield_fn()),
                             abi_exception, fc_exception_message_starts_with("Encountered field 'i2' without binary extension designation while processing struct") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s2", fc::json::from_string(R"({"i0":1})"), max_serialization_time),
                             abi_exception, fc_exception_message_starts_with("Encountered field 'i2' without binary extension designation while processing struct") );


   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(version)
{
   try {
      BOOST_CHECK_THROW( abi_serializer(fc::json::from_string(R"({})").as<abi_def>(), yield_fn()), unsupported_abi_version_exception );
      BOOST_CHECK_THROW( abi_serializer(fc::json::from_string(R"({"version": ""})").as<abi_def>(), yield_fn()), unsupported_abi_version_exception );
      BOOST_CHECK_THROW( abi_serializer(fc::json::from_string(R"({"version": "sysio::abi/9.0"})").as<abi_def>(), yield_fn()), unsupported_abi_version_exception );
      abi_serializer(fc::json::from_string(R"({"version": "sysio::abi/1.0"})").as<abi_def>(), yield_fn());
      abi_serializer(fc::json::from_string(R"({"version": "sysio::abi/1.1"})").as<abi_def>(), yield_fn());
   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(abi_serialize_incomplete_json_array)
{
   using sysio::testing::fc_exception_message_starts_with;

   auto abi = R"({
      "version": "sysio::abi/1.0",
      "structs": [
         {"name": "s", "base": "", "fields": [
            {"name": "i0", "type": "int8"},
            {"name": "i1", "type": "int8"},
            {"name": "i2", "type": "int8"}
         ]}
      ],
   })";

   try {
      abi_serializer abis( fc::json::from_string(abi).as<abi_def>(), yield_fn() );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s", fc::json::from_string(R"([])"), yield_fn()),
                             pack_exception, fc_exception_message_starts_with("Early end to input array specifying the fields of struct") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s", fc::json::from_string(R"([])"), max_serialization_time),
                             pack_exception, fc_exception_message_starts_with("Early end to input array specifying the fields of struct") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s", fc::json::from_string(R"([1,2])"), yield_fn()),
                             pack_exception, fc_exception_message_starts_with("Early end to input array specifying the fields of struct") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s", fc::json::from_string(R"([1,2])"), max_serialization_time),
                             pack_exception, fc_exception_message_starts_with("Early end to input array specifying the fields of struct") );

      verify_round_trip_conversion(abis, "s", R"([1,2,3])", "010203", R"({"i0":1,"i1":2,"i2":3})");

   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(abi_serialize_incomplete_json_object)
{
   using sysio::testing::fc_exception_message_starts_with;

   auto abi = R"({
      "version": "sysio::abi/1.0",
      "structs": [
         {"name": "s1", "base": "", "fields": [
            {"name": "i0", "type": "int8"},
            {"name": "i1", "type": "int8"}
         ]},
         {"name": "s2", "base": "", "fields": [
            {"name": "f0", "type": "s1"}
            {"name": "i2", "type": "int8"}
         ]}
      ],
   })";

   try {
      abi_serializer abis( fc::json::from_string(abi).as<abi_def>(), yield_fn() );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s2", fc::json::from_string(R"({})"), yield_fn()),
                             pack_exception, fc_exception_message_starts_with("Missing field 'f0' in input object") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s2", fc::json::from_string(R"({})"), max_serialization_time),
                             pack_exception, fc_exception_message_starts_with("Missing field 'f0' in input object") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s2", fc::json::from_string(R"({"f0":{"i0":1}})"), yield_fn()),
                             pack_exception, fc_exception_message_starts_with("Missing field 'i1' in input object") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s2", fc::json::from_string(R"({"f0":{"i0":1}})"), max_serialization_time),
                             pack_exception, fc_exception_message_starts_with("Missing field 'i1' in input object") );

      verify_round_trip_conversion(abis, "s2", R"({"f0":{"i0":1,"i1":2},"i2":3})", "010203");

   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(abi_serialize_json_mismatching_type)
{
   using sysio::testing::fc_exception_message_is;

   auto abi = R"({
      "version": "sysio::abi/1.0",
      "structs": [
         {"name": "s1", "base": "", "fields": [
            {"name": "i0", "type": "int8"},
         ]},
         {"name": "s2", "base": "", "fields": [
            {"name": "f0", "type": "s1"}
            {"name": "i1", "type": "int8"}
         ]}
      ],
   })";

   try {
      abi_serializer abis( fc::json::from_string(abi).as<abi_def>(), yield_fn() );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s2", fc::json::from_string(R"({"f0":1,"i1":2})"), yield_fn()),
                             pack_exception, fc_exception_message_is("Unexpected input encountered while processing struct 's2.f0'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s2", fc::json::from_string(R"({"f0":1,"i1":2})"), max_serialization_time),
                             pack_exception, fc_exception_message_is("Unexpected input encountered while processing struct 's2.f0'") );

      verify_round_trip_conversion(abis, "s2", R"({"f0":{"i0":1},"i1":2})", "0102");

   } FC_LOG_AND_RETHROW()
}

// it is a bit odd to have an empty name for a field, but json seems to allow it
BOOST_AUTO_TEST_CASE(abi_serialize_json_empty_name)
{
   using sysio::testing::fc_exception_message_is;

   auto abi = R"({
      "version": "sysio::abi/1.0",
      "structs": [
         {"name": "s1", "base": "", "fields": [
            {"name": "", "type": "int8"},
         ]}
      ],
   })";

   try {
      abi_serializer abis( fc::json::from_string(abi).as<abi_def>(), yield_fn() );

      auto bin1 = abis.variant_to_binary("s1", fc::json::from_string(R"({"":1})"), yield_fn());
      auto bin2 = abis.variant_to_binary("s1", fc::json::from_string(R"({"":1})"), max_serialization_time);

      verify_round_trip_conversion(abis, "s1", R"({"":1})", "01");

   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(abi_serialize_detailed_error_messages)
{
   using sysio::testing::fc_exception_message_is;

   auto abi = R"({
      "version": "sysio::abi/1.1",
      "types": [
         {"new_type_name": "foo", "type": "s2"},
         {"new_type_name": "bar", "type": "foo"},
         {"new_type_name": "s1array", "type": "s1[]"},
         {"new_type_name": "s1arrayarray", "type": "s1array[]"}
      ],
      "structs": [
         {"name": "s1", "base": "", "fields": [
            {"name": "i0", "type": "int8"},
            {"name": "i1", "type": "int8"}
         ]},
         {"name": "s2", "base": "", "fields": [
            {"name": "f0", "type": "s1"},
            {"name": "i2", "type": "int8"}
         ]},
         {"name": "s3", "base": "s1", "fields": [
            {"name": "i2", "type": "int8"},
            {"name": "f3", "type": "v2"},
            {"name": "f4", "type": "foo$"},
            {"name": "f5", "type": "s1$"}
         ]},
         {"name": "s4", "base": "", "fields": [
            {"name": "f0", "type": "int8[]"},
            {"name": "f1", "type": "s1[]"}
         ]},
         {"name": "s5", "base": "", "fields": [
            {"name": "f0", "type": "v2[]"},
         ]},
      ],
      "variants": [
         {"name": "v1", "types": ["s3", "int8", "s4"]},
         {"name": "v2", "types": ["foo", "bar"]},
      ],
   })";

   try {
      abi_serializer abis( fc::json::from_string(abi).as<abi_def>(), yield_fn() );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("bar", fc::json::from_string(R"({"f0":{"i0":1},"i2":3})"), yield_fn()),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's2.f0'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("bar", fc::json::from_string(R"({"f0":{"i0":1},"i2":3})"), max_serialization_time),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's2.f0'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s3", fc::json::from_string(R"({"i0":1,"i2":3})"), yield_fn()),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's3'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s3", fc::json::from_string(R"({"i0":1,"i2":3})"), max_serialization_time),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's3'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s3", fc::json::from_string(R"({"i0":1,"i1":2,"i2":3,"f3":["s2",{}]})"), yield_fn()),
                             pack_exception, fc_exception_message_is("Specified type 's2' in input array is not valid within the variant 's3.f3'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s3", fc::json::from_string(R"({"i0":1,"i1":2,"i2":3,"f3":["s2",{}]})"), max_serialization_time),
                             pack_exception, fc_exception_message_is("Specified type 's2' in input array is not valid within the variant 's3.f3'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s3", fc::json::from_string(R"({"i0":1,"i1":2,"i2":3,"f3":["bar",{"f0":{"i0":11},"i2":13}]})"), yield_fn()),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's3.f3.<variant(1)=bar>.f0'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s3", fc::json::from_string(R"({"i0":1,"i1":2,"i2":3,"f3":["bar",{"f0":{"i0":11},"i2":13}]})"), max_serialization_time),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's3.f3.<variant(1)=bar>.f0'") );

      verify_round_trip_conversion(abis, "s3", R"({"i0":1,"i1":2,"i2":3,"f3":["bar",{"f0":{"i0":11,"i1":12},"i2":13}]})", "010203010b0c0d");

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"(["s3",{"i0":1,"i1":2,"i2":3,"f3":["bar",{"f0":{"i0":11,"i1":12},"i2":13}],"f5":0}])"), yield_fn()),
                             pack_exception, fc_exception_message_is("Unexpected field 'f5' found in input object while processing struct 'v1.<variant(0)=s3>'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"(["s3",{"i0":1,"i1":2,"i2":3,"f3":["bar",{"f0":{"i0":11,"i1":12},"i2":13}],"f5":0}])"), max_serialization_time),
                             pack_exception, fc_exception_message_is("Unexpected field 'f5' found in input object while processing struct 'v1.<variant(0)=s3>'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"(["s4",{"f0":[0,1],"f1":[{"i0":2,"i1":3},{"i1":5}]}])"), yield_fn()),
                             pack_exception, fc_exception_message_is("Missing field 'i0' in input object while processing struct 'v1.<variant(2)=s4>.f1[1]'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"(["s4",{"f0":[0,1],"f1":[{"i0":2,"i1":3},{"i1":5}]}])"), max_serialization_time),
                             pack_exception, fc_exception_message_is("Missing field 'i0' in input object while processing struct 'v1.<variant(2)=s4>.f1[1]'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s2[]", fc::json::from_string(R"([{"f0":{"i0":1,"i1":2},"i2":3},{"f0":{"i0":4},"i2":6}])"), yield_fn()),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 'ARRAY[1].f0'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s2[]", fc::json::from_string(R"([{"f0":{"i0":1,"i1":2},"i2":3},{"f0":{"i0":4},"i2":6}])"), max_serialization_time),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 'ARRAY[1].f0'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s5", fc::json::from_string(R"({"f0":[["bar",{"f0":{"i0":1,"i1":2},"i2":3}],["foo",{"f0":{"i0":4},"i2":6}]]})"), yield_fn()),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's5.f0[1].<variant(0)=foo>.f0'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s5", fc::json::from_string(R"({"f0":[["bar",{"f0":{"i0":1,"i1":2},"i2":3}],["foo",{"f0":{"i0":4},"i2":6}]]})"), max_serialization_time),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's5.f0[1].<variant(0)=foo>.f0'") );

      verify_round_trip_conversion( abis, "s1arrayarray", R"([[{"i0":1,"i1":2},{"i0":3,"i1":4}],[{"i0":5,"i1":6},{"i0":7,"i1":8},{"i0":9,"i1":10}]])", "0202010203040305060708090a");

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s1arrayarray", fc::json::from_string(R"([[{"i0":1,"i1":2},{"i0":3,"i1":4}],[{"i0":6,"i1":6},{"i0":7,"i1":8},{"i1":10}]])"), yield_fn()),
                             pack_exception, fc_exception_message_is("Missing field 'i0' in input object while processing struct 'ARRAY[1][2]'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s1arrayarray", fc::json::from_string(R"([[{"i0":1,"i1":2},{"i0":3,"i1":4}],[{"i0":6,"i1":6},{"i0":7,"i1":8},{"i1":10}]])"), max_serialization_time),
                             pack_exception, fc_exception_message_is("Missing field 'i0' in input object while processing struct 'ARRAY[1][2]'") );
   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(abi_serialize_short_error_messages)
{
   using sysio::testing::fc_exception_message_is;

   auto abi = R"({
      "version": "sysio::abi/1.1",
      "types": [
         {"new_type_name": "foo", "type": "s2"},
         {"new_type_name": "bar", "type": "foo"},
         {"new_type_name": "s1array", "type": "s1[]"},
         {"new_type_name": "s1arrayarray", "type": "s1array[]"}
      ],
      "structs": [
         {"name": "s1", "base": "", "fields": [
            {"name": "i0", "type": "int8"},
            {"name": "i1", "type": "int8"}
         ]},
         {"name": "s2", "base": "", "fields": [
            {"name": "f0", "type": "s1"},
            {"name": "i2", "type": "int8"}
         ]},
         {"name": "very_very_very_very_very_very_very_very_very_very_long_struct_name_s3", "base": "s1", "fields": [
            {"name": "i2", "type": "int8"},
            {"name": "f3", "type": "v2"},
            {"name": "f4", "type": "foo$"},
            {"name": "very_very_very_very_very_very_very_very_very_very_long_field_name_f5", "type": "s1$"}
         ]},
         {"name": "s4", "base": "", "fields": [
            {"name": "f0", "type": "int8[]"},
            {"name": "f1", "type": "s1[]"}
         ]},
         {"name": "s5", "base": "", "fields": [
            {"name": "f0", "type": "v2[]"},
         ]},
      ],
      "variants": [
         {"name": "v1", "types": ["very_very_very_very_very_very_very_very_very_very_long_struct_name_s3", "int8", "s4"]},
         {"name": "v2", "types": ["foo", "bar"]},
      ],
   })";

   try {
      abi_serializer abis( fc::json::from_string(abi).as<abi_def>(), yield_fn() );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("bar", fc::json::from_string(R"({"f0":{"i0":1},"i2":3})"), yield_fn(), true),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's1'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("bar", fc::json::from_string(R"({"f0":{"i0":1},"i2":3})"), max_serialization_time, true),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's1'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary( "very_very_very_very_very_very_very_very_very_very_long_struct_name_s3",
                                                     fc::json::from_string(R"({"i0":1,"i2":3})"), yield_fn(), true ),
                             pack_exception,
                             fc_exception_message_is("Missing field 'i1' in input object while processing struct 'very_very_very_very_very_very_very_very_very_very_long_...ame_s3'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary( "very_very_very_very_very_very_very_very_very_very_long_struct_name_s3",
                                                     fc::json::from_string(R"({"i0":1,"i2":3})"), max_serialization_time, true ),
                             pack_exception,
                             fc_exception_message_is("Missing field 'i1' in input object while processing struct 'very_very_very_very_very_very_very_very_very_very_long_...ame_s3'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary( "very_very_very_very_very_very_very_very_very_very_long_struct_name_s3",
                                                     fc::json::from_string(R"({"i0":1,"i1":2,"i2":3,"f3":["s2",{}]})"), yield_fn(), true ),
                             pack_exception, fc_exception_message_is("Specified type 's2' in input array is not valid within the variant 'v2'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary( "very_very_very_very_very_very_very_very_very_very_long_struct_name_s3",
                                                     fc::json::from_string(R"({"i0":1,"i1":2,"i2":3,"f3":["s2",{}]})"), max_serialization_time, true ),
                             pack_exception, fc_exception_message_is("Specified type 's2' in input array is not valid within the variant 'v2'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary( "very_very_very_very_very_very_very_very_very_very_long_struct_name_s3",
                                                     fc::json::from_string(R"({"i0":1,"i1":2,"i2":3,"f3":["bar",{"f0":{"i0":11},"i2":13}]})"), yield_fn(), true ),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's1'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary( "very_very_very_very_very_very_very_very_very_very_long_struct_name_s3",
                                                     fc::json::from_string(R"({"i0":1,"i1":2,"i2":3,"f3":["bar",{"f0":{"i0":11},"i2":13}]})"), max_serialization_time, true ),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's1'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary( "v1",
         fc::json::from_string(R"(["very_very_very_very_very_very_very_very_very_very_long_struct_name_s3",{"i0":1,"i1":2,"i2":3,"f3":["bar",{"f0":{"i0":11,"i1":12},"i2":13}],"very_very_very_very_very_very_very_very_very_very_long_field_name_f5":0}])"),
                                                     yield_fn(), true ),
                             pack_exception,
                             fc_exception_message_is("Unexpected field 'very_very_very_very_very_very_very_very_very_very_long_...ame_f5' found in input object while processing struct 'very_very_very_very_very_very_very_very_very_very_long_...ame_s3'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary( "v1",
                                                     fc::json::from_string(R"(["very_very_very_very_very_very_very_very_very_very_long_struct_name_s3",{"i0":1,"i1":2,"i2":3,"f3":["bar",{"f0":{"i0":11,"i1":12},"i2":13}],"very_very_very_very_very_very_very_very_very_very_long_field_name_f5":0}])"),
                                                     max_serialization_time, true ),
                             pack_exception,
                             fc_exception_message_is("Unexpected field 'very_very_very_very_very_very_very_very_very_very_long_...ame_f5' found in input object while processing struct 'very_very_very_very_very_very_very_very_very_very_long_...ame_s3'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"(["s4",{"f0":[0,1],"f1":[{"i0":2,"i1":3},{"i1":5}]}])"), yield_fn(), true),
                             pack_exception, fc_exception_message_is("Missing field 'i0' in input object while processing struct 's1'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("v1", fc::json::from_string(R"(["s4",{"f0":[0,1],"f1":[{"i0":2,"i1":3},{"i1":5}]}])"), max_serialization_time, true),
                             pack_exception, fc_exception_message_is("Missing field 'i0' in input object while processing struct 's1'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s2[]", fc::json::from_string(R"([{"f0":{"i0":1,"i1":2},"i2":3},{"f0":{"i0":4},"i2":6}])"), yield_fn(), true),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's1'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s2[]", fc::json::from_string(R"([{"f0":{"i0":1,"i1":2},"i2":3},{"f0":{"i0":4},"i2":6}])"), max_serialization_time, true),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's1'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s5", fc::json::from_string(R"({"f0":[["bar",{"f0":{"i0":1,"i1":2},"i2":3}],["foo",{"f0":{"i0":4},"i2":6}]]})"), yield_fn(), true),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's1'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s5", fc::json::from_string(R"({"f0":[["bar",{"f0":{"i0":1,"i1":2},"i2":3}],["foo",{"f0":{"i0":4},"i2":6}]]})"), max_serialization_time, true),
                             pack_exception, fc_exception_message_is("Missing field 'i1' in input object while processing struct 's1'") );

      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s1arrayarray", fc::json::from_string(R"([[{"i0":1,"i1":2},{"i0":3,"i1":4}],[{"i0":6,"i1":6},{"i0":7,"i1":8},{"i1":10}]])"), yield_fn(), true),
                             pack_exception, fc_exception_message_is("Missing field 'i0' in input object while processing struct 's1'") );
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("s1arrayarray", fc::json::from_string(R"([[{"i0":1,"i1":2},{"i0":3,"i1":4}],[{"i0":6,"i1":6},{"i0":7,"i1":8},{"i1":10}]])"), max_serialization_time, true),
                             pack_exception, fc_exception_message_is("Missing field 'i0' in input object while processing struct 's1'") );
   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(abi_deserialize_detailed_error_messages)
{
   using sysio::testing::fc_exception_message_is;

   auto abi = R"({
      "version": "sysio::abi/1.1",
      "types": [
         {"new_type_name": "oint", "type": "int8?"},
         {"new_type_name": "os1", "type": "s1?"}
      ],
      "structs": [
         {"name": "s1", "base": "", "fields": [
            {"name": "i0", "type": "int8"},
            {"name": "i1", "type": "int8"}
         ]},
         {"name": "s2", "base": "", "fields": [
            {"name": "f0", "type": "int8[]"},
            {"name": "f1", "type": "s1[]"}
         ]},
         {"name": "s3", "base": "s1", "fields": [
            {"name": "i3", "type": "int8"},
            {"name": "i4", "type": "int8$"},
            {"name": "i5", "type": "int8"}
         ]},
         {"name": "s4", "base": "", "fields": [
            {"name": "f0", "type": "oint[]"}
         ]},
         {"name": "s5", "base": "", "fields": [
            {"name": "f0", "type": "os1[]"},
            {"name": "f1", "type": "v1[]"},
         ]},
         {"name": "s6", "base": "", "fields": [
         ]},
      ],
      "variants": [
         {"name": "v1", "types": ["int8", "s1"]},
      ],
   })";

   // Some details here: c::variant("030101000103") represents an array of std::optional {1,null,3}, and
   // fc::variant("0400000000") represents an array of 4 nulls. Also fc::variant("030001af013a") represents {null, 0xAF, 0x3A}.
   // Test to verify that array of optinal doesn't throw exception
   abi_serializer abis( fc::json::from_string(abi).as<abi_def>(), yield_fn() );
   BOOST_CHECK_NO_THROW( abis.binary_to_variant("s4", fc::variant("030101000103").as<bytes>(), yield_fn()) );
   BOOST_CHECK_NO_THROW( abis.binary_to_variant("s4", fc::variant("030101000103").as<bytes>(), max_serialization_time) );

   try {

      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s2", fc::variant("020102").as<bytes>(), yield_fn()),
                             unpack_exception, fc_exception_message_is("Stream unexpectedly ended; unable to unpack field 'f1' of struct 's2'") );
      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s2", fc::variant("020102").as<bytes>(), max_serialization_time),
                             unpack_exception, fc_exception_message_is("Stream unexpectedly ended; unable to unpack field 'f1' of struct 's2'") );

      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s2", fc::variant("0201020103").as<bytes>(), yield_fn()),
                             unpack_exception, fc_exception_message_is("Stream unexpectedly ended; unable to unpack field 'i1' of struct 's2.f1[0]'") );
      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s2", fc::variant("0201020103").as<bytes>(), max_serialization_time),
                             unpack_exception, fc_exception_message_is("Stream unexpectedly ended; unable to unpack field 'i1' of struct 's2.f1[0]'") );

      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s2", fc::variant("020102ff").as<bytes>(), yield_fn()),
                             unpack_exception, fc_exception_message_is("Unable to unpack size of array 's2.f1'") );
      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s2", fc::variant("020102ff").as<bytes>(), max_serialization_time),
                             unpack_exception, fc_exception_message_is("Unable to unpack size of array 's2.f1'") );

      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s3", fc::variant("010203").as<bytes>(), yield_fn()),
                             abi_exception, fc_exception_message_is("Encountered field 'i5' without binary extension designation while processing struct 's3'") );
      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s3", fc::variant("010203").as<bytes>(), max_serialization_time),
                             abi_exception, fc_exception_message_is("Encountered field 'i5' without binary extension designation while processing struct 's3'") );

      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s3", fc::variant("02010304").as<bytes>(), yield_fn()),
                             abi_exception, fc_exception_message_is("Encountered field 'i5' without binary extension designation while processing struct 's3'") );
      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s3", fc::variant("02010304").as<bytes>(), max_serialization_time),
                             abi_exception, fc_exception_message_is("Encountered field 'i5' without binary extension designation while processing struct 's3'") );

      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s4", fc::variant("020101").as<bytes>(), yield_fn()),
                             unpack_exception, fc_exception_message_is("Unable to unpack optional of built-in type 'int8' while processing 's4.f0[1]'") );
      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s4", fc::variant("020101").as<bytes>(), max_serialization_time),
                             unpack_exception, fc_exception_message_is("Unable to unpack optional of built-in type 'int8' while processing 's4.f0[1]'") );

      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s5", fc::variant("02010102").as<bytes>(), yield_fn()),
                             unpack_exception, fc_exception_message_is("Unable to unpack presence flag of optional 's5.f0[1]'") );
      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s5", fc::variant("02010102").as<bytes>(), max_serialization_time),
                             unpack_exception, fc_exception_message_is("Unable to unpack presence flag of optional 's5.f0[1]'") );

      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s5", fc::variant("0001").as<bytes>(), yield_fn()),
                             unpack_exception, fc_exception_message_is("Unable to unpack tag of variant 's5.f1[0]'") );
      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s5", fc::variant("0001").as<bytes>(), max_serialization_time),
                             unpack_exception, fc_exception_message_is("Unable to unpack tag of variant 's5.f1[0]'") );

      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s5", fc::variant("00010501").as<bytes>(), yield_fn()),
                             unpack_exception, fc_exception_message_is("Unpacked invalid tag (5) for variant 's5.f1[0]'") );
      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s5", fc::variant("00010501").as<bytes>(), max_serialization_time),
                             unpack_exception, fc_exception_message_is("Unpacked invalid tag (5) for variant 's5.f1[0]'") );

      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s5", fc::variant("00010101").as<bytes>(), yield_fn()),
                             unpack_exception, fc_exception_message_is("Stream unexpectedly ended; unable to unpack field 'i1' of struct 's5.f1[0].<variant(1)=s1>'") );
      BOOST_CHECK_EXCEPTION( abis.binary_to_variant("s5", fc::variant("00010101").as<bytes>(), max_serialization_time),
                             unpack_exception, fc_exception_message_is("Stream unexpectedly ended; unable to unpack field 'i1' of struct 's5.f1[0].<variant(1)=s1>'") );

   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(serialize_optional_struct_type)
{
   auto abi = R"({
      "version": "sysio::abi/1.0",
      "structs": [
         {"name": "s", "base": "", "fields": [
            {"name": "i0", "type": "int8"}
         ]},
      ],
   })";

   try {
      abi_serializer abis( fc::json::from_string(abi).as<abi_def>(), yield_fn() );

      verify_round_trip_conversion(abis, "s?", R"({"i0":5})", "0105");
      verify_round_trip_conversion(abis, "s?", R"(null)", "00");

   } FC_LOG_AND_RETHROW()
}

template<class T>
inline std::pair<action_trace, std::string> generate_action_trace(const std::optional<T> &  return_value, const std::string &  return_value_hex, bool parsable = true)
{
   action_trace at;
   at.action_ordinal = 0;
   at.creator_action_ordinal = 1;
   at.closest_unnotified_ancestor_action_ordinal = 2;
   at.receipt = std::optional<action_receipt>{};
   at.receiver = action_name{"test"};
   at.act = sysio::chain::action(
      std::vector<sysio::chain::permission_level>{
         sysio::chain::permission_level{
            account_name{"acctest"},
            permission_name{"active"}}},
      account_name{"acctest"},
      action_name{"acttest"},
      bytes{fc::raw::pack(std::string{"test_data"})});
   at.elapsed = fc::microseconds{3};
   at.cpu_usage_us = 3;
   at.net_usage = 5;
   at.console = "console line";
   at.trx_id = transaction_id_type{"5d039021cf3262c5036a6ad40a809ae1440ae6c6792a48e6e95abf083b108d5f"};
   at.block_num = 4;
   at.block_time = block_timestamp_type{5};
   at.producer_block_id = std::optional<block_id_type>{};
   if (return_value) {
      at.return_value = fc::raw::pack(*return_value);
   }
   std::stringstream expected_json;
   expected_json
      << "{"
      <<     "\"action_traces\":{"
      <<         "\"action_ordinal\":0,"
      <<         "\"creator_action_ordinal\":1,"
      <<         "\"closest_unnotified_ancestor_action_ordinal\":2,"
      <<         "\"receipt\":null,"
      <<         "\"receiver\":\"test\","
      <<         "\"act\":{"
      <<             "\"account\":\"acctest\","
      <<             "\"name\":\"acttest\","
      <<             "\"authorization\":[{"
      <<                 "\"actor\":\"acctest\","
      <<                 "\"permission\":\"active\""
      <<             "}],"
      <<             "\"data\":\"09746573745f64617461\","
      <<             "\"hex_data\":\"09746573745f64617461\""
      <<         "},"
      <<         "\"elapsed\":3,"
      <<         "\"cpu_usage_us\":3,"
      <<         "\"net_usage\":5,"
      <<         "\"console\":\"console line\","
      <<         "\"trx_id\":\"5d039021cf3262c5036a6ad40a809ae1440ae6c6792a48e6e95abf083b108d5f\","
      <<         "\"block_num\":4,"
      <<         "\"block_time\":\"2025-01-01T00:00:02.500\","
      <<         "\"producer_block_id\":null,"
      <<         "\"account_ram_deltas\":[],"
      <<         "\"except\":null,"
      <<         "\"error_code\":null,"
      <<         "\"return_value_hex_data\":\"" << return_value_hex << "\"";
   if (return_value && parsable) {
      if (std::is_same<T, std::string>::value) {
         expected_json
            <<   ",\"return_value_data\":\"" << *return_value << "\"";
      }
      else {
         expected_json
             <<  ",\"return_value_data\":" << *return_value;
      }
   }
   expected_json
      <<     "}"
      << "}";

   return std::make_pair(at, expected_json.str());
}

inline std::pair<action_trace, std::string> generate_action_trace() {
   return generate_action_trace(std::optional<char>(), "");
}

BOOST_AUTO_TEST_CASE(abi_to_variant__add_action__good_return_value)
{
   action_trace at;
   std::string expected_json;
   std::tie(at, expected_json) = generate_action_trace(std::optional<uint16_t>{6}, "0600");

   auto abi = R"({
      "version": "sysio::abi/1.0",
      "structs": [
         {"name": "acttest", "base": "", "fields": [
            {"name": "str", "type": "string"}
         ]},
      ],
      "action_results": [
         {
            "name": "acttest",
            "result_type": "uint16"
         }
      ]
   })";
   auto abidef = fc::json::from_string(abi).as<abi_def>();
   abi_serializer abis(abi_def(abidef), yield_fn());

   {
      fc::variant trace_var;
      abi_serializer::to_variant(at, trace_var, get_resolver(abidef), yield_fn());
      mutable_variant_object mvo;
      mvo("action_traces", std::move(trace_var));
      std::string res = fc::json::to_string(mvo, get_deadline());

      BOOST_CHECK_EQUAL(res, expected_json);
   }
   {
      fc::variant trace_var;
      abi_serializer::to_variant(at, trace_var, get_resolver(abidef), max_serialization_time);
      mutable_variant_object mvo;
      mvo("action_traces", std::move(trace_var));
      std::string res = fc::json::to_string(mvo, get_deadline());

      BOOST_CHECK_EQUAL(res, expected_json);
   }
}

BOOST_AUTO_TEST_CASE(abi_to_variant__add_action__bad_return_value)
{
   action_trace at;
   std::string expected_json;
   std::tie(at, expected_json) = generate_action_trace(std::optional<std::string>{"no return"}, "096e6f2072657475726e", false);

   auto abi = R"({
      "version": "sysio::abi/1.0",
      "structs": [
         {"name": "acttest", "base": "", "fields": [
            {"name": "str", "type": "string"}
         ]},
      ]
   })";
   auto abidef = fc::json::from_string(abi).as<abi_def>();
   abi_serializer abis(abi_def(abidef), yield_fn());

   {
      fc::variant trace_var;
      abi_serializer::to_variant(at, trace_var, get_resolver(abidef), yield_fn());
      mutable_variant_object mvo;
      mvo("action_traces", std::move(trace_var));
      std::string res = fc::json::to_string(mvo, get_deadline());

      BOOST_CHECK_EQUAL(res, expected_json);
   }
   {
      fc::variant trace_var;
      abi_serializer::to_variant(at, trace_var, get_resolver(abidef), max_serialization_time);
      mutable_variant_object mvo;
      mvo("action_traces", std::move(trace_var));
      std::string res = fc::json::to_string(mvo, get_deadline());

      BOOST_CHECK_EQUAL(res, expected_json);
   }
}

BOOST_AUTO_TEST_CASE(abi_to_variant__add_action__no_return_value)
{
   action_trace at;
   std::string expected_json;
   std::tie(at, expected_json) = generate_action_trace();

   auto abi = R"({
      "version": "sysio::abi/1.0",
      "structs": [
         {
            "name": "acttest",
            "base": "",
            "fields": [
               {"name": "str", "type": "string"}
            ]
         },
      ],
      "action_results": [
         {
            "name": "acttest",
            "result_type": "uint16"
         }
      ]
   })";
   auto abidef = fc::json::from_string(abi).as<abi_def>();
   abi_serializer abis(abi_def(abidef), yield_fn());

   {
      fc::variant trace_var;
      abi_serializer::to_variant(at, trace_var, get_resolver(abidef), yield_fn());
      mutable_variant_object mvo;
      mvo("action_traces", std::move(trace_var));
      std::string res = fc::json::to_string(mvo, get_deadline());

      BOOST_CHECK_EQUAL(res, expected_json);
   }
   {
      fc::variant trace_var;
      abi_serializer::to_variant(at, trace_var, get_resolver(abidef), max_serialization_time);
      mutable_variant_object mvo;
      mvo("action_traces", std::move(trace_var));
      std::string res = fc::json::to_string(mvo, get_deadline());

      BOOST_CHECK_EQUAL(res, expected_json);
   }
}

// When the action_result decode fails partway, the field is silently omitted
// from the JSON (existing variant-path behavior).  The streaming sink had a
// bug where sink.key("return_value_data") was emitted BEFORE the inner unpack,
// so a mid-stream throw left a dangling key + orphan frame and end_object()
// closed the wrong scope.  Stream + variant must produce identical JSON.
BOOST_AUTO_TEST_CASE(abi_to_variant__add_action_trace__return_value_unpack_throws_silently_omitted)
{
   action_trace at;
   std::string expected_json;
   // Set up a return_value whose declared type is "string" (length-prefix + body)
   // but the bytes are a single 0x09 length-prefix with no body -> unpack throws
   // partway.  generate_action_trace's parsable=false branch suppresses the
   // return_value_data field in expected_json, which is what we want.
   std::tie(at, expected_json) = generate_action_trace(std::optional<char>{0x09}, "09", false);

   auto abi = R"({
      "version": "sysio::abi/1.0",
      "structs": [
         {"name": "acttest", "base": "", "fields": [
            {"name": "str", "type": "string"}
         ]}
      ],
      "action_results": [
         {"name": "acttest", "result_type": "string"}
      ]
   })";
   auto abidef = fc::json::from_string(abi).as<abi_def>();

   // Variant path: known good, builds expected_json (return_value_data omitted).
   fc::variant variant_v;
   abi_serializer::to_variant(at, variant_v, get_resolver(abidef), yield_fn());
   mutable_variant_object variant_mvo;
   variant_mvo("action_traces", std::move(variant_v));
   const std::string variant_json = fc::json::to_string(variant_mvo, get_deadline());
   BOOST_CHECK_EQUAL(variant_json, expected_json);

   // Streaming path: must emit byte-identical JSON, with no orphan frame.
   std::string stream_json;
   {
      fc::json_writer w(stream_json);
      w.begin_object();
      w.key("action_traces");
      abi_serializer::to_json_stream(at, w, get_resolver(abidef), yield_fn());
      w.end_object();
      BOOST_REQUIRE(w.balanced());
   }
   BOOST_CHECK_EQUAL(stream_json, expected_json);
   BOOST_CHECK_NO_THROW(fc::json::from_string(stream_json));
}

// When action data fails ABI decode partway through (truncated bytes, missing
// fields, etc.), both the variant path and the streaming path must fall back
// to the hex-only form.  The streaming sink had a bug where sink.key("data")
// was emitted BEFORE the inner unpack, so a mid-stream throw left the writer
// in a half-written state and the catch-side hex fallback emitted a duplicate
// "data" key plus an orphan inner object frame, producing invalid JSON.
BOOST_AUTO_TEST_CASE(abi_to_variant__add_action__data_unpack_throws_falls_back_to_hex)
{
   auto abi = R"({
      "version": "sysio::abi/1.0",
      "structs": [
         {"name": "acttest", "base": "", "fields": [
            {"name": "str", "type": "string"}
         ]}
      ],
      "actions": [
         {"name": "acttest", "type": "acttest", "ricardian_contract": ""}
      ]
   })";
   auto abidef = fc::json::from_string(abi).as<abi_def>();

   // String length prefix says 9 bytes but no body follows -> unpack throws partway.
   action act(
      std::vector<sysio::chain::permission_level>{ {account_name{"acctest"}, permission_name{"active"}} },
      account_name{"acctest"},
      action_name{"acttest"},
      bytes{0x09});

   const std::string expected_hex = "09";
   const std::string expected_json =
      "{\"account\":\"acctest\",\"name\":\"acttest\","
      "\"authorization\":[{\"actor\":\"acctest\",\"permission\":\"active\"}],"
      "\"data\":\"" + expected_hex + "\","
      "\"hex_data\":\"" + expected_hex + "\"}";

   {
      fc::variant v;
      abi_serializer::to_variant(act, v, get_resolver(abidef), yield_fn());
      const std::string s = fc::json::to_string(v, get_deadline());
      BOOST_CHECK_EQUAL(s, expected_json);
   }
   {
      std::string s;
      fc::json_writer w(s);
      abi_serializer::to_json_stream(act, w, get_resolver(abidef), yield_fn());
      BOOST_REQUIRE(w.balanced());
      BOOST_CHECK_EQUAL(s, expected_json);
      // Round-trip parses cleanly (catches duplicate-key / orphan-frame regressions).
      BOOST_CHECK_NO_THROW(fc::json::from_string(s));
   }
}

// A response-budget abort raised while action data is decoded must survive the hex fallback.
// Control characters escape to six bytes each but take two as hex, so after the fallback's
// rewind the "data" and "hex_data" hex fit under a budget the decoded string exceeded; only
// the writer's sticky abort keeps the fallback from completing the response.
BOOST_AUTO_TEST_CASE(abi_to_json_stream__guard_abort_survives_hex_fallback)
{
   struct budget_abort {};
   constexpr size_t control_chars = 4096;   // escaped: ~24 KiB; "data" + "hex_data" hex: ~16 KiB
   constexpr size_t budget        = 20 * 1024;
   constexpr size_t guard_stride  = 1024;

   auto abi = R"({
      "version": "sysio::abi/1.0",
      "structs": [
         {"name": "acttest", "base": "", "fields": [
            {"name": "str", "type": "string"}
         ]}
      ],
      "actions": [
         {"name": "acttest", "type": "acttest", "ricardian_contract": ""}
      ]
   })";
   auto abidef = fc::json::from_string(abi).as<abi_def>();

   action act(
      std::vector<sysio::chain::permission_level>{ {account_name{"acctest"}, permission_name{"active"}} },
      account_name{"acctest"},
      action_name{"acttest"},
      fc::raw::pack(std::string(control_chars, '\x01')));

   std::string s;
   fc::json_writer w(s, [](size_t size) { if (size > budget) throw budget_abort{}; }, guard_stride);
   // to_json_stream's FC_RETHROW_EXCEPTIONS wraps the abort; the writer keeps the original.
   BOOST_CHECK_THROW(abi_serializer::to_json_stream(act, w, get_resolver(abidef), yield_fn()), fc::exception);
   BOOST_REQUIRE(w.guard_abort());
   BOOST_CHECK_THROW(std::rethrow_exception(w.guard_abort()), budget_abort);
}

BOOST_AUTO_TEST_CASE(enum_types)
{
   using sysio::testing::fc_exception_message_starts_with;

   auto enum_abi = R"({
      "version": "sysio::abi/1.1",
      "structs": [
         {"name": "s", "base": "", "fields": [
            {"name": "status", "type": "my_status"},
            {"name": "user", "type": "name"}
         ]}
      ],
      "enums": [
         {"name": "my_status", "type": "uint8", "values": [
            {"name": "UNKNOWN", "value": 0},
            {"name": "ACTIVE", "value": 1},
            {"name": "PAUSED", "value": 2},
            {"name": "CLOSED", "value": 3}
         ]}
      ],
   })";

   auto enum_abi_uint16 = R"({
      "version": "sysio::abi/1.1",
      "structs": [
         {"name": "s", "base": "", "fields": [
            {"name": "val", "type": "my_enum16"}
         ]}
      ],
      "enums": [
         {"name": "my_enum16", "type": "uint16", "values": [
            {"name": "A", "value": 0},
            {"name": "B", "value": 1},
            {"name": "C", "value": 256}
         ]}
      ],
   })";

   // Members sharing a type-derived prefix: the part after the last '_' binds only when unique.
   auto enum_abi_prefixed = R"({
      "version": "sysio::abi/1.1",
      "structs": [],
      "enums": [
         {"name": "tier", "type": "uint8", "values": [
            {"name": "TIER_A", "value": 1},
            {"name": "LEVEL_A", "value": 2},
            {"name": "TIER_B", "value": 3}
         ]}
      ],
   })";

   auto duplicate_enum_abi = R"({
      "version": "sysio::abi/1.1",
      "enums": [
         {"name": "e1", "type": "uint8", "values": [{"name": "X", "value": 0}]},
         {"name": "e1", "type": "uint8", "values": [{"name": "X", "value": 0}]}
      ],
   })";

   auto enum_abi_invalid_type = R"({
      "version": "sysio::abi/1.1",
      "enums": [
         {"name": "e1", "type": "bogus_type", "values": [{"name": "X", "value": 0}]}
      ],
   })";

   auto enum_abi_non_integer_type = R"({
      "version": "sysio::abi/1.1",
      "enums": [
         {"name": "e1", "type": "string", "values": [{"name": "X", "value": 0}]}
      ],
   })";

   auto enum_abi_out_of_range = R"({
      "version": "sysio::abi/1.1",
      "enums": [
         {"name": "e1", "type": "uint8", "values": [{"name": "X", "value": 0}, {"name": "TOO_BIG", "value": 999}]}
      ],
   })";

   auto enum_abi_duplicate_name = R"({
      "version": "sysio::abi/1.1",
      "enums": [
         {"name": "e1", "type": "uint8", "values": [{"name": "X", "value": 0}, {"name": "X", "value": 1}]}
      ],
   })";

   auto enum_abi_duplicate_value = R"({
      "version": "sysio::abi/1.1",
      "enums": [
         {"name": "e1", "type": "uint8", "values": [{"name": "A", "value": 0}, {"name": "B", "value": 0}]}
      ],
   })";

   try {
      // round-trip abi through multiple formats
      auto bin = fc::raw::pack(fc::json::from_string(enum_abi).as<abi_def>());
      abi_serializer abis(fc::variant(fc::raw::unpack<abi_def>(bin)).as<abi_def>(), yield_fn() );

      // duplicate enum definition detected
      BOOST_CHECK_THROW( abi_serializer( fc::json::from_string(duplicate_enum_abi).as<abi_def>(), yield_fn() ), duplicate_abi_enum_def_exception );

      // invalid underlying type (not a known type at all)
      BOOST_CHECK_THROW( abi_serializer( fc::json::from_string(enum_abi_invalid_type).as<abi_def>(), yield_fn() ), invalid_type_inside_abi );

      // non-integer underlying type (e.g. string)
      BOOST_CHECK_THROW( abi_serializer( fc::json::from_string(enum_abi_non_integer_type).as<abi_def>(), yield_fn() ), invalid_type_inside_abi );

      // enum value out of range for underlying type
      BOOST_CHECK_THROW( abi_serializer( fc::json::from_string(enum_abi_out_of_range).as<abi_def>(), yield_fn() ), invalid_type_inside_abi );

      // duplicate member name within enum
      BOOST_CHECK_THROW( abi_serializer( fc::json::from_string(enum_abi_duplicate_name).as<abi_def>(), yield_fn() ), invalid_type_inside_abi );

      // duplicate value within enum
      BOOST_CHECK_THROW( abi_serializer( fc::json::from_string(enum_abi_duplicate_value).as<abi_def>(), yield_fn() ), invalid_type_inside_abi );

      // Test binary -> variant (enum value to string name)
      // UNKNOWN=0 encoded as uint8 is 0x00
      auto var1 = abis.binary_to_variant("my_status", {0x00}, yield_fn());
      BOOST_CHECK_EQUAL(var1.as_string(), "UNKNOWN");

      // ACTIVE=1 encoded as uint8 is 0x01
      auto var2 = abis.binary_to_variant("my_status", {0x01}, yield_fn());
      BOOST_CHECK_EQUAL(var2.as_string(), "ACTIVE");

      // CLOSED=3 encoded as uint8 is 0x03
      auto var3 = abis.binary_to_variant("my_status", {0x03}, yield_fn());
      BOOST_CHECK_EQUAL(var3.as_string(), "CLOSED");

      // Unknown value 0xFF falls back to integer
      auto var4 = abis.binary_to_variant("my_status", bytes{static_cast<char>(0xFF)}, yield_fn());
      BOOST_CHECK_EQUAL(var4.as_uint64(), 255u);

      // Test variant -> binary (string name to enum value)
      auto bytes1 = abis.variant_to_binary("my_status", fc::json::from_string(R"("ACTIVE")"), yield_fn());
      BOOST_CHECK_EQUAL(fc::to_hex(bytes1), "01");

      auto bytes2 = abis.variant_to_binary("my_status", fc::json::from_string(R"("PAUSED")"), yield_fn());
      BOOST_CHECK_EQUAL(fc::to_hex(bytes2), "02");

      auto bytes3 = abis.variant_to_binary("my_status", fc::json::from_string(R"("CLOSED")"), yield_fn());
      BOOST_CHECK_EQUAL(fc::to_hex(bytes3), "03");

      // Test variant -> binary (raw integer value)
      auto bytes4 = abis.variant_to_binary("my_status", fc::json::from_string(R"(2)"), yield_fn());
      BOOST_CHECK_EQUAL(fc::to_hex(bytes4), "02");

      // Test variant -> binary (invalid enum name)
      const auto invalid_message = "Unknown or ambiguous enum value 'INVALID' for enum 'my_status'";
      BOOST_CHECK_EXCEPTION( abis.variant_to_binary("my_status", fc::json::from_string(R"("INVALID")"), yield_fn()),
                             pack_exception, fc_exception_message_starts_with(invalid_message) );

      // Test enum in struct context (round trip)
      auto struct_json = R"({"status":"ACTIVE","user":"alice"})";
      auto struct_bytes = abis.variant_to_binary("s", fc::json::from_string(struct_json), yield_fn());
      auto struct_var = abis.binary_to_variant("s", struct_bytes, yield_fn());
      BOOST_CHECK_EQUAL(struct_var["status"].as_string(), "ACTIVE");

      // Test uint16 enum
      auto bin16 = fc::raw::pack(fc::json::from_string(enum_abi_uint16).as<abi_def>());
      abi_serializer abis16(fc::variant(fc::raw::unpack<abi_def>(bin16)).as<abi_def>(), yield_fn() );

      // C=256 as uint16 little-endian is 0x0001
      auto bytes_c = abis16.variant_to_binary("my_enum16", fc::json::from_string(R"("C")"), yield_fn());
      BOOST_CHECK_EQUAL(fc::to_hex(bytes_c), "0001");

      auto var_c = abis16.binary_to_variant("my_enum16", bytes_c, yield_fn());
      BOOST_CHECK_EQUAL(var_c.as_string(), "C");

      // Suffix binding through the shared resolver: exact names win, a unique suffix binds, an
      // ambiguous suffix is rejected instead of silently taking the first member.
      const auto prefixed_def = fc::json::from_string(enum_abi_prefixed).as<abi_def>();
      abi_serializer prefixed(prefixed_def, yield_fn());
      const auto tier_bytes = [&](const char* json) {
         return fc::to_hex(prefixed.variant_to_binary("tier", fc::json::from_string(json), yield_fn()));
      };
      BOOST_CHECK_EQUAL(tier_bytes(R"("LEVEL_A")"), "02");
      BOOST_CHECK_EQUAL(tier_bytes(R"("B")"), "03");
      BOOST_CHECK_EXCEPTION( tier_bytes(R"("A")"), pack_exception,
                             fc_exception_message_starts_with("Unknown or ambiguous enum value 'A' for enum 'tier'") );
      const auto& tier = prefixed_def.enums.value.front();
      BOOST_REQUIRE(abi_serializer::find_enum_member_by_name(tier, "TIER_B"));
      BOOST_CHECK_EQUAL(abi_serializer::find_enum_member_by_name(tier, "TIER_B")->value, 3);
      BOOST_CHECK_EQUAL(abi_serializer::find_enum_member_by_name(tier, "B")->value, 3);
      BOOST_CHECK(!abi_serializer::find_enum_member_by_name(tier, "A"));
      BOOST_CHECK(!abi_serializer::find_enum_member_by_name(tier, "TIER"));
      BOOST_REQUIRE(abi_serializer::find_enum_member_by_value(tier, 2));
      BOOST_CHECK_EQUAL(abi_serializer::find_enum_member_by_value(tier, 2)->name, "LEVEL_A");
      BOOST_CHECK(!abi_serializer::find_enum_member_by_value(tier, 9));

      // is_enum check
      BOOST_CHECK(abis.is_enum("my_status"));
      BOOST_CHECK(!abis.is_enum("name"));
      BOOST_CHECK(!abis.is_enum("nonexistent"));

   } FC_LOG_AND_RETHROW()
}

BOOST_AUTO_TEST_CASE(enum_underlying_type_ranges)
{
   using sysio::testing::fc_exception_message_contains;
   constexpr int64_t int64_min = std::numeric_limits<int64_t>::min();
   constexpr int64_t int64_max = std::numeric_limits<int64_t>::max();

   const auto member_name = [](size_t i) { return "m" + std::to_string(i); };

   // An ABI whose only definition is enum "e" over `type`, with members m0, m1, ... carrying `values`.
   const auto enum_abi = [&](const std::string& type, const std::vector<int64_t>& values) {
      abi_def abi;
      abi.version = "sysio::abi/1.1";
      enum_def e{.name = "e", .type = type};
      for( const auto value : values )
         e.values.push_back({.name = member_name(e.values.size()), .value = value});
      abi.enums.value.push_back(std::move(e));
      return abi;
   };

   // The ABI validates, and each member packs as `type` and unpacks back to its name.
   const auto check_accepted = [&](const std::string& type, const std::vector<int64_t>& values) {
      BOOST_TEST_CONTEXT("enum over " << type) {
         try {
            abi_serializer abis(enum_abi(type, values), yield_fn());
            for( size_t i = 0; i < values.size(); ++i ) {
               const auto packed = abis.variant_to_binary("e", fc::variant(member_name(i)), yield_fn());
               BOOST_TEST(abis.binary_to_variant("e", packed, yield_fn()).as_string() == member_name(i));
            }
         } catch( const fc::exception& e ) {
            BOOST_ERROR(e.top_message());
         }
      }
   };

   const auto check_rejected = [&](const std::string& type, const std::vector<int64_t>& values,
                                   const std::string& error) {
      BOOST_TEST_CONTEXT("enum over " << type) {
         BOOST_CHECK_EXCEPTION(abi_serializer(enum_abi(type, values), yield_fn()), invalid_type_inside_abi,
                               fc_exception_message_contains(error));
      }
   };

   // Each type holds its whole range. Member values are int64, so a 64- or 128-bit type holds every int64 of its
   // signedness.
   check_accepted("int8",    {-128, 0, 127});
   check_accepted("int16",   {-32768, 0, 32767});
   check_accepted("int32",   {std::numeric_limits<int32_t>::min(), 0, std::numeric_limits<int32_t>::max()});
   check_accepted("int64",   {int64_min, -5, 0, 5, int64_max});
   check_accepted("int128",  {int64_min, -5, 0, 5, int64_max});
   check_accepted("uint8",   {0, 5, 255});
   check_accepted("uint16",  {0, 5, 65535});
   check_accepted("uint32",  {0, 5, std::numeric_limits<uint32_t>::max()});
   check_accepted("uint64",  {0, 5, int64_max});
   check_accepted("uint128", {0, 5, int64_max});

   // A value that is no member's unpacks as the integer, including one past int64 whose low 64 bits are a member's
   // value.
   const auto check_unpacks_as_integer = [&](const std::string& type, const auto& value) {
      const fc::variant integer(value);
      BOOST_TEST_CONTEXT("enum over " << type << " holding " << integer.as_string()) {
         abi_serializer abis(enum_abi(type, {0, 5}), yield_fn());
         const auto packed = abis.variant_to_binary("e", integer, yield_fn());
         BOOST_TEST(abis.binary_to_variant("e", packed, yield_fn()).as_string() == integer.as_string());
      }
   };
   const fc::int128  int128_2_64  = fc::int128{1} << 64;
   const fc::uint128 uint128_2_64 = fc::uint128{1} << 64;
   const fc::uint128 uint128_max  = ~fc::uint128{0};
   check_unpacks_as_integer("int64",   int64_t{-6});
   check_unpacks_as_integer("uint64",  (uint64_t{1} << 63) + 5);
   check_unpacks_as_integer("int128",  fc::int128{6});
   check_unpacks_as_integer("int128",  int128_2_64 + 5);
   check_unpacks_as_integer("int128",  -int128_2_64);
   check_unpacks_as_integer("int128",  static_cast<fc::int128>(uint128_max >> 1));
   check_unpacks_as_integer("int128",  static_cast<fc::int128>(~(uint128_max >> 1)));
   check_unpacks_as_integer("uint128", fc::uint128{6});
   check_unpacks_as_integer("uint128", uint128_2_64 + 5);
   check_unpacks_as_integer("uint128", uint128_max);

   // One past either end.
   const std::string out_of_range = "out of range";
   check_rejected("int8",    {-129}, out_of_range);
   check_rejected("int8",    {128}, out_of_range);
   check_rejected("int16",   {-32769}, out_of_range);
   check_rejected("int16",   {32768}, out_of_range);
   check_rejected("int32",   {int64_t{std::numeric_limits<int32_t>::min()} - 1}, out_of_range);
   check_rejected("int32",   {int64_t{std::numeric_limits<int32_t>::max()} + 1}, out_of_range);
   check_rejected("uint8",   {-1}, out_of_range);
   check_rejected("uint8",   {256}, out_of_range);
   check_rejected("uint16",  {-1}, out_of_range);
   check_rejected("uint16",  {65536}, out_of_range);
   check_rejected("uint32",  {-1}, out_of_range);
   check_rejected("uint32",  {int64_t{std::numeric_limits<uint32_t>::max()} + 1}, out_of_range);
   check_rejected("uint64",  {-1}, out_of_range);
   check_rejected("uint128", {-1}, out_of_range);
   check_rejected("uint128", {int64_min}, out_of_range);

   // Nothing else is an integer type, whether or not the enum has members: not other widths or spellings, and not the
   // other built-in numeric types.
   for( const std::string type : {"int", "uint", "int0", "int7", "int08", "int65", "int256", "uint1", "uint512",
                                  "int8_t", "intx", "varint32", "varuint32", "varint_int64", "varint_uint64", "bool",
                                  "float64"} ) {
      check_rejected(type, {}, "invalid underlying type");
      check_rejected(type, {0}, "invalid underlying type");
   }
}

BOOST_AUTO_TEST_CASE(int128_type_ranges)
{
   using sysio::testing::fc_exception_message_contains;
   const std::string uint128_max = "340282366920938463463374607431768211455";
   const std::string int128_max  = "170141183460469231731687303715884105727";
   const std::string int128_min  = "-170141183460469231731687303715884105728";
   const auto quoted = [](const std::string& text) { return "\"" + text + "\""; };

   // An ABI whose only definition is struct "s" with the one field "v" of `type`.
   const auto serializer = [](const std::string& type) {
      const std::string abi = R"({"version": "sysio::abi/1.1", "structs": [{"name": "s", "base": "", "fields": )"
                              R"([{"name": "v", "type": ")" + type + R"("}]}]})";
      return abi_serializer(fc::json::from_string(abi).as<abi_def>(), yield_fn());
   };
   const auto pack = [&](const std::string& type, const fc::variant& value) {
      return serializer(type).variant_to_binary("s", fc::mutable_variant_object()("v", value), yield_fn());
   };

   // The JSON value packs as `type` and unpacks as the number `expected`.
   const auto check_accepted = [&](const std::string& type, const std::string& json, const std::string& expected) {
      BOOST_TEST_CONTEXT(type << " from " << json) {
         try {
            const auto packed = pack(type, fc::json::from_string(json));
            BOOST_TEST(serializer(type).binary_to_variant("s", packed, yield_fn())["v"].as_string() == expected);
         } catch( const fc::exception& e ) {
            BOOST_ERROR(e.top_message());
         }
      }
   };
   const auto check_out_of_range = [&](const std::string& type, const fc::variant& value) {
      BOOST_TEST_CONTEXT(type << " from " << value.as_string()) {
         BOOST_CHECK_EXCEPTION(pack(type, value), fc::parse_error_exception,
                               fc_exception_message_contains(" is out of range for " + type + "_t ["));
      }
   };

   check_accepted("uint128", "0", "0");
   check_accepted("uint128", "18446744073709551615", "18446744073709551615");
   check_accepted("uint128", quoted(uint128_max), uint128_max);
   check_accepted("uint128", quoted("0xffffffffffffffffffffffffffffffff"), uint128_max);
   check_accepted("int128",  "0", "0");
   check_accepted("int128",  "-9223372036854775808", "-9223372036854775808");
   check_accepted("int128",  "18446744073709551615", "18446744073709551615");
   check_accepted("int128",  quoted(int128_max), int128_max);
   check_accepted("int128",  quoted(int128_min), int128_min);
   check_accepted("int128",  quoted("-0"), "0");
   // Hex without a sign is the bit pattern of the value.
   check_accepted("int128",  quoted("0xFFFFFFFFFFFFFFFFFFFFFFFFFFFFFF80"), "-128");

   // A negative number is no uint128.
   check_out_of_range("uint128", fc::json::from_string("-1"));
   check_out_of_range("uint128", fc::json::from_string("-9223372036854775808"));
   BOOST_CHECK_THROW(pack("uint128", fc::variant("-1")), fc::exception);
   BOOST_CHECK_THROW(pack("uint128", fc::variant("+1")), fc::exception);
   BOOST_CHECK_THROW(pack("int128", fc::variant("+1")), fc::exception);

   // One past either end, and one digit more than fits.
   check_out_of_range("uint128", fc::variant("340282366920938463463374607431768211456"));
   check_out_of_range("uint128", fc::variant(uint128_max + "0"));
   check_out_of_range("uint128", fc::variant("0x100000000000000000000000000000000"));
   check_out_of_range("int128",  fc::variant("170141183460469231731687303715884105728"));
   check_out_of_range("int128",  fc::variant("-170141183460469231731687303715884105729"));
   check_out_of_range("int128",  fc::variant(int128_max + "0"));
   check_out_of_range("int128",  fc::variant(int128_min + "0"));
   check_out_of_range("int128",  fc::variant("0x100000000000000000000000000000000"));
   // A uint128 above the int128 maximum, as a string and as the variant an in-process caller holds.
   check_out_of_range("int128",  fc::variant(uint128_max));
   check_out_of_range("int128",  fc::variant(~fc::uint128{0}));
   check_out_of_range("int128",  fc::variant((fc::uint128{1} << 127)));
}

// ===================== Protobuf ABI Serialization Tests =====================

// A minimal ABI 1.3 with protobuf_types and protobuf-typed actions
static const char* pb_test_abi = R"=====(
{
   "version": "sysio::abi/1.3",
   "types": [],
   "structs": [],
   "actions": [
      { "name": "hiproto", "type": "protobuf::test.ActData", "ricardian_contract": "" },
      { "name": "pbaction", "type": "protobuf::test.ActData", "ricardian_contract": "" }
   ],
   "tables": [],
   "ricardian_clauses": [],
   "variants": [],
   "action_results": [
      { "name": "hiproto", "result_type": "protobuf::test.ActResult" }
   ],
   "protobuf_types": {
      "file": [
         {
            "name": "test.proto",
            "package": "test",
            "messageType": [
               {
                  "name": "ActData",
                  "field": [
                     { "name": "id", "number": 1, "label": "LABEL_OPTIONAL", "type": "TYPE_INT32" },
                     { "name": "type", "number": 2, "label": "LABEL_OPTIONAL", "type": "TYPE_INT32" },
                     { "name": "note", "number": 3, "label": "LABEL_OPTIONAL", "type": "TYPE_STRING" }
                  ]
               },
               {
                  "name": "ActResult",
                  "field": [
                     { "name": "value", "number": 1, "label": "LABEL_OPTIONAL", "type": "TYPE_INT32" },
                     { "name": "str_value", "number": 2, "label": "LABEL_OPTIONAL", "type": "TYPE_STRING" }
                  ]
               }
            ],
            "syntax": "proto3"
         }
      ]
   }
}
)=====";

// A non-protobuf ABI 1.2
static const char* non_pb_test_abi = R"=====(
{
   "version": "sysio::abi/1.2",
   "types": [],
   "structs": [
      {
         "name": "transfer",
         "base": "",
         "fields": [
            { "name": "from", "type": "name" },
            { "name": "to", "type": "name" },
            { "name": "amount", "type": "uint64" }
         ]
      }
   ],
   "actions": [
      { "name": "transfer", "type": "transfer", "ricardian_contract": "" }
   ],
   "tables": [],
   "ricardian_clauses": [],
   "variants": [],
   "action_results": []
}
)=====";

BOOST_AUTO_TEST_CASE(protobuf_abi_version_13_loads)
{ try {
   auto abi = fc::json::from_string(pb_test_abi).as<abi_def>();
   BOOST_TEST( abi.version == "sysio::abi/1.3" );
   BOOST_TEST( !abi.protobuf_types.value.empty() );

   abi_serializer abis(std::move(abi), yield_fn());
   BOOST_TEST( abis.is_type("protobuf::test.ActData", yield_fn()) );
   BOOST_TEST( abis.is_type("protobuf::test.ActResult", yield_fn()) );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(protobuf_abi_version_12_no_protobuf_types)
{ try {
   auto abi = fc::json::from_string(non_pb_test_abi).as<abi_def>();
   BOOST_TEST( abi.version == "sysio::abi/1.2" );
   BOOST_TEST( abi.protobuf_types.value.empty() );

   abi_serializer abis(std::move(abi), yield_fn());
   BOOST_TEST( !abis.is_type("protobuf::test.ActData", yield_fn()) );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(protobuf_variant_to_binary_and_back)
{ try {
   auto abi = fc::json::from_string(pb_test_abi).as<abi_def>();
   abi_serializer abis(std::move(abi), yield_fn());

   // Serialize a protobuf message: JSON → binary
   auto var = fc::json::from_string(R"({"id": 42, "type": 7, "note": "hello"})");
   auto bytes = abis.variant_to_binary("protobuf::test.ActData", var, yield_fn());
   BOOST_TEST( bytes.size() > 0 );

   // Deserialize: binary → JSON
   auto var2 = abis.binary_to_variant("protobuf::test.ActData", bytes, yield_fn());
   BOOST_TEST( var2.is_object() );
   BOOST_TEST( var2["id"].as_int64() == 42 );
   BOOST_TEST( var2["type"].as_int64() == 7 );
   BOOST_TEST( var2["note"].as_string() == "hello" );

   // Round-trip: the re-serialized bytes should match
   auto bytes2 = abis.variant_to_binary("protobuf::test.ActData", var2, yield_fn());
   BOOST_TEST( fc::to_hex(bytes) == fc::to_hex(bytes2) );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(protobuf_action_struct_serialization)
{ try {
   auto abi = fc::json::from_string(pb_test_abi).as<abi_def>();
   abi_serializer abis(std::move(abi), yield_fn());

   // With flattened ABI, action type points directly to protobuf type.
   // Resolve the action type and serialize using flat JSON (no wrapper struct).
   auto action_type = abis.get_action_type("hiproto"_n);
   BOOST_TEST( action_type == "protobuf::test.ActData" );

   auto action_data = fc::json::from_string(R"({"id": 1, "type": 2, "note": "test"})");
   auto bytes = abis.variant_to_binary(action_type, action_data, yield_fn());
   BOOST_TEST( bytes.size() > 0 );

   auto var2 = abis.binary_to_variant(action_type, bytes, yield_fn());
   BOOST_TEST( var2.is_object() );
   BOOST_TEST( var2["id"].as_int64() == 1 );
   BOOST_TEST( var2["type"].as_int64() == 2 );
   BOOST_TEST( var2["note"].as_string() == "test" );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(protobuf_action_result_type)
{ try {
   auto abi = fc::json::from_string(pb_test_abi).as<abi_def>();
   abi_serializer abis(std::move(abi), yield_fn());

   // Verify action result type resolution
   auto result_type = abis.get_action_result_type("hiproto"_n);
   BOOST_TEST( result_type == "protobuf::test.ActResult" );

   // Serialize/deserialize the result type
   auto var = fc::json::from_string(R"({"value": 42, "str_value": "success"})");
   auto bytes = abis.variant_to_binary("protobuf::test.ActResult", var, yield_fn());
   auto var2 = abis.binary_to_variant("protobuf::test.ActResult", bytes, yield_fn());
   BOOST_TEST( var2["value"].as_int64() == 42 );
   BOOST_TEST( var2["str_value"].as_string() == "success" );
} FC_LOG_AND_RETHROW() }

// Protobuf values stream through the same fc::variant the variant path builds: fc::json
// formats doubles and escapes strings differently from protobuf's own JSON printer.
BOOST_AUTO_TEST_CASE(protobuf_stream_matches_variant)
{ try {
   static const char* mixed_abi = R"=====(
   {
      "version": "sysio::abi/1.3",
      "types": [], "structs": [], "actions": [], "tables": [],
      "ricardian_clauses": [], "variants": [], "action_results": [],
      "protobuf_types": {
         "file": [{
            "name": "mixed.proto",
            "package": "test",
            "messageType": [{
               "name": "Mixed",
               "field": [
                  { "name": "ratio", "number": 1, "label": "LABEL_OPTIONAL", "type": "TYPE_DOUBLE" },
                  { "name": "big", "number": 2, "label": "LABEL_OPTIONAL", "type": "TYPE_INT64" },
                  { "name": "note", "number": 3, "label": "LABEL_OPTIONAL", "type": "TYPE_STRING" }
               ]
            }],
            "syntax": "proto3"
         }]
      }
   }
   )=====";
   constexpr auto mixed_type = "protobuf::test.Mixed";

   abi_serializer abis(fc::json::from_string(mixed_abi).as<abi_def>(), yield_fn());
   const auto input = fc::json::from_string(R"({"ratio": 1.5, "big": "9007199254740993", "note": "<a & b> \"q\" é"})");
   const auto packed = abis.variant_to_binary(mixed_type, input, yield_fn());
   const std::string variant_json =
      fc::json::to_string(abis.binary_to_variant(mixed_type, packed, yield_fn()), get_deadline());

   verify_stream_matches_variant(abis, mixed_type, packed, variant_json);
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(protobuf_abi_json_roundtrip)
{ try {
   // Parse ABI from JSON, convert back to JSON, verify protobuf_types survives
   auto abi = fc::json::from_string(pb_test_abi).as<abi_def>();
   fc::variant abi_var;
   fc::to_variant(abi, abi_var);
   auto json_str = fc::json::to_string(abi_var, get_deadline());

   // protobuf_types should be a JSON object in output, not a string
   BOOST_TEST( json_str.find("\"protobuf_types\"") != std::string::npos );
   BOOST_TEST( json_str.find("\"messageType\"") != std::string::npos );
   BOOST_TEST( json_str.find("ActData") != std::string::npos );

   // Parse it back and verify it still works
   auto abi2 = fc::json::from_string(json_str).as<abi_def>();
   abi_serializer abis2(std::move(abi2), yield_fn());
   BOOST_TEST( abis2.is_type("protobuf::test.ActData", yield_fn()) );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(protobuf_abi_binary_roundtrip)
{ try {
   // Test binary pack/unpack of abi_def with protobuf_types
   auto abi = fc::json::from_string(pb_test_abi).as<abi_def>();
   auto packed = fc::raw::pack(abi);
   auto abi2 = fc::raw::unpack<abi_def>(packed);

   BOOST_TEST( abi2.version == "sysio::abi/1.3" );
   BOOST_TEST( !abi2.protobuf_types.value.empty() );

   // Verify the unpacked ABI still works for protobuf serialization
   abi_serializer abis(std::move(abi2), yield_fn());
   BOOST_TEST( abis.is_type("protobuf::test.ActData", yield_fn()) );

   auto var = fc::json::from_string(R"({"id": 99, "type": 0, "note": "packed"})");
   auto bytes = abis.variant_to_binary("protobuf::test.ActData", var, yield_fn());
   auto var2 = abis.binary_to_variant("protobuf::test.ActData", bytes, yield_fn());
   BOOST_TEST( var2["id"].as_int64() == 99 );
   BOOST_TEST( var2["note"].as_string() == "packed" );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(protobuf_empty_message)
{ try {
   auto abi = fc::json::from_string(pb_test_abi).as<abi_def>();
   abi_serializer abis(std::move(abi), yield_fn());

   // Empty/default message should serialize and deserialize
   auto var = fc::json::from_string(R"({})");
   auto bytes = abis.variant_to_binary("protobuf::test.ActData", var, yield_fn());
   auto var2 = abis.binary_to_variant("protobuf::test.ActData", bytes, yield_fn());
   BOOST_TEST( var2.is_object() );
} FC_LOG_AND_RETHROW() }

// ABI with a wrapper struct mixing protobuf and regular fields (multi-parameter action)
static const char* pb_mixed_test_abi = R"=====(
{
   "version": "sysio::abi/1.3",
   "types": [],
   "structs": [
      {
         "name": "process",
         "base": "",
         "fields": [
            { "name": "request", "type": "protobuf::test.ActData" },
            { "name": "authorized_by", "type": "name" },
            { "name": "memo", "type": "string" }
         ]
      }
   ],
   "actions": [
      { "name": "process", "type": "process", "ricardian_contract": "" }
   ],
   "tables": [],
   "ricardian_clauses": [],
   "variants": [],
   "action_results": [],
   "protobuf_types": {
      "file": [
         {
            "name": "test.proto",
            "package": "test",
            "messageType": [
               {
                  "name": "ActData",
                  "field": [
                     { "name": "id", "number": 1, "label": "LABEL_OPTIONAL", "type": "TYPE_INT32" },
                     { "name": "type", "number": 2, "label": "LABEL_OPTIONAL", "type": "TYPE_INT32" },
                     { "name": "note", "number": 3, "label": "LABEL_OPTIONAL", "type": "TYPE_STRING" }
                  ]
               }
            ],
            "syntax": "proto3"
         }
      ]
   }
}
)=====";

BOOST_AUTO_TEST_CASE(protobuf_mixed_struct_serialization)
{ try {
   auto abi = fc::json::from_string(pb_mixed_test_abi).as<abi_def>();
   abi_serializer abis(std::move(abi), yield_fn());

   // Serialize a wrapper struct with protobuf + regular fields
   auto action_data = fc::json::from_string(
      R"({"request": {"id": 10, "type": 3, "note": "mixed"}, "authorized_by": "alice", "memo": "test memo"})");
   auto bytes = abis.variant_to_binary("process", action_data, yield_fn());
   BOOST_TEST( bytes.size() > 0 );

   // Deserialize and verify all fields survived round-trip
   auto var2 = abis.binary_to_variant("process", bytes, yield_fn());
   BOOST_TEST( var2.is_object() );
   BOOST_TEST( var2["request"]["id"].as_int64() == 10 );
   BOOST_TEST( var2["request"]["type"].as_int64() == 3 );
   BOOST_TEST( var2["request"]["note"].as_string() == "mixed" );
   BOOST_TEST( var2["authorized_by"].as_string() == "alice" );
   BOOST_TEST( var2["memo"].as_string() == "test memo" );

   // Re-serialize and verify bytes match
   auto bytes2 = abis.variant_to_binary("process", var2, yield_fn());
   BOOST_TEST( fc::to_hex(bytes) == fc::to_hex(bytes2) );
} FC_LOG_AND_RETHROW() }

// ABI with nested messages and repeated fields
static const char* pb_nested_test_abi = R"=====(
{
   "version": "sysio::abi/1.3",
   "types": [],
   "structs": [],
   "actions": [
      { "name": "nested", "type": "protobuf::test.Outer", "ricardian_contract": "" },
      { "name": "withlist", "type": "protobuf::test.WithList", "ricardian_contract": "" }
   ],
   "tables": [],
   "ricardian_clauses": [],
   "variants": [],
   "action_results": [],
   "protobuf_types": {
      "file": [
         {
            "name": "test.proto",
            "package": "test",
            "messageType": [
               {
                  "name": "Inner",
                  "field": [
                     { "name": "value", "number": 1, "label": "LABEL_OPTIONAL", "type": "TYPE_INT32" },
                     { "name": "tag", "number": 2, "label": "LABEL_OPTIONAL", "type": "TYPE_STRING" }
                  ]
               },
               {
                  "name": "Outer",
                  "field": [
                     { "name": "id", "number": 1, "label": "LABEL_OPTIONAL", "type": "TYPE_INT32" },
                     { "name": "child", "number": 2, "label": "LABEL_OPTIONAL", "type": "TYPE_MESSAGE", "typeName": ".test.Inner" },
                     { "name": "label", "number": 3, "label": "LABEL_OPTIONAL", "type": "TYPE_STRING" }
                  ]
               },
               {
                  "name": "WithList",
                  "field": [
                     { "name": "name", "number": 1, "label": "LABEL_OPTIONAL", "type": "TYPE_STRING" },
                     { "name": "scores", "number": 2, "label": "LABEL_REPEATED", "type": "TYPE_INT32", "options": { "packed": true } },
                     { "name": "tags", "number": 3, "label": "LABEL_REPEATED", "type": "TYPE_STRING" }
                  ]
               }
            ],
            "syntax": "proto3"
         }
      ]
   }
}
)=====";

BOOST_AUTO_TEST_CASE(protobuf_nested_message)
{ try {
   auto abi = fc::json::from_string(pb_nested_test_abi).as<abi_def>();
   abi_serializer abis(std::move(abi), yield_fn());

   // Nested message: Outer contains Inner as a sub-message field
   auto var = fc::json::from_string(
      R"({"id": 5, "child": {"value": 42, "tag": "inner_tag"}, "label": "outer_label"})");
   auto bytes = abis.variant_to_binary("protobuf::test.Outer", var, yield_fn());
   BOOST_TEST( bytes.size() > 0 );

   auto var2 = abis.binary_to_variant("protobuf::test.Outer", bytes, yield_fn());
   BOOST_TEST( var2["id"].as_int64() == 5 );
   BOOST_TEST( var2["child"].is_object() );
   BOOST_TEST( var2["child"]["value"].as_int64() == 42 );
   BOOST_TEST( var2["child"]["tag"].as_string() == "inner_tag" );
   BOOST_TEST( var2["label"].as_string() == "outer_label" );

   // Round-trip bytes should match
   auto bytes2 = abis.variant_to_binary("protobuf::test.Outer", var2, yield_fn());
   BOOST_TEST( fc::to_hex(bytes) == fc::to_hex(bytes2) );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(protobuf_repeated_fields)
{ try {
   auto abi = fc::json::from_string(pb_nested_test_abi).as<abi_def>();
   abi_serializer abis(std::move(abi), yield_fn());

   // Repeated fields: packed int32 array and string array
   auto var = fc::json::from_string(
      R"({"name": "player1", "scores": [100, 200, 300], "tags": ["fast", "strong"]})");
   auto bytes = abis.variant_to_binary("protobuf::test.WithList", var, yield_fn());
   BOOST_TEST( bytes.size() > 0 );

   auto var2 = abis.binary_to_variant("protobuf::test.WithList", bytes, yield_fn());
   BOOST_TEST( var2["name"].as_string() == "player1" );

   auto scores = var2["scores"].get_array();
   BOOST_TEST( scores.size() == 3 );
   BOOST_TEST( scores[0].as_int64() == 100 );
   BOOST_TEST( scores[1].as_int64() == 200 );
   BOOST_TEST( scores[2].as_int64() == 300 );

   auto tags = var2["tags"].get_array();
   BOOST_TEST( tags.size() == 2 );
   BOOST_TEST( tags[0].as_string() == "fast" );
   BOOST_TEST( tags[1].as_string() == "strong" );

   // Round-trip
   auto bytes2 = abis.variant_to_binary("protobuf::test.WithList", var2, yield_fn());
   BOOST_TEST( fc::to_hex(bytes) == fc::to_hex(bytes2) );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(protobuf_known_bytes_format)
{ try {
   auto abi = fc::json::from_string(pb_test_abi).as<abi_def>();
   abi_serializer abis(std::move(abi), yield_fn());

   // Verify serialization matches CDT's zpp_bits size_varint format exactly.
   // ActData{id=1, type=2, note="hello"} should produce:
   //   0c          outer varint: 12 bytes follow (inner len + pb bytes)
   //   0b          inner varint: 11 bytes of protobuf data
   //   08 01       field 1 (id) varint = 1
   //   10 02       field 2 (type) varint = 2
   //   1a 05 68656c6c6f   field 3 (note) length-delimited "hello"
   const std::string expected_hex = "0c0b080110021a0568656c6c6f";

   auto var = fc::json::from_string(R"({"id": 1, "type": 2, "note": "hello"})");
   auto bytes = abis.variant_to_binary("protobuf::test.ActData", var, yield_fn());
   BOOST_TEST( fc::to_hex(bytes) == expected_hex );

   // Also verify deserialization of these known bytes
   auto var2 = abis.binary_to_variant("protobuf::test.ActData", bytes, yield_fn());
   BOOST_TEST( var2["id"].as_int64() == 1 );
   BOOST_TEST( var2["type"].as_int64() == 2 );
   BOOST_TEST( var2["note"].as_string() == "hello" );
} FC_LOG_AND_RETHROW() }

// Test table_def with table_id and secondary_indexes
BOOST_AUTO_TEST_CASE(abi_table_def_secondary_indexes) { try {
   // Build an ABI with a table that has table_id and secondary_indexes
   const char* abi_json = R"({
      "version": "sysio::abi/1.2",
      "structs": [
         {"name": "user", "base": "", "fields": [
            {"name": "id", "type": "uint64"},
            {"name": "owner", "type": "name"},
            {"name": "balance", "type": "uint64"}
         ]}
      ],
      "actions": [],
      "tables": [{
         "name": "users",
         "index_type": "i64",
         "key_names": ["scope", "primary_key"],
         "key_types": ["name", "uint64"],
         "type": "user",
         "table_id": 12345,
         "secondary_indexes": [
            {"name": "byowner", "key_type": "name", "table_id": 23456},
            {"name": "bybal", "key_type": "uint64", "table_id": 34567}
         ]
      }]
   })";

   auto abi_var = fc::json::from_string(abi_json);
   auto abi = abi_var.as<abi_def>();

   // Verify table_def fields
   BOOST_REQUIRE_EQUAL(abi.tables.size(), 1u);
   BOOST_CHECK_EQUAL(abi.tables[0].name, "users");
   BOOST_CHECK_EQUAL(abi.tables[0].table_id, 12345u);

   // Verify secondary_indexes
   BOOST_REQUIRE_EQUAL(abi.tables[0].secondary_indexes.size(), 2u);
   BOOST_CHECK_EQUAL(abi.tables[0].secondary_indexes[0].name, "byowner");
   BOOST_CHECK_EQUAL(abi.tables[0].secondary_indexes[0].key_type, "name");
   BOOST_CHECK_EQUAL(abi.tables[0].secondary_indexes[0].table_id, 23456u);
   BOOST_CHECK_EQUAL(abi.tables[0].secondary_indexes[1].name, "bybal");
   BOOST_CHECK_EQUAL(abi.tables[0].secondary_indexes[1].key_type, "uint64");
   BOOST_CHECK_EQUAL(abi.tables[0].secondary_indexes[1].table_id, 34567u);

   // Verify JSON round-trip
   auto json_out = fc::json::to_string(fc::variant(abi), fc::time_point::maximum());
   auto abi_rt = fc::json::from_string(json_out).as<abi_def>();
   BOOST_CHECK_EQUAL(abi_rt.tables[0].table_id, 12345u);
   BOOST_REQUIRE_EQUAL(abi_rt.tables[0].secondary_indexes.size(), 2u);
   BOOST_CHECK_EQUAL(abi_rt.tables[0].secondary_indexes[0].name, "byowner");
   BOOST_CHECK_EQUAL(abi_rt.tables[0].secondary_indexes[0].table_id, 23456u);
   BOOST_CHECK_EQUAL(abi_rt.tables[0].secondary_indexes[1].name, "bybal");
   BOOST_CHECK_EQUAL(abi_rt.tables[0].secondary_indexes[1].table_id, 34567u);

   // Verify backward compat: ABI without secondary_indexes still deserializes
   const char* abi_no_sec = R"({
      "version": "sysio::abi/1.2",
      "structs": [],
      "actions": [],
      "tables": [{
         "name": "accounts",
         "index_type": "i64",
         "key_names": [],
         "key_types": [],
         "type": "account"
      }]
   })";
   auto abi2 = fc::json::from_string(abi_no_sec).as<abi_def>();
   BOOST_CHECK_EQUAL(abi2.tables[0].table_id, 0u);
   BOOST_CHECK(abi2.tables[0].secondary_indexes.empty());

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE(abi_serializer_long_table_name) { try {
   // Verify abi_serializer::get_table_type works with table names longer than 13 characters
   // (which cannot be represented as sysio::name)
   const char* abi_json = R"({
      "version": "sysio::abi/1.2",
      "structs": [
         {"name": "geo_record", "base": "", "fields": [
            {"name": "latitude", "type": "float64"},
            {"name": "longitude", "type": "float64"}
         ]}
      ],
      "actions": [],
      "tables": [{
         "name": "geolocation_records",
         "index_type": "i64",
         "key_names": ["id"],
         "key_types": ["uint64"],
         "type": "geo_record",
         "table_id": 42000
      }]
   })";

   auto abi = fc::json::from_string(abi_json).as<abi_def>();

   abi_serializer abis;
   abis.set_abi(abi, abi_serializer::create_yield_function(fc::microseconds(1000000)));

   // Long name lookup works
   auto type = abis.get_table_type("geolocation_records");
   BOOST_CHECK_EQUAL(type, "geo_record");

   // Short name lookup still works
   auto type2 = abis.get_table_type("accounts");
   BOOST_CHECK(type2.empty()); // not in this ABI

   // Verify table_def round-trips with long name
   BOOST_CHECK_EQUAL(abi.tables[0].name, "geolocation_records");
   BOOST_CHECK_EQUAL(abi.tables[0].table_id, 42000u);

} FC_LOG_AND_RETHROW() }

/// ABI with an action whose data is an array of structs, so packing it yields once per element.
static const char* bulk_action_abi = R"=====(
{
   "version": "sysio::abi/1.0",
   "structs": [
      {"name": "item", "base": "", "fields": [{"name": "v", "type": "uint16"}]},
      {"name": "bulk", "base": "", "fields": [{"name": "items", "type": "item[]"}]}
   ],
   "actions": [{"name": "bulk", "type": "bulk", "ricardian_contract": ""}],
   "action_results": [{"name": "bulk", "result_type": "uint16"}]
}
)=====";

/// A transaction variant holding `action_count` bulk actions, each with `item_count` items in its data object.
static fc::variant bulk_transaction(uint32_t action_count, uint32_t item_count) {
   fc::variants items;
   for (uint32_t i = 0; i < item_count; ++i)
      items.emplace_back(fc::mutable_variant_object()("v", i));
   fc::variants actions;
   for (uint32_t i = 0; i < action_count; ++i)
      actions.emplace_back(fc::mutable_variant_object()
                              ("account", "bulkacct")
                              ("name", "bulk")
                              ("authorization", fc::variants{})
                              ("data", fc::mutable_variant_object()("items", items)));
   return fc::mutable_variant_object()("actions", std::move(actions));
}

/// Packing one action's data from JSON stops at the per-action time limit, as decoding it does. It throws rather
/// than return partial data.
BOOST_AUTO_TEST_CASE(action_data_to_binary_honors_per_action_limit)
{ try {
   const abi_def abi = fc::json::from_string(bulk_action_abi).as<abi_def>();
   constexpr uint32_t item_count = 10000;
   const fc::variant input = bulk_transaction(1, item_count);

   signed_transaction packed;
   abi_serializer::from_variant(input, packed, get_resolver(abi), fc::microseconds::maximum());
   BOOST_REQUIRE_EQUAL(packed.actions.size(), 1u);
   BOOST_CHECK_EQUAL(packed.actions[0].data.size(),
                     fc::raw::pack_size(fc::unsigned_int(item_count)) + item_count * sizeof(uint16_t));

   signed_transaction limited;
   BOOST_CHECK_THROW(abi_serializer::from_variant(input, limited, get_resolver(abi), fc::microseconds(1)),
                     abi_serialization_deadline_exception);
} FC_LOG_AND_RETHROW() }

/// A yield bounding the whole conversion, such as a request deadline, applies alongside the per-action limit.
BOOST_AUTO_TEST_CASE(from_variant_honors_request_deadline)
{ try {
   const abi_def     abi   = fc::json::from_string(bulk_action_abi).as<abi_def>();
   const fc::variant input = bulk_transaction(2, 1000);

   signed_transaction packed;
   abi_serializer::from_variant(input, packed, get_resolver(abi),
                                abi_serializer::create_yield_function(fc::microseconds::maximum()),
                                fc::microseconds::maximum());
   BOOST_CHECK_EQUAL(packed.actions.size(), 2u);

   signed_transaction expired;
   BOOST_CHECK_THROW(abi_serializer::from_variant(input, expired, get_resolver(abi),
                                                  abi_serializer::create_yield_function(fc::microseconds(0)),
                                                  fc::microseconds::maximum()),
                     abi_serialization_deadline_exception);

   signed_transaction per_action;
   BOOST_CHECK_THROW(abi_serializer::from_variant(input, per_action, get_resolver(abi),
                                                  abi_serializer::create_yield_function(fc::microseconds::maximum()),
                                                  fc::microseconds(1)),
                     abi_serialization_deadline_exception);
} FC_LOG_AND_RETHROW() }

/// ABI with one action, `store`, whose data is an id and a memo.
static const char* store_action_abi = R"=====(
{
   "version": "sysio::abi/1.0",
   "structs": [
      {"name": "store", "base": "", "fields": [{"name": "id", "type": "uint32"}, {"name": "memo", "type": "string"}]}
   ],
   "actions": [{"name": "store", "type": "store", "ricardian_contract": ""}]
}
)=====";

/// A `store` action variant for account `hello` with data `{id, memo}`.
static fc::variant store_action(uint32_t id, const std::string& memo) {
   return fc::mutable_variant_object()
      ("account", "hello")
      ("name", "store")
      ("authorization", fc::variants{fc::mutable_variant_object()("actor", "hello")("permission", "active")})
      ("data", fc::mutable_variant_object()("id", id)("memo", memo));
}

/// JSON action data packs to exactly its own bytes for every action of a transaction, in any order of sizes, and
/// variant_to_binary returns exactly the packed bytes.
BOOST_AUTO_TEST_CASE(action_data_from_variant_is_exact_size)
{ try {
   const abi_serializer abis(fc::json::from_string(store_action_abi).as<abi_def>(), yield_fn());
   const auto resolver = [&abis](const account_name&) -> std::optional<abi_serializer> { return abis; };

   constexpr uint32_t action_count = 64;
   constexpr uint32_t memo_stride  = 37; // varies memo sizes up and down across the actions
   constexpr uint32_t memo_period  = 200;
   const auto memo_of = [](uint32_t i) { return std::string((i * memo_stride) % memo_period, 'x'); };

   fc::variants actions;
   for (uint32_t i = 0; i < action_count; ++i)
      actions.emplace_back(store_action(i, memo_of(i)));
   const fc::variant trx_var = fc::mutable_variant_object()("actions", std::move(actions));

   signed_transaction trx;
   abi_serializer::from_variant(trx_var, trx, resolver, yield_fn());
   BOOST_REQUIRE_EQUAL(trx.actions.size(), action_count);
   for (uint32_t i = 0; i < action_count; ++i) {
      BOOST_TEST_CONTEXT("action " << i) {
         const bytes& data = trx.actions[i].data;
         BOOST_CHECK(data == fc::raw::pack(std::make_tuple(i, memo_of(i))));
         BOOST_TEST(data.capacity() == data.size());
      }
   }

   const bytes packed = abis.variant_to_binary("store", trx_var["actions"][size_t(1)]["data"], yield_fn());
   BOOST_CHECK(packed == fc::raw::pack(std::make_tuple(uint32_t{1}, memo_of(1))));
   BOOST_TEST(packed.capacity() == packed.size());
} FC_LOG_AND_RETHROW() }

/// Action data has no fixed size limit: an action that packs to more than 1 MiB converts exactly between smaller
/// actions, and variant_to_binary writes it into a caller's stream that fits it but not into one that does not.
BOOST_AUTO_TEST_CASE(action_data_larger_than_one_mib_converts)
{ try {
   const abi_serializer abis(fc::json::from_string(store_action_abi).as<abi_def>(), yield_fn());
   const auto resolver = [&abis](const account_name&) -> std::optional<abi_serializer> { return abis; };

   constexpr size_t               one_mib = 1024 * 1024;
   const std::vector<std::string> memos{"before", std::string(one_mib + 4096, 'x'), "after"};
   fc::variants actions;
   for (uint32_t i = 0; i < memos.size(); ++i)
      actions.emplace_back(store_action(i, memos[i]));
   const fc::variant trx_var = fc::mutable_variant_object()("actions", std::move(actions));

   signed_transaction trx;
   abi_serializer::from_variant(trx_var, trx, resolver, fc::microseconds::maximum());
   BOOST_REQUIRE_EQUAL(trx.actions.size(), memos.size());
   for (uint32_t i = 0; i < memos.size(); ++i) {
      BOOST_TEST_CONTEXT("action " << i) {
         const bytes& data = trx.actions[i].data;
         BOOST_CHECK(data == fc::raw::pack(std::make_tuple(i, memos[i])));
         BOOST_TEST(data.capacity() == data.size());
      }
   }
   BOOST_TEST(trx.actions[1].data.size() > one_mib);

   const fc::variant& large  = trx_var["actions"][size_t(1)]["data"];
   const bytes        packed = abis.variant_to_binary("store", large, fc::microseconds::maximum());
   BOOST_CHECK(packed == trx.actions[1].data);
   BOOST_TEST(packed.capacity() == packed.size());

   bytes                 fits(packed.size());
   fc::datastream<char*> fits_ds(fits.data(), fits.size());
   abis.variant_to_binary("store", large, fits_ds, fc::microseconds::maximum());
   BOOST_TEST(fits_ds.tellp() == packed.size());
   BOOST_CHECK(fits == packed);

   bytes                 too_small(packed.size() - 1);
   fc::datastream<char*> too_small_ds(too_small.data(), too_small.size());
   BOOST_CHECK_THROW(abis.variant_to_binary("store", large, too_small_ds, fc::microseconds::maximum()),
                     fc::out_of_range_exception);
} FC_LOG_AND_RETHROW() }

/// Packing can write far more than its JSON: an absent optional field packs a one-byte flag, so `{}` for a struct
/// with many optional fields packs to that many bytes. The per-action limit and the request deadline stop such a
/// conversion.
BOOST_AUTO_TEST_CASE(action_data_expansion_stops_at_deadline)
{ try {
   constexpr uint32_t field_count = 128;
   constexpr uint32_t item_count  = 1024;
   abi_def abi;
   abi.version = "sysio::abi/1.0";
   std::vector<field_def> fields;
   for (uint32_t i = 0; i < field_count; ++i)
      fields.push_back(field_def{"f" + std::to_string(i), "uint8?"});
   abi.structs.emplace_back("opts", "", std::move(fields));
   abi.structs.emplace_back("wide", "", std::vector<field_def>{{"items", "opts[]"}});
   abi.actions.emplace_back("wide"_n, "wide", "");
   const abi_serializer abis(abi, yield_fn());
   const auto resolver = [&abis](const account_name&) -> std::optional<abi_serializer> { return abis; };

   const fc::variant data =
      fc::mutable_variant_object()("items", fc::variants(item_count, fc::variant(fc::variant_object())));
   const fc::variant trx_var = fc::mutable_variant_object()("actions", fc::variants{fc::mutable_variant_object()
      ("account", "hello")("name", "wide")("authorization", fc::variants{})("data", data)});

   signed_transaction trx;
   abi_serializer::from_variant(trx_var, trx, resolver, fc::microseconds::maximum());
   BOOST_REQUIRE_EQUAL(trx.actions.size(), 1u);
   const bytes& packed = trx.actions[0].data;
   BOOST_CHECK_EQUAL(packed.size(),
                     fc::raw::pack_size(fc::unsigned_int(item_count)) + size_t(field_count) * item_count);
   BOOST_TEST(packed.size() > 10 * fc::json::to_string(data, fc::time_point::maximum()).size());

   signed_transaction per_action;
   BOOST_CHECK_THROW(abi_serializer::from_variant(trx_var, per_action, resolver, fc::microseconds(1)),
                     abi_serialization_deadline_exception);
   signed_transaction request;
   BOOST_CHECK_THROW(abi_serializer::from_variant(trx_var, request, resolver,
                                                  abi_serializer::create_yield_function(fc::microseconds(1)),
                                                  fc::microseconds::maximum()),
                     abi_serialization_deadline_exception);
} FC_LOG_AND_RETHROW() }

/// ABI with two actions: `sigs`, whose data is an array of signatures, and `blob`, whose data is one `bytes` field.
static const char* built_in_payload_abi = R"=====(
{
   "version": "sysio::abi/1.0",
   "structs": [
      {"name": "sigs", "base": "", "fields": [{"name": "sigs", "type": "signature[]"}]},
      {"name": "blob", "base": "", "fields": [{"name": "b", "type": "bytes"}]}
   ],
   "actions": [
      {"name": "sigs", "type": "sigs", "ricardian_contract": ""},
      {"name": "blob", "type": "blob", "ricardian_contract": ""}
   ]
}
)=====";

/// A transaction variant with one action of account `hello` named `name` whose data is `data`.
static fc::variant single_action_transaction(std::string_view name, const fc::variant& data) {
   return fc::mutable_variant_object()("actions", fc::variants{fc::mutable_variant_object()
      ("account", "hello")("name", name)("authorization", fc::variants{})("data", data)});
}

/// Packing a built-in array yields every few elements, so the per-action limit and the request deadline stop packing
/// a long `signature[]` instead of finishing it past both.
BOOST_AUTO_TEST_CASE(built_in_array_packing_honors_deadline)
{ try {
   constexpr size_t signature_count = 10000;
   constexpr auto   tight_limit     = fc::milliseconds(1);

   const abi_serializer abis(fc::json::from_string(built_in_payload_abi).as<abi_def>(), yield_fn());
   const auto resolver = [&abis](const account_name&) -> std::optional<abi_serializer> { return abis; };
   const fc::crypto::private_key key = fc::crypto::private_key::generate();
   const std::vector<signature_type> sigs(signature_count, key.sign(fc::sha256::hash(std::string("data"))));
   const fc::variant trx_var = single_action_transaction("sigs", fc::mutable_variant_object()("sigs", sigs));

   signed_transaction unlimited;
   abi_serializer::from_variant(trx_var, unlimited, resolver, fc::microseconds::maximum());
   BOOST_REQUIRE_EQUAL(unlimited.actions.size(), 1u);
   BOOST_CHECK(unlimited.actions[0].data == fc::raw::pack(sigs));

   signed_transaction per_action;
   BOOST_CHECK_THROW(abi_serializer::from_variant(trx_var, per_action, resolver, tight_limit),
                     abi_serialization_deadline_exception);
   signed_transaction request;
   BOOST_CHECK_THROW(abi_serializer::from_variant(trx_var, request, resolver,
                                                  abi_serializer::create_yield_function(tight_limit),
                                                  fc::microseconds::maximum()),
                     abi_serialization_deadline_exception);
} FC_LOG_AND_RETHROW() }

/// Decoding a built-in array yields every few elements, so the per-action limit stops decoding a long `signature[]`
/// and the action's data stays hex.
BOOST_AUTO_TEST_CASE(built_in_array_decoding_honors_deadline)
{ try {
   constexpr size_t signature_count = 10000;
   constexpr auto   tight_limit     = fc::milliseconds(1);

   const abi_serializer abis(fc::json::from_string(built_in_payload_abi).as<abi_def>(), yield_fn());
   const auto resolver = [&abis](const account_name&) -> std::optional<abi_serializer> { return abis; };
   const fc::crypto::private_key key = fc::crypto::private_key::generate();
   const std::vector<signature_type> sigs(signature_count, key.sign(fc::sha256::hash(std::string("data"))));

   signed_transaction trx;
   trx.actions.emplace_back(std::vector<permission_level>{}, "hello"_n, "sigs"_n, fc::raw::pack(sigs));
   fc::variant decoded;
   abi_serializer::to_variant(trx, decoded, resolver, fc::microseconds::maximum());
   BOOST_REQUIRE(decoded["actions"][size_t(0)]["data"].is_object());
   BOOST_CHECK_EQUAL(decoded["actions"][size_t(0)]["data"]["sigs"].get_array().size(), signature_count);

   fc::variant limited;
   abi_serializer::to_variant(trx, limited, resolver, tight_limit);
   BOOST_CHECK_EQUAL(limited["actions"][size_t(0)]["data"].as_string(), fc::to_hex(trx.actions[0].data));
   BOOST_CHECK_EQUAL(limited["actions"][size_t(0)]["hex_data"].as_string(), fc::to_hex(trx.actions[0].data));
} FC_LOG_AND_RETHROW() }

/// A conversion checks its deadline before accepting its result: one `bytes` field large enough to outlast the
/// per-action limit, converted without a yield inside it, is rejected when packed and left hex when decoded.
BOOST_AUTO_TEST_CASE(action_data_finished_past_limit_not_accepted)
{ try {
   constexpr size_t blob_size   = 4 * 1024 * 1024;
   constexpr char   blob_byte   = char(0xab);
   constexpr auto   tight_limit = fc::milliseconds(1);

   const abi_serializer abis(fc::json::from_string(built_in_payload_abi).as<abi_def>(), yield_fn());
   const auto resolver = [&abis](const account_name&) -> std::optional<abi_serializer> { return abis; };
   const bytes blob(blob_size, blob_byte);
   const fc::variant trx_var = single_action_transaction("blob", fc::mutable_variant_object()("b", fc::to_hex(blob)));

   signed_transaction unlimited;
   abi_serializer::from_variant(trx_var, unlimited, resolver, fc::microseconds::maximum());
   BOOST_REQUIRE_EQUAL(unlimited.actions.size(), 1u);
   BOOST_CHECK(unlimited.actions[0].data == fc::raw::pack(blob));
   signed_transaction limited_pack;
   BOOST_CHECK_THROW(abi_serializer::from_variant(trx_var, limited_pack, resolver, tight_limit),
                     abi_serialization_deadline_exception);

   fc::variant decoded;
   abi_serializer::to_variant(unlimited, decoded, resolver, fc::microseconds::maximum());
   BOOST_CHECK(decoded["actions"][size_t(0)]["data"].is_object());
   fc::variant limited_decode;
   abi_serializer::to_variant(unlimited, limited_decode, resolver, tight_limit);
   BOOST_CHECK_EQUAL(limited_decode["actions"][size_t(0)]["data"].as_string(),
                     fc::to_hex(unlimited.actions[0].data));
} FC_LOG_AND_RETHROW() }

/// Decoding action data stops at the conversion's action-data deadline: actions reached after it keep their data as
/// hex, as undecodable data does, and hex_data and return_value_hex_data stay present.
BOOST_AUTO_TEST_CASE(to_variant_leaves_hex_past_action_data_deadline)
{ try {
   const abi_def abi = fc::json::from_string(bulk_action_abi).as<abi_def>();
   constexpr uint32_t action_count = 3;
   signed_transaction trx;
   abi_serializer::from_variant(bulk_transaction(action_count, 2), trx, get_resolver(abi), fc::microseconds::maximum());
   BOOST_REQUIRE_EQUAL(trx.actions.size(), action_count);

   fc::variant decoded;
   abi_serializer::to_variant(trx, decoded, get_resolver(abi), fc::microseconds::maximum(), fc::time_point::maximum());
   fc::variant spent;
   abi_serializer::to_variant(trx, spent, get_resolver(abi), fc::microseconds::maximum(), fc::time_point::now());
   for (uint32_t i = 0; i < action_count; ++i) {
      const std::string hex = fc::to_hex(trx.actions[i].data);
      BOOST_CHECK(decoded["actions"][i]["data"].is_object());
      BOOST_CHECK_EQUAL(decoded["actions"][i]["hex_data"].as_string(), hex);
      BOOST_CHECK_EQUAL(spent["actions"][i]["data"].as_string(), hex);
      BOOST_CHECK_EQUAL(spent["actions"][i]["hex_data"].as_string(), hex);
   }

   action_trace at;
   at.act          = trx.actions[0];
   at.return_value = fc::raw::pack(uint16_t{7});
   fc::variant trace_decoded;
   abi_serializer::to_variant(at, trace_decoded, get_resolver(abi), fc::microseconds::maximum(),
                              fc::time_point::maximum());
   BOOST_CHECK_EQUAL(trace_decoded["return_value_data"].as_uint64(), 7u);
   BOOST_CHECK(trace_decoded["act"]["data"].is_object());
   fc::variant trace_spent;
   abi_serializer::to_variant(at, trace_spent, get_resolver(abi), fc::microseconds::maximum(), fc::time_point::now());
   BOOST_CHECK(!trace_spent.get_object().contains("return_value_data"));
   BOOST_CHECK_EQUAL(trace_spent["return_value_hex_data"].as_string(), fc::to_hex(at.return_value));
   BOOST_CHECK_EQUAL(trace_spent["act"]["data"].as_string(), fc::to_hex(at.act.data));
} FC_LOG_AND_RETHROW() }

/// A struct field takes the first occurrence of its key in the input object: later duplicates, unknown keys and key
/// order do not matter, and a field name a struct declares twice takes that value both times.
BOOST_AUTO_TEST_CASE(variant_to_binary_first_key_occurrence_wins)
{ try {
   abi_serializer abis(fc::json::from_string(R"=====(
   {
      "version": "sysio::abi/1.0",
      "structs": [
         {"name": "pair", "base": "", "fields": [{"name": "a", "type": "uint8"}, {"name": "b", "type": "uint8"}]},
         {"name": "twice", "base": "", "fields": [{"name": "a", "type": "uint8"}, {"name": "a", "type": "uint16"}]},
         {"name": "child", "base": "pair", "fields": [{"name": "c", "type": "uint8"}]},
         {"name": "maybe", "base": "", "fields": [{"name": "a", "type": "uint8?"}, {"name": "b", "type": "uint8"}]}
      ]
   }
   )=====").as<abi_def>(), yield_fn());

   const auto pack = [&](std::string_view type, std::string_view json) {
      return fc::to_hex(abis.variant_to_binary(type, fc::json::from_string(std::string(json)), yield_fn()));
   };
   BOOST_CHECK_EQUAL(pack("pair", R"({"a":1,"b":2,"a":3})"), "0102");
   BOOST_CHECK_EQUAL(pack("pair", R"({"junk":9,"b":2,"a":1,"b":7})"), "0102");
   BOOST_CHECK_EQUAL(pack("twice", R"({"a":5})"), "050500");
   BOOST_CHECK_EQUAL(pack("child", R"({"c":3,"b":2,"a":1,"a":7,"c":8})"), "010203");
   BOOST_CHECK_EQUAL(pack("maybe", R"({"b":4})"), "0004");
   BOOST_CHECK_EQUAL(pack("maybe", R"({"b":4,"a":6,"a":null})"), "010604");
   BOOST_CHECK_THROW(pack("pair", R"({"b":2,"junk":1})"), pack_exception);
} FC_LOG_AND_RETHROW() }

/// Packing a struct from an object costs time linear in the object's keys, not fields times keys: a wide struct
/// packs from an object led by many unknown keys well within a generous limit.
BOOST_AUTO_TEST_CASE(variant_to_binary_scales_with_object_keys)
{ try {
   constexpr uint32_t field_count   = 2000;
   constexpr uint32_t unknown_count = 50000;
   constexpr uint32_t byte_values   = 256;

   abi_def abi;
   abi.version = "sysio::abi/1.0";
   struct_def wide("wide", "", {});
   for (uint32_t i = 0; i < field_count; ++i)
      wide.fields.emplace_back("f" + std::to_string(i), "uint8");
   abi.structs.push_back(std::move(wide));
   abi_serializer abis(std::move(abi), yield_fn());

   fc::mutable_variant_object input;
   for (uint32_t i = 0; i < unknown_count; ++i)
      input("unknown" + std::to_string(i), 0);
   for (uint32_t i = field_count; i-- > 0;)
      input("f" + std::to_string(i), i % byte_values);

   bytes packed;
   BOOST_REQUIRE_NO_THROW(packed = abis.variant_to_binary("wide", fc::variant(std::move(input)),
                                                          abi_serializer::create_yield_function(fc::seconds(1))));
   BOOST_REQUIRE_EQUAL(packed.size(), field_count);
   for (uint32_t i = 0; i < field_count; ++i)
      BOOST_REQUIRE_EQUAL(static_cast<uint8_t>(packed[i]), i % byte_values);
} FC_LOG_AND_RETHROW() }

/// A key repeated in the input object visits the fields it names once: 5,000 fields named `a` pack from an object
/// repeating `"a"` 50,000 times well within a small budget, every field taking the first occurrence.
BOOST_AUTO_TEST_CASE(variant_to_binary_repeated_key_visits_fields_once)
{ try {
   constexpr uint32_t field_count      = 5000;
   constexpr uint32_t occurrence_count = 50000;
   constexpr char     first_value      = 1;
   constexpr auto     budget           = fc::milliseconds(200);

   abi_def abi;
   abi.version = "sysio::abi/1.0";
   struct_def same("same", "", {});
   for (uint32_t i = 0; i < field_count; ++i)
      same.fields.emplace_back("a", "uint8");
   abi.structs.push_back(std::move(same));
   const abi_serializer abis(std::move(abi), yield_fn());

   std::string json = R"({"a":1)";
   for (uint32_t i = 1; i < occurrence_count; ++i)
      json += R"(,"a":2)";
   json += "}";
   const fc::variant input = fc::json::from_string(json);
   BOOST_REQUIRE_EQUAL(input.get_object().size(), occurrence_count);

   bytes packed;
   BOOST_REQUIRE_NO_THROW(packed = abis.variant_to_binary("same", input,
                                                          abi_serializer::create_yield_function(budget)));
   BOOST_CHECK(packed == bytes(field_count, first_value));
} FC_LOG_AND_RETHROW() }

/// ABI whose `nothing` type decodes from no bytes, with arrays and structs built from it.
static const char* zero_size_abi = R"=====(
{
   "version": "sysio::abi/1.0",
   "types": [
      {"new_type_name": "nothing", "type": "int8[0]"},
      {"new_type_name": "many_nothing", "type": "nothing[100000]"},
      {"new_type_name": "row", "type": "nothing[100]"},
      {"new_type_name": "grid", "type": "row[100]"}
   ],
   "structs": [
      {"name": "holder", "base": "", "fields": [{"name": "items", "type": "nothing[]"}]},
      {"name": "hollow", "base": "", "fields": [{"name": "n", "type": "nothing"}]},
      {"name": "hollows", "base": "", "fields": [{"name": "items", "type": "hollow[]"}]},
      {"name": "point", "base": "", "fields": [{"name": "v", "type": "uint8"}]},
      {"name": "points", "base": "", "fields": [{"name": "items", "type": "point[]"}]}
   ],
   "actions": [{"name": "holder", "type": "holder", "ricardian_contract": ""}]
}
)=====";

/// An array may not declare more elements than the bytes left to decode could hold, so a short input cannot make
/// the decoder loop over a huge count.
BOOST_AUTO_TEST_CASE(read_array_bounds_count_by_remaining_bytes)
{ try {
   abi_serializer abis(fc::json::from_string(zero_size_abi).as<abi_def>(), yield_fn());
   const auto decode = [&](std::string_view type, const bytes& data) {
      return abis.binary_to_variant(type, data, abi_serializer::create_yield_function(fc::seconds(1)));
   };

   const bytes max_count = fc::raw::pack(fc::unsigned_int(std::numeric_limits<uint32_t>::max()));
   BOOST_CHECK_THROW(decode("holder", max_count), unpack_exception);

   bytes short_points = fc::raw::pack(fc::unsigned_int(1000));
   short_points.resize(short_points.size() + 10);
   BOOST_CHECK_THROW(decode("points", short_points), unpack_exception);

   const fc::variant three = decode("holder", fc::raw::pack(fc::unsigned_int(3)));
   BOOST_CHECK_EQUAL(fc::json::to_string(three, get_deadline()), R"({"items":[[],[],[]]})");
} FC_LOG_AND_RETHROW() }

/// Elements that decode from no bytes are capped per conversion, whether they come from one long array, nested
/// arrays, or a struct made only of zero-length fields.
BOOST_AUTO_TEST_CASE(read_array_caps_zero_size_elements)
{ try {
   abi_serializer abis(fc::json::from_string(zero_size_abi).as<abi_def>(), yield_fn());

   BOOST_CHECK_THROW(abis.binary_to_variant("many_nothing", bytes{}, yield_fn()), unpack_exception);
   BOOST_CHECK_THROW(abis.binary_to_variant("grid", bytes{}, yield_fn()), unpack_exception);

   constexpr uint32_t hollow_count = 2000;
   bytes hollows = fc::raw::pack(fc::unsigned_int(hollow_count));
   hollows.push_back(0); // a struct field needs a byte left to read, though `nothing` consumes none
   BOOST_CHECK_THROW(abis.binary_to_variant("hollows", hollows, yield_fn()), unpack_exception);

   const fc::variant row = abis.binary_to_variant("row", bytes{}, yield_fn());
   BOOST_CHECK_EQUAL(row.get_array().size(), 100u);

   constexpr uint32_t cap = abi_serializer::max_zero_size_array_elements;
   const fc::variant at_cap = abis.binary_to_variant("holder", fc::raw::pack(fc::unsigned_int(cap)), yield_fn());
   BOOST_CHECK_EQUAL(at_cap["items"].get_array().size(), cap);
   BOOST_CHECK_THROW(abis.binary_to_variant("holder", fc::raw::pack(fc::unsigned_int(cap + 1)), yield_fn()),
                     unpack_exception);
} FC_LOG_AND_RETHROW() }

/// The protobuf descriptors an ABI carries are parsed under the ABI's deadline, which is checked before parsing.
BOOST_AUTO_TEST_CASE(protobuf_types_parse_runs_under_deadline)
{ try {
   abi_def abi;
   abi.version              = "sysio::abi/1.3";
   abi.protobuf_types.value = "not json";
   BOOST_CHECK_THROW(abi_serializer expired(abi, abi_serializer::create_yield_function(fc::microseconds(0))),
                     abi_serialization_deadline_exception);
   BOOST_CHECK_THROW(abi_serializer unlimited(abi, yield_fn()), invalid_type_inside_abi);
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_SUITE_END()
