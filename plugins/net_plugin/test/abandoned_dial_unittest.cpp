#include <boost/test/unit_test.hpp>

#include <sysio/chain/application.hpp>
#include <sysio/net_plugin/net_plugin.hpp>
#include <sysio/testing/tester.hpp>

#include <fc/io/json.hpp>
#include <fc/scoped_exit.hpp>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>

#include <algorithm>
#include <atomic>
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

} // namespace

BOOST_AUTO_TEST_SUITE(abandoned_dial_tests)

/// A connection disconnected while its dial resolves the peer address opens no session, and a connection left in the
/// table is still redialed when its session ends.
BOOST_AUTO_TEST_CASE(disconnect_while_resolving) {
   const uint16_t peer_port = get_port(port_category::p2p, 1);
   const std::string peer_address = "127.0.0.1:" + std::to_string(peer_port);
   silent_peer peer(peer_port);

   fc::temp_directory temp;
   const std::string temp_dir = temp.path().string();
   const std::string genesis_file = (temp.path() / "genesis.json").string();
   fc::json::save_to_file(sysio::testing::base_tester::default_genesis(), genesis_file);

   // One net thread, so that holding it holds back every dial. It is held in the metrics callback, which runs on it.
   const std::string listen_address = "127.0.0.1:" + std::to_string(get_port(port_category::p2p));
   std::vector<const char*> argv = {"test",
                                    "--data-dir", temp_dir.c_str(),
                                    "--config-dir", temp_dir.c_str(),
                                    "--genesis-json", genesis_file.c_str(),
                                    "--p2p-listen-endpoint", listen_address.c_str(),
                                    "--net-threads", "1",
                                    "--connection-cleanup-period", "1"};
   std::atomic<bool> net_thread_held{false};
   std::atomic<bool> net_thread_released{false};
   const auto release_net_thread = [&]() {
      net_thread_released = true;
      net_thread_released.notify_all();
   };

   appbase::scoped_app app;
   std::atomic<sysio::net_plugin*> started{nullptr};
   std::thread app_thread([&]() {
      try {
         app->initialize<sysio::net_plugin>(argv.size(), const_cast<char**>(argv.data()));
         sysio::net_plugin& plugin = app->get_plugin<sysio::net_plugin>();
         plugin.register_update_p2p_connection_metrics([&](sysio::net_plugin::p2p_connections_metrics) {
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
   });
   const auto on_exit = fc::make_scoped_exit([&]() {
      release_net_thread();
      app->quit();
      app_thread.join();
   });

   BOOST_REQUIRE(wait_until([&]() { return started != nullptr && net_thread_held; }));
   sysio::net_plugin& net = *started;

   // the disconnect is queued right behind the dial, ahead of anything the resolve completes
   BOOST_REQUIRE_EQUAL(net.connect(peer_address), "added connection");
   BOOST_REQUIRE_EQUAL(net.disconnect(peer_address), "connection removed");
   // names are resolved in order, so the dial above is over once this one is connected
   BOOST_REQUIRE_EQUAL(net.connect(peer_address), "added connection");
   release_net_thread();
   BOOST_REQUIRE(
      wait_until([&]() { return std::ranges::any_of(net.connections(), &sysio::connection_status::is_socket_open); }));

   BOOST_REQUIRE(wait_until([&]() { return peer.accept_waiting() > 0; }));
   BOOST_TEST(peer.accept_waiting() == 1u);
   BOOST_TEST(net.connections().size() == 1u);

   peer.close_sessions();
   BOOST_TEST(wait_until([&]() { return peer.accept_waiting() > 0; }));
   BOOST_TEST(net.connections().size() == 1u);
}

BOOST_AUTO_TEST_SUITE_END()
