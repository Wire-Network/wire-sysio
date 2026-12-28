#pragma once

#include <sysio/net_plugin/net_plugin.hpp>
#include <sysio/net_plugin/net_logger.hpp>
#include <sysio/net_plugin/gossip_bps_index.hpp>
#include <sysio/net_plugin/net_utils.hpp>
#include <sysio/net_plugin/buffer_factory.hpp>
#include <sysio/net_plugin/message_rate_limiter.hpp>
#include <sysio/net_plugin/peer_scoring.hpp>
#include <sysio/chain/controller.hpp>
#include <sysio/chain/producer_schedule.hpp>
#include <sysio.system/peer_keys_constants.hpp>

#include <boost/unordered/unordered_flat_set.hpp>
#include <boost/algorithm/string.hpp>
#include <boost/range/adaptor/transformed.hpp>

namespace sysio::auto_bp_peering {

///
/// This file implements the functionality for block producers automatically establishing p2p connections to other bps.
///

template <typename Derived, typename Connection>
class bp_connection_manager {
#ifdef BOOST_TEST
 public:
#endif

   static constexpr size_t           max_bp_gossip_peers_per_producer = 8;
   static constexpr size_t           max_bp_gossip_peers =
      sysiosystem::peer_key_list::max_producers * max_bp_gossip_peers_per_producer;
   static constexpr fc::microseconds bp_gossip_peer_expiration = fc::hours(1);
   static constexpr fc::microseconds my_bp_gossip_peer_expiration = fc::minutes(30); // resend my bp_peer info every 30 minutes
   static constexpr fc::microseconds bp_gossip_peer_expiration_variance = bp_gossip_peer_expiration + fc::minutes(15);

   using address_set_t = boost::unordered_flat_set<std::string>;

   gossip_bp_index_t      gossip_bps;
   /// on-chain peer key each p2p-bp-gossip-endpoint account was last signed for with
   std::unordered_map<account_name, public_key_type>  last_signed_keys GUARDED_BY(gossip_bps.mtx);

   struct bp_gossip_endpoint_t {
      std::string server_endpoint;      // externally known inbound endpoint host:port
      std::string outbound_ip_address;  // externally known outbound IP address

      auto operator<=>(const bp_gossip_endpoint_t& rhs) const = default;
      bool operator==(const bp_gossip_endpoint_t& rhs) const = default;
   };

   // the following members are thread-safe, only modified during plugin startup
   struct config_t {
      // p2p-auto-bp-peer
      flat_map<account_name, net_utils::endpoint>   auto_bp_addresses;      // --p2p-auto-bp-peer account->endpoint
      flat_map<net_utils::endpoint, account_name>   auto_bp_accounts;       // --p2p-auto-bp-peer endpoint->account
      // --p2p-auto-bp-peer hosts that are IP addresses, in net_utils::to_mapped_v6 form
      flat_set<boost::asio::ip::address_v6>         auto_bp_ip_addresses;
      // p2p-bp-gossip-endpoint, producer account -> [inbound_endpoint,outbound_ip_address] for bp gossip
      std::unordered_map<account_name, std::vector<bp_gossip_endpoint_t>>  my_bp_gossip_accounts;
   } config; // thread safe only because modified at plugin startup currently

   // the following members are only accessed from main thread
   uint32_t               pending_schedule_version = 0;
   uint32_t               active_schedule_version  = 0;

   // when leaving bp gossip group, set to false to prevent reconnecting
   std::atomic<bool>      connect_bp_gossip_peers = true;

   fc::mutex                     mtx;
   gossip_buffer_initial_factory initial_gossip_msg_factory GUARDED_BY(mtx);
   /// take_initial_gossip_announcement() has returned true
   bool                          initial_gossip_msg_announced GUARDED_BY(mtx) = false;
   name_set_t                    pending_bps GUARDED_BY(mtx); // written on main thread, read by gossip_bp_addresses_to_drop() on net threads
   name_set_t                    active_bps GUARDED_BY(mtx);
   name_set_t                    active_schedule GUARDED_BY(mtx);

   /// serializes update_bp_producer_peers(), locked before mtx and gossip_bps.mtx
   fc::mutex                     bp_update_mtx;

   fc::mutex                     client_admission_mtx; // serializes admit_client() and set_bp_connection()
   /// connection ids of the clients admit_client() admitted; each count forgets those that are no longer clients
   boost::unordered_flat_set<connection_id_t> admitted_client_ids GUARDED_BY(client_admission_mtx);

   Derived*       self() { return static_cast<Derived*>(this); }
   const Derived* self() const { return static_cast<const Derived*>(this); }

   template <template <typename...> typename Container, typename... Rest>
   requires std::is_same_v<typename Container<account_name, Rest...>::value_type, account_name>
   static std::string to_string(const Container<account_name, Rest...>& peers) {
      return boost::algorithm::join(peers | boost::adaptors::transformed([](auto& p) { return p.to_string(); }), ",");
   }
   template <template <typename...> typename Container, typename... Rest>
   requires std::is_same_v<typename Container<std::string, Rest...>::value_type, std::string>
   static std::string to_string(const Container<std::string, Rest...>& peers) {
      return boost::algorithm::join(peers, ",");
   }

   // Only called from main thread
   name_set_t active_bp_accounts(const std::vector<chain::producer_authority>& schedule) const {
      fc::lock_guard g(gossip_bps.mtx);
      const auto& prod_idx = gossip_bps.index.get<by_producer>();
      name_set_t result;
      for (const auto& auth : schedule) {
         if (config.auto_bp_addresses.contains(auth.producer_name) || prod_idx.contains(auth.producer_name))
            result.insert(auth.producer_name);
      }
      return result;
   }

   // called from net threads
   name_set_t active_bp_accounts(const name_set_t& active_schedule) const REQUIRES(mtx) {
      fc::lock_guard g(gossip_bps.mtx);
      const auto& prod_idx = gossip_bps.index.get<by_producer>();
      name_set_t result;
      for (const auto& a : active_schedule) {
         if (config.auto_bp_addresses.contains(a) || prod_idx.contains(a))
            result.insert(a);
      }
      return result;
   }

   void set_active_schedule(const std::vector<chain::producer_authority>& schedule) REQUIRES(mtx) {
      active_schedule.clear();
      for (const auto& auth : schedule)
         active_schedule.insert(auth.producer_name);
   }

   // for testing
   name_set_t get_active_bps() {
      fc::lock_guard g(mtx);
      return active_bps;
   }
   // for testing
   void set_active_bps(name_set_t bps) {
      fc::lock_guard g(mtx);
      active_bps = std::move(bps);
   }
   // for testing
   name_set_t get_pending_bps() {
      fc::lock_guard g(mtx);
      return pending_bps;
   }
   // for testing
   void set_pending_bps(name_set_t bps) {
      fc::lock_guard g(mtx);
      pending_bps = std::move(bps);
   }

public:
   /// Most bp gossip messages a connection may send at once: a peer sends one for each change of its entries, as when
   /// the gossiping producers all sign theirs anew
   static constexpr uint32_t bp_gossip_msg_burst = 64;
   /// Time for one more bp gossip message to be allowed from a connection
   static constexpr std::chrono::steady_clock::duration bp_gossip_msg_refill_interval = std::chrono::seconds(5);

   // the following accessors are thread-safe
   // return true if bp gossip enabled (node has a configured producer peer account)
   bool bp_gossip_enabled() const { return !config.my_bp_gossip_accounts.empty(); }
   // return true if auto bp peering of manually configured bp peers is configured or if bp gossip enabled
   bool auto_bp_peering_enabled() const { return !config.auto_bp_addresses.empty() || bp_gossip_enabled(); }
   name_set_t my_bp_gossip_accounts() const {
      name_set_t result;
      for (const auto& a : config.my_bp_gossip_accounts)
         result.insert(a.first);
      return result;
   }
   bool bp_gossip_initialized() { return !!get_gossip_bp_initial_send_buffer(); }

   /// Thread safe
   /// @return true for the first call made once this node has an initial message, which is then to go to every session
   ///         ready for it: those sessions handshook while there was none to send
   bool take_initial_gossip_announcement() {
      fc::lock_guard g(mtx);
      return initial_gossip_msg_factory.get_initial_send_buffer() && !std::exchange(initial_gossip_msg_announced, true);
   }

   // Only called at plugin startup.
   // set manually configured [producer_account,endpoint] to use as proposer schedule changes.
   // These are not gossiped.
   void set_configured_bp_peers(const std::vector<std::string>& peers_with_producers, const std::vector<std::string>& peers) {
      assert(!peers_with_producers.empty());
      for (const auto& entry : peers_with_producers) {
         std::string aname;
         try {
            auto comma_pos = entry.find(',');
            SYS_ASSERT(comma_pos != std::string::npos, chain::plugin_config_exception,
                       "p2p-auto-bp-peer {} must consist of an account name and server address separated by a comma", entry);
            auto addr = entry.substr(comma_pos + 1);
            aname = entry.substr(0, comma_pos);
            account_name account(aname);
            const auto& [host, port, type] = net_utils::split_host_port_type(addr);
            SYS_ASSERT( !host.empty() && !port.empty(), chain::plugin_config_exception,
                        "Invalid p2p-auto-bp-peer {}, syntax host:port:[trx|blk]", addr);
            net_utils::endpoint e{host, port};
            SYS_ASSERT(std::find(peers.begin(), peers.end(), addr) == peers.end(), chain::plugin_config_exception,
                       "\"{}\" should only appear in either p2p-peer-address or p2p-auto-bp-peer option, not both.", addr);
            fc_dlog(p2p_log, "Setting p2p-auto-bp-peer {} -> {}", account, addr);
            if (const auto address = net_utils::parse_mapped_v6(e.host))
               config.auto_bp_ip_addresses.insert(*address);
            config.auto_bp_accounts[e]        = account;
            config.auto_bp_addresses[account] = std::move(e);
         } catch (chain::name_type_exception&) {
            SYS_ASSERT(false, chain::plugin_config_exception,
                       "The account {} supplied by --p2p-auto-bp-peer option is invalid", aname);
         }
      }
   }

   // Only called at plugin startup
   // The configured p2p-bp-gossip-endpoint [producer_account,inbound_server_endpoint,outbound_ip_address] for bp gossip
   void set_bp_producer_peers(const std::vector<std::string>& bp_gossip_endpoints) {
      assert(!bp_gossip_endpoints.empty());
      for (const auto& entry : bp_gossip_endpoints) {
         std::string aname;
         try {
            auto comma_pos = entry.find(',');
            SYS_ASSERT(comma_pos != std::string::npos, chain::plugin_config_exception,
                       "p2p-bp-gossip-endpoint {} must consist of bp-account-name,inbound-server-endpoint,outbound-ip-address separated by commas", entry);
            aname = entry.substr(0, comma_pos);
            account_name account(aname);
            auto rest = entry.substr(comma_pos + 1);
            comma_pos = rest.find(',');
            SYS_ASSERT(comma_pos != std::string::npos, chain::plugin_config_exception,
                       "p2p-bp-gossip-endpoint {} must consist of bp-account-name,inbound-server-endpoint,outbound-ip-address separated by commas, second comma is missing", entry);
            auto inbound_server_endpoint = rest.substr(0, comma_pos);
            boost::trim(inbound_server_endpoint);
            const auto& [host, port, type] = net_utils::split_host_port_type(inbound_server_endpoint);
            SYS_ASSERT( !host.empty() && !port.empty() && type.empty(), chain::plugin_config_exception,
                        "Invalid p2p-bp-gossip-endpoint inbound server endpoint {}, syntax host:port", inbound_server_endpoint);
            auto outbound_ip_address = rest.substr(comma_pos + 1);
            boost::trim(outbound_ip_address);
            SYS_ASSERT( outbound_ip_address.length() <= net_utils::max_p2p_address_length, chain::plugin_config_exception,
                        "p2p-bp-gossip-endpoint outbound-ip-address {} too long, must be less than {}",
                        outbound_ip_address, net_utils::max_p2p_address_length );
            SYS_ASSERT( net_utils::parse_mapped_v6(outbound_ip_address), chain::plugin_config_exception,
                        "Invalid p2p-bp-gossip-endpoint outbound ip address {}, syntax ip-address", outbound_ip_address);

            fc_dlog(p2p_log, "Setting p2p-bp-gossip-endpoint {} -> {},{}", account, inbound_server_endpoint, outbound_ip_address);
            SYS_ASSERT(std::ranges::find_if(config.my_bp_gossip_accounts[account],
                                            [&](const auto& e) { return e.outbound_ip_address == outbound_ip_address; }) == config.my_bp_gossip_accounts[account].end(),
                       chain::plugin_config_exception, "Duplicate p2p-bp-gossip-endpoint for: {}, outbound ip address: {}",
                       account, outbound_ip_address);
            config.my_bp_gossip_accounts[account].emplace_back(inbound_server_endpoint, outbound_ip_address);
            SYS_ASSERT(config.my_bp_gossip_accounts[account].size() <= max_bp_gossip_peers_per_producer, chain::plugin_config_exception,
                       "Too many p2p-bp-gossip-endpoint for {}, max {}", account, max_bp_gossip_peers_per_producer);
         } catch (chain::name_type_exception&) {
            SYS_ASSERT(false, chain::plugin_config_exception,
                       "The account {} supplied by --p2p-bp-gossip-endpoint option is invalid", aname);
         }
      }
   }

   /// @return the on-chain peer key of account when it is a K1 key, as peers accept only K1 signatures
   std::optional<public_key_type> on_chain_peer_key(account_name account) const {
      const std::optional<peer_info_t> peer_info = self()->chain_plug->chain().get_peer_info(account);
      if (peer_info && peer_info->key && peer_info->key->contains<fc::ecc::public_key_shim>())
         return peer_info->key;
      return std::nullopt;
   }

   // thread-safe
   /// Sign the initial message and the entries of accounts anew. An account that cannot be signed for is left as it is,
   /// and the others are still updated.
   /// @param accounts the p2p-bp-gossip-endpoint accounts to update
   /// @return true when an entry was stored
   bool update_bp_producer_peers(const name_set_t& accounts) {
      assert(!config.my_bp_gossip_accounts.empty());
      // a signature provider can be slow, so neither mtx nor gossip_bps.mtx is held while signing
      fc::lock_guard gu(bp_update_mtx);
      bool changed = false;
      // normally only one bp peer account except in testing scenarios or test chains
      block_timestamp_type expire = self()->head_block_time.load() + bp_gossip_peer_expiration;
      fc_dlog(p2p_log, "Updating BP gossip_bp_peers_message with expiration {}", expire);
      for (const auto& my_bp_account : config.my_bp_gossip_accounts) { // my_bp_gossip_accounts not modified after plugin startup
         const auto& bp_account = my_bp_account.first;
         if (!accounts.contains(bp_account))
            continue;
         const std::optional<public_key_type> key = on_chain_peer_key(bp_account);
         if (!key) {
            connect_bp_gossip_peers = false;
            fc_wlog(p2p_log, "On-chain K1 peer-key not found for configured BP {}", bp_account);
            continue;
         }

         // .server_endpoint not set for initial message
         gossip_bp_peers_message::signed_bp_peer signed_empty{{.producer_name = bp_account}};
         bool all_signed = sign_gossip_bp(*key, signed_empty);
         std::vector<gossip_bp_peers_message::signed_bp_peer> peers;
         for (const auto& le : my_bp_account.second) {
            fc_dlog(p2p_log, "Updating BP gossip_bp_peers_message for {} address {}", bp_account, le.server_endpoint);
            gossip_bp_peers_message::signed_bp_peer peer{{.producer_name = bp_account}};
            peer.cached_bp_peer_info.emplace(le.server_endpoint, le.outbound_ip_address, expire);
            peer.bp_peer_info = fc::raw::pack<gossip_bp_peers_message::bp_peer_info_v1>(*peer.cached_bp_peer_info);
            all_signed = all_signed && sign_gossip_bp(*key, peer);
            peers.push_back(std::move(peer));
         }
         if (!all_signed)
            continue;

         {
            // update initial so always an active one
            fc::lock_guard gm(mtx);
            initial_gossip_msg_factory.set_initial_send_buffer(signed_empty);
         }
         fc::lock_guard g(gossip_bps.mtx);
         last_signed_keys[bp_account] = *key;
         auto& prod_idx = gossip_bps.index.get<by_producer>();
         for (const gossip_bp_peers_message::signed_bp_peer& peer : peers) {
            if (store_gossip_bp(prod_idx.find(gossip_bp_key(peer)), peer))
               changed = true;
         }
         // no more endpoints than that are configured, so there is an entry of another one to drop
         while (prod_idx.count(bp_account) > max_bp_gossip_peers_per_producer)
            prod_idx.erase(displaceable_gossip_bp(bp_account));
      }
      return changed;
   }

   /// Sign peer with key, the on-chain peer key of its producer.
   /// @return false, with the error logged, when no signature provider holds key, the provider fails, or the signature
   ///         is not the canonical K1 signature peers require
   bool sign_gossip_bp(const public_key_type& key, gossip_bp_peers_message::signed_bp_peer& peer) const {
      try {
         peer.sig = self()->sign_compact(key, peer.digest(self()->chain_id));
         SYS_ASSERT(peer.sig != signature_type{}, chain::plugin_config_exception,
                    "Unable to sign bp peer {}, private key not found for {}", peer.producer_name, key.to_string({}));
         SYS_ASSERT(is_canonical_gossip_signature(peer.sig), chain::plugin_config_exception,
                    "Signature of bp peer {} by {} is not a canonical K1 signature", peer.producer_name,
                    key.to_string({}));
         return true;
      } catch (const fc::exception& e) {
         fc_elog(p2p_log, "Unable to sign gossip of configured BP {}, error: {}", peer.producer_name,
                 e.to_detail_string());
      } catch (const std::exception& e) {
         fc_elog(p2p_log, "Unable to sign gossip of configured BP {}, error: {}", peer.producer_name, e.what());
      }
      return false;
   }

   /// @return true when sig is a K1 signature in its canonical form, the one signature form bp gossip accepts
   static bool is_canonical_gossip_signature(const signature_type& sig) {
      return sig.contains<fc::ecc::signature_shim>() &&
             fc::ecc::public_key::is_canonical(sig.get<fc::ecc::signature_shim>()._data);
   }

   /// Store peer in gossip_bps: replace the entry held refers to, or insert peer when held is the end of the
   /// by_producer index. A store that would collide with another entry on a unique index leaves every entry as it was.
   /// @return true when peer was stored
   bool store_gossip_bp(gossip_bp_index_t::by_producer_iterator held,
                        const gossip_bp_peers_message::signed_bp_peer& peer) REQUIRES(gossip_bps.mtx) {
      auto& prod_idx = gossip_bps.index.get<by_producer>();
      const bool stored = held == prod_idx.end() ? gossip_bps.index.insert(peer).second : prod_idx.replace(held, peer);
      if (!stored)
         fc_dlog(p2p_msg_log, "bp peer {} {} collides with a held entry, not stored", peer.producer_name,
                 peer.server_endpoint());
      return stored;
   }

   /// @return true when peer is for an endpoint this node is configured with
   bool is_configured_endpoint(const gossip_bp_peers_message::signed_bp_peer& peer) const {
      const auto i = config.my_bp_gossip_accounts.find(peer.producer_name);
      return i != config.my_bp_gossip_accounts.end() &&
             std::ranges::any_of(i->second, [&peer](const bp_gossip_endpoint_t& e) {
                return e.server_endpoint == peer.server_endpoint() &&
                       e.outbound_ip_address == peer.outbound_ip_address();
             });
   }

   /// @return the entry of producer that makes room for another: the earliest-expiring one that is not for an endpoint
   ///         this node is configured with, or the end of the by_producer index when there is none
   gossip_bp_index_t::by_producer_iterator displaceable_gossip_bp(account_name producer) REQUIRES(gossip_bps.mtx) {
      auto& prod_idx = gossip_bps.index.get<by_producer>();
      auto earliest = prod_idx.end();
      const auto r = prod_idx.equal_range(producer);
      for (auto i = r.first; i != r.second; ++i) {
         if (!is_configured_endpoint(*i) && (earliest == prod_idx.end() || i->expiration() < earliest->expiration()))
            earliest = i;
      }
      return earliest;
   }

   /// Evict the entries of gossip_bps that expire at or before now
   void erase_expired_gossip_bps(block_timestamp_type now) REQUIRES(gossip_bps.mtx) {
      auto& idx = gossip_bps.index.get<by_expiry>();
      idx.erase(idx.begin(), idx.upper_bound(now));
   }

   /// @return the host and port of address, without its connection type
   static net_utils::endpoint to_endpoint(const std::string& address) {
      const auto& [host, port, type] = net_utils::split_host_port_type(address);
      return {host, port};
   }

   /// Thread safe
   /// @return the bp connection type of conn by its address, which, unlike the p2p_address of its handshake, the peer
   ///         cannot choose: the address an outbound connection dials, or the source address of an inbound one
   ///   bp_config            - a p2p-auto-bp-peer endpoint, or for an inbound connection the host of one written as an
   ///                          IP address
   ///   bp_gossip_validating - for an inbound connection on a node with bp gossip of its own, the outbound ip address a
   ///                          gossiped bp signed
   ///   non_bp               - any other address; also an unknown or link-local source address, as the connection
   ///                          keeps no scope id to tell one link from another
   auto bp_connection_type_by_address(const Connection& conn) const {
      using bp_connection_type = typename Connection::bp_connection_type;
      if (!auto_bp_peering_enabled())
         return bp_connection_type::non_bp;
      if (!conn.incoming()) {
         return config.auto_bp_accounts.contains(to_endpoint(conn.peer_address())) ? bp_connection_type::bp_config
                                                                                     : bp_connection_type::non_bp;
      }
      const boost::asio::ip::address_v6 address = conn.remote_address();
      if (address.is_unspecified() || address.is_link_local())
         return bp_connection_type::non_bp;
      if (config.auto_bp_ip_addresses.contains(address))
         return bp_connection_type::bp_config;
      if (bp_gossip_enabled() && is_gossip_bp_outbound_address(address))
         return bp_connection_type::bp_gossip_validating;
      return bp_connection_type::non_bp;
   }

   /// Only called from the connection constructor, and from connection strand at the first handshake, before
   /// admit_client(). Give conn, when it is not a bp connection, the type bp_connection_type_by_address() finds, so
   /// that a bp peer neither counts against max_client_count nor is evicted to admit a client.
   void mark_bp_connection(Connection* conn) const {
      if (conn->bp_connection == Connection::bp_connection_type::non_bp)
         conn->bp_connection = bp_connection_type_by_address(*conn);
   }

   /// thread safe
   /// @param address in net_utils::to_mapped_v6 form
   /// @return true if a gossiped bp peer signed address as its outbound ip address
   bool is_gossip_bp_outbound_address(const boost::asio::ip::address_v6& address) const {
      fc::lock_guard g(gossip_bps.mtx);
      return std::any_of(gossip_bps.index.begin(), gossip_bps.index.end(),
                         [&address](const gossip_bp_peers_message::signed_bp_peer& peer) {
                            return net_utils::parse_mapped_v6(peer.outbound_ip_address()) == address;
                         });
   }

   /// Thread safe
   /// @return true for a connection that counts against max_client_count once admitted: an inbound non-bp connection
   ///         that has sent its first handshake, is not closing, and has not queued a go-away this session
   template <typename Conn>
   static bool client_connection(Conn&& conn) {
      return conn->bp_connection == Connection::bp_connection_type::non_bp && !conn->closed() &&
             !conn->go_away_queued && conn->incoming_and_handshake_received();
   }

   send_buffer_type get_gossip_bp_initial_send_buffer() {
      fc::lock_guard g(mtx);
      return initial_gossip_msg_factory.get_initial_send_buffer();
   }

   /// @return the message of every held entry, null when there is none
   const send_buffer_type& get_gossip_bp_send_buffer(gossip_buffer_factory& factory) {
      return factory.get_send_buffer(gossip_bps);
   }

   /// Only called from connection strand, at new_connection's first handshake.
   /// @return true when max_client_count applies to new_connection there: auto bp peering is enabled, there is a
   ///         limit, and new_connection is a client
   bool client_limit_applies(const std::shared_ptr<Connection>& new_connection) const {
      return auto_bp_peering_enabled() && self()->connections.get_max_client_count() != 0 &&
             client_connection(new_connection);
   }

   /// @return the clients admit_client() admitted that are still clients; admitted_client_ids forgets the others
   std::vector<std::shared_ptr<Connection>> established_clients() REQUIRES(client_admission_mtx) {
      std::vector<std::shared_ptr<Connection>> connections;
      self()->connections.for_each_connection([&connections](const std::shared_ptr<Connection>& conn) {
         connections.push_back(conn);
         return true;
      });
      std::vector<std::shared_ptr<Connection>> clients;
      boost::unordered_flat_set<connection_id_t> client_ids;
      for (const std::shared_ptr<Connection>& conn : connections) {
         if (admitted_client_ids.contains(conn->connection_id) && client_connection(conn)) {
            clients.push_back(conn);
            client_ids.insert(conn->connection_id);
         }
      }
      admitted_client_ids = std::move(client_ids);
      return clients;
   }

   std::size_t num_established_clients() REQUIRES(client_admission_mtx) {
      return established_clients().size();
   }

   /// Only called from connection strand, at new_connection's first handshake, before it is admitted
   /// @return true when new_connection is a client and the admitted clients already fill max_client_count
   bool exceeding_connection_limit(const std::shared_ptr<Connection>& new_connection) REQUIRES(client_admission_mtx) {
      return client_limit_applies(new_connection) &&
             num_established_clients() >= self()->connections.get_max_client_count();
   }

   /// Only called from connection strand, when new_connection exceeds the client limit.
   /// @return the established client connection to evict to admit new_connection, chosen by
   ///         peer_scoring::select_eviction_victim; never new_connection, a bp connection, or one already closing.
   ///         Null when new_connection is to be refused instead.
   std::shared_ptr<Connection> select_client_to_evict(const std::shared_ptr<Connection>& new_connection)
      REQUIRES(client_admission_mtx) {
      const std::vector<std::shared_ptr<Connection>> clients = established_clients();
      return peer_scoring::select_eviction_victim<std::shared_ptr<Connection>>(
         self()->connections, [&clients, &new_connection](const std::shared_ptr<Connection>& conn) {
            return conn != new_connection && std::ranges::find(clients, conn) != clients.end();
         });
   }

   /// Only called from connection strand, at the first handshake of new_connection.
   /// Enforce max_client_count: over the limit, evict the client select_client_to_evict chooses, or else refuse
   /// new_connection. Admissions run one at a time, and a victim is closing before the next one counts, so a burst
   /// never admits more than max_client_count. The limit is approximate the other way: a client leaving as the count
   /// is taken can still count, so a newcomer may be refused although a place is freeing.
   /// @return false when new_connection was refused
   bool admit_client(const std::shared_ptr<Connection>& new_connection) {
      if (!client_limit_applies(new_connection))
         return true;
      fc::lock_guard g(client_admission_mtx);
      if (exceeding_connection_limit(new_connection)) {
         const uint32_t max_clients = self()->connections.get_max_client_count();
         const std::shared_ptr<Connection> victim = select_client_to_evict(new_connection);
         if (!victim) {
            fc_dlog(p2p_conn_log, "max_client_count {} exceeded, no evictable peer, closing connection {}",
                    max_clients, new_connection->connection_id);
            new_connection->close(false);
            return false;
         }
         fc_ilog(p2p_conn_log, "max_client_count {} exceeded, evicting low-score peer {} (score {}) for connection {}",
                 max_clients, victim->connection_id, victim->get_peer_score(), new_connection->connection_id);
         victim->close();
      }
      admitted_client_ids.insert(new_connection->connection_id);
      return true;
   }

   /// Only called from connection strand. Make conn a bp connection of type under the admission mutex, so that
   /// admit_client() never chooses a client and closes it after it has become a bp.
   template <typename BpConnectionType> // Connection::bp_connection_type; Connection is incomplete here
   void set_bp_connection(Connection* conn, BpConnectionType type) {
      fc::lock_guard g(client_admission_mtx);
      conn->bp_connection = type;
   }

   /// Only called from connection strand, when conn has sent a valid bp gossip message.
   /// Make conn a bp_gossip connection, to which this node sends its bp gossip. An outbound connection, which never
   /// counts against max_client_count, always becomes one. An inbound connection does only when its address ties it to
   /// a bp: it is a bp connection already, or bp_connection_type_by_address() now finds its source address, which the
   /// message may have just added to gossip_bps. The message alone never does: its entries are signed by their
   /// producers, not by the peer that sends them.
   void mark_gossip_bp_connection(Connection* conn) {
      using bp_connection_type = typename Connection::bp_connection_type;
      const bp_connection_type type = conn->bp_connection;
      if (type == bp_connection_type::bp_gossip ||
          (conn->incoming() && type == bp_connection_type::non_bp &&
           bp_connection_type_by_address(*conn) == bp_connection_type::non_bp))
         return;
      fc_dlog(p2p_msg_log, "connection {} is a bp gossip connection", conn->connection_id);
      set_bp_connection(conn, bp_connection_type::bp_gossip);
   }

   /// What the connection does with a bp gossip message, as on_gossip_bp_peers_message() decides
   enum class gossip_bp_reply {
      none,       ///< nothing more
      over_limit, ///< the message is over the connection's rate limit and dropped: lower the peer's score
      dropped,    ///< nothing more: this node's bp gossip is not initialized
      deferred,   ///< nothing more: not initialized, and the message is kept for on_deferred_gossip_bp_peers_message()
      close,      ///< the message is invalid: turn the connection away
      send_all,   ///< an initial message on a bp_gossip connection: send the sender this node's entries
      broadcast   ///< the entries held changed: connect to the active bps and send the change to the bp peers
   };

   /// Only called from connection strand.
   /// @return true when conn can be sent this node's initial message: its session is established, is not being turned
   ///         away and, where peers must authenticate, a dialer has. A session that is not ready is sent it as it
   ///         becomes so.
   static bool ready_for_initial_gossip(const Connection& conn) {
      return !conn.closed() && !conn.go_away_queued && conn.peer_session_established &&
             (!conn.incoming() || conn.peer_authenticated);
   }

   /// Only called from connection strand, for a bp gossip message received from conn at now, on a node with bp gossip
   /// of its own. Charge msg to conn's rate limit, then handle_gossip_bp_peers_message().
   gossip_bp_reply on_gossip_bp_peers_message(Connection* conn, gossip_bp_peers_message& msg,
                                              message_rate_limiter::clock::time_point now) {
      if (!conn->bp_gossip_rate_limiter.try_consume(now))
         return gossip_bp_reply::over_limit;
      return handle_gossip_bp_peers_message(conn, msg);
   }

   /// Only called from connection strand. Handle the message conn deferred, if any, which was charged to its rate limit
   /// as it was received.
   gossip_bp_reply on_deferred_gossip_bp_peers_message(Connection* conn) {
      std::optional<gossip_bp_peers_message> msg = std::exchange(conn->deferred_initial_gossip, std::nullopt);
      return msg ? handle_gossip_bp_peers_message(conn, *msg) : gossip_bp_reply::none;
   }

   /// Only called from connection strand. Before this node's bp gossip is initialized msg is dropped, except the
   /// initial message of a peer this node dialed, the last of which conn keeps: the peer may recognize this node only
   /// by the entries sent in answer to it. Otherwise validate msg, merge its entries unless it is an initial message,
   /// then mark_gossip_bp_connection(). An initial message is answered with this node's entries only on a bp_gossip
   /// connection.
   gossip_bp_reply handle_gossip_bp_peers_message(Connection* conn, gossip_bp_peers_message& msg) {
      const bool initial_msg = msg.peers.size() == 1 && msg.peers[0].bp_peer_info.empty();
      if (!bp_gossip_initialized()) {
         if (!initial_msg || conn->incoming())
            return gossip_bp_reply::dropped;
         conn->deferred_initial_gossip = std::move(msg);
         return gossip_bp_reply::deferred;
      }
      if (!validate_gossip_bp_peers_message(msg))
         return gossip_bp_reply::close;
      if (msg.peers.empty())
         return gossip_bp_reply::none; // no current top producers in msg
      const bool changed = !initial_msg && update_gossip_bps(msg);
      mark_gossip_bp_connection(conn); // after the merge, which may have added conn's address
      if (initial_msg)
         return conn->bp_connection == Connection::bp_connection_type::bp_gossip ? gossip_bp_reply::send_all
                                                                                 : gossip_bp_reply::none;
      return changed ? gossip_bp_reply::broadcast : gossip_bp_reply::none;
   }

   // thread safe
   /// Validate msg, and remove from it the entries this node does not take. Every entry is checked, whether or not
   /// gossip_bps holds it: an entry expiring at or before the head block time or no earlier than
   /// bp_gossip_peer_expiration_variance after it (except in an initial message, which has no expiration), or whose
   /// signature does not recover the on-chain peer key of its producer, is removed.
   /// @return false when msg is invalid: it has no entry or more than max_bp_gossip_peers, an entry is malformed, the
   ///         entries are not in strictly increasing gossip_bp_key() order, a producer has more than
   ///         max_bp_gossip_peers_per_producer of them, or a signature is not a canonical K1 signature or recovers no
   ///         key
   bool validate_gossip_bp_peers_message( gossip_bp_peers_message& msg ) {
      if (msg.peers.empty() || msg.peers.size() > max_bp_gossip_peers)
         return false;
      // initial case, no server_addresses to validate
      bool initial_msg = msg.peers.size() == 1 && msg.peers[0].bp_peer_info.empty();
      if (!initial_msg) {
         // validate structure and data of msg
         auto valid_endpoint = [](const std::string& addr) -> bool {
            const auto& [host, port, type] = net_utils::split_host_port_type(addr);
            return !host.empty() && !port.empty() && type.empty();
         };
         try {
            const gossip_bp_peers_message::signed_bp_peer* prev = nullptr;
            size_t num_per_producer = 0;
            for (auto& peer : msg.peers) {
               if (peer.producer_name.empty())
                  return false; // invalid bp_peer data
               assert(!peer.cached_bp_peer_info);
               peer.cached_bp_peer_info = fc::raw::unpack<gossip_bp_peers_message::bp_peer_info_v1>(peer.bp_peer_info);
               if (!valid_endpoint(peer.server_endpoint()))
                  return false; // invalid address
               if (prev != nullptr && !(gossip_bp_key(*prev) < gossip_bp_key(peer)))
                  return false; // required to be sorted by key, so no key appears twice
               const bool same_producer = prev != nullptr && prev->producer_name == peer.producer_name;
               num_per_producer = same_producer ? num_per_producer + 1 : 1;
               if (num_per_producer > max_bp_gossip_peers_per_producer)
                  return false; // more than allowed per producer
               prev = &peer;
            }
         } catch ( fc::exception& e ) {
            fc_dlog(p2p_msg_log, "Exception unpacking gossip_bp_peers_message::signed_bp_peer, error: {}", e.to_detail_string());
            return false;
         }
      }

      // checked before any key is recovered
      if (!std::ranges::all_of(msg.peers, [](const gossip_bp_peers_message::signed_bp_peer& peer) {
             return is_canonical_gossip_signature(peer.sig);
          })) {
         fc_dlog(p2p_msg_log, "gossip_bp_peers_message signature is not a canonical K1 signature");
         return false;
      }

      bool invalid_message = false;
      auto is_peer_key_valid = [&](const gossip_bp_peers_message::signed_bp_peer& peer) -> bool {
         try {
            std::optional<peer_info_t> peer_info = self()->chain_plug->chain().get_peer_info(peer.producer_name);
            if (peer_info && peer_info->key) {
               public_key_type pk = public_key_type::recover(peer.sig, peer.digest(self()->chain_id));
               if (pk != *peer_info->key) {
                  fc_dlog(p2p_msg_log, "Recovered peer key did not match on-chain {}, recovered: {} != expected: {}",
                          peer.producer_name, fc::json::to_log_string(pk), fc::json::to_log_string(*peer_info->key));
                  return false;
               }
            } else { // unknown key
               // ok, might have just been deleted or dropped out of top ranking
               fc_dlog(p2p_msg_log, "Failed to find peer key {}", peer.producer_name);
               return false;
            }
         } catch (fc::exception& e) {
            fc_dlog(p2p_msg_log, "Exception recovering peer key {}, error: {}", peer.producer_name, e.to_detail_string());
            invalid_message = true;
            return false; // invalid key
         }
         return true;
      };

      const auto head_block_time = self()->head_block_time.load();
      const block_timestamp_type latest_acceptable_expiration_time = head_block_time + bp_gossip_peer_expiration_variance;
      auto is_expiration_valid = [&](const gossip_bp_peers_message::signed_bp_peer& peer) -> bool {
         if (initial_msg)
            return true; // initial message has no expiration
         return peer.expiration() > head_block_time && peer.expiration() < latest_acceptable_expiration_time;
      };

      // peer key may have changed or been removed on-chain, do not consider that a fatal error, just remove it
      // may be expired, do not consider that fatal, just remove it
      std::erase_if(msg.peers, [&](const gossip_bp_peers_message::signed_bp_peer& peer) {
         // the expiration first, as it recovers no key; nothing more to check once the message is invalid
         return !invalid_message && (!is_expiration_valid(peer) || !is_peer_key_valid(peer));
      });

      return !invalid_message; // empty is checked by caller
   }

   // thread-safe
   /// Merge the entries of msg, which validate_gossip_bp_peers_message() kept, into gossip_bps, once the held entries
   /// that have expired are evicted. An entry replaces the held entry of its gossip_bp_key() only when it expires
   /// later, so an entry that differs only in its signature changes nothing. A producer holds at most
   /// max_bp_gossip_peers_per_producer entries: an entry of a new key displaces its earliest-expiring entry when it
   /// expires later than that one, and is not stored otherwise. An entry for an endpoint this node is configured with
   /// is never displaced.
   /// @return true when an entry was stored
   bool update_gossip_bps(const gossip_bp_peers_message& msg) {
      // providing us with full set
      const block_timestamp_type head_block_time = self()->head_block_time.load();
      fc::lock_guard g(gossip_bps.mtx);
      erase_expired_gossip_bps(head_block_time);
      auto& idx = gossip_bps.index.get<by_producer>();
      bool changed = false;
      for (const auto& peer : msg.peers) {
         assert(peer.cached_bp_peer_info); // unpacked in validate_gossip_bp_peers_message()
         if (peer.expiration() <= head_block_time)
            continue; // expired since it was validated
         if (auto i = idx.find(gossip_bp_key(peer)); i != idx.end()) {
            if (peer.expiration() > i->expiration() && store_gossip_bp(i, peer))
               changed = true;
            continue;
         }
         auto displaced = idx.end();
         if (idx.count(peer.producer_name) >= max_bp_gossip_peers_per_producer) {
            displaced = displaceable_gossip_bp(peer.producer_name);
            if (displaced == idx.end() || peer.expiration() <= displaced->expiration())
               continue; // expires no later than every entry it could displace
         }
         if (store_gossip_bp(idx.end(), peer)) {
            if (displaced != idx.end())
               idx.erase(displaced);
            changed = true;
         }
      }
      return changed;
   }

   // thread-safe
   /// Evict the entries that have expired.
   /// @return my bp accounts to sign for: those with an on-chain peer key that were last signed for with another key,
   ///         or have a configured endpoint whose entry is missing or will expire "soon"
   name_set_t expire_gossip_bp_peers() {
      if (!bp_gossip_enabled())
         return {};

      const fc::time_point head_block_time = self()->head_block_time.load();

      fc::lock_guard g(gossip_bps.mtx);
      erase_expired_gossip_bps(head_block_time);
      const auto& idx = gossip_bps.index.get<by_producer>();
      const block_timestamp_type soon = head_block_time + my_bp_gossip_peer_expiration;
      name_set_t due_accounts;
      for (const auto& my_bp_account : config.my_bp_gossip_accounts) {
         const account_name& account = my_bp_account.first;
         const std::optional<public_key_type> key = on_chain_peer_key(account);
         if (!key)
            continue;
         const auto last_signed = last_signed_keys.find(account);
         if (last_signed == last_signed_keys.end() || last_signed->second != *key ||
             std::ranges::any_of(my_bp_account.second, [&](const bp_gossip_endpoint_t& e) {
                const auto i = idx.find(gossip_bp_key_t(account, e.server_endpoint, e.outbound_ip_address));
                return i == idx.end() || i->expiration() <= soon;
             })) {
            due_accounts.insert(account);
         }
      }
      return due_accounts;
   }

   // desc is a log label; pass nullptr to skip the per-address logging (periodic callers)
   address_set_t find_gossip_bp_addresses(const name_set_t& accounts, const char* desc) const {
      address_set_t addresses;
      fc::lock_guard g(gossip_bps.mtx);
      const auto& prod_idx = gossip_bps.index.get<by_producer>();
      for (const auto& account : accounts) {
         if (auto i = config.auto_bp_addresses.find(account); i != config.auto_bp_addresses.end()) {
            if (desc)
               fc_dlog(p2p_conn_log, "{} manual bp peer {}", desc, i->second.address());
            addresses.insert(i->second.address());
         }
         auto r = prod_idx.equal_range(account);
         for (auto i = r.first; i != r.second; ++i) {
            if (desc)
               fc_dlog(p2p_conn_log, "{} gossip bp peer {}", desc, i->server_endpoint());
            addresses.insert(i->server_endpoint());
         }
      }
      return addresses;
   }

   // desc is a log label; pass nullptr to skip the per-address logging (periodic callers)
   address_set_t all_gossip_bp_addresses(const char* desc) const {
      address_set_t addresses;
      fc::lock_guard g(gossip_bps.mtx);
      const auto& prod_idx = gossip_bps.index.get<by_producer>();
      for (auto& i : prod_idx) {
         if (desc)
            fc_dlog(p2p_conn_log, "{} gossip bp peer {}", desc, i.server_endpoint());
         addresses.insert(i.server_endpoint());
      }
      return addresses;
   }

   // thread-safe
   // The gossip + configured bp peer addresses whose producers are no longer within scheduling
   // proximity (neither in the active nor in the pending schedule) — or every known bp peer
   // address when this node has left the bp gossip group. The connection monitor prunes
   // outbound connections to these addresses (see connections_manager::connection_monitor);
   // supplied peers (p2p-peer-address / API connect) are exempted there. Reconciling via the
   // periodic monitor instead of a one-shot disconnect on the schedule-change edge means a
   // concurrent connect_to_active_bp_peers() working from a pre-change address snapshot can at
   // worst resurrect a connection until the next monitor pass, not permanently.
   // Kept by schedule, not by active_bps, which connect_to_active_bp_peers() derives from it later.
   // Empty when auto bp peering is not enabled, so non-participating nodes pay no cost.
   address_set_t gossip_bp_addresses_to_drop() {
      if (!auto_bp_peering_enabled())
         return {};

      name_set_t keep_accounts;
      if (connect_bp_gossip_peers) {
         fc::lock_guard g(mtx);
         keep_accounts = active_schedule;
         keep_accounts.insert(pending_bps.begin(), pending_bps.end());
      } // else: dropped out of the bp gossip group, no bp peer connection is kept

      address_set_t drop = all_gossip_bp_addresses(nullptr);
      for (const auto& [account, e] : config.auto_bp_addresses)
         drop.insert(e.address());
      for (const auto& add : find_gossip_bp_addresses(keep_accounts, nullptr))
         drop.erase(add);
      return drop;
   }

   // thread-safe
   void connect_to_active_bp_peers() {
      if (!connect_bp_gossip_peers) {
         fc_dlog(p2p_conn_log, "Not in active bp gossip group, not connecting to any bp peers");
         return;
      }

      // do not hold mutexes when calling resolve_and_connect which acquires connections mutex since other threads
      // can be holding connections mutex when trying to acquire these mutexes
      address_set_t addresses;
      {
         fc::lock_guard gm(mtx);
         active_bps = active_bp_accounts(active_schedule);
         fc_dlog(p2p_conn_log, "active_bps: {}", to_string(active_bps));

         addresses = find_gossip_bp_addresses(active_bps, "connect");
         fc_dlog(p2p_conn_log, "active addresses: {}", to_string(addresses));
      }

      for (const auto& add : addresses) {
         self()->connections.resolve_and_connect(add, self()->get_first_p2p_address());
      }
   }

   // Only called from main thread
   void on_pending_schedule(const chain::producer_authority_schedule& schedule) {
      if (auto_bp_peering_enabled() && !self()->is_lib_catchup()) {
         if (schedule.producers.size()) {
            if (pending_schedule_version != schedule.version) {
               /// establish connection to our configured BPs, resolve_and_connect ignored if already connected

               fc_dlog(p2p_conn_log, "pending producer schedule switches from version {} to {}",
                  pending_schedule_version, schedule.version);

               auto pending_connections = active_bp_accounts(schedule.producers);

               fc_dlog(p2p_conn_log, "pending_connections: {}", to_string(pending_connections));

               if (!pending_connections.empty()) {
                  connect_bp_gossip_peers = true;
               }

               // do not hold mutexes when calling resolve_and_connect which acquires connections mutex since other threads
               // can be holding connections mutex when trying to acquire these mutexes
               address_set_t addresses = find_gossip_bp_addresses(pending_connections, "connect");

               // publish the new pending set BEFORE dialing: a concurrent connection_monitor pass
               // must see these producers in its keep set, otherwise it can prune the
               // just-established pending-only connections as out-of-schedule — and with
               // pending_schedule_version advanced below they would not be redialed until the
               // schedule activates
               {
                  fc::lock_guard g(mtx);
                  pending_bps = std::move(pending_connections);
               }

               for (const auto& add : addresses) {
                  self()->connections.resolve_and_connect(add, self()->get_first_p2p_address());
               }

               pending_schedule_version = schedule.version;
            }
         } else {
            fc_dlog(p2p_conn_log, "pending producer schedule version {} is being cleared", schedule.version);
            fc::lock_guard g(mtx);
            pending_bps.clear();
         }
      }
   }

   // Only called from main thread
   void on_active_schedule(const chain::producer_authority_schedule& schedule) {
      if (auto_bp_peering_enabled() && active_schedule_version != schedule.version && !self()->is_lib_catchup()) {
         /// BP connections which are no longer within our scheduling proximity are pruned by the
         /// connection monitor via gossip_bp_addresses_to_drop(). Pruning is deliberately NOT a
         /// one-shot disconnect on the schedule-change edge: connect_to_active_bp_peers() runs
         /// concurrently on net threads from address snapshots computed against the previous
         /// schedule, and a disconnect sweep here races those snapshots — the sweep erases the
         /// connections and the stale snapshots immediately re-establish them, after which
         /// nothing would ever disconnect them again.
         fc_dlog(p2p_conn_log, "active producer schedule switches from version {} to {}",
                 active_schedule_version, schedule.version);

         fc::unique_lock gm(mtx);
         auto old_bps = std::move(active_bps);

         set_active_schedule(schedule.producers);
         if (active_schedule_version == 0) { // first call since node was launched, connect to active
            gm.unlock();
            connect_to_active_bp_peers();
            gm.lock();
         }

         active_bps = active_bp_accounts(schedule.producers);

         fc_dlog(p2p_conn_log, "active_bps: {}", to_string(active_bps));

         // if all our bp accounts dropped out of scheduling proximity (were active, now neither
         // active nor pending) then leave the bp gossip group: stop connecting to bp peers and
         // let the connection monitor prune every bp peer connection
         bool dropped_out = !config.my_bp_gossip_accounts.empty() &&
                            std::all_of(config.my_bp_gossip_accounts.begin(), config.my_bp_gossip_accounts.end(),
                                        [&](const auto& e) {
                                           return old_bps.contains(e.first) && !active_bps.contains(e.first) &&
                                                  !pending_bps.contains(e.first);
                                        });
         if (dropped_out) {
            fc_dlog(p2p_conn_log, "dropped out of bp gossip group, no longer connecting to bp peers");
            connect_bp_gossip_peers = false;
         }

         active_schedule_version = schedule.version;
      }
   }

   // RPC called from http threads
   vector<gossip_peer> bp_gossip_peers() const {
      fc::lock_guard g(gossip_bps.mtx);
      vector<gossip_peer> peers;
      for (const auto& p : gossip_bps.index) {
         // no need to include sig
         peers.emplace_back(
            p.producer_name,
            p.server_endpoint(),
            p.outbound_ip_address(),
            p.expiration()
         );
      }
      return peers;
   }
};
} // namespace sysio::auto_bp_peering
