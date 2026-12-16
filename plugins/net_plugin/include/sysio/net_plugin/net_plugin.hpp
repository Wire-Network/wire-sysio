#pragma once

#include <sysio/chain/application.hpp>
#include <sysio/net_plugin/protocol.hpp>
#include <sysio/chain_plugin/chain_plugin.hpp>
#include <sysio/producer_plugin/producer_plugin.hpp>

namespace sysio {
   using namespace appbase;

   struct connection_status {
      string            peer;
      string            remote_ip;
      string            remote_port;
      uint32_t          connection_id        = 0;
      int32_t           peer_score           = 0;
      bool              connecting           = false;
      bool              syncing              = false;
      bool              is_bp_peer           = false;
      bool              is_bp_gossip_peer    = false;
      bool              is_socket_open       = false;
      bool              is_blocks_only       = false;
      bool              is_transactions_only = false;
      time_point        last_vote_received;
      handshake_message last_handshake;
   };

   struct gossip_peer {
      sysio::name               producer_name;
      std::string               server_endpoint;      // externally available address to connect to
      std::string               outbound_ip_address;  // outbound ip address for firewall
      block_timestamp_type      expiration;           // head block to remove bp_peer
   };

   class net_plugin : public appbase::plugin<net_plugin>
   {
      public:
        net_plugin();
        virtual ~net_plugin();

        APPBASE_PLUGIN_REQUIRES((chain_plugin)(producer_plugin)(signature_provider_manager_plugin))
        virtual void set_program_options(options_description& cli, options_description& cfg) override;
        void handle_sighup() override;

        void plugin_initialize(const variables_map& options);
        void plugin_startup();
        void plugin_shutdown();

        string                            connect( const string& endpoint );
        string                            disconnect( const string& endpoint );
        fc::variant                       status( const string& endpoint )const;
        vector<connection_status>         connections()const;
        vector<gossip_peer>               bp_gossip_peers()const;

        struct p2p_per_connection_metrics {
            struct connection_metric {
               uint32_t connection_id{0};
               boost::asio::ip::address_v6::bytes_type address;
               unsigned short port{0};
               bool accepting_blocks{false};
               uint32_t last_received_block{0};
               uint32_t first_available_block{0};
               uint32_t last_available_block{0};
               size_t unique_first_block_count{0};
               uint64_t latency{0};
               size_t bytes_received{0};
               std::chrono::nanoseconds last_bytes_received{0};
               size_t bytes_sent{0};
               std::chrono::nanoseconds last_bytes_sent{0};
               size_t block_sync_bytes_received{0};
               size_t block_sync_bytes_sent{0};
               bool block_sync_throttling{false};
               std::chrono::nanoseconds connection_start_time{0};
               int32_t peer_score{0};
               std::string p2p_address;
               std::string unique_conn_node_id;
            };
            explicit p2p_per_connection_metrics(size_t count) {
               peers.reserve(count);
            }
            p2p_per_connection_metrics(p2p_per_connection_metrics&& other)
               : peers{std::move(other.peers)}
            {}
            p2p_per_connection_metrics(const p2p_per_connection_metrics&) = delete;
            p2p_per_connection_metrics& operator=(const p2p_per_connection_metrics&) = delete;
            std::vector<connection_metric> peers;
        };
        /// Connected p2p connections by direction, with block producer connections also counted on their own.
        struct p2p_connection_counts {
           std::size_t peers    = 0; ///< connected outgoing connections
           std::size_t clients  = 0; ///< connected incoming connections
           std::size_t bp_peers = 0; ///< connected connections with a configured or validated block producer

           /// Counts @p c in its direction, and in bp_peers when its block producer is configured or validated. A
           /// connection that is not connected (still connecting, closing or closed) is not counted.
           /// @tparam Connection net_plugin's connection, or a test double with the same members
           template <typename Connection>
           void add(const Connection& c) {
              using bp_type = typename Connection::bp_connection_type;
              if (!c.connected())
                 return;
              if (c.incoming())
                 ++clients;
              else
                 ++peers;
              // a gossip connection still validating may not be with a block producer at all
              const bp_type bp = c.bp_connection;
              if (bp == bp_type::bp_config || bp == bp_type::bp_gossip)
                 ++bp_peers;
           }
        };
        struct p2p_connections_metrics {
           p2p_connections_metrics(const p2p_connection_counts& totals, p2p_per_connection_metrics&& statistics)
              : counts{totals}
              , stats{std::move(statistics)}
           {}
           p2p_connections_metrics(p2p_connections_metrics&& statistics)
              : counts{statistics.counts}
              , stats{std::move(statistics.stats)}
           {}
           p2p_connections_metrics(const p2p_connections_metrics&) = delete;
           p2p_connection_counts      counts;
           p2p_per_connection_metrics stats;
        };

        void register_update_p2p_connection_metrics(std::function<void(p2p_connections_metrics)>&&);
        void register_increment_failed_p2p_connections(std::function<void()>&&);
        void register_increment_dropped_trxs(std::function<void()>&&);

        // for testing
        void broadcast_block(const signed_block_ptr& b, const block_id_type& id);

      private:
        std::shared_ptr<class net_plugin_impl> my;
   };

}

FC_REFLECT( sysio::connection_status, (peer)(remote_ip)(remote_port)(connection_id)(peer_score)(connecting)(syncing)
                                      (is_bp_peer)(is_bp_gossip_peer)(is_socket_open)(is_blocks_only)(is_transactions_only)
                                      (last_vote_received)(last_handshake) )
FC_REFLECT( sysio::gossip_peer, (producer_name)(server_endpoint)(outbound_ip_address)(expiration) )
