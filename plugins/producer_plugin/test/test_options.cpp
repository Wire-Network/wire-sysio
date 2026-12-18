#include <boost/test/unit_test.hpp>

#include <sysio/producer_plugin/producer_plugin.hpp>

#include <sysio/testing/tester.hpp>

#include <sysio/chain/genesis_state.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/trace.hpp>
#include <sysio/chain/name.hpp>
#include <fc/io/json.hpp>
#include <fc/thread_utils.hpp>

#include <sysio/chain/application.hpp>

#include <future>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

#include "incoming_trx_utils.hpp"

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::test;

namespace {

/// How long a node may take to start or to run a task on its main thread.
constexpr std::chrono::seconds node_timeout{60};

/// What a runtime update did, observed on the node's main thread with no other task in between.
struct update_outcome {
   fc::exception_ptr                error;          ///< what rejected the update, null if it was applied
   producer_plugin::runtime_options before;         ///< options before the update
   producer_plugin::runtime_options after;          ///< options after the update
   uint32_t                         aborted_blocks; ///< pending blocks the update aborted
   bool                             building_block; ///< whether a block was pending after the update
};

/// A node running chain_plugin and producer_plugin on its own thread, shut down on destruction.
class test_node {
public:
   /// Starts the node.
   /// @param args command line arguments after the data and config directories
   explicit test_node(const std::vector<std::string>& args) {
      const std::string dir = temp.path().string();
      std::vector<std::string> all_args = {"test", "--data-dir", dir, "--config-dir", dir};
      all_args.insert(all_args.end(), args.begin(), args.end());

      auto              started     = std::make_shared<std::promise<void>>();
      std::future<void> started_fut = started->get_future();
      app_thread = std::thread([this, all_args, started]() {
         try {
            std::vector<const char*> argv;
            for (const std::string& arg : all_args)
               argv.push_back(arg.c_str());
            if (!app->initialize<chain_plugin, producer_plugin>(argv.size(), const_cast<char**>(argv.data())))
               throw std::runtime_error("node rejected its arguments");
            app->startup();
            // app was constructed on the test thread; make this thread the main thread for producer_plugin's checks
            app->executor().set_main_thread_id();
            chain_plug = app->find_plugin<chain_plugin>();
            prod_plug  = app->find_plugin<producer_plugin>();
         } catch (...) {
            started->set_exception(std::current_exception());
            return;
         }
         started->set_value();
         try {
            app->exec();
         } FC_LOG_AND_DROP()
      });
      try {
         BOOST_REQUIRE(started_fut.wait_for(node_timeout) == std::future_status::ready);
         started_fut.get();
         on_main_thread([this]() {
            producer().register_update_speculative_block_metrics(
               [aborted = aborted_blocks](const producer_plugin::block_time_metrics&) { ++*aborted; });
         });
      } catch (...) {
         app->quit();
         app_thread.join();
         throw;
      }
   }

   ~test_node() {
      app->quit();
      app_thread.join();
   }

   test_node(const test_node&)            = delete;
   test_node& operator=(const test_node&) = delete;

   /// @return the node's producer plugin
   producer_plugin& producer() const { return *prod_plug; }
   /// @return the node's controller
   controller&      chain() const { return chain_plug->chain(); }

   /// Runs @p f on the node's main thread, between its other tasks.
   /// @return the result of @p f; rethrows what @p f throws
   template <typename F>
   std::invoke_result_t<F&> on_main_thread(F f) {
      using result_t = std::invoke_result_t<F&>;
      auto                  task   = std::make_shared<std::packaged_task<result_t()>>(std::move(f));
      std::future<result_t> result = task->get_future();
      app->executor().post(priority::high, exec_queue::read_write, [task]() { (*task)(); });
      BOOST_REQUIRE(result.wait_for(node_timeout) == std::future_status::ready);
      return result.get();
   }

   /// @return the node's runtime options, read on its main thread
   producer_plugin::runtime_options runtime_options() {
      return on_main_thread([this]() { return producer().get_runtime_options(); });
   }

   /// @return whether the node had a pending block within node_timeout
   bool wait_for_pending_block() {
      return wait_until([this]() { return on_main_thread([this]() { return chain().is_building_block(); }); },
                        node_timeout);
   }

   /// Applies @p options as a runtime update on the node's main thread.
   update_outcome update(const producer_plugin::runtime_options& options) {
      return on_main_thread([this, options]() {
         update_outcome outcome{.before = producer().get_runtime_options()};
         const uint32_t aborted_before = *aborted_blocks;
         try {
            producer().update_runtime_options(options);
         } catch (const fc::exception& e) {
            outcome.error = e.dynamic_copy_exception();
         }
         outcome.after          = producer().get_runtime_options();
         outcome.aborted_blocks = *aborted_blocks - aborted_before;
         outcome.building_block = chain().is_building_block();
         return outcome;
      });
   }

private:
   fc::temp_directory  temp;
   appbase::scoped_app app;
   std::thread         app_thread;
   chain_plugin*       chain_plug = nullptr;
   producer_plugin*    prod_plug  = nullptr;
   /// Pending blocks the node has aborted; written and read on its main thread only.
   std::shared_ptr<uint32_t> aborted_blocks = std::make_shared<uint32_t>(0);
};

/// @return @p options as JSON
std::string to_json(const producer_plugin::runtime_options& options) {
   return fc::json::to_string(options, fc::time_point::maximum());
}

/// Arguments of a producing node that starts with production paused, so it only builds speculative blocks.
std::vector<std::string> paused_producer_args() {
   return producer_args({"--pause-on-startup"});
}

} // namespace

BOOST_AUTO_TEST_SUITE(program_options)

BOOST_AUTO_TEST_CASE(state_dir) {
   fc::temp_directory temp;
   auto temp_dir = temp.path();
   auto state_dir = temp.path() / "state";
   auto custom_state_dir = temp.path() / "custom_state_dir";

   auto temp_dir_str = temp_dir.string();
   auto custom_state_dir_str = custom_state_dir.string();
      
   appbase::scoped_app app;

   std::promise<std::tuple<producer_plugin*, chain_plugin*>> plugin_promise;
   std::future<std::tuple<producer_plugin*, chain_plugin*>> plugin_fut = plugin_promise.get_future();
   std::thread app_thread( [&]() {
      try {
         fc::logger::default_logger().set_log_level(fc::log_level::debug);
         std::vector<const char*> argv =
            {"test",
             "--data-dir",   temp_dir_str.c_str(),
             "--state-dir",  custom_state_dir_str.c_str(),
             "--config-dir", temp_dir_str.c_str(),
             "-p", "sysio", "-e" };
         app->initialize<chain_plugin, producer_plugin>( argv.size(), (char**) &argv[0] );
         app->startup();
         // app was constructed on the outer thread; capture this thread as main_thread_id_
         // before releasing the promise so producer_plugin's main-thread asserts see the loop thread.
         app->executor().set_main_thread_id();
         plugin_promise.set_value( {app->find_plugin<producer_plugin>(), app->find_plugin<chain_plugin>()} );
         app->exec();
         return;
      } FC_LOG_AND_DROP()
      BOOST_CHECK(!"app threw exception see logged error");
   } );

   auto[prod_plug, chain_plug] = plugin_fut.get();
   [[maybe_unused]] auto chain_id = chain_plug->get_chain_id();

   // check that "--state-dir" option was taken into account
   BOOST_CHECK(  exists( custom_state_dir ));
   BOOST_CHECK( !exists( state_dir ));
      
   app->quit();
   app_thread.join();
}

// produce-block-offset-ms reads back as set, from the command line and from a runtime update, for every value shorter
// than a production round. A round's duration and a negative runtime value are rejected.
BOOST_AUTO_TEST_CASE(produce_block_offset_round_trips) {
   constexpr int32_t round_ms = config::producer_repetitions * config::block_interval_ms;
   const std::string round_rejected =
      "produce-block-offset-ms " + std::to_string(round_ms) + " must be [0 - " + std::to_string(round_ms) + ")";

   {
      test_node node(producer_args());
      BOOST_CHECK_EQUAL(node.runtime_options().produce_block_offset_ms.value(),
                        int32_t{config::default_produce_block_offset_ms});
   }
   for (const int32_t offset_ms : {0, 1, round_ms - 1}) {
      BOOST_TEST_CONTEXT("produce-block-offset-ms " << offset_ms) {
         test_node node(producer_args({"--produce-block-offset-ms", std::to_string(offset_ms)}));
         BOOST_CHECK_EQUAL(node.runtime_options().produce_block_offset_ms.value(), offset_ms);
      }
   }
   BOOST_CHECK_EXCEPTION(test_node(producer_args({"--produce-block-offset-ms", std::to_string(round_ms)})),
                         plugin_config_exception, testing::fc_exception_message_contains(round_rejected));

   test_node node(paused_producer_args());
   const std::vector<int32_t> mismatched = node.on_main_thread([&node]() {
      std::vector<int32_t> result;
      for (int32_t offset_ms = 0; offset_ms < round_ms; ++offset_ms) {
         node.producer().update_runtime_options({.produce_block_offset_ms = offset_ms});
         if (node.producer().get_runtime_options().produce_block_offset_ms != offset_ms)
            result.push_back(offset_ms);
      }
      return result;
   });
   BOOST_CHECK_MESSAGE(mismatched.empty(), mismatched.size() << " offsets read back differently, the first "
                                                             << (mismatched.empty() ? 0 : mismatched.front()));

   const update_outcome round = node.update({.produce_block_offset_ms = round_ms});
   BOOST_REQUIRE(round.error);
   BOOST_CHECK_EQUAL(round.error->code(), plugin_config_exception::code_value);
   BOOST_CHECK_MESSAGE(round.error->to_detail_string().find(round_rejected) != std::string::npos,
                       round.error->to_detail_string());
   BOOST_CHECK_EQUAL(round.after.produce_block_offset_ms.value(), round_ms - 1);

   const update_outcome negative = node.update({.produce_block_offset_ms = -1});
   BOOST_REQUIRE(negative.error);
   BOOST_CHECK_EQUAL(negative.error->code(), plugin_config_exception::code_value);
   const std::string negative_error = negative.error->to_detail_string();
   BOOST_CHECK_MESSAGE(negative_error.find("produce-block-offset-ms -1 must be") != std::string::npos, negative_error);
   BOOST_CHECK_EQUAL(negative.after.produce_block_offset_ms.value(), round_ms - 1);
}

// A runtime update with an invalid field, early or late in the request, changes no option and aborts no pending block,
// on a producing node and on a paused one.
BOOST_AUTO_TEST_CASE(rejected_runtime_update_changes_nothing) {
   const std::vector<producer_plugin::runtime_options> rejected = {
      {.max_transaction_time = 51, .max_irreversible_block_age = 12, .greylist_limit = 0},
      {.max_transaction_time       = 51,
       .max_irreversible_block_age = 12,
       .produce_block_offset_ms    = 100,
       .subjective_cpu_leeway_us   = 7,
       .greylist_limit             = config::maximum_elastic_resource_multiplier + 1},
      {.max_transaction_time       = 51,
       .max_irreversible_block_age = 12,
       .produce_block_offset_ms    = config::producer_repetitions * config::block_interval_ms,
       .subjective_cpu_leeway_us   = 7,
       .greylist_limit             = 500},
   };
   for (const bool paused : {false, true}) {
      BOOST_TEST_CONTEXT("paused " << paused) {
         test_node node(paused ? paused_producer_args() : producer_args());
         if (paused)
            BOOST_REQUIRE(node.wait_for_pending_block());
         for (const producer_plugin::runtime_options& options : rejected) {
            BOOST_TEST_CONTEXT("request " << to_json(options)) {
               const update_outcome outcome = node.update(options);
               BOOST_CHECK(outcome.error);
               BOOST_CHECK_EQUAL(to_json(outcome.after), to_json(outcome.before));
               BOOST_CHECK_EQUAL(outcome.aborted_blocks, 0u);
               if (paused)
                  BOOST_CHECK(outcome.building_block);
            }
         }
      }
   }
}

// A valid runtime update applies every field it sets. On a paused node it restarts the speculative block once when it
// sets max-irreversible-block-age, and not otherwise; on a producing node it aborts no block.
BOOST_AUTO_TEST_CASE(valid_runtime_update_applies_every_field) {
   const producer_plugin::runtime_options all_fields = {.max_transaction_time       = 51,
                                                        .max_irreversible_block_age = 12,
                                                        .produce_block_offset_ms    = 100,
                                                        .subjective_cpu_leeway_us   = 7,
                                                        .greylist_limit             = 500};
   const producer_plugin::runtime_options without_age = {.max_transaction_time     = 52,
                                                         .produce_block_offset_ms  = 200,
                                                         .subjective_cpu_leeway_us = 8,
                                                         .greylist_limit           = 400};

   {
      test_node node(paused_producer_args());
      BOOST_REQUIRE(node.wait_for_pending_block());

      const update_outcome with_age = node.update(all_fields);
      BOOST_REQUIRE(!with_age.error);
      BOOST_CHECK_EQUAL(to_json(with_age.after), to_json(all_fields));
      BOOST_CHECK_EQUAL(with_age.aborted_blocks, 1u);
      BOOST_CHECK(with_age.building_block);

      const update_outcome no_age = node.update(without_age);
      BOOST_REQUIRE(!no_age.error);
      producer_plugin::runtime_options expected = without_age;
      expected.max_irreversible_block_age       = all_fields.max_irreversible_block_age;
      BOOST_CHECK_EQUAL(to_json(no_age.after), to_json(expected));
      BOOST_CHECK_EQUAL(no_age.aborted_blocks, 0u);
   }
   {
      test_node node(producer_args());
      const update_outcome no_age = node.update(without_age);
      BOOST_REQUIRE(!no_age.error);
      producer_plugin::runtime_options expected = without_age;
      expected.max_irreversible_block_age       = no_age.before.max_irreversible_block_age;
      BOOST_CHECK_EQUAL(to_json(no_age.after), to_json(expected));
      BOOST_CHECK_EQUAL(no_age.aborted_blocks, 0u);
   }
}

// production-pause-vote-timeout-ms converts to microseconds without 32-bit wraparound up to the option's maximum, and
// 0 disables the pause.
BOOST_AUTO_TEST_CASE(production_pause_vote_timeout) {
   {
      test_node node(producer_args({"--production-pause-vote-timeout-ms", "0"}));
      BOOST_CHECK(!node.producer().get_production_pause_vote_timeout());
   }
   for (const uint32_t timeout_ms : {config::default_production_pause_vote_timeout_ms, 4'294'967u, 4'294'968u,
                                     std::numeric_limits<uint32_t>::max()}) {
      BOOST_TEST_CONTEXT("production-pause-vote-timeout-ms " << timeout_ms) {
         test_node node(producer_args({"--production-pause-vote-timeout-ms", std::to_string(timeout_ms)}));
         const std::optional<fc::microseconds> timeout = node.producer().get_production_pause_vote_timeout();
         BOOST_REQUIRE(timeout);
         BOOST_CHECK_EQUAL(timeout->count(), int64_t{timeout_ms} * 1000);
      }
   }
}

BOOST_AUTO_TEST_SUITE_END()
