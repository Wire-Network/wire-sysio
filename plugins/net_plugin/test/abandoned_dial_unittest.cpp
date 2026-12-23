#include <boost/test/unit_test.hpp>

#include <sysio/chain/application.hpp>
#include <sysio/net_plugin/buffer_factory.hpp>
#include <sysio/net_plugin/net_plugin.hpp>
#include <sysio/net_plugin/protocol.hpp>
#include <sysio/testing/tester.hpp>

#include <fc/io/json.hpp>
#include <fc/scoped_exit.hpp>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read.hpp>
#include <boost/asio/write.hpp>

#include <algorithm>
#include <atomic>
#include <barrier>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include <dlfcn.h>
#include <netdb.h>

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

/// Controls the getaddrinfo() below, which every name this program resolves goes through. asio calls it for one name at
/// a time, on a thread of its own.
struct name_service {
   std::atomic<bool> held{false};    ///< lookups wait for release()
   std::atomic<bool> down{false};    ///< lookups fail
   std::atomic<uint32_t> lookups{0}; ///< lookups started
   std::atomic<uint32_t> failures{0};

   void release() {
      held = false;
      held.notify_all();
   }
} names;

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

   /// The first session held.
   tcp::socket& session() { return sessions.front(); }

   void close_sessions() { sessions.clear(); }

private:
   boost::asio::io_context ctx;
   tcp::acceptor acceptor;
   std::vector<tcp::socket> sessions;
};

/// The peer's side of a session the node dialed, past the handshake.
class peer_session {
public:
   /// Answer the node's handshake as another node of its chain.
   peer_session(tcp::socket& socket, const std::string& peer_address)
      : socket(socket) {
      sysio::net_message message = read();
      while (!std::holds_alternative<sysio::handshake_message>(message)) // a time_message can come first
         message = read();
      sysio::handshake_message handshake = std::get<sysio::handshake_message>(message);
      handshake.node_id = fc::sha256::hash(peer_address);
      handshake.p2p_address = peer_address;
      send(handshake);
   }

   /// @return the number of block nack resets the node has sent and this has not returned before
   size_t read_block_nack_resets() {
      // the node answers a time_message in turn, so whatever it sent before is read before the answer
      const int64_t sent = std::chrono::steady_clock::now().time_since_epoch().count();
      send(sysio::time_message{.xmt = sent});
      size_t resets = 0;
      while (true) {
         const sysio::net_message message = read();
         if (const auto* time = std::get_if<sysio::time_message>(&message); time && time->org == sent)
            return resets;
         if (const auto* nack = std::get_if<sysio::block_nack_message>(&message);
             nack && nack->id == sysio::block_id_type())
            ++resets;
      }
   }

private:
   void send(const sysio::net_message& message) {
      sysio::buffer_factory factory;
      boost::asio::write(socket, boost::asio::buffer(*factory.get_send_buffer(message)));
   }

   sysio::net_message read() {
      uint32_t size = 0;
      read(&size, sizeof(size));
      std::vector<char> payload(size);
      read(payload.data(), size);
      return fc::raw::unpack<sysio::net_message>(payload);
   }

   void read(void* data, size_t size) {
      BOOST_REQUIRE(wait_until([&]() { return socket.available() >= size; }));
      boost::asio::read(socket, boost::asio::buffer(data, size));
   }

   tcp::socket& socket;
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

   /// Wait until the connection monitor has run at least twice more. It runs as often as the metrics callback.
   /// @return whether it has
   bool wait_for_connection_monitor() {
      const uint32_t updates = metrics_updates;
      return wait_until([&]() { return metrics_updates >= updates + 3; });
   }

private:
   void run() {
      try {
         app->initialize<sysio::net_plugin>(argv.size(), argv.data());
         sysio::net_plugin& plugin = app->get_plugin<sysio::net_plugin>();
         plugin.register_update_p2p_connection_metrics([this](sysio::net_plugin::p2p_connections_metrics) {
            ++metrics_updates;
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
   std::atomic<uint32_t> metrics_updates{0};
   std::atomic<sysio::net_plugin*> started{nullptr};
   appbase::scoped_app app;
   std::thread app_thread;
};

} // namespace

/// Takes the place of the C library's getaddrinfo() in this program, and calls it unless `names` says otherwise.
extern "C" int getaddrinfo(const char* __restrict node, const char* __restrict service,
                           const addrinfo* __restrict hints, addrinfo** __restrict result) {
   static const auto resolve = reinterpret_cast<decltype(&::getaddrinfo)>(dlsym(RTLD_NEXT, "getaddrinfo"));
   ++names.lookups;
   names.held.wait(true);
   if (names.down) {
      ++names.failures;
      return EAI_AGAIN;
   }
   return resolve(node, service, hints, result);
}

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

/// A connection is dialed once while its peer address resolves, however often the connection monitor runs meanwhile.
BOOST_AUTO_TEST_CASE(redial_while_resolving) {
   const uint16_t peer_port = get_port(port_category::p2p, 1);
   const uint16_t other_port = get_port(port_category::p2p, 2);
   const std::string peer_address = "127.0.0.1:" + std::to_string(peer_port);
   silent_peer peer(peer_port);
   silent_peer other_peer(other_port);
   held_node node;
   sysio::net_plugin& net = node.net();
   node.release_net_thread();
   BOOST_REQUIRE_EQUAL(net.connect(peer_address), "added connection");
   BOOST_REQUIRE(wait_until([&]() { return peer.accept_waiting() > 0; }));

   const auto on_exit = fc::make_scoped_exit([]() { names.release(); });
   const uint32_t lookups = names.lookups;
   names.held = true;
   peer.close_sessions();
   BOOST_REQUIRE(wait_until([&]() { return names.lookups > lookups; })); // redialed
   BOOST_REQUIRE(node.wait_for_connection_monitor());

   // names are resolved in order, so any further dial of the first peer is over once the other one is connected
   BOOST_REQUIRE_EQUAL(net.connect("127.0.0.1:" + std::to_string(other_port)), "added connection");
   names.release();
   BOOST_REQUIRE(wait_until([&]() { return other_peer.accept_waiting() > 0; }));
   BOOST_TEST(names.lookups == lookups + 2);
   BOOST_TEST(wait_until([&]() {
      return std::ranges::any_of(net.connections(), [&](const sysio::connection_status& status) {
         return status.peer == peer_address && status.is_socket_open;
      });
   }));
   BOOST_TEST(peer.accept_waiting() == 1u);
}

/// A connection is still redialed after its peer address has failed to resolve often enough for its dials to back off.
BOOST_AUTO_TEST_CASE(redial_after_resolve_failures) {
   const uint16_t peer_port = get_port(port_category::p2p, 1);
   silent_peer peer(peer_port);
   held_node node;
   node.release_net_thread();

   const auto on_exit = fc::make_scoped_exit([]() { names.down = false; });
   names.down = true;
   BOOST_REQUIRE_EQUAL(node.net().connect("127.0.0.1:" + std::to_string(peer_port)), "added connection");
   BOOST_REQUIRE(wait_until([&]() { return names.failures >= 10; }));
   names.down = false;
   BOOST_TEST(wait_until([&]() { return peer.accept_waiting() > 0; }));
}

/// The end of a session resets the block nacks of the other peers, even before the first block. A dial that fails does
/// not, as it had no session.
BOOST_AUTO_TEST_CASE(block_nack_resets_on_close) {
   const uint16_t peer_port = get_port(port_category::p2p, 1);
   const uint16_t other_port = get_port(port_category::p2p, 2);
   const std::string peer_address = "127.0.0.1:" + std::to_string(peer_port);
   silent_peer peer(peer_port);
   silent_peer other_peer(other_port);
   held_node node;
   sysio::net_plugin& net = node.net();
   node.release_net_thread();
   BOOST_REQUIRE_EQUAL(net.connect(peer_address), "added connection");
   BOOST_REQUIRE_EQUAL(net.connect("127.0.0.1:" + std::to_string(other_port)), "added connection");
   BOOST_REQUIRE(wait_until([&]() { return peer.accept_waiting() > 0 && other_peer.accept_waiting() > 0; }));
   BOOST_REQUIRE(
      wait_until([&]() { return std::ranges::all_of(net.connections(), &sysio::connection_status::is_socket_open); }));
   peer_session session(peer.session(), peer_address);
   BOOST_REQUIRE_EQUAL(session.read_block_nack_resets(), 0u);

   const auto on_exit = fc::make_scoped_exit([]() { names.down = false; });
   const uint32_t failures = names.failures;
   names.down = true;
   other_peer.close_sessions();
   // a dial starts only after the one before it has closed the connection
   BOOST_REQUIRE(wait_until([&]() { return names.failures >= failures + 3; }));
   BOOST_TEST(session.read_block_nack_resets() == 1u);
}

BOOST_AUTO_TEST_SUITE_END()
