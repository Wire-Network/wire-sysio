#include "query_fixture.hpp"
#include "query_schema.hpp"

#include <fc/scoped_exit.hpp>
#include <sysio/chain/app.hpp>
#include <sysio/chain_api_plugin/chain_api_plugin.hpp>
#include <sysio/producer_plugin/producer_plugin.hpp>
#include <sysio/query_engine_plugin/query_engine_plugin.hpp>

#include <boost/asio/local/stream_protocol.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

#include <magic_enum/magic_enum.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>

using namespace sysio;
using namespace sysio::query_engine;
using namespace sysio::query_engine::test;
namespace http = boost::beast::http;
namespace {
constexpr auto socket_name = "query.sock";
constexpr auto genesis_name = "genesis.json";
constexpr auto all_rows_sql = "SELECT beneficiary, COUNT(*) AS records, SUM(amount) AS total FROM positions OWNER "
                              "'sample' GROUP BY beneficiary ORDER BY total DESC";
constexpr auto selected_sql = "SELECT * FROM sample.positions WHERE key.id = 1";
constexpr auto table_route = "/v1/chain/get_table_rows";
/// A chain read registered on the read-only queue, so a blocked application thread holds it with its body admitted.
constexpr auto chain_read_route = "/v1/chain/get_block_header_state";
constexpr auto expect_continue = "100-continue";
constexpr int http_version = 11;
constexpr uint32_t default_read_threads = 2;
constexpr auto write_window_option = "read-only-write-window-time-us";
/// http_plugin's budget for request and response bytes held at once, in MiB.
constexpr auto bytes_in_flight_option = "http-max-bytes-in-flight-mb";
/// producer_plugin's option naming the producers this node signs for.
constexpr auto producer_name_option = "producer-name";
/// Real-clock request deadlines include read-window waits; a generous default keeps runs on a loaded
/// host deterministic unless a test pins its own timeout.
constexpr auto default_query_timeout = std::chrono::seconds(10);

/// Actual application and dependency closure, with an explicitly disabled TCP listener.
struct http_application {
   fc::temp_directory directory;
   chain::application application{
      {.enable_logging_config = false,
       .enable_resource_monitor = false,
       .sighup_loads_logging_config = false,
       .log_on_exit = false}
   };
   std::thread loop;
   std::promise<chain::exit_code::exit_code> exit;
   std::future<chain::exit_code::exit_code> exited = exit.get_future();
   std::filesystem::path socket = directory.path() / socket_name;
   bool initialized = false;
   bool http_enabled = false;
   bool has_listener = false;
   std::atomic<uint64_t> query_requests{0}, denied_table_requests{0};
   std::atomic<uint64_t> chain_read_requests{0};

   /// Enablement is supplied via the public --plugin option, never a test route.
   chain::exit_code::exit_code initialize(bool enabled, uint32_t read_threads = default_read_threads,
                                          const std::vector<std::string>& extra = {},
                                          const std::string& read_mode = "head", bool listener = true,
                                          bool enable_http = true) {
      appbase::application_base::register_plugin<sysio::query_engine_plugin>();
      appbase::application_base::register_plugin<http_plugin>();
      appbase::application_base::register_plugin<chain_api_plugin>();
      http_enabled = enable_http;
      has_listener = listener;
      const auto genesis = directory.path() / genesis_name;
      std::ofstream(genesis) << fc::json::to_string(testing::base_tester::default_genesis(), fc::time_point::maximum());
      std::vector<std::string> args{"query-http-test",
                                    "--data-dir",
                                    directory.path().string(),
                                    "--config-dir",
                                    directory.path().string(),
                                    "--genesis-json",
                                    genesis.string(),
                                    "--http-server-address",
                                    "",
                                    "--unix-socket-path",
                                    listener ? socket.string() : "",
                                    "--read-mode",
                                    read_mode,
                                    "--read-only-threads",
                                    std::to_string(read_threads),
                                    "--chain-state-db-size-mb",
                                    "64",
                                    "--chain-state-db-guard-size-mb",
                                    "0"};
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
      // chain_plugin registers this option only in builds with the OC runtime.
      args.insert(args.end(), {"--sys-vm-oc-enable", "none"});
#endif
      if (enabled)
         args.insert(args.end(), {"--plugin", "sysio::query_engine_plugin"});
      if (enable_http)
         args.insert(args.end(), {"--plugin", "sysio::chain_api_plugin", "--plugin", "sysio::http_plugin"});
      args.insert(args.end(), extra.begin(), extra.end());
      const auto timeout_flag = flag(option::timeout_ms);
      if (std::find(extra.begin(), extra.end(), timeout_flag) == extra.end())
         args.insert(args.end(),
                     {timeout_flag, std::to_string(std::chrono::milliseconds(default_query_timeout).count())});
      std::vector<char*> argv;
      for (auto& argument : args)
         argv.push_back(argument.data());
      const auto result = application.init<producer_plugin>(argv.size(), argv.data());
      initialized = result == chain::exit_code::SUCCESS;
      return result;
   }

   /// Startup and shutdown both run through the real application executor.
   void start() {
      BOOST_REQUIRE(initialized);
      // The ingress observer also denies the old table route: a hidden HTTP read cannot succeed.
      if (http_enabled)
         app().get_plugin<http_plugin>().register_update_metrics([this](http_plugin::metrics request) {
            if (request.target == constants::endpoint)
               ++query_requests;
            if (request.target == chain_read_route)
               ++chain_read_requests;
            if (request.target == table_route) {
               ++denied_table_requests;
               throw std::runtime_error("Table HTTP route denied by query integration test");
            }
         });
      loop = std::thread([this] { exit.set_value(application.exec()); });
      const auto deadline = query_budget::clock::now() + test_wait;
      while (http_enabled && has_listener && !app().get_plugin<http_plugin>().listening()) {
         BOOST_REQUIRE(exited.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready);
         BOOST_REQUIRE(query_budget::clock::now() < deadline);
         std::this_thread::yield();
      }
      write([] {}); // Also wait for startup of plugins ordered after the HTTP listener.
   }

   /// Run the application until its startup guards reject the configuration, and return the exit code.
   chain::exit_code::exit_code run_until_startup_fails() {
      BOOST_REQUIRE(initialized);
      loop = std::thread([this] { exit.set_value(application.exec()); });
      const auto finished = exited.wait_for(test_wait);
      if (finished != std::future_status::ready)
         app().quit();
      BOOST_REQUIRE(finished == std::future_status::ready);
      return exited.get();
   }

   /// Queue actual state mutations on the same read/write executor used by nodeop.
   std::future<void> post_write(std::function<void()> function) {
      auto completion = std::make_shared<std::promise<void>>();
      auto result = completion->get_future();
      app().executor().post(priority::medium, exec_queue::read_write, [function = std::move(function), completion] {
         try {
            function();
            completion->set_value();
         } catch (...) {
            completion->set_exception(std::current_exception());
         }
      });
      return result;
   }
   void write(std::function<void()> function) {
      auto result = post_write(std::move(function));
      BOOST_REQUIRE(result.wait_for(test_wait) == std::future_status::ready);
      result.get();
   }

   /// Captures use the real read-exclusive queue, exactly as the plugin schedules them: only the
   /// producer's read workers drain it, inside a read window the app thread cannot enter.
   void post_read(std::function<void()> function) {
      app().executor().post(priority::medium_low, exec_queue::read_exclusive, std::move(function));
   }

   /// Copy ABI bytes on the read executor; the description is resolved outside its callbacks.
   std::vector<table_schema> describe(const ast_query& ast, query_budget& budget) {
      auto completion = std::make_shared<std::promise<std::vector<table_schema>>>();
      auto result = completion->get_future();
      post_read([&ast, &budget, completion] {
         try {
            local_table_source source(app().get_plugin<chain_plugin>().chain());
            completion->set_value(source.capture_abis(ast, budget));
         } catch (...) {
            completion->set_exception(std::current_exception());
         }
      });
      BOOST_REQUIRE(result.wait_for(test_wait) == std::future_status::ready);
      auto schemas = result.get();
      for (auto& schema : schemas)
         resolve_schema(schema, ast.table, budget);
      return schemas;
   }

   /// Copy signed blocks from the real WASM fixture and apply them as scheduled writes.
   std::future<void> post_sync(chain_fixture& fixture) {
      std::vector<chain::signed_block_ptr> blocks;
      for (uint32_t i = 1; i <= fixture.control->head().block_num(); ++i)
         blocks.push_back(fixture.control->fetch_block_by_number(i));
      return post_write([blocks = std::move(blocks)] {
         auto& control = app().get_plugin<chain_plugin>().chain();
         for (const auto& block : blocks) {
            if (block->block_num() <= control.head().block_num())
               continue;
            control.accept_block(block->calculate_id(), block);
            app().get_plugin<producer_plugin>().on_incoming_block();
         }
      });
   }

   /// Await scheduled blocks without accessing the controller from the test thread.
   void sync(chain_fixture& fixture) {
      auto result = post_sync(fixture);
      BOOST_REQUIRE(result.wait_for(test_wait) == std::future_status::ready);
      result.get();
   }

   /// Choose whether to send the request body.
   enum class request_write { full, header_only };

   /// Send a production request and read its first reply. Header-only mode leaves the body unsent.
   http::response<http::string_body> request(std::string body, const char* route = constants::endpoint,
                                            request_write write = request_write::full) {
      boost::asio::io_context io;
      boost::beast::basic_stream<boost::asio::local::stream_protocol> stream(io);
      http::request<http::string_body> request{http::verb::post, route, http_version};
      request.set(http::field::host, "localhost");
      request.set(http::field::content_type, "application/json");
      request.body() = std::move(body);
      request.prepare_payload();
      if (write == request_write::header_only)
         request.set(http::field::expect, expect_continue);
      http::request_serializer<http::string_body> serializer{request};
      boost::beast::flat_buffer buffer;
      http::response<http::string_body> response;
      boost::system::error_code failure;
      stream.expires_after(test_wait);
      stream.async_connect(boost::asio::local::stream_protocol::endpoint(socket.string()),
                           [&](boost::system::error_code error) {
                              if (error) {
                                 failure = error;
                                 return;
                              }
                              const auto read_reply = [&](boost::system::error_code error, size_t) {
                                 if (error) {
                                    failure = error;
                                    return;
                                 }
                                 http::async_read(stream, buffer, response,
                                                  [&](boost::system::error_code error, size_t) { failure = error; });
                              };
                              if (write == request_write::header_only)
                                 http::async_write_header(stream, serializer, read_reply);
                              else
                                 http::async_write(stream, serializer, read_reply);
                           });
      io.run();
      if (failure)
         throw boost::system::system_error(failure);
      if (response.result() == http::status::ok && route == std::string(constants::endpoint))
         validate_response(response.body());
      if (response.result() == http::status::no_content)
         BOOST_CHECK(response.body().empty());
      return response;
   }
   /// Shutdown is callable explicitly so retained C++ service handles can be tested.
   void stop() {
      if (loop.joinable()) {
         app().quit();
         loop.join();
      }
   }
   ~http_application() { stop(); }
};
} // namespace

/// Opt-in registration, real controller access, IDs, errors, notifications and schema on the wire.
BOOST_AUTO_TEST_CASE(query_http_plugin_route) {
   chain_fixture fixture;
   http_application server;
   BOOST_REQUIRE(server.initialize(true) == chain::exit_code::SUCCESS);
   server.start();
   server.sync(fixture);
   BOOST_CHECK(server.request("{}", table_route).result() == http::status::internal_server_error);
   const auto response = server.request(request_body(all_rows_sql));
   BOOST_REQUIRE(response.result() == http::status::ok);
   const auto result = fc::json::from_string(response.body())["result"];
   BOOST_CHECK_EQUAL(result["rows"][size_t{0}]["total"].as_string(), "150");
   BOOST_CHECK_EQUAL(result["state"]["block_id"].as_string(), fixture.control->head().id().str());
   BOOST_CHECK_EQUAL(result["state"]["read_mode"].as_string(), "head");
   BOOST_CHECK(!result["state"]["synced"].as_bool());
   BOOST_CHECK_EQUAL(server.query_requests.load(), 1);
   BOOST_CHECK_EQUAL(server.denied_table_requests.load(), 1);
   server.request(request_body(selected_sql));
   for (
      const auto& body :
      {std::string("{"), std::string("[]"), std::string("{}"),
       std::string(
          R"({"jsonrpc":"2.0","id":true,"method":"query.execute","params":{"query":"SELECT * FROM sample.positions"}})"),
       std::string(R"({"jsonrpc":"2.0","id":4294967296,"method":"query.execute","params":{"query":"x"}})"),
       std::string(R"({"jsonrpc":"2.0","id":null,"method":"unknown"})"),
       std::string(R"({"jsonrpc":"2.0","id":1,"method":"query.execute","params":{"query":"x","owner":"sample"}})"),
       request_body("SELECT * FROM sample.positions JOIN other.positions"),
       request_body("SELECT missing FROM sample.positions")}) {
      const auto error = server.request(body);
      BOOST_REQUIRE(error.result() == http::status::ok);
      BOOST_CHECK(fc::json::from_string(error.body()).get_object().contains("error"));
   }
   // The error contract on the wire: numeric code, retryability, 1-based position and the echoed ID.
   const auto syntax =
      fc::json::from_string(server.request(request_body("SELECT * FROM sample.positions JOIN other.positions")).body());
   BOOST_CHECK_EQUAL(syntax["id"].as_string(), "test");
   BOOST_CHECK_EQUAL(syntax["error"]["code"].as_int64(), error_code(error_kind::QUERY_SYNTAX));
   BOOST_CHECK_EQUAL(syntax["error"]["data"]["kind"].as_string(), "QUERY_SYNTAX");
   BOOST_CHECK(!syntax["error"]["data"]["retryable"].as_bool());
   BOOST_CHECK_EQUAL(syntax["error"]["data"]["line"].as_uint64(), 1);
   BOOST_CHECK_EQUAL(syntax["error"]["data"]["column"].as_uint64(), 32);
   for (const auto& body :
        {R"({"jsonrpc":"2.0","method":"query.execute","params":{"query":"SELECT * FROM sample.positions"}})",
         R"({"jsonrpc":"2.0","method":"query.execute","params":{"query":"bad sql"}})",
         R"({"jsonrpc":"2.0","method":"unknown"})"}) {
      BOOST_CHECK(server.request(body).result() == http::status::no_content);
   }
   for (const auto* id : {"null", "4294967295", "-4294967295", "1.0e2", "\"9007199254740993\""}) {
      const auto body =
         std::string(R"({"jsonrpc":"2.0","id":)") + id +
         R"(,"method":"query.execute","params":{"query":"SELECT COUNT(*) AS records FROM sample.positions"}})";
      BOOST_CHECK(server.request(body).result() == http::status::ok);
   }
   fixture.put(1, chain_fixture::position(600));
   server.sync(fixture);
   const auto updated = fc::json::from_string(server.request(request_body(all_rows_sql)).body())["result"];
   BOOST_CHECK_EQUAL(updated["rows"][size_t{0}]["total"].as_string(), "690");
   BOOST_CHECK_EQUAL(server.denied_table_requests.load(), 1);
}

/// Registration alone does not enable the endpoint or initialize its service.
BOOST_AUTO_TEST_CASE(query_http_plugin_disabled) {
   http_application server;
   BOOST_REQUIRE(server.initialize(false) == chain::exit_code::SUCCESS);
   server.start();
   BOOST_CHECK(server.request(request_body(selected_sql)).result() == http::status::not_found);
}

/// The plugin starts on a configured producer like on any node. producer_plugin refuses read-only threads
/// on a producer, so every query that parses fails with STATE_UNAVAILABLE naming read-only-threads. The
/// harness never enables stale production, so the node is a configured producer that does not produce.
BOOST_AUTO_TEST_CASE(query_http_accepts_producer) {
   constexpr uint32_t no_read_threads = 0;
   const std::vector<std::string> producer = {flag(producer_name_option),
                                              chain::config::system_account_name.to_string()};
   http_application server;
   BOOST_REQUIRE(server.initialize(true, no_read_threads, producer) == chain::exit_code::SUCCESS);
   server.start();
   const auto response = fc::json::from_string(server.request(request_body(selected_sql)).body());
   BOOST_REQUIRE_MESSAGE(response.get_object().contains("error"),
                         fc::json::to_string(response, fc::time_point::maximum()));
   BOOST_CHECK_EQUAL(response["error"]["code"].as_int64(), error_code(error_kind::STATE_UNAVAILABLE));
   BOOST_CHECK_EQUAL(response["error"]["data"]["kind"].as_string(),
                     std::string(magic_enum::enum_name(error_kind::STATE_UNAVAILABLE)));
   BOOST_CHECK_EQUAL(response["error"]["data"]["limit"].as_string(), bound::read_only_threads);
}

/// Startup rejects speculative chain state independently of HTTP enablement.
BOOST_AUTO_TEST_CASE(query_http_startup_guards) {
   http_application server;
   BOOST_REQUIRE(server.initialize(true, default_read_threads, {}, "speculative") == chain::exit_code::SUCCESS);
   BOOST_CHECK(server.run_until_startup_fails() != chain::exit_code::SUCCESS);
}

/// Reads run on the read-exclusive queue, which only read-only threads drain: a node without them starts,
/// and every query that parses fails at once with STATE_UNAVAILABLE naming read-only-threads, releasing its
/// admission instead of queueing a read nothing would run.
BOOST_AUTO_TEST_CASE(query_http_without_read_threads_fails_queries) {
   constexpr uint32_t no_read_threads = 0;
   constexpr uint64_t queries = 2;
   static_assert(queries <= sysio::query_engine::defaults::max_in_flight,
                 "the failed queries must fit the default admission even before any is released");
   http_application server;
   BOOST_REQUIRE(server.initialize(true, no_read_threads) == chain::exit_code::SUCCESS);
   server.start();
   const auto service = app().get_plugin<sysio::query_engine_plugin>().get_query_service();
   BOOST_REQUIRE(service);
   for (uint64_t call = 0; call < queries; ++call)
      BOOST_CHECK_EXCEPTION(service->execute(selected_sql), query_error, [](const query_error& error) {
         return error.kind == error_kind::STATE_UNAVAILABLE && error.limit == bound::read_only_threads;
      });
   const auto engine = std::dynamic_pointer_cast<sysio::query_engine::query_engine>(
      app().get_plugin<sysio::query_engine_plugin>().get_query_service());
   BOOST_REQUIRE(engine);
   // Admission is released when a worker drops the failed task, after execute() has already returned.
   await([&] { return engine->stats().in_flight == 0; });
   const auto stats = engine->stats();
   BOOST_CHECK_EQUAL(stats.failed[*magic_enum::enum_index(error_kind::STATE_UNAVAILABLE)], queries);
   BOOST_CHECK_EQUAL(stats.rejected_busy, 0);
}

/// A configured capture bound may only tighten producer_plugin's read-only transaction budget: a value
/// within the request timeout still fails at startup once it exceeds that budget.
BOOST_AUTO_TEST_CASE(query_http_capture_bound_cannot_exceed_read_only_budget) {
   {
      http_application server;
      BOOST_REQUIRE(server.initialize(true, default_read_threads, {flag(option::max_capture_ms), "500"}) ==
                    chain::exit_code::SUCCESS);
      BOOST_CHECK(server.run_until_startup_fails() != chain::exit_code::SUCCESS);
   }
   chain_fixture fixture;
   http_application server;
   BOOST_REQUIRE(server.initialize(true, default_read_threads, {flag(option::max_capture_ms), "5"}) ==
                 chain::exit_code::SUCCESS);
   server.start();
   server.sync(fixture);
   BOOST_CHECK(
      fc::json::from_string(server.request(request_body(selected_sql)).body()).get_object().contains("result"));
}

/// The capture bound is producer_plugin's read-only transaction budget: the smaller of
/// max-transaction-time and the read window less the minimum producer_plugin keeps free of new work.
/// Inside a read window, the deadline producer_plugin reports lies ahead by at most the window.
BOOST_AUTO_TEST_CASE(query_http_capture_bound_follows_the_read_window) {
   constexpr auto read_window = std::chrono::milliseconds(30);
   // The floor producer_plugin keeps free of new work in every read window, per its option help.
   constexpr auto read_window_minimum = std::chrono::milliseconds(10);
   chain_fixture fixture;
   http_application server;
   BOOST_REQUIRE(
      server.initialize(true, default_read_threads,
                        {flag(bound::read_window), std::to_string(std::chrono::microseconds(read_window).count())}) ==
      chain::exit_code::SUCCESS);
   server.start();
   server.sync(fixture);
   const auto engine = std::dynamic_pointer_cast<sysio::query_engine::query_engine>(
      app().get_plugin<sysio::query_engine_plugin>().get_query_service());
   BOOST_REQUIRE(engine);
   BOOST_CHECK(engine->config().max_capture == read_window - read_window_minimum);
   BOOST_CHECK_EQUAL(engine->config().max_capture.count(),
                     app().get_plugin<producer_plugin>().get_read_only_max_transaction_time().count());
   // The window time the plugin binds on every read agrees with producer_plugin's deadline.
   std::promise<std::pair<fc::microseconds, std::chrono::microseconds>> remaining_completion;
   auto remaining = remaining_completion.get_future();
   server.post_read([&] {
      const auto& producer = app().get_plugin<producer_plugin>();
      remaining_completion.set_value({producer.get_read_only_window_deadline() - fc::time_point::now(),
                                      sysio::query_engine_plugin::read_window_remaining(producer)});
   });
   BOOST_REQUIRE(remaining.wait_for(test_wait) == std::future_status::ready);
   const auto [direct, plugin_remaining] = remaining.get();
   // The task was popped while the window was open; a preempted thread may measure a hair past its end.
   constexpr auto scheduling_margin = std::chrono::milliseconds(5);
   BOOST_CHECK_GT(direct.count(), -std::chrono::microseconds(scheduling_margin).count());
   BOOST_CHECK_LE(direct.count(), std::chrono::microseconds(read_window).count());
   BOOST_CHECK_LE(std::abs(plugin_remaining.count() - direct.count()),
                  std::chrono::microseconds(scheduling_margin).count());
   BOOST_CHECK(
      fc::json::from_string(server.request(request_body(selected_sql)).body()).get_object().contains("result"));
   // The plugin binds that window on every read: a budget the engine ran carries the capture deadline
   // the read API set, no later than one window after the read.
   const auto budget = engine->create_budget();
   BOOST_CHECK_EQUAL(engine->execute(selected_sql, budget).rows.size(), 1);
   BOOST_REQUIRE(budget->capture_deadline);
   BOOST_CHECK(*budget->capture_deadline <= query_budget::clock::now() + read_window);
   BOOST_CHECK(*budget->capture_deadline > budget->started);
}

/// Chain reads run on the read-exclusive queue, which the application thread never drains: with a
/// write window longer than the request deadline, a query cannot complete on the main thread the way
/// a read_only task would, and times out waiting for a read window.
BOOST_AUTO_TEST_CASE(query_http_reads_wait_for_a_read_window) {
   chain_fixture fixture;
   http_application server;
   constexpr auto long_write_window = std::chrono::seconds(30);
   constexpr auto short_timeout = std::chrono::milliseconds(500);
   BOOST_REQUIRE(server.initialize(
                    true, default_read_threads,
                    {flag(write_window_option), std::to_string(std::chrono::microseconds(long_write_window).count()),
                     flag(option::timeout_ms), std::to_string(short_timeout.count())}) == chain::exit_code::SUCCESS);
   server.start();
   server.sync(fixture);
   const auto response = fc::json::from_string(server.request(request_body(selected_sql)).body());
   BOOST_REQUIRE_MESSAGE(response.get_object().contains("error"),
                         fc::json::to_string(response, fc::time_point::maximum()));
   BOOST_CHECK_EQUAL(response["error"]["data"]["kind"].as_string(), "QUERY_TIMEOUT");
}

/// Registering HTTP never makes it a required dependency; execute remains usable without listeners.
BOOST_AUTO_TEST_CASE(query_service_without_http) {
   for (const uint32_t read_threads : {1, 2}) {
      for (const bool http_enabled : {false, true}) {
         chain_fixture fixture;
         http_application server;
         BOOST_REQUIRE(server.initialize(true, read_threads, {}, "head", false, http_enabled) ==
                       chain::exit_code::SUCCESS);
         auto& plugin = app().get_plugin<sysio::query_engine_plugin>();
         BOOST_CHECK(!plugin.get_query_service());
         if (!http_enabled) {
            BOOST_CHECK(app().get_plugin<http_plugin>().get_state() == appbase::abstract_plugin::registered);
            BOOST_CHECK(app().get_plugin<chain_api_plugin>().get_state() == appbase::abstract_plugin::registered);
         }
         server.start();
         server.sync(fixture);
         auto service = plugin.get_query_service();
         BOOST_REQUIRE(service);
         std::optional<error_kind> application_error;
         server.write([&] {
            try {
               service->execute(selected_sql, query_options{.timeout = std::chrono::milliseconds(0)});
            } catch (const query_error& error) {
               application_error = error.kind;
            }
         });
         BOOST_REQUIRE(application_error);
         BOOST_CHECK(*application_error == error_kind::INVALID_PARAMS);
         const auto result = service->execute(all_rows_sql, query_options{.limit = 1});
         BOOST_REQUIRE_EQUAL(result.rows.size(), 1);
         BOOST_CHECK_EQUAL(result.rows[0]["total"].as_string(), "150");
         BOOST_CHECK_EQUAL(result.state["block_id"].as_string(), fixture.control->head().id().str());
         BOOST_CHECK_EQUAL(server.query_requests.load(), 0);
         server.stop();
         BOOST_CHECK(!app().find_plugin<sysio::query_engine_plugin>());
         BOOST_CHECK_EXCEPTION(service->execute(selected_sql), query_error,
                               [](const auto& error) { return error.kind == error_kind::QUERY_CANCELLED; });
      }
   }
}

/// Irreversible mode reads only the locally applied finalized state and labels it explicitly.
BOOST_AUTO_TEST_CASE(query_http_irreversible_read_mode) {
   chain_fixture fixture;
   fixture.produce_blocks(3);
   http_application server;
   BOOST_REQUIRE(server.initialize(true, default_read_threads, {}, "irreversible") == chain::exit_code::SUCCESS);
   server.start();
   server.sync(fixture);
   const auto response = fc::json::from_string(server.request(request_body(all_rows_sql)).body());
   BOOST_REQUIRE_MESSAGE(response.get_object().contains("result"),
                         fc::json::to_string(response, fc::time_point::maximum()));
   const auto& result = response["result"];
   BOOST_CHECK_EQUAL(result["state"]["read_mode"].as_string(), "irreversible");
   BOOST_CHECK_EQUAL(result["rows"][size_t{0}]["total"].as_string(), "150");
   BOOST_CHECK_LE(result["state"]["block_num"].as_uint64(), result["state"]["last_irreversible_block_num"].as_uint64());
}

/// HTTP pages over the complete ordered output: pages concatenate to the full result even when that
/// result exceeds `query-max-result-rows`, which a single unpaged request still fails with QUERY_LIMIT.
BOOST_AUTO_TEST_CASE(query_http_paging_options) {
   constexpr uint32_t seeded_rows = 9;
   constexpr uint64_t fixture_rows = 3;
   constexpr uint64_t total_rows = fixture_rows + seeded_rows;
   constexpr uint64_t result_row_cap = 5;
   constexpr uint64_t page_size = 4;
   constexpr auto rows_sql = "SELECT key.id AS id, amount FROM sample.positions";
   chain_fixture fixture;
   fixture.seed(account, fixture_rows + 1, seeded_rows, "carol"_n, 5);
   fixture.produce_block();
   http_application server;
   BOOST_REQUIRE(
      server.initialize(true, default_read_threads, {flag(option::max_result_rows), std::to_string(result_row_cap)}) ==
      chain::exit_code::SUCCESS);
   server.start();
   server.sync(fixture);
   const auto query = [&](const std::string& members) {
      const auto response = server.request(request_body(rows_sql, members));
      BOOST_REQUIRE(response.result() == http::status::ok);
      return fc::json::from_string(response.body());
   };

   const auto unpaged = query("");
   BOOST_REQUIRE(unpaged.get_object().contains(response_field::error));
   BOOST_CHECK_EQUAL(unpaged[response_field::error][response_field::data][response_field::kind].as_string(),
                     magic_enum::enum_name(error_kind::QUERY_LIMIT));
   BOOST_CHECK_EQUAL(unpaged[response_field::error][response_field::data][response_field::limit].as_string(),
                     option::max_result_rows);

   // An explicit limit is still capped: one row above the cap fails the same way, the cap itself pages.
   const auto above_cap = query(R"(,"limit":)" + std::to_string(result_row_cap + 1));
   BOOST_REQUIRE(above_cap.get_object().contains(response_field::error));
   const auto& above_cap_data = above_cap[response_field::error][response_field::data];
   BOOST_CHECK_EQUAL(above_cap_data[response_field::kind].as_string(), magic_enum::enum_name(error_kind::QUERY_LIMIT));
   BOOST_CHECK_EQUAL(above_cap_data[response_field::limit].as_string(), option::max_result_rows);
   const auto at_cap = query(R"(,"limit":)" + std::to_string(result_row_cap));
   BOOST_REQUIRE_MESSAGE(at_cap.get_object().contains(response_field::result),
                         fc::json::to_string(at_cap, fc::time_point::maximum()));
   const auto& at_cap_page = at_cap[response_field::result][response_field::page];
   BOOST_CHECK_EQUAL(at_cap[response_field::result][response_field::rows].get_array().size(), result_row_cap);
   BOOST_CHECK_EQUAL(at_cap_page[response_field::limit].as_string(), std::to_string(result_row_cap));
   BOOST_CHECK_EQUAL(at_cap_page[response_field::total_rows].as_string(), std::to_string(total_rows));
   BOOST_CHECK(at_cap_page[response_field::has_more].as_bool());

   std::vector<std::string> ids;
   for (uint64_t offset = 0;; offset += page_size) {
      BOOST_REQUIRE_LT(offset, total_rows);
      const auto response =
         query(R"(,"limit":)" + std::to_string(page_size) + R"(,"offset":)" + std::to_string(offset));
      BOOST_REQUIRE_MESSAGE(response.get_object().contains(response_field::result),
                            fc::json::to_string(response, fc::time_point::maximum()));
      const auto& result = response[response_field::result];
      BOOST_CHECK_EQUAL(result[response_field::schema_version].as_string(), constants::schema_version);
      BOOST_CHECK(result[response_field::complete].as_bool());
      BOOST_CHECK_EQUAL(result[response_field::page][response_field::offset].as_string(), std::to_string(offset));
      BOOST_CHECK_EQUAL(result[response_field::page][response_field::limit].as_string(), std::to_string(page_size));
      BOOST_CHECK_EQUAL(result[response_field::page][response_field::total_rows].as_string(),
                        std::to_string(total_rows));
      for (const auto& row : result[response_field::rows].get_array())
         ids.push_back(row["id"].as_string());
      if (!result[response_field::page][response_field::has_more].as_bool())
         break;
   }
   BOOST_REQUIRE_EQUAL(ids.size(), total_rows);
   for (uint64_t i = 0; i < total_rows; ++i)
      BOOST_CHECK_EQUAL(ids[i], std::to_string(i + 1));

   const auto beyond = query(R"(,"offset":)" + std::to_string(total_rows + fixture_rows));
   BOOST_REQUIRE(beyond.get_object().contains(response_field::result));
   BOOST_CHECK(beyond[response_field::result][response_field::rows].get_array().empty());
   BOOST_CHECK(!beyond[response_field::result][response_field::page][response_field::has_more].as_bool());
   BOOST_CHECK_EQUAL(beyond[response_field::result][response_field::page][response_field::total_rows].as_string(),
                     std::to_string(total_rows));

   const auto columns_only = query(R"(,"limit":0)");
   BOOST_REQUIRE(columns_only.get_object().contains(response_field::result));
   BOOST_CHECK(columns_only[response_field::result][response_field::rows].get_array().empty());
   BOOST_CHECK_EQUAL(columns_only[response_field::result][response_field::columns].get_array().size(), 2);
   BOOST_CHECK_EQUAL(columns_only[response_field::result][response_field::page][response_field::limit].as_string(),
                     "0");
   BOOST_CHECK(columns_only[response_field::result][response_field::page][response_field::has_more].as_bool());

   // A lowered timeout_ms the query fits within still returns its page.
   const auto lowered_timeout_ms = std::chrono::milliseconds(default_query_timeout).count() - 1;
   const auto lowered = query(R"(,"limit":1,"timeout_ms":)" + std::to_string(lowered_timeout_ms));
   BOOST_REQUIRE_MESSAGE(lowered.get_object().contains(response_field::result),
                         fc::json::to_string(lowered, fc::time_point::maximum()));
   BOOST_CHECK_EQUAL(lowered[response_field::result][response_field::rows].get_array().size(), 1);

   // timeout_ms may only lower the configured deadline; malformed members are invocation errors.
   const auto raised = query(R"(,"limit":1,"timeout_ms":)" +
                             std::to_string(std::chrono::milliseconds(default_query_timeout).count() + 1));
   BOOST_CHECK_EQUAL(raised[response_field::error][response_field::data][response_field::kind].as_string(),
                     magic_enum::enum_name(error_kind::INVALID_PARAMS));
   BOOST_CHECK_EQUAL(raised[response_field::error][response_field::data][response_field::limit].as_string(),
                     option::timeout_ms);
   for (const auto* members : {R"(,"limit":"1")", R"(,"offset":-1)", R"(,"limit":1.5)", R"(,"cursor":1)"})
      BOOST_CHECK_EQUAL(query(members)[response_field::error][response_field::data][response_field::kind].as_string(),
                        magic_enum::enum_name(error_kind::INVALID_PARAMS));
}

/// A request's timeout_ms lowers its deadline, measured from ingress: while the application thread
/// holds the write window no read can capture, so the lowered request times out while the same query
/// under the configured deadline completes once the window opens.
BOOST_AUTO_TEST_CASE(query_http_timeout_ms_lowers_the_deadline) {
   constexpr auto lowered_timeout = std::chrono::milliseconds(200);
   chain_fixture fixture;
   http_application server;
   BOOST_REQUIRE(server.initialize(true) == chain::exit_code::SUCCESS);
   server.start();
   server.sync(fixture);
   auto entered = std::make_shared<std::promise<void>>();
   auto reached = entered->get_future();
   auto resume = std::make_shared<std::promise<void>>();
   const auto release = resume->get_future().share();
   auto blocked = server.post_write([entered, release] {
      entered->set_value();
      if (release.wait_for(test_wait) != std::future_status::ready)
         throw std::runtime_error("Deadline barrier was not released");
   });
   BOOST_REQUIRE(reached.wait_for(test_wait) == std::future_status::ready);
   auto lowered = std::async(std::launch::async, [&] {
      return server.request(request_body(selected_sql, R"(,"timeout_ms":)" + std::to_string(lowered_timeout.count())));
   });
   auto configured = std::async(std::launch::async, [&] { return server.request(request_body(selected_sql)); });
   const auto lowered_ready = lowered.wait_for(test_wait);
   // With the window still closed, the configured request outlives the lowered deadline by at least
   // another lowered interval rather than merely not having finished at the same instant.
   const auto configured_pending = configured.wait_for(lowered_timeout);
   resume->set_value();
   BOOST_REQUIRE(lowered_ready == std::future_status::ready);
   BOOST_CHECK(configured_pending == std::future_status::timeout);
   const auto timed_out = fc::json::from_string(lowered.get().body());
   BOOST_REQUIRE_MESSAGE(timed_out.get_object().contains(response_field::error),
                         fc::json::to_string(timed_out, fc::time_point::maximum()));
   BOOST_CHECK_EQUAL(timed_out[response_field::error][response_field::data][response_field::kind].as_string(),
                     magic_enum::enum_name(error_kind::QUERY_TIMEOUT));
   BOOST_REQUIRE(blocked.wait_for(test_wait) == std::future_status::ready);
   blocked.get();
   BOOST_REQUIRE(configured.wait_for(test_wait) == std::future_status::ready);
   const auto completed = fc::json::from_string(configured.get().body());
   BOOST_REQUIRE_MESSAGE(completed.get_object().contains(response_field::result),
                         fc::json::to_string(completed, fc::time_point::maximum()));
   BOOST_CHECK_EQUAL(completed[response_field::result][response_field::rows].get_array().size(), 1);
}

/// Saturating admission rejects another HTTP request without waiting for chain work.
BOOST_AUTO_TEST_CASE(query_http_admission_while_chain_queue_is_blocked) {
   chain_fixture fixture;
   http_application server;
   BOOST_REQUIRE(server.initialize(true, default_read_threads, {flag(option::max_in_flight), "1"}) ==
                 chain::exit_code::SUCCESS);
   server.start();
   server.sync(fixture);
   auto entered = std::make_shared<std::promise<void>>();
   auto reached = entered->get_future();
   auto resume = std::make_shared<std::promise<void>>();
   const auto release = resume->get_future().share();
   auto blocked = server.post_write([entered, release] {
      entered->set_value();
      if (release.wait_for(test_wait) != std::future_status::ready)
         throw std::runtime_error("Admission barrier was not released");
   });
   BOOST_REQUIRE(reached.wait_for(test_wait) == std::future_status::ready);
   std::array<std::future<http::response<http::string_body>>, 2> requests;
   for (auto& request : requests)
      request = std::async(std::launch::async, [&] { return server.request(request_body(selected_sql)); });
   const auto deadline = query_budget::clock::now() + test_wait;
   size_t completed = requests.size();
   while (completed == requests.size() && query_budget::clock::now() < deadline) {
      for (size_t i = 0; i < requests.size(); ++i)
         if (requests[i].wait_for(std::chrono::milliseconds(0)) == std::future_status::ready) {
            completed = i;
            break;
         }
      std::this_thread::yield();
   }
   resume->set_value();
   BOOST_REQUIRE(completed != requests.size());
   const auto busy = fc::json::from_string(requests[completed].get().body());
   BOOST_CHECK_EQUAL(busy["error"]["data"]["kind"].as_string(), "QUERY_BUSY");
   BOOST_CHECK(!busy.get_object().contains("result"));
   BOOST_REQUIRE(blocked.wait_for(test_wait) == std::future_status::ready);
   blocked.get();
   for (size_t i = 0; i < requests.size(); ++i) {
      if (i == completed)
         continue;
      BOOST_REQUIRE(requests[i].wait_for(test_wait) == std::future_status::ready);
      BOOST_CHECK(fc::json::from_string(requests[i].get().body()).get_object().contains("result"));
   }
}

/// A queued chain read holds HTTP body capacity on the query listener until its work can run.
BOOST_AUTO_TEST_CASE(query_and_chain_read_share_http_body_budget) {
   constexpr auto byte_limit_option = "--http-max-bytes-in-flight-mb=1";
   constexpr size_t byte_limit = 1024 * 1024;
   constexpr size_t response_headroom = 8 * 1024;
   constexpr size_t chain_body_size = byte_limit - response_headroom;
   constexpr size_t query_body_size = 2 * response_headroom;

   chain_fixture fixture;
   http_application server;
   BOOST_REQUIRE(server.initialize(true, default_read_threads, {byte_limit_option}) == chain::exit_code::SUCCESS);
   server.start();
   server.sync(fixture);

   const auto& plugin = app().get_plugin<http_plugin>();
   const auto block_num = fixture.control->head().block_num();
   const chain_apis::read_only::get_block_header_state_params params{.block_num_or_id = std::to_string(block_num)};
   std::string chain_body = fc::json::to_string(params, fc::time_point::maximum());
   chain_body.resize(chain_body_size, ' ');
   std::string query_body = request_body(selected_sql);
   query_body.resize(query_body_size, ' ');

   auto entered = std::make_shared<std::promise<void>>();
   auto reached = entered->get_future();
   std::promise<void> resume;
   const auto release = resume.get_future().share();
   std::future<http::response<http::string_body>> chain_response;
   auto unblock = fc::make_scoped_exit([&] { resume.set_value(); });
   auto blocked = server.post_write([entered, release] {
      entered->set_value();
      if (release.wait_for(test_wait) != std::future_status::ready)
         throw std::runtime_error("Admission barrier was not released");
   });
   BOOST_REQUIRE(reached.wait_for(test_wait) == std::future_status::ready);
   chain_response = std::async(std::launch::async, [&] { return server.request(chain_body, chain_read_route); });

   const auto wait_for = [](auto ready) {
      const auto deadline = query_budget::clock::now() + test_wait;
      while (!ready() && query_budget::clock::now() < deadline)
         std::this_thread::yield();
      return ready();
   };
   // Wait for the chain read to be dispatched with its body still counted against the budget.
   BOOST_REQUIRE(wait_for([&] {
      return server.chain_read_requests.load() == 1 && plugin.bytes_in_flight() == chain_body_size;
   }));
   const auto refused = server.request(query_body, constants::endpoint, http_application::request_write::header_only);
   BOOST_CHECK(refused.result() == http::status::service_unavailable);
   BOOST_CHECK(refused.body().find("Too many bytes in flight") != std::string::npos);
   BOOST_CHECK_EQUAL(server.query_requests.load(), 0);

   resume.set_value();
   unblock.cancel();
   BOOST_REQUIRE(blocked.wait_for(test_wait) == std::future_status::ready);
   blocked.get();
   BOOST_REQUIRE(chain_response.wait_for(test_wait) == std::future_status::ready);
   BOOST_CHECK(chain_response.get().result() == http::status::ok);
   BOOST_REQUIRE(wait_for([&] { return plugin.bytes_in_flight() == 0; }));

   const auto query = server.request(query_body);
   BOOST_REQUIRE(query.result() == http::status::ok);
   BOOST_CHECK(fc::json::from_string(query.body()).get_object().contains(response_field::result));
   BOOST_CHECK_EQUAL(server.query_requests.load(), 1);
   BOOST_CHECK(wait_for([&] { return plugin.bytes_in_flight() == 0; }));
}

/// A real executor excludes block application between pages, for one and for several read threads.
BOOST_AUTO_TEST_CASE(query_application_coherent_pages_and_capture_timeout) {
   for (const uint32_t read_threads : {1U, 2U}) {
      chain_fixture fixture;
      constexpr uint32_t extra_rows = 600;
      fixture.seed(account, 4, extra_rows, "alice"_n, 1);
      fixture.produce_block();
      http_application server;
      BOOST_REQUIRE(server.initialize(true, read_threads) == chain::exit_code::SUCCESS);
      server.start();
      server.sync(fixture);
      const auto original_head = fixture.control->head().id().str();
      fixture.put(1, chain_fixture::position(600));

      // Freeze query time while the barrier is held; test deadlines remain real wall time.
      const auto started = query_budget::clock::now();
      std::promise<void> paused, resume;
      auto reached = paused.get_future();
      auto release = resume.get_future();
      query_budget* observed_budget = nullptr;
      bool capturing = false, barrier_passed = false, used_read_window = false;
      query_budget budget({}, [&] {
         if (capturing && !barrier_passed && observed_budget->scanned_rows == constants::page_rows) {
            barrier_passed = true;
            paused.set_value();
            if (release.wait_for(test_wait) != std::future_status::ready)
               throw std::runtime_error("Capture barrier was not released");
         }
         return started;
      });
      observed_budget = &budget;
      const auto ast = parse_query("SELECT SUM(amount) AS total FROM sample.positions", budget);
      const auto plan = create_plan(ast, server.describe(ast, budget), budget);
      std::promise<captured_input> completion;
      auto captured = completion.get_future();
      server.post_read([&] {
         try {
            auto& controller = app().get_plugin<chain_plugin>().chain();
            used_read_window = !controller.is_write_window();
            local_table_source source(controller);
            capturing = true;
            auto input = source.capture(plan, budget);
            capturing = false;
            completion.set_value(std::move(input));
         } catch (...) {
            completion.set_exception(std::current_exception());
         }
      });
      const auto barrier_status = reached.wait_for(test_wait);
      if (barrier_status != std::future_status::ready)
         resume.set_value();
      BOOST_REQUIRE(barrier_status == std::future_status::ready);
      auto update = server.post_sync(fixture);
      const auto update_while_reading = update.wait_for(std::chrono::milliseconds(0));
      resume.set_value();
      BOOST_CHECK(update_while_reading == std::future_status::timeout);
      BOOST_REQUIRE(captured.wait_for(test_wait) == std::future_status::ready);
      auto input = captured.get();
      BOOST_CHECK(used_read_window);
      BOOST_CHECK_EQUAL(input.native_pages, 2);
      BOOST_CHECK_EQUAL(input.state["block_id"].as_string(), original_head);
      BOOST_REQUIRE(update.wait_for(test_wait) == std::future_status::ready);
      update.get();
      // Evaluation deliberately occurs after the scheduled update has applied.
      const auto result = fc::variant(evaluate(plan, std::move(input), budget));
      BOOST_CHECK_EQUAL(result["rows"][size_t{0}]["total"].as_string(), "770");
      const auto next = fc::json::from_string(
         server.request(request_body("SELECT SUM(amount) AS total FROM sample.positions")).body())["result"];
      BOOST_CHECK_EQUAL(next["rows"][size_t{0}]["total"].as_string(), "1310");
      BOOST_CHECK_EQUAL(next["state"]["block_id"].as_string(), fixture.control->head().id().str());

      // Expire only the capture budget after one page, then prove later block work runs.
      std::promise<error_kind> timeout_completion;
      auto timed_out = timeout_completion.get_future();
      server.post_read([&] {
         query_budget* active = nullptr;
         query_budget timeout({}, [&] {
            return started + (active && active->scanned_rows >= constants::page_rows
                                 ? defaults::max_capture
                                 : std::chrono::microseconds::zero());
         });
         active = &timeout;
         try {
            local_table_source source(app().get_plugin<chain_plugin>().chain());
            source.capture(plan, timeout);
            timeout_completion.set_value(error_kind::INTERNAL_ERROR);
         } catch (const query_error& error) {
            timeout_completion.set_value(error.kind);
         } catch (...) {
            timeout_completion.set_exception(std::current_exception());
         }
      });
      BOOST_REQUIRE(timed_out.wait_for(test_wait) == std::future_status::ready);
      BOOST_CHECK(timed_out.get() == error_kind::QUERY_TIMEOUT);
      fixture.produce_block();
      server.sync(fixture);
      const auto after = fc::json::from_string(server.request(request_body(selected_sql)).body())["result"];
      BOOST_CHECK_EQUAL(after["state"]["block_id"].as_string(), fixture.control->head().id().str());
   }
}

/// A query response counts toward http_plugin's in-flight byte budget: one larger than the budget is answered
/// busy, and a smaller one on the same node is still sent.
BOOST_AUTO_TEST_CASE(query_http_response_counts_toward_bytes_in_flight) {
   constexpr uint32_t batch_rows = 2000;
   constexpr uint32_t batches = 3;
   constexpr auto budget_mib = "1";
   chain_fixture fixture;
   for (uint32_t batch = 0; batch < batches; ++batch) {
      fixture.seed(account, 4 + uint64_t(batch) * batch_rows, batch_rows, "alice"_n, 1);
      fixture.produce_block();
   }
   http_application server;
   BOOST_REQUIRE(server.initialize(true, default_read_threads, {flag(bytes_in_flight_option), budget_mib}) ==
                 chain::exit_code::SUCCESS);
   server.start();
   server.sync(fixture);
   const auto busy = server.request(request_body("SELECT * FROM sample.positions"));
   BOOST_CHECK(busy.result() == http::status::service_unavailable);
   BOOST_CHECK(busy.body().find("Too many bytes in flight") != std::string::npos);
   BOOST_CHECK(server.request(request_body(selected_sql)).result() == http::status::ok);
}

/// Measure bounded native capture and concurrent HTTP work while signed blocks continue applying.
BOOST_AUTO_TEST_CASE(query_application_representative_workload) {
   chain_fixture fixture;
   constexpr uint32_t workload_rows = 1024;
   fixture.seed(account, 4, workload_rows, "alice"_n, 1);
   fixture.produce_block();
   http_application server;
   BOOST_REQUIRE(server.initialize(true, 2) == chain::exit_code::SUCCESS);
   server.start();
   server.sync(fixture);
   const auto before = fixture.control->head().block_num();
   const auto sql = "SELECT beneficiary, SUM(amount) AS total FROM sample.positions GROUP BY beneficiary";
   query_budget budget(relaxed_config());
   const auto ast = parse_query(sql, budget);
   const auto plan = create_plan(ast, server.describe(ast, budget), budget);
   std::promise<void> baseline_completion;
   auto baseline = baseline_completion.get_future();
   uint64_t capture_us = 0, raw_bytes = 0, memory_bytes = 0;
   server.post_read([&] {
      try {
         local_table_source source(app().get_plugin<chain_plugin>().chain());
         const auto input = source.capture(plan, budget);
         capture_us = input.capture_us;
         raw_bytes = budget.raw_bytes;
         memory_bytes = budget.accounted_bytes;
         baseline_completion.set_value();
      } catch (...) {
         baseline_completion.set_exception(std::current_exception());
      }
   });
   BOOST_REQUIRE(baseline.wait_for(test_wait) == std::future_status::ready);
   baseline.get();
   const auto begin = query_budget::clock::now();
   std::vector<std::future<http::response<http::string_body>>> requests;
   for (uint32_t i = 0; i < defaults::max_in_flight; ++i)
      requests.emplace_back(std::async(std::launch::async, [&] { return server.request(request_body(sql)); }));
   fixture.produce_block();
   server.sync(fixture);
   for (auto& request : requests) {
      BOOST_REQUIRE(request.wait_for(test_wait) == std::future_status::ready);
      const auto response = fc::json::from_string(request.get().body());
      BOOST_REQUIRE(response.get_object().contains("result"));
      BOOST_CHECK_EQUAL(response["result"]["stats"]["scanned_rows"].as_string(), std::to_string(workload_rows + 3));
   }
   const auto elapsed =
      std::chrono::duration_cast<std::chrono::microseconds>(query_budget::clock::now() - begin).count();
   const auto after =
      fc::json::from_string(server.request(request_body(selected_sql)).body())["result"]["state"]["block_num"]
         .as_uint64();
   BOOST_CHECK_GT(after, before);
   BOOST_TEST_MESSAGE("Workload: rows=" << workload_rows + 3 << ", concurrency=" << defaults::max_in_flight
                                        << ", native_capture_us=" << capture_us << ", capture_raw_bytes=" << raw_bytes
                                        << ", capture_accounted_bytes=" << memory_bytes << ", admitted_memory_cap="
                                        << defaults::max_in_flight * defaults::max_memory_bytes
                                        << ", concurrent_elapsed_us=" << elapsed
                                        << ", block_progress=" << after - before);
}
