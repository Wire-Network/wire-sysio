#include <trx_provider.hpp>
#include <trx_generator.hpp>
#include <http_client_async.hpp>
#include <simple_rest_server.hpp>
#include <test_ports.hpp>
#include <sysio/net_plugin/protocol.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/trace.hpp>
#include <fc/filesystem.hpp>
#include <fc/scoped_exit.hpp>

#define BOOST_TEST_MODULE trx_generator_tests
#include <boost/test/included/unit_test.hpp>

#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>

#include <fmt/format.h>
#include <magic_enum/magic_enum.hpp>
#include <spdlog/logger.h>
#include <spdlog/sinks/ostream_sink.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using namespace sysio;
using namespace sysio::testing;
using namespace std::literals::string_literals;

static const char* api_name = "/v1/chain/test";

namespace {
/** Restore SYSIO_TEST_PORTS after tests that exercise lease parsing. */
class test_ports_env_guard {
 public:
   test_ports_env_guard() {
      if(const char* value = std::getenv(test_ports_env_var))
         _previous = value;
   }

   ~test_ports_env_guard() {
      if(_previous)
         setenv(test_ports_env_var, _previous->c_str(), 1);
      else
         unsetenv(test_ports_env_var);
   }

   /** Set the lease for this scoped test. */
   void set(const std::string& value) const { setenv(test_ports_env_var, value.c_str(), 1); }

   /** Clear the lease for this scoped test. */
   void clear() const { unsetenv(test_ports_env_var); }

 private:
   std::optional<std::string> _previous;
};

/** Each category's expected slots; must match `Utils.getPort` in tests/TestHarness/testUtils.py. */
struct expected_port {
   port_category category;
   uint32_t      slot;
   uint32_t      count;
};

constexpr std::array expected_ports{
    expected_port{port_category::ship, 0, 1},
    expected_port{port_category::state_history, 1, 1},
    expected_port{port_category::bios_http, 2, 1},
    expected_port{port_category::node_http, 3, 88},
    expected_port{port_category::alternate_service, 91, 1},
    expected_port{port_category::plugin_http_peer, 92, 1},
    expected_port{port_category::plugin_http_local, 93, 1},
    expected_port{port_category::bios_p2p, 94, 1},
    expected_port{port_category::alternate_p2p, 95, 46},
    expected_port{port_category::p2p, 141, 23},
    expected_port{port_category::wallet, 164, 5},
    expected_port{port_category::transaction_only, 169, 2},
    expected_port{port_category::ipv6_probe, 171, 4},
    expected_port{port_category::raw_client, 175, 16}};

/** The lease this test was started with; fails the test when it runs without one. */
std::vector<uint16_t> require_lease() {
   const char* lease = std::getenv(test_ports_env_var);
   BOOST_REQUIRE_MESSAGE(lease != nullptr, "run through ctest or `python3 tests/bind_registry.py`");
   return parse_test_ports(lease);
}

/** Join ports into a SYSIO_TEST_PORTS value. */
std::string join_ports(const std::vector<uint32_t>& ports) {
   std::string joined;
   for(const auto port : ports)
      joined += (joined.empty() ? "" : ",") + std::to_string(port);
   return joined;
}

/** Leased P2P slots of the provider tests' local peers (slot 0 is the constructor test's address). */
constexpr uint32_t handshake_test_p2p_index = 1;
constexpr uint32_t write_failure_test_p2p_index = 2;

/** Independent endpoint, URL and CLI spellings expected by native port consumers. */
constexpr std::string_view expected_loopback_http_prefix = "http://127.0.0.1:";
constexpr std::string_view expected_state_history_endpoint_prefix = "127.0.0.1:";
constexpr std::string_view expected_socket_address_option = "--socket-address";

constexpr int16_t expected_trx_generator_handshake_generation = 1;
constexpr int16_t expected_trx_generator_response_handshake_generation = 2;
constexpr std::string_view expected_trx_generator_chain_id = "999";
constexpr std::string_view expected_trx_generator_p2p_address = "127.0.0.1:0:trx";
constexpr std::string_view expected_trx_generator_lib_id =
      "00000062989f69fd251df3e0b274c3364ffc2f4fce73de3f1c7b5e11a4c92f21";
constexpr std::string_view expected_trx_generator_peer_lib_id =
      "00000063989f69fd251df3e0b274c3364ffc2f4fce73de3f1c7b5e11a4c92f21";
constexpr std::string_view expected_trx_generator_peer_head_id =
      "00000064989f69fd251df3e0b274c3364ffc2f4fce73de3f1c7b5e11a4c92f21";
constexpr std::string_view expected_trx_generator_peer_p2p_address = "127.0.0.1:0";
constexpr std::string_view expected_trx_generator_peer_agent = "nodeop";
constexpr std::string_view expected_trx_generator_peer_node_id_seed = "trx_generator_test_peer";
constexpr int64_t expected_trx_generator_peer_time_xmt = 42;

struct p2p_provider_exchange {
   net_message initial_handshake;
   net_message handshake_response;
   net_message time_response;
};

/** Reads one framed net_message from a test P2P socket. */
static net_message read_test_net_message(boost::asio::ip::tcp::socket& socket) {
   uint32_t payload_size = 0;
   boost::asio::read(socket, boost::asio::buffer(&payload_size, sizeof(payload_size)));

   std::vector<char> payload(payload_size);
   boost::asio::read(socket, boost::asio::buffer(payload));

   fc::datastream<const char*> ds(payload.data(), payload.size());
   net_message msg;
   fc::raw::unpack(ds, msg);
   if (ds.remaining() != 0) {
      throw std::runtime_error("framed net_message has trailing bytes");
   }
   return msg;
}

/** Writes one framed net_message to a test P2P socket. */
template<typename Message>
static void write_test_net_message(boost::asio::ip::tcp::socket& socket, const Message& message) {
   const net_message net_msg{message};
   const uint32_t payload_size = fc::raw::pack_size(net_msg);
   const size_t buffer_size = sizeof(payload_size) + payload_size;
   std::vector<char> buffer(buffer_size);
   fc::datastream<char*> ds(buffer.data(), buffer.size());
   ds.write(reinterpret_cast<const char*>(&payload_size), sizeof(payload_size));
   fc::raw::pack(ds, net_msg);
   boost::asio::write(socket, boost::asio::buffer(buffer));
}

/** Builds a peer heartbeat handshake carrying fresh chain head state. */
static handshake_message make_test_peer_handshake(const chain::chain_id_type& chain_id,
                                                  const chain::block_id_type& fork_db_root_id,
                                                  const chain::block_id_type& fork_db_head_id) {
   handshake_message handshake;
   handshake.network_version = wire_protocol_base_version;
   handshake.chain_id = chain_id;
   handshake.node_id = fc::sha256::hash(std::string(expected_trx_generator_peer_node_id_seed));
   handshake.fork_db_root_id = fork_db_root_id;
   handshake.fork_db_head_id = fork_db_head_id;
   handshake.chain_head_id = fork_db_head_id;
   handshake.generation = expected_trx_generator_handshake_generation;
   handshake.p2p_address = std::string(expected_trx_generator_peer_p2p_address);
   handshake.agent = std::string(expected_trx_generator_peer_agent);
   return handshake;
}

/** Builds a minimal signed transaction that can be packed for provider transport tests. */
static chain::signed_transaction make_test_signed_transaction() {
   chain::signed_transaction trx;
   trx.expiration = fc::time_point_sec(fc::time_point::now() + fc::seconds(30));
   trx.actions.emplace_back(std::vector<chain::permission_level>{}, chain::name("sysio"), chain::name("noop"),
                            chain::bytes{});
   return trx;
}

} // namespace

namespace http = boost::beast::http;

/// Content type of the echo server's answers.
constexpr std::string_view echo_content_type = "text/plain";
/// Content type of a node's answers.
constexpr std::string_view node_answer_content_type = "application/json";

/// The numeric code of `status`, as an HTTP answer carries it.
constexpr unsigned code_of(http::status status) {
   return magic_enum::enum_integer(status);
}

/// A local HTTP server for provider tests: answers POSTs to one target with what `answer_function` returns.
struct test_http_server : rest::simple_server<test_http_server> {
   /// Status code and body of the answer to one request. The code is numeric so a test can send one Beast does not
   /// know.
   using answer_function = std::function<std::pair<unsigned, std::string>(const http::request<http::string_body>&)>;

   std::string server_header() const { return "/"; }

   void log_error(char const* what, const std::string& message) {
      elog("{}: {}", what, message);
   }

   bool allow_method(http::verb method) const { return method == http::verb::post; }

   std::optional<http::response<http::string_body>> on_request(http::request<http::string_body>&& req) {
      if (req.target() != _target)
         return {};
      auto [status_code, body] = _answer(req);
      http::response<http::string_body> res;
      res.version(req.version());
      res.result(status_code);
      res.set(http::field::server, server_header());
      res.set(http::field::content_type, _content_type);
      res.keep_alive(req.keep_alive());
      res.body() = std::move(body);
      res.prepare_payload();
      return res;
   }

   fc::named_thread_pool<struct trxgen>           _trx_gen_server_thread_pool;
   boost::asio::io_context::strand                _trx_gen_server_strand;
   std::string                                    _target;
   std::string                                    _content_type;
   answer_function                                _answer;

   /**
    * @param target       the only request target the server answers
    * @param content_type content type of its answers
    * @param answer       makes the answer to each request; called on the server's thread
    */
   test_http_server(std::string target, std::string content_type, answer_function answer)
       : _trx_gen_server_strand(_trx_gen_server_thread_pool.get_executor())
       , _target(std::move(target))
       , _content_type(std::move(content_type))
       , _answer(std::move(answer)) {}

   void start(boost::asio::ip::tcp::endpoint endpoint) {
      run(_trx_gen_server_thread_pool.get_executor(), endpoint);
      _trx_gen_server_thread_pool.start(
          1, [](const fc::exception& e) { elog("Trx gen http server exception {}", e.to_detail_string()); });
   }

   void shutdown() {
      _trx_gen_server_thread_pool.stop();
      ilog("test_http_server shutdown.");
   }
};

struct simple_tps_monitor {
   std::vector<tps_test_stats> _calls;
   bool monitor_test(const tps_test_stats& stats) {
      _calls.push_back(stats);
      return true;
   }

   simple_tps_monitor(size_t expected_num_calls) { _calls.reserve(expected_num_calls); }
};

struct mock_trx_generator {
   std::vector<fc::time_point> _calls;
   std::chrono::microseconds _delay;

   bool setup() {return true;}
   bool tear_down() {return true;}

   bool generate_and_send() {
      _calls.push_back(fc::time_point::now());
      if (_delay.count() > 0) {
         std::this_thread::sleep_for(_delay);
      }
      return true;
   }

   bool stop_on_trx_fail() {
      return false;
   }

   mock_trx_generator(size_t expected_num_calls, uint32_t delay=0) :_calls(), _delay(delay) {
      _calls.reserve(expected_num_calls);
   }
};

/** A mock generator whose send number `late_call` takes `delay` to return. */
struct late_mock_trx_generator {
   std::vector<fc::time_point> _calls;
   size_t _late_call;
   std::chrono::microseconds _delay;

   bool setup() { return true; }
   bool tear_down() { return true; }
   bool stop_on_trx_fail() { return false; }

   bool generate_and_send() {
      _calls.push_back(fc::time_point::now());
      if (_calls.size() - 1 == _late_call)
         std::this_thread::sleep_for(_delay);
      return true;
   }

   late_mock_trx_generator(size_t expected_num_calls, size_t late_call, std::chrono::microseconds delay)
       : _late_call(late_call), _delay(delay) {
      _calls.reserve(expected_num_calls);
   }
};

// fc::time_point::now() is the wall clock, so timing checks allow it to step back by this much.
constexpr int64_t wall_clock_tolerance_us = 2000;

BOOST_AUTO_TEST_SUITE(trx_generator_tests)

BOOST_AUTO_TEST_CASE(tps_short_run_low_tps)
{
   constexpr uint32_t test_duration_s = 5;
   constexpr uint32_t test_tps = 5;
   constexpr uint32_t expected_trxs = test_duration_s * test_tps;
   constexpr int64_t interval_us = std::chrono::microseconds(1s).count() / test_tps;

   std::shared_ptr<mock_trx_generator> generator = std::make_shared<mock_trx_generator>(expected_trxs);
   std::shared_ptr<simple_tps_monitor> monitor = std::make_shared<simple_tps_monitor>(expected_trxs);

   trx_tps_tester<mock_trx_generator, simple_tps_monitor> t1(generator, monitor, {test_duration_s, test_tps});

   BOOST_REQUIRE(t1.run());
   BOOST_REQUIRE_EQUAL(generator->_calls.size(), expected_trxs);
   BOOST_REQUIRE_EQUAL(monitor->_calls.size(), expected_trxs);
   const auto start = monitor->_calls.front().start_time;
   for (uint32_t index = 0; index < expected_trxs; ++index) {
      const auto& stats = monitor->_calls[index];
      // Send k is due at start + k intervals (anchored, so a late send does not shift the rest; see
      // tps_catches_up_after_late_send). Being late is the scheduler's business; being early is a bug.
      BOOST_CHECK_EQUAL((stats.start_time - start).count(), 0);
      BOOST_CHECK_EQUAL(stats.trx_interval.count(), interval_us);
      BOOST_CHECK_EQUAL((stats.next_run - start).count(), (index + 1) * interval_us);
      BOOST_CHECK_EQUAL((stats.expected_end_time - start).count(), test_duration_s * std::chrono::microseconds(1s).count());
      BOOST_CHECK_EQUAL(stats.trxs_sent, index + 1);
      BOOST_CHECK_EQUAL(stats.trxs_left, expected_trxs - index - 1);
      BOOST_CHECK_GE((generator->_calls[index] - start).count(), index * interval_us - wall_clock_tolerance_us);
   }
}

BOOST_AUTO_TEST_CASE(tps_catches_up_after_late_send)
{
   constexpr uint32_t test_duration_s = 2;
   constexpr uint32_t test_tps = 5;
   constexpr uint32_t expected_trxs = test_duration_s * test_tps;
   constexpr int64_t interval_us = std::chrono::microseconds(1s).count() / test_tps;
   constexpr uint32_t late_call = 1;
   constexpr int64_t late_intervals = 4;

   // Send 1 takes 4 intervals, so sends 2..4 are already overdue when they come up: an anchored schedule sends them
   // without sleeping (negative time to next) instead of pushing every later send back by 4 intervals.
   auto generator = std::make_shared<late_mock_trx_generator>(expected_trxs, late_call,
                                                              std::chrono::microseconds(late_intervals * interval_us));
   auto monitor = std::make_shared<simple_tps_monitor>(expected_trxs);
   trx_tps_tester<late_mock_trx_generator, simple_tps_monitor> t1(generator, monitor, {test_duration_s, test_tps});

   BOOST_REQUIRE(t1.run());
   BOOST_REQUIRE_EQUAL(generator->_calls.size(), expected_trxs);
   BOOST_REQUIRE_EQUAL(monitor->_calls.size(), expected_trxs);
   const auto start = monitor->_calls.front().start_time;
   for (uint32_t index = late_call; index < late_call + late_intervals - 1; ++index) {
      BOOST_TEST_CONTEXT("send " << index) {
         BOOST_CHECK_EQUAL((monitor->_calls[index].next_run - start).count(), (index + 1) * interval_us);
         // The monitor sees each send's time to next one send later.
         BOOST_CHECK_LT(monitor->_calls[index + 1].time_to_next_trx_us, 0);
      }
   }
   for (uint32_t index = 0; index < expected_trxs; ++index) {
      BOOST_CHECK_GE((generator->_calls[index] - start).count(), index * interval_us - wall_clock_tolerance_us);
   }
   // The overdue sends go out back to back: together they take less than one interval.
   BOOST_CHECK_LT((generator->_calls[late_call + late_intervals - 1] - generator->_calls[late_call + 1]).count(),
                  interval_us);
}

BOOST_AUTO_TEST_CASE(tps_short_run_high_tps)
{
   constexpr uint32_t test_duration_s = 5;
   constexpr uint32_t test_tps = 50000;
   constexpr uint32_t expected_trxs = test_duration_s * test_tps;
   constexpr uint64_t expected_runtime_us = test_duration_s * 1000000;
   constexpr uint64_t allowable_runtime_deviation_per = 20;
   constexpr uint64_t allowable_runtime_deviation_us = expected_runtime_us / allowable_runtime_deviation_per;
   constexpr int64_t minimum_runtime_us = expected_runtime_us - allowable_runtime_deviation_us;
   constexpr int64_t maximum_runtime_us = expected_runtime_us + allowable_runtime_deviation_us;

   std::shared_ptr<mock_trx_generator> generator = std::make_shared<mock_trx_generator>(expected_trxs);
   std::shared_ptr<simple_tps_monitor> monitor = std::make_shared<simple_tps_monitor>(expected_trxs);

   trx_tps_tester<mock_trx_generator, simple_tps_monitor> t1(generator, monitor, {test_duration_s, test_tps});

   fc::time_point start = fc::time_point::now();
   t1.run();
   fc::time_point end = fc::time_point::now();
   fc::microseconds runtime_us = end.time_since_epoch() - start.time_since_epoch();

   BOOST_REQUIRE_EQUAL(generator->_calls.size(), expected_trxs);
   BOOST_REQUIRE_GT(runtime_us.count(), minimum_runtime_us);

   if (runtime_us.count() > maximum_runtime_us) {
      ilog("couldn't sustain transaction rate.  ran {}us vs expected max {}us",
           runtime_us.count(), maximum_runtime_us);
      BOOST_REQUIRE_LT(monitor->_calls.back().time_to_next_trx_us, 0);
   }
}

BOOST_AUTO_TEST_CASE(tps_short_run_med_tps_med_delay)
{
   constexpr uint32_t test_duration_s = 5;
   constexpr uint32_t test_tps = 10000;
   constexpr uint32_t trx_delay_us = 10;
   constexpr uint32_t expected_trxs = test_duration_s * test_tps;
   constexpr uint64_t expected_runtime_us = test_duration_s * 1000000;
   constexpr uint64_t allowable_runtime_deviation_per = 20;
   constexpr uint64_t allowable_runtime_deviation_us = expected_runtime_us / allowable_runtime_deviation_per;
   constexpr int64_t minimum_runtime_us = expected_runtime_us - allowable_runtime_deviation_us;
   constexpr int64_t maximum_runtime_us = expected_runtime_us + allowable_runtime_deviation_us;

   std::shared_ptr<mock_trx_generator> generator = std::make_shared<mock_trx_generator>(expected_trxs, trx_delay_us);
   std::shared_ptr<simple_tps_monitor> monitor = std::make_shared<simple_tps_monitor>(expected_trxs);

   trx_tps_tester<mock_trx_generator, simple_tps_monitor> t1(generator, monitor, {test_duration_s, test_tps});

   fc::time_point start = fc::time_point::now();
   t1.run();
   fc::time_point end = fc::time_point::now();
   fc::microseconds runtime_us = end.time_since_epoch() - start.time_since_epoch();

   BOOST_REQUIRE_EQUAL(generator->_calls.size(), expected_trxs);
   BOOST_REQUIRE_GT(runtime_us.count(), minimum_runtime_us);

   if (runtime_us.count() > maximum_runtime_us) {
      ilog("couldn't sustain transaction rate.  ran {}us vs expected max {}us",
           runtime_us.count(), maximum_runtime_us);
      BOOST_REQUIRE_LT(monitor->_calls.back().time_to_next_trx_us, 0);
   }
}

BOOST_AUTO_TEST_CASE(tps_med_run_med_tps_med_delay)
{
   constexpr uint32_t test_duration_s = 30;
   constexpr uint32_t test_tps = 10000;
   constexpr uint32_t trx_delay_us = 10;
   constexpr uint32_t expected_trxs = test_duration_s * test_tps;
   constexpr uint64_t expected_runtime_us = test_duration_s * 1000000;
   constexpr uint64_t allowable_runtime_deviation_per = 20;
   constexpr uint64_t allowable_runtime_deviation_us = expected_runtime_us / allowable_runtime_deviation_per;
   constexpr int64_t minimum_runtime_us = expected_runtime_us - allowable_runtime_deviation_us;
   constexpr int64_t maximum_runtime_us = expected_runtime_us + allowable_runtime_deviation_us;

   std::shared_ptr<mock_trx_generator> generator = std::make_shared<mock_trx_generator>(expected_trxs, trx_delay_us);
   std::shared_ptr<simple_tps_monitor> monitor = std::make_shared<simple_tps_monitor>(expected_trxs);

   trx_tps_tester<mock_trx_generator, simple_tps_monitor> t1(generator, monitor, {test_duration_s, test_tps});

   fc::time_point start = fc::time_point::now();
   t1.run();
   fc::time_point end = fc::time_point::now();
   fc::microseconds runtime_us = end.time_since_epoch() - start.time_since_epoch();

   BOOST_REQUIRE_EQUAL(generator->_calls.size(), expected_trxs);
   BOOST_REQUIRE_GT(runtime_us.count(), minimum_runtime_us);

   if (runtime_us.count() > maximum_runtime_us) {
      ilog("couldn't sustain transaction rate.  ran {}us vs expected max {}us",
           runtime_us.count(), maximum_runtime_us);
      BOOST_REQUIRE_LT(monitor->_calls.back().time_to_next_trx_us, 0);
   }
}

BOOST_AUTO_TEST_CASE(tps_cant_keep_up)
{
   constexpr uint32_t test_duration_s = 5;
   constexpr uint32_t test_tps = 100000;
   constexpr uint32_t trx_delay_us = 10;
   constexpr uint32_t expected_trxs = test_duration_s * test_tps;
   constexpr uint64_t expected_runtime_us = test_duration_s * 1000000;
   constexpr uint64_t allowable_runtime_deviation_per = 20;
   constexpr uint64_t allowable_runtime_deviation_us = expected_runtime_us / allowable_runtime_deviation_per;
   constexpr int64_t minimum_runtime_us = expected_runtime_us - allowable_runtime_deviation_us;
   constexpr int64_t maximum_runtime_us = expected_runtime_us + allowable_runtime_deviation_us;

   std::shared_ptr<mock_trx_generator> generator = std::make_shared<mock_trx_generator>(expected_trxs, trx_delay_us);
   std::shared_ptr<simple_tps_monitor> monitor = std::make_shared<simple_tps_monitor>(expected_trxs);

   trx_tps_tester<mock_trx_generator, simple_tps_monitor> t1(generator, monitor, {test_duration_s, test_tps});

   fc::time_point start = fc::time_point::now();
   t1.run();
   fc::time_point end = fc::time_point::now();
   fc::microseconds runtime_us = end.time_since_epoch() - start.time_since_epoch();

   BOOST_REQUIRE_EQUAL(generator->_calls.size(), expected_trxs);
   BOOST_REQUIRE_GT(runtime_us.count(), minimum_runtime_us);

   if (runtime_us.count() > maximum_runtime_us) {
      ilog("couldn't sustain transaction rate.  ran {}us vs expected max {}us",
           runtime_us.count(), maximum_runtime_us);
      BOOST_REQUIRE_LT(monitor->_calls.back().time_to_next_trx_us, 0);
   }
}

BOOST_AUTO_TEST_CASE(tps_med_run_med_tps_30us_delay)
{
   constexpr uint32_t test_duration_s = 15;
   constexpr uint32_t test_tps = 3000;
   constexpr uint32_t trx_delay_us = 30;
   constexpr uint32_t expected_trxs = test_duration_s * test_tps;
   constexpr uint64_t expected_runtime_us = test_duration_s * 1000000;
   constexpr uint64_t allowable_runtime_deviation_per = 20;
   constexpr uint64_t allowable_runtime_deviation_us = expected_runtime_us / allowable_runtime_deviation_per;
   constexpr int64_t minimum_runtime_us = expected_runtime_us - allowable_runtime_deviation_us;
   constexpr int64_t maximum_runtime_us = expected_runtime_us + allowable_runtime_deviation_us;

   std::shared_ptr<mock_trx_generator> generator = std::make_shared<mock_trx_generator>(expected_trxs, trx_delay_us);
   std::shared_ptr<simple_tps_monitor> monitor = std::make_shared<simple_tps_monitor>(expected_trxs);

   trx_tps_tester<mock_trx_generator, simple_tps_monitor> t1(generator, monitor, {test_duration_s, test_tps});

   fc::time_point start = fc::time_point::now();
   t1.run();
   fc::time_point end = fc::time_point::now();
   fc::microseconds runtime_us = end.time_since_epoch() - start.time_since_epoch();

   BOOST_REQUIRE_EQUAL(generator->_calls.size(), expected_trxs);
   BOOST_REQUIRE_GT(runtime_us.count(), minimum_runtime_us);

   if (runtime_us.count() > maximum_runtime_us) {
      ilog("couldn't sustain transaction rate.  ran {}us vs expected max {}us",
           runtime_us.count(), maximum_runtime_us);
      BOOST_REQUIRE_LT(monitor->_calls.back().time_to_next_trx_us, 0);
   }
}

BOOST_AUTO_TEST_CASE(tps_performance_monitor_during_spin_up)
{
   tps_test_stats stats;
   tps_performance_monitor monitor{std::chrono::microseconds(5s).count()};
   stats.total_trxs = 1000;
   stats.start_time = fc::time_point{fc::microseconds{0}};
   stats.expected_sent = 100;
   stats.trxs_sent = 90;

   // behind, but still within spin up window
   stats.last_run = fc::time_point{fc::microseconds{100000}};
   BOOST_REQUIRE(monitor.monitor_test(stats));

   // violation, but still within spin up window
   stats.last_run = fc::time_point{fc::microseconds{1100000}};
   BOOST_REQUIRE(monitor.monitor_test(stats));
}

BOOST_AUTO_TEST_CASE(tps_performance_monitor_outside_spin_up)
{
   tps_test_stats stats;
   tps_performance_monitor monitor{std::chrono::microseconds(5s).count()};
   stats.total_trxs = 1000;
   stats.start_time = fc::time_point{fc::microseconds{0}};
   stats.expected_sent = 100;
   stats.trxs_sent = 90;

   // behind, out of spin up window
   stats.last_run = fc::time_point{fc::microseconds{5500000}};
   BOOST_REQUIRE(monitor.monitor_test(stats));

   // violation, out of spin up window
   stats.last_run = fc::time_point{fc::microseconds{6600000}};
   BOOST_REQUIRE(!monitor.monitor_test(stats));
}

BOOST_AUTO_TEST_CASE(tps_performance_monitor_outside_spin_up_within_limit)
{
   tps_test_stats stats;
   tps_performance_monitor monitor{std::chrono::microseconds(5s).count()};
   stats.total_trxs = 1000;
   stats.start_time = fc::time_point{fc::microseconds{0}};
   stats.expected_sent = 100;
   stats.trxs_sent = 90;

   // outside of limit,  out of spin up window
   stats.last_run = fc::time_point{fc::microseconds{5500000}};
   BOOST_REQUIRE(monitor.monitor_test(stats));

   // outside of limit, less than max violation duration
   stats.last_run = fc::time_point{fc::microseconds{6000000}};
   BOOST_REQUIRE(monitor.monitor_test(stats));

   stats.trxs_sent = 98;
   // behind, but within limit, out of spin up window
   stats.last_run = fc::time_point{fc::microseconds{6600000}};
   BOOST_REQUIRE(monitor.monitor_test(stats));

   stats.expected_sent = 150;
   // outside of limit again, out of spin up window
   stats.last_run = fc::time_point{fc::microseconds{7000000}};
   BOOST_REQUIRE(monitor.monitor_test(stats));

   // outside of limit for too long
   stats.last_run = fc::time_point{fc::microseconds{8100000}};
   BOOST_REQUIRE(!monitor.monitor_test(stats));
}

BOOST_AUTO_TEST_CASE(tps_cant_keep_up_monitored)
{
   constexpr uint32_t test_duration_s = 5;
   constexpr uint32_t test_tps = 100000;
   constexpr uint32_t trx_delay_us = 10;
   constexpr uint32_t expected_trxs = test_duration_s * test_tps;
   constexpr int64_t expected_runtime_us = test_duration_s * 1000000;

   std::shared_ptr<mock_trx_generator> generator = std::make_shared<mock_trx_generator>(expected_trxs, trx_delay_us);
   std::shared_ptr<tps_performance_monitor> monitor = std::make_shared<tps_performance_monitor>();

   trx_tps_tester<mock_trx_generator, tps_performance_monitor> t1(generator, monitor, {test_duration_s, test_tps});

   fc::time_point start = fc::time_point::now();
   t1.run();
   fc::time_point end = fc::time_point::now();
   fc::microseconds runtime_us = end.time_since_epoch() - start.time_since_epoch();

   BOOST_REQUIRE_LT(runtime_us.count(), expected_runtime_us);
   BOOST_REQUIRE_LT(generator->_calls.size(), expected_trxs);
}

BOOST_AUTO_TEST_CASE(test_ports_category_slots)
{
   const auto ports = require_lease();
   for(const auto& expected : expected_ports) {
      BOOST_TEST_CONTEXT("slot " << expected.slot) {
         BOOST_REQUIRE_EQUAL(slots_of(expected.category).start, expected.slot);
         BOOST_REQUIRE_EQUAL(slots_of(expected.category).count, expected.count);
         BOOST_REQUIRE_EQUAL(get_port(expected.category), ports.at(expected.slot));
         BOOST_REQUIRE_EQUAL(get_port(expected.category, expected.count - 1),
                             ports.at(expected.slot + expected.count - 1));
      }
   }
}

BOOST_AUTO_TEST_CASE(test_ports_rejects_invalid_indices)
{
   require_lease();
   for(const auto& expected : expected_ports) {
      BOOST_REQUIRE_THROW(get_port(expected.category, expected.count), std::runtime_error);
   }
}

/** Concurrent fixture starts consume distinct category slots and fail at exhaustion. */
BOOST_AUTO_TEST_CASE(test_ports_allocator_concurrent_exhaustion)
{
   const auto ports = require_lease();
   const auto slots = slots_of(port_category::node_http);
   test_port_allocator allocator{port_category::node_http};
   std::vector<std::future<uint16_t>> pending;
   for(uint32_t index = 0; index < slots.count; ++index)
      pending.push_back(std::async(std::launch::async, [&allocator] { return allocator.next(); }));
   std::vector<uint16_t> allocated;
   for(auto& port : pending)
      allocated.push_back(port.get());
   std::sort(allocated.begin(), allocated.end());
   for(uint32_t index = 0; index < slots.count; ++index)
      BOOST_REQUIRE_EQUAL(allocated.at(index), ports.at(slots.start + index));
   BOOST_REQUIRE_THROW(allocator.next(), std::runtime_error);

   test_port_allocator urls{port_category::node_http};
   BOOST_REQUIRE_EQUAL(urls.next_loopback_url(),
                       std::string(expected_loopback_http_prefix) + std::to_string(ports.at(slots.start)));
}

/** SHiP uses the leased default, preserves an explicit endpoint, and reports a missing lease. */
BOOST_AUTO_TEST_CASE(test_ports_state_history_endpoint_resolution)
{
   const auto ports = require_lease();
   std::ostringstream error;
   std::string endpoint;
   BOOST_REQUIRE(resolve_state_history_endpoint(endpoint, error));
   BOOST_REQUIRE_EQUAL(endpoint,
                       std::string(expected_state_history_endpoint_prefix) + std::to_string(ports.at(1)));
   BOOST_REQUIRE(error.str().empty());

   test_ports_env_guard env;
   env.clear();
   const auto explicit_endpoint = endpoint;
   BOOST_REQUIRE(resolve_state_history_endpoint(endpoint, error));
   BOOST_REQUIRE_EQUAL(endpoint, explicit_endpoint);
   endpoint.clear();
   BOOST_REQUIRE(!resolve_state_history_endpoint(endpoint, error));
   BOOST_REQUIRE(endpoint.empty());
   BOOST_REQUIRE(error.str().find(test_ports_env_var) != std::string::npos);
   BOOST_REQUIRE(error.str().find(expected_socket_address_option) != std::string::npos);
}

BOOST_AUTO_TEST_CASE(test_ports_parses_leases)
{
   BOOST_REQUIRE((parse_test_ports("20000") == std::vector<uint16_t>{20000}));
   BOOST_REQUIRE((parse_test_ports("20000,20001,20002") == std::vector<uint16_t>{20000, 20001, 20002}));
   for(const char* invalid : {"", ",", "20000,", ",20000", "20000,,20001", "0", "65536", "-1", "+1", " 1", "1 ",
                              "abc", "20000,20002", "20001,20000", "20000,20000"}) {
      BOOST_TEST_CONTEXT("lease '" << invalid << "'") {
         BOOST_REQUIRE_THROW(parse_test_ports(invalid), std::runtime_error);
      }
   }
}

BOOST_AUTO_TEST_CASE(test_ports_requires_a_lease)
{
   test_ports_env_guard env;
   env.clear();
   BOOST_REQUIRE_THROW(get_port(port_category::p2p), std::runtime_error);

   // A lease too short for a category's slots is refused rather than read out of range.
   env.set(join_ports({20000, 20001}));
   BOOST_REQUIRE_EQUAL(get_port(port_category::state_history), 20001);
   BOOST_REQUIRE_THROW(get_port(port_category::bios_http), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(trx_generator_constructor)
{
   trx_generator_base_config tg_config{1, chain::chain_id_type("999"), chain::name("sysio"), fc::seconds(3600),
                                       fc::variant("00000062989f69fd251df3e0b274c3364ffc2f4fce73de3f1c7b5e11a4c92f21").as<chain::block_id_type>(), ".", true};
   provider_base_config p_config{"p2p", "127.0.0.1", get_port(port_category::p2p)};
   const std::string abi_file = "../../contracts/sysio.token/sysio.token.abi";
   const std::string actions_data = "[{\"actionAuthAcct\": \"testacct1\",\"actionName\": \"transfer\",\"authorization\": {\"actor\": \"testacct1\",\"permission\": \"active\"},"
                                    "\"actionData\": {\"from\": \"testacct1\",\"to\": \"testacct2\",\"quantity\": \"0.0001 CUR\",\"memo\": \"transaction specified\"}}]";
   const std::string action_auths = "{\"testacct1\":\"5KQwrPbwdL6PhXujxW37FSSQZ1JiwsST4cqQzDeyXtP79zkvFD3\",\"testacct2\":\"5KQwrPbwdL6PhXujxW37FSSQZ1JiwsST4cqQzDeyXtP79zkvFD3\","
                                    "\"sysio\":\"5KQwrPbwdL6PhXujxW37FSSQZ1JiwsST4cqQzDeyXtP79zkvFD3\"}";
   user_specified_trx_config trx_config{abi_file, actions_data, action_auths};

   auto generator = std::make_shared<trx_generator>(tg_config, p_config, trx_config);
}

namespace {
constexpr std::string_view noop_nonce_test_priv_key = "5KQwrPbwdL6PhXujxW37FSSQZ1JiwsST4cqQzDeyXtP79zkvFD3";
constexpr std::string_view noop_nonce_test_lib_id =
   "00000062989f69fd251df3e0b274c3364ffc2f4fce73de3f1c7b5e11a4c92f21";
constexpr std::string_view noop_nonce_test_chain_id = "999";
constexpr std::string_view noop_nonce_test_sender   = "testacct1";
constexpr std::string_view noop_nonce_test_receiver = "testacct2";
constexpr std::string_view noop_nonce_test_quantity = "0.0001 CUR";
constexpr std::string_view fixed_memo               = "fixed memo";
constexpr std::string_view transfer_abi =
   R"({"version":"sysio::abi/1.2","types":[],"structs":[{"name":"transfer","base":"","fields":[)"
   R"({"name":"from","type":"name"},{"name":"to","type":"name"},{"name":"quantity","type":"asset"},)"
   R"({"name":"memo","type":"string"}]}],"actions":[{"name":"transfer","type":"transfer","ricardian_contract":""}],)"
   R"("tables":[],"ricardian_clauses":[],"variants":[],"action_results":[]})";
constexpr std::string_view nested_abi =
   R"({"version":"sysio::abi/1.2","types":[],"structs":[)"
   R"({"name":"payload","base":"","fields":[{"name":"memo","type":"string"}]},)"
   R"({"name":"nested","base":"","fields":[{"name":"from","type":"name"},{"name":"payload","type":"payload"},)"
   R"({"name":"memos","type":"string[]"},{"name":"payloads","type":"payload[]"}]}],)"
   R"("actions":[{"name":"nested","type":"nested","ricardian_contract":""}],)"
   R"("tables":[],"ricardian_clauses":[],"variants":[],"action_results":[]})";
constexpr std::string_view replacement_name = "1a1111111112";

/// Writes `abi` to `dir` and returns the file's path.
std::string write_abi_file(const fc::temp_directory& dir, std::string_view abi) {
   const std::string abi_file = (dir.path() / "test.abi").string();
   std::ofstream(abi_file) << abi;
   return abi_file;
}

/// Whether the placeholder text survives anywhere in packed action data.
bool contains_key_word(const chain::bytes& data) {
   return std::string_view(data.data(), data.size()).find(acct_per_trx_key_word) != std::string_view::npos;
}

/// Generator config with the sysio.noop nonce action switched on or off.
trx_generator_base_config noop_nonce_test_config(bool noop_nonce) {
   trx_generator_base_config config;
   config._generator_id              = 1;
   config._chain_id                  = chain::chain_id_type(std::string(noop_nonce_test_chain_id));
   config._contract_owner_account    = chain::name("sysio.token");
   config._last_irr_block_id         = fc::variant(std::string(noop_nonce_test_lib_id)).as<chain::block_id_type>();
   config._noop_nonce                = noop_nonce;
   return config;
}

/// One transfer from the test sender with the given memo, as trx_generator actions data.
std::string transfer_actions_data(std::string_view memo, const fc::mutable_variant_object& extra_data = {}) {
   return fc::json::to_string(fc::variants{fc::mutable_variant_object()
      ("actionName", "transfer")
      ("actionAuthAcct", noop_nonce_test_sender)
      ("actionData", fc::mutable_variant_object()("from", noop_nonce_test_sender)("to", noop_nonce_test_receiver)
                                                 ("quantity", noop_nonce_test_quantity)("memo", memo)(extra_data))
      ("authorization", fc::mutable_variant_object()("actor", noop_nonce_test_sender)("permission", "active"))},
      fc::time_point::maximum());
}
} // namespace

/// The sysio.noop nonce action is added, and replaced on every re-sign, only when noop_nonce is set.
BOOST_AUTO_TEST_CASE(noop_nonce_action_is_optional)
{
   const auto key = fc::crypto::private_key::from_string(std::string(noop_nonce_test_priv_key));
   const provider_base_config p_config{"http", "127.0.0.1", get_port(port_category::node_http)};
   for (const bool noop_nonce : {true, false}) {
      BOOST_TEST_CONTEXT("noop_nonce " << noop_nonce) {
         const auto tg_config = noop_nonce_test_config(noop_nonce);
         trx_generator_base generator{tg_config, p_config};
         uint64_t nonce_prefix = 1;
         uint64_t nonce = 0;
         auto trx = generator.create_trx_w_actions_and_signer({make_test_signed_transaction().actions.front()}, key,
                                                              nonce_prefix, nonce, tg_config._trx_expiration_us,
                                                              tg_config._chain_id, tg_config._last_irr_block_id);
         const size_t expected_actions = noop_nonce ? 2 : 1;
         BOOST_TEST(trx._trx.context_free_actions.empty());
         BOOST_TEST(trx._trx.actions.size() == expected_actions);
         const auto first_nonce = trx._trx.actions.back().data;

         generator.update_resign_transaction(trx._trx, key, nonce_prefix, nonce, tg_config._trx_expiration_us,
                                             tg_config._chain_id, tg_config._last_irr_block_id);
         BOOST_TEST(trx._trx.context_free_actions.empty());
         BOOST_TEST(trx._trx.actions.size() == expected_actions);
         if (noop_nonce) {
            const auto& nonce_action = trx._trx.actions.back();
            BOOST_TEST(nonce_action.account == chain::name("sysio.noop"));
            BOOST_TEST(nonce_action.name == chain::name("nonce"));
            BOOST_TEST(nonce_action.authorization.empty());
            BOOST_TEST(nonce_action.data != first_nonce);
         }
      }
   }
}

/// The custom generator rebuilds its actions on every re-sign and appends a new sysio.noop nonce action after them.
BOOST_AUTO_TEST_CASE(noop_nonce_on_custom_actions)
{
   fc::temp_directory dir;
   const std::string abi_file = write_abi_file(dir, transfer_abi);
   const std::string action_auths =
      fc::json::to_string(fc::mutable_variant_object()(std::string(noop_nonce_test_sender), noop_nonce_test_priv_key),
                          fc::time_point::maximum());
   const provider_base_config p_config{"http", "127.0.0.1", get_port(port_category::node_http)};
   const auto tg_config = noop_nonce_test_config(true);

   trx_generator generator{tg_config, p_config, {abi_file, transfer_actions_data(fixed_memo), action_auths}};
   BOOST_REQUIRE(generator.setup());
   BOOST_REQUIRE_EQUAL(generator._trxs.size(), 1u);
   auto& trx = generator._trxs.front();
   BOOST_REQUIRE_EQUAL(trx._trx.actions.size(), 2u);
   const auto transfer_data = trx._trx.actions.front().data;
   auto previous_nonce = trx._trx.actions.back().data;

   for (int resign = 1; resign <= 2; ++resign) {
      BOOST_TEST_CONTEXT("re-sign " << resign) {
         generator.update_resign_transaction(trx._trx, trx._signer, generator._nonce_prefix, generator._nonce,
                                             tg_config._trx_expiration_us, tg_config._chain_id,
                                             tg_config._last_irr_block_id);
         BOOST_TEST(trx._trx.context_free_actions.empty());
         BOOST_REQUIRE_EQUAL(trx._trx.actions.size(), 2u);
         BOOST_TEST(trx._trx.actions.front().name == chain::name("transfer"));
         BOOST_TEST(trx._trx.actions.front().data == transfer_data);
         const auto& nonce_action = trx._trx.actions.back();
         BOOST_TEST(nonce_action.account == chain::name("sysio.noop"));
         BOOST_TEST(nonce_action.name == chain::name("nonce"));
         BOOST_TEST(nonce_action.authorization.empty());
         BOOST_TEST(nonce_action.data != previous_nonce);
         BOOST_TEST(trx._trx.signatures.size() == 1u);
         previous_nonce = nonce_action.data;
      }
   }
   generator._provider.teardown();
}

/// Without the nonce action, setup requires an ACCT_PER_TRX field, which makes every re-signed transaction unique.
BOOST_AUTO_TEST_CASE(noop_nonce_off_requires_acct_per_trx)
{
   fc::temp_directory dir;
   const std::string abi_file = write_abi_file(dir, transfer_abi);
   const std::string action_auths =
      fc::json::to_string(fc::mutable_variant_object()(std::string(noop_nonce_test_sender), noop_nonce_test_priv_key),
                          fc::time_point::maximum());
   const provider_base_config p_config{"http", "127.0.0.1", get_port(port_category::node_http)};
   const auto tg_config = noop_nonce_test_config(false);

   // A fixed memo would repeat the same transaction, so setup refuses it.
   {
      trx_generator generator{tg_config, p_config, {abi_file, transfer_actions_data(fixed_memo), action_auths}};
      BOOST_TEST(!generator.setup());
   }

   // A placeholder in a field the ABI does not define is dropped by serialization, so setup refuses it too.
   {
      const auto ignored_field = fc::mutable_variant_object()("nonce", acct_per_trx_key_word);
      trx_generator generator{tg_config, p_config,
                              {abi_file, transfer_actions_data(fixed_memo, ignored_field), action_auths}};
      BOOST_TEST(!generator.setup());
      BOOST_TEST(generator._acct_gen_fields.at(0).size() == 1u);
   }

   trx_generator generator{tg_config, p_config,
                           {abi_file, transfer_actions_data(acct_per_trx_key_word), action_auths}};
   BOOST_REQUIRE(generator.setup());
   BOOST_REQUIRE_EQUAL(generator._trxs.size(), 1u);
   auto& trx = generator._trxs.front();
   BOOST_TEST(trx._trx.context_free_actions.empty());

   const auto first_data = trx._trx.actions.front().data;
   generator.update_resign_transaction(trx._trx, trx._signer, generator._nonce_prefix, generator._nonce,
                                       tg_config._trx_expiration_us, tg_config._chain_id, tg_config._last_irr_block_id);
   BOOST_TEST(trx._trx.context_free_actions.empty());
   BOOST_TEST(trx._trx.actions.front().data != first_data);
   generator._provider.teardown();
}

/// Placeholders are found and replaced at any depth, inside objects and arrays, leaving other fields alone.
BOOST_AUTO_TEST_CASE(key_word_paths_reach_nested_objects_and_arrays)
{
   const fc::variant key_word{acct_per_trx_key_word};
   const auto action = fc::mutable_variant_object()
      ("actionName", "nested")
      ("actionData", fc::mutable_variant_object()
         ("from", key_word)
         ("payload", fc::mutable_variant_object()("memo", key_word)("note", fixed_memo))
         ("memos", fc::variants{key_word, fc::variant(fixed_memo)})
         ("payloads", fc::variants{fc::variant(fc::mutable_variant_object()("memo", key_word))}));

   std::vector<key_word_path> paths;
   locate_key_words_in_action_mvo(paths, action, std::string(acct_per_trx_key_word));
   std::set<std::string> rendered;
   for (const auto& path : paths)
      rendered.insert(key_word_path_to_string(path));
   BOOST_TEST(rendered == (std::set<std::string>{"actionData.from", "actionData.payload.memo", "actionData.memos[0]",
                                                 "actionData.payloads[0].memo"}),
              boost::test_tools::per_element());

   auto updated = action;
   update_key_word_fields_in_action(paths, updated, std::string(replacement_name));
   const auto& data = updated["actionData"].get_object();
   BOOST_TEST(data["from"].as_string() == replacement_name);
   BOOST_TEST(data["payload"]["memo"].as_string() == replacement_name);
   BOOST_TEST(data["payload"]["note"].as_string() == fixed_memo);
   BOOST_TEST(data["memos"].get_array().at(0).as_string() == replacement_name);
   BOOST_TEST(data["memos"].get_array().at(1).as_string() == fixed_memo);
   BOOST_TEST(data["payloads"].get_array().at(0)["memo"].as_string() == replacement_name);

   std::vector<key_word_path> remaining;
   locate_key_words_in_action_mvo(remaining, updated, std::string(acct_per_trx_key_word));
   BOOST_TEST(remaining.empty());
}

/// Without the nonce action, placeholders in nested structs and arrays still make every transaction unique.
BOOST_AUTO_TEST_CASE(noop_nonce_off_substitutes_nested_placeholders)
{
   fc::temp_directory dir;
   const std::string abi_file = write_abi_file(dir, nested_abi);
   const std::string action_auths =
      fc::json::to_string(fc::mutable_variant_object()(std::string(noop_nonce_test_sender), noop_nonce_test_priv_key),
                          fc::time_point::maximum());
   const fc::variant key_word{acct_per_trx_key_word};
   const std::string actions_data = fc::json::to_string(fc::variants{fc::mutable_variant_object()
      ("actionName", "nested")
      ("actionAuthAcct", noop_nonce_test_sender)
      ("actionData", fc::mutable_variant_object()
         ("from", noop_nonce_test_sender)
         ("payload", fc::mutable_variant_object()("memo", key_word))
         ("memos", fc::variants{key_word})
         ("payloads", fc::variants{fc::variant(fc::mutable_variant_object()("memo", key_word))}))
      ("authorization", fc::mutable_variant_object()("actor", noop_nonce_test_sender)("permission", "active"))},
      fc::time_point::maximum());
   const provider_base_config p_config{"http", "127.0.0.1", get_port(port_category::node_http)};
   const auto tg_config = noop_nonce_test_config(false);

   trx_generator generator{tg_config, p_config, {abi_file, actions_data, action_auths}};
   BOOST_REQUIRE(generator.setup());
   BOOST_REQUIRE_EQUAL(generator._acct_gen_fields.at(0).size(), 3u);
   auto& trx = generator._trxs.front();
   BOOST_TEST(!contains_key_word(trx._trx.actions.front().data));

   const auto first_data = trx._trx.actions.front().data;
   generator.update_resign_transaction(trx._trx, trx._signer, generator._nonce_prefix, generator._nonce,
                                       tg_config._trx_expiration_us, tg_config._chain_id, tg_config._last_irr_block_id);
   BOOST_TEST(!contains_key_word(trx._trx.actions.front().data));
   BOOST_TEST(trx._trx.actions.front().data != first_data);
   generator._provider.teardown();
}

/// Verifies the P2P provider sends a valid session handshake and answers peer heartbeat messages.
BOOST_AUTO_TEST_CASE(p2p_provider_sends_handshake_on_setup)
{
   boost::asio::io_context io;
   const uint16_t port = get_port(port_category::p2p, handshake_test_p2p_index);
   boost::asio::ip::tcp::acceptor acceptor(io, {boost::asio::ip::address_v4::loopback(), port});

   const chain::chain_id_type chain_id{std::string(expected_trx_generator_chain_id)};
   const auto lib_id = fc::variant(std::string(expected_trx_generator_lib_id)).as<chain::block_id_type>();
   const auto peer_lib_id = fc::variant(std::string(expected_trx_generator_peer_lib_id)).as<chain::block_id_type>();
   const auto peer_head_id = fc::variant(std::string(expected_trx_generator_peer_head_id)).as<chain::block_id_type>();

   std::promise<p2p_provider_exchange> exchange_promise;
   auto exchange_future = exchange_promise.get_future();
   std::thread server([&]() {
      boost::asio::ip::tcp::socket socket(io);
      acceptor.accept(socket);

      auto initial_handshake = read_test_net_message(socket);

      write_test_net_message(socket, make_test_peer_handshake(chain_id, peer_lib_id, peer_head_id));
      auto handshake_response = read_test_net_message(socket);

      time_message ping;
      ping.xmt = expected_trx_generator_peer_time_xmt;
      write_test_net_message(socket, ping);
      auto time_response = read_test_net_message(socket);

      exchange_promise.set_value(
            {std::move(initial_handshake), std::move(handshake_response), std::move(time_response)});
   });

   provider_base_config p_config{"p2p", "127.0.0.1", port};
   trx_provider provider{p_config};

   provider.setup(chain_id, lib_id);
   auto exchange = exchange_future.get();
   BOOST_CHECK(provider.reference_block_id(lib_id) == peer_lib_id);
   provider.teardown();
   server.join();

   const auto* handshake = std::get_if<handshake_message>(&exchange.initial_handshake);
   BOOST_REQUIRE(handshake != nullptr);
   BOOST_CHECK_EQUAL(handshake->network_version, wire_protocol_base_version);
   BOOST_CHECK(handshake->chain_id == chain_id);
   BOOST_CHECK(handshake->fork_db_root_id == lib_id);
   BOOST_CHECK(handshake->fork_db_head_id == lib_id);
   BOOST_CHECK(handshake->chain_head_id == lib_id);
   BOOST_CHECK_EQUAL(handshake->generation, expected_trx_generator_handshake_generation);
   BOOST_CHECK_EQUAL(handshake->p2p_address, std::string(expected_trx_generator_p2p_address));
   BOOST_CHECK_EQUAL(handshake->agent, std::string(trx_generator_agent));
   BOOST_CHECK(!handshake->node_id.empty());

   const auto* response_handshake = std::get_if<handshake_message>(&exchange.handshake_response);
   BOOST_REQUIRE(response_handshake != nullptr);
   BOOST_CHECK_EQUAL(response_handshake->network_version, wire_protocol_base_version);
   BOOST_CHECK(response_handshake->chain_id == chain_id);
   BOOST_CHECK(response_handshake->node_id == handshake->node_id);
   BOOST_CHECK(response_handshake->fork_db_root_id == peer_lib_id);
   BOOST_CHECK(response_handshake->fork_db_head_id == peer_head_id);
   BOOST_CHECK(response_handshake->chain_head_id == peer_head_id);
   BOOST_CHECK_EQUAL(response_handshake->generation, expected_trx_generator_response_handshake_generation);
   BOOST_CHECK_EQUAL(response_handshake->p2p_address, std::string(expected_trx_generator_p2p_address));
   BOOST_CHECK_EQUAL(response_handshake->agent, std::string(trx_generator_agent));

   const auto* time_response = std::get_if<time_message>(&exchange.time_response);
   BOOST_REQUIRE(time_response != nullptr);
   BOOST_CHECK_EQUAL(time_response->org, expected_trx_generator_peer_time_xmt);
   BOOST_CHECK_GT(time_response->rec, 0);
   BOOST_CHECK_GT(time_response->xmt, 0);
   BOOST_CHECK_EQUAL(time_response->dst, trx_generator_empty_time_message_timestamp);
}

/// Verifies a failed P2P transaction write is not counted as a successful acknowledgement.
BOOST_AUTO_TEST_CASE(p2p_provider_write_failure_does_not_ack_transaction)
{
   boost::asio::io_context io;
   const uint16_t port = get_port(port_category::p2p, write_failure_test_p2p_index);
   boost::asio::ip::tcp::acceptor acceptor(io, {boost::asio::ip::address_v4::loopback(), port});

   const chain::chain_id_type chain_id{std::string(expected_trx_generator_chain_id)};
   const auto lib_id = fc::variant(std::string(expected_trx_generator_lib_id)).as<chain::block_id_type>();

   std::promise<void> handshake_received_promise;
   auto handshake_received = handshake_received_promise.get_future();
   std::thread server([&]() {
      try {
         boost::asio::ip::tcp::socket socket(io);
         acceptor.accept(socket);
         (void)read_test_net_message(socket);
         handshake_received_promise.set_value();
      } catch (...) {
         handshake_received_promise.set_exception(std::current_exception());
      }
   });

   provider_base_config p_config{"p2p", "127.0.0.1", port};
   p2p_connection connection{p_config};
   connection.init_and_connect(chain_id, lib_id);
   std::exception_ptr unexpected_server_exception;
   try {
      handshake_received.get();
   } catch (...) {
      unexpected_server_exception = std::current_exception();
   }

   if (unexpected_server_exception) {
      connection.cleanup_and_disconnect();
      server.join();
      std::rethrow_exception(unexpected_server_exception);
   }

   boost::asio::post(connection._strand, [&connection]() {
      boost::system::error_code ec;
      connection._p2p_socket.close(ec);
   });

   auto trx = make_test_signed_transaction();
   const auto trx_id = trx.id();
   const chain::packed_transaction packed_trx{trx};
   std::exception_ptr unexpected_send_exception;
   try {
      connection.send_transaction(packed_trx);
   } catch (...) {
      unexpected_send_exception = std::current_exception();
   }
   connection.cleanup_and_disconnect();
   server.join();

   if (unexpected_send_exception) {
      std::rethrow_exception(unexpected_send_exception);
   }

   BOOST_CHECK_EQUAL(connection._sent.load(), 1);
   BOOST_CHECK_EQUAL(connection._sent_callback_num.load(), 0);
   BOOST_CHECK_EQUAL(connection._errors.load(), 1);

   {
      std::lock_guard<std::mutex> lock(connection._trx_ack_map_lock);
      BOOST_CHECK(connection._trxs_ack_time_map.find(trx_id) == connection._trxs_ack_time_map.end());
   }
   BOOST_CHECK_THROW(connection.throw_if_unhealthy(), std::runtime_error);

   auto next_trx = make_test_signed_transaction();
   const chain::packed_transaction next_packed_trx{next_trx};
   BOOST_CHECK_THROW(connection.send_transaction(next_packed_trx), std::runtime_error);
}

BOOST_AUTO_TEST_CASE(account_name_generator_tests)
{
   auto acct_gen = account_name_generator();
   BOOST_REQUIRE_EQUAL(acct_gen.calc_name(), "111111111111");

   //Test account name prefixes for differentiating between transaction generator instances
   acct_gen.setPrefix(1);
   BOOST_REQUIRE_EQUAL(acct_gen.calc_name(), "121111111111");
   acct_gen.setPrefix(30);
   BOOST_REQUIRE_EQUAL(acct_gen.calc_name(), "1z1111111111");
   acct_gen.setPrefix(31);
   BOOST_REQUIRE_EQUAL(acct_gen.calc_name(), "211111111111");
   acct_gen.setPrefix(960);
   BOOST_REQUIRE_EQUAL(acct_gen.calc_name(), "zz1111111111");

   //Test account name generation
   std::vector<std::string> expected = {
         "zz1111111111",
         "zz1111111112",
         "zz1111111113",
         "zz1111111114",
         "zz1111111115",
         "zz111111111a",
         "zz111111111b",
         "zz111111111c",
         "zz111111111d",
         "zz111111111e",
         "zz111111111f",
         "zz111111111g",
         "zz111111111h",
         "zz111111111i",
         "zz111111111j",
         "zz111111111k",
         "zz111111111l",
         "zz111111111m",
         "zz111111111n",
         "zz111111111o",
         "zz111111111p",
         "zz111111111q",
         "zz111111111r",
         "zz111111111s",
         "zz111111111t",
         "zz111111111u",
         "zz111111111v",
         "zz111111111w",
         "zz111111111x",
         "zz111111111y",
         "zz111111111z",
         "zz1111111121",
         "zz1111111122"};
   for(size_t i = 0; i < expected.size(); ++i) {
      BOOST_REQUIRE_EQUAL(acct_gen.calc_name(), expected.at(i));
      acct_gen.increment();
   }


   //Test account name generation starting at 31 ^ 5 - 1 = 28629150
   std::vector<std::string> expected2 = {
         "1211111zzzzz",
         "121111211111",
         "121111211112",
         "121111211113",
         "121111211114",
         "121111211115",
         "12111121111a",
         "12111121111b",
         "12111121111c",
         "12111121111d",
         "12111121111e",
         "12111121111f",
         "12111121111g",
         "12111121111h",
         "12111121111i",
         "12111121111j",
         "12111121111k",
         "12111121111l",
         "12111121111m",
         "12111121111n",
         "12111121111o",
         "12111121111p",
         "12111121111q",
         "12111121111r",
         "12111121111s",
         "12111121111t",
         "12111121111u",
         "12111121111v",
         "12111121111w",
         "12111121111x",
         "12111121111y",
         "12111121111z",
         "121111211121",
         "121111211122"};
   auto acct_gen2 = account_name_generator();
   acct_gen2.setPrefix(1);
   int initialVal = 28629150;
   for(int i = 0; i < initialVal; ++i) {
      acct_gen2.increment();
   }
   for(size_t i = 0; i < expected2.size(); ++i) {
      BOOST_REQUIRE_EQUAL(acct_gen2.calc_name(), expected2.at(i));
      acct_gen2.increment();
   }
}

BOOST_AUTO_TEST_CASE(simple_http_client_async_test) {

   const std::string host     = "127.0.0.1"s;
   const unsigned short port = get_port(port_category::node_http);

   // Start a server that echoes each request body back.
   test_http_server server{api_name, std::string(echo_content_type), [](const http::request<http::string_body>& req) {
                              return std::pair{code_of(http::status::ok), req.body()};
                           }};
   auto                           addr   = boost::asio::ip::make_address(host);
   boost::asio::ip::tcp::endpoint endpoint(addr, port);

   server.start(endpoint);

   // Start Client

   // The io_context is required for all I/O
   boost::asio::io_context ioc;
   const std::string       target        = "/v1/chain/test"s;
   const int               version       = 11;
   const std::string       content_type  = "text/plain"s;
   const std::string       content_type2 = "application/json"s;

   http_client_async::http_request_params params{ioc, host, port, target, version, content_type};

   std::string test_body = "test request body"s;
   std::string test_body_copy = test_body;
   std::string test_body2 =
       "{\"return_failure_trace\":true,\"retry_trx\":false,\"transaction\":{\"signatures\":[\"SIG_K1_"
       "JyzLqbvpdybyujtiN1YdY2FWcBBi8dWWiFgZ515qyyqgKJJ6892i4rXTHdw5KGYut6EBuXPR3ExRwPSioSZ2bZ1RjNUXVj\"],"
       "\"compression\":\"none\",\"packed_context_free_data\":\"\",\"packed_trx\":"
       "\"848a34641800f994a24e00000000030000000000ea305500409e9a2264b89a0160ae423ad15b974a00000000a8ed32326660ae423ad15"
       "b974a1042088a4dd35057010000000100038d26b3d5ce8c7d76ef00d3d586a3d7bbc76c42f0b0719cc6f7b0cce1790622c3010000000100"
       "00000100028dc3921705c71d30b0b26674536fff934f8e43890c980aa1d2c168f00f406539010000000000000000ea3055000000004873b"
       "d3e0160ae423ad15b974a00000000a8ed32322060ae423ad15b974a1042088a4dd350570094357700000000045359530000000000000000"
       "00ea305500003f2a1ba6a24a0160ae423ad15b974a00000000a8ed32323160ae423ad15b974a1042088a4dd3505740420f0000000000045"
       "359530000000040420f000000000004535953000000000000\"}}"s;
   std::string test_body2_copy = test_body2;

   int callbackCalledCnt = 0;

   // Launch the asynchronous operation
   http_client_async::async_http_request(
       params, std::move(test_body),
       [&test_body_copy, &callbackCalledCnt](boost::beast::error_code ec, http::response<http::string_body> response) {
          BOOST_REQUIRE(!ec);
          BOOST_REQUIRE_EQUAL(test_body_copy, response.body());
          callbackCalledCnt++;
       });

   http_client_async::http_request_params params2{ioc, host, port, target, version, content_type2};
   http_client_async::async_http_request(
       params2, std::move(test_body2),
       [&test_body2_copy, &callbackCalledCnt](boost::beast::error_code ec, http::response<http::string_body> response) {
          BOOST_REQUIRE(!ec);
          BOOST_REQUIRE_EQUAL(test_body2_copy, response.body());
          callbackCalledCnt++;
       });

   // Run the I/O service. The call will return when
   // the get operation is complete.
   ioc.run();

   BOOST_REQUIRE_EQUAL(callbackCalledCnt, 2);

   server.shutdown();
}

namespace {
/// Logger name of the sink `log_capture` installs.
constexpr std::string_view log_capture_logger_name = "trx-generator-test-capture";
/// spdlog pattern that keeps only the message text.
constexpr std::string_view log_capture_pattern = "%v";

/// Captures what the default logger writes at info level and above, and restores the logger on every exit path.
/// The logger is swapped without synchronization, so create and destroy a capture only while no other thread logs,
/// and read `text()` only once no other thread can still log.
class log_capture {
 public:
   log_capture() {
      auto sink = std::make_shared<spdlog::sinks::ostream_sink_mt>(_output);
      sink->set_pattern(std::string(log_capture_pattern));
      _saved_agent = std::make_unique<spdlog::logger>(std::string(log_capture_logger_name), std::move(sink));

      auto& logger   = fc::logger::default_logger();
      _saved_level   = logger.get_log_level();
      _saved_enabled = logger.is_enabled();
      // Installs the capturing agent and keeps the previous one in a single step.
      std::swap(_saved_agent, logger.get_agent_logger());
      logger.set_log_level(fc::log_level::info);
      logger.set_enabled(true);
   }

   ~log_capture() {
      auto& logger = fc::logger::default_logger();
      std::swap(_saved_agent, logger.get_agent_logger());
      logger.set_log_level(_saved_level);
      logger.set_enabled(_saved_enabled);
   }

   log_capture(const log_capture&)            = delete;
   log_capture& operator=(const log_capture&) = delete;

   /// Everything logged since the capture began.
   std::string text() const { return _output.str(); }

 private:
   std::ostringstream              _output;
   fc::log_level                   _saved_level   = fc::log_level::info;
   bool                            _saved_enabled = true;
   std::unique_ptr<spdlog::logger> _saved_agent;
};

/// Whether `text` contains `part`.
bool contains(std::string_view text, std::string_view part) {
   return text.find(part) != std::string_view::npos;
}

/// One way a private key can be written out.
struct key_spelling {
   std::string_view form; ///< name of the spelling, for failure messages, which must not show the key itself
   std::string      text; ///< the key in that spelling
};

/// Both spellings of `key` a log could leak: legacy WIF and `PVT_K1_...`.
std::array<key_spelling, 2> key_spellings(const fc::crypto::private_key& key) {
   constexpr bool with_prefix = true;
   return {key_spelling{"WIF", key.to_string({})}, key_spelling{"PVT_K1_", key.to_string({}, with_prefix)}};
}

/// Leased node HTTP slot of the rejecting node in `http_provider_logs_and_counts_rejected_transactions` (slot 0 is
/// the echo server's).
constexpr uint32_t rejecting_node_http_index = 1;

constexpr std::string_view loopback_host        = "127.0.0.1";
constexpr std::string_view http_endpoint_type   = "http";
constexpr std::string_view second_test_account  = "testacct2";

/// http_plugin's message for an answer with status 500.
constexpr std::string_view internal_service_error = "Internal Service Error";

/// Log text the generator writes in the cases under test.
constexpr std::string_view no_receipt_text          = "no receipt";
constexpr std::string_view no_matching_account_text = "no matching account";

/// Trace values of an executed transaction.
constexpr uint32_t executed_block_num  = 4242;
constexpr uint32_t executed_cpu_us     = 321;
constexpr int64_t  executed_elapsed_us = 654;
constexpr uint64_t executed_net_bytes  = 128;
constexpr uint32_t executed_block_slot = 7;
/// Elapsed time of a transaction terminated at the subjective CPU limit.
constexpr int64_t  rejected_elapsed_us = 987;
/// Sets a second test transaction apart from the first one made in the same second.
constexpr uint16_t distinct_ref_block_num = 1;
/// Sets a third test transaction apart from the other two.
constexpr uint16_t third_ref_block_num = 2;
/// An HTTP status code Beast does not know (Cloudflare's 520, "web server returned an unknown error"), and a body.
constexpr unsigned         unknown_status_code = 520;
constexpr std::string_view unknown_status_body = "origin returned an unknown error";
/// Where, and with what, `mistype` corrupts a key: '0' is not a base58 character.
constexpr size_t mistyped_key_char_index = 10;
constexpr char   mistyped_key_char       = '0';

/// How long to wait for the provider to receive a local server's answers, and how often to look.
constexpr auto http_answer_timeout       = std::chrono::seconds(10);
constexpr auto http_answer_poll_interval = std::chrono::milliseconds(10);

/// The trace of a transaction that executed, as a node returns it.
chain::transaction_trace make_executed_trace(const chain::transaction_id_type& id) {
   chain::transaction_trace trace;
   trace.id                 = id;
   trace.block_num          = executed_block_num;
   trace.block_time         = chain::block_timestamp_type(executed_block_slot);
   trace.receipt            = chain::transaction_receipt_header{};
   trace.total_cpu_usage_us = executed_cpu_us;
   trace.elapsed            = fc::microseconds(executed_elapsed_us);
   trace.net_usage          = executed_net_bytes;
   return trace;
}

/// The specific reason the node gives for terminating `id` at the subjective CPU limit.
std::string subjective_cpu_rejection_reason(const chain::transaction_id_type& id) {
   return fmt::format("Subjectively terminated trx {}. Authorized account {} exceeded subjective CPU limit", id,
                      noop_nonce_test_sender);
}

/// The exception the node raises when it terminates `id` at the subjective CPU limit.
chain::tx_cpu_usage_exceeded make_subjective_cpu_rejection(const chain::transaction_id_type& id) {
   return chain::tx_cpu_usage_exceeded(fc::log_message(FC_LOG_CONTEXT(error), subjective_cpu_rejection_reason(id)));
}

/// The description of `except` as the node serializes it (fc::exception::what() is its detail string instead).
std::string exception_description(const fc::exception& except) {
   return fc::variant(except)["message"].as_string();
}

/// The failure trace `send_transaction2` returns for a transaction the node terminated at the subjective CPU limit:
/// `except` set, no receipt.
chain::transaction_trace make_rejected_trace(const chain::transaction_id_type& id) {
   chain::transaction_trace trace;
   trace.id      = id;
   trace.elapsed = fc::microseconds(rejected_elapsed_us);
   trace.except  = make_subjective_cpu_rejection(id).dynamic_copy_exception();
   return trace;
}

/// A node's answer to one transaction, `{"transaction_id", "processed"}`, as JSON.
std::string make_trx_answer(const chain::transaction_trace& trace) {
   return fc::json::to_string(fc::mutable_variant_object()("transaction_id", trace.id)("processed", trace),
                              fc::time_point::maximum());
}

/// http_plugin's 500 answer to a request whose transaction raised `except`, as JSON. `send_read_only_transaction`
/// answers a rejected transaction this way, since it never returns failure traces.
std::string make_error_answer(const fc::exception& except) {
   const auto detail = fc::mutable_variant_object()("message", except.top_message());
   const auto error  = fc::mutable_variant_object()
      ("code", except.code())
      ("name", except.name())
      ("what", exception_description(except))
      ("details", fc::variants{fc::variant(detail)});
   const auto answer = fc::mutable_variant_object()
      ("code", magic_enum::enum_integer(http::status::internal_server_error))
      ("message", internal_service_error)
      ("error", error);
   return fc::json::to_string(answer, fc::time_point::maximum());
}

/// A second test transaction, distinct from one `make_test_signed_transaction` made in the same second.
chain::signed_transaction make_distinct_test_signed_transaction() {
   auto trx          = make_test_signed_transaction();
   trx.ref_block_num = distinct_ref_block_num;
   return trx;
}

/// HTTP provider config sending to `endpoint` on `port`.
provider_base_config http_provider_config(std::string_view endpoint, uint16_t port) {
   return provider_base_config{std::string(http_endpoint_type), std::string(loopback_host), port,
                               std::string(endpoint)};
}

/// Waits until `connection` has had `count` answers or `http_answer_timeout` passes; returns whether it had them.
bool wait_for_acknowledged(const http_connection& connection, uint64_t count) {
   const auto deadline = std::chrono::steady_clock::now() + http_answer_timeout;
   while (connection._acknowledged.load() < count) {
      if (std::chrono::steady_clock::now() >= deadline)
         return false;
      std::this_thread::sleep_for(http_answer_poll_interval);
   }
   return true;
}

/// Actions auths mapping the test sender to `key`, as JSON.
std::string test_actions_auths(std::string_view key = noop_nonce_test_priv_key) {
   const auto auths = fc::mutable_variant_object()(std::string(noop_nonce_test_sender), key);
   return fc::json::to_string(auths, fc::time_point::maximum());
}

/// The test key with one character replaced by one base58 does not have, so it no longer parses.
std::string mistype(std::string_view key) {
   std::string mistyped(key);
   mistyped.at(mistyped_key_char_index) = mistyped_key_char;
   return mistyped;
}

/// Whether `text` holds any part of `mistyped` long enough to give most of the key away: all of it, or what
/// follows the mistyped character.
bool quotes_mistyped_key(std::string_view text, std::string_view mistyped) {
   return contains(text, mistyped) || contains(text, mistyped.substr(mistyped_key_char_index + 1));
}
} // namespace

/// Setup logs the accounts of the actions auths, never their private keys, whether the auths are inline or a file.
BOOST_AUTO_TEST_CASE(setup_logs_actions_auths_accounts_not_keys)
{
   fc::temp_directory dir;
   const std::string abi_file = write_abi_file(dir, transfer_abi);
   const std::string auths_file = (dir.path() / "auths.json").string();
   std::ofstream(auths_file) << test_actions_auths();
   const auto key = fc::crypto::private_key::from_string(std::string(noop_nonce_test_priv_key));
   const auto p_config = http_provider_config(send_transaction2_api_endpoint, get_port(port_category::node_http));
   const auto tg_config = noop_nonce_test_config(true);

   for (const std::string& auths : {test_actions_auths(), auths_file}) {
      BOOST_TEST_CONTEXT("actions auths " << (names_json_file(auths) ? "file" : "inline")) {
         std::string logged;
         {
            log_capture logs;
            trx_generator generator{tg_config, p_config, {abi_file, transfer_actions_data(fixed_memo), auths}};
            BOOST_REQUIRE(generator.setup());
            generator._provider.teardown();
            logged = logs.text();
         }
         BOOST_TEST(contains(logged, fmt::format("Loaded actions auths for accounts: {}", noop_nonce_test_sender)));
         for (const auto& spelling : key_spellings(key))
            BOOST_TEST(!contains(logged, spelling.text), "the log holds a private key in " << spelling.form << " form");
      }
   }
}

/// A reversed actions-auths mapping (key to account) puts no key in the log or the error: a property name that is not
/// an account name is described by its position.
BOOST_AUTO_TEST_CASE(setup_does_not_log_reversed_actions_auths)
{
   fc::temp_directory dir;
   const std::string abi_file = write_abi_file(dir, transfer_abi);
   const auto key       = fc::crypto::private_key::from_string(std::string(noop_nonce_test_priv_key));
   const auto p_config  = http_provider_config(send_transaction2_api_endpoint, get_port(port_category::node_http));
   const auto tg_config = noop_nonce_test_config(true);

   for (const auto& spelling : key_spellings(key)) {
      BOOST_TEST_CONTEXT("key in " << spelling.form << " form") {
         const auto reversed = fc::json::to_string(fc::mutable_variant_object()(spelling.text, noop_nonce_test_sender),
                                                   fc::time_point::maximum());
         std::string logged;
         std::string error;
         {
            log_capture logs;
            trx_generator generator{tg_config, p_config, {abi_file, transfer_actions_data(fixed_memo), reversed}};
            // The signer's key cannot be found, so setup fails before it starts the provider.
            try {
               generator.setup();
               BOOST_FAIL("setup accepted reversed actions auths");
            } catch (const fc::exception& e) {
               error = e.to_detail_string();
            }
            logged = logs.text();
         }
         BOOST_TEST(contains(logged, "Loaded actions auths for accounts: <entry 1 is not an account name>"));
         for (const auto& any : key_spellings(key)) {
            BOOST_TEST(!contains(logged, any.text), "the log holds a private key in " << any.form << " form");
            BOOST_TEST(!contains(error, any.text), "the error holds a private key in " << any.form << " form");
         }
      }
   }
}

/// `--accounts` parsing logs account names, and names an entry that is not one by its position, never quoting it: it
/// may be a private key given in the wrong place.
BOOST_AUTO_TEST_CASE(parse_account_names_does_not_quote_invalid_entries)
{
   const std::vector<std::string> valid{std::string(noop_nonce_test_sender), std::string(second_test_account)};
   std::vector<chain::name> names;
   std::string logged;
   {
      log_capture logs;
      names  = parse_account_names(valid);
      logged = logs.text();
   }
   BOOST_REQUIRE_EQUAL(names.size(), valid.size());
   BOOST_TEST(names[0] == chain::name(noop_nonce_test_sender));
   BOOST_TEST(names[1] == chain::name(second_test_account));
   BOOST_TEST(contains(logged, noop_nonce_test_sender));
   BOOST_TEST(contains(logged, second_test_account));

   const auto key = fc::crypto::private_key::from_string(std::string(noop_nonce_test_priv_key));
   for (const auto& spelling : key_spellings(key)) {
      BOOST_TEST_CONTEXT("key in " << spelling.form << " form") {
         // The control: the name constructor's error quotes the text.
         BOOST_CHECK_EXCEPTION(chain::name(spelling.text), chain::name_type_exception,
                               [&](const chain::name_type_exception& e) {
                                  return contains(e.to_detail_string(), spelling.text);
                               });

         // The accounts and keys lists swapped.
         const std::vector<std::string> swapped{std::string(noop_nonce_test_sender), spelling.text};
         std::string logged_swapped;
         {
            log_capture logs;
            BOOST_CHECK_EXCEPTION(parse_account_names(swapped), chain::name_type_exception,
                                  [&](const chain::name_type_exception& e) {
                                     const auto detail = e.to_detail_string();
                                     return !contains(detail, spelling.text) &&
                                            contains(detail, "--accounts entry 2 of 2");
                                  });
            logged_swapped = logs.text();
         }
         BOOST_TEST(contains(logged_swapped, noop_nonce_test_sender));
         BOOST_TEST(!contains(logged_swapped, spelling.text),
                    "the log holds a private key in " << spelling.form << " form");
      }
   }
}

/// The user transaction config shows actions auths only when they name a file: anything else is read as JSON text,
/// which holds private keys.
BOOST_AUTO_TEST_CASE(user_config_to_string_omits_inline_actions_auths)
{
   fc::temp_directory dir;
   const std::string auths_file = (dir.path() / "auths.json").string();
   std::ofstream(auths_file) << test_actions_auths();
   const user_specified_trx_config from_file{"a.abi", "actions.json", auths_file};
   BOOST_TEST(contains(from_file.to_string(), auths_file));
   BOOST_TEST(!contains(from_file.to_string(), inline_actions_auths_placeholder));

   const auto inline_auths = test_actions_auths();
   // JSON may start with any JSON whitespace, as a pasted pretty-printed file does; and a path that names no file is
   // read as JSON text too, so it is not shown either.
   const std::vector<std::string> not_files{inline_auths, " \t" + inline_auths, "\n" + inline_auths,
                                            "\r\n" + inline_auths, (dir.path() / "missing.json").string()};
   for (const auto& auths : not_files) {
      BOOST_TEST_CONTEXT("actions auths " << fc::json::to_string(fc::variant(auths), fc::time_point::maximum())) {
         const user_specified_trx_config config{"a.abi", "actions.json", auths};
         const auto described = config.to_string();
         BOOST_TEST(contains(described, inline_actions_auths_placeholder));
         BOOST_TEST(!contains(described, noop_nonce_test_priv_key));
      }
   }

   BOOST_TEST(is_inline_json("[]"));
   BOOST_TEST(is_inline_json("\r\n\t {}"));
   BOOST_TEST(!is_inline_json(""));
   BOOST_TEST(!is_inline_json(" \t\n"));
   BOOST_TEST(!is_inline_json(auths_file));
   BOOST_TEST(names_json_file(auths_file));
   BOOST_TEST(!names_json_file(inline_auths));
   BOOST_TEST(!names_json_file(dir.path().string()));
}

/// `--priv-keys` parsing logs the account each key signs for, never the key.
BOOST_AUTO_TEST_CASE(parse_private_keys_logs_accounts_not_keys)
{
   const auto first_key  = fc::crypto::private_key::from_string(std::string(noop_nonce_test_priv_key));
   const auto second_key = fc::crypto::private_key::generate();
   const auto third_key  = fc::crypto::private_key::generate();
   // The keys are given in both spellings; one key has no account.
   const std::vector<std::string> key_strings{std::string(noop_nonce_test_priv_key), second_key.to_string({}, true),
                                              third_key.to_string({})};
   const std::vector<chain::name> accounts{chain::name(noop_nonce_test_sender), chain::name(second_test_account)};

   std::vector<fc::crypto::private_key> keys;
   std::string logged;
   {
      log_capture logs;
      keys   = parse_private_keys(key_strings, accounts);
      logged = logs.text();
   }

   BOOST_REQUIRE_EQUAL(keys.size(), key_strings.size());
   // Private keys are not printable, so the double parentheses keep Boost from decomposing the comparisons.
   BOOST_TEST((keys[0] == first_key));
   BOOST_TEST((keys[1] == second_key));
   BOOST_TEST((keys[2] == third_key));
   BOOST_TEST(contains(logged, noop_nonce_test_sender));
   BOOST_TEST(contains(logged, second_test_account));
   BOOST_TEST(contains(logged, no_matching_account_text));
   for (const auto& key : {first_key, second_key, third_key})
      for (const auto& spelling : key_spellings(key))
         BOOST_TEST(!contains(logged, spelling.text), "the log holds a private key in " << spelling.form << " form");
}

/// A key that does not parse is named by where it came from, never quoted: a mistyped key is mostly the real key.
BOOST_AUTO_TEST_CASE(mistyped_private_keys_are_not_quoted)
{
   const std::string mistyped = mistype(noop_nonce_test_priv_key);
   // The control: fc's own error quotes the key whole.
   BOOST_CHECK_EXCEPTION(fc::crypto::private_key::from_string(mistyped), fc::exception,
                         [&](const fc::exception& e) { return quotes_mistyped_key(e.to_detail_string(), mistyped); });

   const std::vector<chain::name> accounts{chain::name(noop_nonce_test_sender)};
   BOOST_CHECK_EXCEPTION(parse_private_keys({mistyped}, accounts), chain::private_key_type_exception,
                         [&](const chain::private_key_type_exception& e) {
                            const auto detail = e.to_detail_string();
                            return !quotes_mistyped_key(detail, mistyped) && contains(detail, noop_nonce_test_sender);
                         });

   fc::temp_directory dir;
   const std::string abi_file = write_abi_file(dir, transfer_abi);
   const auto p_config  = http_provider_config(send_transaction2_api_endpoint, get_port(port_category::node_http));
   const auto tg_config = noop_nonce_test_config(true);
   trx_generator generator{tg_config, p_config,
                           {abi_file, transfer_actions_data(fixed_memo), test_actions_auths(mistyped)}};
   BOOST_CHECK_EXCEPTION(generator.setup(), chain::private_key_type_exception,
                         [&](const chain::private_key_type_exception& e) {
                            const auto detail = e.to_detail_string();
                            return !quotes_mistyped_key(detail, mistyped) && contains(detail, noop_nonce_test_sender);
                         });
}

/// The accounts config names its accounts and counts its keys, never showing them.
BOOST_AUTO_TEST_CASE(accounts_config_to_string_omits_keys)
{
   accounts_config config;
   config._acct_name_vec = {chain::name(noop_nonce_test_sender), chain::name(second_test_account)};
   config._priv_keys_vec = {fc::crypto::private_key::from_string(std::string(noop_nonce_test_priv_key)),
                            fc::crypto::private_key::generate()};

   const auto described = config.to_string();
   BOOST_TEST(contains(described, noop_nonce_test_sender));
   BOOST_TEST(contains(described, second_test_account));
   BOOST_TEST(contains(described, fmt::format("private keys: {}", config._priv_keys_vec.size())));
   for (const auto& key : config._priv_keys_vec)
      for (const auto& spelling : key_spellings(key))
         BOOST_TEST(!contains(described, spelling.text),
                    "the description holds a private key in " << spelling.form << " form");
}

/// A parse error on actions auths does not quote their text, which holds private keys; other JSON is still quoted.
BOOST_AUTO_TEST_CASE(actions_auths_parse_error_omits_text)
{
   // Unterminated, so it does not parse.
   const std::string malformed_auths = fmt::format(R"({{"{}": "{})", noop_nonce_test_sender, noop_nonce_test_priv_key);
   const auto detail_of = [&](const std::string& file_or_str, json_error_text error_text) {
      try {
         json_from_file_or_string(file_or_str, fc::json::parse_type::legacy_parser, error_text);
      } catch (const chain::json_parse_exception& e) {
         return e.to_detail_string();
      }
      BOOST_FAIL("malformed JSON parsed");
      return std::string{};
   };

   BOOST_TEST(!contains(detail_of(malformed_auths, json_error_text::omit), noop_nonce_test_priv_key));
   // The control: by default the error quotes the text.
   BOOST_TEST(contains(detail_of(malformed_auths, json_error_text::quote), noop_nonce_test_priv_key));

   fc::temp_directory dir;
   const std::string auths_file = (dir.path() / "auths.json").string();
   std::ofstream(auths_file) << malformed_auths;
   const auto file_detail = detail_of(auths_file, json_error_text::omit);
   BOOST_TEST(contains(file_detail, auths_file));
   BOOST_TEST(!contains(file_detail, noop_nonce_test_priv_key));
}

/// An executed transaction's answer is not a failure; a read-only one's carries its block, CPU and NET usage.
BOOST_AUTO_TEST_CASE(parse_http_trx_response_reads_executed_traces)
{
   const auto trace  = make_executed_trace(make_test_signed_transaction().id());
   const auto answer = make_trx_answer(trace);
   // A successful trace serializes its `except` as null.
   BOOST_TEST(fc::json::from_string(answer)["processed"]["except"].is_null());

   // send_transaction2 answers 202; its details are not recorded, so they are not read.
   const auto sent = parse_http_trx_response(code_of(http::status::accepted), answer, false);
   BOOST_TEST(!sent.failed);
   BOOST_TEST(sent.failure_reason.empty());
   BOOST_TEST(!sent.trace_info._valid);

   // send_read_only_transaction answers 200, and its CPU usage is the trace's elapsed time.
   const auto read_only = parse_http_trx_response(code_of(http::status::ok), answer, true);
   BOOST_TEST(!read_only.failed);
   BOOST_TEST(read_only.failure_reason.empty());
   BOOST_TEST(read_only.trace_info._valid);
   BOOST_TEST(read_only.trace_info._block_num == executed_block_num);
   BOOST_TEST(read_only.trace_info._cpu_usage_us == executed_elapsed_us);
   BOOST_TEST(read_only.trace_info._net_usage_words == executed_net_bytes);
   BOOST_TEST(read_only.trace_info._block_time == fc::variant(trace.block_time).as_string());
}

/// A failure trace (`except` set, no receipt) is a failure, described by its exception.
BOOST_AUTO_TEST_CASE(parse_http_trx_response_reports_rejections)
{
   const auto id     = make_test_signed_transaction().id();
   const auto trace  = make_rejected_trace(id);
   const auto answer = make_trx_answer(trace);
   const fc::exception& except = *trace.except;
   const auto description = exception_description(except);
   BOOST_REQUIRE(!description.empty());
   const auto expected_reason = fmt::format("{} ({}): {}: {}", except.name(), except.code(), description,
                                            subjective_cpu_rejection_reason(id));

   // send_transaction2 answers 202; a failure trace with 200 is read the same way.
   for (const auto status : {http::status::accepted, http::status::ok}) {
      for (const bool read_only : {false, true}) {
         BOOST_TEST_CONTEXT("status " << magic_enum::enum_integer(status) << " read only " << read_only) {
            const auto response = parse_http_trx_response(code_of(status), answer, read_only);
            BOOST_TEST(response.failed);
            BOOST_TEST(!response.trace_info._valid);
            BOOST_TEST(response.failure_reason == expected_reason);
         }
      }
   }

   // An exception alone fails the transaction, even beside a receipt.
   auto with_receipt    = trace;
   with_receipt.receipt = chain::transaction_receipt_header{};
   BOOST_TEST(parse_http_trx_response(code_of(http::status::accepted), make_trx_answer(with_receipt), false).failed);
}

/// Answers that do not show the transaction executed are failures, described for the log.
BOOST_AUTO_TEST_CASE(parse_http_trx_response_reports_unusable_answers)
{
   const auto id = make_test_signed_transaction().id();

   for (const bool read_only : {false, true}) {
      BOOST_TEST_CONTEXT("read only " << read_only) {
         // No exception, but no receipt either.
         auto no_receipt    = make_executed_trace(id);
         no_receipt.receipt = std::nullopt;
         const auto no_receipt_response =
            parse_http_trx_response(code_of(http::status::accepted), make_trx_answer(no_receipt), read_only);
         BOOST_TEST(no_receipt_response.failed);
         BOOST_TEST(contains(no_receipt_response.failure_reason, no_receipt_text));

         // An error status: the node refused the transaction, as send_read_only_transaction does when it rejects one.
         const auto error_status   = http::status::internal_server_error;
         const auto error_body     = make_error_answer(make_subjective_cpu_rejection(id));
         const auto error_response = parse_http_trx_response(code_of(error_status), error_body, read_only);
         const auto error_status_code = magic_enum::enum_integer(error_status);
         BOOST_TEST(error_response.failed);
         BOOST_TEST(contains(error_response.failure_reason, std::to_string(error_status_code)));
         BOOST_TEST(contains(error_response.failure_reason, error_body));
         BOOST_TEST(contains(error_response.failure_reason, subjective_cpu_rejection_reason(id)));

         const std::vector<std::string> unusable_bodies{"not json", R"({"transaction_id":"00"})",
                                                        R"({"processed":"executed"})", "[]"};
         for (const std::string& body : unusable_bodies) {
            BOOST_TEST_CONTEXT("body " << body) {
               const auto response = parse_http_trx_response(code_of(http::status::accepted), body, read_only);
               BOOST_TEST(response.failed);
               BOOST_TEST(contains(response.failure_reason, body));
               BOOST_TEST(!response.trace_info._valid);
            }
         }
      }
   }

   // An executed trace missing a detail: only a read-only transaction's details are read, so only it fails.
   auto executed = fc::json::from_string(make_trx_answer(make_executed_trace(id))).get_object();
   fc::mutable_variant_object missing_field(executed["processed"].get_object());
   missing_field.erase("block_num");
   const auto missing_field_answer = fc::json::to_string(
      fc::mutable_variant_object(executed)("processed", std::move(missing_field)), fc::time_point::maximum());
   // A status Beast does not know is logged by the code as sent, not as Beast's `unknown`, whose code is 0.
   BOOST_REQUIRE(http::int_to_status(unknown_status_code) == http::status::unknown);
   const auto unknown_status = parse_http_trx_response(unknown_status_code, unknown_status_body, false);
   BOOST_TEST(unknown_status.failed);
   BOOST_TEST(contains(unknown_status.failure_reason, fmt::format("HTTP status {}", unknown_status_code)));
   BOOST_TEST(contains(unknown_status.failure_reason, unknown_status_body));

   const auto read_only_response = parse_http_trx_response(code_of(http::status::ok), missing_field_answer, true);
   BOOST_TEST(read_only_response.failed);
   BOOST_TEST(contains(read_only_response.failure_reason, missing_field_answer));
   BOOST_TEST(!read_only_response.trace_info._valid);
   BOOST_TEST(!parse_http_trx_response(code_of(http::status::accepted), missing_field_answer, false).failed);
}

/// An `except` that is not an fc::exception object is still described, by its JSON text.
BOOST_AUTO_TEST_CASE(describe_trace_exception_handles_any_value)
{
   const std::string reason = "plain reason";
   BOOST_TEST(contains(describe_trace_exception(fc::variant(reason)), reason));
   BOOST_TEST(describe_trace_exception(fc::variant(fc::variant_object())) == "{}");
   const std::string name = "some_exception";
   const auto name_only = fc::mutable_variant_object()("name", name);
   BOOST_TEST(describe_trace_exception(fc::variant(name_only)) == name);
}

/// Both endpoints count and log rejected transactions, each in the form its endpoint answers with. Only the read-only
/// endpoint records trace details, which the PerformanceHarness reads as already-confirmed transactions.
BOOST_AUTO_TEST_CASE(http_connection_counts_failures_for_every_endpoint)
{
   for (const auto endpoint : {send_transaction2_api_endpoint, send_read_only_transaction_api_endpoint}) {
      BOOST_TEST_CONTEXT("endpoint " << endpoint) {
         const bool read_only = endpoint == send_read_only_transaction_api_endpoint;
         const auto p_config  = http_provider_config(endpoint, get_port(port_category::node_http));
         http_connection connection{p_config};

         const auto rejected_id = make_test_signed_transaction().id();
         const auto executed_id = make_distinct_test_signed_transaction().id();
         std::string logged;
         {
            log_capture logs;
            // send_transaction2 returns a failure trace; send_read_only_transaction answers with an error status.
            if (read_only) {
               connection.handle_response(rejected_id, code_of(http::status::internal_server_error),
                                          make_error_answer(make_subjective_cpu_rejection(rejected_id)));
            } else {
               connection.handle_response(rejected_id, code_of(http::status::accepted),
                                          make_trx_answer(make_rejected_trace(rejected_id)));
            }
            const auto success = read_only ? http::status::ok : http::status::accepted;
            connection.handle_response(executed_id, code_of(success),
                                       make_trx_answer(make_executed_trace(executed_id)));
            logged = logs.text();
         }

         BOOST_TEST(connection._acknowledged.load() == 2u);
         BOOST_TEST(connection._errors.load() == 1u);
         BOOST_TEST(contains(logged, rejected_id.str()));
         BOOST_TEST(contains(logged, subjective_cpu_rejection_reason(rejected_id)));
         BOOST_TEST(!contains(logged, executed_id.str()));
         BOOST_TEST(connection.get_acked_trx_trace_info(executed_id)._valid == read_only);
         BOOST_TEST(!connection.get_acked_trx_trace_info(rejected_id)._valid);
      }
   }
}

/// Over HTTP, a transaction the node rejects with a 202 failure trace, or answers with an error status Beast does not
/// know, is logged with its id and reason and counted as an error; an executed one is not.
BOOST_AUTO_TEST_CASE(http_provider_logs_and_counts_rejected_transactions)
{
   // Created before, and destroyed after, every thread that logs (see log_capture).
   log_capture logs;

   const auto rejected_trx = make_test_signed_transaction();
   const auto executed_trx = make_distinct_test_signed_transaction();
   auto       erroring_trx = make_test_signed_transaction();
   erroring_trx.ref_block_num = third_ref_block_num;
   const std::set<chain::transaction_id_type> ids{rejected_trx.id(), executed_trx.id(), erroring_trx.id()};
   BOOST_REQUIRE_EQUAL(ids.size(), 3u);

   // The server's answer outlives the server, whose thread reads it.
   std::mutex  answer_lock;
   unsigned    answer_code = code_of(http::status::accepted);
   std::string answer_body;
   const auto set_answer = [&](unsigned code, std::string body) {
      std::lock_guard<std::mutex> lock(answer_lock);
      answer_code = code;
      answer_body = std::move(body);
   };

   {
      const uint16_t port = get_port(port_category::node_http, rejecting_node_http_index);
      test_http_server server{std::string(send_transaction2_api_endpoint), std::string(node_answer_content_type),
                              [&](const http::request<http::string_body>&) {
                                 std::lock_guard<std::mutex> lock(answer_lock);
                                 return std::pair{answer_code, answer_body};
                              }};
      // Each worker is stopped and joined on every exit path, a failed check included, before the objects its
      // callbacks use are destroyed. Stopping twice is harmless.
      auto stop_server = fc::make_scoped_exit([&server]() { server.shutdown(); });
      server.start({boost::asio::ip::make_address(std::string(loopback_host)), port});

      const auto p_config = http_provider_config(send_transaction2_api_endpoint, port);
      http_connection connection{p_config};
      auto stop_connection = fc::make_scoped_exit([&connection]() { connection.cleanup_and_disconnect(); });
      const chain::chain_id_type chain_id{std::string(expected_trx_generator_chain_id)};
      const auto lib_id = fc::variant(std::string(expected_trx_generator_lib_id)).as<chain::block_id_type>();
      connection.init_and_connect(chain_id, lib_id);

      set_answer(code_of(http::status::accepted), make_trx_answer(make_rejected_trace(rejected_trx.id())));
      connection.send_transaction(chain::packed_transaction{rejected_trx});
      BOOST_REQUIRE(wait_for_acknowledged(connection, 1));
      BOOST_TEST(connection._errors.load() == 1u);

      set_answer(unknown_status_code, std::string(unknown_status_body));
      connection.send_transaction(chain::packed_transaction{erroring_trx});
      BOOST_REQUIRE(wait_for_acknowledged(connection, 2));
      BOOST_TEST(connection._errors.load() == 2u);

      set_answer(code_of(http::status::accepted), make_trx_answer(make_executed_trace(executed_trx.id())));
      connection.send_transaction(chain::packed_transaction{executed_trx});
      BOOST_REQUIRE(wait_for_acknowledged(connection, 3));
      BOOST_TEST(connection._errors.load() == 2u);
   } // Both workers are stopped and joined here, so no thread can still log.
   const auto logged = logs.text();

   BOOST_TEST(contains(logged, rejected_trx.id().str()));
   BOOST_TEST(contains(logged, subjective_cpu_rejection_reason(rejected_trx.id())));
   BOOST_TEST(contains(logged, erroring_trx.id().str()));
   BOOST_TEST(contains(logged, fmt::format("HTTP status {}", unknown_status_code)));
   BOOST_TEST(contains(logged, unknown_status_body));
   BOOST_TEST(!contains(logged, executed_trx.id().str()));
}

BOOST_AUTO_TEST_SUITE_END()
