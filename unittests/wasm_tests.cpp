#include <array>
#include <chrono>
#include <map>
#include <thread>
#include <utility>

#include <sysio/chain/abi_serializer.hpp>
#include <sysio/chain/account_object.hpp>
#include <sysio/chain/code_object.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <sysio/chain/wasm_sysio_constraints.hpp>
#include <sysio/chain/wast_to_wasm.hpp>
#include <sysio/chain/subjective_billing.hpp>
#include <sysio/testing/tester.hpp>

#include <Inline/Serialization.h>
#include <IR/Module.h>
#include <WASM/WASM.h>

#include <boost/test/unit_test.hpp>
#include <boost/test/data/test_case.hpp>
#include <boost/test/data/monomorphic.hpp>
#include <boost/algorithm/string/predicate.hpp>

#include <fc/io/fstream.hpp>
/// Silence incbin's Apple bitcode warning for test-only embedded WASM fixtures.
#define INCBIN_SILENCE_BITCODE_WARNING
#include <fc/io/incbin.h>
#include <fc/io/json.hpp>
#include <fc/variant_object.hpp>

#include <magic_enum/magic_enum.hpp>

#include <test_common.hpp>
#include "test_wasts.hpp"
#include "test_softfloat_wasts.hpp"

#include <test_contracts.hpp>

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::testing;
using namespace fc;
namespace bdata = boost::unit_test::data;

BOOST_AUTO_TEST_SUITE(wasm_part1_tests)

/**
 * Prove that action reading and assertions are working
 */
BOOST_AUTO_TEST_CASE_TEMPLATE( basic_test, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"asserter"_n} );
   chain.produce_block();

   chain.set_code("asserter"_n, test_contracts::asserter_wasm());
   chain.produce_block();

   transaction_id_type no_assert_id;
   {
      signed_transaction trx;
      trx.actions.emplace_back( vector<permission_level>{{"asserter"_n,config::active_name}},
                                assertdef {1, "Should Not Assert!"} );
      trx.actions[0].authorization = {{"asserter"_n,config::active_name}};

      chain.set_transaction_headers(trx);
      trx.sign( chain.get_private_key( "asserter"_n, "active" ), chain.get_chain_id() );
      auto result = chain.push_transaction( trx );
      BOOST_CHECK(!!result->receipt);
      BOOST_CHECK_EQUAL(result->action_traces.size(), 1u);
      BOOST_CHECK_EQUAL(result->action_traces.at(0).receiver.to_string(),  name("asserter"_n).to_string() );
      BOOST_CHECK_EQUAL(result->action_traces.at(0).act.account.to_string(), name("asserter"_n).to_string() );
      BOOST_CHECK_EQUAL(result->action_traces.at(0).act.name.to_string(),  name("procassert"_n).to_string() );
      BOOST_CHECK_EQUAL(result->action_traces.at(0).act.authorization.size(),  1u );
      BOOST_CHECK_EQUAL(result->action_traces.at(0).act.authorization.at(0).actor.to_string(),  name("asserter"_n).to_string() );
      BOOST_CHECK_EQUAL(result->action_traces.at(0).act.authorization.at(0).permission.to_string(),  name(config::active_name).to_string() );
      no_assert_id = trx.id();
   }

   chain.produce_block();

   BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(no_assert_id));
   const auto& receipt = chain.get_transaction_receipt(no_assert_id);
   BOOST_CHECK(!receipt.cpu_usage_us.empty());

   transaction_id_type yes_assert_id;
   {
      signed_transaction trx;
      trx.actions.emplace_back( vector<permission_level>{{"asserter"_n,config::active_name}},
                                assertdef {0, "Should Assert!"} );

      chain.set_transaction_headers(trx);
      trx.sign( chain.get_private_key( "asserter"_n, "active" ), chain.get_chain_id() );
      yes_assert_id = trx.id();

      BOOST_CHECK_THROW(chain.push_transaction( trx ), sysio_assert_message_exception);
   }

   chain.produce_block();

   auto has_tx = chain.chain_has_transaction(yes_assert_id);
   BOOST_REQUIRE_EQUAL(false, has_tx);

} FC_LOG_AND_RETHROW() /// basic_test

/**
 * Prove the modifications to global variables are wiped between runs
 */
BOOST_AUTO_TEST_CASE_TEMPLATE( prove_mem_reset, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"asserter"_n} );
   chain.produce_block();

   chain.set_code("asserter"_n, test_contracts::asserter_wasm());
   chain.produce_block();

   // repeat the action multiple times, each time the action handler checks for the expected
   // default value then modifies the value which should not survive until the next invoction
   for (int i = 0; i < 5; i++) {
      signed_transaction trx;
      trx.actions.emplace_back( vector<permission_level>{{"asserter"_n,config::active_name}},
                                provereset {} );

      chain.set_transaction_headers(trx);
      trx.sign( chain.get_private_key( "asserter"_n, "active" ), chain.get_chain_id() );
      chain.push_transaction( trx );
      chain.produce_block();
      BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
      const auto& receipt = chain.get_transaction_receipt(trx.id());
      BOOST_CHECK(!receipt.cpu_usage_us.empty());
   }

} FC_LOG_AND_RETHROW() /// prove_mem_reset

/**
 * Prove the modifications to global variables are wiped between runs
 */
BOOST_AUTO_TEST_CASE_TEMPLATE( abi_from_variant, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"asserter"_n} );
   chain.produce_block();

   chain.set_code("asserter"_n, test_contracts::asserter_wasm());
   chain.set_abi("asserter"_n, test_contracts::asserter_abi());
   chain.produce_block();

   auto resolver = [&]( const account_name& name ) -> std::optional<abi_serializer> {
      try {
         if (const auto* accnt  = chain.control->find_account_metadata( name ); accnt != nullptr) {
            if (abi_def abi; abi_serializer::to_abi(accnt->abi, abi)) {
               return abi_serializer(std::move(abi), abi_serializer::create_yield_function( chain.abi_serializer_max_time ));
            }
         }
         return std::optional<abi_serializer>();
      } FC_RETHROW_EXCEPTIONS(error, "Failed to find or parse ABI for {}", name)
   };

   fc::variant pretty_trx = mutable_variant_object()
      ("actions", variants({
         mutable_variant_object()
            ("account", "asserter")
            ("name", "procassert")
            ("authorization", variants({
               mutable_variant_object()
                  ("actor", "asserter")
                  ("permission", name(config::active_name).to_string())
            }))
            ("data", mutable_variant_object()
               ("condition", 1)
               ("message", "Should Not Assert!")
            )
         })
      );

   signed_transaction trx;
   abi_serializer::from_variant(pretty_trx, trx, resolver, abi_serializer::create_yield_function( chain.abi_serializer_max_time ));
   chain.set_transaction_headers(trx);
   trx.sign( chain.get_private_key( "asserter"_n, "active" ), chain.get_chain_id() );
   chain.push_transaction( trx );
   chain.produce_block();
   BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
   const auto& receipt = chain.get_transaction_receipt(trx.id());
   BOOST_CHECK(!receipt.cpu_usage_us.empty());

} FC_LOG_AND_RETHROW() /// prove_mem_reset

// test softfloat 32 bit operations
BOOST_AUTO_TEST_CASE_TEMPLATE( f32_tests, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"f32.tests"_n} );
   {
      chain.set_code("f32.tests"_n, f32_test_wast);
      chain.produce_block();

      signed_transaction trx;
      action act;
      act.account = "f32.tests"_n;
      act.name = ""_n;
      act.authorization = vector<permission_level>{{"f32.tests"_n,config::active_name}};
      trx.actions.push_back(act);

      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key( "f32.tests"_n, "active" ), chain.get_chain_id());
      chain.push_transaction(trx);
      chain.produce_block();
      BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
      chain.get_transaction_receipt(trx.id());
   }
} FC_LOG_AND_RETHROW()
BOOST_AUTO_TEST_CASE_TEMPLATE( f32_test_bitwise, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"f32.tests"_n} );
   chain.produce_block();
   {
      chain.set_code("f32.tests"_n, f32_bitwise_test_wast);
      chain.produce_block();

      signed_transaction trx;
      action act;
      act.account = "f32.tests"_n;
      act.name = ""_n;
      act.authorization = vector<permission_level>{{"f32.tests"_n,config::active_name}};
      trx.actions.push_back(act);

      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key( "f32.tests"_n, "active" ), chain.get_chain_id());
      chain.push_transaction(trx);
      chain.produce_block();
      BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
      chain.get_transaction_receipt(trx.id());
   }
} FC_LOG_AND_RETHROW()
BOOST_AUTO_TEST_CASE_TEMPLATE( f32_test_cmp, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"f32.tests"_n} );
   chain.produce_block();
   {
      chain.set_code("f32.tests"_n, f32_cmp_test_wast);
      chain.produce_block();

      signed_transaction trx;
      action act;
      act.account = "f32.tests"_n;
      act.name = ""_n;
      act.authorization = vector<permission_level>{{"f32.tests"_n,config::active_name}};
      trx.actions.push_back(act);

      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key( "f32.tests"_n, "active" ), chain.get_chain_id());
      chain.push_transaction(trx);
      chain.produce_block();
      BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
      chain.get_transaction_receipt(trx.id());
   }
} FC_LOG_AND_RETHROW()

// test softfloat 64 bit operations
BOOST_AUTO_TEST_CASE_TEMPLATE( f64_tests, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"f.tests"_n} );
   chain.produce_block();
   {
      chain.set_code("f.tests"_n, f64_test_wast);
      chain.produce_block();

      signed_transaction trx;
      action act;
      act.account = "f.tests"_n;
      act.name = ""_n;
      act.authorization = vector<permission_level>{{"f.tests"_n,config::active_name}};
      trx.actions.push_back(act);

      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key( "f.tests"_n, "active" ), chain.get_chain_id());
      chain.push_transaction(trx);
      chain.produce_block();
      BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
      chain.get_transaction_receipt(trx.id());
   }
} FC_LOG_AND_RETHROW()
BOOST_AUTO_TEST_CASE_TEMPLATE( f64_test_bitwise, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"f.tests"_n} );
   chain.produce_block();
   {
      chain.set_code("f.tests"_n, f64_bitwise_test_wast);
      chain.produce_block();

      signed_transaction trx;
      action act;
      act.account = "f.tests"_n;
      act.name = ""_n;
      act.authorization = vector<permission_level>{{"f.tests"_n,config::active_name}};
      trx.actions.push_back(act);

      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key( "f.tests"_n, "active" ), chain.get_chain_id());
      chain.push_transaction(trx);
      chain.produce_block();
      BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
      chain.get_transaction_receipt(trx.id());
   }
} FC_LOG_AND_RETHROW()
BOOST_AUTO_TEST_CASE_TEMPLATE( f64_test_cmp, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"f.tests"_n} );
   chain.produce_block();
   {
      chain.set_code("f.tests"_n, f64_cmp_test_wast);
      chain.produce_block();

      signed_transaction trx;
      action act;
      act.account = "f.tests"_n;
      act.name = ""_n;
      act.authorization = vector<permission_level>{{"f.tests"_n,config::active_name}};
      trx.actions.push_back(act);

      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key( "f.tests"_n, "active" ), chain.get_chain_id());
      chain.push_transaction(trx);
      chain.produce_block();
      BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
      chain.get_transaction_receipt(trx.id());
   }
} FC_LOG_AND_RETHROW()

// test softfloat conversion operations
BOOST_AUTO_TEST_CASE_TEMPLATE( f32_f64_conversion_tests, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"ftests"_n} );
   chain.produce_block();
   {
      chain.set_code("ftests"_n, f32_f64_conv_wast);
      chain.produce_block();

      signed_transaction trx;
      action act;
      act.account = "ftests"_n;
      act.name = ""_n;
      act.authorization = vector<permission_level>{{"ftests"_n,config::active_name}};
      trx.actions.push_back(act);

      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key( "ftests"_n, "active" ), chain.get_chain_id());
      chain.push_transaction(trx);
      chain.produce_block();
      BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
      chain.get_transaction_receipt(trx.id());
   }
} FC_LOG_AND_RETHROW()

// test softfloat conversion operations
BOOST_AUTO_TEST_CASE_TEMPLATE( f32_f64_overflow_tests, T, validating_testers ) try {
   T chain;

   int count = 0;
   auto check = [&](const char *wast_template, const char *op, const char *param) -> bool {
      count+=16;
      chain.create_accounts( {name("ftests"_n.to_uint64_t()+count)} );
      chain.produce_block();
      std::vector<char> wast;
      wast.resize(strlen(wast_template) + 128);
      sprintf(&(wast[0]), wast_template, op, param);
      chain.set_code(name("ftests"_n.to_uint64_t()+count), &(wast[0]));
      chain.produce_block();

      signed_transaction trx;
      action act;
      act.account = name("ftests"_n.to_uint64_t()+count);
      act.name = ""_n;
      act.authorization = vector<permission_level>{{name("ftests"_n.to_uint64_t()+count),config::active_name}};
      trx.actions.push_back(act);

      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key( name("ftests"_n.to_uint64_t()+count), "active" ), chain.get_chain_id());

      try {
         chain.push_transaction(trx);
         chain.produce_block();
         BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
         chain.get_transaction_receipt(trx.id());
         return true;
      } catch (sysio::chain::wasm_execution_error &) {
         return false;
      }
   };
   //
   //// float32 => int32
   // 2^31
   BOOST_REQUIRE_EQUAL(false, check(i32_overflow_wast, "i32_trunc_s_f32", "f32.const 2147483648"));
   // the maximum value below 2^31 representable in IEEE float32
   BOOST_REQUIRE_EQUAL(true, check(i32_overflow_wast, "i32_trunc_s_f32", "f32.const 2147483520"));
   // -2^31
   BOOST_REQUIRE_EQUAL(true, check(i32_overflow_wast, "i32_trunc_s_f32", "f32.const -2147483648"));
   // the maximum value below -2^31 in IEEE float32
   BOOST_REQUIRE_EQUAL(false, check(i32_overflow_wast, "i32_trunc_s_f32", "f32.const -2147483904"));

   //
   //// float32 => uint32
   BOOST_REQUIRE_EQUAL(true, check(i32_overflow_wast, "i32_trunc_u_f32", "f32.const 0"));
   BOOST_REQUIRE_EQUAL(false, check(i32_overflow_wast, "i32_trunc_u_f32", "f32.const -1"));
   // max value below 2^32 in IEEE float32
   BOOST_REQUIRE_EQUAL(true, check(i32_overflow_wast, "i32_trunc_u_f32", "f32.const 4294967040"));
   BOOST_REQUIRE_EQUAL(false, check(i32_overflow_wast, "i32_trunc_u_f32", "f32.const 4294967296"));

   //
   //// double => int32
   BOOST_REQUIRE_EQUAL(false, check(i32_overflow_wast, "i32_trunc_s_f64", "f64.const 2147483648"));
   BOOST_REQUIRE_EQUAL(true, check(i32_overflow_wast, "i32_trunc_s_f64", "f64.const 2147483647"));
   BOOST_REQUIRE_EQUAL(true, check(i32_overflow_wast, "i32_trunc_s_f64", "f64.const -2147483648"));
   BOOST_REQUIRE_EQUAL(false, check(i32_overflow_wast, "i32_trunc_s_f64", "f64.const -2147483649"));

   //
   //// double => uint32
   BOOST_REQUIRE_EQUAL(true, check(i32_overflow_wast, "i32_trunc_u_f64", "f64.const 0"));
   BOOST_REQUIRE_EQUAL(false, check(i32_overflow_wast, "i32_trunc_u_f64", "f64.const -1"));
   BOOST_REQUIRE_EQUAL(true, check(i32_overflow_wast, "i32_trunc_u_f64", "f64.const 4294967295"));
   BOOST_REQUIRE_EQUAL(false, check(i32_overflow_wast, "i32_trunc_u_f64", "f64.const 4294967296"));


   //// float32 => int64
   // 2^63
   BOOST_REQUIRE_EQUAL(false, check(i64_overflow_wast, "i64_trunc_s_f32", "f32.const 9223372036854775808"));
   // the maximum value below 2^63 representable in IEEE float32
   BOOST_REQUIRE_EQUAL(true, check(i64_overflow_wast, "i64_trunc_s_f32", "f32.const 9223371487098961920"));
   // -2^63
   BOOST_REQUIRE_EQUAL(true, check(i64_overflow_wast, "i64_trunc_s_f32", "f32.const -9223372036854775808"));
   // the maximum value below -2^63 in IEEE float32
   BOOST_REQUIRE_EQUAL(false, check(i64_overflow_wast, "i64_trunc_s_f32", "f32.const -9223373136366403584"));

   //// float32 => uint64
   BOOST_REQUIRE_EQUAL(false, check(i64_overflow_wast, "i64_trunc_u_f32", "f32.const -1"));
   BOOST_REQUIRE_EQUAL(true, check(i64_overflow_wast, "i64_trunc_u_f32", "f32.const 0"));
   // max value below 2^64 in IEEE float32
   BOOST_REQUIRE_EQUAL(true, check(i64_overflow_wast, "i64_trunc_u_f32", "f32.const 18446742974197923840"));
   BOOST_REQUIRE_EQUAL(false, check(i64_overflow_wast, "i64_trunc_u_f32", "f32.const 18446744073709551616"));

   //// double => int64
   // 2^63
   BOOST_REQUIRE_EQUAL(false, check(i64_overflow_wast, "i64_trunc_s_f64", "f64.const 9223372036854775808"));
   // the maximum value below 2^63 representable in IEEE float64
   BOOST_REQUIRE_EQUAL(true, check(i64_overflow_wast, "i64_trunc_s_f64", "f64.const 9223372036854774784"));
   // -2^63
   BOOST_REQUIRE_EQUAL(true, check(i64_overflow_wast, "i64_trunc_s_f64", "f64.const -9223372036854775808"));
   // the maximum value below -2^63 in IEEE float64
   BOOST_REQUIRE_EQUAL(false, check(i64_overflow_wast, "i64_trunc_s_f64", "f64.const -9223372036854777856"));

   //// double => uint64
   BOOST_REQUIRE_EQUAL(false, check(i64_overflow_wast, "i64_trunc_u_f64", "f64.const -1"));
   BOOST_REQUIRE_EQUAL(true, check(i64_overflow_wast, "i64_trunc_u_f64", "f64.const 0"));
   // max value below 2^64 in IEEE float64
   BOOST_REQUIRE_EQUAL(true, check(i64_overflow_wast, "i64_trunc_u_f64", "f64.const 18446744073709549568"));
   BOOST_REQUIRE_EQUAL(false, check(i64_overflow_wast, "i64_trunc_u_f64", "f64.const 18446744073709551616"));
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( misaligned_tests, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"aligncheck"_n} );
   chain.produce_block();

   auto check_aligned = [&]( auto wast ) {
      chain.set_code("aligncheck"_n, wast);
      chain.produce_block();

      signed_transaction trx;
      action act;
      act.account = "aligncheck"_n;
      act.name = ""_n;
      act.authorization = vector<permission_level>{{"aligncheck"_n,config::active_name}};
      trx.actions.push_back(act);

      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key( "aligncheck"_n, "active" ), chain.get_chain_id());
      chain.push_transaction(trx);
      chain.produce_block();

      BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
   };

   check_aligned(aligned_ref_wast);
   check_aligned(misaligned_ref_wast);
   check_aligned(aligned_const_ref_wast);
   check_aligned(misaligned_const_ref_wast);
} FC_LOG_AND_RETHROW()

/**
 * Make sure WASM "start" method is used correctly
 */
BOOST_AUTO_TEST_CASE_TEMPLATE( check_entry_behavior, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"entrycheck"_n} );
   chain.produce_block();

   chain.set_code("entrycheck"_n, entry_wast);
   chain.produce_block();

   signed_transaction trx;
   action act;
   act.account = "entrycheck"_n;
   act.name = ""_n;
   act.authorization = vector<permission_level>{{"entrycheck"_n,config::active_name}};
   trx.actions.push_back(act);

   chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "entrycheck"_n, "active" ), chain.get_chain_id());
   chain.push_transaction(trx);
   chain.produce_block();
   BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
   const auto& receipt = chain.get_transaction_receipt(trx.id());
   BOOST_CHECK(!receipt.cpu_usage_us.empty());
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( check_entry_behavior_2, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"entrycheck"_n} );
   chain.produce_block();

   chain.set_code("entrycheck"_n, entry_wast_2);
   chain.produce_block();

   signed_transaction trx;
   action act;
   act.account = "entrycheck"_n;
   act.name = ""_n;
   act.authorization = vector<permission_level>{{"entrycheck"_n,config::active_name}};
   trx.actions.push_back(act);

   chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "entrycheck"_n, "active" ), chain.get_chain_id());
   chain.push_transaction(trx);
   chain.produce_block();
   BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
   const auto& receipt = chain.get_transaction_receipt(trx.id());
   BOOST_CHECK(!receipt.cpu_usage_us.empty());
} FC_LOG_AND_RETHROW()

// The intrinsics removed before launch can no longer be imported: setcode refuses the contract. Each import has the
// signature the intrinsic had, so nothing but its absence refuses the module.
BOOST_AUTO_TEST_CASE_TEMPLATE( removed_intrinsics_rejected, T, validating_testers ) try {
   T chain;

   chain.create_accounts( {"removed"_n} );
   chain.produce_block();

   struct import_case {
      std::string_view name;
      std::string_view signature;
   };
   const auto import_only = [](const import_case& import) {
      return fmt::format(R"=====(
(module
 (import "env" "{}" (func {}))
 (func (export "apply") (param i64 i64 i64))
)
)=====", import.name, import.signature);
   };

   // The module itself is fine: with an intrinsic that exists, setcode accepts it.
   chain.set_code("removed"_n, import_only({"action_data_size", "(result i32)"}).c_str());

   constexpr import_case removed_intrinsics[] = {
      {"publication_time",                 "(result i64)"},
      {"transaction_size",                 "(result i32)"},
      {"expiration",                       "(result i32)"},
      {"tapos_block_num",                  "(result i32)"},
      {"tapos_block_prefix",               "(result i32)"},
      {"set_proposed_producers_ex",        "(param i64 i32 i32) (result i64)"},
      {"get_blockchain_parameters_packed", "(param i32 i32) (result i32)"},
      {"set_blockchain_parameters_packed", "(param i32 i32)"},
      {"memcmp",                           "(param i32 i32 i32) (result i32)"},
      {"sysio_assert",                     "(param i32 i32)"},
      {"abort",                            ""},
      {"prints",                           "(param i32)"},
      {"prints_l",                         "(param i32 i32)"},
      {"printi",                           "(param i64)"},
      {"printui",                          "(param i64)"},
      {"printi128",                        "(param i32)"},
      {"printui128",                       "(param i32)"},
      {"printsf",                          "(param f32)"},
      {"printdf",                          "(param f64)"},
      {"printqf",                          "(param i32)"},
      {"printn",                           "(param i64)"},
      {"printhex",                         "(param i32 i32)"},
   };
   for (const import_case& removed : removed_intrinsics) {
      BOOST_TEST_CONTEXT(removed.name) {
         BOOST_CHECK_EXCEPTION(chain.set_code("removed"_n, import_only(removed).c_str()), wasm_serialization_error,
                               fc_exception_message_contains(
                                  fmt::format("no mapping for imported function {}", removed.name)));
      }
   }
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( entry_db, T, validating_testers ) try {
   T chain;

   chain.create_accounts( {"entrydb"_n} );
   chain.produce_block();

   chain.set_code("entrydb"_n, entry_db_wast);

   signed_transaction trx;
   action act;
   act.account = "entrydb"_n;
   act.name = ""_n;
   act.authorization = vector<permission_level>{{"entrydb"_n,config::active_name}};
   trx.actions.push_back(act);

   chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "entrydb"_n, "active" ), chain.get_chain_id());
   chain.push_transaction(trx);
} FC_LOG_AND_RETHROW()

/**
 * Ensure we can load a wasm w/o memory
 */
BOOST_AUTO_TEST_CASE_TEMPLATE( simple_no_memory_check, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"nomem"_n} );
   chain.produce_block();

   chain.set_code("nomem"_n, simple_no_memory_wast);
   chain.produce_block();

   //the apply func of simple_no_memory_wast tries to call a native func with linear memory pointer
   signed_transaction trx;
   action act;
   act.account = "nomem"_n;
   act.name = ""_n;
   act.authorization = vector<permission_level>{{"nomem"_n,config::active_name}};
   trx.actions.push_back(act);
   trx.expiration = fc::time_point_sec{chain.head().block_time()};
   chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "nomem"_n, "active" ), chain.get_chain_id());
   BOOST_CHECK_THROW(chain.push_transaction( trx ), wasm_execution_error);
} FC_LOG_AND_RETHROW()

//Make sure globals are all reset to their inital values
BOOST_AUTO_TEST_CASE_TEMPLATE( check_global_reset, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"globalreset"_n} );
   chain.produce_block();

   chain.set_code("globalreset"_n, mutable_global_wast);
   chain.produce_block();

   signed_transaction trx;
   {
   action act;
   act.account = "globalreset"_n;
   act.name = name(0ULL);
   act.authorization = vector<permission_level>{{"globalreset"_n,config::active_name}};
   trx.actions.push_back(act);
   }
   {
   action act;
   act.account = "globalreset"_n;
   act.name = name(1ULL);
   act.authorization = vector<permission_level>{{"globalreset"_n,config::active_name}};
   trx.actions.push_back(act);
   }

   chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "globalreset"_n, "active" ), chain.get_chain_id());
   chain.push_transaction(trx);
   chain.produce_block();
   BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
   const auto& receipt = chain.get_transaction_receipt(trx.id());
   BOOST_CHECK(!receipt.cpu_usage_us.empty());
} FC_LOG_AND_RETHROW()

//Make sure we can create a wasm with maximum pages, but not grow it any
template<typename T>
void test_big_memory(setup_policy policy) {
   T t(flat_set<account_name>{}, {}, policy);

   t.produce_block();

   t.create_accounts( {"bigmem"_n} );
   t.produce_block();

   string biggest_memory_wast_f = fc::format_string(biggest_memory_wast, fc::mutable_variant_object(
                                          "MAX_WASM_PAGES", sysio::chain::wasm_constraints::maximum_linear_memory/(64*1024)));

   t.set_code("bigmem"_n, biggest_memory_wast_f.c_str());
   t.produce_block();

   signed_transaction trx;
   action act;
   act.account = "bigmem"_n;
   act.name = ""_n;
   act.authorization = vector<permission_level>{{"bigmem"_n,config::active_name}};
   trx.actions.push_back(act);

   t.set_transaction_headers(trx);
   trx.sign(validating_tester::get_private_key( "bigmem"_n, "active" ), t.get_chain_id());
   //but should not be able to grow beyond largest page
   t.push_transaction(trx);

   t.produce_block();

   string too_big_memory_wast_f = fc::format_string(too_big_memory_wast, fc::mutable_variant_object(
                                          "MAX_WASM_PAGES_PLUS_ONE", sysio::chain::wasm_constraints::maximum_linear_memory/(64*1024)+1));
   BOOST_CHECK_THROW(t.set_code("bigmem"_n, too_big_memory_wast_f.c_str()), sysio::chain::wasm_exception);

}

BOOST_DATA_TEST_CASE( big_memory, bdata::make({setup_policy::preactivate_feature_and_new_bios, setup_policy::full}), policy ) try {
   test_big_memory<savanna_validating_tester>(policy);
} FC_LOG_AND_RETHROW()

template<typename T>
void test_table_init(setup_policy policy) {
   T t(flat_set<account_name>{}, {}, policy);
   t.produce_block();

   t.create_accounts( {"tableinit"_n} );
   t.produce_block();

   t.set_code("tableinit"_n, valid_sparse_table);
   t.produce_block();

   BOOST_CHECK_THROW(t.set_code("tableinit"_n, too_big_table), sysio::chain::wasm_exception);

}

BOOST_DATA_TEST_CASE( table_init_tests, bdata::make({setup_policy::preactivate_feature_and_new_bios, setup_policy::full}), policy ) try {
   test_table_init<savanna_validating_tester>(policy);
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( table_init_oob, T, validating_testers ) try {
   T chain;

   chain.create_accounts( {"tableinitoob"_n} );
   chain.produce_block();

   signed_transaction trx;
   trx.actions.emplace_back(vector<permission_level>{{"tableinitoob"_n,config::active_name}}, "tableinitoob"_n, ""_n, bytes{});
   trx.actions[0].authorization = vector<permission_level>{{"tableinitoob"_n,config::active_name}};

    auto pushit_and_expect_fail = [&]() {
      chain.produce_block();
      trx.signatures.clear();
      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key("tableinitoob"_n, "active"), chain.get_chain_id());

      //the unspecified_exception_code comes from WAVM, which manages to throw a WAVM specific exception
      // up to where exec_one captures it and doesn't understand it
      BOOST_CHECK_THROW(chain.push_transaction(trx), sysio::chain::wasm_exception);
   };

   chain.set_code("tableinitoob"_n, table_init_oob_wast);
   chain.produce_block();

   pushit_and_expect_fail();
   //make sure doing it again didn't lodge something funky in to a cache
   pushit_and_expect_fail();

   chain.set_code("tableinitoob"_n, table_init_oob_smaller_wast);
   chain.produce_block();
   pushit_and_expect_fail();
   pushit_and_expect_fail();

   //an elem w/o a table is a setcode fail though
   BOOST_CHECK_THROW(chain.set_code("tableinitoob"_n, table_init_oob_no_table_wast), sysio::chain::wasm_exception);

   chain.set_code("tableinitoob"_n, table_init_oob_empty_wast);
   chain.produce_block();
   pushit_and_expect_fail();
   pushit_and_expect_fail();

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(wasm_part2_tests)

BOOST_AUTO_TEST_CASE_TEMPLATE( memory_init_border, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"memoryborder"_n} );
   chain.produce_block();

   chain.set_code("memoryborder"_n, memory_init_borderline);
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("memoryborder"_n, memory_init_toolong), sysio::chain::wasm_exception);
   BOOST_CHECK_THROW(chain.set_code("memoryborder"_n, memory_init_negative), sysio::chain::wasm_exception);

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( imports, T, validating_testers ) try {
   T chain;

   try {
      chain.produce_block();

      chain.create_accounts( {"imports"_n} );
      chain.produce_block();

      //this will fail to link but that's okay; mainly looking to make sure that the constraint
      // system doesn't choke when memories and tables exist only as imports
      BOOST_CHECK_THROW(chain.set_code("imports"_n, memory_table_import), fc::exception);
   } catch ( const fc::exception& e ) {

        edump((e.to_detail_string()));
        throw;
   }

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( nested_limit_test, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"nested"_n} );
   chain.produce_block();

   // nested loops
   {
      std::stringstream ss;
      ss << "(module (export \"apply\" (func $apply)) (func $apply (param $0 i64) (param $1 i64) (param $2 i64)";
      for(unsigned int i = 0; i < 1023; ++i)
         ss << "(loop (drop (i32.const " <<  i << "))";
      for(unsigned int i = 0; i < 1023; ++i)
         ss << ")";
      ss << "))";
      chain.set_code("nested"_n, ss.str().c_str());
   }
   {
      std::stringstream ss;
      ss << "(module (export \"apply\" (func $apply)) (func $apply (param $0 i64) (param $1 i64) (param $2 i64)";
      for(unsigned int i = 0; i < 1024; ++i)
         ss << "(loop (drop (i32.const " <<  i << "))";
      for(unsigned int i = 0; i < 1024; ++i)
         ss << ")";
      ss << "))";
      BOOST_CHECK_THROW(chain.set_code("nested"_n, ss.str().c_str()), sysio::chain::wasm_exception);
   }

   // nested blocks
   {
      std::stringstream ss;
      ss << "(module (export \"apply\" (func $apply)) (func $apply (param $0 i64) (param $1 i64) (param $2 i64)";
      for(unsigned int i = 0; i < 1023; ++i)
         ss << "(block (drop (i32.const " <<  i << "))";
      for(unsigned int i = 0; i < 1023; ++i)
         ss << ")";
      ss << "))";
      chain.set_code("nested"_n, ss.str().c_str());
   }
   {
      std::stringstream ss;
      ss << "(module (export \"apply\" (func $apply)) (func $apply (param $0 i64) (param $1 i64) (param $2 i64)";
      for(unsigned int i = 0; i < 1024; ++i)
         ss << "(block (drop (i32.const " <<  i << "))";
      for(unsigned int i = 0; i < 1024; ++i)
         ss << ")";
      ss << "))";
      BOOST_CHECK_THROW(chain.set_code("nested"_n, ss.str().c_str()), sysio::chain::wasm_exception);
   }
   // nested ifs
   {
      std::stringstream ss;
      ss << "(module (export \"apply\" (func $apply)) (func $apply (param $0 i64) (param $1 i64) (param $2 i64)";
      for(unsigned int i = 0; i < 1023; ++i)
         ss << "(if (i32.wrap/i64 (get_local $0)) (then (drop (i32.const " <<  i << "))";
      for(unsigned int i = 0; i < 1023; ++i)
         ss << "))";
      ss << "))";
      chain.set_code("nested"_n, ss.str().c_str());
   }
   {
      std::stringstream ss;
      ss << "(module (export \"apply\" (func $apply)) (func $apply (param $0 i64) (param $1 i64) (param $2 i64)";
      for(unsigned int i = 0; i < 1024; ++i)
         ss << "(if (i32.wrap/i64 (get_local $0)) (then (drop (i32.const " <<  i << "))";
      for(unsigned int i = 0; i < 1024; ++i)
         ss << "))";
      ss << "))";
      BOOST_CHECK_THROW(chain.set_code("nested"_n, ss.str().c_str()), sysio::chain::wasm_exception);
   }
   // mixed nested
   {
      std::stringstream ss;
      ss << "(module (export \"apply\" (func $apply)) (func $apply (param $0 i64) (param $1 i64) (param $2 i64)";
      for(unsigned int i = 0; i < 223; ++i)
         ss << "(if (i32.wrap/i64 (get_local $0)) (then (drop (i32.const " <<  i << "))";
      for(unsigned int i = 0; i < 400; ++i)
         ss << "(block (drop (i32.const " <<  i << "))";
      for(unsigned int i = 0; i < 400; ++i)
         ss << "(loop (drop (i32.const " <<  i << "))";
      for(unsigned int i = 0; i < 800; ++i)
         ss << ")";
      for(unsigned int i = 0; i < 223; ++i)
         ss << "))";
      ss << "))";
      chain.set_code("nested"_n, ss.str().c_str());
   }
   {
      std::stringstream ss;
      ss << "(module (export \"apply\" (func $apply)) (func $apply (param $0 i64) (param $1 i64) (param $2 i64)";
      for(unsigned int i = 0; i < 224; ++i)
         ss << "(if (i32.wrap/i64 (get_local $0)) (then (drop (i32.const " <<  i << "))";
      for(unsigned int i = 0; i < 400; ++i)
         ss << "(block (drop (i32.const " <<  i << "))";
      for(unsigned int i = 0; i < 400; ++i)
         ss << "(loop (drop (i32.const " <<  i << "))";
      for(unsigned int i = 0; i < 800; ++i)
         ss << ")";
      for(unsigned int i = 0; i < 224; ++i)
         ss << "))";
      ss << "))";
      BOOST_CHECK_THROW(chain.set_code("nested"_n, ss.str().c_str()), sysio::chain::wasm_exception);
   }

} FC_LOG_AND_RETHROW()


template<typename T>
void test_lotso_globals(setup_policy policy) {
   T t(flat_set<account_name>{}, {}, policy);

   t.produce_block();

   t.create_accounts( {"globals"_n} );
   t.produce_block();

   std::stringstream ss;
   ss << "(module (export \"apply\" (func $apply)) (func $apply (param $0 i64) (param $1 i64) (param $2 i64))";
   for(unsigned int i = 0; i < 85; ++i)
      ss << "(global $g" << i << " (mut i32) (i32.const 0))" << "(global $g" << i+100 << " (mut i64) (i64.const 0))";
   //that gives us 1020 bytes of mutable globals
   //add a few immutable ones for good measure
   for(unsigned int i = 0; i < 10; ++i)
      ss << "(global $g" << i+200 << " i32 (i32.const 0))";

   t.set_code("globals"_n, (ss.str() + ")").c_str());
   //1024 should pass
   t.set_code("globals"_n, (ss.str() + "(global $z (mut i32) (i32.const -12)))").c_str());
   //1028 should fail
   BOOST_CHECK_THROW(t.set_code("globals"_n, (ss.str() + "(global $z (mut i64) (i64.const -12)))").c_str()), sysio::chain::wasm_exception);

}

BOOST_DATA_TEST_CASE( lotso_globals, bdata::make({setup_policy::preactivate_feature_and_new_bios, setup_policy::full}), policy ) try {
   test_lotso_globals<savanna_validating_tester>(policy);
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( offset_check, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"offsets"_n} );
   chain.produce_block();

   vector<string> loadops = {
      "i32.load", "i64.load", "f32.load", "f64.load", "i32.load8_s", "i32.load8_u",
      "i32.load16_s", "i32.load16_u", "i64.load8_s", "i64.load8_u", "i64.load16_s",
      "i64.load16_u", "i64.load32_s", "i64.load32_u"
   };
   vector<vector<string>> storeops = {
      {"i32.store",   "i32"},
      {"i64.store",   "i64"},
      {"f32.store",   "f32"},
      {"f64.store",   "f64"},
      {"i32.store8",  "i32"},
      {"i32.store16", "i32"},
      {"i64.store8",  "i64"},
      {"i64.store16", "i64"},
      {"i64.store32", "i64"},
   };

   for(const string& s : loadops) {
      std::stringstream ss;
      ss << "(module (memory $0 " << sysio::chain::wasm_constraints::maximum_linear_memory/(64*1024) << ") (func $apply (param $0 i64) (param $1 i64) (param $2 i64)";
      ss << "(drop (" << s << " offset=" << 0xFFFFFFFFu << " (i32.const 0)))";
      ss << ") (export \"apply\" (func $apply)) )";

      chain.set_code("offsets"_n, ss.str().c_str());
      chain.produce_block();
   }
   for(const vector<string>& o : storeops) {
      std::stringstream ss;
      ss << "(module (memory $0 " << sysio::chain::wasm_constraints::maximum_linear_memory/(64*1024) << ") (func $apply (param $0 i64) (param $1 i64) (param $2 i64)";
      ss << "(" << o[0] << " offset=" << 0xFFFFFFFFu << " (i32.const 0) (" << o[1] << ".const 0))";
      ss << ") (export \"apply\" (func $apply)) )";

      chain.set_code("offsets"_n, ss.str().c_str());
      chain.produce_block();
   }

} FC_LOG_AND_RETHROW()


BOOST_AUTO_TEST_CASE_TEMPLATE( noop, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"noop"_n, "alice"_n} );
   chain.produce_block();

   chain.set_code("noop"_n, test_contracts::noop_wasm());

   chain.set_abi("noop"_n, test_contracts::noop_abi());
   const auto* accnt  = chain.control->find_account_metadata("noop"_n);
   abi_def abi;
   BOOST_REQUIRE_EQUAL(abi_serializer::to_abi(accnt->abi, abi), true);
   abi_serializer abi_ser(std::move(abi), abi_serializer::create_yield_function( chain.abi_serializer_max_time ));

   {
      chain.produce_block();
      signed_transaction trx;
      action act;
      act.account = "noop"_n;
      act.name = "anyaction"_n;
      act.authorization = vector<permission_level>{{"noop"_n, config::active_name}};

      act.data = abi_ser.variant_to_binary("anyaction", mutable_variant_object()
                                           ("from", "noop")
                                           ("type", "some type")
                                           ("data", "some data goes here"),
                                           abi_serializer::create_yield_function( chain.abi_serializer_max_time )
                                           );

      trx.actions.emplace_back(std::move(act));

      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key("noop"_n, "active"), chain.get_chain_id());
      chain.push_transaction(trx);
      chain.produce_block();

      BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
   }

   {
      chain.produce_block();
      signed_transaction trx;
      action act;
      act.account = "noop"_n;
      act.name = "anyaction"_n;
      act.authorization = vector<permission_level>{{"alice"_n, config::active_name}};

      act.data = abi_ser.variant_to_binary("anyaction", mutable_variant_object()
                                           ("from", "alice")
                                           ("type", "some type")
                                           ("data", "some data goes here"),
                                           abi_serializer::create_yield_function( chain.abi_serializer_max_time )
                                           );

      trx.actions.emplace_back(std::move(act));

      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key("alice"_n, "active"), chain.get_chain_id());
      chain.push_transaction(trx);
      chain.produce_block();

      BOOST_REQUIRE_EQUAL(true, chain.chain_has_transaction(trx.id()));
   }

 } FC_LOG_AND_RETHROW()

// abi_serializer::to_variant failed because sysio_system_abi modified via chain.set_abi.
// This test also verifies that_initializer::eos_contract_abi() does not conflict
// with sysio_system_abi as they are not allowed to contain duplicates.
BOOST_AUTO_TEST_CASE_TEMPLATE( sysio_abi, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   const auto* accnt  = chain.control->find_account_metadata(config::system_account_name);
   abi_def abi;
   BOOST_REQUIRE_EQUAL(abi_serializer::to_abi(accnt->abi, abi), true);
   abi_serializer abi_ser(std::move(abi), abi_serializer::create_yield_function( chain.abi_serializer_max_time ));

   signed_transaction trx;
   name a = "alice"_n;
   authority owner_auth =  authority( chain.get_public_key( a, "owner" ) );
   trx.actions.emplace_back( vector<permission_level>{{config::system_account_name,config::active_name}},
                             newaccount{
                                   .creator  = config::system_account_name,
                                   .name     = a,
                                   .owner    = owner_auth,
                                   .active   = authority( chain.get_public_key( a, "active" ) )
                             });
   chain.set_transaction_headers(trx);
   trx.sign( chain.get_private_key( config::system_account_name, "active" ), chain.get_chain_id()  );
   auto result = chain.push_transaction( trx );

   fc::variant pretty_output;
   // verify to_variant works on eos native contract type: newaccount
   // see abi_serializer::to_abi()
   abi_serializer::to_variant(*result, pretty_output, chain.get_resolver(), abi_serializer::create_yield_function( chain.abi_serializer_max_time ));
   BOOST_TEST(fc::json::to_string(pretty_output, fc::time_point::now() + chain.abi_serializer_max_time).find("newaccount") != std::string::npos);

   pretty_output.clear();
   abi_serializer::to_variant(*result, pretty_output, chain.get_resolver(), chain.abi_serializer_max_time);
   BOOST_TEST(fc::json::to_string(pretty_output, fc::time_point::now() + chain.abi_serializer_max_time).find("newaccount") != std::string::npos);

   chain.produce_block();
} FC_LOG_AND_RETHROW()


BOOST_AUTO_TEST_CASE_TEMPLATE( check_table_maximum, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"tbl"_n} );
   chain.produce_block();

   chain.set_code("tbl"_n, table_checker_wast);
   chain.produce_block();
   {
   signed_transaction trx;
   action act;
   act.name = name(555ULL<<32 | 0ULL);       //top 32 is what we assert against, bottom 32 is indirect call index
   act.account = "tbl"_n;
   act.authorization = vector<permission_level>{{"tbl"_n,config::active_name}};
   trx.actions.push_back(act);
      chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "tbl"_n, "active" ), chain.get_chain_id());
   chain.push_transaction(trx);
   }

   chain.produce_block();

   {
   signed_transaction trx;
   action act;
   act.name = name(555ULL<<32 | 1022ULL);       //top 32 is what we assert against, bottom 32 is indirect call index
   act.account = "tbl"_n;
   act.authorization = vector<permission_level>{{"tbl"_n,config::active_name}};
   trx.actions.push_back(act);
      chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "tbl"_n, "active" ), chain.get_chain_id());
   chain.push_transaction(trx);
   }

   chain.produce_block();

   {
   signed_transaction trx;
   action act;
   act.name = name(7777ULL<<32 | 1023ULL);       //top 32 is what we assert against, bottom 32 is indirect call index
   act.account = "tbl"_n;
   act.authorization = vector<permission_level>{{"tbl"_n,config::active_name}};
   trx.actions.push_back(act);
      chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "tbl"_n, "active" ), chain.get_chain_id());
   chain.push_transaction(trx);
   }

   chain.produce_block();

   {
   signed_transaction trx;
   action act;
   act.name = name(7778ULL<<32 | 1023ULL);       //top 32 is what we assert against, bottom 32 is indirect call index
   act.account = "tbl"_n;
   act.authorization = vector<permission_level>{{"tbl"_n,config::active_name}};
   trx.actions.push_back(act);
      chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "tbl"_n, "active" ), chain.get_chain_id());

   //should fail, a check to make sure assert() in wasm is being evaluated correctly
   BOOST_CHECK_THROW(chain.push_transaction(trx), sysio_assert_message_exception);
   }

   chain.produce_block();

   {
   signed_transaction trx;
   action act;
   act.name = name(133ULL<<32 | 5ULL);       //top 32 is what we assert against, bottom 32 is indirect call index
   act.account = "tbl"_n;
   act.authorization = vector<permission_level>{{"tbl"_n,config::active_name}};
   trx.actions.push_back(act);
      chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "tbl"_n, "active" ), chain.get_chain_id());

   //should fail, this element index (5) does not exist
   BOOST_CHECK_THROW(chain.push_transaction(trx), sysio::chain::wasm_execution_error);
   }

   chain.produce_block();

   {
   signed_transaction trx;
   action act;
   act.name = name(sysio::chain::wasm_constraints::maximum_table_elements+54334);
   act.account = "tbl"_n;
   act.authorization = vector<permission_level>{{"tbl"_n,config::active_name}};
   trx.actions.push_back(act);
      chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "tbl"_n, "active" ), chain.get_chain_id());

   //should fail, this element index is out of range
   BOOST_CHECK_THROW(chain.push_transaction(trx), sysio::chain::wasm_execution_error);
   }

   chain.produce_block();

   //run a few tests with new, proper syntax, call_indirect; it compiles to the same code, so clear that first
   chain.set_code("tbl"_n, vector<uint8_t>{});
   chain.set_code("tbl"_n, table_checker_proper_syntax_wast);
   chain.produce_block();

   {
   signed_transaction trx;
   action act;
   act.name = name(555ULL<<32 | 1022ULL);       //top 32 is what we assert against, bottom 32 is indirect call index
   act.account = "tbl"_n;
   act.authorization = vector<permission_level>{{"tbl"_n,config::active_name}};
   trx.actions.push_back(act);
      chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "tbl"_n, "active" ), chain.get_chain_id());
   chain.push_transaction(trx);
   }

   chain.produce_block();
   {
   signed_transaction trx;
   action act;
   act.name = name(7777ULL<<32 | 1023ULL);       //top 32 is what we assert against, bottom 32 is indirect call index
   act.account = "tbl"_n;
   act.authorization = vector<permission_level>{{"tbl"_n,config::active_name}};
   trx.actions.push_back(act);
   chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "tbl"_n, "active" ), chain.get_chain_id());
   chain.push_transaction(trx);
   }
   chain.set_code("tbl"_n, table_checker_small_wast);
   chain.produce_block();

   {
   signed_transaction trx;
   action act;
   act.name = name(888ULL);
   act.account = "tbl"_n;
   act.authorization = vector<permission_level>{{"tbl"_n,config::active_name}};
   trx.actions.push_back(act);
   chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "tbl"_n, "active" ), chain.get_chain_id());

   //an element that is out of range and has no mmap access permission either (should be a trapped segv)
   BOOST_CHECK_EXCEPTION(chain.push_transaction(trx), sysio::chain::wasm_execution_error, [](const sysio::chain::wasm_execution_error &e) {return true;});
   }
} FC_LOG_AND_RETHROW()

namespace {

/// Result of the wasm function in table entry 2.
constexpr uint64_t indirect_wasm_i32_result = 7;
/// Result of the wasm function in table entry 3.
constexpr uint64_t indirect_wasm_i64_result = 11;

/// Table entries 0 and 1 are the host functions is_account (i32 result) and current_receiver (i64 result); entries 2
/// and 3 are wasm functions with i32 and i64 results. Each action calls one entry through call_indirect and returns
/// the result as 8 bytes.
const char call_indirect_result_type_wast[] = R"=====(
(module
 (import "env" "set_action_return_value" (func $set_action_return_value (param i32 i32)))
 (import "env" "is_account" (func $is_account (param i64) (result i32)))
 (import "env" "current_receiver" (func $current_receiver (result i64)))
 (type $i64_to_i32 (func (param i64) (result i32)))
 (type $i64_to_i64 (func (param i64) (result i64)))
 (type $to_i32 (func (result i32)))
 (type $to_i64 (func (result i64)))
 (memory 1)
 (table 4 anyfunc)
 (elem (i32.const 0) $is_account $current_receiver $wasm_i32 $wasm_i64)
 (func $wasm_i32 (type $to_i32) (result i32) (i32.const 7))
 (func $wasm_i64 (type $to_i64) (result i64) (i64.const 11))
 (export "apply" (func $apply))
 (func $apply (param $receiver i64) (param $account i64) (param $action i64)
  (if (i64.eq (get_local $action) (i64.const 0))
   (then (i64.store (i32.const 0) (call_indirect (type $i64_to_i64) (get_local $receiver) (i32.const 0)))))
  (if (i64.eq (get_local $action) (i64.const 1))
   (then (i32.store (i32.const 0) (call_indirect (type $to_i32) (i32.const 1)))))
  (if (i64.eq (get_local $action) (i64.const 2))
   (then (i64.store (i32.const 0) (call_indirect (type $to_i64) (i32.const 2)))))
  (if (i64.eq (get_local $action) (i64.const 3))
   (then (i32.store (i32.const 0) (call_indirect (type $to_i32) (i32.const 3)))))
  (if (i64.eq (get_local $action) (i64.const 4))
   (then (i64.store (i32.const 0)
                    (i64.extend_u/i32 (call_indirect (type $i64_to_i32) (get_local $receiver) (i32.const 0))))))
  (if (i64.eq (get_local $action) (i64.const 5))
   (then (i64.store (i32.const 0) (call_indirect (type $to_i64) (i32.const 1)))))
  (if (i64.eq (get_local $action) (i64.const 6))
   (then (i64.store (i32.const 0) (i64.extend_u/i32 (call_indirect (type $to_i32) (i32.const 2))))))
  (if (i64.eq (get_local $action) (i64.const 7))
   (then (i64.store (i32.const 0) (call_indirect (type $to_i64) (i32.const 3)))))
  (call $set_action_return_value (i32.const 0) (i32.const 8))
 )
)
)=====";

/// Actions of call_indirect_result_type_wast, by the raw value of the action name.
enum class indirect_call : uint64_t {
   host_i32_as_i64, ///< is_account through a type with an i64 result
   host_i64_as_i32, ///< current_receiver through a type with an i32 result
   wasm_i32_as_i64, ///< the i32 wasm function through a type with an i64 result
   wasm_i64_as_i32, ///< the i64 wasm function through a type with an i32 result
   host_i32,        ///< is_account through its own type
   host_i64,        ///< current_receiver through its own type
   wasm_i32,        ///< the i32 wasm function through its own type
   wasm_i64,        ///< the i64 wasm function through its own type
};

} // namespace

// call_indirect checks the result type of the called function, for wasm and host functions, on every runtime
BOOST_AUTO_TEST_CASE_TEMPLATE( call_indirect_checks_result_type, T, validating_testers ) try {
   T chain;
   const name account = "indirect"_n;

   chain.create_accounts( {account} );
   chain.produce_block();
   chain.set_code(account, call_indirect_result_type_wast);
   chain.produce_block();

   // Return values of the actions the validating node applies, by transaction id
   std::map<transaction_id_type, bytes> validator_results;
   const boost::signals2::scoped_connection validator_connection = chain.validating_node->applied_transaction().connect(
      [&](std::tuple<const transaction_trace_ptr&, const packed_transaction_ptr&> applied) {
         const transaction_trace_ptr& trace = std::get<0>(applied);
         if (!trace->action_traces.empty() && trace->action_traces.front().receiver == account)
            validator_results[trace->id] = trace->action_traces.front().return_value;
      });

   const auto make_transaction = [&](indirect_call call) {
      signed_transaction trx;
      trx.actions.emplace_back(vector<permission_level>{{account, config::active_name}}, account,
                               name(magic_enum::enum_integer(call)), bytes{});
      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key(account, "active"), chain.get_chain_id());
      return trx;
   };

   // A function type that differs only in the result type does not match
   for (const indirect_call call : {indirect_call::host_i32_as_i64, indirect_call::host_i64_as_i32,
                                    indirect_call::wasm_i32_as_i64, indirect_call::wasm_i64_as_i32}) {
      BOOST_TEST_CONTEXT(magic_enum::enum_name(call)) {
         signed_transaction trx = make_transaction(call);
         BOOST_CHECK_THROW(chain.push_transaction(trx), wasm_execution_error);
      }
      chain.produce_block();
   }

   // The function's own type matches, and both nodes return its result
   const std::array<std::pair<indirect_call, uint64_t>, 4> matching = {{
      {indirect_call::host_i32, 1}, // the receiver is an account
      {indirect_call::host_i64, account.to_uint64_t()},
      {indirect_call::wasm_i32, indirect_wasm_i32_result},
      {indirect_call::wasm_i64, indirect_wasm_i64_result},
   }};
   for (const auto& [call, expected] : matching) {
      BOOST_TEST_CONTEXT(magic_enum::enum_name(call)) {
         signed_transaction trx = make_transaction(call);
         const transaction_trace_ptr trace = chain.push_transaction(trx);
         chain.produce_block();
         BOOST_CHECK_EQUAL(fc::raw::unpack<uint64_t>(trace->action_traces.at(0).return_value), expected);
         BOOST_REQUIRE(validator_results.contains(trx.id()));
         BOOST_CHECK_EQUAL(fc::raw::unpack<uint64_t>(validator_results.at(trx.id())), expected);
      }
   }
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( protected_globals, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"gob"_n} );
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("gob"_n, global_protection_none_get_wast), fc::exception);
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("gob"_n, global_protection_some_get_wast), fc::exception);
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("gob"_n, global_protection_none_set_wast), fc::exception);
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("gob"_n, global_protection_some_set_wast), fc::exception);
   chain.produce_block();

   //sanity to make sure I got general binary construction okay
   chain.set_code("gob"_n, global_protection_okay_get_wasm);
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("gob"_n, global_protection_none_get_wasm), fc::exception);
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("gob"_n, global_protection_some_get_wasm), fc::exception);
   chain.produce_block();

   chain.set_code("gob"_n, global_protection_okay_set_wasm);
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("gob"_n, global_protection_some_set_wasm), fc::exception);
   chain.produce_block();
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( apply_export_and_signature, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"bbb"_n} );
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("bbb"_n, no_apply_wast), fc::exception);
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("bbb"_n, no_apply_2_wast), fc::exception);
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("bbb"_n, no_apply_3_wast), fc::exception);
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("bbb"_n, apply_wrong_signature_wast), fc::exception);
   chain.produce_block();
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( trigger_serialization_errors, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   const vector<uint8_t> proper_wasm = { 0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0e, 0x02, 0x60, 0x04, 0x7f, 0x7f, 0x7f,
                                         0x7f, 0x00, 0x60, 0x03, 0x7e, 0x7e, 0x7e, 0x00, 0x02, 0x0e, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x06,
                                         0x73, 0x68, 0x61, 0x32, 0x35, 0x36, 0x00, 0x00, 0x03, 0x02, 0x01, 0x01, 0x04, 0x04, 0x01, 0x70,
                                         0x00, 0x00, 0x05, 0x03, 0x01, 0x00, 0x20, 0x07, 0x09, 0x01, 0x05, 0x61, 0x70, 0x70, 0x6c, 0x79,
                                         0x00, 0x01, 0x0a, 0x0e, 0x01, 0x0c, 0x00, 0x41, 0x04, 0x41, 0x05, 0x41, 0x10, 0x41, 0x20, 0x10,
                                         0x00, 0x0b, 0x0b, 0x0b, 0x01, 0x00, 0x41, 0x04, 0x0b, 0x05, 0x68, 0x65, 0x6c, 0x6c, 0x6f };

   const vector<uint8_t> malformed_wasm = { 0x00, 0x61, 0x03, 0x0d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0d, 0x02, 0x60, 0x03, 0x7f, 0x7f, 0x7f,
                                            0x00, 0x60, 0x03, 0x7e, 0x7e, 0x7e, 0x00, 0x02, 0x0e, 0x01, 0x03, 0x65, 0x6e, 0x76, 0x06, 0x73,
                                            0x68, 0x61, 0x32, 0x38, 0x36, 0x00, 0x00, 0x03, 0x03, 0x01, 0x01, 0x04, 0x04, 0x01, 0x70, 0x00,
                                            0x00, 0x05, 0x03, 0x01, 0x00, 0x20, 0x07, 0x09, 0x01, 0x05, 0x61, 0x70, 0x70, 0x6c, 0x79, 0x00,
                                            0x01, 0x0a, 0x0c, 0x01, 0x0a, 0x00, 0x41, 0x04, 0x41, 0x05, 0x41, 0x10, 0x10, 0x00, 0x0b, 0x0b,
                                            0x0b, 0x01, 0x00, 0x41, 0x04, 0x0b, 0x05, 0x68, 0x65, 0x6c, 0x6c, 0x6f };

   chain.create_accounts( {"bbb"_n} );
   chain.produce_block();

   chain.set_code("bbb"_n, proper_wasm);
   BOOST_CHECK_THROW(chain.set_code("bbb"_n, malformed_wasm), wasm_serialization_error);
   chain.produce_block();
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( protect_injected, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"inj"_n} );
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("inj"_n, import_injected_wast), fc::exception);
   chain.produce_block();
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( import_signature, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"imp"_n} );
   chain.produce_block();

   BOOST_CHECK_THROW(chain.set_code("imp"_n, import_wrong_signature_wast), wasm_exception);
   chain.produce_block();
} FC_LOG_AND_RETHROW()

namespace {

/// Parameter count of the callee of `make_unreachable_wide_calls_wasm`.
constexpr uint32_t wide_callee_param_count = 1u << 17;
/// Number of calls `make_unreachable_wide_calls_wasm` makes to that callee in unreachable code.
constexpr uint32_t wide_callee_call_count = 1u << 17;
/// Upper bound on one validation of that module when each call costs constant time.
constexpr fc::microseconds unreachable_wide_calls_time_limit = fc::seconds(5);

/// Appends `value` to `out` as unsigned LEB128.
void append_varuint32(std::vector<uint8_t>& out, uint32_t value) {
   constexpr uint32_t payload_bits = 7;
   constexpr uint8_t  payload_mask = 0x7f;
   constexpr uint8_t  continuation = 0x80;
   do {
      uint8_t byte = value & payload_mask;
      value >>= payload_bits;
      if (value != 0)
         byte |= continuation;
      out.push_back(byte);
   } while (value != 0);
}

/// Appends a section with identifier `id` holding `contents` to `out`.
void append_section(std::vector<uint8_t>& out, uint8_t id, const std::vector<uint8_t>& contents) {
   out.push_back(id);
   append_varuint32(out, contents.size());
   out.insert(out.end(), contents.begin(), contents.end());
}

/// Builds a contract whose `apply` executes `unreachable`, then calls a function taking `wide_callee_param_count` i32
/// parameters `wide_callee_call_count` times.
std::vector<uint8_t> make_unreachable_wide_calls_wasm() {
   constexpr uint8_t type_section_id     = 1;
   constexpr uint8_t function_section_id = 3;
   constexpr uint8_t export_section_id   = 7;
   constexpr uint8_t code_section_id     = 10;
   constexpr uint8_t func_type_form      = 0x60;
   constexpr uint8_t i32_type            = 0x7f;
   constexpr uint8_t i64_type            = 0x7e;
   constexpr uint8_t no_result           = 0x00;
   constexpr uint8_t export_kind_func    = 0x00;
   constexpr uint8_t no_locals           = 0x00;
   constexpr uint8_t op_unreachable      = 0x00;
   constexpr uint8_t op_end              = 0x0b;
   constexpr uint8_t op_call             = 0x10;
   constexpr uint8_t apply_type          = 0;
   constexpr uint8_t wide_type           = 1;
   constexpr uint8_t wide_callee         = 0;
   constexpr uint8_t apply_function      = 1;
   constexpr std::string_view apply_name = "apply";

   std::vector<uint8_t> wasm = { 0x00, 'a', 's', 'm', 0x01, 0x00, 0x00, 0x00 };

   // type 0: (i64, i64, i64) -> (); type 1: (i32 x wide_callee_param_count) -> ()
   std::vector<uint8_t> types = { 2, func_type_form, 3, i64_type, i64_type, i64_type, no_result, func_type_form };
   append_varuint32(types, wide_callee_param_count);
   types.insert(types.end(), wide_callee_param_count, i32_type);
   types.push_back(no_result);
   append_section(wasm, type_section_id, types);

   // function 0: the wide callee; function 1: apply
   append_section(wasm, function_section_id, { 2, wide_type, apply_type });

   std::vector<uint8_t> exports = { 1, static_cast<uint8_t>(apply_name.size()) };
   exports.insert(exports.end(), apply_name.begin(), apply_name.end());
   exports.push_back(export_kind_func);
   exports.push_back(apply_function);
   append_section(wasm, export_section_id, exports);

   const std::vector<uint8_t> callee_body = { no_locals, op_unreachable, op_end };
   std::vector<uint8_t> apply_body = { no_locals, op_unreachable };
   for (uint32_t i = 0; i < wide_callee_call_count; ++i) {
      apply_body.push_back(op_call);
      apply_body.push_back(wide_callee);
   }
   apply_body.push_back(op_end);

   std::vector<uint8_t> code = { 2 };
   append_varuint32(code, callee_body.size());
   code.insert(code.end(), callee_body.begin(), callee_body.end());
   append_varuint32(code, apply_body.size());
   code.insert(code.end(), apply_body.begin(), apply_body.end());
   append_section(wasm, code_section_id, code);

   return wasm;
}

} // namespace

// Validating a call in unreachable code takes constant time whatever the callee's parameter count
BOOST_AUTO_TEST_CASE_TEMPLATE( unreachable_wide_calls, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"widecalls"_n} );
   chain.produce_block();

   const std::vector<uint8_t> wasm = make_unreachable_wide_calls_wasm();

   const fc::time_point setcode_start = fc::time_point::now();
   chain.set_code("widecalls"_n, wasm);
   const fc::microseconds setcode_elapsed = fc::time_point::now() - setcode_start;
   BOOST_CHECK_LT(setcode_elapsed.count(), unreachable_wide_calls_time_limit.count());

   // The validating node validates the module again when it applies the block
   const fc::time_point block_start = fc::time_point::now();
   chain.produce_block();
   const fc::microseconds block_elapsed = fc::time_point::now() - block_start;
   BOOST_CHECK_LT(block_elapsed.count(), unreachable_wide_calls_time_limit.count());

   const account_metadata_object& metadata =
      chain.control->db().template get<account_metadata_object, by_name>("widecalls"_n);
   const fc::sha256 code_hash =
      fc::sha256::hash(reinterpret_cast<const char*>(wasm.data()), static_cast<uint32_t>(wasm.size()));
   BOOST_CHECK_EQUAL(metadata.code_hash, code_hash);
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( mem_growth_memset, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"grower"_n} );
   chain.produce_block();

   action act;
   act.account = "grower"_n;
   act.name = ""_n;
   act.authorization = vector<permission_level>{{"grower"_n,config::active_name}};

   chain.set_code("grower"_n, memory_growth_memset_store);
   {
      signed_transaction trx;
      trx.actions.push_back(act);
      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key( "grower"_n, "active" ), chain.get_chain_id());
      chain.push_transaction(trx);
   }

   chain.produce_block();
   chain.set_code("grower"_n, memory_growth_memset_test);
   {
      signed_transaction trx;
      trx.actions.push_back(act);
      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key( "grower"_n, "active" ), chain.get_chain_id());
      chain.push_transaction(trx);
   }
} FC_LOG_AND_RETHROW()

INCBIN(fuzz1, "fuzz1.wasm");
INCBIN(fuzz2, "fuzz2.wasm");
INCBIN(fuzz3, "fuzz3.wasm");
INCBIN(fuzz4, "fuzz4.wasm");
INCBIN(fuzz5, "fuzz5.wasm");
INCBIN(fuzz6, "fuzz6.wasm");
INCBIN(fuzz7, "fuzz7.wasm");
INCBIN(fuzz8, "fuzz8.wasm");
INCBIN(fuzz9, "fuzz9.wasm");
INCBIN(fuzz10, "fuzz10.wasm");
INCBIN(fuzz11, "fuzz11.wasm");
INCBIN(fuzz12, "fuzz12.wasm");
INCBIN(fuzz13, "fuzz13.wasm");
INCBIN(fuzz14, "fuzz14.wasm");
INCBIN(fuzz15, "fuzz15.wasm");
//INCBIN(fuzz13, "fuzz13.wasm");
INCBIN(big_allocation, "big_allocation.wasm");
INCBIN(crash_section_size_too_big, "crash_section_size_too_big.wasm");
INCBIN(leak_no_destructor, "leak_no_destructor.wasm");
INCBIN(leak_readExports, "leak_readExports.wasm");
INCBIN(leak_readFunctions, "leak_readFunctions.wasm");
INCBIN(leak_readFunctions_2, "leak_readFunctions_2.wasm");
INCBIN(leak_readFunctions_3, "leak_readFunctions_3.wasm");
INCBIN(leak_readGlobals, "leak_readGlobals.wasm");
INCBIN(leak_readImports, "leak_readImports.wasm");
INCBIN(leak_wasm_binary_cpp_L1249, "leak_wasm_binary_cpp_L1249.wasm");
INCBIN(readFunctions_slowness_out_of_memory, "readFunctions_slowness_out_of_memory.wasm");
INCBIN(locals_yc, "locals-yc.wasm");
INCBIN(locals_s, "locals-s.wasm");
INCBIN(slowwasm_localsets, "slowwasm_localsets.wasm");
INCBIN(getcode_deepindent, "getcode_deepindent.wasm");
INCBIN(indent_mismatch, "indent-mismatch.wasm");
INCBIN(deep_loops_ext_report, "deep_loops_ext_report.wasm");
INCBIN(80k_deep_loop_with_ret, "80k_deep_loop_with_ret.wasm");
INCBIN(80k_deep_loop_with_void, "80k_deep_loop_with_void.wasm");

BOOST_AUTO_TEST_CASE_TEMPLATE( fuzz, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"fuzzy"_n} );
   chain.produce_block();

   {
      vector<uint8_t> wasm(gfuzz1Data, gfuzz1Data + gfuzz1Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   {
      vector<uint8_t> wasm(gfuzz2Data, gfuzz2Data + gfuzz2Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   {
      vector<uint8_t> wasm(gfuzz3Data, gfuzz3Data + gfuzz3Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   {
      vector<uint8_t> wasm(gfuzz4Data, gfuzz4Data + gfuzz4Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   {
      vector<uint8_t> wasm(gfuzz5Data, gfuzz5Data + gfuzz5Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   {
      vector<uint8_t> wasm(gfuzz6Data, gfuzz6Data + gfuzz6Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   {
      vector<uint8_t> wasm(gfuzz7Data, gfuzz7Data + gfuzz7Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   {
      vector<uint8_t> wasm(gfuzz8Data, gfuzz8Data + gfuzz8Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   {
      vector<uint8_t> wasm(gfuzz9Data, gfuzz9Data + gfuzz9Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   {
      vector<uint8_t> wasm(gfuzz10Data, gfuzz10Data + gfuzz10Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   {
      vector<uint8_t> wasm(gfuzz11Data, gfuzz11Data + gfuzz11Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   {
      vector<uint8_t> wasm(gfuzz12Data, gfuzz12Data + gfuzz12Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   {
      vector<uint8_t> wasm(gfuzz13Data, gfuzz13Data + gfuzz13Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   {
      vector<uint8_t> wasm(gfuzz14Data, gfuzz14Data + gfuzz14Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
      {
      vector<uint8_t> wasm(gfuzz15Data, gfuzz15Data + gfuzz15Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
   }
   /*  TODO: update wasm to have apply(...) then call, claim is that this
    *  takes 1.6 seconds under wavm...
   {
      auto start = fc::time_point::now();
      vector<uint8_t> wasm(gfuzz13Data, gfuzz13Data + gfuzz13Size);
      chain.set_code("fuzzy"_n, wasm);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), fc::exception);
      auto end = fc::time_point::now();
      edump((end-start));
   }
   */

   {
      vector<uint8_t> wasm(gbig_allocationData, gbig_allocationData + gbig_allocationSize);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      vector<uint8_t> wasm(gcrash_section_size_too_bigData, gcrash_section_size_too_bigData + gcrash_section_size_too_bigSize);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      vector<uint8_t> wasm(gleak_no_destructorData, gleak_no_destructorData + gleak_no_destructorSize);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      vector<uint8_t> wasm(gleak_readExportsData, gleak_readExportsData + gleak_readExportsSize);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      vector<uint8_t> wasm(gleak_readFunctionsData, gleak_readFunctionsData + gleak_readFunctionsSize);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      vector<uint8_t> wasm(gleak_readFunctions_2Data, gleak_readFunctions_2Data + gleak_readFunctions_2Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      vector<uint8_t> wasm(gleak_readFunctions_3Data, gleak_readFunctions_3Data + gleak_readFunctions_3Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      vector<uint8_t> wasm(gleak_readGlobalsData, gleak_readGlobalsData + gleak_readGlobalsSize);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      vector<uint8_t> wasm(gleak_readImportsData, gleak_readImportsData + gleak_readImportsSize);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      vector<uint8_t> wasm(gleak_wasm_binary_cpp_L1249Data, gleak_wasm_binary_cpp_L1249Data + gleak_wasm_binary_cpp_L1249Size);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      vector<uint8_t> wasm(greadFunctions_slowness_out_of_memoryData, greadFunctions_slowness_out_of_memoryData + greadFunctions_slowness_out_of_memorySize);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      vector<uint8_t> wasm(glocals_ycData, glocals_ycData + glocals_ycSize);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      vector<uint8_t> wasm(glocals_sData, glocals_sData + glocals_sSize);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      vector<uint8_t> wasm(gslowwasm_localsetsData, gslowwasm_localsetsData + gslowwasm_localsetsSize);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error);
   }
   {
      // Refused for its nesting, before its imports are resolved: it imports two names the host does not have.
      vector<uint8_t> wasm(gdeep_loops_ext_reportData, gdeep_loops_ext_reportData + gdeep_loops_ext_reportSize);
      BOOST_CHECK_EXCEPTION(chain.set_code("fuzzy"_n, wasm), wasm_serialization_error,
                            fc_exception_message_is("nested structures validation failure"));
   }
   {
      vector<uint8_t> wasm(g80k_deep_loop_with_retData, g80k_deep_loop_with_retData + g80k_deep_loop_with_retSize);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_exception);
   }
   {
      vector<uint8_t> wasm(g80k_deep_loop_with_voidData, g80k_deep_loop_with_voidData + g80k_deep_loop_with_voidSize);
      BOOST_CHECK_THROW(chain.set_code("fuzzy"_n, wasm), wasm_exception);
   }
   {
      vector<uint8_t> wasm(ggetcode_deepindentData, ggetcode_deepindentData + ggetcode_deepindentSize);
      chain.set_code( "fuzzy"_n, wasm );
   }
   {
      vector<uint8_t> wasm(gindent_mismatchData, gindent_mismatchData + gindent_mismatchSize);
      chain.set_code( "fuzzy"_n, wasm );
   }

   chain.produce_block();
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()

BOOST_AUTO_TEST_SUITE(wasm_part3_tests)

BOOST_AUTO_TEST_CASE_TEMPLATE( big_maligned_host_ptr, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"bigmaligned"_n} );
   chain.produce_block();

   string large_maligned_host_ptr_wast_f = fc::format_string(large_maligned_host_ptr, fc::mutable_variant_object()
                                              ("MAX_WASM_PAGES", sysio::chain::wasm_constraints::maximum_linear_memory/(64*1024))
                                              ("MAX_NAME_ARRAY", (sysio::chain::wasm_constraints::maximum_linear_memory-1)/sizeof(chain::account_name)));

   chain.set_code("bigmaligned"_n, large_maligned_host_ptr_wast_f.c_str());
   chain.produce_block();

   signed_transaction trx;
   action act;
   act.account = "bigmaligned"_n;
   act.name = ""_n;
   act.authorization = vector<permission_level>{{"bigmaligned"_n,config::active_name}};
   trx.actions.push_back(act);
   chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "bigmaligned"_n, "active" ), chain.get_chain_id());
   chain.push_transaction(trx);
   chain.produce_block();
} FC_LOG_AND_RETHROW()

template<typename T>
void test_depth(setup_policy policy) {
   T t(flat_set<account_name>{}, {}, policy);

   t.produce_block();
   t.create_accounts( {"depth"_n} );
   t.produce_block();

   signed_transaction trx;
   trx.actions.emplace_back(vector<permission_level>{{"depth"_n,config::active_name}}, "depth"_n, ""_n, bytes{});
   trx.actions[0].authorization = vector<permission_level>{{"depth"_n,config::active_name}};

    auto pushit = [&]() {
      t.produce_block();
      trx.signatures.clear();
      t.set_transaction_headers(trx);
      trx.sign(validating_tester::get_private_key("depth"_n, "active"), t.get_chain_id());
      t.push_transaction(trx);
   };

   //strictly wasm recursion to maximum_call_depth & maximum_call_depth+1
   string wasm_depth_okay = fc::format_string(depth_assert_wasm, fc::mutable_variant_object()
                                              ("MAX_DEPTH", sysio::chain::wasm_constraints::maximum_call_depth));
   t.set_code("depth"_n, wasm_depth_okay.c_str());
   pushit();

   string wasm_depth_one_over = fc::format_string(depth_assert_wasm, fc::mutable_variant_object()
                                              ("MAX_DEPTH", sysio::chain::wasm_constraints::maximum_call_depth+1));
   t.set_code("depth"_n, wasm_depth_one_over.c_str());
   BOOST_CHECK_THROW(pushit(), wasm_execution_error);

   //wasm recursion but call an intrinsic as the last function instead
   string intrinsic_depth_okay = fc::format_string(depth_assert_intrinsic, fc::mutable_variant_object()
                                              ("MAX_DEPTH", sysio::chain::wasm_constraints::maximum_call_depth));
   t.set_code("depth"_n, intrinsic_depth_okay.c_str());
   pushit();

   string intrinsic_depth_one_over = fc::format_string(depth_assert_intrinsic, fc::mutable_variant_object()
                                              ("MAX_DEPTH", sysio::chain::wasm_constraints::maximum_call_depth+1));
   t.set_code("depth"_n, intrinsic_depth_one_over.c_str());
   BOOST_CHECK_THROW(pushit(), wasm_execution_error);

   //add a float operation in the mix to ensure any injected softfloat call doesn't count against limit
   string wasm_float_depth_okay = fc::format_string(depth_assert_wasm_float, fc::mutable_variant_object()
                                              ("MAX_DEPTH", sysio::chain::wasm_constraints::maximum_call_depth));
   t.set_code("depth"_n, wasm_float_depth_okay.c_str());
   pushit();

   string wasm_float_depth_one_over = fc::format_string(depth_assert_wasm_float, fc::mutable_variant_object()
                                              ("MAX_DEPTH", sysio::chain::wasm_constraints::maximum_call_depth+1));
   t.set_code("depth"_n, wasm_float_depth_one_over.c_str());
   BOOST_CHECK_THROW(pushit(), wasm_execution_error);

}

BOOST_DATA_TEST_CASE( depth_tests, bdata::make({setup_policy::preactivate_feature_and_new_bios, setup_policy::full}), policy ) try {
   test_depth<savanna_validating_tester>(policy);
} FC_LOG_AND_RETHROW()

static char reset_memory_fail1_wast[] = R"======(
(module
 (memory 2)
 (func (export "apply") (param i64 i64 i64))
)
)======";

// In a previous version of sys-vm, this would leave
// memory incorrectly accessible to the next action.
static char reset_memory_fail2_wast[] = R"======(
(module
 (memory 2)
 (table 1 anyfunc)
 (func $apply (export "apply") (param i64 i64 i64))
 (elem (i32.const 1) $apply)
)
)======";

static char reset_memory_fail3_wast[] = R"======(
(module
 (memory 1)
 (func (export "apply") (param i64 i64 i64)
  (i64.store (i32.const 65536) (i64.const 0))
 )
)
)======";

BOOST_AUTO_TEST_CASE_TEMPLATE( reset_memory_fail, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"usemem"_n, "resetmem"_n, "accessmem"_n} );
   chain.produce_block();

   chain.set_code("usemem"_n, reset_memory_fail1_wast);
   chain.set_code("resetmem"_n, reset_memory_fail2_wast);
   chain.set_code("accessmem"_n, reset_memory_fail3_wast);
   chain.produce_block();

   auto pushit = [&](name acct) {
      signed_transaction trx;
      trx.actions.push_back({ { { acct, config::active_name } }, acct, ""_n, bytes() });
      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key( acct, "active" ), chain.get_chain_id());
      chain.push_transaction(trx);
   };
   pushit("usemem"_n);
   BOOST_CHECK_THROW(pushit("resetmem"_n), wasm_execution_error);
   BOOST_CHECK_THROW(pushit("accessmem"_n), wasm_execution_error);
   chain.produce_block();
} FC_LOG_AND_RETHROW()

// TODO: Update to use sys-vm once merged
BOOST_AUTO_TEST_CASE( code_size )  try {
   using namespace IR;
   using namespace Serialization;
   std::vector<U8> code_start = {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x07, 0x01, 0x60,
      0x03, 0x7e, 0x7e, 0x7e, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x09, 0x01,
      0x05, 0x61, 0x70, 0x70, 0x6c, 0x79, 0x00, 0x00, 0x0a, 0x8b, 0x80, 0x80,
      0x0a, 0x01, 0x86, 0x80, 0x80, 0x0a, 0x00
   };

   std::vector<U8> code_end = { 0x0b };

   std::vector<U8> code_function_body;
   code_function_body.insert(code_function_body.end(), wasm_constraints::maximum_code_size + 4, 0x01);

   std::vector<U8> code;
   code.insert(code.end(), code_start.begin(), code_start.end());
   code.insert(code.end(), code_function_body.begin(), code_function_body.end());
   code.insert(code.end(), code_end.begin(), code_end.end());

   Module module;
   Serialization::MemoryInputStream stream((const U8*)code.data(), code.size());
   BOOST_CHECK_THROW(WASM::serialize(stream, module), FatalSerializationException);

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE( billed_cpu_test ) try {

   fc::temp_directory tempdir;
   savanna_tester chain( tempdir, true );
   chain.execute_setup_policy( setup_policy::full );

   const resource_limits_manager& mgr = chain.control->get_resource_limits_manager();

   account_name acc = "asserter"_n;
   account_name user = "user"_n;
   chain.create_accounts( {acc, user} );
   chain.set_contract(acc, test_contracts::asserter_wasm(), test_contracts::asserter_abi());
   chain.produce_block();

   auto create_trx = [&](auto trx_max_ms) {
      signed_transaction trx;
      trx.actions.emplace_back( vector<permission_level>{{acc, config::active_name}},
                                assertdef {1, "Should Not Assert!"} );
      static int num_secs = 1;
      chain.set_transaction_headers( trx, ++num_secs ); // num_secs provides nonce
      trx.max_cpu_usage_ms = trx_max_ms;
      trx.sign( chain.get_private_key( acc, "active" ), chain.get_chain_id() );
      auto ptrx = std::make_shared<packed_transaction>(trx);
      auto fut = transaction_metadata::start_recover_keys( ptrx, chain.control->get_thread_pool(), chain.get_chain_id(), fc::microseconds::maximum(), transaction_metadata::trx_type::input );
      return fut.get();
   };

   auto push_trx = [&]( const transaction_metadata_ptr& trx, fc::time_point deadline,
                     uint32_t billed_cpu_time_us, bool explicit_billed_cpu_time ) {
      cpu_usage_t billed_cpu_us;
      if (explicit_billed_cpu_time)
         billed_cpu_us.insert(billed_cpu_us.end(), trx->packed_trx()->get_transaction().total_actions(), billed_cpu_time_us);
      auto r = chain.control->test_push_transaction( trx, deadline, fc::microseconds::maximum(), billed_cpu_us, explicit_billed_cpu_time );
      if( r->except_ptr ) std::rethrow_exception( r->except_ptr );
      return r;
   };

   auto ptrx = create_trx(0);
   if (chain.get_config().wasm_runtime != wasm_interface::vm_type::sys_vm_oc) {
      // no limits, just verifying trx works
      push_trx( ptrx, fc::time_point::maximum(), 0, false ); // non-explicit billing
   } else {
      // debug builds: sys-vm-oc LLVM 18 compilation can exceed max_transaction_cpu_usage
      // execute with explicit billing so it can take as long as needed
      push_trx( ptrx, fc::time_point::maximum(), config::default_min_transaction_cpu_usage, true );
   }

   // setup account acc with large limits
   chain.push_action( config::system_account_name, "setalimits"_n, config::system_account_name, fc::mutable_variant_object()
         ("account", user)
         ("ram_bytes", -1)
         ("net_weight", 19'999'999)
         ("cpu_weight", 19'999'999)
   );
   chain.push_action( config::system_account_name, "setalimits"_n, config::system_account_name, fc::mutable_variant_object()
         ("account", acc)
         ("ram_bytes", -1)
         ("net_weight", 9'999)
         ("cpu_weight", 9'999)
   );

   chain.produce_block();

   auto max_cpu_time_us = chain.control->get_global_properties().configuration.max_transaction_cpu_usage;
   auto min_cpu_time_us = chain.control->get_global_properties().configuration.min_transaction_cpu_usage;

   auto cpu_limit = mgr.get_account_cpu_limit(acc).first; // huge limit ~17s

   ptrx = create_trx(0);
   BOOST_CHECK_LT( max_cpu_time_us, cpu_limit ); // max_cpu_time_us has to be less than cpu_limit to actually test max and not account
   // indicate explicit billing at transaction max, max_cpu_time_us has to be greater than account cpu time
   push_trx( ptrx, fc::time_point::maximum(), max_cpu_time_us, true );
   chain.produce_block();

   cpu_limit = mgr.get_account_cpu_limit(acc).first;

   // do not allow to bill greater than chain configured max, objective failure even with explicit billing for over max
   ptrx = create_trx(0);
   BOOST_CHECK_LT( max_cpu_time_us + 1, cpu_limit ); // max_cpu_time_us+1 has to be less than cpu_limit to actually test max and not account
   // indicate explicit billing at max + 1
   BOOST_CHECK_EXCEPTION( push_trx( ptrx, fc::time_point::maximum(), max_cpu_time_us + 1, true ), tx_cpu_usage_exceeded,
                          [](const tx_cpu_usage_exceeded& e){ fc_exception_message_starts_with starts("billed");
                                                              fc_exception_message_contains contains("reached on chain max_transaction_cpu_usage");
                                                              return starts(e) && contains(e); } );

   // allow to bill at trx configured max
   ptrx = create_trx(5); // set trx max at 5ms
   BOOST_CHECK_LT( 5 * 1000, cpu_limit ); // 5ms has to be less than cpu_limit to actually test trx max and not account
   // indicate explicit billing at max
   push_trx( ptrx, fc::time_point::maximum(), 5 * 1000, true );
   chain.produce_block();

   cpu_limit = mgr.get_account_cpu_limit(acc).first; // update after last trx

   // do not allow to bill greater than trx configured max, objective failure even with explicit billing for over max
   ptrx = create_trx(5); // set trx max at 5ms
   BOOST_CHECK_LT( 5 * 1000 + 1, cpu_limit ); // 5ms has to be less than cpu_limit to actually test trx max and not account
   // indicate explicit billing at max + 1
   BOOST_CHECK_EXCEPTION( push_trx( ptrx, fc::time_point::maximum(), 5 * 1000 + 1, true ), tx_cpu_usage_exceeded,
                          [](const tx_cpu_usage_exceeded& e){ fc_exception_message_starts_with starts("billed");
                                                              fc_exception_message_contains contains("reached trx specified max_cpu_usage_ms");
                                                              return starts(e) && contains(e); } );

   // bill at minimum
   ptrx = create_trx(0);
   // indicate explicit billing at transaction minimum
   push_trx( ptrx, fc::time_point::maximum(), min_cpu_time_us, true );
   chain.produce_block();

   // do not allow to bill less than minimum
   ptrx = create_trx(0);
   // indicate explicit billing at minimum-1, objective failure even with explicit billing for under min
   BOOST_CHECK_EXCEPTION( push_trx( ptrx, fc::time_point::maximum(), min_cpu_time_us - 1, true ), transaction_exception,
                          fc_exception_message_is("cannot bill CPU time 99 less than the minimum of 100 us") );

   chain.push_action( config::system_account_name, "setalimits"_n, config::system_account_name, fc::mutable_variant_object()
         ("account", acc)
         ("ram_bytes", -1)
         ("net_weight", 75)
         ("cpu_weight", 75) // ~130ms
   );

   chain.produce_block();
   chain.produce_block( fc::days(1) ); // produce for one day to reset account cpu

   cpu_limit = mgr.get_account_cpu_limit_ex(acc).first.max;
   cpu_limit -= SYS_PERCENT( cpu_limit, 10 * config::percent_1 ); // transaction_context verifies within 10%, so subtract 10% out

   ptrx = create_trx(0);
   BOOST_CHECK_LT( cpu_limit, max_cpu_time_us );
   // indicate non-explicit billing at one less than our account cpu limit, will allow this trx to run, but only bills for actual use
   auto r = push_trx( ptrx, fc::time_point::maximum(), cpu_limit-1, false );
   BOOST_TEST( r->receipt->cpu_usage_us.size() == 1 );
   BOOST_CHECK_LT( r->receipt->cpu_usage_us.at(0).value, cpu_limit-1 ); // verify not billed at provided bill amount when explicit_billed_cpu_time=false

   chain.produce_block();
   chain.produce_block( fc::days(1) ); // produce for one day to reset account cpu

   ptrx = create_trx(0);
   BOOST_CHECK_LT( cpu_limit+1, max_cpu_time_us ); // needs to be less or this just tests the same thing as max_cpu_time_us test above
   // indicate explicit billing at over our account cpu limit, not allowed
   cpu_limit = mgr.get_account_cpu_limit_ex(acc).first.max;
   BOOST_CHECK_EXCEPTION( push_trx( ptrx, fc::time_point::maximum(), cpu_limit+1, true ), tx_cpu_usage_exceeded,
                          fc_exception_message_starts_with("authorizing account 'asserter' has insufficient objective cpu resources for this transaction") );

   // leeway and subjective billing interaction tests
   auto leeway = fc::microseconds(config::default_subjective_cpu_leeway_us);
   chain.control->set_subjective_cpu_leeway(leeway);

   // Allow transaction with billed cpu less than 90% of (account cpu limit + leeway - subjective bill)
   chain.produce_block();
   chain.produce_block( fc::days(1) ); // produce for one day to reset account cpu
   ptrx = create_trx(0);
   uint32_t combined_cpu_limit = mgr.get_account_cpu_limit_ex(acc).first.max + leeway.count();
   fc::microseconds subjective_cpu_bill_us = leeway;
   chain.control->get_mutable_subjective_billing().reset();
   chain.control->get_mutable_subjective_billing().subjective_bill_failure({}, {{acc, {.cpu = subjective_cpu_bill_us}}},
                                                                           fc::time_point::now());
   uint32_t billed_cpu_time_us = SYS_PERCENT( (combined_cpu_limit - subjective_cpu_bill_us.count()), 89 *config::percent_1 );
   push_trx( ptrx, fc::time_point::maximum(), billed_cpu_time_us, false );

   // Allow transaction with billed cpu less than 90% of (account cpu limit + leeway) if subject bill is 0
   chain.control->set_subjective_cpu_leeway(leeway);
   chain.produce_block();
   chain.produce_block( fc::days(1) ); // produce for one day to reset account cpu
   ptrx = create_trx(0);
   combined_cpu_limit = mgr.get_account_cpu_limit_ex(acc).first.max + leeway.count();
   chain.control->get_mutable_subjective_billing().reset();
   subjective_cpu_bill_us = fc::microseconds{0};
   billed_cpu_time_us = SYS_PERCENT( combined_cpu_limit - subjective_cpu_bill_us.count(), 89 *config::percent_1 );
   push_trx( ptrx, fc::time_point::maximum(), billed_cpu_time_us, false );

   // Disallow transaction with billed cpu equal to 90% of (account cpu limit + leeway - subjective bill)
   chain.produce_block();
   chain.produce_block( fc::days(1) ); // produce for one day to reset account cpu
   ptrx = create_trx(0);
   cpu_limit = mgr.get_account_cpu_limit_ex(acc).first.max;
   combined_cpu_limit = cpu_limit + leeway.count();
   subjective_cpu_bill_us = fc::microseconds{cpu_limit};
   chain.control->get_mutable_subjective_billing().reset();
   chain.control->get_mutable_subjective_billing().subjective_bill_failure({}, {{acc, {.cpu = subjective_cpu_bill_us}}},
                                                                           fc::time_point::now());
   billed_cpu_time_us = SYS_PERCENT( combined_cpu_limit - subjective_cpu_bill_us.count(), 90 * config::percent_1 );
   ptrx->prev_accounts_billing = accounts_billing_t{{acc, {.cpu_usage_us = billed_cpu_time_us}}};
   BOOST_CHECK_EXCEPTION(push_trx( ptrx, fc::time_point::maximum(), billed_cpu_time_us, false ), tx_cpu_usage_exceeded,
                         [](const tx_cpu_usage_exceeded& e){ fc_exception_message_starts_with starts("estimated");
                                                             fc_exception_message_contains contains_reached("reached account cpu limit");
                                                             fc_exception_message_contains contains_subjective("with a subjective cpu of");
                                                             return starts(e) && contains_reached(e) && contains_subjective(e); } );

   // Disallow transaction with billed cpu greater 90% of (account cpu limit + leeway - subjective bill)
   subjective_cpu_bill_us = fc::microseconds{0};
   chain.control->get_mutable_subjective_billing().reset();
   billed_cpu_time_us = SYS_PERCENT( combined_cpu_limit - subjective_cpu_bill_us.count(), 91 * config::percent_1 );
   ptrx->prev_accounts_billing = accounts_billing_t{{acc, {.cpu_usage_us = billed_cpu_time_us}}};
   BOOST_CHECK_EXCEPTION(push_trx( ptrx, fc::time_point::maximum(), billed_cpu_time_us, false ), tx_cpu_usage_exceeded,
                         [](const tx_cpu_usage_exceeded& e){ fc_exception_message_starts_with starts("estimated");
                                                             fc_exception_message_contains contains_reached("reached account cpu limit");
                                                             fc_exception_message_contains contains_subjective("with a subjective cpu of (0 us)");
                                                             return starts(e) && contains_reached(e) && contains_subjective(e); } );

   // Test when cpu limit is 0
   chain.push_action( config::system_account_name, "setalimits"_n, config::system_account_name, fc::mutable_variant_object()
           ("account", acc)
           ("ram_bytes", -1)
           ("net_weight", 75)
           ("cpu_weight", 0)
   );

   chain.produce_block();
   chain.produce_block( fc::days(1) ); // produce for one day to reset account cpu

   // Allow transaction with billed cpu less than 90% of leeway subjective bill being 0 to run but fail it if no cpu is
   // provided by the transaction itself. Allowed to run by leeway but fail in the end.
   ptrx = create_trx(0);
   subjective_cpu_bill_us = fc::microseconds{0};
   chain.control->get_mutable_subjective_billing().reset();
   billed_cpu_time_us = SYS_PERCENT( leeway.count(), 89 *config::percent_1 );
   ptrx->prev_accounts_billing = accounts_billing_t{{acc, {.cpu_usage_us = billed_cpu_time_us}}};
   BOOST_CHECK_EXCEPTION(push_trx( ptrx, fc::time_point::maximum(), billed_cpu_time_us, false ), tx_cpu_usage_exceeded,
                         [](const tx_cpu_usage_exceeded& e){ fc_exception_message_starts_with starts("billed");
                                                             fc_exception_message_contains contains("exceeded the maximum");
                                                             return starts(e) && contains(e); } );

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE( more_billed_cpu_test ) try {
   tester chain( setup_policy::full, db_read_mode::SPECULATIVE );

   const resource_limits_manager& mgr = chain.control->get_resource_limits_manager();

   account_name acc = "asserter"_n;
   account_name user = "user"_n;
   chain.create_accounts( {acc, user} );
   chain.set_contract(acc, test_contracts::asserter_wasm(), test_contracts::asserter_abi());
   chain.produce_block();

   auto create_trx = [&](auto trx_max_ms) {
      signed_transaction trx;
      trx.actions.emplace_back( vector<permission_level>{{acc, config::active_name}}, // paid by contract
                                assertdef {1, "Should Not Assert!"} );
      trx.actions.emplace_back( vector<permission_level>{{user, config::active_name}}, // also paid by contract
                                assertdef {1, "Should Not Assert!"} );
      trx.actions.emplace_back( vector<permission_level>{{user, config::sysio_payer_name},{user, config::active_name}}, // paid by user
                                assertdef {1, "Should Not Assert!"} );
      static int num_secs = 1;
      chain.set_transaction_headers( trx, ++num_secs ); // num_secs provides nonce
      trx.max_cpu_usage_ms = trx_max_ms;
      trx.sign( chain.get_private_key( acc, "active" ), chain.control->get_chain_id() );
      trx.sign( chain.get_private_key( user, "active" ), chain.control->get_chain_id() );
      auto ptrx = std::make_shared<packed_transaction>(trx);
      auto fut = transaction_metadata::start_recover_keys( ptrx, chain.control->get_thread_pool(), chain.control->get_chain_id(), fc::microseconds::maximum(), transaction_metadata::trx_type::input );
      return fut.get();
   };

   auto push_trx = [&]( const transaction_metadata_ptr& trx, fc::time_point deadline,
                     const cpu_usage_t& billed_cpu_us, bool explicit_billed_cpu_time ) {
      auto r = chain.control->test_push_transaction( trx, deadline, fc::microseconds::maximum(), billed_cpu_us, explicit_billed_cpu_time );
      if( r->except_ptr ) std::rethrow_exception( r->except_ptr );
      return r;
   };

   auto ptrx = create_trx(0);

   transaction_trace_ptr trace;
   if (chain.get_config().wasm_runtime != wasm_interface::vm_type::sys_vm_oc) {
      // first call will load wasm, pausing timer
      trace = push_trx( ptrx, fc::time_point::maximum(), {}, false ); // non-explicit billing
      // timer is paused while loading the contract, so elapsed is larger than billed
      // total_cpu_usage_us includes rounded up values for each action, subtract out the rounding which can be more than the difference
      BOOST_TEST(trace->total_cpu_usage_us.value >= trace->action_traces.size());
      BOOST_TEST(trace->elapsed.count() >= trace->total_cpu_usage_us - trace->action_traces.size());
   } else {
      // debug builds: sys-vm-oc LLVM 18 compilation can exceed max_transaction_cpu_usage
      // execute with explicit billing so it can take as long as needed
      trace = push_trx( ptrx, fc::time_point::maximum(), cpu_usage_t{100, 100, 100}, true );
   }
   BOOST_TEST_REQUIRE(trace->action_traces.size() == 3u);

   chain.produce_block();
   chain.produce_block( fc::days(1) ); // produce for one day to reset account cpu/net

   auto acc_cpu_limit0  = mgr.get_account_cpu_limit_ex(acc, config::maximum_elastic_resource_multiplier).first;
   auto user_cpu_limit0 = mgr.get_account_cpu_limit_ex(user, config::maximum_elastic_resource_multiplier).first;
   auto acc_net_limit0  = mgr.get_account_net_limit_ex(acc, config::maximum_elastic_resource_multiplier).first;
   auto user_net_limit0 = mgr.get_account_net_limit_ex(user, config::maximum_elastic_resource_multiplier).first;

   ptrx = create_trx(0);
   // no limits, verify trace values
   trace = push_trx( ptrx, fc::time_point::maximum(), {}, false ); // non-explicit billing
   BOOST_TEST_MESSAGE(fc::json::to_pretty_string(trace));
   BOOST_TEST(trace->elapsed.count() > 1);
   BOOST_TEST(trace->net_usage == 343u);
   BOOST_TEST_REQUIRE(trace->action_traces.size() == 3u);
   wdump((trace->action_traces.at(0).elapsed));
   wdump((trace->action_traces.at(1).elapsed));
   wdump((trace->action_traces.at(2).elapsed));
   BOOST_TEST(trace->action_traces.at(0).elapsed.count() > 0);
   BOOST_TEST(trace->action_traces.at(1).elapsed.count() > 0);
   BOOST_TEST(trace->action_traces.at(2).elapsed.count() > 0);
   BOOST_TEST_REQUIRE(!!trace->action_traces.at(0).net_usage);
   BOOST_TEST_REQUIRE(!!trace->action_traces.at(1).net_usage);
   BOOST_TEST_REQUIRE(!!trace->action_traces.at(2).net_usage);
   BOOST_TEST_REQUIRE(!!trace->action_traces.at(0).cpu_usage_us);
   BOOST_TEST_REQUIRE(!!trace->action_traces.at(1).cpu_usage_us);
   BOOST_TEST_REQUIRE(!!trace->action_traces.at(2).cpu_usage_us);
   BOOST_TEST(trace->net_usage == std::ranges::fold_left(trace->action_traces, 0ul, [](uint64_t v, const action_trace& t) { return v + *t.net_usage; }));
   BOOST_TEST(*trace->action_traces.at(0).net_usage == 109u);
   BOOST_TEST(*trace->action_traces.at(1).net_usage == 109u);
   BOOST_TEST(*trace->action_traces.at(2).net_usage == 125u); // has two auths
   BOOST_TEST(trace->total_cpu_usage_us.value == std::ranges::fold_left(trace->action_traces, 0ul, [](uint64_t v, const action_trace& t) { return v + *t.cpu_usage_us; }));
   BOOST_TEST(trace->total_cpu_usage_us.value >= 100u);
   BOOST_TEST(*trace->action_traces.at(0).cpu_usage_us > 1u); // min billed trx time is 100
   BOOST_TEST(*trace->action_traces.at(1).cpu_usage_us > 1u);
   BOOST_TEST(*trace->action_traces.at(2).cpu_usage_us > 1u);
   // billed larger than elapsed because billed includes trx time distributed over the cpu_usage_us
   BOOST_TEST(trace->action_traces.at(0).cpu_usage_us->value >= trace->action_traces.at(0).elapsed.count());
   BOOST_TEST(trace->action_traces.at(1).cpu_usage_us->value >= trace->action_traces.at(1).elapsed.count());
   BOOST_TEST(trace->action_traces.at(2).cpu_usage_us->value >= trace->action_traces.at(2).elapsed.count());
   auto acc_cpu_limit1  = mgr.get_account_cpu_limit_ex(acc, config::maximum_elastic_resource_multiplier).first;
   auto user_cpu_limit1 = mgr.get_account_cpu_limit_ex(user, config::maximum_elastic_resource_multiplier).first;
   auto acc_net_limit1  = mgr.get_account_net_limit_ex(acc, config::maximum_elastic_resource_multiplier).first;
   auto user_net_limit1 = mgr.get_account_net_limit_ex(user, config::maximum_elastic_resource_multiplier).first;
   BOOST_TEST(acc_cpu_limit1.available >= acc_cpu_limit0.available - trace->action_traces.at(0).cpu_usage_us->value - trace->action_traces.at(1).cpu_usage_us->value);
   BOOST_TEST(user_cpu_limit1.available >= user_cpu_limit0.available - trace->action_traces.at(2).cpu_usage_us->value);
   BOOST_TEST(acc_net_limit1.available >= acc_net_limit0.available - *trace->action_traces.at(0).net_usage - *trace->action_traces.at(1).net_usage);
   BOOST_TEST(user_net_limit1.available >= user_net_limit0.available - *trace->action_traces.at(2).net_usage);

   chain.produce_block();
   chain.produce_block( fc::days(1) ); // produce for one day to reset account cpu/net

   acc_cpu_limit0  = mgr.get_account_cpu_limit_ex(acc, config::maximum_elastic_resource_multiplier).first;
   user_cpu_limit0 = mgr.get_account_cpu_limit_ex(user, config::maximum_elastic_resource_multiplier).first;
   acc_net_limit0  = mgr.get_account_net_limit_ex(acc, config::maximum_elastic_resource_multiplier).first;
   user_net_limit0 = mgr.get_account_net_limit_ex(user, config::maximum_elastic_resource_multiplier).first;

   ptrx = create_trx(0);
   // indicate explicit billing
   cpu_usage_t cpu_usage{321, 4242, 123};
   auto total_cpu = std::ranges::fold_left(cpu_usage, 0ul, std::plus());
   trace = push_trx( ptrx, fc::time_point::maximum(), cpu_usage, true );
   BOOST_TEST_MESSAGE(fc::json::to_pretty_string(trace));
   BOOST_TEST(trace->elapsed.count() > 1);
   BOOST_TEST(trace->net_usage == 343u);
   BOOST_TEST_REQUIRE(trace->action_traces.size() == 3u);
   BOOST_TEST(trace->action_traces.at(0).elapsed.count() > 0);
   BOOST_TEST(trace->action_traces.at(1).elapsed.count() > 0);
   BOOST_TEST(trace->action_traces.at(2).elapsed.count() > 0);
   BOOST_TEST_REQUIRE(!!trace->action_traces.at(0).net_usage);
   BOOST_TEST_REQUIRE(!!trace->action_traces.at(1).net_usage);
   BOOST_TEST_REQUIRE(!!trace->action_traces.at(2).net_usage);
   BOOST_TEST_REQUIRE(!!trace->action_traces.at(0).cpu_usage_us);
   BOOST_TEST_REQUIRE(!!trace->action_traces.at(1).cpu_usage_us);
   BOOST_TEST_REQUIRE(!!trace->action_traces.at(2).cpu_usage_us);
   BOOST_TEST(trace->net_usage == std::ranges::fold_left(trace->action_traces, 0ul, [](uint64_t v, const action_trace& t) { return v + *t.net_usage; }));
   BOOST_TEST(*trace->action_traces.at(0).net_usage == 109u);
   BOOST_TEST(*trace->action_traces.at(1).net_usage == 109u);
   BOOST_TEST(*trace->action_traces.at(2).net_usage == 125u); // has two auths
   BOOST_TEST(trace->total_cpu_usage_us.value == total_cpu);
   BOOST_TEST(*trace->action_traces.at(0).cpu_usage_us == cpu_usage[0]);
   BOOST_TEST(*trace->action_traces.at(1).cpu_usage_us == cpu_usage[1]);
   BOOST_TEST(*trace->action_traces.at(2).cpu_usage_us == cpu_usage[2]);
   acc_cpu_limit1  = mgr.get_account_cpu_limit_ex(acc, config::maximum_elastic_resource_multiplier).first;
   user_cpu_limit1 = mgr.get_account_cpu_limit_ex(user, config::maximum_elastic_resource_multiplier).first;
   acc_net_limit1  = mgr.get_account_net_limit_ex(acc, config::maximum_elastic_resource_multiplier).first;
   user_net_limit1 = mgr.get_account_net_limit_ex(user, config::maximum_elastic_resource_multiplier).first;
   BOOST_TEST(acc_cpu_limit1.available >= acc_cpu_limit0.available - trace->action_traces.at(0).cpu_usage_us->value - trace->action_traces.at(1).cpu_usage_us->value);
   BOOST_TEST(user_cpu_limit1.available >= user_cpu_limit0.available - trace->action_traces.at(2).cpu_usage_us->value);
   BOOST_TEST(acc_net_limit1.available >= acc_net_limit0.available - *trace->action_traces.at(0).net_usage - *trace->action_traces.at(1).net_usage);
   BOOST_TEST(user_net_limit1.available >= user_net_limit0.available - *trace->action_traces.at(2).net_usage);

   // bill at minimum
   auto min_cpu_time_us = chain.control->get_global_properties().configuration.min_transaction_cpu_usage;
   BOOST_TEST_REQUIRE(min_cpu_time_us == 100u);

   ptrx = create_trx(0);
   // indicate explicit billing at transaction minimum
   cpu_usage = {25, 25, 50};
   push_trx( ptrx, fc::time_point::maximum(), cpu_usage, true );
   chain.produce_block();

   // do not allow to bill less than minimum
   ptrx = create_trx(0);
   cpu_usage = {25, 25, 49};
   // indicate explicit billing at minimum-1, objective failure even with explicit billing for under min
   BOOST_CHECK_EXCEPTION( push_trx( ptrx, fc::time_point::maximum(), cpu_usage, true ), transaction_exception,
                          fc_exception_message_is("cannot bill CPU time 99 less than the minimum of 100 us") );

} FC_LOG_AND_RETHROW()

/**
 * various tests with wasm & 0 pages worth of memory
 */
BOOST_AUTO_TEST_CASE_TEMPLATE( zero_memory_pages, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"zero"_n} );
   chain.produce_block();

   signed_transaction trx;
   trx.actions.emplace_back(vector<permission_level>{{"zero"_n,config::active_name}}, "zero"_n, name(), bytes{});
   trx.actions[0].authorization = vector<permission_level>{{"zero"_n,config::active_name}};

   auto pushit = [&]() {
      chain.produce_block();
      trx.signatures.clear();
      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key("zero"_n, "active"), chain.get_chain_id());
      chain.push_transaction(trx);
   };

   //first, let's run another large memory contract just to prime the pump so to catch any
   //memory reinit faults.
   chain.set_code("zero"_n, misaligned_ref_wast);
   pushit();

   //contract w/ 0 pages that does nothing
   chain.set_code("zero"_n, zero_memory_do_nothing);
   pushit();

   //memory load with 0 pages of memory
   chain.set_code("zero"_n, zero_memory_load);
   BOOST_CHECK_THROW(pushit(), wasm_execution_error);

   //do an intrinsic with 0 pages of memory
   chain.set_code("zero"_n, zero_memory_intrinsic);
   BOOST_CHECK_THROW(pushit(), wasm_execution_error);

   //grow memory from 0 -> 1, should be able to access byte 0 now
   chain.set_code("zero"_n, zero_memory_grow);
   pushit();

   //grow memory from 0 -> 1, should be unable to access byte 70K
   chain.set_code("zero"_n, zero_memory_grow_hi);
   BOOST_CHECK_THROW(pushit(), wasm_execution_error);

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( sysio_exit_in_start, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts( {"startexit"_n} );
   chain.produce_block();

   chain.set_code("startexit"_n, exit_in_start_wast);
   chain.produce_block();

   signed_transaction trx;
   action act;
   act.account = "startexit"_n;
   act.name = name();
   act.authorization = vector<permission_level>{{"startexit"_n,config::active_name}};
   trx.actions.push_back(act);
   chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "startexit"_n, "active" ), chain.get_chain_id());
   chain.push_transaction(trx);
   chain.produce_block();
} FC_LOG_AND_RETHROW()

// memory.grow with a negative argument can shrink the available memory.
BOOST_AUTO_TEST_CASE_TEMPLATE( negative_memory_grow, T, validating_testers ) try {
   T chain;

   chain.produce_block();

   chain.create_accounts( {"negmemgrow"_n} );
   chain.produce_block();

   chain.set_code("negmemgrow"_n, negative_memory_grow_wast);
   chain.produce_block();

   {
   signed_transaction trx;
   action act;
   act.account = "negmemgrow"_n;
   act.name = name();
   act.authorization = vector<permission_level>{{"negmemgrow"_n,config::active_name}};
   trx.actions.push_back(act);

   chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "negmemgrow"_n, "active" ), chain.get_chain_id());
   chain.push_transaction(trx);
   chain.produce_block();
   }

   chain.set_code("negmemgrow"_n, negative_memory_grow_trap_wast);
   chain.produce_block();
   {
   signed_transaction trx;
   action act;
   act.account = "negmemgrow"_n;
   act.name = name();
   act.authorization = vector<permission_level>{{"negmemgrow"_n,config::active_name}};
   trx.actions.push_back(act);

   chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key( "negmemgrow"_n, "active" ), chain.get_chain_id());
   BOOST_CHECK_THROW(chain.push_transaction(trx), sysio::chain::wasm_execution_error);
   }

} FC_LOG_AND_RETHROW()

// This test is only applicable to Linux
#if defined(__linux__)
// Returns the number of memory mappings of the current process. Only works on Linux
static uint32_t get_num_memory_mappings() {
   std::string maps_file = "/proc/" + std::to_string(getpid()) + "/maps";
   std::ifstream maps_ifs(maps_file);
   if (!maps_ifs.is_open()) {
      return 0;
   }

   uint32_t num_mappings = 0;
   std::string line;
   while (std::getline(maps_ifs, line)) {
      num_mappings++;
   }
   return num_mappings;
}

BOOST_AUTO_TEST_CASE_TEMPLATE( memory_mapping_test, T, validating_testers ) try {
   T chain;

   static const std::string mem_map_wast_start = R"=====(
   (module
      (export "apply" (func $apply))
      (global i32 (i32.const
   )=====";
   static const std::string mem_map_wast_end = R"=====(
                               ))
      (func $apply (param i64) (param i64) (param i64)
      )
   )
   )=====";
   static const char* mem_map_abi = R"=====(
   {
      "version": "sysio::abi/1.2",
      "types": [],
      "structs": [{ "name": "dothedew", "base": "", "fields": [] }],
      "actions": [{ "name": "dothedew", "type": "dothedew", "ricardian_contract": ""}],
      "tables": [],
      "ricardian_clauses": []
   }
   )=====";

   // NODE_DADDY pays for the policy row it issues each contract below, so it funds those rows first.
   chain.expand_roa_policy(chain.NODE_DADDY, chain.NODE_DADDY, "0.0000 SYS", "0.0000 SYS", "0.5000 SYS", 0);
   chain.produce_block();

   auto num_mappings_before = get_num_memory_mappings();
   BOOST_CHECK_GT(num_mappings_before, 0U); // must be able to get number of memory mappings

   // num_contracts used to be 5000. It made CICD run over 8 minutues occasionally.
   // It does not need to be that big, a smaller of contracts should be sufficient
   // to make sure no memory leaks happen.
   constexpr uint32_t num_contracts = 2000; // number of contracts to deploy

   for (uint32_t i = 1; i < num_contracts; ++i) {
      std::stringstream ss;
      ss << "0x" << std::hex << i << "00000000";
      uint64_t name_value;
      ss >> name_value;
      auto acct = name(name_value);
      chain.create_accounts({acct}, false, true, false);
      chain.add_roa_policy(chain.NODE_DADDY, acct, "0.0001 SYS", "0.0001 SYS", "0.0200 SYS", 0, 0);

      std::string contract_wast = mem_map_wast_start + " " + std::to_string(i) + mem_map_wast_end;
      chain.set_code(acct, contract_wast.c_str());
      chain.set_abi(acct, mem_map_abi);

      chain.push_action(acct, "dothedew"_n, "sysio"_n, {});

      // do not put too many transactions in a single block
      if (i % 10 == 0 ) {
         chain.produce_block();
      }
   }

#if __has_feature(address_sanitizer)
   constexpr uint32_t margin_of_changes = 200;
#else
   constexpr uint32_t margin_of_changes = 50;
#endif
   auto num_mappings_now = get_num_memory_mappings();
   if (num_mappings_now > num_mappings_before) {
      BOOST_CHECK_LT(num_mappings_now - num_mappings_before, margin_of_changes);
   }
} FC_LOG_AND_RETHROW()
#endif // defined(__linux__)

BOOST_AUTO_TEST_CASE_TEMPLATE( net_usage_tests, T, validating_testers ) try {
   T chain;

   int count = 0;
   auto check = [&](int coderepeat, int max_net_usage)-> bool {
      account_name account{"f.tests"_n.to_uint64_t() + (count++) * 16};
      chain.create_accounts({account});

      std::string code = R"=====(
   (module
   (import "env" "require_auth" (func $require_auth (param i64)))
   (import "env" "sysio_assert_message" (func $sysio_assert_message (param i32 i32)))
   (func $sysio_assert (param $cond i32) (param $msg i32) (local $len i32)
    (if (i32.eqz (get_local $cond)) (then
     (block $done (loop $scan
      (br_if $done (i32.eqz (i32.load8_u (i32.add (get_local $msg) (get_local $len)))))
      (set_local $len (i32.add (get_local $len) (i32.const 1)))
      (br $scan)))
     (call $sysio_assert_message (get_local $msg) (get_local $len)))))
      (table 0 anyfunc)
      (memory $0 1)
      (export "apply" (func $apply))
      (func $i64_trunc_u_f64 (param $0 f64) (result i64) (i64.trunc_u/f64 (get_local $0)))
      (func $test (param $0 i64))
      (func $apply (param $0 i64)(param $1 i64)(param $2 i64)
      )=====";
      for (int i = 0; i < coderepeat; ++i) {
         code += "(call $test (call $i64_trunc_u_f64 (f64.const 1)))\n";
      }
      code += "))";
      chain.produce_block();
      signed_transaction trx;
      auto wasm = ::sysio::chain::wast_to_wasm(code);
      trx.actions.emplace_back( vector<permission_level>{{account,config::active_name}},
                              setcode{
                                 .account    = account,
                                 .vmtype     = 0,
                                 .vmversion  = 0,
                                 .code       = bytes(wasm.begin(), wasm.end())
                              });
      chain.set_transaction_headers(trx);
      if (max_net_usage) trx.max_net_usage_words = max_net_usage;
      trx.sign( chain.get_private_key( account, "active" ), chain.get_chain_id()  );
      try {
         packed_transaction ptrx(trx);
         chain.push_transaction(ptrx);
         chain.produce_block();
         return true;
      } catch (tx_net_usage_exceeded &) {
         return false;
      } catch (transaction_exception &) {
         return false;
      }
   };
   BOOST_REQUIRE_EQUAL(true, check(1024, 0)); // default behavior
   BOOST_REQUIRE_EQUAL(false, check(1024, 100)); // transaction max_net_usage too small
   BOOST_REQUIRE_EQUAL(false, check(config::default_max_block_net_usage+1, 0)); // larger than global maximum

} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE_TEMPLATE( weighted_net_usage_tests, T, validating_testers ) try {
   T chain;

   account_name account = "f.tests"_n;
   account_name acc2 = "acc2"_n;
   chain.create_accounts({account, acc2});
   int ver = 0;
   auto check = [&](int coderepeat)-> bool {
      std::string code = R"=====(
   (module
   (import "env" "require_auth" (func $require_auth (param i64)))
   (import "env" "sysio_assert_message" (func $sysio_assert_message (param i32 i32)))
   (func $sysio_assert (param $cond i32) (param $msg i32) (local $len i32)
    (if (i32.eqz (get_local $cond)) (then
     (block $done (loop $scan
      (br_if $done (i32.eqz (i32.load8_u (i32.add (get_local $msg) (get_local $len)))))
      (set_local $len (i32.add (get_local $len) (i32.const 1)))
      (br $scan)))
     (call $sysio_assert_message (get_local $msg) (get_local $len)))))
      (table 0 anyfunc)
      (memory $0 1)
      (export "apply" (func $apply))
      (func $i64_trunc_u_f64 (param $0 f64) (result i64) (i64.trunc_u/f64 (get_local $0)))
      (func $test (param $0 i64))
      (func $apply (param $0 i64)(param $1 i64)(param $2 i64)
      )=====";
      for (int i = 0; i < coderepeat; ++i) {
         code += "(call $test (call $i64_trunc_u_f64 (f64.const ";
         code += (char)('0' + ver);
         code += ")))\n";
      }
      code += "))"; ver++;
      chain.produce_block();
      signed_transaction trx;
      auto wasm = ::sysio::chain::wast_to_wasm(code);
      trx.actions.emplace_back( vector<permission_level>{{account,config::sysio_payer_name},{account,config::active_name}},
                              setcode{
                                 .account    = account,
                                 .vmtype     = 0,
                                 .vmversion  = 0,
                                 .code       = bytes(wasm.begin(), wasm.end())
                              });
      chain.set_transaction_headers(trx);
      trx.sign( chain.get_private_key( account, "active" ), chain.get_chain_id()  );
      try {
         packed_transaction ptrx(trx);
         chain.push_transaction(ptrx );
         chain.produce_block();
         return true;
      } catch (tx_net_usage_exceeded &) {
         return false;
      }
   };
   BOOST_REQUIRE_EQUAL(true, check(128)); // no limits, should pass

   resource_limits_manager mgr = chain.control->get_mutable_resource_limits_manager();
   mgr.set_account_limits(account, -1, 1, -1, false); // set weight = 1 for account

   BOOST_REQUIRE_EQUAL(true, check(128));

   mgr.set_account_limits(acc2, -1, 100000000, -1, false); // set a big weight for other account
   BOOST_REQUIRE_EQUAL(false, check(128));

} FC_LOG_AND_RETHROW()

/// Replacing an account's only copy of a code removes its row. The instantiation cache drops the code at once when
/// it was first used in the replacing block, and otherwise once that block is irreversible.
BOOST_AUTO_TEST_CASE_TEMPLATE( setcode_replacement_evicts_cached_code, T, validating_testers ) try {
   T chain;
   const account_name account = "replaceable"_n;
   chain.create_account(account);
   chain.produce_block();

   const std::vector<uint8_t> replaced_wasm    = test_contracts::payloadless_wasm();
   const std::vector<uint8_t> replacement_wasm = test_contracts::noop_wasm();
   const digest_type replaced_hash =
      fc::sha256::hash(reinterpret_cast<const char*>(replaced_wasm.data()), replaced_wasm.size());
   const digest_type replacement_hash =
      fc::sha256::hash(reinterpret_cast<const char*>(replacement_wasm.data()), replacement_wasm.size());

   const std::vector<permission_level> auth{{account, config::active_name}};
   auto set_code_action = [&](const std::vector<uint8_t>& wasm) {
      return action(auth, setcode{.account   = account,
                                  .vmtype    = 0,
                                  .vmversion = 0,
                                  .code      = bytes(wasm.begin(), wasm.end())});
   };
   const action run_replaced(auth, account, "doit"_n, bytes{});
   auto push = [&](std::vector<action> actions) {
      signed_transaction trx;
      trx.actions = std::move(actions);
      chain.set_transaction_headers(trx);
      trx.sign(chain.get_private_key(account, "active"), chain.get_chain_id());
      chain.push_transaction(trx);
   };
   auto has_code_row = [&](const digest_type& hash) {
      return chain.control->db().template find<code_object, by_code_hash>(
                boost::make_tuple(hash, uint8_t{0}, uint8_t{0})) != nullptr;
   };
   auto is_cached = [&](const digest_type& hash) {
      return chain.control->get_wasm_interface().is_code_cached(hash, 0, 0);
   };

   // Set, run and replace in one transaction: the replaced row is created and removed in its undo session.
   push({set_code_action(replaced_wasm), run_replaced, set_code_action(replacement_wasm)});
   BOOST_TEST(!has_code_row(replaced_hash));
   BOOST_TEST(has_code_row(replacement_hash));
   BOOST_TEST(!is_cached(replaced_hash));
   chain.produce_block();

   // Set in one block, then run and replace in the next.
   push({set_code_action(replaced_wasm)});
   chain.produce_block();
   const uint32_t replacing_block = chain.control->head().block_num() + 1;
   push({run_replaced, set_code_action(replacement_wasm)});
   BOOST_TEST(!has_code_row(replaced_hash));
   BOOST_TEST(is_cached(replaced_hash));
   for (uint32_t i = 0; i < 10 && chain.last_irreversible_block_num() < replacing_block; ++i) {
      BOOST_TEST(is_cached(replaced_hash));
      chain.produce_block();
   }
   BOOST_REQUIRE_GE(chain.last_irreversible_block_num(), replacing_block);
   BOOST_TEST(!is_cached(replaced_hash));
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()

// Every runtime gives a transaction the same outcome.
BOOST_AUTO_TEST_SUITE(wasm_runtime_parity_tests)

namespace {

// Data segments that end past the module's initial memory: instantiation traps on every apply.
const char data_past_initial_memory_wast[] = R"=====(
(module
 (memory 0)
 (data (i32.const 0) "x")
 (func (export "apply") (param i64 i64 i64))
)
)=====";

const char data_past_initial_memory_then_grow_wast[] = R"=====(
(module
 (memory 0)
 (data (i32.const 0) "x")
 (func (export "apply") (param i64 i64 i64)
  (drop (grow_memory (i32.const 1)))
  (drop (i32.load8_u (i32.const 0)))
 )
)
)=====";

const char empty_data_past_initial_memory_wast[] = R"=====(
(module
 (memory 0)
 (data (i32.const 1) "")
 (func (export "apply") (param i64 i64 i64))
)
)=====";

// Data segments that end at the initial memory's end.
const char empty_data_at_initial_memory_end_wast[] = R"=====(
(module
 (memory 1)
 (data (i32.const 65536) "")
 (func (export "apply") (param i64 i64 i64))
)
)=====";

const char data_at_initial_memory_end_wast[] = R"=====(
(module
 (memory 1)
 (data (i32.const 65535) "x")
 (func (export "apply") (param i64 i64 i64)
  (if (i32.ne (i32.load8_u (i32.const 65535)) (i32.const 120)) (then (unreachable)))
 )
)
)=====";

// (module (global $g (mut i32) (i32.const 0)) (export "g" (global $g))
//         (func (export "apply") (param i64 i64 i64) (set_global $g (i32.const 1))))
// As binary: the WAST parser refuses to export a mutable global.
const std::vector<uint8_t> export_mutable_global_wasm = {
   0x00, 'a', 's', 'm', 0x01, 0x00, 0x00, 0x00,
   0x01, 0x07, 0x01, 0x60, 0x03, 0x7e, 0x7e, 0x7e, 0x00,                            // type: (i64, i64, i64) -> ()
   0x03, 0x02, 0x01, 0x00,                                                          // one function of type 0
   0x06, 0x06, 0x01, 0x7f, 0x01, 0x41, 0x00, 0x0b,                                  // global: mut i32 = 0
   0x07, 0x0d, 0x02, 0x05, 'a', 'p', 'p', 'l', 'y', 0x00, 0x00, 0x01, 'g', 0x03, 0x00, // export "apply" and "g"
   0x0a, 0x08, 0x01, 0x06, 0x00, 0x41, 0x01, 0x24, 0x00, 0x0b                       // set_global 0 (i32.const 1)
};

/// Appends `value` to `out` as an unsigned LEB128 of `width` bytes, padded as the binary format allows.
void append_leb128(std::vector<uint8_t>& out, uint32_t value, size_t width = 0) {
   size_t written = 0;
   do {
      uint8_t byte = value & 0x7f;
      value >>= 7;
      ++written;
      if(value || written < width)
         byte |= 0x80;
      out.push_back(byte);
   } while(value || written < width);
}

/// Appends a section with `id` and `payload` to `wasm`.
void append_section(std::vector<uint8_t>& wasm, uint8_t id, const std::vector<uint8_t>& payload) {
   wasm.push_back(id);
   append_leb128(wasm, payload.size());
   wasm.insert(wasm.end(), payload.begin(), payload.end());
}

/// Appends `name` to `out` as a length-prefixed byte string.
void append_name(std::vector<uint8_t>& out, std::string_view name) {
   append_leb128(out, name.size());
   out.insert(out.end(), name.begin(), name.end());
}

/// A module whose function 0 is apply with `body` (no locals, without the final end), with one memory page,
/// `extra_exports` after apply, `data` as its data section payload if any, and a custom section named `custom_name` if
/// not empty.
std::vector<uint8_t> make_apply_module(const std::vector<uint8_t>& body,
                                       const std::vector<std::string>& extra_exports = {},
                                       const std::vector<uint8_t>& data = {}, std::string_view custom_name = {}) {
   std::vector<uint8_t> wasm = { 0x00, 'a', 's', 'm', 0x01, 0x00, 0x00, 0x00 };
   append_section(wasm, 1, { 0x01, 0x60, 0x03, 0x7e, 0x7e, 0x7e, 0x00 }); // (i64, i64, i64) -> ()
   append_section(wasm, 3, { 0x01, 0x00 });
   append_section(wasm, 5, { 0x01, 0x00, 0x01 });
   std::vector<uint8_t> exports;
   append_leb128(exports, 1 + extra_exports.size());
   append_name(exports, "apply");
   exports.insert(exports.end(), { 0x00, 0x00 });
   for(const std::string& name : extra_exports) {
      append_name(exports, name);
      exports.insert(exports.end(), { 0x00, 0x00 });
   }
   append_section(wasm, 7, exports);
   std::vector<uint8_t> function = { 0x00 };
   function.insert(function.end(), body.begin(), body.end());
   function.push_back(0x0b);
   std::vector<uint8_t> code = { 0x01 };
   append_leb128(code, function.size());
   code.insert(code.end(), function.begin(), function.end());
   append_section(wasm, 10, code);
   if(!data.empty())
      append_section(wasm, 11, data);
   if(!custom_name.empty()) {
      std::vector<uint8_t> custom;
      append_name(custom, custom_name);
      custom.push_back(0x2a);
      append_section(wasm, 0, custom);
   }
   return wasm;
}

/// Traps unless the i32 on the stack is 42: i32.const 42, i32.ne, if, unreachable, end.
constexpr std::array<uint8_t, 7> trap_unless_42 = { 0x41, 0x2a, 0x47, 0x04, 0x40, 0x00, 0x0b };

/// Pushes an action with no data and no name to `account`, in a block of its own.
template<typename T>
void push_empty_action(T& chain, account_name account) {
   chain.produce_block();
   signed_transaction trx;
   trx.actions.push_back({{{account, config::active_name}}, account, name(), {}});
   chain.set_transaction_headers(trx);
   trx.sign(chain.get_private_key(account, "active"), chain.get_chain_id());
   chain.push_transaction(trx);
}

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
/// A validating tester that tiers every account's code up to sys-vm-oc, unless sys-vm-oc is the base runtime.
struct oc_tierup_tester {
   fc::temp_directory tempdir;
   savanna_validating_tester chain{tempdir,
                                   [](controller::config& cfg) {
                                      if(cfg.wasm_runtime != wasm_interface::vm_type::sys_vm_oc)
                                         cfg.sysvmoc_tierup = wasm_interface::vm_oc_enable::oc_all;
                                   },
                                   true};
   oc_tierup_tester() {
      chain.execute_setup_policy(setup_policy::full);
      chain.produce_block();
   }
};

/// Calls `push`, which runs code of `account`, until tier-up has compiled that code, then once more: the call that
/// finds the compiled code and the last one run it on sys-vm-oc. On sys-vm-oc as the base runtime every call does.
template<typename F>
void push_across_oc_tierup(validating_tester& chain, account_name account, F&& push) {
   push();
   if(chain.get_config().wasm_runtime != wasm_interface::vm_type::sys_vm_oc) {
      const digest_type code_hash = chain.control->db().get<account_metadata_object, by_name>(account).code_hash;
      const fc::time_point deadline = fc::time_point::now() + fc::seconds(60);
      while(!chain.control->get_wasm_interface().is_sys_vm_oc_tierup_compiled(code_hash)) {
         BOOST_REQUIRE_MESSAGE(fc::time_point::now() < deadline, "sys-vm-oc did not compile the code");
         std::this_thread::sleep_for(std::chrono::milliseconds(20));
         push();
      }
   }
   push();
}
#endif

} // namespace

BOOST_AUTO_TEST_CASE_TEMPLATE( data_beyond_initial_memory, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts({"datainit"_n});
   chain.produce_block();

   for(const char* wast : {data_past_initial_memory_wast, data_past_initial_memory_then_grow_wast,
                           empty_data_past_initial_memory_wast}) {
      chain.set_code("datainit"_n, wast);
      BOOST_CHECK_THROW(push_empty_action(chain, "datainit"_n), wasm_execution_error);
      BOOST_CHECK_THROW(push_empty_action(chain, "datainit"_n), wasm_execution_error);
   }
   for(const char* wast : {empty_data_at_initial_memory_end_wast, data_at_initial_memory_end_wast}) {
      chain.set_code("datainit"_n, wast);
      push_empty_action(chain, "datainit"_n);
      push_empty_action(chain, "datainit"_n);
   }
} FC_LOG_AND_RETHROW()

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
BOOST_AUTO_TEST_CASE( data_beyond_initial_memory_oc_tierup ) try {
   oc_tierup_tester t;
   t.chain.create_accounts({"datainit"_n});
   t.chain.set_code("datainit"_n, data_past_initial_memory_wast);
   push_across_oc_tierup(t.chain, "datainit"_n, [&] {
      BOOST_CHECK_THROW(push_empty_action(t.chain, "datainit"_n), wasm_execution_error);
   });
} FC_LOG_AND_RETHROW()
#endif

// call_indirect through a table entry whose function type differs from the expected one only in its result.
BOOST_AUTO_TEST_CASE_TEMPLATE( call_indirect_result_type_mismatch, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts({"indirect"_n});
   chain.produce_block();

   const std::vector<std::string> results = { "", "(result i32)", "(result i64)", "(result f32)", "(result f64)" };
   const std::vector<std::string> values  = { "", "(i32.const 7)", "(i64.const 7)", "(f32.const 7)", "(f64.const 7)" };
   auto make_code = [&](size_t callee, size_t expected) {
      std::stringstream ss;
      ss << "(module"
         << " (type $expected (func " << results[expected] << "))"
         << " (table 1 anyfunc)"
         << " (elem (i32.const 0) $callee)"
         << " (func $callee " << results[callee] << " " << values[callee] << ")"
         << " (func (export \"apply\") (param i64 i64 i64)"
         << "  (call_indirect $expected (i32.const 0))"
         << (results[expected].empty() ? "" : "  (drop)")
         << " )"
         << ")";
      return ss.str();
   };

   for(size_t callee = 0; callee < results.size(); ++callee) {
      for(size_t expected = 0; expected < results.size(); ++expected) {
         BOOST_TEST_CONTEXT("callee " << results[callee] << ", expected " << results[expected]) {
            chain.set_code("indirect"_n, make_code(callee, expected).c_str());
            if(callee == expected)
               push_empty_action(chain, "indirect"_n);
            else
               BOOST_CHECK_THROW(push_empty_action(chain, "indirect"_n), wasm_execution_error);
         }
      }
   }
} FC_LOG_AND_RETHROW()

// A module may export a mutable global.
BOOST_AUTO_TEST_CASE_TEMPLATE( export_mutable_global, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts({"mutglobal"_n});
   chain.produce_block();

   chain.set_code("mutglobal"_n, export_mutable_global_wasm);
   push_empty_action(chain, "mutglobal"_n);
   push_empty_action(chain, "mutglobal"_n);
} FC_LOG_AND_RETHROW()

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
// Tier-up runs the module on sys-vm-oc once it is compiled.
BOOST_AUTO_TEST_CASE( export_mutable_global_oc_tierup ) try {
   oc_tierup_tester t;
   t.chain.create_accounts({"mutglobal"_n});
   t.chain.set_code("mutglobal"_n, export_mutable_global_wasm);
   push_across_oc_tierup(t.chain, "mutglobal"_n, [&] {
      push_empty_action(t.chain, "mutglobal"_n);
   });
} FC_LOG_AND_RETHROW()
#endif

// A memory immediate whose alignment is encoded in more bytes than it needs.
BOOST_AUTO_TEST_CASE_TEMPLATE( padded_alignment_encoding, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts({"padalign"_n});
   chain.produce_block();

   auto make_body = [](uint32_t load_alignment) {
      std::vector<uint8_t> body = { 0x41, 0x00, 0x41, 0x2a, 0x36 }; // i32.const 0, i32.const 42, i32.store
      append_leb128(body, 2, 5);
      body.push_back(0x00);
      body.insert(body.end(), { 0x41, 0x00, 0x28 });                 // i32.const 0, i32.load
      append_leb128(body, load_alignment, 5);
      body.push_back(0x00);
      body.insert(body.end(), trap_unless_42.begin(), trap_unless_42.end());
      return body;
   };
   chain.set_code("padalign"_n, make_apply_module(make_body(2)));
   push_empty_action(chain, "padalign"_n);
   push_empty_action(chain, "padalign"_n);

   // Still no more than the natural alignment.
   BOOST_CHECK_THROW(chain.set_code("padalign"_n, make_apply_module(make_body(3))), wasm_exception);
} FC_LOG_AND_RETHROW()

// A data segment naming memory 1 initializes the module's one memory.
BOOST_AUTO_TEST_CASE_TEMPLATE( data_segment_memory_index, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts({"dataindex"_n});
   chain.produce_block();

   std::vector<uint8_t> body = { 0x41, 0x00, 0x2d, 0x00, 0x00 };                   // i32.load8_u of byte 0
   body.insert(body.end(), trap_unless_42.begin(), trap_unless_42.end());
   const std::vector<uint8_t> data = { 0x01, 0x01, 0x41, 0x00, 0x0b, 0x01, 0x2a }; // memory 1, offset 0: 42
   chain.set_code("dataindex"_n, make_apply_module(body, {}, data));
   push_empty_action(chain, "dataindex"_n);
   push_empty_action(chain, "dataindex"_n);
} FC_LOG_AND_RETHROW()

// Names may hold the code points U+D000 to U+D7FF, encoded with the lead byte 0xED; U+D800 and up are surrogates.
BOOST_AUTO_TEST_CASE_TEMPLATE( names_below_surrogates, T, validating_testers ) try {
   T chain;

   chain.produce_block();
   chain.create_accounts({"utfnames"_n});
   chain.produce_block();

   chain.set_code("utfnames"_n, make_apply_module({}, { "\xED\x9F\xBF" }, {}, "\xED\x80\x80"));
   push_empty_action(chain, "utfnames"_n);
   push_empty_action(chain, "utfnames"_n);

   BOOST_CHECK_THROW(chain.set_code("utfnames"_n, make_apply_module({}, { "\xED\xA0\x80" })), wasm_exception);
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
