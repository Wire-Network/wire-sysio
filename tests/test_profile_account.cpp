#include <boost/test/unit_test.hpp>

#include <test_utils.hpp>

#include <sysio/chain/application.hpp>
#include <sysio/chain/config.hpp>
#include <sysio/chain/controller.hpp>
#include <sysio/chain/trace.hpp>
#include <sysio/chain/transaction.hpp>
#include <sysio/chain_plugin/chain_plugin.hpp>
#include <sysio/producer_plugin/producer_plugin.hpp>

#include <contracts.hpp>
#include "chain_test_utils.hpp"

#include <fc/scoped_exit.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <thread>

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::test_utils;

BOOST_AUTO_TEST_SUITE(profile_account_tests)

#if defined(SYSIO_SYS_VM_JIT_RUNTIME_ENABLED) && defined(__x86_64__)
namespace {

/// Runs a producing node whose sys-vm-jit runtime profiles sysio, with `extra_args`, from a temporary working directory
/// where the profile goes; calls `test` with the node's app and chain plugin once the bios contract is set.
template<typename F>
void with_profiling_node(std::vector<const char*> extra_args, F&& test) {
   using namespace std::chrono_literals;
   fc::temp_directory temp;
   const std::filesystem::path original_dir = std::filesystem::current_path();
   std::filesystem::current_path(temp.path());
   auto restore_dir = fc::make_scoped_exit([&]() { std::filesystem::current_path(original_dir); });

   appbase::scoped_app app;
   producer_plugin::set_test_mode(true);
   const std::string temp_dir_str = temp.path().string();

   std::promise<chain_plugin*> plugin_promise;
   std::future<chain_plugin*> plugin_fut = plugin_promise.get_future();
   std::thread app_thread( [&]() {
      try {
         std::vector<const char*> argv = {
            "test",  // dummy executable name
            "-p", "sysio", "-e",
            "--data-dir", temp_dir_str.c_str(),
            "--config-dir", temp_dir_str.c_str(),
            "--wasm-runtime=sys-vm-jit",
            "--profile-account=sysio",
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
            "--sys-vm-oc-enable=none", // keeps sysio on the profiling runtime
#endif
            "--max-transaction-time=-1"
         };
         argv.insert(argv.end(), extra_args.begin(), extra_args.end());
         app->initialize<chain_plugin, producer_plugin>(argv.size(), (char**)&argv[0]);
         app->startup();
         // Capture this thread as main_thread_id_ before releasing the promise; scoped_app was constructed on the
         // outer thread.
         app->executor().set_main_thread_id();
         plugin_promise.set_value(app->find_plugin<chain_plugin>());
         app->exec();
         return;
      } FC_LOG_AND_DROP()
      BOOST_CHECK(!"app threw exception see logged error");
   } );
   auto on_exit = fc::make_scoped_exit([&]() {
      app->quit();
      if (app_thread.joinable())
         app_thread.join();
   });

   BOOST_REQUIRE(plugin_fut.wait_for(30s) == std::future_status::ready);
   chain_plugin* chain_plug = plugin_fut.get();
   activate_protocol_features_set_bios_contract(app, chain_plug);
   test(app, chain_plug);

   bool profile_written = false;
   for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(temp.path()))
      profile_written = profile_written || entry.path().extension() == ".profile";
   BOOST_TEST(profile_written);
}

} // namespace

// With --profile-account, sys-vm-jit runs contracts on its profiling runtime, which writes the profiled account's
// profile to the working directory.
BOOST_AUTO_TEST_CASE(profiled_account_runs_its_contract) {
   try {
      with_profiling_node({}, [](appbase::scoped_app& app, chain_plugin* chain_plug) {
         signed_transaction trx;
         trx.actions.emplace_back(vector<permission_level>{{config::system_account_name, config::active_name}},
                                  config::system_account_name, "reqauth"_n,
                                  fc::raw::pack(config::system_account_name));
         const transaction_trace_ptr trace =
            push_input_trx(app, chain_plug->chain(), config::system_account_name, trx);
         BOOST_REQUIRE(trace->receipt);
      });
   } FC_LOG_AND_RETHROW()
}

// Read-only threads run the profiled account's code and an unprofiled account's code at the same time, each on its own
// execution context.
BOOST_AUTO_TEST_CASE(profiled_account_on_read_only_threads) {
   try {
      with_profiling_node({ "--read-only-threads=3",
                            "--read-only-write-window-time-us=100000",
                            "--read-only-read-window-time-us=400000" },
                          [](appbase::scoped_app& app, chain_plugin* chain_plug) {
         using namespace std::chrono_literals;
         constexpr account_name unprofiled = "unprofiled"_n;
         create_account(app, chain_plug->chain(), unprofiled, config::system_account_name);
         set_code(app, chain_plug->chain(), unprofiled, testing::contracts::sysio_bios_wasm());
         const auto& pfm = chain_plug->chain().get_protocol_feature_manager();
         const digest_type feature_digest =
            *pfm.get_builtin_digest(builtin_protocol_feature_t::reserved_second_protocol_feature);

         constexpr size_t num_trxs = 600;
         std::atomic<size_t> num_done = 0;
         std::atomic<size_t> num_failed = 0;
         for (size_t i = 0; i < num_trxs; ++i) {
            // Every other transaction runs the bios contract of the unprofiled account.
            packed_transaction_ptr ptrx = make_bios_ro_trx(chain_plug->chain());
            if (i % 2) {
               signed_transaction trx;
               trx.expiration = fc::time_point_sec{fc::time_point::now() + fc::seconds(30)};
               trx.actions.emplace_back(vector<permission_level>{}, unprofiled, "reqactivated"_n,
                                        fc::raw::pack(feature_digest));
               ptrx = std::make_shared<packed_transaction>(std::move(trx));
            }
            app->executor().post( priority::low, exec_queue::read_exclusive, [ptrx, &app, &num_done, &num_failed]() {
               app->get_method<plugin_interface::incoming::methods::transaction_async>()(ptrx,
                  false, // api_trx
                  transaction_metadata::trx_type::read_only,
                  true, // return_failure_traces
                  [&num_done, &num_failed](const next_function_variant<transaction_trace_ptr>& result) {
                     if (std::holds_alternative<fc::exception_ptr>(result) ||
                         std::get<transaction_trace_ptr>(result)->except)
                        ++num_failed;
                     ++num_done;
                  });
            });
         }
         const fc::time_point deadline = fc::time_point::now() + fc::seconds(60);
         while (num_done < num_trxs && fc::time_point::now() < deadline)
            std::this_thread::sleep_for(10ms);
         BOOST_REQUIRE_EQUAL(num_done.load(), num_trxs);
         BOOST_TEST(num_failed.load() == 0u);
      });
   } FC_LOG_AND_RETHROW()
}
#endif

BOOST_AUTO_TEST_SUITE_END()
