#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#include <boost/test/unit_test.hpp>
#pragma GCC diagnostic pop

#include <fc/mock_time.hpp>
#include <fc/scoped_exit.hpp>
#include <sysio/testing/tester.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/apply_context.hpp>
#include <sysio/chain/wasm_interface.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <sysio/chain/s_root_extension.hpp>

#include <test_contracts.hpp>
#include <test_utils.hpp>
#include "savanna_cluster.hpp"

#include <magic_enum/magic_enum.hpp>

#include <algorithm>
#include <chrono>
#include <exception>
#include <future>
#include <iostream>
#include <vector>
#include <iterator>
#include <stdexcept>
#include <string>
#include <thread>

using namespace sysio;
using namespace sysio::chain::literals;
using namespace sysio::testing;
using namespace sysio::test_utils;
using namespace fc;
using fc::crypto::signing_purpose;

namespace {

/** Joins a test helper thread on all exits so unexpected exception paths report as test failures. */
auto join_thread_on_scope_exit(std::thread& thread) {
   return fc::make_scoped_exit([&thread]() {
      if (thread.joinable())
         thread.join();
   });
}

/** Installs the pause contract used by checktime_failure to keep WASM execution active. */
void setup_pause_contract(savanna_tester& tester) {
   tester.execute_setup_policy( setup_policy::full );
   tester.produce_block();
   tester.create_account( "pause"_n );
   tester.set_code( "pause"_n, test_contracts::test_api_wasm() );
   tester.produce_block();
}

constexpr uint32_t warmup_billed_cpu_us    = 1;      ///< the warm-up run's receipt CPU
constexpr uint32_t warmup_max_block_cpu_ms = 10'000; ///< the warm-up run's block time: ample for any first load

/**
 * Runs the pause contract once, before the timings a test measures. sys-vm-oc compiles a contract on its first run with
 * the billing timer paused: the compile is not billed, but it still takes from the push's block deadline.
 */
void warm_pause_contract(savanna_tester& tester) {
   push_trx( tester, test_pause_action<WASM_TEST_ACTION("test_checktime", "checktime_pass")>{},
             warmup_billed_cpu_us, UINT32_MAX, warmup_max_block_cpu_ms, true, {}, "pause"_n );
}

/**
 * A block `b` whose last transaction runs test_checktime::checktime_failure, which loops until it is stopped, and a
 * node `other` that has not applied it, with the test_api WASM cached.
 */
struct endless_trx_block_t {
   savanna_tester   t;
   savanna_tester   other;
   signed_block_ptr b;

   endless_trx_block_t() {
      auto block = t.produce_block();
      other.push_block(block);
      t.create_account( "testapi"_n );
      t.set_code( "testapi"_n, test_contracts::test_api_wasm() );
      block = t.produce_block();
      other.push_block(block);

      auto [trace, pass_b] = CALL_TEST_FUNCTION_WITH_BLOCK( t, "test_checktime", "checktime_pass", {});
      BOOST_REQUIRE_EQUAL( pass_b->transactions.size(), 1 );

      // Warm other without advancing its head; push_block aborts this pending transaction but keeps the WASM cached.
      auto warmup_trx = pass_b->transactions.back().trx.get_signed_transaction();
      other.push_transaction( warmup_trx, fc::time_point::maximum(), savanna_tester::DEFAULT_BILLED_CPU_TIME_US );

      // Make a copy of the valid block and swicth the checktime_pass transaction with checktime_failure
      auto copy_b = pass_b->clone();
      auto signed_tx = copy_b->transactions.back().trx.get_signed_transaction();
      auto& act = signed_tx.actions.back();
      constexpr chain::name checktime_fail_n{WASM_TEST_ACTION("test_checktime", "checktime_failure")};
      act.name = checktime_fail_n;
      act.data = fc::raw::pack(10000000000000000000ULL);
      // Re-sign the transaction
      signed_tx.signatures.clear();
      signed_tx.sign(t.get_private_key("testapi"_n, "active"), t.get_chain_id());
      // Replace the transaction
      auto new_packed_tx = packed_transaction(signed_tx);
      copy_b->transactions.back().trx = std::move(new_packed_tx);

      // Re-calculate the transaction merkle
      deque<digest_type> trx_digests;
      const auto& trxs = copy_b->transactions;
      for( const auto& a : trxs )
         trx_digests.emplace_back( a.digest() );
      copy_b->transaction_mroot = calculate_merkle( std::move(trx_digests) );
      // Re-sign the block
      copy_b->producer_signatures = {t.get_private_key(config::system_account_name, "active")
                                        .sign(copy_b->calculate_id(), signing_purpose::message)};
      b = signed_block::create_signed_block(std::move(copy_b));
   }
};

/// Engages the mock clock at the default genesis time. As the first base of a fixture, it is engaged before the
/// fixture's nodes start their threads and released after they stop.
struct mock_clock_t {
   fc::scoped_mock_clock clock{tester::default_genesis().initial_timestamp};
};

/// Two testers that read the mock clock.
struct mock_clock_testers_t : mock_clock_t {
   savanna_tester t;
   savanna_tester other;
};

/// A savanna cluster whose nodes read the mock clock.
struct mock_clock_cluster_t : mock_clock_t, savanna_cluster::cluster_t {};

/// Node A's head and node C's own branch after split_with_better_branch_on_c().
struct split_branches_t {
   block_id_type                 a_head;
   std::vector<signed_block_ptr> c_branch; ///< oldest block first; A has not received it
};

/// Partitions nodes C and D from A, then produces on A and on C, with later timestamps on C so that fork choice prefers
/// C's branch.
split_branches_t split_with_better_branch_on_c(savanna_cluster::cluster_t& cluster) {
   savanna_cluster::node_t& A = cluster._nodes[0];
   savanna_cluster::node_t& C = cluster._nodes[2];
   savanna_cluster::node_t& D = cluster._nodes[3];
   A.produce_blocks(4);

   cluster.set_partition({&C, &D});
   A.produce_blocks(3);

   const uint32_t c_first = C.head().block_num() + 1; // the first block of C's own branch
   C.produce_block();
   C.produce_block(fc::milliseconds(config::block_interval_ms * 14)); // later timestamps make C's branch the best
   C.produce_blocks(5);

   split_branches_t split{.a_head = A.head().id()};
   for (uint32_t n = c_first; n <= C.head().block_num(); ++n)
      split.c_branch.push_back(C.fetch_block_by_number(n));
   return split;
}

}

BOOST_AUTO_TEST_SUITE(checktime_tests)

/*************************************************************************************
 * checktime_tests test case
 *************************************************************************************/
BOOST_AUTO_TEST_CASE_TEMPLATE(checktime_pass_tests, T, validating_testers)  { try {
   T chain;

	chain.produce_block();
	chain.create_account( "testapi"_n );
	chain.produce_block();
	chain.set_code( "testapi"_n, test_contracts::test_api_wasm() );
	chain.produce_block();

   // test checktime_pass
   CALL_TEST_FUNCTION( chain, "test_checktime", "checktime_pass", {});

   BOOST_REQUIRE_EQUAL( chain.validate(), true );
} FC_LOG_AND_RETHROW() }

template<class T, typename Tester>
void call_test(Tester& test, T ac, uint32_t billed_cpu_time_us , uint32_t max_cpu_usage_ms, uint32_t max_block_cpu_ms,
               std::vector<char> payload = {}, name account = "testapi"_n, transaction_metadata::trx_type trx_type = transaction_metadata::trx_type::input ) {
   push_trx(test, ac, billed_cpu_time_us, max_cpu_usage_ms, max_block_cpu_ms, billed_cpu_time_us > 0, payload, account, trx_type);
   test.produce_block();
}

// requires asserter_wasm
transaction_trace_ptr push_dummy(base_tester& t, account_name from, const string& v, uint32_t billed_cpu_time_us) {
   // use reqauth for a normal action, this could be anything
   fc::variant pretty_trx = fc::mutable_variant_object()
      ("actions", fc::variants({
         fc::mutable_variant_object()
            ("account", name(config::system_account_name))
            ("name", "reqauth")
            ("authorization", fc::variants({
               fc::mutable_variant_object()
                  ("actor", from)
                  ("permission", name(config::active_name))
            }))
            ("data", fc::mutable_variant_object()
               ("from", from)
            ),
         // a passing assert carries `v`, which keeps each transaction unique
         fc::mutable_variant_object()
            ("account", name("asserter"))
            ("name", "procassert")
            ("authorization", fc::variants({
               fc::mutable_variant_object()
                  ("actor", from)
                  ("permission", name(config::active_name))
            }))
            ("data", fc::mutable_variant_object()
                ("condition", 1)
                ("message", "noop failed: " + v )
            )
         })
     );

   signed_transaction trx;
   abi_serializer::from_variant(pretty_trx, trx, t.get_resolver(), abi_serializer::create_yield_function( base_tester::abi_serializer_max_time ));
   t.set_transaction_headers(trx);

   trx.sign( t.get_private_key( from, "active" ), t.control->get_chain_id() );
   return t.push_transaction( trx, fc::time_point::maximum(), billed_cpu_time_us );
}

BOOST_AUTO_TEST_CASE_TEMPLATE( checktime_fail_tests, T, validating_testers ) { try {
   T t;
   t.produce_block();

   t.create_account( "asserter"_n );
   t.create_account( "testapi"_n );
   t.set_code( "testapi"_n, test_contracts::test_api_wasm() );
   t.set_contract( "asserter"_n, test_contracts::asserter_wasm(), test_contracts::asserter_abi() );
   t.produce_block();

   int64_t x; int64_t net; int64_t cpu;
   t.control->get_resource_limits_manager().get_account_limits( "testapi"_n, x, net, cpu );

   BOOST_CHECK_EXCEPTION( call_test( t, test_api_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                     5000, 200, 200, fc::raw::pack(10000000000000000000ULL) ),
                          deadline_exception, is_deadline_exception );

   BOOST_CHECK_EXCEPTION( call_test( t, test_api_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                     0, 200, 200, fc::raw::pack(10000000000000000000ULL) ),
                          tx_cpu_usage_exceeded, fc_exception_message_contains("reached on chain max_transaction_cpu_usage") );

   BOOST_CHECK_EXCEPTION( push_trx( t, test_api_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                    5000, 10, 200, false, fc::raw::pack(10000000000000000000ULL) ),
                          tx_cpu_usage_exceeded, fc_exception_message_contains("reached speculative executed adjusted trx max time") );

   uint32_t time_left_in_block_us = chain::config::default_max_block_cpu_usage - chain::config::default_min_transaction_cpu_usage;
   std::string dummy_string = "nonce";
   uint32_t increment = chain::config::default_max_transaction_cpu_usage / 3;
   for( auto i = 0; time_left_in_block_us > 2*increment; ++i ) {
      push_dummy( t, "testapi"_n, dummy_string + std::to_string(i), increment );
      time_left_in_block_us -= increment;
   }
   BOOST_CHECK_EXCEPTION( call_test( t, test_api_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                    0, 200, 200, fc::raw::pack(10000000000000000000ULL) ),
                          block_cpu_usage_exceeded, is_block_cpu_usage_exceeded );

   BOOST_REQUIRE_EQUAL( t.validate(), true );
} FC_LOG_AND_RETHROW() }

/// Pushes the endless block to `f.other`, and interrupts its endless transaction with `interrupt` while it runs.
void push_interrupting_the_endless_trx(endless_trx_block_t& f, controller::interrupt_t interrupt) {
   savanna_tester& other = f.other;
   const signed_block_ptr& b = f.b;
   // Wait for the warmed transaction's timer, skipping onblock's earlier WASM entry.
   std::promise<void> interrupt_start_promise;
   auto interrupt_start_future = interrupt_start_promise.get_future();
   std::promise<void> interrupt_ready_promise;
   auto interrupt_ready_future = interrupt_ready_promise.get_future();
   auto& substitute_apply = other.control->get_wasm_interface().substitute_apply;
   substitute_apply = [&](const digest_type&, uint8_t, uint8_t, apply_context& context) {
      if (context.get_receiver() == "testapi"_n) {
         interrupt_start_promise.set_value();
         // Block transactions have no deadline; do not enter WASM if the helper has already timed out.
         interrupt_ready_future.get();
      }
      return false;
   };
   auto reset_substitute_apply = fc::make_scoped_exit([&]() { substitute_apply = {}; });

   std::exception_ptr interrupt_thread_exception;
   std::thread th( [&]() {
      bool acknowledged = false;
      try {
         if (interrupt_start_future.wait_for(std::chrono::seconds(1)) != std::future_status::ready) {
            constexpr auto message = "Timed out waiting for block transaction execution";
            std::cerr << message << '\n';
            throw std::runtime_error(message);
         }
         interrupt_start_future.get();
         interrupt_ready_promise.set_value();
         acknowledged = true;
         std::this_thread::sleep_for( std::chrono::milliseconds(100) );
         other.control->interrupt_transaction(interrupt);
      } catch (...) {
         interrupt_thread_exception = std::current_exception();
         if (!acknowledged)
            interrupt_ready_promise.set_exception(interrupt_thread_exception);
      }
   } );
   auto thread_join_guard = join_thread_on_scope_exit(th);

   // apply block, caught in an "infinite" loop
   BOOST_CHECK_THROW( other.push_block(b), interrupt_exception);

   th.join();
   thread_join_guard.cancel();
   if (interrupt_thread_exception)
      std::rethrow_exception(interrupt_thread_exception);
}

// An apply-block interrupt, and a running_trx interrupt as the producer's timer makes, stop a running block
// transaction.
BOOST_AUTO_TEST_CASE( checktime_interrupt_test ) { try {
   for (const controller::interrupt_t interrupt : {controller::interrupt_t::apply_block_trx,
                                                   controller::interrupt_t::running_trx}) {
      BOOST_TEST_CONTEXT("interrupt " << magic_enum::enum_name(interrupt)) {
         endless_trx_block_t f;
         push_interrupting_the_endless_trx(f, interrupt);
      }
   }
} FC_LOG_AND_RETHROW() }

// An apply-block interrupt that no running transaction catches still stops the block application: the next
// transaction to start is interrupted.

// Between transactions: from the applied_transaction signal of the block's onblock, after its last checktime and
// before its own transaction starts.
BOOST_AUTO_TEST_CASE( apply_interrupt_between_transactions_stops_the_next ) { try {
   savanna_tester t;
   savanna_tester other;
   other.push_block(t.produce_block());
   t.create_account("interrupted"_n);
   const signed_block_ptr b = t.produce_block();
   BOOST_REQUIRE_EQUAL(b->transactions.size(), 1u);
   const block_id_type head_before = other.control->head().id();

   bool requested = false;
   boost::signals2::scoped_connection conn = other.control->applied_transaction().connect(
      [&](std::tuple<const transaction_trace_ptr&, const packed_transaction_ptr&> applied) {
         const transaction_trace_ptr& trace = std::get<0>(applied);
         if (!requested && !trace->action_traces.empty() && trace->action_traces.front().act.name == "onblock"_n) {
            requested = true;
            other.control->interrupt_transaction(controller::interrupt_t::apply_block_trx);
         }
      });
   BOOST_CHECK_THROW(other.push_block(b), interrupt_exception);
   conn.disconnect();
   BOOST_TEST(requested);
   BOOST_TEST(other.control->head().id() == head_before);

   // The block stays in the fork database, and the interrupt was consumed: applying again completes it.
   other.apply_blocks();
   BOOST_TEST(other.control->head().id() == b->calculate_id());
} FC_LOG_AND_RETHROW() }

// Before the application starts: requested after the pending block is aborted, while nothing runs, it stops the block
// application.
BOOST_AUTO_TEST_CASE( apply_interrupt_before_apply_stops_it ) { try {
   for (const controller::interrupt_t interrupt : {controller::interrupt_t::apply_block_trx,
                                                   controller::interrupt_t::all_trx}) {
      BOOST_TEST_CONTEXT("interrupt " << magic_enum::enum_name(interrupt)) {
         savanna_tester t;
         savanna_tester other;
         other.push_block(t.produce_block());
         const signed_block_ptr b = t.produce_block();
         const block_id_type b_id = b->calculate_id();
         const block_id_type head_before = other.control->head().id();

         other.control->accept_block(b_id, b);
         other.control->abort_block();
         other.control->interrupt_transaction(interrupt);
         BOOST_CHECK_THROW(other.control->apply_blocks({}, {}), interrupt_exception);
         BOOST_TEST(other.control->head().id() == head_before);

         other.apply_blocks();
         BOOST_TEST(other.control->head().id() == b->calculate_id());
      }
   }
} FC_LOG_AND_RETHROW() }

// Between blocks: from the accepted_block signal of the first of two blocks applied together.
BOOST_AUTO_TEST_CASE( apply_interrupt_between_blocks_stops_the_next_block ) { try {
   savanna_tester t;
   savanna_tester other;
   other.push_block(t.produce_block());
   const signed_block_ptr b1 = t.produce_block();
   const signed_block_ptr b2 = t.produce_block();
   const block_id_type b1_id = b1->calculate_id();
   const block_id_type b2_id = b2->calculate_id();

   bool requested = false;
   boost::signals2::scoped_connection conn =
      other.control->accepted_block().connect([&](const block_signal_params& accepted) {
         if (!requested && std::get<1>(accepted) == b1_id) {
            requested = true;
            other.control->interrupt_transaction(controller::interrupt_t::apply_block_trx);
         }
      });
   other.control->accept_block(b1_id, b1);
   other.control->accept_block(b2_id, b2);
   other.control->abort_block();
   BOOST_CHECK_THROW(other.control->apply_blocks({}, {}), interrupt_exception);
   conn.disconnect();
   BOOST_TEST(requested);
   BOOST_TEST(other.control->head().id() == b1_id);

   other.apply_blocks();
   BOOST_TEST(other.control->head().id() == b2_id);
} FC_LOG_AND_RETHROW() }

// An interrupt requested after the last transaction of an application that completes is spent by it: it does not stop
// the next one.
BOOST_AUTO_TEST_CASE( apply_interrupt_after_last_transaction_is_spent ) { try {
   savanna_tester t;
   savanna_tester other;
   other.push_block(t.produce_block());
   const signed_block_ptr b1 = t.produce_block();
   const signed_block_ptr b2 = t.produce_block();
   const block_id_type b1_id = b1->calculate_id();

   bool requested = false;
   boost::signals2::scoped_connection conn =
      other.control->accepted_block().connect([&](const block_signal_params& accepted) {
         if (!requested && std::get<1>(accepted) == b1_id) {
            requested = true;
            other.control->interrupt_transaction(controller::interrupt_t::apply_block_trx);
         }
      });
   other.push_block(b1);
   BOOST_TEST(requested);
   BOOST_TEST(other.control->head().id() == b1_id);

   // applied without aborting a pending block, so only the end of b1's application can have discarded the request
   const block_id_type b2_id = b2->calculate_id();
   other.control->accept_block(b2_id, b2);
   other.control->apply_blocks({}, {});
   BOOST_TEST(other.control->head().id() == b2_id);
} FC_LOG_AND_RETHROW() }

// An apply-block interrupt requested before the pending block is aborted does not stop the next block application.
BOOST_AUTO_TEST_CASE( apply_interrupt_before_abort_block_does_not_stop_apply ) { try {
   savanna_tester t;
   savanna_tester other;
   other.push_block(t.produce_block());
   const signed_block_ptr b = t.produce_block();

   other.control->interrupt_transaction(controller::interrupt_t::apply_block_trx);
   other.push_block(b); // aborts the pending block, then applies
   BOOST_TEST(other.control->head().id() == b->calculate_id());
} FC_LOG_AND_RETHROW() }

// A speculative or running_trx interrupt made while nothing runs leaves no request: the next block application
// completes.
BOOST_AUTO_TEST_CASE( interrupt_without_request_before_apply_does_not_stop_it ) { try {
   for (const controller::interrupt_t interrupt : {controller::interrupt_t::speculative_block_trx,
                                                   controller::interrupt_t::running_trx}) {
      BOOST_TEST_CONTEXT("interrupt " << magic_enum::enum_name(interrupt)) {
         savanna_tester t;
         savanna_tester other;
         other.push_block(t.produce_block());
         const signed_block_ptr b = t.produce_block();
         const block_id_type b_id = b->calculate_id();

         other.control->accept_block(b_id, b);
         other.control->abort_block();
         other.control->interrupt_transaction(interrupt);
         other.control->apply_blocks({}, {});
         BOOST_TEST(other.control->head().id() == b_id);
      }
   }
} FC_LOG_AND_RETHROW() }

// A requested apply-block interrupt does not interrupt speculative transactions.
BOOST_AUTO_TEST_CASE( apply_interrupt_spares_speculative_transactions ) { try {
   savanna_tester t;
   BOOST_REQUIRE(t.control->is_building_block()); // so the push below does not abort a block first

   t.control->interrupt_transaction(controller::interrupt_t::apply_block_trx);
   const transaction_trace_ptr trace = t.create_account("spared"_n);
   BOOST_TEST(!trace->except);
} FC_LOG_AND_RETHROW() }

// A deadline already passed stops the block application at its first transaction. It holds only for its call: the next
// one, with a deadline ahead, applies the block.
BOOST_AUTO_TEST_CASE( apply_deadline_passed_stops_apply ) { try {
   savanna_tester t;
   savanna_tester other;
   other.push_block(t.produce_block());
   t.create_account("applied"_n);
   const signed_block_ptr b = t.produce_block();
   BOOST_REQUIRE_EQUAL(b->transactions.size(), 1u);
   const block_id_type b_id = b->calculate_id();
   const block_id_type head_before = other.control->head().id();

   other.control->accept_block(b_id, b);
   other.control->abort_block();
   BOOST_CHECK_THROW(other.control->apply_blocks({}, {}, fc::time_point::now()), interrupt_exception);
   BOOST_TEST(other.control->head().id() == head_before);

   other.control->apply_blocks({}, {}, fc::time_point::now() + fc::hours(1));
   BOOST_TEST(other.control->head().id() == b_id);
} FC_LOG_AND_RETHROW() }

// A deadline that passes between transactions, here from the applied_transaction signal of the block's onblock, stops
// the next one to start.
BOOST_FIXTURE_TEST_CASE( apply_deadline_between_transactions_stops_the_next, mock_clock_testers_t ) { try {
   other.push_block(t.produce_block());
   t.create_account("interrupted"_n);
   const signed_block_ptr b = t.produce_block();
   BOOST_REQUIRE_EQUAL(b->transactions.size(), 1u);
   const block_id_type b_id = b->calculate_id();
   const block_id_type head_before = other.control->head().id();
   const fc::time_point deadline = fc::time_point::now() + fc::seconds(1);

   bool passed = false;
   boost::signals2::scoped_connection conn = other.control->applied_transaction().connect(
      [&](std::tuple<const transaction_trace_ptr&, const packed_transaction_ptr&> applied) {
         const transaction_trace_ptr& trace = std::get<0>(applied);
         if (!passed && !trace->action_traces.empty() && trace->action_traces.front().act.name == "onblock"_n) {
            passed = true;
            fc::mock_time_traits::set_now(deadline);
         }
      });
   other.control->accept_block(b_id, b);
   other.control->abort_block();
   BOOST_CHECK_THROW(other.control->apply_blocks({}, {}, deadline), interrupt_exception);
   conn.disconnect();
   BOOST_TEST(passed);
   BOOST_TEST(other.control->head().id() == head_before);

   other.control->apply_blocks({}, {});
   BOOST_TEST(other.control->head().id() == b_id);
} FC_LOG_AND_RETHROW() }

// An apply-block interrupt requested, or a deadline passed, before a fork switch stops it before the current branch is
// popped: the head stays on that branch, and the next application switches.
BOOST_FIXTURE_TEST_CASE( apply_interrupt_before_fork_switch_keeps_head, savanna_cluster::cluster_t ) { try {
   savanna_cluster::node_t& A = _nodes[0];
   savanna_cluster::node_t& C = _nodes[2];
   const split_branches_t split = split_with_better_branch_on_c(*this);
   const block_id_type a_head = split.a_head;

   // A receives C's branch without applying it
   for (const signed_block_ptr& b : split.c_branch)
      A.control->accept_block(b->calculate_id(), b);
   BOOST_REQUIRE(A.control->fork_db_head().id() == C.head().id());

   A.control->abort_block();
   BOOST_CHECK_EXCEPTION(A.control->apply_blocks({}, {}, fc::time_point::now()), interrupt_exception,
                         fc_exception_message_contains("switching forks"));
   BOOST_TEST(A.head().id() == a_head);

   A.control->interrupt_transaction(controller::interrupt_t::apply_block_trx);
   BOOST_CHECK_EXCEPTION(A.control->apply_blocks({}, {}), interrupt_exception,
                         fc_exception_message_contains("switching forks"));
   BOOST_TEST(A.head().id() == a_head);

   A.apply_blocks();
   BOOST_TEST(A.head().id() == C.head().id());
} FC_LOG_AND_RETHROW() }

// A fork switch whose last block fails validation re-applies the branch it popped. A deadline passed after the failing
// block's last transaction, or an interrupt requested while the branch is re-applied, does not stop that: the head
// returns to its branch and the validation error reaches the caller. (Aborting the failed block discards a request made
// before it fails.)
BOOST_AUTO_TEST_CASE( failed_fork_switch_restores_head_despite_interrupt_or_deadline ) { try {
   for (const bool by_deadline : {false, true}) {
      BOOST_TEST_CONTEXT((by_deadline ? "deadline" : "interrupt request")) {
         mock_clock_cluster_t     cluster;
         savanna_cluster::node_t& A = cluster._nodes[0];
         savanna_cluster::node_t& C = cluster._nodes[2];
         split_branches_t         split = split_with_better_branch_on_c(cluster);

         // C's last block, changed so that it still links to C's branch but fails validation after its trxs run
         mutable_block_ptr copy_b = split.c_branch.back()->clone();
         emplace_extension(copy_b->header_extensions, s_root_extension::extension_id(),
                           fc::raw::pack(s_root_extension()));
         copy_b->producer_signatures = {
            C.get_private_key(copy_b->producer, "active").sign(copy_b->calculate_id(), signing_purpose::message)};
         const signed_block_ptr bad = signed_block::create_signed_block(std::move(copy_b));
         split.c_branch.back() = bad;

         for (const signed_block_ptr& b : split.c_branch)
            A.control->accept_block(b->calculate_id(), b);
         BOOST_REQUIRE(A.control->fork_db_head().id() == bad->calculate_id());

         const fc::time_point deadline =
            by_deadline ? fc::time_point::now() + fc::seconds(1) : fc::time_point::maximum();
         bool failing = false; // the bad block's onblock, its only trx, has run
         bool stopped = false;
         boost::signals2::scoped_connection conn = A.control->applied_transaction().connect(
            [&](std::tuple<const transaction_trace_ptr&, const packed_transaction_ptr&> applied) {
               if (stopped)
                  return;
               if (std::get<0>(applied)->block_num == bad->block_num()) {
                  failing = true;
                  if (by_deadline) {
                     stopped = true;
                     fc::mock_time_traits::set_now(deadline);
                  }
               } else if (failing) { // the first trx of the re-applied branch
                  stopped = true;
                  A.control->interrupt_transaction(controller::interrupt_t::apply_block_trx);
               }
            });
         A.control->abort_block();
         BOOST_CHECK_EXCEPTION(A.control->apply_blocks({}, {}, deadline), fc::exception,
                               fc_exception_message_starts_with("Block ID does not match"));
         conn.disconnect();
         BOOST_TEST(stopped);
         BOOST_TEST(A.head().id() == split.a_head);
      }
   }
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE( checktime_speculative_max_trx_test ) { try {
   fc::temp_directory tempdir;
   auto conf_genesis = tester::default_config( tempdir );
   auto& cfg = conf_genesis.second.initial_configuration;

   cfg.max_block_cpu_usage        = 350'000;
   cfg.max_transaction_cpu_usage  = 150'000;
   cfg.min_transaction_cpu_usage  = 1;

   savanna_tester t( conf_genesis.first, conf_genesis.second );
   setup_pause_contract( t );
   warm_pause_contract( t );

   BOOST_CHECK_EXCEPTION( push_trx( t, test_pause_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                    0, 25, 500, false, fc::raw::pack(10000000000000000000ULL), "pause"_n ),
                          tx_cpu_usage_exceeded, fc_exception_message_contains("reached node configured max-transaction-time") );

   auto before = fc::time_point::now();
   // test case where max-transaction-time = -1, UINT32_MAX is converted to fc::microseconds::maximum() in push_trx
   // Verify restricted to 150ms (on-chain max_transaction_cpu_usage)
   BOOST_CHECK_EXCEPTION( push_trx( t, test_pause_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                     100000, UINT32_MAX, 10000, false, fc::raw::pack(10000000000000000000ULL), "pause"_n ),
                          tx_cpu_usage_exceeded, fc_exception_message_contains("reached on chain max_transaction_cpu_usage 150000us") );
   auto after = fc::time_point::now();
   auto dur = (after - before).count();
   BOOST_CHECK_MESSAGE( dur >= 150'000, "elapsed " << dur << "us" );
   BOOST_CHECK_MESSAGE( dur < 350'000, "elapsed " << dur << "us" ); // Should not run to block_cpu_usage deadline

   fc::temp_directory interrupt_tempdir;
   auto interrupt_conf_genesis = tester::default_config( interrupt_tempdir );
   auto& interrupt_cfg = interrupt_conf_genesis.second.initial_configuration;
   constexpr uint32_t interrupt_max_block_cpu_usage = 1'500'000;
   constexpr uint32_t interrupt_max_transaction_cpu_usage = 1'000'000;
   constexpr auto interrupt_delay = std::chrono::milliseconds(50);
   constexpr auto interrupt_start_timeout = std::chrono::seconds(1);
   constexpr auto interrupt_start_timeout_message = "Timed out waiting for speculative transaction execution";
   // macOS CI runners can have high scheduler latency; interrupt still must beat this widened transaction limit.
   constexpr int64_t interrupt_expected_max_us = 900'000;

   interrupt_cfg.max_block_cpu_usage        = interrupt_max_block_cpu_usage;
   interrupt_cfg.max_transaction_cpu_usage  = interrupt_max_transaction_cpu_usage;
   interrupt_cfg.min_transaction_cpu_usage  = 1;

   savanna_tester interrupt_t( interrupt_conf_genesis.first, interrupt_conf_genesis.second );
   setup_pause_contract( interrupt_t );

   // Warm the contract outside the measured interrupt window.
   warm_pause_contract( interrupt_t );

   // Gate the interrupt on WASM entry, after the transaction timer starts. The warmed contract stays cached,
   // so execution does not pause the timer for compilation after this hook. Returning false runs the real WASM.
   std::promise<void> interrupt_start_promise;
   auto interrupt_start_future = interrupt_start_promise.get_future();
   auto& substitute_apply = interrupt_t.control->get_wasm_interface().substitute_apply;
   substitute_apply = [&](const digest_type&, uint8_t, uint8_t, apply_context&) {
      interrupt_start_promise.set_value();
      return false;
   };
   auto reset_substitute_apply = fc::make_scoped_exit([&]() { substitute_apply = {}; });

   // verify interrupt works for speculative trxs
   std::exception_ptr interrupt_thread_exception;
   std::thread th( [&]() {
      try {
         if (interrupt_start_future.wait_for(interrupt_start_timeout) != std::future_status::ready) {
            std::cerr << interrupt_start_timeout_message << '\n';
            throw std::runtime_error(interrupt_start_timeout_message);
         }
         interrupt_start_future.get();
         std::this_thread::sleep_for(interrupt_delay);
         interrupt_t.control->interrupt_transaction(controller::interrupt_t::speculative_block_trx);
      } catch (...) {
         interrupt_thread_exception = std::current_exception();
      }
   } );
   auto thread_join_guard = join_thread_on_scope_exit(th);

   const auto interrupt_before = std::chrono::steady_clock::now();
   BOOST_CHECK_EXCEPTION( push_trx( interrupt_t,
                                     test_pause_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                     100000, UINT32_MAX, 10000, false, fc::raw::pack(10000000000000000000ULL), "pause"_n ),
                          interrupt_exception, fc_exception_message_contains("interrupt signaled") );
   const auto interrupt_elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - interrupt_before);
   if (th.joinable())
      th.join();
   thread_join_guard.cancel();
   if (interrupt_thread_exception)
      std::rethrow_exception(interrupt_thread_exception);

   // Verify the interrupt arrived well before the widened transaction timeout; keep the upper bound generous for CI.
   BOOST_CHECK_MESSAGE( interrupt_elapsed >= interrupt_delay, "elapsed " << interrupt_elapsed.count() << "us" );
   BOOST_CHECK_MESSAGE( interrupt_elapsed.count() <= interrupt_expected_max_us,
                        "elapsed " << interrupt_elapsed.count() << "us" );

} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE( checktime_pause_max_trx_cpu_extended_test, T, testers ) { try {
   fc::temp_directory tempdir;
   auto conf_genesis = tester::default_config( tempdir );
   auto& cfg = conf_genesis.second.initial_configuration;

   cfg.max_block_cpu_usage        = 150'000;
   cfg.max_transaction_cpu_usage  = 24'999; // needs to be large enough for create_account and set_code
   cfg.min_transaction_cpu_usage  = 1;

   T t( conf_genesis.first, conf_genesis.second );
   if( t.get_config().wasm_runtime == wasm_interface::vm_type::sys_vm_oc ) {
      // sys_vm_oc wasm_runtime does not tier-up and completes compile before continuing execution.
      // A completely different test with different constraints would be needed to test with sys_vm_oc.
      // Since non-tier-up is not a normal valid nodeos runtime, just skip this test for sys_vm_oc.
      return;
   }
   t.execute_setup_policy( setup_policy::full );
   t.produce_block();
   t.create_account( "pause"_n, config::system_account_name, false, false, false, false );
   t.set_code( "pause"_n, test_contracts::test_api_wasm() );
   t.produce_block();

   int64_t ram_bytes; int64_t net; int64_t cpu;
   auto& rl = t.control->get_resource_limits_manager();
   rl.get_account_limits( "pause"_n, ram_bytes, net, cpu );
   BOOST_CHECK_EQUAL( cpu, -1 );
   auto cpu_limit = rl.get_block_cpu_limit();
   BOOST_CHECK( cpu_limit <= 150'000 );

   // Test deadline is extended when max_transaction_cpu_time is the limiting factor

   BOOST_TEST( !t.is_code_cached("pause"_n) );

   // First call to contract which should cause the WASM to load and trx_context.pause_billing_timer() to be called.
   // Verify that the restriction on the transaction of 24'999 is honored even though there is wall clock time to
   // load the wasm. If this test fails it is possible that the wasm loaded faster or slower than expected.
   auto before = fc::time_point::now();
   BOOST_CHECK_EXCEPTION( call_test( t, test_pause_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                     0, 9999, 500, fc::raw::pack(10000000000000000000ULL), "pause"_n ),
                          tx_cpu_usage_exceeded, fc_exception_message_contains("reached on chain max_transaction_cpu_usage") );
   auto after = fc::time_point::now();
   // Test that it runs longer than specified limit of 24'999 to allow for wasm load time.
   auto dur = (after - before).count();
   dlog("elapsed {}us", dur );
   BOOST_CHECK( dur >= 24'999 ); // should never fail
   BOOST_TEST( t.is_code_cached("pause"_n) );
   // This assumes that loading the WASM takes at least 0.750 ms
   // If this check fails but duration is >= 24'999 (previous check did not fail), then the check here is likely
   // because WASM took less than 0.750 ms to load.
   BOOST_CHECK_MESSAGE( dur > 25'750, "elapsed " << dur << "us" );
   BOOST_CHECK_MESSAGE( dur < 150'000, "elapsed " << dur << "us" ); // Should not run to block_cpu_usage deadline

   // Test hitting max_transaction_time throws tx_cpu_usage_exceeded
   BOOST_CHECK_EXCEPTION( call_test( t, test_pause_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                     0, 5, 50, fc::raw::pack(10000000000000000000ULL), "pause"_n ),
                          tx_cpu_usage_exceeded, fc_exception_message_contains("reached node configured max-transaction-time") );

   // Test hitting block deadline throws deadline_exception
   BOOST_CHECK_EXCEPTION( call_test( t, test_pause_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                     0, 50, 5, fc::raw::pack(10000000000000000000ULL), "pause"_n ),
                          deadline_exception, is_deadline_exception );

   BOOST_REQUIRE_EQUAL( t.validate(), true );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE( checktime_pause_max_trx_extended_test, T, testers ) { try {
   fc::temp_directory tempdir;
   auto conf_genesis = tester::default_config( tempdir );
   auto& cfg = conf_genesis.second.initial_configuration;

   cfg.max_block_cpu_usage        = 350'000;
   cfg.max_transaction_cpu_usage  = 250'000; // needs to be large enough for create_account and set_code
   cfg.min_transaction_cpu_usage  = 1;

   T t( conf_genesis.first, conf_genesis.second );
   if( t.get_config().wasm_runtime == wasm_interface::vm_type::sys_vm_oc ) {
      // sys_vm_oc wasm_runtime does not tier-up and completes compile before continuing execution.
      // A completely different test with different constraints would be needed to test with sys_vm_oc.
      // Since non-tier-up is not a normal valid nodeos runtime, just skip this test for sys_vm_oc.
      return;
   }
   t.execute_setup_policy( setup_policy::full );
   t.produce_block();
   t.create_account( "pause"_n );
   t.set_code( "pause"_n, test_contracts::test_api_wasm() );
   t.produce_block();

   // Test deadline is extended when max_transaction_time is the limiting factor

   BOOST_TEST( !t.is_code_cached("pause"_n) );

   // First call to contract which should cause the WASM to load and trx_context.pause_billing_timer() to be called.
   // Verify that the restriction on the max_transaction_time of 25ms is honored even though there is wall clock time to
   // load the wasm. If this test fails it is possible that the wasm loaded faster or slower than expected.
   auto before = fc::time_point::now();
   BOOST_CHECK_EXCEPTION( call_test( t, test_pause_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                     0, 25, 500, fc::raw::pack(10000000000000000000ULL), "pause"_n ),
                          tx_cpu_usage_exceeded, fc_exception_message_contains("reached node configured max-transaction-time") );
   auto after = fc::time_point::now();
   // Test that it runs longer than specified limit of 24'999 to allow for wasm load time.
   auto dur = (after - before).count();
   dlog("elapsed {}us", dur );
   BOOST_CHECK( dur >= 25'000 ); // should never fail
   BOOST_TEST( t.is_code_cached("pause"_n) );
   // This assumes that loading the WASM takes at least 0.750 ms
   // If this check fails but duration is >= 25'000 (previous check did not fail), then the check here is likely
   // because WASM took less than 0.750 ms to load.
   BOOST_CHECK_MESSAGE( dur > 25'750, "elapsed " << dur << "us" );
   BOOST_CHECK_MESSAGE( dur < 250'000, "elapsed " << dur << "us" ); // Should not run to max_transaction_cpu_usage deadline

   BOOST_REQUIRE_EQUAL( t.validate(), true );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE( checktime_pause_block_deadline_not_extended_test, T, testers ) { try {
   fc::temp_directory tempdir;
   auto conf_genesis = tester::default_config( tempdir );
   auto& cfg = conf_genesis.second.initial_configuration;

   cfg.max_block_cpu_usage        = 350'000;
   cfg.max_transaction_cpu_usage  = 250'000; // needs to be large enough for create_account and set_code
   cfg.min_transaction_cpu_usage  = 1;

   T t( conf_genesis.first, conf_genesis.second );
   if( t.get_config().wasm_runtime == wasm_interface::vm_type::sys_vm_oc ) {
      // sys_vm_oc wasm_runtime does not tier-up and completes compile before continuing execution.
      // A completely different test with different constraints would be needed to test with sys_vm_oc.
      // Since non-tier-up is not a normal valid nodeos runtime, just skip this test for sys_vm_oc.
      return;
   }
   t.execute_setup_policy( setup_policy::full );
   t.produce_block();
   t.create_account( "pause"_n );
   t.set_code( "pause"_n, test_contracts::test_api_wasm() );
   t.produce_block();

   // Test block deadline is not extended when it is the limiting factor
   // Specify large enough time so that WASM is completely loaded.

   BOOST_TEST( !t.is_code_cached("pause"_n) );

   // First call to contract which should cause the WASM to load and trx_context.pause_billing_timer() to be called.
   auto before = fc::time_point::now();
   BOOST_CHECK_EXCEPTION( call_test( t, test_pause_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                     0, 150, 75, fc::raw::pack(10000000000000000000ULL), "pause"_n ),
                          deadline_exception, is_deadline_exception );
   auto after = fc::time_point::now();
   // WASM load times on my machine are around 35ms
   auto dur = (after - before).count();
   dlog("elapsed {}us", dur );
   BOOST_CHECK( dur >= 75'000 ); // should never fail
   BOOST_TEST( t.is_code_cached("pause"_n) );

   // If this check fails but duration is >= 75'000 (previous check did not fail), then the check here is likely
   // because it took longer than 50 ms for checktime to trigger, trace to be created, and to get to the now() call.
   BOOST_CHECK_MESSAGE( dur < 125'000, "elapsed " << dur << "us" );

   BOOST_REQUIRE_EQUAL( t.validate(), true );
} FC_LOG_AND_RETHROW() }


BOOST_AUTO_TEST_CASE_TEMPLATE( checktime_pause_block_deadline_not_extended_while_loading_test, T, testers ) { try {
   fc::temp_directory tempdir;
   auto conf_genesis = tester::default_config( tempdir );
   auto& cfg = conf_genesis.second.initial_configuration;

   cfg.max_block_cpu_usage        = 350'000;
   cfg.max_transaction_cpu_usage  = 250'000; // needs to be large enough for create_account and set_code
   cfg.min_transaction_cpu_usage  = 1;

   T t( conf_genesis.first, conf_genesis.second );
   if( t.get_config().wasm_runtime == wasm_interface::vm_type::sys_vm_oc ) {
      // sys_vm_oc wasm_runtime does not tier-up and completes compile before continuing execution.
      // A completely different test with different constraints would be needed to test with sys_vm_oc.
      // Since non-tier-up is not a normal valid nodeos runtime, just skip this test for sys_vm_oc.
      return;
   }
   t.execute_setup_policy( setup_policy::full );
   t.produce_block();
   t.create_account( "pause"_n );
   t.set_code( "pause"_n, test_contracts::test_api_wasm() );
   t.produce_block();

   // Test block deadline is not extended when it is the limiting factor
   // This test is different from the previous in that not enough time is provided to load the WASM.
   // The block deadline will kick in once the timer is unpaused after loading the WASM.
   // This is difficult to determine as checktime is not checked until WASM has completed loading.
   // We want to test that blocktime is enforced immediately after timer is unpaused.

   BOOST_TEST( !t.is_code_cached("pause"_n) );

   // First call to contract which should cause the WASM to load and trx_context.pause_billing_timer() to be called.
   auto before = fc::time_point::now();
   BOOST_CHECK_EXCEPTION( call_test( t, test_pause_action<WASM_TEST_ACTION("test_checktime", "checktime_failure")>{},
                                     0, 150, 15, fc::raw::pack(10000000000000000000ULL), "pause"_n ),
                          deadline_exception, is_deadline_exception );
   auto after = fc::time_point::now();
   // Test that it runs longer than specified limit of 15ms to allow for wasm load time.
   // WASM load times on my machine are around 35ms
   auto dur = (after - before).count();
   dlog("elapsed {}us", dur );
   BOOST_CHECK( dur >= 15'000 ); // should never fail
   BOOST_TEST( t.is_code_cached("pause"_n) );

   // WASM load times on my machine was 35ms.
   // Since checktime only kicks in after WASM is loaded this needs to be large enough to load the WASM, but should be
   // lower than the 150ms max_transaction_time
   BOOST_CHECK_MESSAGE( dur < 125'000, "elapsed " << dur << "us" );
   BOOST_REQUIRE_MESSAGE( dur < 150'000, "elapsed " << dur << "us" ); // should never fail

   BOOST_REQUIRE_EQUAL( t.validate(), true );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE(checktime_intrinsic, T, validating_testers) { try {
   T chain;

   chain.produce_block();
   chain.create_account("testapi"_n);
   chain.produce_block();

   std::stringstream ss;
   ss << R"CONTRACT(
(module
  (type $FUNCSIG$vij (func (param i32 i64)))
  (type $FUNCSIG$j (func  (result i64)))
  (type $FUNCSIG$vjj (func (param i64 i64)))
  (type $FUNCSIG$vii (func (param i32 i32)))
  (type $FUNCSIG$i (func  (result i32)))
  (type $FUNCSIG$iii (func (param i32 i32) (result i32)))
  (type $FUNCSIG$iiii (func (param i32 i32 i32) (result i32)))
  (type $FUNCSIG$vi (func (param i32)))
  (type $FUNCSIG$v (func ))
  (type $_1 (func (param i64 i64 i64)))
  (export "apply" (func $apply))
   (import "env" "memmove" (func $memmove (param i32 i32 i32) (result i32)))
  (memory $0 1)

  (func $apply (type $_1)
    (param $0 i64)
    (param $1 i64)
    (param $2 i64)
    (drop (grow_memory (i32.const 527)))

)CONTRACT";

        for(unsigned int i = 0; i < 5000; ++i) {
           ss << R"CONTRACT(
(drop (call $memmove
    (i32.const 1)
    (i32.const 9)
    (i32.const 33554432)
    ))

)CONTRACT";
        }
        ss<< "))";
	chain.set_code( "testapi"_n, ss.str().c_str() );
	chain.produce_block();

        BOOST_TEST( !chain.is_code_cached("testapi"_n) );

        //initialize cache
        BOOST_CHECK_EXCEPTION( call_test( chain, test_api_action<WASM_TEST_ACTION("doesn't matter", "doesn't matter")>{},
                                          5000, 10, 10 ),
                               deadline_exception, is_deadline_exception );

        BOOST_TEST( chain.is_code_cached("testapi"_n) );

        //it will always call
        BOOST_CHECK_EXCEPTION( call_test( chain, test_api_action<WASM_TEST_ACTION("doesn't matter", "doesn't matter")>{},
                                          5000, 10, 10 ),
                               deadline_exception, is_deadline_exception );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE(checktime_grow_memory, T, validating_testers) { try {
   T chain;

   chain.produce_block();
   chain.create_account("testapi"_n);
   chain.produce_block();

   std::stringstream ss;
   ss << R"CONTRACT(
(module
  (memory 1)

  (func (export "apply") (param i64 i64 i64)
)CONTRACT";

        for(unsigned int i = 0; i < 5000; ++i) {
           ss << R"CONTRACT(
    (drop (grow_memory (i32.const 527)))
    (drop (grow_memory (i32.const -527)))

)CONTRACT";
        }
        ss<< "))";
	chain.set_code( "testapi"_n, ss.str().c_str() );
	chain.produce_block();

        BOOST_TEST( !chain.is_code_cached("testapi"_n) );

        //initialize cache
        BOOST_CHECK_EXCEPTION( call_test( chain, test_api_action<WASM_TEST_ACTION("doesn't matter", "doesn't matter")>{},
                                          5000, 10, 10 ),
                               deadline_exception, is_deadline_exception );

        BOOST_TEST( chain.is_code_cached("testapi"_n) );

        //it will always call
        BOOST_CHECK_EXCEPTION( call_test( chain, test_api_action<WASM_TEST_ACTION("doesn't matter", "doesn't matter")>{},
                                          5000, 10, 10 ),
                               deadline_exception, is_deadline_exception );
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_CASE_TEMPLATE(checktime_hashing_fail, T, validating_testers) { try {
   T chain;

	chain.produce_block();
	chain.create_account( "testapi"_n );
	chain.produce_block();
	chain.set_code( "testapi"_n, test_contracts::test_api_wasm() );
	chain.produce_block();

        BOOST_TEST( !chain.is_code_cached("testapi"_n) );
        //run a simple action to cache the contract
        CALL_TEST_FUNCTION(chain, "test_checktime", "checktime_pass", {});
        BOOST_TEST( chain.is_code_cached("testapi"_n) );

        //the contract should be cached, now we should get deadline_exception because of calls to checktime() from hashing function
        BOOST_CHECK_EXCEPTION( call_test( chain, test_api_action<WASM_TEST_ACTION("test_checktime", "checktime_sha1_failure")>{},
                                          5000, 3, 3 ),
                               deadline_exception, is_deadline_exception );

        BOOST_CHECK_EXCEPTION( call_test( chain, test_api_action<WASM_TEST_ACTION("test_checktime", "checktime_assert_sha1_failure")>{},
                                          5000, 3, 3 ),
                               deadline_exception, is_deadline_exception );

        BOOST_CHECK_EXCEPTION( call_test( chain, test_api_action<WASM_TEST_ACTION("test_checktime", "checktime_sha256_failure")>{},
                                          5000, 3, 3 ),
                               deadline_exception, is_deadline_exception );

        BOOST_CHECK_EXCEPTION( call_test( chain, test_api_action<WASM_TEST_ACTION("test_checktime", "checktime_assert_sha256_failure")>{},
                                          5000, 3, 3 ),
                               deadline_exception, is_deadline_exception );

        BOOST_CHECK_EXCEPTION( call_test( chain, test_api_action<WASM_TEST_ACTION("test_checktime", "checktime_sha512_failure")>{},
                                          5000, 3, 3 ),
                               deadline_exception, is_deadline_exception );

        BOOST_CHECK_EXCEPTION( call_test( chain, test_api_action<WASM_TEST_ACTION("test_checktime", "checktime_assert_sha512_failure")>{},
                                          5000, 3, 3 ),
                               deadline_exception, is_deadline_exception );

        BOOST_CHECK_EXCEPTION( call_test( chain, test_api_action<WASM_TEST_ACTION("test_checktime", "checktime_ripemd160_failure")>{},
                                          5000, 3, 3 ),
                               deadline_exception, is_deadline_exception );

        BOOST_CHECK_EXCEPTION( call_test( chain, test_api_action<WASM_TEST_ACTION("test_checktime", "checktime_assert_ripemd160_failure")>{},
                                          5000, 3, 3 ),
                               deadline_exception, is_deadline_exception );

   BOOST_REQUIRE_EQUAL( chain.validate(), true );
} FC_LOG_AND_RETHROW() }


BOOST_AUTO_TEST_CASE_TEMPLATE(checktime_start, T, validating_testers) try {
   T chain;

   const char checktime_start_wast[] = R"=====(
(module
 (func $start (loop (br 0)))
 (func (export "apply") (param i64 i64 i64))
 (start $start)
)
)=====";
   chain.produce_block();
   chain.create_account( "testapi"_n );
   chain.produce_block();
   chain.set_code( "testapi"_n, checktime_start_wast );
   chain.produce_block();

   BOOST_CHECK_EXCEPTION( call_test( chain, test_api_action<WASM_TEST_ACTION("doesn't matter", "doesn't matter")>{},
                                     5000, 3, 3 ),
                          deadline_exception, is_deadline_exception );
} FC_LOG_AND_RETHROW()


BOOST_AUTO_TEST_SUITE_END()
