#include <boost/test/unit_test.hpp>

#include <sysio/chain/application.hpp>
#include <sysio/net_plugin/net_plugin.hpp>
#include <sysio/testing/tester.hpp>

#include <fc/io/json.hpp>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "test_ports.hpp"

namespace {

using namespace std::chrono_literals;
using boost::asio::ip::tcp;
using sysio::testing::get_port;
using sysio::testing::port_category;

/// Polls pred until it holds or a minute passes.
/// @return whether pred held
template <typename Pred>
bool wait_until(Pred&& pred) {
   const std::chrono::steady_clock::time_point end = std::chrono::steady_clock::now() + 60s;
   while (!pred()) {
      if (std::chrono::steady_clock::now() > end)
         return false;
      std::this_thread::sleep_for(10ms);
   }
   return true;
}

/// A listening peer that never answers. It keeps every session opened to it.
class silent_peer {
public:
   explicit silent_peer(uint16_t port)
      : acceptor(ctx, tcp::endpoint(boost::asio::ip::address_v4::loopback(), port)) {
      acceptor.non_blocking(true);
   }

   /// Accept the sessions waiting.
   /// @return the number of sessions held
   size_t accept_waiting() {
      while (true) {
         tcp::socket socket(ctx);
         boost::system::error_code ec;
         acceptor.accept(socket, ec);
         if (ec)
            return sessions.size();
         sessions.push_back(std::move(socket));
      }
   }

   void close_sessions() { sessions.clear(); }

private:
   boost::asio::io_context ctx;
   tcp::acceptor acceptor;
   std::vector<tcp::socket> sessions;
};

/// A node with one net thread, held from the time the node is started until release_net_thread(). Holding it holds back
/// every dial. The thread is held in the metrics callback, which runs on it.
class held_node {
public:
   held_node() {
      const std::string dir = temp.path().string();
      const std::string genesis_file = (temp.path() / "genesis.json").string();
      fc::json::save_to_file(sysio::testing::base_tester::default_genesis(), genesis_file);
      args = {"test",
              "--data-dir", dir,
              "--config-dir", dir,
              "--genesis-json", genesis_file,
              "--p2p-listen-endpoint", "", // does not listen
              "--net-threads", "1",
              "--connection-cleanup-period", "1"};
      for (std::string& arg : args)
         argv.push_back(arg.data());
      app_thread = std::thread([this]() { run(); });
      if (!wait_until([this]() { return started != nullptr && net_thread_held; })) {
         stop();
         BOOST_FAIL("the node did not start");
      }
   }

   ~held_node() { stop(); }

   sysio::net_plugin& net() { return *started; }

   void release_net_thread() {
      net_thread_released = true;
      net_thread_released.notify_all();
   }

private:
   void run() {
      try {
         app->initialize<sysio::net_plugin>(argv.size(), argv.data());
         sysio::net_plugin& plugin = app->get_plugin<sysio::net_plugin>();
         plugin.register_update_p2p_connection_metrics([this](sysio::net_plugin::p2p_connections_metrics) {
            net_thread_held = true;
            net_thread_released.wait(false);
         });
         app->startup();
         app->executor().set_main_thread_id();
         started = &plugin;
         app->exec();
         return;
      }
      FC_LOG_AND_DROP()
      BOOST_CHECK(!"app threw exception see logged error");
   }

   void stop() {
      release_net_thread();
      app->quit();
      app_thread.join();
   }

   fc::temp_directory temp;
   std::vector<std::string> args;
   std::vector<char*> argv;
   std::atomic<bool> net_thread_held{false};
   std::atomic<bool> net_thread_released{false};
   std::atomic<sysio::net_plugin*> started{nullptr};
   appbase::scoped_app app;
   std::thread app_thread;
};

} // namespace

BOOST_AUTO_TEST_SUITE(abandoned_dial_tests)

/// A connection disconnected while its dial resolves the peer address opens no session, and a connection left in the
/// table is still redialed when its session ends.
BOOST_AUTO_TEST_CASE(disconnect_while_resolving) {
   const uint16_t peer_port = get_port(port_category::p2p);
   const std::string peer_address = "127.0.0.1:" + std::to_string(peer_port);
   silent_peer peer(peer_port);
   held_node node;
   sysio::net_plugin& net = node.net();

   // the disconnect is queued right behind the dial, ahead of anything the resolve completes
   BOOST_REQUIRE_EQUAL(net.connect(peer_address), "added connection");
   BOOST_REQUIRE_EQUAL(net.disconnect(peer_address), "connection removed");
   // names are resolved in order, so the dial above is over once this one is connected
   BOOST_REQUIRE_EQUAL(net.connect(peer_address), "added connection");
   node.release_net_thread();
   BOOST_REQUIRE(
      wait_until([&]() { return std::ranges::any_of(net.connections(), &sysio::connection_status::is_socket_open); }));

   BOOST_REQUIRE(wait_until([&]() { return peer.accept_waiting() > 0; }));
   BOOST_TEST(peer.accept_waiting() == 1u);
   BOOST_TEST(net.connections().size() == 1u);

   peer.close_sessions();
   BOOST_TEST(wait_until([&]() { return peer.accept_waiting() > 0; }));
   BOOST_TEST(net.connections().size() == 1u);
}

/// Connects to one address from several threads at once add one connection, so one disconnect removes it.
BOOST_AUTO_TEST_CASE(concurrent_connects) {
   const std::string peer_address = "127.0.0.1:" + std::to_string(get_port(port_category::p2p));
   held_node node;
   sysio::net_plugin& net = node.net();

   for (uint32_t round = 0; round < 200; ++round) {
      std::atomic<uint32_t> added{0};
      {
         std::barrier start(4);
         std::vector<std::jthread> threads;
         for (uint32_t i = 0; i < 4; ++i) {
            threads.emplace_back([&]() {
               start.arrive_and_wait();
               added += net.connect(peer_address) == "added connection";
            });
         }
      }
      BOOST_REQUIRE_EQUAL(added.load(), 1u);
      BOOST_REQUIRE_EQUAL(net.disconnect(peer_address), "connection removed");
      BOOST_REQUIRE(net.connections().empty());
   }
}

BOOST_AUTO_TEST_SUITE_END()
