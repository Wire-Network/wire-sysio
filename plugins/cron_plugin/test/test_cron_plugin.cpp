#include <boost/test/unit_test.hpp>

#include <atomic>
#include <chrono>
#include <fc/filesystem.hpp>
#include <future>
#include <string>
#include <sysio/chain/exceptions.hpp>
#include <sysio/cron_plugin.hpp>
#include <vector>

namespace {

/// Initialize `app` with only cron_plugin and `--cron-threads threads`, keeping its data and config under `dir`.
bool initialize_cron_plugin(appbase::scoped_app& app, const std::string& dir, const char* threads) {
   std::vector<const char*> argv{"test_cron_plugin", "--data-dir", dir.c_str(), "--config-dir", dir.c_str(),
                                 "--cron-threads",   threads};
   return app->initialize<sysio::cron_plugin>(argv.size(), const_cast<char**>(argv.data()));
}

} // namespace

BOOST_AUTO_TEST_SUITE(cron_plugin_options)

BOOST_AUTO_TEST_CASE(cron_threads_zero_is_rejected) {
   fc::temp_directory temp;
   const std::string dir = temp.path().string();
   appbase::scoped_app app;
   BOOST_CHECK_EXCEPTION(initialize_cron_plugin(app, dir, "0"), sysio::chain::plugin_config_exception,
                         [](const sysio::chain::plugin_config_exception& e) {
                            return e.to_detail_string().find("--cron-threads must be greater than 0") !=
                                   std::string::npos;
                         });
}

BOOST_AUTO_TEST_CASE(cron_threads_one_runs_jobs) {
   fc::temp_directory temp;
   const std::string dir = temp.path().string();
   std::promise<void> fired;
   std::atomic_bool first{true};
   appbase::scoped_app app;
   BOOST_REQUIRE(initialize_cron_plugin(app, dir, "1"));
   app->startup();

   sysio::cron_plugin& plugin = app->get_plugin<sysio::cron_plugin>();
   BOOST_CHECK(plugin.cron_service().is_running());
   plugin.add_job({.milliseconds = {sysio::cron_service::job_schedule::step_value{100}}}, [&] {
      if (first.exchange(false))
         fired.set_value();
   });
   BOOST_CHECK(fired.get_future().wait_for(std::chrono::seconds(3)) == std::future_status::ready);
}

BOOST_AUTO_TEST_SUITE_END()
