#include <sysio/testing/tester.hpp>
#include <test_contracts.hpp>
#include <test_utils.hpp>
#include <boost/test/unit_test.hpp>
#include <sysio/chain/resource_limits.hpp>

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::testing;
using namespace test_utils;
using mvo = fc::mutable_variant_object;

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
namespace {

/// Pushes a testapi transaction that a completed sys-vm-oc compile interrupts, commits it in a block and returns its
/// trace. Requires that the interrupt fired. Its CPU is billed explicitly, as for a transaction of an applied block:
/// the only path that allows the interrupt.
///
/// The interrupt fires only while the action still runs on the base runtime, and no earlier than 500 ms after the
/// compile was queued (async_compile_complete's floor), so whether an action of a given length is interrupted depends
/// on the speed of the machine. Each attempt therefore runs an action twice as long, on testapi code deployed under a
/// new hash: code that is already compiled runs on sys-vm-oc from the start.
/// @param before_push called in each attempt once the code is deployed; it must not run testapi's code
transaction_trace_ptr push_interrupted_trx( savanna_validating_tester& t,
                                            const std::function<void()>& before_push = [](){} ) {
   const std::vector<uint8_t> base_wasm = test_contracts::test_api_wasm();
   constexpr int max_attempts = 3;
   unsigned long long bound = 20000; // checktime_failure runs bound^2 iterations; doubles per attempt

   for( int attempt = 0; attempt < max_attempts; ++attempt, bound *= 2 ) {
      // A trailing custom section (id 0, size 2, name len 1, 1-char name) keeps the behavior under a new code hash.
      //
      // The custom section deliberately has a zero-length payload after the name. That is legal
      // wasm, and the oc compile child deserializes it through wasm-jit's
      // serializeBytes(InputStream&,...), which must tolerate an empty (null-data) byte range --
      // under the ubsan CI build (-fno-sanitize-recover) a regression there kills the compile
      // child, the compile reports unknownfailure, and this test fails its fired-interrupt
      // requirement. Keep the payload empty so that coverage is exercised every run.
      std::vector<uint8_t> wasm = base_wasm;
      const uint8_t custom_section[] = { 0x00, 0x02, 0x01, static_cast<uint8_t>('A' + attempt) };
      wasm.insert( wasm.end(), std::begin(custom_section), std::end(custom_section) );
      t.set_code( "testapi"_n, wasm );
      t.produce_block();
      before_push();

      const auto pre_count = t.control->get_wasm_interface().get_sys_vm_oc_compile_interrupt_count();

      signed_transaction trx;
      action act;
      act.account = "testapi"_n;
      act.name = action_name(WASM_TEST_ACTION("test_checktime", "checktime_failure"));
      act.authorization = vector<permission_level>{{"testapi"_n, config::active_name}};
      act.data = fc::raw::pack( bound );
      trx.actions.push_back( act );
      t.set_transaction_headers( trx );
      trx.sign( t.get_private_key( "testapi"_n, "active" ), t.get_chain_id() );
      const auto total_actions = trx.total_actions();

      auto ptrx = std::make_shared<packed_transaction>( std::move(trx) );
      auto fut = transaction_metadata::start_recover_keys( std::move(ptrx), t.control->get_thread_pool(),
                                                           t.get_chain_id(), fc::microseconds::maximum(),
                                                           transaction_metadata::trx_type::input );
      auto trx_meta = fut.get();
      cpu_usage_t billed_cpu_us;
      billed_cpu_us.insert( billed_cpu_us.end(), total_actions, 1000u ); // explicit, within [min, max]
      transaction_trace_ptr trace =
         t.control->test_push_transaction( trx_meta, fc::time_point::now() + fc::seconds(60), fc::seconds(60),
                                           billed_cpu_us, /*explicit_bill*/ true );
      if( trace->except_ptr ) std::rethrow_exception( trace->except_ptr );
      if( trace->except ) throw *trace->except;

      const auto post_count = t.control->get_wasm_interface().get_sys_vm_oc_compile_interrupt_count();
      t.produce_block(); // commit the pending block containing the transaction

      if( post_count == pre_count + 1 )
         return trace;
      ilog("oc compile interrupt did not fire at bound {}; retrying with a longer action", bound);
   }

   BOOST_FAIL( "oc compile interrupt did not fire within " << max_attempts << " attempts" );
   return {};
}

} // namespace
#endif

BOOST_AUTO_TEST_SUITE(sysvmoc_interrupt_tests)

BOOST_AUTO_TEST_CASE( wasm_interrupt_test ) { try {
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
   fc::temp_directory tempdir;
   constexpr bool use_genesis = true;
   savanna_validating_tester t(
      tempdir,
      [&](controller::config& cfg) {
         cfg.sys_vm_oc_whitelist_suffixes.insert("testapi"_n);
         if (cfg.wasm_runtime != wasm_interface::vm_type::sys_vm_oc)
            cfg.sysvmoc_tierup = chain::wasm_interface::vm_oc_enable::oc_auto;
      },
      use_genesis
   );
   if( t.get_config().wasm_runtime == wasm_interface::vm_type::sys_vm_oc ) {
      // eos_vm_oc wasm_runtime does not tier-up and completes compile before continuing execution.
      // A completely different test with different constraints would be needed to test with eos_vm_oc.
      // Since non-tier-up is not a normal valid nodeos runtime, just skip this test for eos_vm_oc.
      return;
   }
   t.execute_setup_policy( setup_policy::full );
   t.produce_block();

   t.create_account( "testapi"_n );
   t.set_code( "testapi"_n, test_contracts::test_api_wasm() );
   t.produce_block();

   auto pre_count = t.control->get_wasm_interface().get_sys_vm_oc_compile_interrupt_count();

   // Use an infinite executing action. When oc compile completes it will kill the action and restart it under
   // sysvmoc. That action will then fail when it hits the deadline.
   // The deadline has to be long enough for oc compile to complete and kill the non-oc executing transaction.
   // LLVM 18 compilation is slower than LLVM 11, requiring a larger deadline.
   BOOST_CHECK_THROW( push_trx( t, test_api_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                0, 150, 30000, true, fc::raw::pack(10000000000000000000ULL) ),
                      deadline_exception );

   auto post_count = t.control->get_wasm_interface().get_sys_vm_oc_compile_interrupt_count();

   // if post_count == pre_count, then likely that the deadline above was not long enough for oc compile to complete
   BOOST_TEST(post_count == pre_count + 1);

   BOOST_REQUIRE_EQUAL( t.validate(), true );
#endif
} FC_LOG_AND_RETHROW() }

// A transaction that a completed sys-vm-oc compile interrupts is undone, its dedup record included, and restarted. The
// restarted transaction must be recorded again, or it drops out of the dedup set on the interrupted node.
BOOST_AUTO_TEST_CASE( oc_interrupt_preserves_dedup_record ) { try {
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
   fc::temp_directory tempdir;
   constexpr bool use_genesis = true;
   savanna_validating_tester t(
      tempdir,
      [&](controller::config& cfg) {
         cfg.sys_vm_oc_whitelist_suffixes.insert("testapi"_n);
         if (cfg.wasm_runtime != wasm_interface::vm_type::sys_vm_oc)
            cfg.sysvmoc_tierup = chain::wasm_interface::vm_oc_enable::oc_auto;
      },
      use_genesis
   );
   if( t.get_config().wasm_runtime == wasm_interface::vm_type::sys_vm_oc ) {
      return; // eos_vm_oc does not tier-up; no interrupt path (see wasm_interrupt_test)
   }
   t.execute_setup_policy( setup_policy::full );
   t.produce_block();

   t.create_account( "testapi"_n );

   const transaction_trace_ptr trace = push_interrupted_trx( t );

   BOOST_CHECK( t.control->is_known_unexpired_transaction( trace->id ) );
#endif
} FC_LOG_AND_RETHROW() }

// A restarted transaction is checked against the NET its payer has at the pending block, like one that was not
// interrupted. testapi uses up its NET, has about half of it back 12 hours later, and then pays for the interrupted
// transaction.
BOOST_AUTO_TEST_CASE( oc_interrupt_preserves_payer_net_usage ) { try {
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
   fc::temp_directory tempdir;
   constexpr bool use_genesis = true;
   savanna_validating_tester t(
      tempdir,
      [&](controller::config& cfg) {
         cfg.sys_vm_oc_whitelist_suffixes.insert("testapi"_n);
         if (cfg.wasm_runtime != wasm_interface::vm_type::sys_vm_oc)
            cfg.sysvmoc_tierup = chain::wasm_interface::vm_oc_enable::oc_auto;
      },
      use_genesis
   );
   if( t.get_config().wasm_runtime == wasm_interface::vm_type::sys_vm_oc ) {
      return; // eos_vm_oc does not tier-up; no interrupt path (see wasm_interrupt_test)
   }
   t.execute_setup_policy( setup_policy::full );
   t.produce_block();

   t.create_accounts( {"testapi"_n, "noop"_n, "whale"_n} );
   t.set_code( "noop"_n, test_contracts::noop_wasm() );
   t.set_abi( "noop"_n, test_contracts::noop_abi() );
   t.produce_block();

   const resource_limits::resource_limits_manager& rl = t.control->get_resource_limits_manager();
   auto set_net_weight = [&]( account_name account, int64_t net_weight ) {
      int64_t ram_bytes = 0, current_net_weight = 0, cpu_weight = 0;
      rl.get_account_limits( account, ram_bytes, current_net_weight, cpu_weight );
      t.push_action( config::system_account_name, "setalimits"_n, config::system_account_name,
                     mvo()( "account", account )( "ram_bytes", ram_bytes )( "net_weight", net_weight )
                          ( "cpu_weight", cpu_weight ) );
      t.produce_block(); // the weight takes effect at the end of the block
   };

   // whale holds nearly all of the NET weight, which leaves testapi about net_limit bytes a day.
   constexpr int64_t net_limit = 900;
   constexpr uint32_t window_slots = config::account_net_usage_average_window_ms / config::block_interval_ms;
   set_net_weight( "whale"_n, 1'000'000'000'000'000 );
   const uint128_t net_in_window = static_cast<uint128_t>( rl.get_virtual_block_net_limit() ) * window_slots;
   set_net_weight( "testapi"_n, static_cast<int64_t>( net_limit * static_cast<uint128_t>( rl.get_total_net_weight() ) /
                                                      net_in_window ) );

   int64_t undecayed_net = 0; // NET left to testapi before any of its usage decays
   auto use_net_then_wait = [&]() {
      t.produce_block( fc::days(1) ); // the usage of an earlier attempt decays away
      t.push_action( "noop"_n, "nonce"_n,
                     vector<permission_level>{ {"testapi"_n, config::sysio_payer_name},
                                               {"testapi"_n, config::active_name} },
                     mvo()( "data", std::string( 730, 'x' ) ) );
      t.produce_block();
      t.produce_block( fc::hours(12) );
      undecayed_net = rl.get_account_net_limit( "testapi"_n ).first;
   };

   const transaction_trace_ptr trace = push_interrupted_trx( t, use_net_then_wait );

   BOOST_REQUIRE_GE( undecayed_net, 0 ); // -1 is unlimited NET
   // The transaction needed NET that only the decay gave back.
   BOOST_TEST( undecayed_net < static_cast<int64_t>( trace->net_usage ) );
   BOOST_REQUIRE_EQUAL( t.validate(), true );
#endif
} FC_LOG_AND_RETHROW() }

// A FAILED oc compile must not interrupt the executing transaction: there is no oc code to
// switch to, so the interrupt would only force a pointless restart on the baseline runtime --
// and worse. For a whitelisted account get_descriptor_for_code() un-blacklists the code and
// queues a fresh compile on the restart, so a persistently failing compile interrupts the
// restarted transaction again, exceeding the single interrupt-retry controller push_transaction
// allows; the transaction then fails with interrupt_oc_exception, which on a node applying a
// block means rejecting a valid block. (This is exactly how the ubsan CI failed before
// wasm-jit's serializeBytes tolerated empty user-section payloads: the sanitizer killed the
// compile child, the monitor reported unknownfailure, and the interrupt still fired.)
//
// Force a deterministic compile failure via the subjective generated-code size limit (enforced
// only for non-whitelisted accounts; payloadless generates far more than 1 KiB of native code,
// see sysvmoc_limits_tests/generated_code_size_limit) and run an action that spins until the
// deadline. The compile failure lands mid-execution; before the fix it fired the interrupt
// (observable as the interrupt count incrementing), with the fix the count must stay unchanged.
BOOST_AUTO_TEST_CASE( oc_compile_failure_does_not_interrupt ) { try {
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
   fc::temp_directory tempdir;
   constexpr bool use_genesis = true;
   savanna_validating_tester t(
      tempdir,
      [&](controller::config& cfg) {
         if (cfg.wasm_runtime != wasm_interface::vm_type::sys_vm_oc)
            cfg.sysvmoc_tierup = chain::wasm_interface::vm_oc_enable::oc_all; // tier up non-whitelisted accounts too
         // libtester resets all subjective compile limits; re-enable only the generated code
         // size limit, small enough that compiling payloadless always fails.
         cfg.sysvmoc_config.non_whitelisted_limits.cpu_limit.reset();
         cfg.sysvmoc_config.non_whitelisted_limits.vm_limit.reset();
         cfg.sysvmoc_config.non_whitelisted_limits.stack_size_limit.reset();
         cfg.sysvmoc_config.non_whitelisted_limits.generated_code_size_limit = 1024;
      },
      use_genesis
   );
   if( t.get_config().wasm_runtime == wasm_interface::vm_type::sys_vm_oc ) {
      // With sys-vm-oc as the base runtime the compile is synchronous and its failure surfaces
      // as wasm_execution_error (covered by sysvmoc_limits_tests); there is no interrupt path.
      return;
   }
   t.execute_setup_policy( setup_policy::full );
   t.produce_block();

   t.create_account( "payloadless"_n );
   t.set_code( "payloadless"_n, test_contracts::payloadless_wasm() );
   t.set_abi( "payloadless"_n, test_contracts::payloadless_abi() );
   t.produce_block();

   const auto pre_count = t.control->get_wasm_interface().get_sys_vm_oc_compile_interrupt_count();

   // doitforever spins until the block deadline below stops it; the failed compile result
   // arrives well within that window. Explicit cpu billing takes the applying-block path where
   // the oc interrupt is allowed.
   signed_transaction trx;
   action act;
   act.account = "payloadless"_n;
   act.name = "doitforever"_n;
   act.authorization = vector<permission_level>{{"payloadless"_n, config::active_name}};
   trx.actions.push_back( act );
   t.set_transaction_headers( trx );
   trx.sign( t.get_private_key( "payloadless"_n, "active" ), t.get_chain_id() );
   const auto total_actions = trx.total_actions();

   auto ptrx = std::make_shared<packed_transaction>( std::move(trx) );
   auto fut = transaction_metadata::start_recover_keys( std::move(ptrx), t.control->get_thread_pool(),
                                                        t.get_chain_id(), fc::microseconds::maximum(),
                                                        transaction_metadata::trx_type::input );
   auto trx_meta = fut.get();
   cpu_usage_t billed_cpu_us;
   billed_cpu_us.insert( billed_cpu_us.end(), total_actions, 1000u );

   BOOST_CHECK_THROW(
      ([&]() {
         auto res = t.control->test_push_transaction( trx_meta, fc::time_point::now() + fc::seconds(8),
                                                      fc::seconds(60), billed_cpu_us, /*explicit_bill*/ true );
         if( res->except_ptr ) std::rethrow_exception( res->except_ptr );
         if( res->except ) throw *res->except;
      })(),
      deadline_exception );

   const auto post_count = t.control->get_wasm_interface().get_sys_vm_oc_compile_interrupt_count();
   BOOST_TEST( post_count == pre_count );

   t.produce_block();
   BOOST_REQUIRE_EQUAL( t.validate(), true );
#endif
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_SUITE_END()
