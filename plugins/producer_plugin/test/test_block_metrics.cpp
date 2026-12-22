#include <boost/test/unit_test.hpp>

#include <sysio/producer_plugin/producer_plugin.hpp>

#include <sysio/chain/application.hpp>
#include <sysio/chain/transaction_metadata.hpp>
#include <sysio/testing/tester.hpp>

#include <fc/scoped_exit.hpp>

#include <atomic>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

#include "incoming_trx_utils.hpp"

namespace {

using namespace sysio;
using namespace sysio::chain;

using block_time_metrics = producer_plugin::block_time_metrics;

/// The block metrics callbacks of a node, made on its main thread and read from the test thread.
class recorded_metrics {
public:
   void add_contents(const produced_block_metrics& m) {
      std::lock_guard g(mtx);
      contents.push_back(m);
   }
   void add_produced(const block_time_metrics& m) {
      std::lock_guard g(mtx);
      produced.push_back(m);
   }
   void add_aborted(const block_time_metrics& m) {
      std::lock_guard g(mtx);
      aborted.push_back(m);
   }

   /// @return transactions in the produced blocks the controller reported
   size_t trxs_produced() const {
      std::lock_guard g(mtx);
      size_t total = 0;
      for (const produced_block_metrics& m : contents)
         total += m.trxs_produced_total;
      return total;
   }

   /// @return whether the producer plugin reported as many produced blocks as the controller
   bool produced_reported() const {
      std::lock_guard g(mtx);
      return produced.size() == contents.size();
   }

   /// @return the aborted block reported with @p block_num, if one was
   std::optional<block_time_metrics> aborted_block(uint32_t block_num) const {
      std::lock_guard g(mtx);
      for (const block_time_metrics& m : aborted) {
         if (m.block_num == block_num)
            return m;
      }
      return {};
   }

   /// @return the reports of the controller and the producer plugin for each produced block, in production order
   std::vector<std::pair<produced_block_metrics, block_time_metrics>> produced_blocks() const {
      std::lock_guard g(mtx);
      BOOST_REQUIRE_EQUAL(contents.size(), produced.size());
      std::vector<std::pair<produced_block_metrics, block_time_metrics>> result;
      for (size_t i = 0; i < contents.size(); ++i)
         result.emplace_back(contents[i], produced[i]);
      return result;
   }

private:
   mutable std::mutex                 mtx;
   std::vector<produced_block_metrics> contents; ///< from the controller
   std::vector<block_time_metrics>     produced; ///< from the producer plugin
   std::vector<block_time_metrics>     aborted;  ///< from the producer plugin
};

} // namespace

BOOST_AUTO_TEST_SUITE(block_metrics_tests)

// A producing node reports each produced block with its real height and transactions, through the controller and the
// producer plugin alike, and reports a block it aborts only as speculative.
BOOST_AUTO_TEST_CASE(produced_and_aborted_block_metrics) {
   using namespace std::chrono_literals;
   fc::temp_directory  temp;
   appbase::scoped_app app;

   const std::string        temp_dir_str = temp.path().string();
   std::vector<std::string> args         = {"test", "--data-dir", temp_dir_str, "--config-dir", temp_dir_str};
   const std::vector<std::string> node_args = test::producer_args();
   args.insert(args.end(), node_args.begin(), node_args.end());

   // declared before on_exit, which stops the app, so they outlive every task posted to it
   recorded_metrics    recorded;
   std::atomic<size_t> num_executed = 0;
   std::promise<std::tuple<producer_plugin*, chain_plugin*>> plugin_promise;
   std::future<std::tuple<producer_plugin*, chain_plugin*>>  plugin_fut = plugin_promise.get_future();
   std::thread app_thread([&]() {
      try {
         std::vector<const char*> argv;
         for (const std::string& arg : args)
            argv.push_back(arg.c_str());
         app->initialize<signature_provider_manager_plugin, chain_plugin, producer_plugin>(
            argv.size(), const_cast<char**>(argv.data()));
         producer_plugin* prod_plug  = app->find_plugin<producer_plugin>();
         chain_plugin*    chain_plug = app->find_plugin<chain_plugin>();
         // registered before startup, as prometheus_plugin does, so every block is reported
         chain_plug->chain().register_update_produced_block_metrics(
            [&recorded](produced_block_metrics m) { recorded.add_contents(m); });
         prod_plug->register_update_produced_block_time_metrics(
            [&recorded](const block_time_metrics& m) { recorded.add_produced(m); });
         prod_plug->register_update_speculative_block_metrics(
            [&recorded](const block_time_metrics& m) { recorded.add_aborted(m); });
         app->startup();
         // app was constructed on the outer thread; capture this thread as main_thread_id_
         // before releasing the promise so producer_plugin's main-thread asserts see the loop thread.
         app->executor().set_main_thread_id();
         plugin_promise.set_value({prod_plug, chain_plug});
         app->exec();
         return;
      } FC_LOG_AND_DROP()
      BOOST_CHECK(!"app threw exception see logged error");
   });
   auto on_exit = fc::make_scoped_exit([&]() {
      app->quit();
      if (app_thread.joinable())
         app_thread.join();
   });

   BOOST_REQUIRE(plugin_fut.wait_for(30s) == std::future_status::ready);
   auto [prod_plug, chain_plug] = plugin_fut.get();

   constexpr size_t num_trxs = 5;
   for (size_t i = 0; i < num_trxs; ++i) {
      signed_transaction trx = test::make_newaccount_trx();
      trx.sign(test::sysio_key(), chain_plug->get_chain_id());
      packed_transaction_ptr ptrx = std::make_shared<packed_transaction>(std::move(trx));
      app->post(priority::low, [ptrx, &num_executed, &app]() {
         app->get_method<plugin_interface::incoming::methods::transaction_async>()(
            ptrx, false, transaction_metadata::trx_type::input, false,
            [&num_executed](const next_function_variant<transaction_trace_ptr>& result) {
               const transaction_trace_ptr* trace = std::get_if<transaction_trace_ptr>(&result);
               if (trace && !(*trace)->except)
                  ++num_executed;
            });
      });
   }
   BOOST_REQUIRE(test::wait_until([&]() { return num_executed == num_trxs; }));
   BOOST_REQUIRE(test::wait_until([&]() {
      return recorded.trxs_produced() == num_trxs && recorded.produced_reported();
   }));

   // abort the pending block, recording its number; none is built while the producer waits for the production window
   // of a round's first block, so poll until one is
   uint32_t aborted_num = 0;
   BOOST_REQUIRE(test::wait_until([&]() {
      std::shared_ptr<std::promise<uint32_t>> aborted_promise = std::make_shared<std::promise<uint32_t>>();
      std::future<uint32_t>                   aborted_fut     = aborted_promise->get_future();
      app->post(priority::high, [aborted_promise, prod_plug, chain_plug]() {
         const controller& chain = chain_plug->chain();
         if (!chain.is_building_block()) {
            aborted_promise->set_value(0);
            return;
         }
         const uint32_t pending_num = chain.pending_block_num();
         prod_plug->get_integrity_hash(); // aborts the pending block
         aborted_promise->set_value(pending_num);
      });
      BOOST_REQUIRE(aborted_fut.wait_for(30s) == std::future_status::ready);
      aborted_num = aborted_fut.get();
      return aborted_num > 0;
   }));
   BOOST_REQUIRE(test::wait_until([&]() { return recorded.aborted_block(aborted_num).has_value(); }));

   on_exit.cancel();
   app->quit();
   app_thread.join();

   size_t   blocks_with_trxs = 0;
   uint32_t last_produced    = 0;
   for (const auto& [contents, produced] : recorded.produced_blocks()) {
      BOOST_TEST_CONTEXT("produced block " << contents.head_block_num) {
         BOOST_TEST(produced.block_num == contents.head_block_num);
         BOOST_TEST(produced.block_num > last_produced);
         BOOST_TEST(produced.block_producer.to_string() == "sysio");
         BOOST_TEST(produced.num_success_trx == contents.trxs_produced_total);
         BOOST_TEST(produced.num_fail_trx == 0u);
         BOOST_TEST(produced.block_total_time.count() > 0);
         if (contents.trxs_produced_total > 0) {
            ++blocks_with_trxs;
            BOOST_TEST(produced.success_trx_time.count() > 0);
            BOOST_TEST(contents.net_usage_bytes > 0u);
            BOOST_TEST(contents.cpu_usage.count() > 0);
         }
      }
      last_produced = produced.block_num;
   }
   BOOST_TEST(blocks_with_trxs > 0u);

   const std::optional<block_time_metrics> aborted = recorded.aborted_block(aborted_num);
   BOOST_REQUIRE(aborted);
   BOOST_TEST(aborted->block_producer.to_string() == "sysio");
   BOOST_TEST(aborted->num_success_trx == 0u);
}

BOOST_AUTO_TEST_SUITE_END()
