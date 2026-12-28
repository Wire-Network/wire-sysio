#include "trx_admission.hpp"

#include <sysio/net_plugin/net_plugin.hpp>
#include <sysio/net_plugin/block_sync_rate_limiter.hpp>
#include <sysio/net_plugin/buffer_factory.hpp>
#include <sysio/net_plugin/gossip_bps_index.hpp>
#include <sysio/net_plugin/handshake_repeat.hpp>
#include <sysio/net_plugin/protocol.hpp>
#include <sysio/net_plugin/queued_buffer.hpp>
#include <sysio/net_plugin/net_logger.hpp>
#include <sysio/net_plugin/net_utils.hpp>
#include <sysio/net_plugin/abandoned_sync_peers.hpp>
#include <sysio/net_plugin/auto_bp_peering.hpp>
#include <sysio/net_plugin/local_txn_cache.hpp>
#include <sysio/net_plugin/message_rate_limiter.hpp>
#include <sysio/net_plugin/peer_auth.hpp>
#include <sysio/net_plugin/peer_scoring.hpp>
#include <sysio/net_plugin/sync_ahead.hpp>
#include <sysio/chain/types.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/chain/controller.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/block.hpp>
#include <sysio/chain/plugin_interface.hpp>
#include <sysio/producer_plugin/producer_plugin.hpp>
#include <sysio/chain/fork_database.hpp>

#include <fc/bitutil.hpp>
#include <fc/network/message_buffer.hpp>
#include <fc/io/json.hpp>
#include <fc/io/raw.hpp>
#include <fc/io/datastream.hpp>
#include <fc/thread_utils.hpp>
#include <fc/variant_object.hpp>
#include <fc/crypto/rand.hpp>
#include <fc/exception/exception.hpp>
#include <fc/time.hpp>
#include <fc/mutex.hpp>
#include <fc/network/listener.hpp>
#include <fc/scoped_exit.hpp>

#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/ip/host_name.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/post.hpp>
#include <boost/multi_index/hashed_index.hpp>
#include <boost/multi_index/key.hpp>

#if __has_include(<sys/ioctl.h>)
#include <sys/ioctl.h>
#endif

#include <atomic>
#include <cmath>
#include <memory>
#include <new>
#include <string_view>

using namespace sysio::chain::plugin_interface;

using namespace std::chrono_literals;

namespace boost
{
   /// @brief Overload for boost::lexical_cast to convert vector of strings to string
   ///
   /// Used by boost::program_options to print the default value of an std::vector<std::string> option
   ///
   /// @param v the vector to convert
   /// @return the contents of the vector as a comma-separated string
   template<>
   inline std::string lexical_cast<std::string>(const std::vector<std::string>& v)
   {
      return boost::join(v, ",");
   }
}

namespace sysio {

struct peer_sync_state {
   enum class sync_t {
      peer_sync,    // sync_request_message, syncing
      peer_catchup, // head catchup, syncing block_request_message
      block_nack    // sync due to block nack (block_notice_message) block_nack_request_message
   };
   peer_sync_state(uint32_t start, uint32_t end, uint32_t last_acted, sync_t sync_type)
      :start_block( start ), end_block( end ), last( last_acted ), sync_type( sync_type )
   {}

   bool valid() const;

   uint32_t     start_block;
   uint32_t     end_block;
   uint32_t     last; ///< last sent or received
   sync_t       sync_type;
};

bool peer_sync_state::valid() const {
   bool valid = start_block > 0 && end_block >= start_block && last >= start_block-1 && last <= end_block;
   if (sync_type == sync_t::block_nack && valid) {
      // block nack should only be used for "current" blocks, limit size to something reasonable
      const auto size = end_block - start_block;
      valid = size < 100;
   }
   return valid;
}

} // namespace sysio
FC_REFLECT_ENUM( sysio::peer_sync_state::sync_t, (peer_sync)(peer_catchup)(block_nack) )

namespace sysio {
   using std::vector;

   using boost::asio::ip::tcp;
   using boost::asio::ip::address_v4;
   using boost::asio::ip::host_name;
   using boost::multi_index_container;
   using namespace boost::multi_index;

   using fc::time_point;
   using fc::time_point_sec;
   using sysio::chain::transaction_id_type;

   class connection;

   using connection_ptr = std::shared_ptr<connection>;
   using connection_wptr = std::weak_ptr<connection>;

   static constexpr int64_t block_interval_ns =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::milliseconds(config::block_interval_ms)).count();

   struct peer_block_state {
      block_id_type      id;
      connection_id_t    connection_id = 0;

      block_num_type block_num() const { return block_header::num_from_id(id); }
   };

   struct by_connection_id;

   typedef multi_index_container<
      sysio::peer_block_state,
      indexed_by<
         ordered_unique< tag<by_connection_id>,
               composite_key< peer_block_state,
                     const_mem_fun<peer_block_state, block_num_type, &sysio::peer_block_state::block_num>,
                     member<peer_block_state, block_id_type, &sysio::peer_block_state::id>,
                     member<peer_block_state, connection_id_t, &sysio::peer_block_state::connection_id>
               >,
                         composite_key_compare< std::less<>, std::less<block_id_type>, std::less<> >
         >
      >
      > peer_block_state_index;

   class sync_manager {
   private:
      enum stages {
         lib_catchup,
         head_catchup,
         in_sync
      };

      alignas(hardware_destructive_interference_sz)
      fc::mutex      sync_mtx;
      uint32_t       sync_known_fork_db_root_num GUARDED_BY(sync_mtx) {0};  // highest known fork_db root num from currently connected peers
      uint32_t       sync_last_requested_num     GUARDED_BY(sync_mtx) {0};  // end block number of the last requested range, inclusive
      uint32_t       sync_next_expected_num      GUARDED_BY(sync_mtx) {0};  // the next block number we need from peer
      connection_ptr sync_source                 GUARDED_BY(sync_mtx);      // connection we are currently syncing from

      const uint32_t sync_fetch_span {0};
      const uint32_t sync_peer_limit {0};

      alignas(hardware_destructive_interference_sz)
      std::atomic<stages> sync_state{in_sync};
      std::atomic<int32_t> sync_timers_active{0};
      std::atomic<std::chrono::steady_clock::time_point> sync_active_time{};
      std::atomic<uint32_t> sync_ordinal{0};
      // indicate that we have received blocks to catch us up to head, delay sending out handshakes until we have
      // applied the blocks and our controller head is updated
      std::atomic<bool> send_handshakes_when_synced{false};

      // Instant finality makes it likely peers think their fork_db_root and head are
      // not in sync but in reality they are only within small difference.
      // To avoid unnecessary catchups, a margin of min_blocks_distance
      // between fork_db_root and head must be reached before catchup starts.
      const uint32_t min_blocks_distance{0};

   private:
      constexpr static auto stage_str( stages s );
      bool set_state( stages newstate );
      bool is_sync_required( uint32_t fork_db_head_block_num ) const REQUIRES(sync_mtx);
      /// Whether a refused sync-ahead check also posts the controller to apply the blocks it holds.
      enum class kick_controller_t { no, yes };
      bool is_sync_request_ahead_allowed(block_num_type blk_num, kick_controller_t kick = kick_controller_t::yes) const
         REQUIRES(sync_mtx);
      void request_next_chunk( const connection_ptr& conn = connection_ptr() ) REQUIRES(sync_mtx);
      connection_ptr find_next_sync_node(); // call with locked mutex
      void start_sync( const connection_ptr& c, uint32_t target ); // locks mutex
      bool sync_recently_active() const;
      /// Complete LIB catchup when the local fork DB root has already reached the known peer root.
      bool complete_lib_catchup_if_root_reached( uint32_t fork_db_root_num ) REQUIRES(sync_mtx);
      bool verify_catchup( const connection_ptr& c, uint32_t num, const block_id_type& id ); // locks mutex
      /// Restarts lib catchup from the fork database root: the next request starts there.
      void restart_lib_catchup_from_root() REQUIRES(sync_mtx);
   public:
      enum class closing_mode {
         immediately,  // closing connection immediately
         handshake     // sending handshake message
      };
      explicit sync_manager( uint32_t span, uint32_t sync_peer_limit, uint32_t min_blocks_distance );
      static void send_handshakes();
      static void send_block_nack_resets();
      bool syncing_from_peer() const { return sync_state == lib_catchup; }
      bool is_lib_catchup() const { return sync_state == lib_catchup; }
      /// Whether this node is catching up to LIB and a block timestamped `block_time` is too old for finalizers to vote
      /// on. Such a block is not sent on, and with a fork database head that old, neither are others' votes, nor are
      /// transactions accepted from peers. thread safe
      bool is_behind( fc::time_point block_time ) const {
         return is_lib_catchup() && block_time <= fc::time_point::now() - block_state::recent_block_max_age;
      }
      /// Whether more blocks of the requested sync ranges are due after block `blk_num`: catching up to LIB, below the
      /// end of the last range requested. thread safe
      bool more_sync_blocks_due( block_num_type blk_num );
      void sync_reset_fork_db_root_num( const connection_ptr& conn, bool closing );
      void sync_timeout(const connection_ptr& c, const boost::system::error_code& ec);
      void sync_wait(const connection_ptr& c);
      /// If `c` is the sync source, has another peer asked for the rest of its range.
      /// @return whether `c` was the sync source
      bool sync_reassign_fetch( const connection_ptr& c );
      /// @param requested whether the block was in a sync range asked of `c`: only then may sync start over from the
      ///        fork database root
      void rejected_block( const connection_ptr& c, uint32_t blk_num, closing_mode mode, bool requested );
      /// Called on the dispatcher strand when blocks staged from `sender` were dropped because a QC or the producer
      /// signatures of a block among them failed their check. Restarts lib catchup from the fork database root,
      /// whether or not `sender` is still connected and wherever the dropped blocks lie, since they may be on a branch
      /// below the fork database head; and closes the sync source, unless it is `sender`, to reconnect without
      /// penalty, since its blocks after the dropped ones cannot link.
      /// @return the sync source closed, if any
      connection_ptr staged_blocks_dropped( connection_id_t sender );
      void sync_recv_block( const connection_ptr& c, const block_id_type& blk_id, uint32_t blk_num,
                            const fc::microseconds& blk_latency );
      void recv_handshake( const connection_ptr& c, const handshake_message& msg, uint32_t nblk_combined_latency );
      void sync_recv_status( const connection_ptr& c, const peer_status_notice& msg );
      void send_handshakes_if_synced(const fc::microseconds& blk_latency);
   };

   class dispatch_manager {
      alignas(hardware_destructive_interference_sz)
      mutable fc::mutex      blk_state_mtx;
      peer_block_state_index  blk_state GUARDED_BY(blk_state_mtx);

      alignas(hardware_destructive_interference_sz)
      mutable fc::mutex      local_txns_mtx;
      local_txn_cache         local_txns GUARDED_BY(local_txns_mtx);

      // Vote dedup cache: tracks recently seen vote IDs to avoid expensive BLS deserialization for duplicates.
      // Indexed by vote_id for O(1) lookup and by block_num for LIB-based pruning.
      struct vote_dedup_entry {
         vote_id_type   id;
         block_num_type block_num;
      };
      struct by_vote_id;
      struct by_block_num;
      using vote_dedup_index = multi_index_container<vote_dedup_entry,
         indexed_by<
            hashed_unique<tag<by_vote_id>,
               member<vote_dedup_entry, vote_id_type, &vote_dedup_entry::id>, std::hash<vote_id_type>>,
            ordered_non_unique<tag<by_block_num>,
               member<vote_dedup_entry, block_num_type, &vote_dedup_entry::block_num>>
         >>;

      alignas(hardware_destructive_interference_sz)
      mutable fc::mutex       vote_dedup_mtx;
      vote_dedup_index        vote_dedup GUARDED_BY(vote_dedup_mtx);

   public:
      boost::asio::io_context::strand  strand;

      explicit dispatch_manager(boost::asio::io_context& io_context)
      : strand( io_context ) {}

      void bcast_transaction(const packed_transaction_ptr& trx);
      /// @param digest of trx
      void bcast_transaction_notify(const packed_transaction_ptr& trx, const trx_digest_type& digest);
      void rejected_transaction(const packed_transaction_ptr& trx);
      void bcast_block( const signed_block_ptr& b, const block_id_type& id );

      void expire_blocks( uint32_t fork_db_root_num );

      bool add_peer_block( const block_id_type& blkid, connection_id_t connection_id );
      bool peer_has_block(const block_id_type& blkid, connection_id_t connection_id) const;
      bool have_block(const block_id_type& blkid) const;
      void rm_block(const block_id_type& blkid);

      // returns the number of tracked ids of connection, returns 0 if already have trx on any connection
      struct add_peer_txn_info {
         uint32_t trx_entries_size = 0;
         bool have_trx = false; // true if we already have received the trx
      };
      add_peer_txn_info add_peer_txn(const trx_digest_type& digest, const time_point_sec& trx_expires, connection& c);
      size_t add_peer_txn_notice(const trx_digest_type& digest, connection& c);
      bool have_peer_txn(const trx_digest_type& digest, connection& c);
      connection_id_vector peer_connections(const trx_digest_type& digest) const;
      void expire_txns();

      bool have_vote(const vote_id_type& id) const;
      void add_vote_id(const vote_id_type& id, block_num_type block_num);

      void bcast_vote_msg( connection_id_t exclude_peer, const send_buffer_type& msg );
   };

   /**
    *  Wire protocol version. Version 1 is the Wire genesis protocol.
    *  Increment for future protocol changes that need compatibility hooks.
    *  The version value is sent directly as handshake_message::network_version.
    */
   enum class proto_version_t : uint16_t {
      base = wire_protocol_base_version // Wire genesis protocol (Savanna, block_nack, gossip_bp_peers, trx_notice, etc.)
   };

   constexpr proto_version_t net_version_min = proto_version_t::base;
   constexpr proto_version_t net_version_max = proto_version_t::base;

   /**
    * default value initializers
    */
   constexpr uint32_t def_max_trx_entries_per_conn_size = 100u*1024u*1024u; // 100 MB = ~100K TPS
   constexpr auto     def_max_consecutive_immediate_connection_close = 9; // back off if client keeps closing
   constexpr auto     def_max_clients = 25; // 0 for unlimited clients
   constexpr auto     def_max_nodes_per_host = 1;
   constexpr auto     def_conn_retry_wait = 30;
   constexpr auto     def_expire_timer_wait = std::chrono::seconds(3);
   constexpr auto     def_resp_expected_wait = block_sync_rate_limiter::sync_response_timeout;
   constexpr auto     def_sync_fetch_span = 1000;
   constexpr auto     def_keepalive_interval = 10000;
   // transfer packed transaction is ~170 bytes, transaction notice is 41 bytes.
   // Since both notice and trx are sent when peer does not have a trx, set a minimum requirement for sending the notice.
   // 4096 chosen as an arbitrary threshold where an additional small notice adds little additional overhead.
   constexpr auto     def_trx_notice_min_size = 4096;

   namespace {
      constexpr auto trx_in_progress_drop_log_interval = fc::seconds(1);
      constexpr std::string_view trx_in_progress_drop_reason =
         "per-peer in-flight byte limit reached or would be exceeded";
   }

   class connections_manager {
   public:
      struct connection_detail {
         /// Peer address an outbound connection was configured or requested with. An inbound connection has none,
         /// so no lookup by host, not even by an empty one, can find it.
         std::optional<std::string> host;
         connection_ptr c;
      };

      using connection_details_index = multi_index_container<
         connection_detail,
         indexed_by<
            ordered_non_unique<
               tag<struct by_host>,
               key<&connection_detail::host>,
               std::less<> // look up by std::string without constructing an optional
            >,
            ordered_unique<
               tag<struct by_connection>,
               key<&connection_detail::c>
            >
         >
      >;
      enum class timer_type { check, stats };
   private:
      alignas(hardware_destructive_interference_sz)
      mutable std::shared_mutex        connections_mtx;
      connection_details_index         connections;
      chain::flat_set<string>          supplied_peers;

      alignas(hardware_destructive_interference_sz)
      fc::mutex                             connector_check_timer_mtx;
      unique_ptr<boost::asio::steady_timer> connector_check_timer GUARDED_BY(connector_check_timer_mtx);
      fc::mutex                             connection_stats_timer_mtx;
      unique_ptr<boost::asio::steady_timer> connection_stats_timer GUARDED_BY(connection_stats_timer_mtx);

      /// thread safe, only modified on startup
      std::chrono::milliseconds                                heartbeat_timeout{def_keepalive_interval*2};
      fc::microseconds                                         max_cleanup_time;
      boost::asio::steady_timer::duration                      connector_period{0};
      uint32_t                                                 max_client_count{def_max_clients};
      std::function<void(net_plugin::p2p_connections_metrics)> update_p2p_connection_metrics;

   private: // must call with held mutex
      connection_ptr find_connection_i(const string& host) const;

      void connection_monitor(const std::weak_ptr<connection>& from_connection);
      void connection_statistics_monitor(const std::weak_ptr<connection>& from_connection);

   public:
      size_t number_connections() const;
      void add_supplied_peers(const vector<string>& peers );

      // not thread safe, only call on startup
      void init(std::chrono::milliseconds heartbeat_timeout_ms,
                fc::microseconds conn_max_cleanup_time,
                boost::asio::steady_timer::duration conn_period,
                uint32_t maximum_client_count);

      std::chrono::milliseconds get_heartbeat_timeout() const { return heartbeat_timeout; }

      uint32_t get_max_client_count() const { return max_client_count; }

      fc::microseconds get_connector_period() const;

      void register_update_p2p_connection_metrics(std::function<void(net_plugin::p2p_connections_metrics)>&& fun);

      void connect_supplied_peers(const string& p2p_address);

      void start_conn_timers();
      void start_conn_timer(boost::asio::steady_timer::duration du,
                            std::weak_ptr<connection> from_connection,
                            timer_type which);

      /// Add c, unless it is outbound and the table already holds a connection to its peer address.
      /// @return false when c was not added
      bool add(connection_ptr c);
      /// Validate and retain an operator-supplied peer, then attempt to connect. Unparseable endpoints are
      /// rejected without being retained, so addresses the node refuses do not accumulate in the supplied-peer
      /// set that later reconnect and inbound-acceptance scans iterate.
      /// @return human-readable status string.
      string connect(const string& host, const string& p2p_address);
      string resolve_and_connect(const string& peer_address, const string& listen_address);
      string disconnect(const string& host);
      void close_all();

      std::optional<connection_status> status(const string& host) const;
      vector<connection_status> connection_statuses() const;

      template <typename Function>
      bool any_of_supplied_peers(Function&& f) const;

      template <typename Function>
      void for_each_connection(Function&& f) const;

      template <typename Function>
      void for_each_block_connection(Function&& f) const;

      template <typename UnaryPredicate>
      bool any_of_connections(UnaryPredicate&& p) const;

      template <typename UnaryPredicate>
      bool any_of_block_connections(UnaryPredicate&& p) const;

      /// @return true while c is in the connection table
      bool contains(const connection_ptr& c) const;

   }; // connections_manager

   class net_plugin_impl : public std::enable_shared_from_this<net_plugin_impl>,
                           public auto_bp_peering::bp_connection_manager<net_plugin_impl, connection> {
    public:
      uint16_t                                    thread_pool_size = 4;
      fc::named_thread_pool<struct net>           thread_pool;

      std::atomic<connection_id_t>     current_connection_id{0};

      unique_ptr< sync_manager >       sync_master;
      dispatch_manager                 dispatcher {thread_pool.get_executor()};
      connections_manager              connections;

      /**
       * Thread safe, only updated in plugin initialize
       *  @{
       */
      vector<string>                        p2p_addresses;
      vector<string>                        p2p_server_addresses;
      const string&                         get_first_p2p_address() const;

      peer_auth::peer_auth_config           auth_config;

      boost::asio::steady_timer::duration   expire_timer_period{0};
      boost::asio::steady_timer::duration   resp_expected_period{0};
      std::chrono::milliseconds             keepalive_interval{std::chrono::milliseconds{def_keepalive_interval}};

      uint32_t                              max_nodes_per_host = 1;
      bool                                  p2p_accept_transactions = true;
      bool                                  p2p_disable_block_nack = false;
      bool                                  p2p_accept_votes = true;
      fc::microseconds                      p2p_dedup_cache_expire_time_us{};

      chain_id_type                         chain_id;
      fc::sha256                            node_id;
      string                                user_agent_name;

      chain_plugin*                         chain_plug = nullptr;
      producer_plugin*                      producer_plug = nullptr;
      /** @} */

      /// Sender of the last block accepted: blocks the controller holds staged (controller::accept_block) come from
      /// it, as other senders' blocks commit them first. Dispatcher strand only.
      std::optional<connection_id_t>        staged_sender;
      /// Before accepting a block from `cid`: if another sender's blocks may be staged, has the controller check and
      /// add them, so a failure is laid to that sender, which is then rejected. Dispatcher strand.
      /// @return false if they failed: sync starts over, and a block building on them would not link
      bool commit_blocks_staged_by_other( connection_id_t cid );
      /// Peers whose blocks on their way build on blocks dropped by the last failed handoff: until one of a peer's
      /// blocks links again, one that does not link is dropped without penalty. Dispatcher strand only.
      abandoned_sync_peers                  abandoned_peers;

      alignas(hardware_destructive_interference_sz)
      fc::mutex                             expire_timer_mtx;
      boost::asio::steady_timer             expire_timer GUARDED_BY(expire_timer_mtx) {thread_pool.get_executor()};

      alignas(hardware_destructive_interference_sz)
      fc::mutex                             keepalive_timer_mtx;
      boost::asio::steady_timer             keepalive_timer GUARDED_BY(keepalive_timer_mtx) {thread_pool.get_executor()};

      alignas(hardware_destructive_interference_sz)
      compat::channels::transaction_ack::channel_type::handle  incoming_transaction_ack_subscription;

      alignas(hardware_destructive_interference_sz)
      std::atomic<fc::time_point>           head_block_time;
      std::atomic<fc::time_point>           fork_db_head_time;

      alignas(hardware_destructive_interference_sz)
      std::atomic<fc::time_point>           last_block_received_time{};

      struct chain_info_t {
         block_id_type fork_db_root_id;
         uint32_t      fork_db_root_num = 0;
         time_point    fork_db_root_time;
         block_id_type head_id;
         uint32_t      head_num = 0;
         block_id_type fork_db_head_id;
         uint32_t      fork_db_head_num = 0;
      };

      
      std::function<void()> increment_failed_p2p_connections;
      std::function<void()> increment_dropped_trxs;

   private:
      alignas(hardware_destructive_interference_sz)
      mutable fc::mutex             chain_info_mtx; // protects chain_info_t (block IDs)
      chain_info_t                  chain_info GUARDED_BY(chain_info_mtx);

      // Atomic scalars for lock-free reads on hot paths (every block/trx/vote receive).
      // Updated only from main app thread via update_chain_info().
      alignas(hardware_destructive_interference_sz)
      std::atomic<uint32_t>         chain_fork_db_root_num{0};
      std::atomic<uint32_t>         chain_head_num{0};
      std::atomic<uint32_t>         chain_fork_db_head_num{0};

   public:
      void update_chain_info();
      void update_chain_info(const block_id_type& fork_db_root_id, fc::time_point fork_db_root_time);
      chain_info_t get_chain_info() const;
      uint32_t get_fork_db_root_num() const;
      uint32_t get_chain_head_num() const;
      uint32_t get_fork_db_head_num() const;

      void on_accepted_block_header( const signed_block_ptr& block, const block_id_type& id );
      void on_accepted_block( const signed_block_ptr& block, const block_id_type& id );
      void on_irreversible_block( const signed_block_ptr& block, const block_id_type& id );
      void broadcast_vote_message( connection_id_t connection_id, vote_result_t status,
                                   const vote_message_ptr& vote,
                                   const finalizer_authority_ptr& active_auth,
                                   const finalizer_authority_ptr& pending_auth);

      void transaction_ack(const std::pair<fc::exception_ptr, packed_transaction_ptr>&);

      void bcast_vote_message( uint32_t exclude_peer, const chain::vote_message_ptr& msg );

      void start_expire_timer();
      void start_monitors();

      void expire();
      /** \name Peer Timestamps
       *  Time message handling
       *  @{
       */
      /** \brief Peer heartbeat ticker.
       */
      void ticker();
      /** @} */
      /** \brief Determine if a peer is allowed to connect.
       *
       * Checks current connection mode and key authentication.
       *
       * \return False if the peer should not connect, true otherwise.
       */
      bool is_key_authorized(const chain::public_key_type& key) const;
      bool needs_auth() const;
      /// Return the configured initial ordinary-frame gate state for a connection.
      bool initial_peer_authenticated() const;
      chain::public_key_type get_authentication_key() const;
      chain::signature_type sign_compact(const chain::public_key_type& signer, const fc::sha256& digest) const;

      constexpr static proto_version_t to_protocol_version(uint16_t v);

      void plugin_initialize(const variables_map& options);
      void plugin_startup();
      void plugin_shutdown();

      // Conceptually interested if node is synced. Checking against in_sync is not recommended as a node can temporarily
      // switch to head_catchup on delayed blocks. Better to check not in lib_catchup.
      bool is_lib_catchup() const;

      void create_session(tcp::socket&& socket, string listen_address, size_t limit);

      std::string empty{};
   }; //net_plugin_impl


   template<class enum_type, class=typename std::enable_if<std::is_enum<enum_type>::value>::type>
   inline enum_type& operator|=(enum_type& lhs, const enum_type& rhs)
   {
      using T = std::underlying_type_t <enum_type>;
      return lhs = static_cast<enum_type>(static_cast<T>(lhs) | static_cast<T>(rhs));
   }

   static net_plugin_impl *my_impl;

   /// monitors the status of blocks as to whether a block is accepted (sync'd) or
   /// rejected. It groups consecutive rejected blocks in a (configurable) time
   /// window (rbw) and maintains a metric of the number of consecutive rejected block
   /// time windows (rbws).
   class block_status_monitor {
   private:
      std::atomic<bool>             in_accepted_state_ {true};  ///< indicates of accepted(true) or rejected(false) state
      fc::microseconds              window_size_{2*1000};       ///< rbw time interval (2ms)
      fc::time_point                window_start_;              ///< The start of the recent rbw (0 implies not started)
      std::atomic<uint32_t>         events_{0};                 ///< The number of consecutive rbws
      const uint32_t max_consecutive_rejected_windows_{13};

   public:
      /// ctor
      ///
      /// @param[in] window_size          The time, in microseconds, of the rejected block window
      /// @param[in] max_rejected_windows The max consecutive number of rejected block windows
      /// @note   Copy ctor is not allowed
      explicit block_status_monitor(fc::microseconds window_size = fc::microseconds(2*1000),
            uint32_t max_rejected_windows = 13) :
         window_size_(window_size) {}
      block_status_monitor( const block_status_monitor& ) = delete;
      block_status_monitor( block_status_monitor&& ) = delete;
      ~block_status_monitor() = default;
      /// thread safe, reset to initial state
      void reset();
      /// thread safe, called when a block is accepted
      void accepted() { reset(); }
      /// called when a block is rejected
      void rejected();
      /// returns number of consecutive rbws
      auto events() const { return events_.load(); }
      /// indicates if the max number of consecutive rbws has been reached or exceeded
      bool max_events_violated() const { return events_ >= max_consecutive_rejected_windows_; }
      /// assignment not allowed
      block_status_monitor& operator=( const block_status_monitor& ) = delete;
      block_status_monitor& operator=( block_status_monitor&& ) = delete;
   }; // block_status_monitor


   class connection : public std::enable_shared_from_this<connection> {
   public:
      enum class connection_state { connecting, connected, closing, closed  };

      explicit connection( const string& endpoint, const string& listen_address );
      /// @brief ctor
      /// @param socket created by boost::asio in fc::listener
      /// @param address identifier of listen socket which accepted this new connection
      /// @param block_sync_rate_limit bytes per second of sync blocks sent to the peer, or
      ///        block_sync_rate_limiter::unlimited_rate
      explicit connection( tcp::socket&& socket, const string& listen_address, size_t block_sync_rate_limit );
      ~connection() = default;

      connection( const connection& ) = delete;
      connection( connection&& ) = delete;
      connection& operator=( const connection& ) = delete;
      connection& operator=( connection&& ) = delete;

      bool start_session();

      bool socket_is_open() const { return socket_open.load(); } // thread safe, atomic
      connection_state state() const { return conn_state.load(); } // thread safe atomic
      void set_state(connection_state s);
      static std::string state_str(connection_state s);
      const string& peer_address() const { return peer_addr; } // thread safe, const

      void set_connection_type( const string& peer_addr );
      void set_peer_connection_type( const string& peer_addr );
      bool is_transactions_only_connection()const {
         return conn_type == net_utils::connection_type::transactions_only;
      } // thread safe, atomic
      bool is_blocks_only_connection()const { return conn_type == net_utils::connection_type::blocks_only; }
      bool is_transactions_connection() const {
         return conn_type != net_utils::connection_type::blocks_only;
      } // thread safe, atomic
      bool is_blocks_connection() const {
         return conn_type != net_utils::connection_type::transactions_only;
      } // thread safe, atomic
      uint32_t get_peer_start_block_num() const { return peer_start_block_num.load(); }
      uint32_t get_peer_fork_db_head_block_num() const { return peer_fork_db_head_block_num.load(); }
      uint32_t get_last_received_block_num() const { return last_received_block_num.load(); }
      uint32_t get_unique_blocks_rcvd_count() const { return unique_blocks_rcvd_count.load(); }
      size_t get_bytes_received() const { return bytes_received.load(); }
      std::chrono::nanoseconds get_last_bytes_received() const { return last_bytes_received.load(); }
      size_t get_bytes_sent() const { return bytes_sent.load(); }
      std::chrono::nanoseconds get_last_bytes_sent() const { return last_bytes_sent.load(); }
      size_t get_block_sync_bytes_received() const { return block_sync_bytes_received.load(); }
      size_t get_block_sync_bytes_sent() const { return block_sync_total_bytes_sent.load(); }
      bool get_block_sync_throttling() const { return block_sync_throttling.load(); }
      boost::asio::ip::port_type get_remote_endpoint_port() const { return remote_endpoint_port.load(); }
      uint64_t get_peer_ping_time_ns() const { return peer_ping_time_ns; }

      int32_t get_peer_score() const { return peer_score_.get(); }
      void adjust_peer_score(int32_t delta) { peer_score_.adjust(delta); }
      void decay_peer_score() { peer_score_.decay(); }

   private:
      static const string unknown;

      std::atomic<uint64_t> peer_ping_time_ns = std::numeric_limits<uint64_t>::max();

      std::optional<peer_sync_state> peer_requested;  // this peer is requesting info from us

      alignas(hardware_destructive_interference_sz)
      std::atomic<bool> socket_open{false};

      std::atomic<connection_state> conn_state{connection_state::connecting};

      const string            peer_addr;

      /// Paces the sync blocks sent to the peer to the listener's rate limit. Strand only.
      block_sync_rate_limiter         block_sync_limiter;
      /// Resumes block sync once block_sync_limiter allows the next block. Strand only.
      boost::asio::steady_timer       block_sync_throttle_timer{my_impl->thread_pool.get_executor()};
      /// True while block_sync_throttle_timer waits to resume block sync. Strand only.
      bool                            block_sync_throttle_timer_armed{false};

      std::atomic<net_utils::connection_type> conn_type{net_utils::connection_type::both};
      std::atomic<uint32_t>           peer_start_block_num{0};
      std::atomic<uint32_t>           peer_fork_db_head_block_num{0};
      std::atomic<uint32_t>           last_received_block_num{0};
      std::atomic<fc::time_point>     last_received_block_time{};
      std::atomic<uint32_t>           unique_blocks_rcvd_count{0};
      std::atomic<size_t>             bytes_received{0};
      std::atomic<std::chrono::nanoseconds>   last_bytes_received{0ns};
      std::atomic<size_t>             bytes_sent{0};
      std::atomic<size_t>             block_sync_bytes_received{0};
      std::atomic<size_t>             block_sync_total_bytes_sent{0};
      std::atomic<bool>               block_sync_throttling{false};
      std::atomic<std::chrono::nanoseconds>   last_bytes_sent{0ns};
      std::atomic<boost::asio::ip::port_type> remote_endpoint_port{0};

   public:
      boost::asio::strand<tcp::socket::executor_type> strand;
      std::shared_ptr<tcp::socket>     socket; // only accessed through strand after construction
      /// True once a dial has started on the current socket, which is dialed at most once. Strand only.
      bool                             socket_dialed{false};

      fc::message_buffer<1024*1024>    pending_message_buffer;
      std::size_t                      outstanding_read_bytes{0}; // accessed only from strand threads

      queued_buffer           buffer_queue;

      fc::sha256              conn_node_id;
      string                  short_conn_node_id;
      /// Drawn at random for each session and sent in its handshakes; the peer's peer_auth_message signs over it.
      /// Strand only.
      fc::sha256              auth_nonce;
      /// The peer's auth_nonce from its first handshake of the session, which our peer_auth_message signs over.
      /// Strand only.
      fc::sha256              peer_auth_nonce;
      string                  listen_address; // address sent to peer in handshake
      string                  log_p2p_address;
      string                  log_remote_endpoint_ip;
      string                  log_remote_endpoint_port;
      string                  local_endpoint_ip;
      string                  local_endpoint_port;
      string                  short_agent_name;
      // derived from last_handshake_recv.fork_db_root_id via num_from_id
      std::atomic<uint32_t>   peer_fork_db_root_num{0};

      std::atomic<uint32_t>   sync_ordinal{0};
      // the last sync range asked of this peer, inclusive; both zero when there is none. Connection strand only
      uint32_t                sync_first_requested_block{0};
      uint32_t                sync_last_requested_block{0};

      alignas(hardware_destructive_interference_sz)
      std::atomic<uint32_t>   trx_in_progress_size{0};

      // approximate size of trx entries in the local txn cache local_txns, accessed by connection strand
      uint32_t                   trx_entries_size{0};
      fc::time_point             trx_entries_reset = fc::time_point::now();
      // does not account for the overhead of the multindex entry, but this is just an approximation
      static constexpr uint32_t  trx_full_entry_size = static_cast<uint32_t>(local_txn_cache::tracked_entry_size);
      static constexpr uint32_t  trx_conn_entry_size = sizeof(connection_id_t);

      fc::time_point          last_dropped_trx_msg_time;
      const connection_id_t   connection_id;
      int16_t                 sent_handshake_count = 0;

      alignas(hardware_destructive_interference_sz)
      std::atomic<bool>       peer_syncing_from_us{false};

      std::atomic<proto_version_t>   protocol_version{static_cast<proto_version_t>(0)};
      proto_version_t                net_version = net_version_max;
      std::atomic<uint16_t>   consecutive_immediate_connection_close = 0;
      // bp_config = p2p-auto-bp-peer, bp_gossip = validated gossip connection,
      // bp_gossip_validating = gossip connection not yet validated: gossip received before peer keys were available,
      //                        or an inbound connection from a gossiped bp's outbound ip address
      //                        (bp_connection_manager::mark_inbound_bp_connection)
      enum class bp_connection_type { non_bp, bp_config, bp_gossip, bp_gossip_validating };
      std::atomic<bp_connection_type> bp_connection = bp_connection_type::non_bp;
      /// set when this session queues a go-away, which ends it once written: nothing more the peer sends is
      /// processed, and it no longer counts against max_client_count
      std::atomic<bool>       go_away_queued{false};
      block_status_monitor    block_status_monitor_;
      /// bounds the bp gossip messages this session handles; only accessed from the connection strand
      message_rate_limiter    bp_gossip_rate_limiter{net_plugin_impl::bp_gossip_msg_burst,
                                                     net_plugin_impl::bp_gossip_msg_refill_interval};
      /// Bounds the blocks this session may send during LIB catch-up that do not link and were not asked of it. A peer
      /// that does not know this node is behind sends those less than block_state::recent_block_max_age old, then each
      /// new one. Only accessed from the connection strand.
      message_rate_limiter    unreached_block_limiter{
         uint32_t(block_state::recent_block_max_age.count() / config::block_interval_us),
         std::chrono::milliseconds(config::block_interval_ms)};
      std::atomic<time_point> last_vote_received;
      /// True once this peer may send ordinary frames to normal handlers.
      std::atomic<bool>       peer_authenticated{false};
      /// True after this connection has accepted the peer's initial handshake.
      std::atomic<bool>       peer_session_established{false};

      alignas(hardware_destructive_interference_sz)
      peer_scoring::peer_score peer_score_;

      alignas(hardware_destructive_interference_sz)
      fc::mutex                        sync_response_expected_timer_mtx;
      boost::asio::steady_timer        sync_response_expected_timer GUARDED_BY(sync_response_expected_timer_mtx);

      alignas(hardware_destructive_interference_sz)
      std::atomic<go_away_reason>      no_retry{go_away_reason::no_reason};

      alignas(hardware_destructive_interference_sz)
      mutable fc::mutex                conn_mtx; //< mtx for last_handshake_recv .. remote_endpoint_ip
      handshake_message                last_handshake_recv    GUARDED_BY(conn_mtx);
      handshake_send_record            last_handshake_send    GUARDED_BY(conn_mtx);
      block_id_type                    conn_fork_db_head      GUARDED_BY(conn_mtx);
      uint32_t                         conn_fork_db_head_num  GUARDED_BY(conn_mtx) {0};
      fc::time_point                   last_close             GUARDED_BY(conn_mtx);
      std::string                      p2p_address            GUARDED_BY(conn_mtx);
      std::string                      unique_conn_node_id    GUARDED_BY(conn_mtx);
      std::string                      remote_endpoint_ip     GUARDED_BY(conn_mtx);
      boost::asio::ip::address_v6::bytes_type remote_endpoint_ip_array GUARDED_BY(conn_mtx) {};

      std::atomic<std::chrono::nanoseconds>  connection_start_time;
      /// Steady-clock start of the current session, min() while closed; times the session grace window.
      /// Strand only. connection_start_time is the wall-clock equivalent reported in metrics.
      std::chrono::steady_clock::time_point  session_start_time{std::chrono::steady_clock::time_point::min()};

      // block nack support
      static constexpr uint16_t consecutive_block_nacks_threshold{2}; // stop sending blocks when reached
      block_num_type  consecutive_blocks_nacks{0};
      block_id_type   last_block_nack;
      block_id_type   last_block_nack_request_message_id GUARDED_BY(conn_mtx);

      connection_status get_status()const;

      /** \name Peer Timestamps
       *  Time message handling
       *  @{
       */
      // See NTP protocol. https://datatracker.ietf.org/doc/rfc5905/
      std::chrono::nanoseconds               org{0}; //!< origin timestamp. Time at the client when the request departed for the server.
      // std::chrono::nanoseconds (not used) rec{0}; //!< receive timestamp. Time at the server when the request arrived from the client.
      std::chrono::nanoseconds               xmt{0}; //!< transmit timestamp, Time at the server when the response left for the client.
      // std::chrono::nanoseconds (not used) dst{0}; //!< destination timestamp, Time at the client when the reply arrived from the server.
      /** @} */
      // timestamp for the lastest message
      std::chrono::steady_clock::time_point       latest_msg_time{std::chrono::steady_clock::time_point::min()};
      /// Both connection constructors inherit the configured timeout before any asynchronous session work starts.
      const std::chrono::milliseconds             hb_timeout{my_impl->connections.get_heartbeat_timeout()};
      std::chrono::steady_clock::time_point       latest_blk_time{std::chrono::steady_clock::time_point::min()};

      bool connected() const;
      bool closed() const; // socket is not open or is closed or closing, thread safe
      bool current() const;
      bool should_sync_from(uint32_t sync_next_expected_num, uint32_t sync_known_fork_db_root_num, uint32_t sync_fetch_span) const;

      /// @param reconnect true if we should try and reconnect immediately after close
      /// @param shutdown true only if plugin is shutting down
      void close( bool reconnect = false, bool shutdown = false );
   private:
      void _close( bool reconnect, bool shutdown ); // for easy capture

      /// Refill block_sync_limiter and, when it holds back the next sync block, arm block_sync_throttle_timer to
      /// resume sync.
      /// Called from the connection strand.
      /// @return true when the next sync block must wait for the timer
      bool throttle_block_sync();

      bool process_next_block_message(uint32_t message_length);
      bool process_next_trx_message(uint32_t message_length);
      bool process_next_trx_notice_message(uint32_t message_length);
      bool process_next_vote_message(uint32_t message_length);

      /// Advance the read pointer to the exact end of the frame currently being parsed.
      /// @param bytes_before pending_message_buffer.bytes_to_read() captured at the frame body start
      /// @param message_length the peer-declared payload length of the frame
      /// Skips any declared payload bytes the parser did not consume so the next pipelined frame
      /// stays aligned. Parsers must bound their reads to message_length (see fc::bounded_datastream),
      /// so the consumed count can never exceed message_length.
      void advance_to_frame_end(uint32_t bytes_before, uint32_t message_length);

      void update_endpoints(const tcp::endpoint& endpoint = tcp::endpoint());

      void send_gossip_bp_peers_initial_message();
      void send_gossip_bp_peers_message();
      /// Sends our peer_auth_message, signed over the peer's auth_nonce, then the initial bp gossip, which the peer's
      /// session gate accepts once our peer_auth_message has authenticated us.
      void send_peer_auth();

      /// Thread safe.
      /// @return true when this is an open session whose peer states node_id. Not a proof of its identity: a node sends
      ///         its id to every peer.
      bool states_node_id( const fc::sha256& node_id ) const;
      /// Called when this session is ready. When this node dialed it, turn away the inbound sessions that state the
      /// same node id, unless the peer is the one to decide, see handle_message(handshake_message).
      void close_inbound_duplicates();
   public:
      static void send_gossip_bp_peers_message_to_bp_peers();

      bool populate_handshake( handshake_message& hello ) const;

      bool resolve_and_connect();
      void connect( const tcp::resolver::results_type& endpoints );
      void start_read_message();

      /** \brief Process the next message from the pending message buffer
       *
       * Process the next message from the pending_message_buffer.
       * message_length is the already determined length of the data
       * part of the message that will handle the message.
       * Returns true is successful. Returns false if an error was
       * encountered unpacking or processing the message.
       */
      bool process_next_message(uint32_t message_length);

      void send_block_nack(const block_id_type& block_id);

      /// Whether send_handshake may skip a handshake that repeats the last one sent on this connection.
      enum class handshake_send {
         skip_repeat, ///< skip it when handshake_repeats_last() holds
         always       ///< send it; for the handshake that opens a session
      };
      /// Queue a handshake carrying the current chain state. Thread safe.
      void send_handshake( handshake_send mode = handshake_send::skip_repeat );

      /** \name Peer Timestamps
       *  Time message handling
       */
      /**  \brief Check heartbeat time and send Time_message
       */
      void check_heartbeat( std::chrono::steady_clock::time_point current_time );
      /**  \brief Populate and queue time_message
       */
      void send_time();
      /** \brief Populate and queue time_message immediately using incoming time_message
       */
      void send_time(const time_message& msg);
      /** \brief Read system time and convert to a 64 bit integer.
       *
       * There are six calls to this routine in the program.  One
       * when a packet arrives from the network, one when a packet
       * is placed on the send queue, one during start session, one
       * when a sync block is queued and one each when data is
       * counted as received or sent.
       * Calls the kernel time of day routine and converts to 
       * a (at least) 64 bit integer.
       */
      static std::chrono::nanoseconds get_time() {
         return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch());
      }
      /** @} */

      void blk_send_branch( const block_id_type& msg_head_id );
      void blk_send_branch_from_nack_request( const block_id_type& msg_head_id, const block_id_type& req_id );
      void blk_send_branch(uint32_t msg_head_num, uint32_t fork_db_root_num, uint32_t head_num, peer_sync_state::sync_t sync_type);

      void enqueue( const net_message& msg );
      size_t enqueue_block( const std::vector<char>& sb, uint32_t block_num, queued_buffer::queue_t queue );
      void enqueue_buffer( msg_type_t net_msg,
                           std::optional<block_num_type> block_num,
                           queued_buffer::queue_t queue,
                           const send_buffer_type& send_buffer,
                           go_away_reason close_after_send);
      void cancel_sync();
      /// Drop every queued outgoing message. A handshake among them is lost, so the next one is never a repeat.
      void flush_queues();
      bool enqueue_sync_block();
      void request_sync_blocks(uint32_t start, uint32_t end);

      void cancel_sync_wait();
      void sync_wait();
      /// Whether block `blk_num` is in the last sync range asked of this peer. Called from the connection strand.
      bool sync_requested( uint32_t blk_num ) const {
         return blk_num >= sync_first_requested_block && blk_num <= sync_last_requested_block;
      }
      /// Answer a block at or below the fork database root received while not syncing from a peer: nack it, so the
      /// peer stops broadcasting it to this node, and stop waiting on a sync response from the peer.
      /// Called from connection strand.
      void answer_block_at_or_below_root( const block_id_type& blk_id );

      /// Reset the pre-session and peer-auth ordinary-frame gates.
      void reset_peer_authentication_state();
      /// Clear an earlier session's benign_other, which only governs redialing, once this session is accepted; left
      /// set, should_sync_from() would keep this peer out of sync after one span. Called from connection strand.
      void clear_benign_no_retry();

      void queue_write(msg_type_t net_msg,
                       std::optional<block_num_type> block_num,
                       queued_buffer::queue_t queue,
                       const send_buffer_type& buff,
                       go_away_reason close_after_send);
      void do_queue_write(std::optional<block_num_type> block_num);
      // called from any thread; adds to write queue and conditionally posts a drain
      void queue_write_mt(msg_type_t net_msg,
                          queued_buffer::queue_t queue,
                          const send_buffer_type& buff,
                          go_away_reason close_after_send);
      void log_send_buffer_stats() const;

      bool is_valid( const handshake_message& msg ) const;
      /// Whether the chain can have reached `head_num`, the fork database head a peer claims
      /// (net_utils::highest_reachable_block_num); if not, sends it a benign_other go-away, so it may reconnect.
      bool accept_claimed_head( uint32_t head_num );

      void handle_message( const handshake_message& msg );
      void handle_message( const go_away_message& msg );
      /** \name Peer Timestamps
       *  Time message handling
       *  @{
       */
      /** \brief Process time_message
       *
       * Calculate offset, delay and dispersion.  Note carefully the
       * implied processing.  The first-order difference is done
       * directly in 64-bit arithmetic, then the result is converted
       * to floating double.  All further processing is in
       * floating-double arithmetic with rounding done by the hardware.
       * This is necessary in order to avoid overflow and preserve precision.
       */
      void handle_message( const time_message& msg );
      /** @} */
      void handle_message( const peer_status_notice& msg );
      void handle_message( const block_request_message& msg );
      void handle_message( const block_nack_request_message& msg );
      void handle_message( const sync_request_message& msg );
      void handle_message( const signed_block& msg ) = delete; // signed_block_ptr overload used instead
      void handle_message( const block_id_type& id, signed_block_ptr ptr, fc::time_point received_time );
      void handle_message( const transaction_message& msg ) = delete; // handled via process_next_trx_message
      void handle_message( const packed_transaction_ptr& trx, uint32_t trx_size );
      void handle_message( const vote_message_ptr& msg );
      void handle_message( const vote_message& msg ) = delete; // vote_message_ptr overload used instead
      void handle_message( const block_nack_message& msg);
      void handle_message( const block_notice_message& msg);
      void handle_message( gossip_bp_peers_message& msg);
      void handle_message( const gossip_bp_peers_message& msg) = delete;
      void handle_message( const transaction_notice_message& msg);
      void handle_message( const peer_auth_message& msg );

      // returns calculated number of blocks combined latency
      uint32_t calc_block_latency();

      fc::variant_object get_logger_variant() const {
         fc::mutable_variant_object mvo;
         mvo( "_peer", peer_addr.empty() ? log_p2p_address : peer_addr )
            ( "_name", log_p2p_address)
            ( "_cid", connection_id )
            ( "_id", conn_node_id )
            ( "_sid", short_conn_node_id )
            ( "_ip", log_remote_endpoint_ip )
            ( "_port", log_remote_endpoint_port )
            ( "_lip", local_endpoint_ip )
            ( "_lport", local_endpoint_port )
            ( "_agent", short_agent_name )
            ( "_nver", static_cast<uint16_t>(protocol_version.load()) );
         return mvo;
      }

      std::string get_peer_logger_string() const {
         return fc::format_string(peer_log_format, get_logger_variant());
      }

      bool incoming() const { return peer_address().empty(); } // thread safe because of peer_address
      bool incoming_and_handshake_received() const {
         if (!incoming()) return false;
         fc::lock_guard g_conn( conn_mtx );
         return !last_handshake_recv.p2p_address.empty();
      }

      /// thread safe
      /// @return the IP address of the peer last connected to, in net_utils::to_mapped_v6 form; unspecified (::) before
      ///         the first connect
      boost::asio::ip::address_v6 remote_address() const {
         fc::lock_guard g_conn( conn_mtx );
         return boost::asio::ip::address_v6{remote_endpoint_ip_array};
      }
   }; // class connection

   void queued_buffer::clear_out_queue(connection* conn, boost::system::error_code ec, std::size_t number_of_bytes_written) {
      fc::lock_guard g( _mtx );
      for( auto& m : _out_queue ) {
         if( ec ) {
            if( ec != boost::asio::error::operation_aborted && ec != boost::asio::error::connection_reset && conn->socket_is_open() ) {
               fc_elog( p2p_conn_log, "Connection - {} - send failed with: {}", m.connection_id, ec.message() );
            }
         } else {
            if( m.net_msg == msg_type_t::signed_block && m.block_num )
               fc_dlog( p2p_conn_log, "Connection - {} - done sending block {}, bytes {}", m.connection_id, *m.block_num, number_of_bytes_written );
            if( m.close_after_send != go_away_reason::no_reason ) {
               fc_ilog( p2p_conn_log, "sent a go away message: {}, closing connection {}",
                        reason_str( m.close_after_send ), m.connection_id );
               conn->close();
            }
         }
      }
      _out_queue.clear();
   }

   const string connection::unknown = "<unknown>";

   // called from connection strand
   struct msg_handler : public fc::visitor<void> {
      connection_ptr c;
      explicit msg_handler( connection_ptr conn) : c(std::move(conn)) {}

      template<typename T>
      void operator()( const T& ) const {
         SYS_ASSERT( false, plugin_config_exception, "Not implemented, call handle_message directly instead" );
      }

      void operator()( const handshake_message& msg ) const {
         // continue call to handle_message on connection strand
         peer_dlog( p2p_msg_log, c, "handle handshake_message" );
         c->handle_message( msg );
      }

      void operator()( const go_away_message& msg ) const {
         // continue call to handle_message on connection strand
         peer_dlog( p2p_msg_log, c, "handle go_away_message" );
         c->handle_message( msg );
      }

      void operator()( const time_message& msg ) const {
         // continue call to handle_message on connection strand
         peer_dlog( p2p_msg_log, c, "handle time_message" );
         c->handle_message( msg );
      }

      void operator()( const peer_status_notice& msg ) const {
         // continue call to handle_message on connection strand
         peer_dlog( p2p_msg_log, c, "handle peer_status_notice" );
         c->handle_message( msg );
      }

      void operator()( const block_request_message& msg ) const {
         // continue call to handle_message on connection strand
         peer_dlog( p2p_msg_log, c, "handle block_request_message" );
         c->handle_message( msg );
      }

      void operator()( const block_nack_request_message& msg ) const {
         // continue call to handle_message on connection strand
         peer_dlog( p2p_msg_log, c, "handle block_nack_request_message" );
         c->handle_message( msg );
      }

      void operator()( const sync_request_message& msg ) const {
         // continue call to handle_message on connection strand
         peer_dlog( p2p_msg_log, c, "handle sync_request_message" );
         c->handle_message( msg );
      }

      void operator()( const block_nack_message& msg ) const {
         // continue call to handle_message on connection strand
         peer_dlog( p2p_blk_log, c, "handle block_nack_message #{}:{}", block_header::num_from_id(msg.id), msg.id );
         c->handle_message( msg );
      }

      void operator()( const block_notice_message& msg ) const {
         // continue call to handle_message on connection strand
         peer_dlog( p2p_blk_log, c, "handle block_notice_message #{}:{}", block_header::num_from_id(msg.id), msg.id );
         c->handle_message( msg );
      }

      void operator()( gossip_bp_peers_message& msg ) const {
         // continue call to handle_message on connection strand
         peer_dlog( p2p_msg_log, c, "handle gossip_bp_peers_message {}", fc::json::to_log_string(msg) );
         c->handle_message( msg );
      }

      void operator()( const peer_auth_message& msg ) const {
         peer_dlog( p2p_msg_log, c, "handle peer_auth_message" );
         c->handle_message( msg );
      }
   };

   template<typename Function>
   bool connections_manager::any_of_supplied_peers( Function&& f ) const {
      std::shared_lock g( connections_mtx );
      return std::any_of(supplied_peers.begin(), supplied_peers.end(), std::forward<Function>(f));
   }

   template<typename Function>
   void connections_manager::for_each_connection( Function&& f ) const {
      std::shared_lock g( connections_mtx );
      auto& index = connections.get<by_host>();
      for( const connection_detail& cd : index ) {
         f(cd.c);
      }
   }

   template<typename Function>
   void connections_manager::for_each_block_connection( Function&& f ) const {
      std::shared_lock g( connections_mtx );
      auto& index = connections.get<by_host>();
      for( const connection_detail& cd : index ) {
         if (cd.c->is_blocks_connection()) {
            f(cd.c);
         }
      }
   }

   template <typename UnaryPredicate>
   bool connections_manager::any_of_connections(UnaryPredicate&& p) const {
      std::shared_lock g(connections_mtx);
      auto& index = connections.get<by_host>();
      for( const connection_detail& cd : index ) {
         if (p(cd.c))
            return true;
      }
      return false;
   }

   template <typename UnaryPredicate>
   bool connections_manager::any_of_block_connections(UnaryPredicate&& p) const {
      std::shared_lock g( connections_mtx );
      auto& index = connections.get<by_host>();
      for( const connection_detail& cd : index ) {
         if( cd.c->is_blocks_connection() ) {
            if (p(cd.c))
              return true;
         }
      }
      return false;
   }

   //---------------------------------------------------------------------------

   struct on_fork_t {
         bool on_fork = true;
         bool unknown = true;
      };
   on_fork_t block_on_fork(const block_id_type& id) { // thread safe
      auto id_num = block_header::num_from_id(id);
      bool on_fork = false;
      bool unknown_block = true;
      try {
         const controller& cc = my_impl->chain_plug->chain();
         std::optional<block_id_type> my_id = cc.fork_block_id_for_num( id_num ); // thread-safe
         unknown_block = !my_id;
         on_fork = my_id != id;
      } catch( ... ) {
      }
      return { on_fork, unknown_block };
   }

   namespace {
      /// True when id is this node's block at its number and that number is at or below the fork database root, so
      /// the block is irreversible here. False when the number is above the root, or the id there differs or is not
      /// known. Thread safe.
      bool is_irreversible_block( const block_id_type& id ) {
         try {
            const controller& cc = my_impl->chain_plug->chain();
            if( !cc.fork_db_has_root() )
               return false;
            const block_num_type num = block_header::num_from_id( id );
            if( num > cc.fork_db_root().block_num() )
               return false;
            const std::optional<block_id_type> my_id = cc.fork_block_id_for_num( num ); // thread-safe
            return my_id == id;
         } catch( ... ) {
            return false;
         }
      }
   } // namespace

   connection::connection( const string& endpoint, const string& this_address )
      : peer_addr( endpoint ),
        block_sync_limiter( block_sync_rate_limiter::unlimited_rate, std::chrono::steady_clock::now() ),
        strand( boost::asio::make_strand(my_impl->thread_pool.get_executor()) ),
        socket( new tcp::socket( strand ) ),
        log_p2p_address( endpoint ),
        connection_id( ++my_impl->current_connection_id ),
        sync_response_expected_timer( my_impl->thread_pool.get_executor() ),
        last_handshake_recv(),
        last_handshake_send(),
        p2p_address( endpoint )
   {
      auto [host, port, type] = net_utils::split_host_port_type(this_address);
      // do not include type in listen_address to avoid peer setting type on connection
      listen_address = net_utils::join_host_port(host, port);
      set_connection_type( peer_address() );
      my_impl->mark_configured_bp_connection(this);
      reset_peer_authentication_state();
      fc_ilog( p2p_conn_log, "created connection - {} to {}", connection_id, endpoint );
   }

   connection::connection(tcp::socket&& s, const string& listen_address, size_t block_sync_rate_limit)
      : peer_addr(),
        block_sync_limiter( block_sync_rate_limit, std::chrono::steady_clock::now() ),
        strand( s.get_executor() ),
        socket( new tcp::socket( std::move(s) ) ),
        listen_address( listen_address ),
        connection_id( ++my_impl->current_connection_id ),
        sync_response_expected_timer( my_impl->thread_pool.get_executor() ),
        last_handshake_recv(),
        last_handshake_send()
   {
      /// The locally configured address type is authoritative; a peer's advertised address may only narrow it later.
      set_connection_type( listen_address );
      reset_peer_authentication_state();
      fc_dlog( p2p_conn_log, "new connection - {} object created for peer {}:{} from listener {}",
               connection_id, log_remote_endpoint_ip, log_remote_endpoint_port, listen_address );
   }

   void connection::update_endpoints(const tcp::endpoint& endpoint) {
      boost::system::error_code ec;
      boost::system::error_code ec2;
      auto rep = endpoint == tcp::endpoint() ? socket->remote_endpoint(ec) : endpoint;
      auto lep = socket->local_endpoint(ec2);
      remote_endpoint_port = ec ? 0 : rep.port();
      log_remote_endpoint_ip = ec ? unknown : rep.address().to_string();
      log_remote_endpoint_port = ec ? unknown : std::to_string(rep.port());
      local_endpoint_ip = ec2 ? unknown : lep.address().to_string();
      local_endpoint_port = ec2 ? unknown : std::to_string(lep.port());
      fc::lock_guard g_conn( conn_mtx );
      remote_endpoint_ip = log_remote_endpoint_ip;
      if(!ec) {
         remote_endpoint_ip_array = net_utils::to_mapped_v6(rep.address()).to_bytes();
      }
      else {
         fc_dlog( p2p_conn_log, "unable to retrieve remote endpoint for local {}:{}", local_endpoint_ip, local_endpoint_port);
         remote_endpoint_ip_array = boost::asio::ip::address_v6().to_bytes();
      }
   }

   // called from connection strand
   void connection::set_connection_type( const std::string& peer_add ) {
      if (std::get<0>(net_utils::split_host_port_type( peer_add )).empty()) {
         fc_dlog( p2p_conn_log, "Invalid address: {}", peer_add);
         return;
      }

      const auto new_type = net_utils::type_from_address(peer_add);
      if( new_type == net_utils::connection_type::both ) {
         fc_dlog( p2p_conn_log, "Setting connection - {} type for: {} to both transactions and blocks",
                  connection_id, peer_add );
      } else if( new_type == net_utils::connection_type::transactions_only ) {
         fc_dlog( p2p_conn_log, "Setting connection - {} type for: {} to transactions only", connection_id, peer_add );
      } else if( new_type == net_utils::connection_type::blocks_only ) {
         fc_dlog( p2p_conn_log, "Setting connection - {} type for: {} to blocks only", connection_id, peer_add );
      }
      conn_type = new_type;
   }

   // called from connection strand
   void connection::set_peer_connection_type( const std::string& peer_add ) {
      // peer p2p-listen-endpoint received via handshake may indicate they do not want trx or blocks
      auto [host, port, type] = net_utils::split_host_port_type(peer_add);
      if (host.empty()) {
         fc_dlog( p2p_conn_log, "Invalid peer address: {}", peer_add);
         return;
      }

      const auto current_type = conn_type.load();
      const auto new_type = net_utils::narrow_connection_type(current_type, peer_add);
      if( type.empty() ) {
         // peer asked for both, continue with p2p-peer-address type
      } else if( type == net_utils::trx_connection_type ) {
         // only switch to trx if p2p-peer-address didn't specify a connection type
         if (current_type == net_utils::connection_type::both) {
            fc_dlog( p2p_conn_log, "Setting peer connection - {} type for: {} to transactions only",
                     connection_id, peer_add );
         }
      } else if( type == net_utils::blk_connection_type ) {
         // only switch to blocks if p2p-peer-address didn't specify a connection type
         if (current_type == net_utils::connection_type::both) {
            fc_dlog( p2p_conn_log, "Setting peer connection - {} type for: {} to blocks only",
                     connection_id, peer_add );
         }
      } else {
         fc_dlog( p2p_conn_log, "Unknown peer connection - {} type: {}, for {}", connection_id, type, peer_add );
         return;
      }
      if( new_type != current_type ) {
         conn_type = new_type;
      }
   }

   std::string connection::state_str(connection_state s) {
      switch (s) {
      case connection_state::connecting:
         return "connecting";
      case connection_state::connected:
         return "connected";
      case connection_state::closing:
         return "closing";
      case connection_state::closed:
         return "closed";
      }
      return "unknown";
   }

   void connection::set_state(connection_state s) {
      auto curr = state();
      if (curr == s)
         return;
      if (s == connection_state::connected && curr != connection_state::connecting)
         return;
      fc_dlog(p2p_conn_log, "old connection - {} state {} becoming {}", connection_id, state_str(curr), state_str(s));

      conn_state = s;
   }

   void connection::reset_peer_authentication_state() {
      peer_authenticated.store(my_impl->initial_peer_authenticated(), std::memory_order_relaxed);
      peer_session_established.store(false, std::memory_order_relaxed);
   }

   void connection::clear_benign_no_retry() {
      const go_away_reason reason = no_retry;
      if( reason == go_away_reason::benign_other || reason == go_away_reason::duplicate )
         no_retry = go_away_reason::no_reason;
   }

   connection_status connection::get_status()const {
      connection_status stat;
      stat.connection_id = connection_id;
      stat.peer_score = get_peer_score();
      stat.connecting = state() == connection_state::connecting;
      stat.syncing = peer_syncing_from_us;
      stat.is_bp_peer = bp_connection != bp_connection_type::non_bp;
      stat.is_bp_gossip_peer = bp_connection == bp_connection_type::bp_gossip;
      stat.is_socket_open = socket_is_open();
      stat.is_blocks_only = is_blocks_only_connection();
      stat.is_transactions_only = is_transactions_only_connection();
      stat.last_vote_received = last_vote_received;
      fc::lock_guard g( conn_mtx );
      stat.peer = peer_addr;
      stat.remote_ip = log_remote_endpoint_ip;
      stat.remote_port = log_remote_endpoint_port;
      stat.last_handshake = last_handshake_recv;
      return stat;
   }

   // called from connection strand
   bool connection::start_session() {
      verify_strand_in_this_thread( strand, __func__, __LINE__ );

      update_endpoints();
      boost::system::error_code ec;
      socket->set_option( boost::asio::ip::tcp::no_delay{true}, ec );
      if (!ec) socket->set_option(boost::asio::socket_base::send_buffer_size{1024*1024}, ec);
      if (!ec) socket->set_option(boost::asio::socket_base::receive_buffer_size{1024*1024}, ec);
      if( ec ) {
         peer_wlog( p2p_conn_log, this, "connection failed (set_option): {}", ec.message() );
         close();
         return false;
      } else {
         peer_dlog( p2p_conn_log, this, "connected" );
         socket_open = true;
         connection_start_time = get_time();
         session_start_time = std::chrono::steady_clock::now();
         fc::rand_bytes( auth_nonce.data(), auth_nonce.data_size() );
         reset_peer_authentication_state();
         start_read_message();
         return true;
      }
   }

   // thread safe, all atomics
   bool connection::connected() const {
      return socket_is_open() && state() == connection_state::connected;
   }

   bool connection::closed() const {
      return !socket_is_open()
             || state() == connection_state::closing
             || state() == connection_state::closed;
   }

   // thread safe, all atomics
   bool connection::current() const {
      return (connected() && !peer_syncing_from_us && peer_authenticated);
   }

   // thread safe
   bool connection::should_sync_from(uint32_t sync_next_expected_num, uint32_t sync_known_fork_db_root_num, uint32_t sync_fetch_span) const {
      fc_dlog(p2p_conn_log, "id: {} blocks conn: {} current: {} socket_open: {} syncing from us: {} state: {} peer_start_block: {} peer_fhead: {} ping: {}us no_retry: {}",
              connection_id, is_blocks_connection(),
              current(), socket_is_open(), peer_syncing_from_us.load(), state_str(state()),
              peer_start_block_num.load(), peer_fork_db_head_block_num.load(), get_peer_ping_time_ns()/1000, reason_str(no_retry));
      if (is_blocks_connection() && current()) {
         if (no_retry == go_away_reason::no_reason) {
            if (peer_start_block_num <= sync_next_expected_num) { // has blocks we want
               auto needed_end = std::min(sync_next_expected_num + sync_fetch_span, sync_known_fork_db_root_num);
               if (peer_fork_db_head_block_num >= needed_end) { // has blocks
                  return true;
               }
            }
         }
      }
      return false;
   }

   // called from connection strand
   void connection::flush_queues() {
      buffer_queue.clear_write_queue();
      fc::lock_guard g_conn( conn_mtx );
      last_handshake_send = handshake_send_record();
   }

   void connection::close( bool reconnect, bool shutdown ) {
      set_state(connection_state::closing);
      boost::asio::post(strand, [self = shared_from_this(), reconnect, shutdown]() {
         self->_close( reconnect, shutdown );
      });
   }

   // called from connection strand
   void connection::_close( bool reconnect, bool shutdown ) {
      const bool was_open = socket_is_open();
      if (was_open)
         peer_ilog(p2p_conn_log, this, "closing");
      else
         peer_dlog(p2p_conn_log, this, "close called on already closed socket");
      socket_open = false;
      boost::system::error_code ec;
      socket->shutdown( tcp::socket::shutdown_both, ec );
      socket->close( ec );
      socket.reset( new tcp::socket( my_impl->thread_pool.get_executor() ) );
      socket_dialed = false;
      flush_queues();
      peer_syncing_from_us = false;
      block_status_monitor_.reset();
      bp_gossip_rate_limiter.reset();
      unreached_block_limiter.reset();
      ++consecutive_immediate_connection_close;
      {
         fc::lock_guard g_conn( conn_mtx );
         last_handshake_recv = handshake_message();
         last_handshake_send = handshake_send_record();
         last_close = fc::time_point::now();
         conn_node_id = fc::sha256();
         last_block_nack_request_message_id = block_id_type{};
      }
      auth_nonce = fc::sha256();
      peer_auth_nonce = fc::sha256();
      reset_peer_authentication_state();
      peer_fork_db_root_num.store( 0, std::memory_order_relaxed );
      peer_ping_time_ns = std::numeric_limits<decltype(peer_ping_time_ns)::value_type>::max();
      peer_requested.reset();
      sent_handshake_count = 0;
      if( !shutdown) my_impl->sync_master->sync_reset_fork_db_root_num( shared_from_this(), true );
      cancel_sync_wait();
      sync_first_requested_block = 0;
      sync_last_requested_block = 0;
      org = std::chrono::nanoseconds{0};
      latest_msg_time = std::chrono::steady_clock::time_point::min();
      latest_blk_time = std::chrono::steady_clock::time_point::min();
      session_start_time = std::chrono::steady_clock::time_point::min();
      set_state(connection_state::closed);
      block_sync_limiter.reset( std::chrono::steady_clock::now() );
      block_sync_throttle_timer.cancel();
      block_sync_throttle_timer_armed = false;
      block_sync_throttling = false;
      last_vote_received = time_point{};
      if( !shutdown ) my_impl->chain_plug->chain().notify_vote_connection_closed( connection_id );
      consecutive_blocks_nacks = 0;
      last_block_nack = block_id_type{};
      bp_connection = bp_connection_type::non_bp;
      go_away_queued = false;

      // if this connection recently received a block, or none has been received yet, reset all connection block nacks
      if (was_open && last_received_block_time.load() >= my_impl->last_block_received_time.load() - fc::seconds(3)) {
         sync_manager::send_block_nack_resets();
      }

      if( reconnect && !shutdown && !incoming() ) {
         my_impl->connections.start_conn_timer( std::chrono::milliseconds( 100 ),
                                                connection_wptr(),
                                                connections_manager::timer_type::check );
      }
   }

   // called from connection strand
   void connection::blk_send_branch( const block_id_type& msg_head_id ) {
      uint32_t head_num = my_impl->get_fork_db_head_num();

      peer_dlog(p2p_blk_log, this, "head_num = {}", head_num);
      if(head_num == 0) {
         peer_status_notice note;
         enqueue(note);
         return;
      }

      if( p2p_blk_log.is_enabled( fc::log_level::debug ) ) {
         fc::unique_lock g_conn( conn_mtx );
         if( last_handshake_recv.generation >= 1 ) {
            peer_dlog( p2p_blk_log, this, "maybe truncating branch at = {}:{}",
                       block_header::num_from_id(last_handshake_recv.fork_db_head_id), last_handshake_recv.fork_db_head_id );
         }
      }
      const auto fork_db_root_num = peer_fork_db_root_num.load( std::memory_order_relaxed );
      if( fork_db_root_num == 0 ) {
         // Peer handshake not yet received; send our handshake so the peer can establish
         // our fork_db_root_num and retry the sync exchange with proper state.
         peer_dlog( p2p_blk_log, this, "block_request received before peer handshake, sending handshake" );
         send_handshake();
         return;
      }

      auto msg_head_num = block_header::num_from_id(msg_head_id);
      if (msg_head_num == 0) {
         blk_send_branch( msg_head_num, fork_db_root_num, head_num, peer_sync_state::sync_t::peer_catchup );
         return;
      }

      auto [on_fork, unknown_block] = block_on_fork(msg_head_id);
      if( unknown_block ) {
         peer_ilog( p2p_blk_log, this, "Peer asked for unknown block {}, sending: benign_other go away", msg_head_num );
         adjust_peer_score(peer_scoring::benign_close);
         no_retry = go_away_reason::benign_other;
         enqueue( go_away_message{ go_away_reason::benign_other } );
      } else {
         // if peer on fork, start at their last fork_db_root_num, otherwise we can start at msg_head+1
         if (on_fork)
            msg_head_num = 0;
         blk_send_branch( msg_head_num, fork_db_root_num, head_num, peer_sync_state::sync_t::peer_catchup );
      }
   }

   // called from connection strand
   void connection::blk_send_branch_from_nack_request( const block_id_type& msg_head_id, const block_id_type& req_id ) {
      auto [on_fork, unknown_block] = block_on_fork(msg_head_id);
      uint32_t head_num = my_impl->get_fork_db_head_num();
      // peer head might be unknown if our LIB has moved past it, so if unknown then just send the requested block
      if (on_fork) { // send from lib if we know they are on a fork
         // a more complicated better approach would be to find where the fork branches and send from there, for now use lib
         uint32_t fork_db_root_num = my_impl->get_fork_db_root_num();
         // --fork_db_root_num since blk_send_branch adds one to the request, and we want to start at fork_db_root_num
         blk_send_branch( --fork_db_root_num, 0, head_num, peer_sync_state::sync_t::block_nack);
      } else {
         auto msg_req_num = block_header::num_from_id(req_id);
         // --msg_req_num since blk_send_branch adds one to the request, and we need to start at msg_req_num
         blk_send_branch( --msg_req_num, 0, head_num, peer_sync_state::sync_t::block_nack );
      }
   }

   // called from connection strand
   void connection::blk_send_branch( uint32_t msg_head_num, uint32_t fork_db_root_num, uint32_t head_num, peer_sync_state::sync_t sync_type) {
      if( !peer_requested ) {
         auto last = msg_head_num != 0 ? msg_head_num : fork_db_root_num;
         peer_requested = peer_sync_state( last+1, head_num, last, sync_type );
      } else {
         auto last = msg_head_num != 0 ? msg_head_num : std::min( peer_requested->last, fork_db_root_num );
         uint32_t end = std::max( peer_requested->end_block, head_num );
         if (peer_requested->start_block <= last+1 && peer_requested->end_block >= end)
            return; // nothing to do, send in progress
         peer_requested = peer_sync_state( last+1, end, last, sync_type );
      }
      if( peer_requested->valid() ) {
         peer_ilog( p2p_blk_log, this, "enqueue {} {} - {}",
                    sync_type, peer_requested->start_block, peer_requested->end_block );
         enqueue_sync_block();
      } else {
         peer_ilog( p2p_blk_log, this, "nothing to enqueue" );
         peer_requested.reset();
      }
   }

   void connection::send_handshake( handshake_send mode ) {
      if (closed())
         return;
      boost::asio::post(strand, [c = shared_from_this(), mode]() {
         // the connection can close after the check above; a handshake counted now would make the next session's
         // first handshake generation 2
         if (c->closed())
            return;
         fc::unique_lock g_conn( c->conn_mtx );
         handshake_message hello;
         if( !c->populate_handshake( hello ) )
            return;
         const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
         if( mode == handshake_send::skip_repeat &&
             handshake_repeats_last( hello, c->last_handshake_recv, c->last_handshake_send, now,
                                     handshake_repeat_window ) ) {
            const int16_t last_generation = c->last_handshake_send.sent.generation;
            g_conn.unlock();
            peer_dlog( p2p_msg_log, c, "Not sending handshake, unchanged since generation {}, froot {}, fhead {}",
                       last_generation,
                       block_header::num_from_id(hello.fork_db_root_id),
                       block_header::num_from_id(hello.fork_db_head_id) );
            return;
         }
         static_assert( std::is_same_v<decltype( c->sent_handshake_count ), int16_t>, "INT16_MAX based on int16_t" );
         if( c->sent_handshake_count == INT16_MAX ) c->sent_handshake_count = 1; // do not wrap
         hello.generation = ++c->sent_handshake_count;
         c->last_handshake_send =
            handshake_send_record{ .sent = hello, .peer_last = c->last_handshake_recv, .time = now };
         g_conn.unlock();
         peer_dlog( p2p_msg_log, c, "Sending handshake generation {}, froot {}, fhead {}, id {}",
                    hello.generation,
                    block_header::num_from_id(hello.fork_db_root_id),
                    block_header::num_from_id(hello.fork_db_head_id),
                    hello.fork_db_head_id.short_id() );
         c->enqueue( hello );
      });
   }

   // called from connection strand
   void connection::check_heartbeat( std::chrono::steady_clock::time_point current_time ) {
      // Close a peer that has not completed its handshake, and its authentication when required, a heartbeat timeout
      // into its session, whether or not it sent anything. benign_other leaves it to be redialed: a timeout says
      // nothing about its key (bad keys are rejected on receipt).
      const bool handshake_done = peer_session_established.load(std::memory_order_relaxed);
      if( !(handshake_done && peer_authenticated.load(std::memory_order_relaxed)) &&
          peer_auth::session_grace_expired(session_start_time, current_time, hb_timeout) ) {
         if( go_away_queued ) { // and still not written, as when the peer does not read
            peer_wlog( p2p_conn_log, this, "go away not sent, closing" );
            close( !incoming() );
            return;
         }
         peer_wlog( p2p_conn_log, this, "Peer did not {} in time ({}ms), closing",
                    handshake_done ? "authenticate" : "complete its handshake", hb_timeout.count() );
         no_retry = go_away_reason::benign_other;
         enqueue( go_away_message{go_away_reason::benign_other} );
         return;
      }
      if( latest_msg_time > std::chrono::steady_clock::time_point::min() ) {
         if( current_time > latest_msg_time + hb_timeout ) {
            adjust_peer_score(peer_scoring::heartbeat_timeout);
            no_retry = go_away_reason::benign_other;
            if( !incoming() ) {
               peer_wlog(p2p_conn_log, this, "heartbeat timed out for peer address");
               close(true);
            } else {
               peer_wlog(p2p_conn_log, this, "heartbeat timed out");
               close(false);
            }
            return;
         }
         if (!my_impl->sync_master->syncing_from_peer()) {
            const std::chrono::milliseconds timeout = std::max(hb_timeout/2, 2*std::chrono::milliseconds(config::block_interval_ms));
            if (std::chrono::steady_clock::now() > latest_blk_time + timeout) {
               peer_wlog(p2p_conn_log, this, "half heartbeat timed out, sending handshake");
               send_handshake();
               return;
            }
         }

      }

      decay_peer_score();

      org = std::chrono::nanoseconds{0};
      send_time();
   }

   // called from connection strand
   void connection::send_time() {
      if (org == std::chrono::nanoseconds{0}) { // do not send if there is already a time loop in progress
         org = get_time();
         // xpkt.org == 0 means we are initiating a ping. Actual origin time is in xpkt.xmt.
         time_message xpkt{
            .org = 0,
            .rec = 0,
            .xmt = org.count(),
            .dst = 0 };
         peer_dlog(p2p_msg_log, this, "send init time_message: {}", xpkt);
         enqueue(xpkt);
      }
   }

   // called from connection strand
   void connection::send_time(const time_message& msg) {
      time_message xpkt{
         .org = msg.xmt,
         .rec = msg.dst,
         .xmt = get_time().count(),
         .dst = 0 };
      peer_dlog( p2p_msg_log, this, "send time_message: {}, org: {}", xpkt, org.count() );
      enqueue(xpkt);
   }

   // called from connection strand
   void connection::log_send_buffer_stats() const {
      if (!p2p_conn_log.is_enabled(fc::log_level::debug))
         return;

      boost::system::error_code ec;
      boost::asio::socket_base::send_buffer_size max_send_buffer_size{};
      socket->get_option(max_send_buffer_size, ec);
      if (ec) {
         peer_dlog(p2p_conn_log, this, "Error getting bytes in send buffer: {}", ec.what());
         return;
      }

#if __has_include(<sys/ioctl.h>)
      auto sockfd = socket->native_handle();
      int bytes_in_send_buffer;
      if (ioctl(sockfd, TIOCOUTQ, &bytes_in_send_buffer) == -1) {
         peer_dlog(p2p_conn_log, this, "Error getting bytes in send buffer: {}", strerror(errno));
      } else {
         // bytes_in_send_buffer now holds the number of bytes currently in the send buffer
         // to get available space, subtract this from the send_buffer_size (SO_SNDBUF) value
         auto available_send_buffer_space = max_send_buffer_size.value() - bytes_in_send_buffer;
         peer_dlog(p2p_conn_log, this, "send buffer: {} bytes, max send buffer: {} bytes, available: {} bytes",
                   bytes_in_send_buffer, max_send_buffer_size.value(), available_send_buffer_space);
      }
#else
      peer_dlog(p2p_conn_log, this, "max send buffer: {} bytes", max_send_buffer_size.value());
#endif
   }

   // called from connection strand
   void connection::queue_write(msg_type_t net_msg,
                                std::optional<block_num_type> block_num,
                                queued_buffer::queue_t queue,
                                const send_buffer_type& buff,
                                go_away_reason close_after_send) {
      auto result = buffer_queue.add_write_queue( net_msg, queue, buff, connection_id, close_after_send, block_num );
      if( !result.ok ) {
         peer_wlog( p2p_conn_log, this, "write_queue full {} bytes, giving up on connection", buffer_queue.write_queue_size() );
         close();
         return;
      }
      do_queue_write(block_num);
   }

   // called from any thread; adds to write queue and conditionally posts a drain
   void connection::queue_write_mt(msg_type_t net_msg,
                                   queued_buffer::queue_t queue,
                                   const send_buffer_type& buff,
                                   go_away_reason close_after_send) {
      auto result = buffer_queue.add_write_queue( net_msg, queue, buff, connection_id, close_after_send, std::nullopt );
      if( !result.ok ) {
         boost::asio::post(strand, [c = shared_from_this()]() {
            fc_dlog( p2p_conn_log, "write_queue full {} bytes, giving up on connection - {}",
                       c->buffer_queue.write_queue_size(), c->connection_id );
            c->close();
         });
         return;
      }
      if( result.needs_drain ) {
         if( buffer_queue.try_claim_drain() ) {
            boost::asio::post(strand, [c = shared_from_this()]() {
               c->buffer_queue.release_drain();
               c->do_queue_write(std::nullopt);
            });
         }
      }
   }

   // called from connection strand
   void connection::do_queue_write(std::optional<block_num_type> block_num) {
      if( !buffer_queue.ready_to_send(connection_id) ) {
         if (block_num) {
            peer_dlog(p2p_conn_log, this, "connection currently sending, queueing block {}", *block_num);
         }
         return;
      }
      if (closed()) {
         peer_dlog(p2p_conn_log, this, "connection closed, not sending queued write");
         return;
      }

      small_buf_vector bufs;
      buffer_queue.fill_out_buffer( bufs );

      log_send_buffer_stats();

      boost::asio::async_write( *socket, bufs,
         boost::asio::bind_executor( strand, [c=shared_from_this(), socket=socket]( boost::system::error_code ec, std::size_t w ) {
         try {
            peer_dlog(p2p_conn_log, c, "async write complete");
            // May have closed connection and cleared buffer_queue
            if (!c->socket->is_open() && c->socket_is_open()) { // if socket_open then close not called
               peer_ilog(p2p_conn_log, c, "async write socket closed before callback");
               c->buffer_queue.clear_out_queue(c.get(), ec, w);
               c->close();
               return;
            }
            if (socket != c->socket ) { // different socket, c must have created a new socket, make sure previous is closed
               peer_ilog( p2p_conn_log, c, "async write socket changed before callback");
               c->buffer_queue.clear_out_queue(c.get(), ec, w);
               boost::system::error_code ignore_ec;
               socket->shutdown( tcp::socket::shutdown_both, ignore_ec );
               socket->close( ignore_ec );
               return;
            }

            if( ec ) {
               if( ec.value() != boost::asio::error::eof ) {
                  peer_wlog( p2p_conn_log, c, "Error sending to peer: {}", ec.message() );
               } else {
                  peer_wlog( p2p_conn_log, c, "connection closure detected on write" );
               }
               c->close();
               return;
            }
            c->bytes_sent += w;
            c->last_bytes_sent = c->get_time();

            c->buffer_queue.clear_out_queue(c.get(), ec, w);

            c->enqueue_sync_block();
            c->do_queue_write(std::nullopt);
         } catch ( const std::bad_alloc& ) {
           throw;
         } catch ( const boost::interprocess::bad_alloc& ) {
           throw;
         } catch( const fc::exception& ex ) {
            peer_elog( p2p_conn_log, c, "fc::exception in do_queue_write: {}", ex.to_string() );
         } catch( const std::exception& ex ) {
            peer_elog( p2p_conn_log, c, "std::exception in do_queue_write: {}", ex.what() );
         } catch( ... ) {
            peer_elog( p2p_conn_log, c, "Unknown exception in do_queue_write" );
         }
      }));
   }

   // called from connection strand
   void connection::cancel_sync() {
      peer_dlog( p2p_blk_log, this, "cancel sync_wait, write queue size {} bytes", buffer_queue.write_queue_size() );
      cancel_sync_wait();
      sync_first_requested_block = 0;
      sync_last_requested_block = 0;
      flush_queues();
      peer_ilog(p2p_blk_log, this, "sending empty request but not calling sync wait");
      enqueue( ( sync_request_message ) {0,0} );
   }

   // called from connection strand
   bool connection::throttle_block_sync() {
      if( block_sync_throttle_timer_armed )
         return true;
      block_sync_limiter.refill( std::chrono::steady_clock::now() );
      if( block_sync_limiter.may_send() ) {
         block_sync_throttling = false;
         return false;
      }
      const std::chrono::microseconds delay = block_sync_limiter.refill_delay();
      peer_dlog( p2p_blk_log, this, "throttling block sync, allowance {} bytes at {} bytes/sec, resuming in {}us",
                 block_sync_limiter.allowance(), block_sync_limiter.limit_bytes_per_sec(), delay.count() );
      block_sync_throttling = true;
      block_sync_throttle_timer_armed = true;
      block_sync_throttle_timer.expires_after( delay );
      block_sync_throttle_timer.async_wait( boost::asio::bind_executor( strand,
         [c = shared_from_this()]( const boost::system::error_code& ec ) {
            if( ec ) // cancelled by _close, which clears block_sync_throttle_timer_armed
               return;
            c->block_sync_throttle_timer_armed = false;
            c->enqueue_sync_block();
         } ) );
      return true;
   }

   // called from connection strand
   bool connection::enqueue_sync_block() {
      if( !peer_requested ) {
         return false;
      } else {
         peer_dlog( p2p_blk_log, this, "enqueue sync block {}", peer_requested->last + 1 );
      }
      uint32_t num = peer_requested->last + 1;

      // Never let sync push the write queue past its cap (start_read_message closes there); the pending write retries.
      const uint32_t write_queue_size = buffer_queue.write_queue_size();
      if( sync_batch_must_defer( write_queue_size ) ) {
         peer_dlog( p2p_blk_log, this, "defer enqueue sync block {}, write queue size {} bytes", num, write_queue_size );
         return false;
      }

      // The rate limit applies while the peer syncs from us, and charges every block sent under it.
      const bool rate_limited = !block_sync_limiter.unlimited() && peer_syncing_from_us;
      if( rate_limited ) {
         if( throttle_block_sync() )
            return false;
      } else if( !block_sync_throttle_timer_armed ) {
         block_sync_throttling = false;
      }

      // Compute batch size: min of remaining blocks and batch limit, further bounded to def_sync_fetch_batch_max_bytes
      uint32_t remaining = peer_requested->end_block - num + 1;
      uint32_t batch_count = std::min(remaining, def_sync_fetch_batch_size);
      // Under the rate limit, fetch no more than the allowance, which throttle_block_sync left positive; the first
      // block is fetched regardless.
      uint64_t batch_max_bytes = def_sync_fetch_batch_max_bytes;
      if( rate_limited ) {
         const int64_t allowance = std::max<int64_t>( block_sync_limiter.allowance(), 1 );
         batch_max_bytes = std::min( batch_max_bytes, static_cast<uint64_t>( allowance ) );
      }

      controller& cc = my_impl->chain_plug->chain();
      std::vector<std::vector<char>> blocks;
      try {
         blocks = cc.fetch_serialized_blocks_by_number( num, batch_count, batch_max_bytes ); // thread-safe
      } FC_LOG_AND_DROP();

      if( !blocks.empty() ) {
         for (uint32_t i = 0; i < blocks.size(); ++i) {
            uint32_t block_num = num + i;

            // Discard the rest of the batch once the limit holds; the timer resumes at peer_requested->last + 1
            if( rate_limited && i > 0 && throttle_block_sync() ) {
               break;
            }

            const size_t sent = enqueue_block( blocks[i], block_num, queued_buffer::queue_t::block_sync );
            block_sync_total_bytes_sent += sent;
            if( rate_limited ) {
               block_sync_limiter.charge( sent, std::chrono::steady_clock::now() );
            }
            ++peer_requested->last;

            if(block_num == peer_requested->end_block) {
               peer_requested.reset();
               peer_dlog( p2p_blk_log, this, "completing enqueue_sync_block {}", block_num );
               break;
            }
         }
      } else if (peer_requested->sync_type == peer_sync_state::sync_t::peer_catchup || peer_requested->sync_type == peer_sync_state::sync_t::block_nack) {
         // Do not have the block, likely because in the middle of a fork-switch. A fork-switch will send out
         // block_notice_message for the new blocks. Ignore, similar to the ignore in blk_send_branch().
         peer_ilog( p2p_blk_log, this, "enqueue block sync, unable to fetch block {}, resetting peer request", num );
         peer_requested.reset(); // unable to provide requested blocks
      } else {
         peer_ilog( p2p_blk_log, this, "enqueue peer sync, unable to fetch block {}, sending benign_other go away", num );
         adjust_peer_score(peer_scoring::benign_close);
         peer_requested.reset(); // unable to provide requested blocks
         no_retry = go_away_reason::benign_other;
         enqueue( go_away_message{ go_away_reason::benign_other } );
      }
      return true;
   }

   //------------------------------------------------------------------------

   // called from connection strand
   void connection::enqueue( const net_message& m ) {
      verify_strand_in_this_thread( strand, __func__, __LINE__ );
      go_away_reason close_after_send = go_away_reason::no_reason;
      if (std::holds_alternative<go_away_message>(m)) {
         close_after_send = std::get<go_away_message>(m).reason;
         go_away_queued = true;
      }

      buffer_factory buff_factory;
      const auto& send_buffer = buff_factory.get_send_buffer( m );
      enqueue_buffer( to_msg_type_t(m.index()), std::nullopt, queued_buffer::queue_t::general, send_buffer, close_after_send );
   }

   // called from connection strand
   size_t connection::enqueue_block( const std::vector<char>& b, uint32_t block_num, queued_buffer::queue_t queue ) {
      peer_dlog( p2p_blk_log, this, "enqueue block {}", block_num );
      verify_strand_in_this_thread( strand, __func__, __LINE__ );

      block_buffer_factory buff_factory;
      const auto& sb = buff_factory.get_send_buffer( b );
      latest_blk_time = std::chrono::steady_clock::now();
      enqueue_buffer( msg_type_t::signed_block, block_num, queue, sb, go_away_reason::no_reason);
      return sb->size();
   }

   // called from connection strand
   void connection::enqueue_buffer( msg_type_t net_msg,
                                    std::optional<block_num_type> block_num, // only valid for net_msg == signed_block variant which
                                    queued_buffer::queue_t queue,
                                    const send_buffer_type& send_buffer,
                                    go_away_reason close_after_send)
   {
      queue_write(net_msg, block_num, queue, send_buffer, close_after_send);
   }

   // thread safe
   void connection::cancel_sync_wait() {
      fc::lock_guard g( sync_response_expected_timer_mtx );
      sync_response_expected_timer.cancel();
   }

   // called from connection strand
   void connection::answer_block_at_or_below_root( const block_id_type& blk_id ) {
      send_block_nack( blk_id );
      cancel_sync_wait();
   }

   // thread safe
   void connection::sync_wait() {
      connection_ptr c(shared_from_this());
      fc::lock_guard g( sync_response_expected_timer_mtx );
      sync_response_expected_timer.expires_after( my_impl->resp_expected_period );
      my_impl->sync_master->sync_wait(c);
      sync_response_expected_timer.async_wait(
            boost::asio::bind_executor( c->strand, [c]( boost::system::error_code ec ) {
               my_impl->sync_master->sync_timeout(c, ec);
            } ) );
   }

   // called from connection strand
   void connection::request_sync_blocks(uint32_t start, uint32_t end) {
      sync_first_requested_block = start;
      sync_last_requested_block = end;
      sync_request_message srm = {start,end};
      enqueue( net_message(srm) );
      peer_dlog(p2p_blk_log, this, "calling sync_wait, sync_request_message {} - {}", start, end);
      sync_wait();
   }

   //-----------------------------------------------------------
   void block_status_monitor::reset() {
      in_accepted_state_ = true;
      events_ = 0;
   }

   void block_status_monitor::rejected() {
      const auto now = fc::time_point::now();

      // in rejected state
      if(!in_accepted_state_) {
         const auto elapsed = now - window_start_;
         if( elapsed < window_size_ ) {
            return;
         }
         ++events_;
         window_start_ = now;
         return;
      }

      // switching to rejected state
      in_accepted_state_ = false;
      window_start_ = now;
      events_ = 0;
   }
   //-----------------------------------------------------------

    sync_manager::sync_manager( uint32_t span, uint32_t sync_peer_limit, uint32_t min_blocks_distance )
      :sync_known_fork_db_root_num( 0 )
      ,sync_last_requested_num( 0 )
      ,sync_next_expected_num( 1 )
      ,sync_source()
      ,sync_fetch_span( span )
      ,sync_peer_limit( sync_peer_limit )
      ,sync_state(in_sync)
      ,min_blocks_distance(min_blocks_distance)
   {
   }

   constexpr auto sync_manager::stage_str(stages s) {
    switch (s) {
    case in_sync : return "in sync";
    case lib_catchup: return "lib catchup";
    case head_catchup : return "head catchup";
    default : return "unkown";
    }
  }

   bool sync_manager::set_state(stages newstate) {
      if( sync_state == newstate ) {
         return false;
      }
      fc_ilog( p2p_blk_log, "old state {} becoming {}", stage_str( sync_state ), stage_str( newstate ) );
      sync_state = newstate;
      return true;
   }

   // called from c's connection strand
   void sync_manager::sync_reset_fork_db_root_num(const connection_ptr& c, bool closing) {
      fc::unique_lock g( sync_mtx );
      if( sync_state == in_sync ) {
         sync_source.reset();
      }
      if( !c ) return;
      if( !closing ) {
         uint32_t c_froot = c->peer_fork_db_root_num.load( std::memory_order_relaxed );
         if( c_froot > sync_known_fork_db_root_num ) {
            sync_known_fork_db_root_num = c_froot;
         }
      } else {
         // Closing connection, therefore its view of fork_db_root can no longer be considered as we will no longer be connected.
         // Determine current fork_db_root of remaining peers as our sync_known_fork_db_root_num.
         uint32_t highest_fork_db_root_num = 0;
         my_impl->connections.for_each_block_connection( [&highest_fork_db_root_num]( const auto& cc ) {
            if( cc->current() ) {
               uint32_t froot = cc->peer_fork_db_root_num.load( std::memory_order_relaxed );
               if( froot > highest_fork_db_root_num ) {
                  highest_fork_db_root_num = froot;
               }
            }
         } );
         sync_known_fork_db_root_num = highest_fork_db_root_num;

         // if closing the connection we are currently syncing from then request from a diff peer
         if( c == sync_source ) {
            // if starting to sync need to always start from fork_db_root as we might be on our own fork
            uint32_t fork_db_root_num = my_impl->get_fork_db_root_num();
            sync_last_requested_num = 0;
            sync_next_expected_num = std::max( fork_db_root_num + 1, sync_next_expected_num );
            sync_source.reset();
            request_next_chunk();
         }
      }
   }

   connection_ptr sync_manager::find_next_sync_node() REQUIRES(sync_mtx) {
      fc_dlog(p2p_blk_log, "Number connections {}, sync_next_expected_num: {}, sync_known_fork_db_root_num: {}",
              my_impl->connections.number_connections(), sync_next_expected_num, sync_known_fork_db_root_num);
      deque<connection_ptr> conns;
      my_impl->connections.for_each_block_connection([sync_next_expected_num = sync_next_expected_num,
                                                      sync_known_froot_num = sync_known_fork_db_root_num,
                                                      sync_fetch_span = sync_fetch_span,
                                                      &conns](const auto& c) {
         if (c->should_sync_from(sync_next_expected_num, sync_known_froot_num, sync_fetch_span)) {
            conns.push_back(c);
         }
      });
      if (conns.size() > sync_peer_limit) {
         std::partial_sort(conns.begin(), conns.begin() + sync_peer_limit, conns.end(), [](const connection_ptr& lhs, const connection_ptr& rhs) {
            const auto ls = lhs->get_peer_score();
            const auto rs = rhs->get_peer_score();
            if (ls != rs)
               return ls > rs; // higher score first
            return lhs->get_peer_ping_time_ns() < rhs->get_peer_ping_time_ns(); // lower ping as tiebreaker
         });
         conns.resize(sync_peer_limit);
      }

      fc_dlog(p2p_blk_log, "Valid sync peers {}, sync_ordinal {}", conns.size(), sync_ordinal.load());

      if (conns.empty()) {
         return {};
      }
      if (conns.size() == 1) { // only one available
         ++sync_ordinal;
         fc_dlog(p2p_blk_log, "sync from {}", conns.front()->connection_id);
         conns.front()->sync_ordinal = sync_ordinal.load();
         return conns.front();
      }

      // keep track of which node was synced from last; round-robin among the current (sync_peer_limit) lowest latency peers
      ++sync_ordinal;
      // example: sync_ordinal is 6 after inc above then there may be connections with 3,4,5 (5 being the last synced from)
      // Choose from the lowest sync_ordinal of the sync_peer_limit of lowest latency, note 0 means not synced from yet
      size_t the_one = 0;
      uint32_t lowest_ordinal = std::numeric_limits<uint32_t>::max();
      for (size_t i = 0; i < conns.size() && lowest_ordinal != 0; ++i) {
         uint32_t sync_ord = conns[i]->sync_ordinal;
         fc_dlog(p2p_blk_log, "compare sync ords, conn: {}, ord: {} < {}, ping: {}us",
                 conns[i]->connection_id, sync_ord, lowest_ordinal, conns[i]->get_peer_ping_time_ns()/1000);
         if (sync_ord < lowest_ordinal) {
            the_one = i;
            lowest_ordinal = sync_ord;
         }
      }
      fc_dlog(p2p_blk_log, "sync from {}", conns[the_one]->connection_id);
      conns[the_one]->sync_ordinal = sync_ordinal.load();
      return conns[the_one];
   }

   // call with g_sync locked, called from conn's connection strand
   void sync_manager::request_next_chunk( const connection_ptr& conn ) REQUIRES(sync_mtx) {
      uint32_t fork_db_head_num = my_impl->get_fork_db_head_num();
      uint32_t fork_db_root_num = my_impl->get_fork_db_root_num();

      fc_dlog( p2p_blk_log, "sync_last_requested_num: {}, sync_next_expected_num: {}, sync_known_fork_db_root_num: {}, sync-fetch-span: {}, fhead: {}, froot: {}",
               sync_last_requested_num, sync_next_expected_num, sync_known_fork_db_root_num, sync_fetch_span, fork_db_head_num, fork_db_root_num );

      if (conn) {
         // p2p_high_latency_test.py test depends on this exact log statement.
         peer_ilog(p2p_blk_log, conn, "Catching up with chain, our last req is {}, theirs is {}, next expected {}, fhead {}",
                   sync_last_requested_num, sync_known_fork_db_root_num, sync_next_expected_num, fork_db_head_num);
      }

      /* ----------
       * next chunk provider selection criteria
       * a provider is supplied and able to be used, use it.
       * otherwise select the next available from the list, round-robin style.
       */
      connection_ptr new_sync_source = (conn && conn->current()) ? conn : find_next_sync_node();

      auto reset_on_failure = [&]() REQUIRES(sync_mtx) {
         sync_source.reset();
         sync_known_fork_db_root_num = fork_db_root_num;
         sync_last_requested_num = 0;
         sync_next_expected_num = std::max( sync_known_fork_db_root_num + 1, sync_next_expected_num );
         // not in sync, but need to be out of lib_catchup for start_sync to work
         set_state( in_sync );
         send_handshakes();
      };

      // verify there is an available source
      if( !new_sync_source ) {
         fc_wlog( p2p_blk_log, "Unable to continue syncing at this time");
         reset_on_failure();
         return;
      }

      bool request_sent = false;
      if( sync_last_requested_num != sync_known_fork_db_root_num ) {
         uint32_t start = sync_next_expected_num;
         uint32_t end = start + sync_fetch_span - 1;
         if( end > sync_known_fork_db_root_num )
            end = sync_known_fork_db_root_num;
         if( end > 0 && end >= start ) {
            sync_last_requested_num = end;
            sync_source = new_sync_source;
            request_sent = true;
            sync_active_time = std::chrono::steady_clock::now();
            boost::asio::post(new_sync_source->strand, [new_sync_source, start, end, fork_db_head_num, fork_db_root_num]() {
               peer_ilog( p2p_blk_log, new_sync_source, "requesting range {} to {}, fhead {}, froot {}", start, end, fork_db_head_num, fork_db_root_num );
               new_sync_source->request_sync_blocks( start, end );
            } );
         }
      }
      if( !request_sent ) {
         fc_wlog(p2p_blk_log, "Unable to request range, sending handshakes to everyone");
         reset_on_failure();
      }
   }

   // static, thread safe
   void sync_manager::send_handshakes() {
      my_impl->connections.for_each_connection( []( const connection_ptr& ci ) {
         if( ci->connected() ) {
            ci->send_handshake();
         }
      } );
   }

   // static, thread safe
   void sync_manager::send_block_nack_resets() {
      my_impl->connections.for_each_block_connection( []( const connection_ptr& cp ) {
         if (cp->current()) {
            boost::asio::post(cp->strand, [cp]() {
               cp->send_block_nack({});
            });
         }
      } );
   }

   bool sync_manager::is_sync_required( uint32_t fork_db_head_block_num ) const REQUIRES(sync_mtx) {
      fc_dlog( p2p_blk_log, "last req = {}, last recv = {}, known = {} our fhead = {}",
               sync_last_requested_num, sync_next_expected_num-1, sync_known_fork_db_root_num, fork_db_head_block_num );

      return( sync_last_requested_num < sync_known_fork_db_root_num ||
              sync_next_expected_num < sync_last_requested_num );
   }

   // called from c's connection strand
   bool sync_manager::is_sync_request_ahead_allowed(block_num_type blk_num, kick_controller_t kick) const
      REQUIRES(sync_mtx) {
      // do not allow to get too far ahead (sync_fetch_span) of chain head
      // use chain head instead of fork head so we do not get too far ahead of applied blocks
      const uint32_t     head_num = my_impl->get_chain_head_num();
      const sync_ahead_t ahead    = sync_ahead_check(blk_num, sync_last_requested_num, sync_known_fork_db_root_num,
                                                     sync_next_expected_num, head_num, sync_fetch_span);
      if (ahead == sync_ahead_t::allowed) {
         fc_dlog(p2p_blk_log, "sync ahead allowed past sync-fetch-span {}, block {} head {} fork_db size {}",
                 sync_fetch_span, blk_num, head_num, my_impl->chain_plug->chain().fork_db_size());
         return true;
      }

      if (ahead == sync_ahead_t::too_far_ahead) {
         controller& cc = my_impl->chain_plug->chain();
         if (cc.get_read_mode() == db_read_mode::IRREVERSIBLE) {
            auto fork_db_head = cc.fork_db_head();
            auto calculated_lib = fork_db_head.irreversible_blocknum();
            if (sync_ahead_while_finality_paused(blk_num, head_num, fork_db_head.block_num(), calculated_lib,
                                                 sync_fetch_span)) {
               if (head_num )
                  fc_ilog(p2p_blk_log, "sync ahead allowed past sync-fetch-span {}, block {} for paused lib {}, head {}, fork_db size {}",
                          sync_fetch_span, blk_num, calculated_lib, head_num, cc.fork_db_size());
               return true;
            }
         }

         fc_dlog(p2p_blk_log, "sync ahead not allowed. block {}, head {}, fhead {}, fhead->lib {}, sync-fetch-span {}, fork_db size {}",
                 blk_num, head_num, cc.fork_db_head().block_num(), cc.fork_db_head().irreversible_blocknum(),
                 sync_fetch_span, cc.fork_db_size());

         if (kick == kick_controller_t::yes) {
            // make sure controller is processing blocks, might have been interrupted and need a kick
            fc_dlog(p2p_blk_log, "sync post process_incoming_block to app thread, block {}", blk_num);
            my_impl->producer_plug->process_blocks();
         }
      }

      fc_dlog(p2p_blk_log, "sync ahead not allowed. block {}, sync_last_requested_num {}, sync-fetch-span {}",
              blk_num, sync_last_requested_num, sync_fetch_span);
      return false;
   }

   // called from c's connection strand
   void sync_manager::start_sync(const connection_ptr& c, uint32_t target) {
      fc::unique_lock g_sync( sync_mtx );
      if( target > sync_known_fork_db_root_num) {
         sync_known_fork_db_root_num = target;
      }

      uint32_t fork_db_head_num = my_impl->get_fork_db_head_num();
      uint32_t fork_db_root_num = my_impl->get_fork_db_root_num();
      // A peer sends a lib_sync notice only when its root is above our head, so start for no other. A sync under way may
      // need its next range requested for any root above ours.
      const uint32_t reached_num = sync_state == lib_catchup ? fork_db_root_num : fork_db_head_num;
      if( !is_sync_required( fork_db_head_num ) || target <= reached_num ) {
         peer_dlog( p2p_blk_log, c, "We are already caught up, my irr = {}, fhead = {}, target = {}",
                  fork_db_root_num, fork_db_head_num, target );
         c->send_handshake(); // let peer know it is not syncing from us
         return;
      }

      stages current_sync_state = sync_state;
      // no peer is late while every block asked for is in the fork database, waiting to be applied
      const bool waiting_to_apply = !sync_source && sync_last_requested_num != 0 &&
                                    my_impl->chain_plug->chain().fork_db_head().block_num() >= sync_last_requested_num;
      if( current_sync_state != lib_catchup || (!waiting_to_apply && !sync_recently_active()) ) {
         peer_dlog(p2p_blk_log, c, "requesting next chuck, set to lib_catchup and request_next_chunk, sync_state {}, sync_next_expected_num {}",
                   stage_str(current_sync_state), sync_next_expected_num);
         set_state( lib_catchup );
         sync_last_requested_num = 0;
         sync_next_expected_num = fork_db_root_num + 1;
         request_next_chunk( c );
      } else if (sync_last_requested_num > 0 && is_sync_request_ahead_allowed(sync_next_expected_num-1)) {
         request_next_chunk();
      } else {
         peer_dlog(p2p_blk_log, c, "already syncing, start sync ignored");
      }

   }

   // thread safe
   bool sync_manager::sync_recently_active() const {
      auto time_since_active = std::chrono::steady_clock::now() - sync_active_time.load();
      bool active = time_since_active < my_impl->resp_expected_period;
      if (!active) {
         fc_dlog(p2p_blk_log, "sync not recently active, time since last sync block {}ms",
                 std::chrono::duration_cast<std::chrono::milliseconds>(time_since_active).count());
      }
      return active;
   }

   /**
    * Promotes LIB catchup to head catchup once the local fork DB root already satisfies the peer root target.
    *
    * This covers restart and duplicate-block paths where no new accepted-block signal is emitted for the target root.
    * Any outstanding LIB sync wait is canceled before the source is cleared so the old timer cannot close a live peer.
    */
   bool sync_manager::complete_lib_catchup_if_root_reached( uint32_t fork_db_root_num ) {
      if( sync_state != lib_catchup || sync_known_fork_db_root_num == 0 ||
          fork_db_root_num < sync_known_fork_db_root_num ) {
         return false;
      }

      if( sync_source )
         sync_source->cancel_sync_wait();
      sync_source.reset();
      sync_last_requested_num = 0;
      sync_next_expected_num = std::max( sync_next_expected_num, fork_db_root_num + 1 );
      set_state( head_catchup );
      return true;
   }

   // called from connection strand
   void sync_manager::sync_wait(const connection_ptr& c) {
      ++sync_timers_active;
      peer_dlog(p2p_blk_log, c, "sync wait, active_timers {}", sync_timers_active.load());
   }

   // called from connection strand
   void sync_manager::sync_timeout(const connection_ptr& c, const boost::system::error_code& ec) {
      if( !ec ) {
         peer_dlog(p2p_blk_log, c, "sync timed out");
         if( sync_reassign_fetch( c ) ) // nothing is due from a peer that is no longer the sync source
            c->close(true);
      } else if( ec != boost::asio::error::operation_aborted ) { // don't log on operation_aborted, called on destroy
         peer_elog( p2p_blk_log, c, "setting timer for sync request got error {}", ec.message() );
      }
      --sync_timers_active;
      peer_dlog(p2p_blk_log, c, "sync active_timers {}", sync_timers_active.load());
   }

   // called from connection strand
   bool sync_manager::sync_reassign_fetch(const connection_ptr& c) {
      fc::unique_lock g( sync_mtx );
      const bool was_source = c == sync_source;
      if( was_source ) {
         peer_ilog(p2p_blk_log, c, "reassign_fetch, our last req is {}, next expected is {}",
                   sync_last_requested_num, sync_next_expected_num);
         c->cancel_sync();
         auto fork_db_root_num = my_impl->get_fork_db_root_num();
         sync_last_requested_num = 0;
         sync_next_expected_num = std::max(sync_next_expected_num, fork_db_root_num + 1);
         sync_source.reset();
         request_next_chunk();
      }
      return was_source;
   }

   // called from c's connection strand
   void sync_manager::recv_handshake( const connection_ptr& c, const handshake_message& msg, uint32_t nblk_combined_latency ) {

      if (!c->is_blocks_connection())
         return;

      auto chain_info = my_impl->get_chain_info();

      sync_reset_fork_db_root_num(c, false);

      const uint32_t msg_froot_num = block_header::num_from_id(msg.fork_db_root_id);
      const uint32_t msg_fhead_num = block_header::num_from_id(msg.fork_db_head_id);

      //--------------------------------
      // sync need checks; (froot == fork database root)
      //
      // 0. my head block id == peer head id means we are all caught up block wise
      // 1. my head block num < peer froot then start sync locally by sending handshake
      // 2. my froot > peer head num + nblk_combined_latency then send last_irr_catch_up notice
      //
      // 3  my head block num + nblk_combined_latency < peer head block num then update sync state and send a catchup request
      // 4  my head block num >= peer block num + nblk_combined_latency send a notice catchup
      //    4.1 if peer appears to be on a different fork ( our_id_for( msg.head_num ) != msg.head_id )
      //        then request peer's blocks
      //
      //-----------------------------

      if (chain_info.fork_db_head_id == msg.fork_db_head_id) {
         peer_dlog( p2p_blk_log, c, "handshake msg.froot {}, msg.fhead {}, msg.id {}.. sync 0, fhead {}, froot {}",
                    msg_froot_num, msg_fhead_num, msg.fork_db_head_id.short_id(),
                    chain_info.fork_db_head_num, chain_info.fork_db_root_num);
         c->peer_syncing_from_us = false;
         return;
      }
      if (chain_info.fork_db_head_num < msg_froot_num) {
         peer_dlog( p2p_blk_log, c, "handshake msg.froot {}, msg.fhead {}, msg.id {}.. sync 1, fhead {}, froot {}",
                    msg_froot_num, msg_fhead_num, msg.fork_db_head_id.short_id(),
                    chain_info.fork_db_head_num, chain_info.fork_db_root_num);
         c->peer_syncing_from_us = false;
         if (c->sent_handshake_count > 0) {
            c->send_handshake();
         }
         return;
      }
      if (chain_info.fork_db_root_num > msg_fhead_num + nblk_combined_latency + min_blocks_distance) {
         peer_dlog( p2p_blk_log, c, "handshake msg.froot {}, msg.fhead {}, msg.id {}.. sync 2, fhead {}, froot {}",
                    msg_froot_num, msg_fhead_num, msg.fork_db_head_id.short_id(),
                    chain_info.fork_db_head_num, chain_info.fork_db_root_num);
         controller& cc = my_impl->chain_plug->chain();
         peer_status_notice note;
         note.lib_sync = true;
         note.fork_db_root_id = chain_info.fork_db_root_id;
         note.fork_db_head_id = chain_info.fork_db_head_id;
         note.earliest_available_block_num = cc.earliest_available_block_num();
         c->enqueue( note );
         c->peer_syncing_from_us = true;
         return;
      }

      if (chain_info.fork_db_head_num + nblk_combined_latency < msg_fhead_num ) {
         peer_dlog( p2p_blk_log, c, "handshake msg.froot {}, msg.fhead {}, msg.id {}.. sync 3, fhead {}, froot {}",
                    msg_froot_num, msg_fhead_num, msg.fork_db_head_id.short_id(),
                    chain_info.fork_db_head_num, chain_info.fork_db_root_num);
         c->peer_syncing_from_us = false;
         verify_catchup(c, msg_fhead_num, msg.fork_db_head_id);
         return;
      } else if(chain_info.fork_db_head_num >= msg_fhead_num + nblk_combined_latency) {
         peer_dlog( p2p_blk_log, c, "handshake msg.froot {}, msg.fhead {}, msg.id {}.. sync 4, fhead {}, froot {}",
                    msg_froot_num, msg_fhead_num, msg.fork_db_head_id.short_id(),
                    chain_info.fork_db_head_num, chain_info.fork_db_root_num);
         controller& cc = my_impl->chain_plug->chain();
         peer_status_notice note;
         note.fork_db_root_id = chain_info.fork_db_root_id;
         note.fork_db_head_id = chain_info.fork_db_head_id;
         note.earliest_available_block_num = cc.earliest_available_block_num();
         c->enqueue( note );
         c->peer_syncing_from_us = false;
         try {
            auto [on_fork, unknown_block] = block_on_fork(msg.fork_db_head_id); // thread safe
            if (on_fork) { // possible for fork_db_root to move and fork_db_head_num not be found if running with no block-log
               peer_dlog(p2p_msg_log, c, "Sending block_request_message sync 4, msg.fhead {} on fork", msg.fork_db_head_id);
               block_request_message req; // my_head_id zero = send from root
               c->enqueue( req );
            } else if (!unknown_block) {
               // Peer is behind but not on fork; send missing blocks.
               // This covers the case where the peer's earlier block_request_message was
               // dropped because it arrived before this handshake set peer_fork_db_root_num.
               peer_dlog(p2p_blk_log, c, "Peer behind, sending blocks {} - {}", msg_fhead_num + 1, chain_info.fork_db_head_num);
               c->blk_send_branch(msg_fhead_num, chain_info.fork_db_root_num,
                                  chain_info.fork_db_head_num, peer_sync_state::sync_t::peer_catchup);
            }
         } catch( ... ) {}
         return;
      } else {
         c->peer_syncing_from_us = false;
         peer_dlog( p2p_blk_log, c, "Block discrepancy is within network latency range.");
      }
   }

   // called from c's connection strand
   bool sync_manager::verify_catchup(const connection_ptr& c, uint32_t num, const block_id_type& id) {
      bool already_have = false;
      auto is_fork_db_head_greater = [num, &id, &already_have]( const auto& cc ) {
         fc::lock_guard g_conn( cc->conn_mtx );
         if( cc->conn_fork_db_head_num > num || cc->conn_fork_db_head == id ) {
            already_have = true;
            return true;
         }
         return false;
      };
      my_impl->connections.any_of_block_connections(is_fork_db_head_greater);
      if( !already_have ) {
         auto chain_info = my_impl->get_chain_info();
         bool request_from_fork_db_root = false;
         {
            fc::lock_guard g( sync_mtx );
            peer_ilog( p2p_blk_log, c, "catch_up while in {}, fhead = {} "
                          "target froot = {} next_expected = {}, id {}...",
                      stage_str( sync_state ), num, sync_known_fork_db_root_num,
                      sync_next_expected_num, id.short_id() );
            if( sync_state == lib_catchup ) {
               request_from_fork_db_root = complete_lib_catchup_if_root_reached( chain_info.fork_db_root_num );
               if( !request_from_fork_db_root ) {
                  c->send_handshake();
                  return false;
               }
            }
         }
         if( num < chain_info.fork_db_root_num ) {
            c->send_handshake();
            return false;
         }
         set_state( head_catchup );
         {
            fc::lock_guard g_conn( c->conn_mtx );
            c->conn_fork_db_head = id;
            c->conn_fork_db_head_num = num;
         }

         block_request_message req;
         req.my_head_id = request_from_fork_db_root ? block_id_type{} : chain_info.fork_db_head_id;
         c->enqueue( req );
      } else {
         peer_ilog( p2p_blk_log, c, "already have block while in {}, fhead = {}, id {}...",
                  stage_str( sync_state ), num, id.short_id() );
         {
            fc::lock_guard g_conn( c->conn_mtx );
            c->conn_fork_db_head = block_id_type();
            c->conn_fork_db_head_num = 0;
         }
         // Send handshake so remote peer re-evaluates sync state and clears peer_syncing_from_us.
         // Previously the old request_message with mode=none served this purpose.
         c->send_handshake();
      }
      return true;
   }

   // called from c's connection strand
   void sync_manager::sync_recv_status( const connection_ptr& c, const peer_status_notice& msg) {
      if (msg.lib_sync) {
         uint32_t root_num = block_header::num_from_id(msg.fork_db_root_id);
         peer_dlog( p2p_blk_log, c, "sync_manager got lib_sync peer_status_notice" );
         c->peer_fork_db_root_num.store( root_num, std::memory_order_relaxed );
         sync_reset_fork_db_root_num(c, false);
         start_sync(c, root_num);
      } else {
         uint32_t head_num = block_header::num_from_id(msg.fork_db_head_id);
         peer_dlog( p2p_blk_log, c, "sync_manager got catch_up peer_status_notice" );
         peer_ilog( p2p_blk_log, c, "peer_status_notice, head_num {}, id {}...",
                  head_num, msg.fork_db_head_id.short_id() );
         if( !my_impl->dispatcher.have_block( msg.fork_db_head_id ) ) {
            verify_catchup( c, head_num, msg.fork_db_head_id );
         } else {
            // we already have the block, so update peer with our view of the world
            peer_dlog(p2p_blk_log, c, "Already have block, sending handshake");
            c->send_handshake();
         }
      }
   }

   // called from dispatcher strand
   bool sync_manager::more_sync_blocks_due( block_num_type blk_num ) {
      if( !is_lib_catchup() )
         return false;
      fc::lock_guard g( sync_mtx );
      return blk_num < sync_last_requested_num;
   }

   // called from connection strand
   void sync_manager::rejected_block( const connection_ptr& c, uint32_t blk_num, closing_mode mode, bool requested ) {
      c->block_status_monitor_.rejected();
      c->adjust_peer_score(peer_scoring::block_rejected);
      if( requested ) {
         // reset sync on rejected block
         fc::lock_guard g( sync_mtx );
         if (sync_last_requested_num != 0 && blk_num <= sync_next_expected_num-1) // no need to reset if we already reset and are syncing again
            restart_lib_catchup_from_root();
      }
      if( mode == closing_mode::immediately || c->block_status_monitor_.max_events_violated()) {
         c->adjust_peer_score(peer_scoring::max_violated);
         peer_wlog(p2p_blk_log, c, "block {} not accepted, closing connection {}",
                   blk_num, mode == closing_mode::immediately ? "immediately" : "max violations reached");
         c->close(mode != closing_mode::immediately);
      } else {
         peer_dlog(p2p_blk_log, c, "rejected block {}, sending handshake", blk_num);
         c->send_handshake();
      }
   }

   void sync_manager::restart_lib_catchup_from_root() REQUIRES(sync_mtx) {
      sync_last_requested_num = 0;
      sync_next_expected_num = my_impl->get_fork_db_root_num() + 1;
   }

   // called from the dispatcher strand
   connection_ptr sync_manager::staged_blocks_dropped( connection_id_t sender ) {
      connection_ptr source;
      {
         fc::lock_guard g( sync_mtx );
         // the dropped blocks must come again, even with no request outstanding, as when the sender left
         restart_lib_catchup_from_root();
         if( sync_source && sync_source->connection_id != sender )
            source = sync_source;
         else if( !sync_source && sync_state == lib_catchup )
            request_next_chunk();
      }
      if( source ) {
         // closing the sync source requests the next range, from the fork database root, of another peer
         fc_ilog( p2p_blk_log, "blocks staged from connection {} failed their checks; closing connection {} to "
                               "reconnect and sync again from block {}",
                  sender, source->connection_id, my_impl->get_fork_db_root_num() + 1 );
         source->close( true );
      }
      return source;
   }

   // called from c's connection strand if c != nullptr,
   // otherwise c == nullptr which implies blk_applied == false and called from dispatcher strand
   void sync_manager::sync_recv_block(const connection_ptr& c, const block_id_type& blk_id, uint32_t blk_num,
                                      const fc::microseconds& blk_latency) {
      // no connection means called when block is applied
      const bool blk_applied = !c;

      if (c) {
         peer_dlog(p2p_blk_log, c, "got block {}:{}.. latency {}ms",
                   blk_num, blk_id.short_id(), blk_latency.count()/1000);
      } else {
         fc_dlog(p2p_blk_log, "applied block {}:{}.. latency {}ms",
                 blk_num, blk_id.short_id(), blk_latency.count()/1000);
      }
      if( app().is_quiting() ) {
         if (c)
            c->close( false, true );
         return;
      }
      if (c) {
         c->latest_blk_time = std::chrono::steady_clock::now(); // reset when we receive a block
         if (blk_latency.count() < config::block_interval_us && c->peer_syncing_from_us) {
            // a peer will not send us a recent block unless it is synced
            c->peer_syncing_from_us = false;
         }
      } else {
         // reset when we apply a block as well so we don't time out just because applying blocks takes too long
         sync_active_time = std::chrono::steady_clock::now();
      }
      stages state = sync_state;
      fc_dlog(p2p_blk_log, "sync_state {}", stage_str(state));
      if( state == head_catchup ) {
         fc_dlog(p2p_blk_log, "sync_manager in head_catchup state");
         fc::unique_lock g_sync( sync_mtx );
         sync_source.reset();
         g_sync.unlock();

         block_id_type null_id;
         bool set_state_to_head_catchup = false;
         my_impl->connections.for_each_block_connection( [&null_id, blk_num, &blk_id, &c, &set_state_to_head_catchup]( const auto& cp ) {
            fc::unique_lock g_cp_conn( cp->conn_mtx );
            uint32_t fork_db_head_num = cp->conn_fork_db_head_num;
            block_id_type fork_db_head_id = cp->conn_fork_db_head;
            g_cp_conn.unlock();
            if( fork_db_head_id == null_id ) {
               // continue
            } else if( fork_db_head_num < blk_num || fork_db_head_id == blk_id ) {
               if (c) {
                  fc::lock_guard g_conn( c->conn_mtx );
                  c->conn_fork_db_head = null_id;
                  c->conn_fork_db_head_num = 0;
               }
            } else {
               set_state_to_head_catchup = true;
            }
         } );

         if( set_state_to_head_catchup ) {
            if( set_state( head_catchup ) ) {
               fc_dlog(p2p_blk_log, "Switching to head_catchup, sending handshakes");
               send_handshakes();
            }
         } else {
            set_state( in_sync );
            fc_dlog(p2p_blk_log, "Switching to not lib_catchup, will send handshakes when caught up");
            send_handshakes_when_synced = true;
         }
      } else if( state == lib_catchup ) {
         fc::unique_lock g_sync( sync_mtx );
         if( blk_applied && blk_num >= sync_known_fork_db_root_num ) {
            fc_dlog(p2p_blk_log, "All caught up {} with last known froot {} resending handshake",
                    blk_num, sync_known_fork_db_root_num);
            if( !complete_lib_catchup_if_root_reached( my_impl->get_fork_db_root_num() ) )
               set_state( head_catchup );
            g_sync.unlock();
            send_handshakes();
         } else {
            if (!blk_applied) {
               // sync advances only by the next needed block from the peer asked for it; anything else, a block we have
               // included, neither extends the wait for that peer nor ends its range
               const bool advances =
                  c == sync_source && c->sync_requested(blk_num) && blk_num == sync_next_expected_num;
               if (advances) {
                  sync_active_time = std::chrono::steady_clock::now();
                  if (blk_num == c->sync_last_requested_block) {
                     peer_dlog(p2p_blk_log, c, "calling cancel_sync_wait, block {}, sync_last_requested_block {}",
                               blk_num, c->sync_last_requested_block);
                     sync_source.reset();
                     c->cancel_sync_wait();
                  } else {
                     peer_dlog(p2p_blk_log, c, "calling sync_wait, block {}", blk_num);
                     c->sync_wait();
                  }
               }

               if (sync_last_requested_num == 0) { // block was rejected
                  sync_next_expected_num = my_impl->get_fork_db_root_num() + 1;
                  peer_dlog(p2p_blk_log, c, "Reset sync_next_expected_num to {}", sync_next_expected_num);
               } else if (advances) {
                  ++sync_next_expected_num;
               }
               if (blk_num >= sync_known_fork_db_root_num) {
                  peer_dlog(p2p_blk_log, c, "received non-applied block {} >= {}, will send handshakes when caught up",
                            blk_num, sync_known_fork_db_root_num);
                  if( complete_lib_catchup_if_root_reached( my_impl->get_fork_db_root_num() ) ) {
                     g_sync.unlock();
                     send_handshakes();
                  } else {
                     send_handshakes_when_synced = true;
                  }
               } else {
                  if (is_sync_request_ahead_allowed(sync_next_expected_num - 1)) {
                     // block was not applied, possibly because we already have the block
                     fc_dlog(p2p_blk_log, "Requesting {} blocks ahead, head: {} fhead {} blk_num: {} sync_next_expected_num {} "
                                          "sync_last_requested_num: {} sync_last_requested_block: {}",
                             sync_fetch_span, my_impl->get_chain_head_num(), my_impl->get_fork_db_head_num(),
                             blk_num, sync_next_expected_num, sync_last_requested_num, c->sync_last_requested_block);
                     request_next_chunk();
                  }
               }
            } else { // blk_applied
               // Judge from the newest block received in order, so the next range is requested while the last one
               // is applied; outside irreversible mode never from below the block applied, so a range whose blocks
               // arrived out of order is requested again once its end is applied (sync_recheck_num). In irreversible
               // mode this runs when a block is added to the fork database or made irreversible.
               const db_read_mode read_mode = my_impl->chain_plug->chain().get_read_mode();
               blk_num = sync_recheck_num(blk_num, sync_next_expected_num, read_mode);
               // outside irreversible mode a block was just applied, so the controller needs no kick
               const auto kick =
                  read_mode == db_read_mode::IRREVERSIBLE ? kick_controller_t::yes : kick_controller_t::no;
               // while the source has blocks to send, its response timer covers them: ask no one again
               const bool range_due = sync_source && sync_last_requested_num != 0;
               if (!range_due && is_sync_request_ahead_allowed(blk_num, kick)) {
                  fc_dlog(p2p_blk_log, "Requesting blocks, head: {} fhead {} blk_num: {} sync_next_expected_num {} "
                                       "sync_last_requested_num: {}",
                          my_impl->get_chain_head_num(), my_impl->get_fork_db_head_num(),
                          blk_num, sync_next_expected_num, sync_last_requested_num);
                  request_next_chunk();
               }
            }
         }
      } else { // not lib_catchup
         if (blk_applied) {
            send_handshakes_if_synced(blk_latency);
         }
      }
   }

   // thread safe, called when block received
   void sync_manager::send_handshakes_if_synced(const fc::microseconds& blk_latency) {
      sync_active_time = std::chrono::steady_clock::now(); // reset when we receive a block
      if (blk_latency.count() < config::block_interval_us && send_handshakes_when_synced) {
         fc_dlog(p2p_blk_log, "Block latency within block interval, synced, sending handshakes");
         send_handshakes();
         send_handshakes_when_synced = false;
      }
   }

   //------------------------------------------------------------------------
   // thread safe

   bool dispatch_manager::add_peer_block( const block_id_type& blkid, connection_id_t connection_id) {
      block_num_type block_num = block_header::num_from_id(blkid);
      fc::lock_guard g( blk_state_mtx );
      auto bptr = blk_state.get<by_connection_id>().find( std::forward_as_tuple(block_num, blkid, connection_id) );
      bool added = (bptr == blk_state.end());
      if( added ) {
         blk_state.insert( {blkid, connection_id} );
      }
      return added;
   }

   bool dispatch_manager::peer_has_block( const block_id_type& blkid, connection_id_t connection_id ) const {
      block_num_type block_num = block_header::num_from_id(blkid);
      fc::lock_guard g(blk_state_mtx);
      const auto blk_itr = blk_state.get<by_connection_id>().find( std::forward_as_tuple(block_num, blkid, connection_id) );
      return blk_itr != blk_state.end();
   }

   bool dispatch_manager::have_block( const block_id_type& blkid ) const {
      block_num_type block_num = block_header::num_from_id(blkid);
      fc::lock_guard g(blk_state_mtx);
      const auto& index = blk_state.get<by_connection_id>();
      auto blk_itr = index.find( std::forward_as_tuple(block_num, blkid) );
      return blk_itr != index.end();
   }

   void dispatch_manager::rm_block( const block_id_type& blkid ) {
      block_num_type block_num = block_header::num_from_id(blkid);
      fc_dlog( p2p_blk_log, "rm_block {}, id: {}", block_num, blkid);
      fc::lock_guard g(blk_state_mtx);
      auto& index = blk_state.get<by_connection_id>();
      auto p = index.equal_range( std::forward_as_tuple(block_num, blkid) );
      index.erase(p.first, p.second);
   }

   namespace {
      /// Applies the local transaction cache accounting delta to the connection-level memory estimate.
      void apply_trx_entry_delta(connection& c, local_txn_cache::entry_delta delta) {
         switch(delta) {
         case local_txn_cache::entry_delta::none:
            return;
         case local_txn_cache::entry_delta::connection:
            c.trx_entries_size += connection::trx_conn_entry_size;
            return;
         case local_txn_cache::entry_delta::full:
            c.trx_entries_size += connection::trx_full_entry_size;
            return;
         }
      }
   } // namespace

   dispatch_manager::add_peer_txn_info dispatch_manager::add_peer_txn( const trx_digest_type& digest, const time_point_sec& trx_expires, connection& c )
   {
      fc::lock_guard g( local_txns_mtx );

      // expire at either transaction expiration or configured max expire time whichever is less
      time_point_sec expires{fc::time_point::now() + my_impl->p2p_dedup_cache_expire_time_us};
      expires = std::min( trx_expires, expires );
      const auto result = local_txns.add_transaction(digest, expires, c.connection_id);
      apply_trx_entry_delta(c, result.delta);

      if (c.trx_entries_size > def_max_trx_entries_per_conn_size) {
         auto now = fc::time_point::now();
         if (now - c.trx_entries_reset > my_impl->p2p_dedup_cache_expire_time_us) {
            c.trx_entries_size = 0;
            c.trx_entries_reset = now;
         }
      }
      return {c.trx_entries_size, result.already_have_trx};
   }

   size_t dispatch_manager::add_peer_txn_notice( const trx_digest_type& digest, connection& c )
   {
      fc::lock_guard g( local_txns_mtx );

      const time_point_sec notice_expires{fc::time_point::now() + local_txn_cache::notice_only_lifetime};
      const auto           result = local_txns.add_transaction_notice(digest, notice_expires, c.connection_id);
      apply_trx_entry_delta(c, result.delta);

      if (c.trx_entries_size > def_max_trx_entries_per_conn_size) {
         auto now = fc::time_point::now();
         if (now - c.trx_entries_reset > my_impl->p2p_dedup_cache_expire_time_us) {
            c.trx_entries_size = 0;
            c.trx_entries_reset = now;
         }
      }
      return c.trx_entries_size;
   }

   bool dispatch_manager::have_peer_txn(const trx_digest_type& digest, connection& c) {
      fc::lock_guard g( local_txns_mtx );
      const auto result = local_txns.have_transaction(digest, c.connection_id);
      apply_trx_entry_delta(c, result.delta);
      if (result.recorded) {
         return true;
      }
      return false;
   }

   connection_id_vector
   dispatch_manager::peer_connections(const trx_digest_type& digest) const {
      fc::lock_guard g( local_txns_mtx );
      return local_txns.peer_connections(digest);
   }

   void dispatch_manager::expire_txns() {
      fc::time_point now = time_point::now();

      size_t start_size = 0, end_size = 0;
      {
         fc::lock_guard g( local_txns_mtx );
         start_size = local_txns.size();
         const std::size_t removed = local_txns.expire(fc::time_point_sec{now - config::allowed_clock_skew},
                                                       fc::time_point_sec{now});
         end_size = start_size - removed;
      }

      fc_dlog( p2p_trx_log, "expire_local_txns size {} removed {} in {}us", start_size, start_size - end_size, fc::time_point::now() - now );
   }

   void dispatch_manager::expire_blocks( uint32_t fork_db_root_num ) {
      {
         fc::lock_guard g( blk_state_mtx );
         auto& stale_blk = blk_state.get<by_connection_id>();
         stale_blk.erase( stale_blk.lower_bound( 1 ), stale_blk.upper_bound( fork_db_root_num ) );
      }
      {
         fc::lock_guard g( vote_dedup_mtx );
         auto& by_bn = vote_dedup.get<by_block_num>();
         by_bn.erase( by_bn.begin(), by_bn.upper_bound( fork_db_root_num ) );
      }
   }

   bool dispatch_manager::have_vote(const vote_id_type& id) const {
      fc::lock_guard g( vote_dedup_mtx );
      return vote_dedup.get<by_vote_id>().count(id) != 0;
   }

   void dispatch_manager::add_vote_id(const vote_id_type& id, block_num_type block_num) {
      fc::lock_guard g( vote_dedup_mtx );
      vote_dedup.insert( vote_dedup_entry{id, block_num} ); // no-op if already present
   }

   // thread safe
   void dispatch_manager::bcast_block(const signed_block_ptr& b, const block_id_type& id) {
      fc_dlog( p2p_blk_log, "bcast block {}:{}", b->block_num(), id.short_id() );

      if( my_impl->sync_master->is_behind( b->timestamp ) ) return;

      block_buffer_factory buff_factory;
      buffer_factory block_notice_buff_factory;
      const auto bnum = b->block_num();
      my_impl->connections.for_each_block_connection( [this, &id, &bnum, &b, &buff_factory, &block_notice_buff_factory]( auto& cp ) {
         fc_dlog( p2p_blk_log, "socket_is_open {}, state {}, syncing {}, connection - {}",
                  cp->socket_is_open(), connection::state_str(cp->state()), cp->peer_syncing_from_us.load(), cp->connection_id );
         if( !cp->current() ) return;

         if( !add_peer_block( id, cp->connection_id ) ) {
            fc_dlog( p2p_blk_log, "not bcast block {} to connection - {}", bnum, cp->connection_id );
            return;
         }

         if (!my_impl->p2p_disable_block_nack) {
            if (cp->consecutive_blocks_nacks > connection::consecutive_block_nacks_threshold) {
               // only send block_notice if we didn't produce the block, otherwise broadcast the block below
               if (!my_impl->producer_plug->producer_accounts().contains(b->producer)) {
                  const auto& send_buffer = block_notice_buff_factory.get_send_buffer( block_notice_message{b->previous, id} );
                  boost::asio::post(cp->strand, [cp, send_buffer, bnum]() {
                     cp->latest_blk_time = std::chrono::steady_clock::now();
                     peer_dlog( p2p_blk_log, cp, "bcast block_notice {}", bnum );
                     cp->enqueue_buffer( msg_type_t::block_notice_message, std::nullopt, queued_buffer::queue_t::general, send_buffer, go_away_reason::no_reason );
                  });
                  return;
               }
            }
         }

         const send_buffer_type& sb = buff_factory.get_send_buffer( b );

         boost::asio::post(cp->strand, [cp, bnum, sb]() {
            cp->latest_blk_time = std::chrono::steady_clock::now();
            bool has_block = cp->peer_fork_db_root_num.load( std::memory_order_relaxed ) >= bnum;
            if( !has_block ) {
               peer_dlog( p2p_blk_log, cp, "bcast block {}", bnum );
               cp->enqueue_buffer( msg_type_t::signed_block, bnum, queued_buffer::queue_t::general, sb, go_away_reason::no_reason );
            }
         });
      } );
   }

   void dispatch_manager::bcast_vote_msg( connection_id_t exclude_peer, const send_buffer_type& msg ) {
      my_impl->connections.for_each_block_connection( [exclude_peer, &msg]( auto& cp ) {
         if( !cp->current() ) return true;
         if( cp->connection_id == exclude_peer ) return true;
         fc_dlog(vote_logger, "sending vote msg, connection - {}", cp->connection_id);
         cp->queue_write_mt( msg_type_t::vote_message, queued_buffer::queue_t::general, msg, go_away_reason::no_reason );
         return true;
      } );
   }

   // called from any thread
   void dispatch_manager::bcast_transaction(const packed_transaction_ptr& trx) {
      trx_buffer_factory buff_factory;
      const trx_digest_type digest{*trx};
      const auto trx_connections = peer_connections(digest);
      my_impl->connections.for_each_connection( [&]( const connection_ptr& cp ) {
         if( !cp->is_transactions_connection() || !cp->current() ) {
            return;
         }
         if( std::binary_search(trx_connections.begin(), trx_connections.end(), cp->connection_id) ) {
            return;
         }

         const send_buffer_type& sb = buff_factory.get_send_buffer( trx, digest );
         fc_dlog( p2p_trx_log, "sending trx: {}, to connection - {}, size {}", trx->id(), cp->connection_id, sb->size() );
         cp->queue_write_mt( msg_type_t::transaction_message, queued_buffer::queue_t::general, sb, go_away_reason::no_reason );
      } );
   }

   // called from any thread
   void dispatch_manager::bcast_transaction_notify(const packed_transaction_ptr& trx, const trx_digest_type& digest) {
      trx_buffer_factory buff_factory;
      my_impl->connections.for_each_connection( [&]( const connection_ptr& cp ) {
         if( !cp->is_transactions_connection() || !cp->current() ) {
            return;
         }

         const send_buffer_type& sb = buff_factory.get_notice_send_buffer( digest );
         fc_dlog( p2p_trx_log, "sending trx notice: {}, to connection - {}", trx->id(), cp->connection_id );
         cp->queue_write_mt( msg_type_t::transaction_notice_message, queued_buffer::queue_t::general, sb, go_away_reason::no_reason );
      } );
   }

   // called from any thread
   void dispatch_manager::rejected_transaction(const packed_transaction_ptr& trx) {
      fc_dlog( p2p_trx_log, "not sending rejected transaction {}", trx->id() );
      // keep rejected transaction around for awhile so we don't broadcast it, don't remove from local_txns
   }

   //------------------------------------------------------------------------

   // called from connection strand
   void connection::connect( const tcp::resolver::results_type& endpoints ) {
      set_state(connection_state::connecting);
      pending_message_buffer.reset();
      buffer_queue.reset();
      boost::asio::async_connect( *socket, endpoints,
         boost::asio::bind_executor( strand,
               [c = shared_from_this(), socket=socket]( const boost::system::error_code& err, const tcp::endpoint& endpoint ) {
            if( !err && socket->is_open() && socket == c->socket ) {
               c->update_endpoints(endpoint);
               if( c->start_session() ) {
                  c->send_handshake( handshake_send::always );
                  c->send_time();
               }
            } else {
               fc_ilog( p2p_conn_log, "connection failed to {}, {}", c->peer_address(), err.message() );
               c->close( false );
               if (my_impl->increment_failed_p2p_connections) {
                  my_impl->increment_failed_p2p_connections();
               }
            }
      } ) );
   }


   // thread safe, only modified in plugin startup
   const string& net_plugin_impl::get_first_p2p_address() const {
      return p2p_addresses.size() > 0 ? *p2p_addresses.begin() : empty;
   }

   void net_plugin_impl::create_session(tcp::socket&& socket, string listen_address, size_t limit) {
      if( auth_config.allowed_connections == peer_auth::None ) {
         fc_ilog( p2p_conn_log, "Rejecting inbound connection, allowed-connection=none" );
         boost::system::error_code ec;
         socket.shutdown(tcp::socket::shutdown_both, ec);
         socket.close(ec);
         return;
      }
      boost::system::error_code rec;
      const auto&               rend = socket.remote_endpoint(rec);
      if (rec) {
         fc_ilog(p2p_conn_log, "Unable to get remote endpoint: {}", rec.message());
      } else {
         uint32_t                  visitors  = 0;
         uint32_t                  from_addr = 0;
         const auto&               paddr_add = rend.address();
         const auto                paddr_port = rend.port();
         string                    paddr_str  = paddr_add.to_string();
         string                    paddr_desc = paddr_str + ":" + std::to_string(paddr_port);

         // mask incoming address to /24 (IPv4) or /48 (IPv6) for subnet-level counting
         const auto addr_v6 = net_utils::to_mapped_v6(paddr_add);
         const uint8_t effective_prefix = addr_v6.is_v4_mapped()
            ? static_cast<uint8_t>(96 + 24)  // IPv4 /24
            : static_cast<uint8_t>(48);       // IPv6 /48
         const auto incoming_masked = net_utils::apply_prefix_mask(addr_v6.to_bytes(), effective_prefix);

         connections.for_each_connection([&visitors, &from_addr, &incoming_masked, effective_prefix](const connection_ptr& conn) {
            if (conn->socket_is_open()) {
               if (conn->incoming()) {
                  ++visitors;
                  fc::lock_guard g_conn(conn->conn_mtx);
                  if (net_utils::apply_prefix_mask(conn->remote_endpoint_ip_array, effective_prefix) == incoming_masked) {
                     ++from_addr;
                  }
               }
            }
         });
         if (from_addr < max_nodes_per_host &&
               (auto_bp_peering_enabled() || connections.get_max_client_count() == 0 ||
               visitors < connections.get_max_client_count())) {
            fc_ilog(p2p_conn_log, "Accepted new connection: {}", paddr_str);

            connections.any_of_supplied_peers([&listen_address, &paddr_str, &paddr_desc, &limit](const string& peer_addr) {
               if (auto [host, port, type] = net_utils::split_host_port_type(peer_addr); host == paddr_str) {
                  if (limit > 0) {
                     fc_dlog(p2p_conn_log, "Connection inbound to {} from {} is a configured p2p-peer-address and will not be throttled", listen_address, paddr_desc);
                  }
                  limit = 0;
                  return true;
               }
               return false;
            });

            connection_ptr new_connection = std::make_shared<connection>(std::move(socket), listen_address, limit);
            boost::asio::post(new_connection->strand, [new_connection, this]() {
               if (new_connection->start_session()) {
                  connections.add(new_connection);
               }
            });

         } else if (from_addr >= max_nodes_per_host) {
            fc_dlog(p2p_conn_log, "Number of connections ({}) from subnet of {} exceeds limit {}, closing",
                    from_addr + 1, paddr_desc, max_nodes_per_host);
            boost::system::error_code ec;
            socket.shutdown(tcp::socket::shutdown_both, ec);
            socket.close(ec);
         } else {
            // max_client_count exceeded, attempt score-based eviction
            const connection_ptr victim = peer_scoring::select_eviction_victim<connection_ptr>(connections,
               [](const connection_ptr& conn) {
                  return conn->incoming() && conn->bp_connection == connection::bp_connection_type::non_bp;
               });
            if (victim) {
               fc_ilog(p2p_conn_log, "Evicting low-score peer {} (score {}) to accept new connection: {}",
                       victim->connection_id, victim->get_peer_score(), paddr_desc);
               victim->close();
               fc_ilog(p2p_conn_log, "Accepted new connection (via eviction): {}", paddr_str);
               connections.any_of_supplied_peers([&listen_address, &paddr_str, &paddr_desc, &limit](const string& peer_addr) {
                  const auto [host, port, type] = net_utils::split_host_port_type(peer_addr);
                  if (host == paddr_str) {
                     if (limit > 0) {
                        fc_dlog(p2p_conn_log, "Connection inbound to {} from {} is a configured p2p-peer-address and will not be throttled",
                                listen_address, paddr_desc);
                     }
                     limit = 0;
                     return true;
                  }
                  return false;
               });
               connection_ptr new_connection = std::make_shared<connection>(std::move(socket), listen_address, limit);
               boost::asio::post(new_connection->strand, [new_connection, this]() {
                  if (new_connection->start_session()) {
                     connections.add(new_connection);
                  }
               });
            } else {
               fc_dlog(p2p_conn_log, "max_client_count {} exceeded, no evictable peer, closing: {}",
                       connections.get_max_client_count(), paddr_desc);
               boost::system::error_code ec;
               socket.shutdown(tcp::socket::shutdown_both, ec);
               socket.close(ec);
            }
         }
      }
   }

   // only called from strand thread
   void connection::start_read_message() {
      try {
         std::size_t minimum_read = outstanding_read_bytes != 0 ? outstanding_read_bytes : message_header_size;
         outstanding_read_bytes = 0;

         auto completion_handler = [minimum_read](boost::system::error_code ec, std::size_t bytes_transferred) -> std::size_t {
            if (ec || bytes_transferred >= minimum_read ) {
               return 0;
            } else {
               return minimum_read - bytes_transferred;
            }
         };

         uint32_t write_queue_size = buffer_queue.write_queue_size();
         if( write_queue_size > def_max_write_queue_size ) {
            peer_elog( p2p_conn_log, this, "write queue full {} bytes, giving up on connection, closing", write_queue_size );
            close( false );
            return;
         }

         boost::asio::async_read( *socket,
            pending_message_buffer.get_buffer_sequence_for_boost_async_read(), completion_handler,
            boost::asio::bind_executor( strand,
              [conn = shared_from_this(), socket=socket]( boost::system::error_code ec, std::size_t bytes_transferred ) {
               // may have closed connection and cleared pending_message_buffer
               if (!conn->socket->is_open() && conn->socket_is_open()) { // if socket_open then close not called
                  peer_dlog( p2p_conn_log, conn, "async_read socket not open, closing");
                  conn->close();
                  return;
               }
               if (socket != conn->socket ) { // different socket, conn must have created a new socket, make sure previous is closed
                  peer_dlog( p2p_conn_log, conn, "async_read diff socket closing");
                  boost::system::error_code ec;
                  socket->shutdown( tcp::socket::shutdown_both, ec );
                  socket->close( ec );
                  return;
               }

               bool close_connection = false;
               try {
                  if( !ec ) {
                     if (bytes_transferred > conn->pending_message_buffer.bytes_to_write()) {
                        peer_elog( p2p_conn_log, conn, "async_read_some callback: bytes_transfered = {}, buffer.bytes_to_write = {}",
                                   bytes_transferred, conn->pending_message_buffer.bytes_to_write() );
                     }
                     SYS_ASSERT(bytes_transferred <= conn->pending_message_buffer.bytes_to_write(), plugin_exception, "");
                     conn->pending_message_buffer.advance_write_ptr(bytes_transferred);
                     while (conn->pending_message_buffer.bytes_to_read() > 0) {
                        uint32_t bytes_in_buffer = conn->pending_message_buffer.bytes_to_read();

                        if (bytes_in_buffer < message_header_size) {
                           conn->outstanding_read_bytes = message_header_size - bytes_in_buffer;
                           break;
                        } else {
                           uint32_t message_length;
                           auto index = conn->pending_message_buffer.read_index();
                           conn->pending_message_buffer.peek(&message_length, sizeof(message_length), index);
                           if(message_length > def_max_message_size || message_length == 0) {
                              peer_elog( p2p_conn_log, conn, "incoming message length unexpected ({})", message_length);
                              close_connection = true;
                              break;
                           }

                           auto total_message_bytes = message_length + message_header_size;

                           if (bytes_in_buffer >= total_message_bytes) {
                              conn->pending_message_buffer.advance_read_ptr(message_header_size);
                              conn->consecutive_immediate_connection_close = 0;
                              if (!conn->process_next_message(message_length)) {
                                 return;
                              }
                           } else {
                              auto outstanding_message_bytes = total_message_bytes - bytes_in_buffer;
                              auto available_buffer_bytes = conn->pending_message_buffer.bytes_to_write();
                              if (outstanding_message_bytes > available_buffer_bytes) {
                                 conn->pending_message_buffer.add_space( outstanding_message_bytes - available_buffer_bytes );
                              }

                              conn->outstanding_read_bytes = outstanding_message_bytes;
                              break;
                           }
                        }
                     }
                     if( !close_connection ) conn->start_read_message();
                  } else {
                     if (ec.value() != boost::asio::error::eof) {
                        peer_elog( p2p_conn_log, conn, "Error reading message: {}", ec.message() );
                     } else {
                        peer_ilog( p2p_conn_log, conn, "Peer closed connection" );
                     }
                     close_connection = true;
                  }
               }
               catch ( const std::bad_alloc& )
               {
                 throw;
               }
               catch ( const boost::interprocess::bad_alloc& )
               {
                 throw;
               }
               catch(const fc::exception &ex)
               {
                  peer_elog( p2p_conn_log, conn, "Exception in handling read data {}", ex.to_string() );
                  close_connection = true;
               }
               catch(const std::exception &ex) {
                  peer_elog( p2p_conn_log, conn, "Exception in handling read data: {}", ex.what() );
                  close_connection = true;
               }
               catch (...) {
                  peer_elog( p2p_conn_log, conn, "Undefined exception handling read data" );
                  close_connection = true;
               }

               if( close_connection ) {
                  peer_dlog( p2p_conn_log, conn, "Closing connection" );
                  conn->close();
               }
         }));
      } catch (...) {
         peer_elog( p2p_conn_log, this, "Undefined exception in start_read_message, closing connection" );
         close();
      }
   }

   // called from connection strand
   void connection::advance_to_frame_end( uint32_t bytes_before, uint32_t message_length ) {
      const uint32_t consumed = bytes_before - pending_message_buffer.bytes_to_read();
      // Frame parsers read through fc::bounded_datastream limited to message_length, so they can
      // never consume past the declared frame; assert to catch any future path that omits the bound.
      SYS_ASSERT( consumed <= message_length, plugin_exception,
                  "frame parser consumed {} bytes, exceeding declared length {}", consumed, message_length );
      pending_message_buffer.advance_read_ptr( message_length - consumed );
   }

   // called from connection strand
   bool connection::process_next_message( uint32_t message_length ) {
      // A closing connection, or one whose queued go-away ends its session once written, processes nothing more.
      if( go_away_queued || closed() )
         return false;
      bytes_received += message_length;
      last_bytes_received = get_time();
      try {
         auto now = latest_msg_time = std::chrono::steady_clock::now();

         // if next message is a block we already have, exit early. Bound the type-tag peek to the
         // declared frame so a truncated frame cannot source its routing tag from a pipelined frame.
         auto peek_ds = pending_message_buffer.create_peek_datastream();
         fc::bounded_datastream bounded_peek( peek_ds, message_length );
         unsigned_int which{};
         fc::raw::unpack( bounded_peek, which );

         msg_type_t net_msg = to_msg_type_t(which.value);

         // Keep expensive or stateful messages behind the session gate. The
         // first accepted handshake establishes peer chain/protocol identity;
         // optional peer_auth then proves the configured node key.
         if( !(peer_session_established.load(std::memory_order_relaxed) &&
               peer_authenticated.load(std::memory_order_relaxed)) &&
             !is_pre_session_control_message(net_msg) ) {
            peer_wlog( p2p_conn_log, this,
                       "Dropping {} message before peer handshake/authentication completes", to_index(net_msg) );
            pending_message_buffer.advance_read_ptr( message_length );
            return true;
         }

         if( net_msg == msg_type_t::signed_block ) {
            latest_blk_time = now;
            return process_next_block_message( message_length );
         } else if( net_msg == msg_type_t::transaction_message ) {
            return process_next_trx_message( message_length );
         } else if( net_msg == msg_type_t::transaction_notice_message ) {
            return process_next_trx_notice_message( message_length );
         } else if( net_msg == msg_type_t::vote_message ) {
            return process_next_vote_message( message_length );
         } else {
            // Confine the generic net_message parse to the declared frame, then advance to the
            // frame boundary so an under-length message cannot read into the next pipelined frame.
            const auto bytes_before = pending_message_buffer.bytes_to_read();
            auto mb_ds = pending_message_buffer.create_datastream();
            fc::bounded_datastream ds( mb_ds, message_length );
            net_message msg;
            fc::raw::unpack( ds, msg );
            advance_to_frame_end( bytes_before, message_length );
            msg_handler m( shared_from_this() );
            std::visit( m, msg );
         }

      } catch( const fc::exception& e ) {
         peer_wlog( p2p_msg_log, this, "Exception in handling message: {}", e.to_detail_string() );
         close();
         return false;
      }
      return true;
   }

   // called from connection strand
   bool connection::process_next_block_message(uint32_t message_length) {
      // Bound the header peek to the declared frame so the block id is derived only from this
      // frame's bytes, never from a pipelined frame following an under-length block.
      auto peek_ds = pending_message_buffer.create_peek_datastream();
      fc::bounded_datastream bounded_peek( peek_ds, message_length );
      unsigned_int which{};
      fc::raw::unpack( bounded_peek, which ); // throw away
      block_header bh;
      fc::raw::unpack( bounded_peek, bh );
      const block_id_type blk_id = bh.calculate_id();
      const uint32_t blk_num = last_received_block_num = block_header::num_from_id(blk_id);
      const fc::time_point now = fc::time_point::now();
      my_impl->last_block_received_time = last_received_block_time = now;
      const fc::microseconds age(now - bh.timestamp);
      if( my_impl->dispatcher.have_block( blk_id ) ) {
         pending_message_buffer.advance_read_ptr( message_length ); // advance before any send

         // if we have the block then it has been header validated, add for this connection_id
         my_impl->dispatcher.add_peer_block(blk_id, connection_id);
         send_block_nack(blk_id);

         peer_dlog( p2p_blk_log, this, "already received block {}, id {}..., latency {}ms",
                    blk_num, blk_id.short_id(), age.count()/1000 );
         my_impl->sync_master->sync_recv_block( shared_from_this(), blk_id, blk_num, age );

         return true;
      }
      peer_dlog( p2p_blk_log, this, "received block {}, id {}..., latency: {}ms, head {}, fhead {}",
                 bh.block_num(), blk_id.short_id(), age.count()/1000,
                 my_impl->get_chain_head_num(), my_impl->get_fork_db_head_num());
      if( !my_impl->sync_master->syncing_from_peer() ) { // guard against peer thinking it needs to send us old blocks
         block_num_type fork_db_root_num = my_impl->get_fork_db_root_num();
         if( blk_num <= fork_db_root_num ) {
            pending_message_buffer.advance_read_ptr( message_length ); // advance before any send
            peer_dlog( p2p_blk_log, this, "received block {} less than froot {}", blk_num, fork_db_root_num );
            answer_block_at_or_below_root(blk_id);

            return true;
         }
      } else {
         block_sync_bytes_received += message_length;
         uint32_t fork_db_root_num = my_impl->get_fork_db_root_num();
         const bool block_le_lib = blk_num <= fork_db_root_num;
         if (block_le_lib) {
            peer_dlog( p2p_blk_log, this, "received block {} less than froot {} while syncing", blk_num, fork_db_root_num );
            pending_message_buffer.advance_read_ptr( message_length ); // advance before any send
         }
         my_impl->sync_master->sync_recv_block(shared_from_this(), blk_id, blk_num, age);
         if (block_le_lib)
            return true;
      }

      // Confine the full block unpack to the declared frame. The datastream_mirror captures the
      // packed block bytes for relay (consumed by fc::raw::unpack(signed_block)); wrapping a
      // bounded_datastream preserves that capture while preventing reads from crossing the frame.
      const auto bytes_before = pending_message_buffer.bytes_to_read();
      auto mb_ds = pending_message_buffer.create_datastream();
      fc::bounded_datastream bounded_ds( mb_ds, message_length );
      fc::raw::unpack( bounded_ds, which );

      fc::datastream_mirror ds( bounded_ds, message_length );
      shared_ptr<signed_block> ptr = std::make_shared<signed_block>();
      fc::raw::unpack( ds, *ptr );
      advance_to_frame_end( bytes_before, message_length );

      handle_message( blk_id, std::move( ptr ), now );
      return true;
   }

   // called from connection strand
   bool connection::process_next_trx_message(uint32_t message_length) {
      if( !my_impl->p2p_accept_transactions ) {
         peer_dlog( p2p_trx_log, this, "p2p-accept-transaction=false - dropping trx" );
         pending_message_buffer.advance_read_ptr( message_length );
         return true;
      }
      if (my_impl->sync_master->is_behind(my_impl->fork_db_head_time)) {
         peer_dlog(p2p_trx_log, this, "syncing, dropping trx");
         pending_message_buffer.advance_read_ptr( message_length );
         return true;
      }

      // Early dedup: check if we already have this transaction — zero heap allocations on the duplicate path.
      // Consume which + trx_digest from buffer
      // Wire format: [which (varint)][trx_digest (32 bytes)][packed_transaction ...]
      // Bound the header and any body decoding to this frame. A read past the bound throws and
      // process_next_message closes the peer before any bytes of the next frame can be consumed.
      auto mb_ds = pending_message_buffer.create_datastream();
      fc::bounded_datastream ds( mb_ds, message_length );
      unsigned_int which{};
      fc::raw::unpack( ds, which );
      trx_digest_type trx_digest;
      fc::raw::unpack( ds, trx_digest );
      if( my_impl->dispatcher.have_peer_txn( trx_digest, *this ) ) {
         peer_dlog( p2p_trx_log, this, "got a duplicate transaction - dropping, digest {}", trx_digest );
         ds.skip( ds.remaining() );
         return true;
      }

      auto drop_trx = [this](uint32_t in_progress_size) {
         if (my_impl->increment_dropped_trxs) {
            my_impl->increment_dropped_trxs();
         }
         const auto now = fc::time_point::now();
         if (now - trx_in_progress_drop_log_interval >= last_dropped_trx_msg_time) {
            last_dropped_trx_msg_time = now;
            peer_wlog(p2p_trx_log, this, "Dropping trx: {} ({} bytes in progress)", trx_in_progress_drop_reason,
                      in_progress_size);
         }
      };

      const uint32_t before_decode = trx_in_progress_size.load();
      if (before_decode >= net_utils::def_max_trx_in_progress_size) {
         ds.skip( ds.remaining() );
         drop_trx(before_decode);
         return true;
      }

      auto ptr = std::make_shared<packed_transaction>();
      fc::raw::unpack( ds, *ptr );
      ds.skip( ds.remaining() );
      if( const trx_digest_type actual{*ptr}; actual != trx_digest ) {
         peer_wlog( p2p_trx_log, this, "transaction_message digest mismatch for transaction {}: wire={} actual={}",
                    ptr->id(), trx_digest, actual );
         close();
         return true;
      }

      // Completion can release bytes during decoding. Only this strand can charge new bytes.
      const uint32_t in_progress_size = trx_in_progress_size.load();
      const size_t trx_size = ptr->get_estimated_size();
      if (!net_utils::fits_trx_in_progress_budget(in_progress_size, trx_size)) {
         drop_trx(in_progress_size);
         // ABI resolution reads chain state and belongs on the application thread.
         my_impl->producer_plug->log_failed_transaction(ptr->id(), {}, trx_in_progress_drop_reason.data());
         return true;
      }

      auto[trx_entries_sz, have_trx] = my_impl->dispatcher.add_peer_txn( trx_digest, ptr->expiration(), *this );
      if (trx_entries_sz > def_max_trx_entries_per_conn_size) {
         peer_wlog(p2p_conn_log, this, "Max tracked trx reached {}, closing", trx_entries_sz);
         close();
         return true;
      }

      if( have_trx ) {
         peer_dlog( p2p_trx_log, this, "got a duplicate transaction - dropping {}", ptr->id() );
         return true;
      }

      const auto& tid = ptr->id();
      peer_dlog( p2p_trx_log, this, "received packed_transaction {}", tid );

      if (message_length < def_trx_notice_min_size) {
         // transfer packed transaction is ~170 bytes, transaction notice is 41 bytes
         fc_dlog( p2p_trx_log, "trx notice not sent, trx size {}", message_length);
      } else {
         fc_dlog( p2p_trx_log, "send trx notice, trx size {}", message_length);
         my_impl->dispatcher.bcast_transaction_notify(ptr, trx_digest);
      }

      handle_message( ptr, static_cast<uint32_t>(trx_size) );
      return true;
   }

   // called from connection strand
   bool connection::process_next_trx_notice_message(uint32_t message_length) {
      if( !my_impl->p2p_accept_transactions ) {
         peer_dlog( p2p_trx_log, this, "p2p-accept-transaction=false - dropping trx notice" );
         pending_message_buffer.advance_read_ptr( message_length );
         return true;
      }
      if (my_impl->sync_master->is_behind(my_impl->fork_db_head_time)) {
         peer_dlog(p2p_trx_log, this, "syncing, dropping trx notice");
         pending_message_buffer.advance_read_ptr( message_length );
         return true;
      }

      // Confine the notice parse to the declared frame so the tracked transaction digest cannot be
      // sourced from a following pipelined frame, then advance to the frame boundary.
      const auto bytes_before = pending_message_buffer.bytes_to_read();
      auto mb_ds = pending_message_buffer.create_datastream();
      fc::bounded_datastream ds( mb_ds, message_length );
      unsigned_int which{};
      fc::raw::unpack( ds, which );
      transaction_notice_message msg;
      fc::raw::unpack( ds, msg );
      advance_to_frame_end( bytes_before, message_length );

      size_t trx_entries_sz = my_impl->dispatcher.add_peer_txn_notice( msg.digest, *this );
      if (trx_entries_sz > def_max_trx_entries_per_conn_size) {
         peer_wlog(p2p_conn_log, this, "Max tracked trx reached {}, closing", trx_entries_sz);
         close();
      }

      handle_message( msg );

      return true;
   }

// called from connection strand
   bool connection::process_next_vote_message(uint32_t message_length) {
      if( !my_impl->p2p_accept_votes ) {
         peer_dlog( p2p_trx_log, this, "p2p_accept_votes=false - dropping vote" );
         pending_message_buffer.advance_read_ptr( message_length );
         return true;
      }

      // Early dedup: consume which + vote_id from buffer
      // Wire format: [which (varint)][vote_id (32 bytes)][vote_message ...]
      // See process_next_trx_message: bound the entire parse to the declared frame so an under-length
      // frame throws (the caller then closes the peer and stops the read loop) rather than reading the
      // id or body from a following pipelined frame. The bound also keeps the duplicate-path advance
      // below from underflowing.
      const auto bytes_before = pending_message_buffer.bytes_to_read();
      auto mb_ds = pending_message_buffer.create_datastream();
      fc::bounded_datastream ds( mb_ds, message_length );
      unsigned_int which{};
      fc::raw::unpack( ds, which );
      assert(to_msg_type_t(which) == msg_type_t::vote_message); // verified by caller
      vote_id_type vote_id;
      fc::raw::unpack( ds, vote_id );
      const auto header_bytes = bytes_before - pending_message_buffer.bytes_to_read();

      if( my_impl->dispatcher.have_vote( vote_id ) ) {
         peer_dlog( vote_logger, this, "duplicate vote - dropping {}", vote_id );
         pending_message_buffer.advance_read_ptr( message_length - header_bytes );
         return true;
      }
      vote_message_ptr ptr = std::make_shared<vote_message>();
      // ds is bounded to message_length, so the body cannot be unpacked from bytes belonging to a
      // following pipelined frame; advance to the frame boundary once the body is consumed.
      fc::raw::unpack( ds, *ptr );
      advance_to_frame_end( bytes_before, message_length );

      // Validate that the wire vote_id matches the actual computed vote_id.
      auto computed_vote_id = compute_vote_id(*ptr);
      if( computed_vote_id != vote_id ) {
         peer_wlog( vote_logger, this, "vote_message ID mismatch: wire={} actual={}", vote_id, computed_vote_id );
         close();
         return true;
      }

      handle_message( ptr );
      return true;
   }

   // called from connection strand
   void connection::send_block_nack(const block_id_type& block_id) {
      if (my_impl->p2p_disable_block_nack)
         return;

      if (my_impl->sync_master->syncing_from_peer())
         return;

      peer_dlog(p2p_blk_log, this, "Sending nack {}", block_header::num_from_id(block_id));

      buffer_factory buff_factory;
      const auto& send_buffer = buff_factory.get_send_buffer( block_nack_message{block_id} );

      enqueue_buffer( msg_type_t::block_nack_message, std::nullopt, queued_buffer::queue_t::general, send_buffer, go_away_reason::no_reason );
   }

   void net_plugin_impl::plugin_shutdown() {
      thread_pool.stop();
   }

   // call only from main application thread
   void net_plugin_impl::update_chain_info() {
      const block_handle root = chain_plug->chain().fork_db_root();
      update_chain_info( root.id(), root.block_time() );
   }

   // call only from main application thread
   // called from irreversible block signal
   void net_plugin_impl::update_chain_info(const block_id_type& fork_db_root_id, fc::time_point fork_db_root_time) {
      controller& cc = chain_plug->chain();
      uint32_t fork_db_root_num = 0, head_num = 0, fork_db_head_num = 0;
      auto head = cc.head();
      const block_handle fork_db_head = cc.fork_db_head();
      {
         fc::lock_guard g( chain_info_mtx );
         chain_info.fork_db_root_id = fork_db_root_id;
         chain_info.fork_db_root_num = fork_db_root_num = block_header::num_from_id(fork_db_root_id);
         chain_info.fork_db_root_time = fork_db_root_time;
         chain_info.head_id = head.id();
         chain_info.head_num = head_num = block_header::num_from_id(chain_info.head_id);
         chain_info.fork_db_head_id = fork_db_head.id();
         chain_info.fork_db_head_num = fork_db_head_num = block_header::num_from_id(chain_info.fork_db_head_id);
      }
      // Update atomic scalars for lock-free reads on hot paths
      chain_fork_db_root_num.store(fork_db_root_num, std::memory_order_release);
      chain_head_num.store(head_num, std::memory_order_release);
      chain_fork_db_head_num.store(fork_db_head_num, std::memory_order_release);
      head_block_time = head.block_time();
      fork_db_head_time = fork_db_head.block_time();
      fc_dlog( p2p_log, "updating chain info froot {} head {} fhead {}", fork_db_root_num, head_num, fork_db_head_num);
   }

   net_plugin_impl::chain_info_t net_plugin_impl::get_chain_info() const {
      fc::lock_guard g( chain_info_mtx );
      return chain_info;
   }

   uint32_t net_plugin_impl::get_fork_db_root_num() const {
      return chain_fork_db_root_num.load(std::memory_order_acquire);
   }

   uint32_t net_plugin_impl::get_chain_head_num() const {
      return chain_head_num.load(std::memory_order_acquire);
   }

   uint32_t net_plugin_impl::get_fork_db_head_num() const {
      return chain_fork_db_head_num.load(std::memory_order_acquire);
   }

   bool connection::is_valid( const handshake_message& msg ) const {
      // Do some basic validation of an incoming handshake_message, so things
      // that really aren't handshake messages can be quickly discarded without
      // affecting state.
      bool valid = true;
      const uint32_t froot_num = block_header::num_from_id(msg.fork_db_root_id);
      const uint32_t fhead_num = block_header::num_from_id(msg.fork_db_head_id);
      if (froot_num > fhead_num) {
         peer_wlog( p2p_msg_log, this, "Handshake message validation: last irreversible ({}) is greater than fhead ({})",
                  froot_num, fhead_num );
         valid = false;
      }

      if (msg.p2p_address.empty()) {
         peer_wlog( p2p_msg_log, this, "Handshake message validation: p2p_address is null string" );
         valid = false;
      } else if( msg.p2p_address.length() > net_utils::max_handshake_str_length ) {
         peer_wlog( p2p_msg_log, this, "Handshake message validation: p2p_address too large: {}",
                    fc::escape_string(msg.p2p_address.substr(0, 64), nullptr) + "..." );
         valid = false;
      } else {
         // fc::escape_string returns true if control chars or invalid UTF-8 were found
         std::string escaped;
         if( fc::escape_string(msg.p2p_address, escaped, nullptr) ) {
            peer_wlog( p2p_msg_log, this, "Handshake message validation: p2p_address contains unsafe characters: {}",
                       escaped );
            valid = false;
         }
      }

      if( msg.agent.length() > net_utils::max_handshake_str_length ) {
         peer_wlog( p2p_msg_log, this, "Handshake message validation: agent field too large: {}",
                    fc::escape_string(msg.agent.substr(0, 64), nullptr) + "..." );
         valid = false;
      } else {
         std::string escaped;
         if( fc::escape_string(msg.agent, escaped, nullptr) ) {
            peer_wlog( p2p_msg_log, this, "Handshake message validation: agent contains unsafe characters: {}",
                       escaped );
            valid = false;
         }
      }
      return valid;
   }

   // thread safe
   bool connection::states_node_id( const fc::sha256& node_id ) const {
      if( !connected() || go_away_queued )
         return false;
      fc::lock_guard g( conn_mtx );
      return last_handshake_recv.node_id == node_id;
   }

   // called from connection strand
   void connection::close_inbound_duplicates() {
      if( incoming() || my_impl->node_id < conn_node_id )
         return;
      my_impl->connections.for_each_connection( [this]( const connection_ptr& c ) {
         if( !c->incoming() || !c->states_node_id( conn_node_id ) )
            return;
         boost::asio::post( c->strand, [c]() {
            if( c->closed() || c->go_away_queued )
               return;
            peer_dlog( p2p_conn_log, c, "sending go_away duplicate, this node dialed the same node" );
            c->no_retry = go_away_reason::duplicate;
            c->enqueue( go_away_message{ go_away_reason::duplicate, c->conn_node_id } );
         } );
      } );
   }

   // called from connection strand
   bool connection::accept_claimed_head( uint32_t head_num ) {
      const net_plugin_impl::chain_info_t chain_info = my_impl->get_chain_info();
      const uint64_t highest = net_utils::highest_reachable_block_num( chain_info.fork_db_root_num,
                                                                       chain_info.fork_db_root_time,
                                                                       fc::time_point::now() );
      if( head_num <= highest )
         return true;
      peer_wlog( p2p_conn_log, this, "peer claims block {}, above {}, the highest the chain can have reached; closing. "
                                     "If this happens with every peer, check this node's clock", head_num, highest );
      adjust_peer_score(peer_scoring::benign_close);
      no_retry = go_away_reason::benign_other;
      enqueue( go_away_message{ go_away_reason::benign_other } );
      return false;
   }

   // called from connection strand
   void connection::handle_message( const handshake_message& msg ) {
      if( !is_valid( msg ) ) {
         peer_wlog( p2p_msg_log, this, "bad handshake message");
         adjust_peer_score(peer_scoring::fatal_violation);
         no_retry = go_away_reason::fatal_other;
         enqueue( go_away_message{ go_away_reason::fatal_other } );
         return;
      }
      // A session opens with one generation-1 handshake, where the checks and max-clients admission below run; refuse
      // a session that skips it.
      const bool first_handshake = !peer_session_established.load(std::memory_order_relaxed);
      if( first_handshake && msg.generation != 1 ) {
         // benign_other so the peer redials; a peer that lost its first handshake to a close sends generation 2
         peer_wlog( p2p_msg_log, this, "first handshake has generation {}, not 1", msg.generation );
         no_retry = go_away_reason::benign_other;
         enqueue( go_away_message{ go_away_reason::benign_other } );
         return;
      }
      if( msg.chain_id != my_impl->chain_id ) {
         peer_ilog( p2p_conn_log, this, "Peer on a different chain. Closing connection" );
         no_retry = go_away_reason::wrong_chain;
         enqueue( go_away_message(go_away_reason::wrong_chain) );
         return;
      }
      if( !first_handshake && msg.node_id != conn_node_id ) {
         peer_wlog( p2p_msg_log, this, "handshake states another node id than the first of the session" );
         adjust_peer_score(peer_scoring::fatal_violation);
         no_retry = go_away_reason::fatal_other;
         enqueue( go_away_message{ go_away_reason::fatal_other } );
         return;
      }

      const uint32_t peer_froot = block_header::num_from_id(msg.fork_db_root_id);
      const uint32_t peer_fhead = block_header::num_from_id(msg.fork_db_head_id);

      peer_dlog( p2p_msg_log, this, "received handshake gen {}, froot {}, fhead {}",
                 msg.generation, peer_froot, peer_fhead );
      if( !accept_claimed_head( peer_fhead ) )
         return;

      peer_fork_db_root_num.store( peer_froot, std::memory_order_relaxed );
      peer_fork_db_head_block_num = peer_fhead;
      fc::unique_lock g_conn( conn_mtx );
      last_handshake_recv = msg;
      g_conn.unlock();

      set_state(connection_state::connected);
      if (first_handshake) {
         if( msg.node_id == my_impl->node_id) {
            peer_ilog( p2p_conn_log, this, "Self connection detected node_id {}. Closing connection", msg.node_id);
            no_retry = go_away_reason::self;
            enqueue( go_away_message( go_away_reason::self ) );
            return;
         }

         short_agent_name = msg.agent.substr( msg.agent.size() > 1 && msg.agent[0] == '"' ? 1 : 0, 15);
         log_p2p_address = msg.p2p_address;
         fc::unique_lock g_conn( conn_mtx );
         p2p_address = msg.p2p_address;
         unique_conn_node_id = msg.node_id.short_id();
         g_conn.unlock();

         my_impl->mark_configured_bp_connection(this);
         if (incoming())
            my_impl->mark_inbound_bp_connection(this);

         if( incoming() ) {
            if (auto [host, port, type] = net_utils::split_host_port_type(msg.p2p_address); !host.empty())
               set_peer_connection_type( msg.p2p_address);
            else
               peer_dlog(p2p_msg_log, this, "Invalid handshake p2p_address {}", msg.p2p_address);
         } else {
            // peer p2p_address may contain trx or blk only request, honor requested connection type
            set_peer_connection_type(msg.p2p_address);
         }

         // When two nodes dial each other, the one with the higher node id keeps the session it dialed and turns the
         // other away, here or in close_inbound_duplicates(). The other node does neither, so they never close both.
         // A node id is only stated, so sessions that peers dialed are never held against one another, nor are those this
         // node dialed; and one it dialed does not count before the peer has authenticated, when it has to.
         peer_dlog( p2p_conn_log, this, "checking for duplicate" );
         auto is_duplicate = [&](const connection_ptr& check) {
            return !check->incoming() && check->peer_authenticated && check->states_node_id( msg.node_id );
         };
         if (incoming() && my_impl->node_id > msg.node_id && my_impl->connections.any_of_connections(is_duplicate)) {
            peer_dlog( p2p_conn_log, this, "sending go_away duplicate, msg.p2p_address: {}", msg.p2p_address );
            no_retry = go_away_reason::duplicate;
            enqueue(go_away_message{go_away_reason::duplicate, conn_node_id});
            return;
         }

         protocol_version = net_plugin_impl::to_protocol_version(msg.network_version);
         if( protocol_version < net_version_min ) {
            peer_ilog( p2p_conn_log, this, "Peer protocol version {} below minimum {}, disconnecting",
                       static_cast<uint16_t>(protocol_version.load()), static_cast<uint16_t>(net_version_min) );
            no_retry = go_away_reason::wrong_version;
            enqueue( go_away_message( go_away_reason::wrong_version ) );
            return;
         }
         if( protocol_version != net_version ) {
            peer_ilog( p2p_conn_log, this, "Local network version different: {} Remote version: {}",
                       static_cast<uint16_t>(net_version), static_cast<uint16_t>(protocol_version.load()) );
         } else {
            peer_dlog( p2p_conn_log, this, "Local network version: {}", static_cast<uint16_t>(net_version) );
         }

         conn_node_id = msg.node_id;
         short_conn_node_id = conn_node_id.short_id();
         peer_auth_nonce = msg.auth_nonce;

         uint32_t fork_db_root_num = my_impl->get_fork_db_root_num();

         peer_dlog( p2p_blk_log, this, "handshake check froot {}, peer_froot {}", fork_db_root_num, peer_froot );

         if( peer_froot <= fork_db_root_num && peer_froot > 0 ) {
            try {
               auto [on_fork, unknown_block] = block_on_fork(msg.fork_db_root_id); // thread safe
               if (unknown_block) {
                  // can be not found if running with a truncated block log
                  peer_dlog( p2p_blk_log, this, "peer froot block {} is unknown", peer_froot );
               } else if (on_fork) {
                  peer_wlog( p2p_conn_log, this, "Peer chain is forked, sending: forked go away" );
                  no_retry = go_away_reason::forked;
                  enqueue( go_away_message( go_away_reason::forked ) );
                  return;
               }
            } catch( ... ) {
               peer_wlog( p2p_blk_log, this, "caught an exception getting block id for {}", peer_froot );
            }
         }

         // With auto bp peering, max_client_count is enforced here rather than in create_session(): a bp peer is told
         // from a client by its handshake's p2p_address as well as its source address. Every check above that turns
         // the connection away returns, and only an admitted session goes on to be established.
         if( !my_impl->admit_client(shared_from_this()) ) {
            return;
         }

         if( sent_handshake_count == 0 ) {
            send_handshake( handshake_send::always );
         }

         // The session gate opens after the initial generation-1 handshake passes
         // validation; later heartbeat handshakes keep the session state current.
         peer_session_established.store(true, std::memory_order_relaxed);
         if( my_impl->needs_auth() ) {
            // Unauthenticated until its peer_auth_message verifies. The dialer signs now. The responder signs once
            // the dialer's signature verifies, in handle_message(peer_auth_message), so it signs nothing for a peer
            // that has not authenticated.
            peer_authenticated.store(false, std::memory_order_relaxed);
            if( !incoming() ) {
               boost::asio::post(strand, [c = shared_from_this()]() {
                  if( !c->closed() )
                     c->send_peer_auth();
               });
            }
         } else {
            close_inbound_duplicates();
            clear_benign_no_retry(); // with authentication, handle_message(peer_auth_message) clears it
            // Queue initial gossip behind the handshake posted above so the peer's session gate can accept it.
            boost::asio::post(strand, [c = shared_from_this()]() {
               if( !c->closed() )
                  c->send_gossip_bp_peers_initial_message();
            });
         }
      }

      // Defer sync negotiation until peer is authenticated. The auth exchange
      // must complete before sync requests are sent, otherwise they get dropped
      // by the peer's message gate. handle_message(peer_auth_message) re-runs
      // recv_handshake after authentication succeeds.
      if( peer_session_established.load(std::memory_order_relaxed) &&
          peer_authenticated.load(std::memory_order_relaxed) ) {
         uint32_t nblk_combined_latency = calc_block_latency();
         my_impl->sync_master->recv_handshake( shared_from_this(), msg, nblk_combined_latency );
      }
   }

   // called from connection strand
   void connection::handle_message( const peer_auth_message& msg ) {
      if( !my_impl->needs_auth() ) {
         peer_dlog( p2p_msg_log, this, "Ignoring peer_auth_message, allowed-connection=any" );
         return;
      }
      const fc::sha256 digest =
         peer_auth::compute_auth_digest(my_impl->node_id, conn_node_id, my_impl->chain_id, auth_nonce);
      chain::public_key_type recovered;
      try {
         recovered = fc::crypto::public_key::recover(msg.sig, digest);
      } catch (...) {
         peer_wlog( p2p_conn_log, this, "Invalid auth signature" );
         no_retry = go_away_reason::authentication;
         enqueue( go_away_message{go_away_reason::authentication} );
         return;
      }
      if( recovered != msg.key ) {
         peer_wlog( p2p_conn_log, this, "Auth key mismatch" );
         no_retry = go_away_reason::authentication;
         enqueue( go_away_message{go_away_reason::authentication} );
         return;
      }
      if( !my_impl->is_key_authorized(msg.key) ) {
         peer_wlog( p2p_conn_log, this, "Unauthorized peer key" );
         no_retry = go_away_reason::authentication;
         enqueue( go_away_message{go_away_reason::authentication} );
         return;
      }
      peer_ilog( p2p_conn_log, this, "Peer authenticated successfully" );
      // The responder signs now that the dialer has authenticated. It queues its peer_auth_message before marking
      // the dialer authenticated, which lets broadcasts reach the dialer, so the dialer gets it first.
      if( incoming() )
         send_peer_auth();
      peer_authenticated = true; // not relaxed: an inbound session that this scan misses then finds this one
      close_inbound_duplicates();
      clear_benign_no_retry();
      // Re-process peer's handshake now that auth is complete; initial
      // handshake handling deferred sync negotiation while the peer was gated.
      {
         fc::unique_lock g_conn( conn_mtx );
         if( last_handshake_recv.generation > 0 ) {
            auto last_hs = last_handshake_recv;
            g_conn.unlock();
            uint32_t nblk_combined_latency = calc_block_latency();
            my_impl->sync_master->recv_handshake( shared_from_this(), last_hs, nblk_combined_latency );
         }
      }
   }

   // called from connection strand
   uint32_t connection::calc_block_latency() {
      uint32_t nblk_combined_latency = 0;
      if (peer_ping_time_ns != std::numeric_limits<uint64_t>::max()) {
         // number of blocks syncing node is behind from a peer node, round up
         uint32_t nblk_behind_by_net_latency = std::lround(static_cast<double>(peer_ping_time_ns.load()) / static_cast<double>(block_interval_ns));
         // peer_ping_time_ns includes time there and back, include round trip time as the block latency is used to compensate for communication back
         nblk_combined_latency = nblk_behind_by_net_latency;
         // message in the log below is used in p2p_high_latency_test.py test
         peer_dlog(p2p_conn_log, this, "Network latency is {}ms, {} blocks discrepancy by network latency, {} blocks discrepancy expected once message received",
                   peer_ping_time_ns / 2 / 1000000, nblk_behind_by_net_latency, nblk_combined_latency);
      }
      return nblk_combined_latency;
   }

   void connection::handle_message( const go_away_message& msg ) {
      peer_wlog( p2p_conn_log, this, "received go_away_message, reason = {}", reason_str( msg.reason ) );

      bool retry = no_retry == go_away_reason::no_reason; // if no previous go away message
      no_retry = msg.reason;
      if( msg.reason == go_away_reason::duplicate ) {
         conn_node_id = msg.node_id;
      }
      if( msg.reason == go_away_reason::wrong_version ) {
         if( !retry ) no_retry = go_away_reason::fatal_other; // only retry once on wrong version
      }
      else if ( msg.reason == go_away_reason::benign_other ) {
         if ( retry ) peer_dlog( p2p_conn_log, this, "received benign_other reason, retrying to connect");
      }
      else {
         retry = false;
      }
      flush_queues();

      close( retry ); // reconnect if wrong_version
   }

   void connection::handle_message( const time_message& msg ) {
      peer_dlog( p2p_msg_log, this, "received time_message: {}, org: {}", msg, org.count() );

      // If the transmit timestamp is zero, the peer is horribly broken.
      if(msg.xmt == 0)
         return; // invalid timestamp

      // We've already lost however many microseconds it took to dispatch the message, but it can't be helped.
      msg.dst = get_time().count();

      if (msg.org != 0) {
         if (msg.org == org.count()) {
            auto ping = msg.dst - msg.org;
            peer_dlog(p2p_msg_log, this, "send_time ping {}us", ping / 1000);
            peer_ping_time_ns = ping;
         } else {
            // a diff time loop is in progress, ignore this message as it is not the one we want
            return;
         }
      }

      std::chrono::nanoseconds msg_xmt{msg.xmt};
      if (msg_xmt == xmt)
         return; // duplicate packet

      xmt = msg_xmt;

      if( msg.org == 0 ) {
         send_time( msg );
         return;  // We don't have enough data to perform the calculation yet.
      }

      if (org != std::chrono::nanoseconds{0}) {
         std::chrono::nanoseconds rec{msg.rec};
         int64_t offset = (double((rec - org).count()) + double(msg_xmt.count() - msg.dst)) / 2.0;

         // Outbound = our send to peer's receive (org -> rec). Inbound = peer's reply to our handle (xmt -> dst).
         // Sign of offset shows direction; magnitude is the asymmetry. Possible causes: (a) our send queue is backed
         // up (large outbound); (b) our connection-strand processing is behind real-time (large inbound); (c) actual
         // clock skew between this node and the peer (NTP drift) which the offset formula assumes is symmetric and
         // would attribute to either direction. Persistent same-sign offsets across many peers point at (a)/(b);
         // a single peer drifting alone points at (c).
         if (std::abs(offset) > block_interval_ns) {
            const int64_t outbound_ms = (rec.count() - org.count()) / 1'000'000;
            const int64_t inbound_ms  = (msg.dst - msg_xmt.count()) / 1'000'000;
            peer_wlog(p2p_msg_log, this,
                      "Peer message latency asymmetry or clock skew: outbound {} ms, inbound {} ms, offset {} ms",
                      outbound_ms, inbound_ms, offset / 1'000'000);
         }
      }
      org = std::chrono::nanoseconds{0};

      fc::unique_lock g_conn( conn_mtx );
      if( last_handshake_recv.generation == 0 ) {
         g_conn.unlock();
         send_handshake();
      }

      // make sure we also get the latency we need
      if (peer_ping_time_ns == std::numeric_limits<uint64_t>::max()) {
         send_time();
      }
   }

   void connection::handle_message( const peer_status_notice& msg ) {
      set_state(connection_state::connected);
      if( !is_blocks_connection() ) {
         peer_dlog( p2p_blk_log, this, "ignoring peer_status_notice on transaction only connection" );
         return;
      }
      const uint32_t root_num = block_header::num_from_id(msg.fork_db_root_id);
      const uint32_t head_num = block_header::num_from_id(msg.fork_db_head_id);
      if( root_num > head_num ) {
         peer_wlog( p2p_msg_log, this, "bad peer_status_notice, root {} is greater than head {}", root_num, head_num );
         adjust_peer_score(peer_scoring::fatal_violation);
         no_retry = go_away_reason::fatal_other;
         enqueue( go_away_message{ go_away_reason::fatal_other } );
         return;
      }
      if( !accept_claimed_head( head_num ) )
         return;
      if (head_num > 0) {
         peer_start_block_num = msg.earliest_available_block_num;
         peer_fork_db_head_block_num = head_num;
         my_impl->sync_master->sync_recv_status(shared_from_this(), msg);
      }
   }

   void connection::handle_message( const block_request_message& msg ) {
      peer_dlog(p2p_blk_log, this, "{} block_request_message #{}:{}",
                is_blocks_connection() ? "received" : "ignoring",
                block_header::num_from_id(msg.my_head_id), msg.my_head_id);
      if (!is_blocks_connection()) return;
      blk_send_branch(msg.my_head_id);
   }

   void connection::handle_message( const block_nack_request_message& msg ) {
      peer_dlog(p2p_blk_log, this, "{} block_nack_request_message #{}:{}",
                is_blocks_connection() ? "received" : "ignoring",
                block_header::num_from_id(msg.target_id), msg.target_id);
      if (!is_blocks_connection()) return;
      blk_send_branch_from_nack_request(msg.target_id, msg.my_head_id);
   }

   void connection::handle_message( const sync_request_message& msg ) {
      peer_dlog( p2p_blk_log, this, "peer requested {} to {}", msg.start_block, msg.end_block );
      if( msg.end_block == 0 ) {
         peer_requested.reset();
         flush_queues();
      } else {
         if (!is_blocks_connection()) {
            peer_dlog(p2p_conn_log, this, "received sync_request_message {} on transaction only connection, ignoring", msg);
            return;
         }

         // This happens when peer already requested some range and sync is still in progress
         // It could be higher in case of peer requested head catchup and current request is lib catchup
         // So to make sure peer will receive all requested blocks we assign end_block to highest value
         const uint32_t end_block = peer_requested ? std::max(msg.end_block, peer_requested->end_block) : msg.end_block;
         if (peer_requested && msg.start_block > peer_requested->last) {
            peer_requested->end_block = end_block;
         } else { // none in progress, or it is past the first block requested now: send from there
            peer_requested = peer_sync_state(msg.start_block, end_block, msg.start_block-1, peer_sync_state::sync_t::peer_sync);
         }
         enqueue_sync_block();
      }
   }

   // called from connection strand
   void connection::handle_message( const vote_message_ptr& msg ) {
      last_vote_received = fc::time_point::now();
      peer_dlog(vote_logger, this, "received vote: block #{}:{}.., {}, key {}..",
                block_header::num_from_id(msg->block_id), msg->block_id.short_id(),
                msg->strong ? "strong" : "weak", msg->finalizer_key.to_string().substr(8, 16));
      controller& cc = my_impl->chain_plug->chain();
      cc.process_vote_message(connection_id, msg);
   }

   // called from connection strand
   void connection::handle_message( const block_nack_message& msg ) {
      auto block_num = block_header::num_from_id(msg.id);

      if (block_num == 0) { // peer requested reset
         consecutive_blocks_nacks = 0;
         last_block_nack = msg.id;
         peer_dlog(p2p_blk_log, this, "received block nack reset");
         return;
      }

      latest_blk_time = std::chrono::steady_clock::now();
      auto fork_db_root_num = my_impl->get_fork_db_root_num();
      const bool before_lib = block_header::num_from_id(msg.id) <= fork_db_root_num;

      if (before_lib || my_impl->dispatcher.have_block(msg.id)) {
         if (block_num - 1 == block_header::num_from_id(last_block_nack)) {
            // log when consecutive nacks cross the threshold and bcast_block switches us to notice-only for this peer
            if (consecutive_blocks_nacks == consecutive_block_nacks_threshold) {
               peer_ilog(p2p_blk_log, this, "switching to block_notice mode (peer ahead of us, consecutive_nacks={})",
                         consecutive_blocks_nacks + 1);
            }
            ++consecutive_blocks_nacks;
         } else {
            if (consecutive_blocks_nacks > consecutive_block_nacks_threshold) {
               peer_ilog(p2p_blk_log, this, "resuming full block broadcast (consecutive_nacks reset from {})",
                         consecutive_blocks_nacks);
            }
            consecutive_blocks_nacks = 0;
         }
         if (!before_lib) {
            my_impl->dispatcher.add_peer_block(msg.id, connection_id);
         }
      }
      last_block_nack = msg.id;

      peer_dlog(p2p_blk_log, this, "received block nack #{}:{}, consecutive {}", block_num, msg.id, consecutive_blocks_nacks);
   }

   // called from connection strand
   void connection::handle_message( const block_notice_message& msg ) {
      if (block_header::num_from_id(msg.id)-1 != block_header::num_from_id(msg.previous)) {
         peer_dlog(p2p_blk_log, this, "Invalid block_notice_message {}, closing", msg.id);
         close();
         return;
      }

      auto fork_db_root_num = my_impl->get_fork_db_root_num();
      if (block_header::num_from_id(msg.id) <= fork_db_root_num)
         return;

      const bool have_announced_block = my_impl->dispatcher.have_block(msg.id);
      // the parent only matters when the announced block is missing, so skip that lookup otherwise
      const bool have_parent_block = have_announced_block || my_impl->dispatcher.have_block(msg.previous);
      const auto action = net_utils::classify_block_notice(have_announced_block, have_parent_block);

      // Refreshing on a notice for a block we are missing would hide the fact that we are behind and defer
      // the handshake in check_heartbeat that recovers it.
      if (net_utils::block_notice_marks_progress(action)) {
         latest_blk_time = std::chrono::steady_clock::now();
      }

      switch (action) {
      case net_utils::block_notice_action::record_peer_has_block:
         my_impl->dispatcher.add_peer_block(msg.id, connection_id);
         break;
      case net_utils::block_notice_action::request_blocks: { // still don't have previous block
         peer_dlog(p2p_blk_log, this, "Received unknown block notice, checking already requested");
         const block_id_type& target = msg.previous;
         bool already_requested = my_impl->connections.any_of_block_connections([&target](const auto& c) {
            fc::lock_guard g_conn(c->conn_mtx);
            return c->last_block_nack_request_message_id == target;
         });
         if (!already_requested) {
            peer_ilog(p2p_blk_log, this, "Received unknown block notice, requesting blocks from {}",
                      block_header::num_from_id(msg.previous));
            block_nack_request_message req;
            req.target_id = msg.previous;
            req.my_head_id = my_impl->get_chain_info().head_id;
            send_block_nack({});
            {
               fc::lock_guard g_conn(conn_mtx);
               last_block_nack_request_message_id = target;
            }
            enqueue(req);
         }
         break;
      }
      case net_utils::block_notice_action::ignore:
         break;
      }
   }

   // called from connection strand
   void connection::handle_message( const transaction_notice_message& msg ) {
      peer_dlog( p2p_trx_log, this, "received transaction_notice_message, digest {}", msg.digest );
   }

   digest_type gossip_bp_peers_message::bp_peer::digest(const chain_id_type& chain_id) const {
      digest_type::encoder enc;
      fc::raw::pack(enc, chain_id);
      fc::raw::pack(enc, *this);
      return enc.result();
   }

   // called from connection strand
   void connection::handle_message( gossip_bp_peers_message& msg ) {
      if (!my_impl->bp_gossip_enabled())
         return;

      if (!bp_gossip_rate_limiter.try_consume(std::chrono::steady_clock::now())) {
         peer_dlog(p2p_msg_log, this, "gossip_bp_peers_message over the rate limit, dropped");
         adjust_peer_score(peer_scoring::bp_gossip_rate_exceeded);
         return;
      }

      if (!my_impl->bp_gossip_initialized()) {
         my_impl->set_bp_connection(this, bp_connection_type::bp_gossip_validating);
         peer_dlog(p2p_msg_log, this, "received gossip_bp_peers_message before bp gossip initialized");
         return;
      }

      const bool first_msg = msg.peers.size() == 1 && msg.peers[0].bp_peer_info.empty();
      if (!my_impl->validate_gossip_bp_peers_message(msg)) {
         peer_wlog( p2p_msg_log, this, "bad gossip_bp_peers_message, closing");
         adjust_peer_score(peer_scoring::fatal_violation);
         no_retry = go_away_reason::fatal_other;
         enqueue( go_away_message( go_away_reason::fatal_other ) );
         return;
      }

      if (msg.peers.empty())
         return; // no current top producers in msg

      // valid gossip peer connection
      if (bp_connection != bp_connection_type::bp_gossip) {
         peer_dlog(p2p_msg_log, this, "bp gossip connection");
         my_impl->set_bp_connection(this, bp_connection_type::bp_gossip);
      }

      if (first_msg) {
         // initial message case, send back our entire collection
         send_gossip_bp_peers_message();
      } else {
         bool diff = my_impl->update_gossip_bps(msg);
         if (diff) { // update, let all our peers know about it
            my_impl->connect_to_active_bp_peers();
            send_gossip_bp_peers_message_to_bp_peers();
         }
      }
   }

   // called from connection strand
   void connection::send_peer_auth() {
      // plugin_initialize requires a peer-private-key when peers must authenticate, so there is a key to sign with
      const chain::public_key_type auth_key = my_impl->get_authentication_key();
      const fc::sha256 digest =
         peer_auth::compute_auth_digest(conn_node_id, my_impl->node_id, my_impl->chain_id, peer_auth_nonce);
      enqueue( net_message(peer_auth_message{.key = auth_key, .sig = my_impl->sign_compact(auth_key, digest)}) );
      send_gossip_bp_peers_initial_message();
   }

   // called from connection strand
   void connection::send_gossip_bp_peers_initial_message() {
      if (!my_impl->bp_gossip_enabled())
         return;
      peer_dlog(p2p_msg_log, this, "sending initial gossip_bp_peers_message");
      const auto& sb = my_impl->get_gossip_bp_initial_send_buffer();
      if (sb) {
         enqueue_buffer(msg_type_t::gossip_bp_peers_message, {}, queued_buffer::queue_t::general, sb, go_away_reason::no_reason);
      } else {
         peer_ilog(p2p_msg_log, this, "no initial gossip_bp_peers_message to send");
      }
   }

   // called from connection strand
   void connection::send_gossip_bp_peers_message() {
      assert(my_impl->bp_gossip_enabled());
      gossip_buffer_factory factory;
      const send_buffer_type& sb = my_impl->get_gossip_bp_send_buffer(factory);
      if (!sb) {
         peer_dlog(p2p_msg_log, this, "no gossip_bp_peers_message to send");
         return;
      }
      peer_dlog(p2p_msg_log, this, "sending gossip_bp_peers_message");
      enqueue_buffer(msg_type_t::gossip_bp_peers_message, {}, queued_buffer::queue_t::general, sb, go_away_reason::no_reason);
   }

   void connection::send_gossip_bp_peers_message_to_bp_peers() {
      assert(my_impl->bp_gossip_enabled());
      my_impl->connections.for_each_connection([](const connection_ptr& c) {
         gossip_buffer_factory factory;
         if (c->socket_is_open()) {
            if (c->bp_connection == bp_connection_type::bp_gossip) {
               const send_buffer_type& sb = my_impl->get_gossip_bp_send_buffer(factory);
               if (!sb)
                  return;
               boost::asio::post(c->strand, [sb, c]() {
                  peer_dlog(p2p_msg_log, c, "sending gossip_bp_peers_message");
                  c->enqueue_buffer(msg_type_t::gossip_bp_peers_message, {}, queued_buffer::queue_t::general, sb, go_away_reason::no_reason);
               });
            } else if (c->bp_connection == bp_connection_type::bp_config || c->bp_connection == bp_connection_type::bp_gossip_validating) {
               boost::asio::post(c->strand, [c]() {
                  c->send_gossip_bp_peers_initial_message();
               });
            }
         }
      });
   }

   // called from connection strand
   void connection::handle_message( const packed_transaction_ptr& trx, uint32_t trx_size ) {
      auto release = fc::make_scoped_exit([weak = weak_from_this(), trx_size] {
         if (auto conn = weak.lock()) {
            conn->trx_in_progress_size -= trx_size;
         }
      });
      trx_in_progress_size += trx_size;
      // The callback owns the charge even if submission throws before retaining it.
      my_impl->chain_plug->accept_transaction( trx,
         [release = std::move(release)](const next_function_variant<transaction_trace_ptr>& result) mutable {
         auto release_on_exit = std::move(release);
         auto log_failed = [&](const fc::exception& e) {
            fc_dlog( p2p_trx_log, "bad packed_transaction : {}",
                     e.code() == tx_duplicate::code_value ? e.to_string() : e.what() );
         };
         // next (this lambda) called from application thread
         if (std::holds_alternative<fc::exception_ptr>(result)) {
            log_failed(*std::get<fc::exception_ptr>(result));
         } else {
            const transaction_trace_ptr& trace = std::get<transaction_trace_ptr>(result);
            if( !trace->except ) {
               fc_dlog( p2p_trx_log, "chain accepted transaction, bcast {}", trace->id );
            } else {
               log_failed(*trace->except);
            }
         }
      });
   }

   // called from connection strand
   void connection::handle_message( const block_id_type& id, signed_block_ptr ptr, fc::time_point received_time ) {
      // post to dispatcher strand so that we don't have multiple threads validating the block header
      peer_dlog(p2p_blk_log, this, "posting block {} to dispatcher strand", ptr->block_num());
      const bool requested = sync_requested( ptr->block_num() ); // now: the peer may be asked for another range next
      boost::asio::dispatch(my_impl->dispatcher.strand, [id, c{shared_from_this()}, ptr{std::move(ptr)}, cid=connection_id, received_time, requested]() mutable {
         if (app().is_quiting()) // large sync span can have many of these queued up, exit quickly
            return;
         controller& cc = my_impl->chain_plug->chain();

         std::optional<block_handle> obh;
         bool exception = false;
         fork_db_add_t fork_db_add_result = fork_db_add_t::failure;
         bool unlinkable = false;
         sync_manager::closing_mode close_mode = sync_manager::closing_mode::immediately;
         // blocks staged from another sender are checked first, so a failure among them is laid to that sender
         if( !my_impl->commit_blocks_staged_by_other( cid ) ) {
            fc_dlog( p2p_blk_log, "dropping block {} {}..., which may build on failed staged blocks, connection - {}",
                     ptr->block_num(), id.short_id(), cid );
            return;
         }
         // while sync blocks keep coming, old ones asked of the peer are staged and their QCs checked together
         const bool stage = requested && my_impl->sync_master->more_sync_blocks_due( ptr->block_num() );
         const block_id_type fork_db_head_before = cc.fork_db_head().id();
         try {
            const bool from_the_future = net_utils::rejects_block_from_the_future(
               cc.is_producer_node(), cc.is_finalizer_node(), *ptr, fc::time_point::now());
            SYS_ASSERT(!from_the_future, block_from_the_future,
                       "received a block from the future, rejecting it: {}", id);
            // this will return empty optional<block_handle> if block is not linkable
            controller::accepted_block_result abh = cc.accept_block( id, ptr, received_time, stage );
            fork_db_add_result = abh.add_result;
            obh = std::move(abh.block);
            unlinkable = fork_db_add_result == fork_db_add_t::failure;
            close_mode = sync_manager::closing_mode::handshake;
         } catch( const invalid_qc_claim& ex) {
            exception = true;
            fc_wlog( p2p_blk_log, "invalid QC claim exception, connection - {}: #{} {}...: {}",
                     cid, ptr->block_num(), id.short_id(), ex.to_string());
         } catch( const fc::exception& ex ) {
            exception = true;
            fc_ilog( p2p_blk_log, "bad block exception connection - {}: #{} {}...: {}",
                     cid, ptr->block_num(), id.short_id(), ex.to_string());
         } catch( ... ) {
            exception = true;
            fc_wlog( p2p_blk_log, "bad block connection - {}: #{} {}...: unknown exception",
                     cid, ptr->block_num(), id.short_id());
         }
         my_impl->staged_sender = cid; // any blocks staged now are this sender's
         if( exception || (unlinkable && cc.fork_db_head().id() != fork_db_head_before) ) {
            // blocks staged before it may have been added: those before a QC that failed its check, or every one
            // when it did not extend them
            my_impl->producer_plug->process_blocks();
         }
         if( exception || unlinkable) {
            if (unlinkable) {
               // A block below the fork database root is unlinkable because its parent has left the fork database.
               // When it is this node's block at that number, the peer sent irreversible history, not a bad or
               // conflicting block, so it gets none of rejected_block's penalty, handshake or close: it is answered
               // as the receive path answers a block at or below the root it has cached.
               if( is_irreversible_block( id ) ) {
                  fc_dlog( p2p_blk_log,
                           "block {} {}... at or below fork database root is ours, ignoring, connection - {}",
                           ptr->block_num(), id.short_id(), cid );
                  boost::asio::post(c->strand, [c, id]() {
                     if( !my_impl->sync_master->syncing_from_peer() )
                        c->answer_block_at_or_below_root( id );
                  });
                  return;
               }
               if( my_impl->abandoned_peers.is_abandoned( cid ) ) {
                  fc_dlog( p2p_blk_log, "dropping block {} {}..., of a sync range abandoned when staged blocks "
                                        "failed, connection - {}", ptr->block_num(), id.short_id(), cid );
                  return;
               }
               fc_dlog(p2p_blk_log, "unlinkable_block {} : {}, previous {} : {}",
                       ptr->block_num(), id, block_header::num_from_id(ptr->previous), ptr->previous);
            }
            boost::asio::post(c->strand, [c, id, blk_num=ptr->block_num(), close_mode, unlinkable, requested]() {
               peer_dlog( p2p_blk_log, c, "rejected block {} {}", blk_num, id );
               // while catching up, a block not asked of the peer is likely one we have not reached: tell the peer where
               // we are, without a penalty up to the limit
               if( unlinkable && !requested && my_impl->sync_master->is_lib_catchup() &&
                   c->unreached_block_limiter.try_consume( std::chrono::steady_clock::now() ) ) {
                  c->send_handshake();
                  return;
               }
               my_impl->sync_master->rejected_block( c, blk_num, close_mode, requested );
            });
            return;
         }

         assert(obh);
         my_impl->abandoned_peers.linked( cid ); // it links: its sync range is no longer the abandoned one
         if( fork_db_add_result == fork_db_add_t::staged ) {
            // not in the fork database until its QC is checked with the blocks staged with it
            c->block_status_monitor_.accepted();
            if( cc.fork_db_head().id() != fork_db_head_before ) // blocks staged before it were added
               my_impl->producer_plug->process_blocks();
            return;
         }
         uint32_t block_num = obh->block_num();
         fc_dlog( p2p_blk_log, "validated block header, forkdb add {}, broadcasting immediately, connection - {}, blk num = {}, id = {}",
                  fork_db_add_result, cid, block_num, obh->id() );
         my_impl->dispatcher.add_peer_block( obh->id(), cid ); // no need to send back to sender
         c->block_status_monitor_.accepted();
         c->adjust_peer_score(peer_scoring::block_accepted);

         if (my_impl->chain_plug->chain().get_read_mode() == db_read_mode::IRREVERSIBLE) {
            // non-irreversible notifies sync_manager when block is applied, call on dispatcher strand
            const fc::microseconds age(fc::time_point::now() - obh->timestamp());
            my_impl->sync_master->sync_recv_block(connection_ptr{}, obh->id(), obh->block_num(), age);
         }

         if (fork_db_add_result == fork_db_add_t::appended_to_head || fork_db_add_result == fork_db_add_t::fork_switch) {
            ++c->unique_blocks_rcvd_count;
            c->adjust_peer_score(peer_scoring::unique_block);

            // ready to process immediately, so signal producer to interrupt start_block
            // call before process_blocks to avoid interrupting process_blocks
            my_impl->producer_plug->received_block(block_num, fork_db_add_result);

            fc_dlog(p2p_blk_log, "post process_incoming_block to app thread, block {}", ptr->block_num());
            my_impl->producer_plug->process_blocks();
         }
         my_impl->dispatcher.bcast_block( obh->block(), obh->id() );
      });
   }

   // thread safe
   void net_plugin_impl::start_expire_timer() {
      fc::lock_guard g( expire_timer_mtx );
      expire_timer.expires_after( expire_timer_period);
      expire_timer.async_wait( [my = shared_from_this()]( boost::system::error_code ec ) {
         if( !ec ) {
            my->expire();
         }
      } );
   }

   // thread safe
   void net_plugin_impl::ticker() {
      fc::lock_guard g( keepalive_timer_mtx );
      keepalive_timer.expires_after(keepalive_interval);
      keepalive_timer.async_wait( [my = shared_from_this()]( boost::system::error_code ec ) {
            my->ticker();
            if( ec ) {
               return;
            }

            auto current_time = std::chrono::steady_clock::now();
            my->connections.for_each_connection( [current_time]( const connection_ptr& c ) {
               if( c->socket_is_open() ) {
                  boost::asio::post(c->strand, [c, current_time]() {
                     c->check_heartbeat(current_time);
                  } );
               }
            } );
         } );
   }

   void net_plugin_impl::start_monitors() {
      connections.start_conn_timers();
      start_expire_timer();
   }

   void net_plugin_impl::expire() {
      auto now = time_point::now();
      uint32_t fork_db_root_num = get_fork_db_root_num();
      dispatcher.expire_blocks( fork_db_root_num );
      dispatcher.expire_txns();
      const name_set_t due_accounts = expire_gossip_bp_peers();
      // an account that cannot be signed for stays due, so send only a change
      if (!due_accounts.empty() && update_bp_producer_peers(due_accounts)) {
         connection::send_gossip_bp_peers_message_to_bp_peers();
      }
      fc_dlog( p2p_log, "expire run time {}us", time_point::now() - now );

      start_expire_timer();
   }

   // called from application thread
   void net_plugin_impl::on_accepted_block_header(const signed_block_ptr& block, const block_id_type& id) {
      fc_dlog(p2p_blk_log, "on_accepted_block_header {} {}", block->block_num(), id);
      update_chain_info();

      boost::asio::post( thread_pool.get_executor(), [block, id, this]() {
         fc_dlog(p2p_blk_log, "signaled accepted_block_header, blk num = {}, id = {}", block->block_num(), id);
         dispatcher.bcast_block(block, id);
      });
   }

   void net_plugin_impl::on_accepted_block( const signed_block_ptr& block, const block_id_type& id) {
      fc_dlog(p2p_blk_log, "on_accepted_block {} {}", block->block_num(), id);
      update_chain_info();

      if (chain_plug->chain().get_read_mode() != db_read_mode::IRREVERSIBLE) {
         // irreversible notifies sync_manager when added to fork_db, non-irreversible notifies when applied
         boost::asio::post(dispatcher.strand, [sync_master = sync_master.get(), block, id]() {
            const fc::microseconds age(fc::time_point::now() - block->timestamp);
            sync_master->sync_recv_block(connection_ptr{}, id, block->block_num(), age);
         });
      }

      sync_master->send_handshakes_if_synced(fc::time_point::now() - block->timestamp);
      if (const auto* pending_producers = chain_plug->chain().pending_producers()) {
         on_pending_schedule(*pending_producers);
      }
      on_active_schedule(chain_plug->chain().active_producers());

      // update peer public keys from chainbase db
      chain::controller& cc = chain_plug->chain();
      if (cc.configured_peer_keys_updated()) {
         boost::asio::post(thread_pool.get_executor(), [this]() {
            if (update_bp_producer_peers(my_bp_gossip_accounts())) {
               my_impl->connect_to_active_bp_peers();
               connection::send_gossip_bp_peers_message_to_bp_peers();
            }
         });
      }
   }

   // called from dispatcher strand
   bool net_plugin_impl::commit_blocks_staged_by_other( connection_id_t cid ) {
      if( !staged_sender || *staged_sender == cid )
         return true;
      const connection_id_t sender = *staged_sender;
      staged_sender.reset();
      controller& cc = chain_plug->chain();
      try {
         const controller::accepted_block_result r = cc.commit_staged_blocks();
         if( r.add_result == fork_db_add_t::appended_to_head || r.add_result == fork_db_add_t::fork_switch ) {
            producer_plug->received_block( r.block->block_num(), r.add_result );
            producer_plug->process_blocks();
         }
         return true;
      } catch( const fc::exception& ex ) {
         fc_wlog( p2p_blk_log, "blocks staged from connection {} failed their checks: {}", sender, ex.to_string() );
      } catch( const std::exception& ex ) {
         fc_wlog( p2p_blk_log, "blocks staged from connection {} failed their checks: {}", sender, ex.what() );
      } catch( ... ) {
         fc_wlog( p2p_blk_log, "blocks staged from connection {} failed their checks: unknown exception", sender );
      }
      producer_plug->process_blocks(); // the blocks before the failed one were added
      // sync starts over whether or not the sender is still connected; the lookup only rejects it
      const connection_ptr source = sync_master->staged_blocks_dropped( sender );
      // blocks on their way from this block's sender, and from the sync source closed, build on the dropped ones; this
      // sender is marked even when its range just ended and it is no longer the sync source
      abandoned_peers.abandon( cid, source ? std::optional{source->connection_id} : std::nullopt );
      const uint32_t blk_num = cc.fork_db_head().block_num() + 1; // for the rejection, past the blocks added
      connections.any_of_connections( [sender, blk_num]( const connection_ptr& c ) {
         if( c->connection_id != sender )
            return false;
         boost::asio::post( c->strand, [c, blk_num]() {
            // sync has started over already
            my_impl->sync_master->rejected_block( c, blk_num, sync_manager::closing_mode::immediately, false );
         } );
         return true;
      } );
      return false;
   }

   // called from application thread
   void net_plugin_impl::on_irreversible_block( const signed_block_ptr& block, const block_id_type& id ) {
      fc_dlog( p2p_blk_log, "on_irreversible_block, blk num = {}, id = {}", block->block_num(), id);
      update_chain_info(id, block->timestamp);

      chain::controller& cc = chain_plug->chain();
      if (cc.get_read_mode() == db_read_mode::IRREVERSIBLE) {
         // irreversible notifies sync_manager when added to fork_db, non-irreversible notifies when applied
         boost::asio::post(dispatcher.strand, [sync_master = sync_master.get(), block, id]() {
            const fc::microseconds age(fc::time_point::now() - block->timestamp);
            sync_master->sync_recv_block(connection_ptr{}, id, block->block_num(), age);
         });
      }
   }

   // called from other threads including net threads
   void net_plugin_impl::broadcast_vote_message(connection_id_t connection_id, vote_result_t status,
                                                const vote_message_ptr& msg,
                                                const finalizer_authority_ptr& active_auth,
                                                const finalizer_authority_ptr& pending_auth) {
      auto get_desc = [&]() -> std::string {
         if (active_auth)
            return active_auth->description;
         if (pending_auth)
            return pending_auth->description;
         return std::string{"unknown"};
      };

      fc_dlog(vote_logger, "connection - {} on voted signal: {} block #{} {}.., {}, {}, key {}..",
              connection_id, status, block_header::num_from_id(msg->block_id),
              msg->block_id.short_id(), msg->strong ? "strong" : "weak",
              get_desc(), msg->finalizer_key.to_string().substr(8, 16));

      switch( status ) {
      case vote_result_t::success:
         bcast_vote_message(connection_id, msg);
         break;
      case vote_result_t::unknown_public_key:
      case vote_result_t::invalid_signature:
      case vote_result_t::max_exceeded:  // close peer immediately
         fc_elog(vote_logger, "Invalid vote(s), closing connection - {}", connection_id);
         connections.any_of_connections([connection_id](const connection_ptr& c) {
            if (c->connection_id == connection_id) {
               c->close( false );
               return true;
            }
            return false;
         });
         break;
      case vote_result_t::duplicate: // do nothing
         break;
      default:
         assert(false); // should never happen
      }
   }

   void net_plugin_impl::bcast_vote_message( uint32_t exclude_peer, const chain::vote_message_ptr& msg ) {
      // exclude_peer is 0 for our own vote, which is always sent
      if (exclude_peer != 0 && sync_master->is_behind(fork_db_head_time))
         return;

      fc_dlog(vote_logger, "bcast {} vote: block #{} {}.., {}, key {}..",
              exclude_peer ? "received" : "our", block_header::num_from_id(msg->block_id), msg->block_id.short_id(),
              msg->strong ? "strong" : "weak", msg->finalizer_key.to_string().substr(8,16));

      vote_buffer_factory buff_factory;
      auto send_buffer = buff_factory.get_send_buffer( *msg );
      dispatcher.add_vote_id( buff_factory.get_vote_id(), block_header::num_from_id(msg->block_id) );

      boost::asio::post( thread_pool.get_executor(), [exclude_peer, sb{std::move(send_buffer)}, this]() {
            dispatcher.bcast_vote_msg( exclude_peer, sb );
      });
   }

   // called from application thread
   void net_plugin_impl::transaction_ack(const std::pair<fc::exception_ptr, packed_transaction_ptr>& results) {
      boost::asio::post( thread_pool.get_executor(), [this, results]() {
         const auto& id = results.second->id();
         if (results.first) {
            fc_dlog( p2p_trx_log, "signaled NACK, trx-id = {} : {}",
                     id, results.first->code() == tx_duplicate::code_value ? results.first->to_string() : results.first->to_detail_string() );
            dispatcher.rejected_transaction(results.second);
         } else {
            fc_dlog( p2p_trx_log, "signaled ACK, trx-id = {}", id );
            dispatcher.bcast_transaction(results.second);
         }
      });
   }

   bool net_plugin_impl::is_key_authorized(const chain::public_key_type& key) const {
      if (!auth_config.is_key_authorized(key)) {
         return false;
      }
      return true;
   }

   bool net_plugin_impl::needs_auth() const {
      return auth_config.needs_auth();
   }

   bool net_plugin_impl::initial_peer_authenticated() const {
      return auth_config.initial_peer_authenticated();
   }

   chain::public_key_type net_plugin_impl::get_authentication_key() const {
      return auth_config.get_authentication_key();
   }

   chain::signature_type net_plugin_impl::sign_compact(const chain::public_key_type& signer, const fc::sha256& digest) const
   {
      auto sig = auth_config.sign_compact(signer, digest);
      if (sig != chain::signature_type())
         return sig;
      if(producer_plug != nullptr && producer_plug->get_state() == abstract_plugin::started)
         return producer_plug->sign_compact(signer, digest);
      return {};
   }

   // call from connection strand
   bool connection::populate_handshake( handshake_message& hello ) const {
      auto chain_info = my_impl->get_chain_info();
      hello.network_version = static_cast<uint16_t>(net_version);
      hello.chain_id = my_impl->chain_id;
      hello.node_id = my_impl->node_id;
      hello.auth_nonce = auth_nonce;
      hello.fork_db_root_id = chain_info.fork_db_root_id;
      hello.fork_db_head_id = chain_info.fork_db_head_id;
      hello.chain_head_id = chain_info.head_id;
      hello.p2p_address = listen_address;
      if (incoming()) {
         if( is_transactions_only_connection() && hello.p2p_address.find(":trx") == std::string::npos ) hello.p2p_address += ":trx";
         // if we are not accepting transactions tell peer we are blocks only
         if( is_blocks_only_connection() || !my_impl->p2p_accept_transactions )
            if (hello.p2p_address.find(":blk") == std::string::npos)
               hello.p2p_address += ":blk";
         if( !is_blocks_only_connection() && !my_impl->p2p_accept_transactions ) {
            peer_dlog( p2p_msg_log, this, "p2p-accept-transactions=false inform peer blocks only connection {}", hello.p2p_address );
         }
      }
      hello.agent = my_impl->user_agent_name;

      return true;
   }

   net_plugin::net_plugin()
      :my( new net_plugin_impl ) {
      my_impl = my.get();
   }

   net_plugin::~net_plugin() = default;

   void net_plugin::set_program_options( options_description& /*cli*/, options_description& cfg )
   {
      cfg.add_options()
         ( "p2p-listen-endpoint", bpo::value< vector<string> >()->default_value( vector<string>(1, string("0.0.0.0:9876:0")) ),
           "The actual host:port[:trx|:blk][:<rate-cap>] used to listen for incoming p2p connections. May be used multiple times."
           " The optional rate cap will limit per connection block sync bandwidth to the specified rate, sending at"
           " most one second of the rate cap plus one block at once. A block larger than two seconds of the rate cap"
           " is sent at one block per two seconds. Total"
           " allowed bandwidth is the rate-cap multiplied by the connection count limit. A number alone will be"
           " interpreted as bytes per second. The number may be suffixed with units. Supported units are:"
           " 'B/s', 'KB/s', 'MB/s, 'GB/s', 'TB/s', 'KiB/s', 'MiB/s', 'GiB/s', 'TiB/s'."
           " Transactions and blocks outside sync mode are not throttled."
           " The optional 'trx' and 'blk' indicates to peers that only transactions 'trx' or blocks 'blk' should be sent."
           " Examples:\n"
           "   192.168.0.100:9875\n"
           "   192.168.0.101:9876:1MiB/s\n"
           "   node.sys.io:9877:trx:1512KB/s\n"
           "   node.sys.io:9879:0.5GB/s\n"
           "   [2001:db8:85a3:8d3:1319:8a2e:370:7348]:9879:250KB/s")
         ( "p2p-server-address", bpo::value< vector<string> >(),
           "An externally accessible host:port for identifying this node. Defaults to p2p-listen-endpoint."
           " May be used as many times as p2p-listen-endpoint."
           " If provided, the first address will be used in handshakes with other nodes; otherwise the default is used.")
         ( "p2p-peer-address", bpo::value< vector<string> >()->composing(),
           "The public endpoint of a peer node to connect to. Use multiple p2p-peer-address options as needed to compose a network.\n"
           " Syntax: host:port[:trx|:blk]\n"
           " The optional 'trx' and 'blk' indicates to node that only transactions 'trx' or blocks 'blk' should be sent."
           " Examples:\n"
           "   p2p.sys.io:9876\n"
           "   p2p.trx.sys.io:9876:trx\n"
           "   p2p.blk.sys.io:9876:blk\n")
         ( "p2p-max-nodes-per-host", bpo::value<int>()->default_value(def_max_nodes_per_host), "Maximum number of client nodes from any single /24 (IPv4) or /48 (IPv6) subnet")
         ( "p2p-accept-transactions", bpo::value<bool>()->default_value(true), "Allow transactions received over p2p network to be evaluated and relayed if valid.")
         ( "p2p-disable-block-nack", bpo::value<bool>()->default_value(false),
            "Disable block notice and block nack. All blocks received will be broadcast to all peers unless already received.\n"
            "Defaults to true when producer-name is configured, so a producing node always exchanges full blocks.")
         ( "p2p-auto-bp-peer", bpo::value< vector<string> >()->composing(),
           "The account and public p2p endpoint of a block producer node to automatically connect to when it is in producer schedule. Not gossipped.\n"
           "When host is an IP address, inbound connections from it are that producer's: "
           "never counted against max-clients or evicted.\n"
           "  Syntax: bp_account,host:port\n"
           "  Example:\n"
           "    producer1,p2p.prod.io:9876\n"
           "    producer2,p2p.trx.myprod.io:9876:trx\n"
           "    producer3,p2p.blk.example.io:9876:blk\n")
         ("p2p-bp-gossip-endpoint", boost::program_options::value<vector<string>>()->composing()->multitoken(),
           "The BP account, inbound connection endpoint, outbound connection IP address. "
           "The BP account is the producer name. Used to retrieve peer-key from on-chain peerkeys table registered on-chain via regpeerkey action. "
           "The inbound connection endpoint is typically the listen endpoint of this node. "
           "The outbound connection IP address is typically the IP address of this node. Peer will use this value to allow access through firewall. "
           "Private key of peer-key should be configured via signature-provider.\n"
           " Syntax: bp_account,inbound_endpoint,outbound_ip_address\n"
           " Example:\n"
           "   myprod,myhostname.com:9876,198.51.100.1\n"
           "   myprod,myhostname2.com:9876,[2001:0db8:85a3:0000:0000:8a2e:0370:7334]"
           )
         ( "agent-name", bpo::value<string>()->default_value("Wire Agent"), "The name supplied to identify this node amongst the peers.")
         ( "allowed-connection", bpo::value<vector<string>>()->multitoken()->default_value({"any"}, "any"), "Can be 'any' or 'producers' or 'specified' or 'none'. If 'specified', peer-key must be specified at least once. If only 'producers', peer-key is not required. 'producers' and 'specified' may be combined, and both require a peer-private-key.")
         ( "peer-key", bpo::value<vector<string>>()->composing()->multitoken(), "Optional public key of peer allowed to connect.  May be used multiple times.")
         ( "peer-private-key", bpo::value<vector<string>>()->composing()->multitoken(),
           "Tuple of [PublicKey, WIF private key] (may specify multiple times)")
         ( "max-clients", bpo::value<uint32_t>()->default_value(def_max_clients), "Maximum number of clients from which connections are accepted, use 0 for no limit")
         ( "connection-cleanup-period", bpo::value<int>()->default_value(def_conn_retry_wait), "number of seconds to wait before cleaning up dead connections")
         ( "max-cleanup-time-msec", bpo::value<uint32_t>()->default_value(10), "max connection cleanup time per cleanup call in milliseconds")
         ( "p2p-dedup-cache-expire-time-sec", bpo::value<uint32_t>()->default_value(10), "Maximum time to track transaction for duplicate optimization")
         ( "net-threads", bpo::value<uint16_t>()->default_value(my->thread_pool_size),
           "Number of worker threads in net_plugin thread pool" )
         ( "sync-fetch-span", bpo::value<uint32_t>()->default_value(def_sync_fetch_span),
           "Number of blocks to retrieve in a chunk from any individual peer during synchronization. Sync normally "
           "holds two chunks; blocks other peers deliver out of order, or irreversible read mode while finality "
           "pauses, can take it further ahead")
         ( "sync-peer-limit", bpo::value<uint32_t>()->default_value(3),
           "Number of peers to sync from")
         ( "peer-log-format", bpo::value<string>()->default_value( "[\"${_peer} - ${_sid}\" - ${_cid} ${_ip}:${_port}] " ),
           "The string used to format peers when logging messages about them.  Variables are escaped with ${<variable name>}.\n"
           "Available Variables:\n"
           "   _peer  \tendpoint name\n\n"
           "   _name  \tself-reported name\n\n"
           "   _cid   \tassigned connection id\n\n"
           "   _id    \tself-reported ID (64 hex characters)\n\n"
           "   _sid   \tfirst 8 characters of _peer.id\n\n"
           "   _ip    \tremote IP address of peer\n\n"
           "   _port  \tremote port number of peer\n\n"
           "   _lip   \tlocal IP address connected to peer\n\n"
           "   _lport \tlocal port number connected to peer\n\n"
           "   _agent \tfirst 15 characters of agent-name of peer\n\n"
           "   _nver  \tp2p protocol version\n\n")
         ( "p2p-keepalive-interval-ms", bpo::value<int>()->default_value(def_keepalive_interval), "peer heartbeat keepalive message interval in milliseconds")

        ;
   }

   template<typename T>
   T dejsonify(const string& s) {
      return fc::json::from_string(s).as<T>();
   }

   void net_plugin_impl::plugin_initialize( const variables_map& options ) {
      try {
         fc_ilog( p2p_log, "Initialize net plugin" );

         chain_plug = app().find_plugin<chain_plugin>();
         SYS_ASSERT( chain_plug, chain::missing_chain_plugin_exception, ""  );

         peer_log_format = options.at( "peer-log-format" ).as<string>();

         expire_timer_period = def_expire_timer_wait;
         p2p_dedup_cache_expire_time_us = fc::seconds( options.at( "p2p-dedup-cache-expire-time-sec" ).as<uint32_t>() );
         resp_expected_period = def_resp_expected_wait;
         max_nodes_per_host = options.at( "p2p-max-nodes-per-host" ).as<int>();
         p2p_accept_transactions = options.at( "p2p-accept-transactions" ).as<bool>();
         // producer_plugin is a declared dependency, so its options are already parsed here.
         const auto& block_nack_opt = options.at( "p2p-disable-block-nack" );
         const producer_plugin* prod_plug = app().find_plugin<producer_plugin>();
         const bool configured_producer = prod_plug != nullptr && !prod_plug->producer_accounts().empty();
         p2p_disable_block_nack = net_utils::resolve_disable_block_nack(
               block_nack_opt.as<bool>(), !block_nack_opt.defaulted(), configured_producer );
         if( p2p_disable_block_nack && block_nack_opt.defaulted() ) {
            fc_ilog( p2p_blk_log, "block notice and block nack disabled by default, this node is configured to produce blocks" );
         }

         keepalive_interval = std::chrono::milliseconds( options.at( "p2p-keepalive-interval-ms" ).as<int>() );
         SYS_ASSERT( keepalive_interval.count() > 0, chain::plugin_config_exception,
                     "p2p-keepalive_interval-ms must be greater than 0" );

         // To avoid unnecessary transitions between LIB <-> head catchups,
         // min_blocks_distance between fork_db_root and head must be reached.
         // Set it to the number of blocks produced during half of keep alive
         // interval.
         const uint32_t min_blocks_distance = (keepalive_interval.count() / config::block_interval_ms) / 2;
         sync_master = std::make_unique<sync_manager>(
             options.at( "sync-fetch-span" ).as<uint32_t>(),
             options.at( "sync-peer-limit" ).as<uint32_t>(),
             min_blocks_distance);

         connections.init( std::chrono::milliseconds( options.at("p2p-keepalive-interval-ms").as<int>() * 2 ),
                               fc::milliseconds( options.at("max-cleanup-time-msec").as<uint32_t>() ),
                               std::chrono::seconds( options.at("connection-cleanup-period").as<int>() ),
                               options.at("max-clients").as<uint32_t>() );

         if( options.count( "p2p-listen-endpoint" )) {
            auto p2ps =  options.at("p2p-listen-endpoint").as<vector<string>>();
            if (!p2ps.front().empty()) { // "" for p2p-listen-endpoint means to not listen
               p2p_addresses = p2ps;
               auto addr_count = p2p_addresses.size();
               /// Preserve endpoint order because p2p-server-address values are paired positionally.
               p2p_addresses = net_utils::dedupe_preserve_order(p2p_addresses);
               if( size_t addr_diff = addr_count - p2p_addresses.size(); addr_diff != 0) {
                  fc_wlog( p2p_conn_log, "Removed {} duplicate p2p-listen-endpoint entries", addr_diff);
               }
               for( const auto& addr : p2p_addresses ) {
                  SYS_ASSERT( addr.length() <= net_utils::max_p2p_address_length, chain::plugin_config_exception,
                              "p2p-listen-endpoint {} too long, must be less than {}",
                              addr, net_utils::max_p2p_address_length);
                  const auto& [host, port, type] = net_utils::split_host_port_type(addr);
                  SYS_ASSERT( !host.empty() && !port.empty(), chain::plugin_config_exception,
                              "Invalid p2p-listen-endpoint {}, syntax host:port:[trx|blk]", addr);
               }
            }
         }
         if( options.count( "p2p-server-address" ) ) {
            p2p_server_addresses = options.at( "p2p-server-address" ).as<vector<string>>();
            SYS_ASSERT( p2p_server_addresses.size() <= p2p_addresses.size(), chain::plugin_config_exception,
                        "p2p-server-address may not be specified more times than p2p-listen-endpoint" );
            for( const auto& addr: p2p_server_addresses ) {
               SYS_ASSERT( addr.length() <= net_utils::max_p2p_address_length, chain::plugin_config_exception,
                           "p2p-server-address {} too long, must be less than {}",
                           addr, net_utils::max_p2p_address_length );
               const auto& [host, port, type] = net_utils::split_host_port_type(addr);
               SYS_ASSERT( !host.empty() && !port.empty(), chain::plugin_config_exception,
                           "Invalid p2p-server-address {}, syntax host:port:[trx|blk]", addr);
            }
         }
         p2p_server_addresses.resize(p2p_addresses.size()); // extend with empty entries as needed

         thread_pool_size = options.at( "net-threads" ).as<uint16_t>();
         SYS_ASSERT( thread_pool_size > 0, chain::plugin_config_exception,
                     "net-threads {} must be greater than 0", thread_pool_size );

         std::vector<std::string> peers;
         if( options.count( "p2p-peer-address" )) {
            peers = options.at( "p2p-peer-address" ).as<vector<string>>();
            for (const auto& peer : peers) {
               const auto& [host, port, type] = net_utils::split_host_port_type(peer);
               SYS_ASSERT( !host.empty() && !port.empty(), chain::plugin_config_exception,
                           "Invalid p2p-peer-address {}, syntax host:port:[trx|blk]", peer);
            }
            connections.add_supplied_peers(peers);
         }
         if( options.count( "agent-name" )) {
            user_agent_name = options.at( "agent-name" ).as<string>();
            SYS_ASSERT( user_agent_name.length() <= net_utils::max_handshake_str_length, chain::plugin_config_exception,
                        "agent-name too long, must be less than {}", net_utils::max_handshake_str_length );
         }

         if (options.count( "p2p-auto-bp-peer")) {
            set_configured_bp_peers(options.at( "p2p-auto-bp-peer" ).as<vector<string>>(), peers);
         }

         if ( options.count( "p2p-bp-gossip-endpoint" ) ) {
            set_bp_producer_peers(options.at( "p2p-bp-gossip-endpoint" ).as<vector<string>>());
            auto& sig_plug = app().get_plugin<signature_provider_manager_plugin>();
            SYS_ASSERT(!sig_plug.query_providers(std::nullopt,std::nullopt,crypto::chain_key_type_wire).empty(), chain::plugin_config_exception,
                       "signature-provider of associated key required for p2p-bp-gossip-endpoint");
         }

         if( options.count( "allowed-connection" )) {
            const std::vector<std::string> allowed_remotes = options["allowed-connection"].as<std::vector<std::string>>();
            for( const std::string& allowed_remote : allowed_remotes ) {
               using peer_auth::possible_connections;
               auto& ac = auth_config.allowed_connections;
               if( allowed_remote == "any" )
                  ac = static_cast<possible_connections>(ac | peer_auth::Any);
               else if( allowed_remote == "producers" )
                  ac = static_cast<possible_connections>(ac | peer_auth::Producers);
               else if( allowed_remote == "specified" )
                  ac = static_cast<possible_connections>(ac | peer_auth::Specified);
               else if( allowed_remote == "none" )
                  ac = peer_auth::None;
            }
         }

         if( auth_config.allowed_connections & peer_auth::Specified )
            SYS_ASSERT( options.count( "peer-key" ),
                        plugin_config_exception,
                       "At least one peer-key must accompany 'allowed-connection=specified'" );

         if( options.count( "peer-key" )) {
            const std::vector<std::string> key_strings = options["peer-key"].as<std::vector<std::string>>();
            for( const std::string& key_string : key_strings ) {
               auth_config.allowed_peers.push_back( dejsonify<chain::public_key_type>( key_string ));
            }
         }

         if( options.count( "peer-private-key" )) {
            const std::vector<std::string> key_id_to_wif_pair_strings = options["peer-private-key"].as<std::vector<std::string>>();
            for( const std::string& key_id_to_wif_pair_string : key_id_to_wif_pair_strings ) {
               auto key_id_to_wif_pair = dejsonify<std::pair<chain::public_key_type, std::string>>(
                     key_id_to_wif_pair_string );
               auth_config.private_keys[key_id_to_wif_pair.first] = fc::crypto::private_key::from_string( key_id_to_wif_pair.second );
            }
         }

         // Peers that authenticate to this node require it to authenticate to them.
         SYS_ASSERT( !auth_config.needs_auth() || !auth_config.private_keys.empty(),
                     plugin_config_exception,
                     "At least one peer-private-key must accompany 'allowed-connection=producers' or "
                     "'allowed-connection=specified'" );

         chain_id = chain_plug->get_chain_id();
         fc::rand_pseudo_bytes( node_id.data(), node_id.data_size());

         if( p2p_accept_transactions ) {
            chain_plug->enable_accept_transactions();
         }

      } FC_LOG_AND_RETHROW()
   }

   void net_plugin_impl::plugin_startup() {
      fc_ilog( p2p_conn_log, "my node_id is {}", node_id );

      producer_plug = app().find_plugin<producer_plugin>();
      assert(producer_plug);

      auth_config.is_producer_key_func = [prod_plug=producer_plug](const chain::public_key_type& key) {
         return prod_plug->is_producer_key(key);
      };

      thread_pool.start( thread_pool_size, []( const fc::exception& e ) {
         elog("Exception in net thread, exiting: {}", e.to_detail_string());
         app().quit();
      } );

      if( !p2p_accept_transactions && p2p_addresses.size() ) {
         fc_ilog( p2p_log, "\n"
               "***********************************\n"
               "* p2p-accept-transactions = false *\n"
               "*    Transactions not forwarded   *\n"
               "***********************************\n" );
      }

      p2p_accept_votes = chain_plug->accept_votes();

      std::vector<string> listen_addresses = p2p_addresses;

      assert( p2p_addresses.size() == p2p_server_addresses.size() );
      std::transform(p2p_addresses.begin(), p2p_addresses.end(), p2p_server_addresses.begin(),
                     p2p_addresses.begin(), [](const string& p2p_address, const string& p2p_server_address) {
         if( !p2p_server_address.empty() ) {
            return p2p_server_address;
         }

         const auto& [host, port, type] = net_utils::split_host_port_type(p2p_address);
         if( net_utils::is_unspecified_host(host) ) {
            boost::system::error_code ec;
            auto hostname = host_name( ec );
            if( ec.value() != boost::system::errc::success ) {

               FC_THROW_EXCEPTION( fc::invalid_arg_exception,
                                    "Unable to retrieve host_name. {}", ec.message());

            }
            std::string advertised_address = net_utils::join_host_port(hostname, port);
            if( !type.empty() ) {
               advertised_address += net_utils::address_section_separator;
               advertised_address += type;
            }
            return advertised_address;
         }
         return p2p_address;
      });

      {
         chain::controller& cc = chain_plug->chain();
         cc.accepted_block_header().connect( [my = shared_from_this()]( const block_signal_params& t ) {
            const auto& [ block, id ] = t;
            my->on_accepted_block_header( block, id );
         } );

         cc.accepted_block().connect( [my = shared_from_this()]( const block_signal_params& t ) {
            const auto& [ block, id ] = t;
            my->on_accepted_block(block, id);
         } );
         cc.irreversible_block().connect( [my = shared_from_this()]( const block_signal_params& t ) {
            const auto& [ block, id ] = t;
            my->on_irreversible_block( block, id );
         } );

         auto broadcast_vote =  [my = shared_from_this()]( const vote_signal_params& vote_signal ) {
            auto& [connection_id, status, msg, active_auth, pending_auth] = vote_signal;
            my->broadcast_vote_message(connection_id, status, msg, active_auth, pending_auth);
         };

         cc.aggregated_vote().connect( broadcast_vote );
         cc.voted_block().connect( broadcast_vote );

         if (bp_gossip_enabled()) {
            cc.set_peer_keys_retrieval_active(my_bp_gossip_accounts());
            // Can't update bp producer peer messages here because update_peer_keys requires a read-only trx which
            // requires a speculative block to run in. Wait for the first on block.
         }
      }

      incoming_transaction_ack_subscription = app().get_channel<compat::channels::transaction_ack>().subscribe(
            [this](auto&& t) { transaction_ack(std::forward<decltype(t)>(t)); });

      const std::chrono::milliseconds accept_timeout(100);
      std::string extra_listening_log_info = ", max clients is " + std::to_string(connections.get_max_client_count());
      for(auto listen_itr = listen_addresses.begin(), p2p_iter = p2p_addresses.begin();
          listen_itr != listen_addresses.end();
          ++listen_itr, ++p2p_iter) {
         auto address = std::move(*listen_itr);
         const auto& p2p_addr = *p2p_iter;
         try {
            auto [listen_addr, block_sync_rate_limit] = net_utils::parse_listen_address(address);
            if( block_sync_rate_limit == block_sync_rate_limiter::unlimited_rate ) {
               fc_ilog( p2p_conn_log, "block_sync_rate_limit of {} is unlimited", listen_addr );
            } else {
               fc_ilog( p2p_conn_log, "setting block_sync_rate_limit of {} to {} bytes per second",
                        listen_addr, block_sync_rate_limit );
            }

            fc::create_listener<tcp>(
                  thread_pool.get_executor(), p2p_conn_log, accept_timeout, listen_addr, extra_listening_log_info,
                  [this](const auto&) { return boost::asio::make_strand(thread_pool.get_executor()); },
                  [this, addr = p2p_addr, block_sync_rate_limit = block_sync_rate_limit](tcp::socket&& socket) {
                     fc_dlog( p2p_conn_log, "start listening on {} with peer sync throttle {}",
                              addr, block_sync_rate_limit);
                     create_session(std::move(socket), std::move(addr), block_sync_rate_limit);
                  });
         } catch (const fc::exception& e) {
            fc_elog(p2p_conn_log, "net_plugin::plugin_startup failed to listen on {}, {}",
                    address, e.to_detail_string());
            throw;
         } catch (const std::exception& e) {
            fc_elog(p2p_conn_log, "net_plugin::plugin_startup failed to listen on {}, {}",
                    address, e.what());
            throw;
         }
      }
      boost::asio::post(thread_pool.get_executor(), [this] {
         ticker();
         start_monitors();
         connections.connect_supplied_peers(get_first_p2p_address()); // attribute every outbound connection to the first listen port when one exists
      });
      update_chain_info();
   }

   void net_plugin::plugin_initialize( const variables_map& options ) {
      handle_sighup();
      my->plugin_initialize( options );
   }

   void net_plugin::plugin_startup() {
      my->plugin_startup();
   }

   void net_plugin::handle_sighup() {
      fc::log_config::update_logger( p2p_log_parent_name, p2p_log_parent );
      fc::log_config::update_logger_with_default( p2p_log_name, p2p_log, p2p_log_parent_name );
      fc::log_config::update_logger_with_default( p2p_trx_log_name, p2p_trx_log, p2p_log_parent_name );
      fc::log_config::update_logger_with_default( p2p_blk_log_name, p2p_blk_log, p2p_log_parent_name );
      fc::log_config::update_logger_with_default( p2p_msg_log_name, p2p_msg_log, p2p_log_parent_name );
      fc::log_config::update_logger_with_default( p2p_conn_log_name, p2p_conn_log, p2p_log_parent_name );
   }

   void net_plugin::plugin_shutdown() {
      fc_dlog( p2p_log, "shutdown.." );
      my->plugin_shutdown();
      fc_dlog( p2p_log, "exit shutdown" );
   }

   /// RPC API
   string net_plugin::connect( const string& host ) {
      return my->connections.connect( host, my->get_first_p2p_address() );
   }

   /// RPC API
   string net_plugin::disconnect( const string& host ) {
      return my->connections.disconnect(host);
   }

   /// RPC API
   fc::variant net_plugin::status( const string& host )const {
      std::optional<connection_status> r = my->connections.status(host);
      if (!r) {
         return fc::variant{"connection not found: " + host};
      }
      return fc::variant{r};
   }

   /// RPC API
   vector<connection_status> net_plugin::connections()const {
      return my->connections.connection_statuses();
   }

   vector<gossip_peer> net_plugin::bp_gossip_peers()const {
      return my->bp_gossip_peers();
   }

   constexpr proto_version_t net_plugin_impl::to_protocol_version(uint16_t v) {
      if (v > static_cast<uint16_t>(net_version_max))
         return static_cast<proto_version_t>(0);
      return static_cast<proto_version_t>(v);
   }

   bool net_plugin_impl::is_lib_catchup() const {
      return sync_master->is_lib_catchup();
   }

   void net_plugin::register_update_p2p_connection_metrics(std::function<void(net_plugin::p2p_connections_metrics)>&& fun){
      my->connections.register_update_p2p_connection_metrics(std::move(fun));
   }

   void net_plugin::register_increment_failed_p2p_connections(std::function<void()>&& fun){
      my->increment_failed_p2p_connections = std::move(fun);
   }

   void net_plugin::register_increment_dropped_trxs(std::function<void()>&& fun){
      my->increment_dropped_trxs = std::move(fun);
   }

   void net_plugin::broadcast_block(const signed_block_ptr& b, const block_id_type& id) {
      fc_dlog(p2p_blk_log, "broadcasting block {} {}", b->block_num(), id);
      my->dispatcher.bcast_block(b, id);
   }

   //----------------------------------------------------------------------------

   size_t connections_manager::number_connections() const {
      std::shared_lock g(connections_mtx);
      return connections.size();
   }

   bool connections_manager::contains(const connection_ptr& c) const {
      std::shared_lock g(connections_mtx);
      return connections.get<by_connection>().contains(c);
   }

   void connections_manager::add_supplied_peers(const vector<string>& peers ) {
      std::lock_guard g(connections_mtx);
      supplied_peers.insert( peers.begin(), peers.end() );
   }

   // not thread safe, only call on startup
   void connections_manager::init( std::chrono::milliseconds heartbeat_timeout_ms,
             fc::microseconds conn_max_cleanup_time,
             boost::asio::steady_timer::duration conn_period,
             uint32_t maximum_client_count ) {
      heartbeat_timeout = heartbeat_timeout_ms;
      max_cleanup_time = conn_max_cleanup_time;
      connector_period = conn_period;
      max_client_count = maximum_client_count;
   }

   fc::microseconds connections_manager::get_connector_period() const {
      auto connector_period_us = std::chrono::duration_cast<std::chrono::microseconds>( connector_period );
      return fc::microseconds{ connector_period_us.count() };
   }

   void connections_manager::register_update_p2p_connection_metrics(std::function<void(net_plugin::p2p_connections_metrics)>&& fun){
      update_p2p_connection_metrics = std::move(fun);
   }

   // can be called from any thread
   void connections_manager::connect_supplied_peers(const string& p2p_address) {
      std::shared_lock g(connections_mtx);
      chain::flat_set<string> peers = supplied_peers;
      g.unlock();
      for (const auto& peer : peers) {
         resolve_and_connect(peer, p2p_address);
      }
      if (!peers.empty()) {
         // It is possible that the node was shutdown with blocks to process in the fork database. For example, if
         // it was syncing and had processed blocks into the fork database but not yet applied them.
         // If the node was shutdown via terminate-at-block, the current expectation is that the node can be restarted
         // to examine the state at which it was shutdown. For now, we will only process these blocks if there are
         // peers configured.
         my_impl->producer_plug->process_blocks();
      }
   }

   bool connections_manager::add( connection_ptr c ) {
      std::lock_guard g( connections_mtx );
      if( !c->incoming() && find_connection_i( c->peer_address() ) )
         return false;
      connections.insert( connection_detail{
         .host = c->incoming() ? std::nullopt : std::optional<std::string>{c->peer_address()},
         .c = std::move(c)} );
      return true;
   }

   // called by API
   string connections_manager::connect( const string& host, const string& p2p_address ) {
      // Validate before retaining. split_host_port_type yields an empty host for anything unparseable and
      // never throws. The historical code inserted into supplied_peers first, so a rejected address was kept
      // permanently and then iterated by every reconnect scan and inbound-acceptance check even though
      // resolve_and_connect would never act on it.
      if (auto [vhost, vport, vtype] = net_utils::split_host_port_type(host); vhost.empty()) {
         return "invalid peer address";
      }
      std::unique_lock g( connections_mtx );
      supplied_peers.insert(host);
      g.unlock();
      fc_dlog(p2p_conn_log, "API connect '{}'", host);
      return resolve_and_connect( host, p2p_address );
   }

   string connections_manager::resolve_and_connect( const string& peer_address, const string& listen_address ) {
      if (auto [host, port, type] = net_utils::split_host_port_type(peer_address); host.empty()) {
         return "invalid peer address";
      }

      {
         std::shared_lock g( connections_mtx );
         if( find_connection_i( peer_address ) ) {
            return "already connected";
         }
      }

      connection_ptr c = std::make_shared<connection>( peer_address, listen_address );
      // before the dial, which completes only for a connection in the table
      if (!add(c)) {
         return "already connected"; // added by another thread since the check above
      }
      if (c->resolve_and_connect()) {
         fc_dlog( p2p_conn_log, "Adding connection to {}", peer_address);
         return "added connection";
      }

      std::lock_guard g( connections_mtx );
      connections.get<by_connection>().erase( c );
      return "connection failed";
   }

   // called from any thread
   bool connection::resolve_and_connect() {
      switch ( no_retry ) {
         case go_away_reason::no_reason:
         case go_away_reason::wrong_version:
         case go_away_reason::benign_other:
         case go_away_reason::duplicate: // attempt reconnect in case connection has been dropped, should quickly disconnect if duplicate
            break;
         default:
            fc_dlog( p2p_conn_log, "Skipping connect due to go_away reason {}", reason_str( no_retry ));
            return false;
      }

      auto [host, port, type] = net_utils::split_host_port_type(peer_address());
      if (host.empty()) {
         fc_elog( p2p_conn_log, "Unexpected invalid peer address {}", peer_address());
         return false;
      }

      connection_ptr c = shared_from_this();

      if (no_retry == go_away_reason::duplicate) {
         const auto& pa = peer_address();
         if (my_impl->connections.any_of_connections([&pa, &c](const connection_ptr& check) {
                if (check.get() == c.get() || !check->connected()) {
                   return false;
                }
                fc::lock_guard g(check->conn_mtx);
                return check->p2p_address == pa;
             })) {
            fc_dlog(p2p_conn_log, "Skipping connect to {} - {} due to existing connection", pa, connection_id);
            return true;
         }
      }

      if( consecutive_immediate_connection_close > def_max_consecutive_immediate_connection_close || no_retry == go_away_reason::benign_other ) {
         fc::microseconds connector_period = my_impl->connections.get_connector_period();
         fc::unique_lock g( conn_mtx );
         if( last_close == fc::time_point() || last_close > fc::time_point::now() - connector_period ) {
            fc::time_point lclose = last_close;
            g.unlock();
            fc_dlog( p2p_conn_log, "Skipping connect due to last_close {}", lclose);
            return true; // true so doesn't remove from valid connections
         }
      }

      boost::asio::post(strand, [c, host, port]() {
         // the connection monitor redials a closed connection on every pass, even one whose last dial still resolves
         if( c->socket_dialed ) {
            fc_dlog( p2p_conn_log, "Skipping connect to {}:{}, connection - {} is being dialed",
                     host, port, c->connection_id );
            return;
         }
         c->socket_dialed = true;
         auto resolver = std::make_shared<tcp::resolver>( my_impl->thread_pool.get_executor() );
         resolver->async_resolve(host, port, boost::asio::bind_executor(c->strand,
            [resolver, c, socket=c->socket, host, port]
            ( const boost::system::error_code& err, const tcp::resolver::results_type& results ) {
               // a close during the resolve ends this dial, as it replaces the socket; a connection no longer in the
               // table must not open a session, which nothing could find to close
               if( socket != c->socket || !my_impl->connections.contains(c) ) {
                  fc_dlog( p2p_conn_log, "Abandoning connect to {}:{}, connection - {} closed or removed",
                           host, port, c->connection_id );
                  return;
               }
               if( !err ) {
                  c->connect( results );
               } else {
                  fc_wlog( p2p_conn_log, "Unable to resolve {}:{} {}",
                           host, port, err.message() );
                  c->close( false );
               }
         } ) );
      } );

      return true;
   }

   // called by API
   string connections_manager::disconnect( const string& host ) {
      std::lock_guard g( connections_mtx );
      auto& index = connections.get<by_host>();
      if( auto i = index.find( host ); i != index.end() ) {
         fc_ilog( p2p_conn_log, "disconnecting: '{}' - {}", host, i->c->connection_id );
         i->c->close();
         connections.erase(i);
         supplied_peers.erase(host);
         return "connection removed";
      }
      return "no known connection for host";
   }

   void connections_manager::close_all() {
      std::lock_guard g( connections_mtx );
      auto& index = connections.get<by_host>();
      fc_ilog( p2p_conn_log, "close all {} connections", index.size() );
      for( const connection_detail& cd : index ) {
         fc_dlog( p2p_conn_log, "close: {}", cd.c->connection_id );
         cd.c->close( false, true );
      }
      connections.clear();
   }

   std::optional<connection_status> connections_manager::status( const string& host )const {
      connection_ptr con;
      {
         std::shared_lock g( connections_mtx );
         con = find_connection_i( host );
      }
      if( con ) {
         return con->get_status();
      }
      return {};
   }

   vector<connection_status> connections_manager::connection_statuses()const {
      vector<connection_ptr> conns;
      vector<connection_status> result;
      {
         std::shared_lock g( connections_mtx );
         auto& index = connections.get<by_connection>();
         result.reserve( index.size() );
         conns.reserve( index.size() );
         for( const connection_detail& cd : index ) {
            conns.emplace_back( cd.c );
         }
      }
      for (const auto& c : conns) {
         result.push_back( c->get_status() );
      }
      return result;
   }

   // call with connections_mtx
   connection_ptr connections_manager::find_connection_i( const string& host )const {
      auto& index = connections.get<by_host>();
      auto iter = index.find(host);
      if(iter != index.end())
         return iter->c;
      return {};
   }

   // called from any thread
   void connections_manager::start_conn_timers() {
      start_conn_timer(connector_period, {}, timer_type::check); // this locks mutex
      if (update_p2p_connection_metrics) {
         start_conn_timer(connector_period + connector_period / 2, {}, timer_type::stats); // this locks mutex
      }
   }

   // called from any thread
   void connections_manager::start_conn_timer(boost::asio::steady_timer::duration du, 
                                              std::weak_ptr<connection> from_connection,
                                              timer_type which) {
      auto& mtx = which == timer_type::check ? connector_check_timer_mtx : connection_stats_timer_mtx;
      auto& timer = which == timer_type::check ? connector_check_timer : connection_stats_timer;
      const auto& func = which == timer_type::check ? &connections_manager::connection_monitor : &connections_manager::connection_statistics_monitor;
      fc::lock_guard g( mtx );
      if (!timer) {
         timer = std::make_unique<boost::asio::steady_timer>( my_impl->thread_pool.get_executor() );
      }
      timer->expires_after( du );
      timer->async_wait( [this, from_connection{std::move(from_connection)}, f = func](boost::system::error_code ec) mutable {
         if( !ec ) {
            (this->*f)(from_connection);
         }
      });
   }

   // called from any thread
   void connections_manager::connection_monitor(const std::weak_ptr<connection>& from_connection) {
      size_t num_rm = 0;
      net_plugin::p2p_connection_counts counts;
      auto cleanup = [&num_rm, this](vector<connection_ptr>&& reconnecting, vector<connection_ptr>&& removing) {
         for( auto& c : reconnecting ) {
            if (!c->resolve_and_connect()) {
               ++num_rm;
               removing.push_back(c);
            }
         }
         std::scoped_lock g( connections_mtx );
         auto& index = connections.get<by_connection>();
         for( auto& c : removing ) {
            index.erase(c);
         }
      };
      std::vector<connection_ptr> reconnecting, removing;
      auto from = from_connection.lock();
      std::unique_lock g( connections_mtx );
      // bp peer addresses whose producers have left scheduling proximity: outbound connections to
      // them are pruned below (a supplied peer is never pruned). Always empty when auto bp
      // peering is not enabled — a config check, no locks — so nodes not participating in bp
      // gossip pay no per-connection cost (the empty() gate below short-circuits).
      // Computed under the same hold of connections_mtx that prunes: a list computed before it could
      // name a producer scheduled, and dialed, since.
      const auto bp_addresses_to_drop = my_impl->gossip_bp_addresses_to_drop();
      // from here, so that each pass gets to its first connection however long the list took
      auto max_time = fc::time_point::now().safe_add(max_cleanup_time);
      auto& index = connections.get<by_connection>();
      auto it = (from ? index.find(from) : index.begin());
      if (it == index.end()) it = index.begin();
      while (it != index.end()) {
         if (fc::time_point::now() >= max_time) {
            connection_wptr wit = (*it).c;
            g.unlock();
            cleanup(std::move(reconnecting), std::move(removing));
            fc_dlog( p2p_conn_log, "Exiting connection monitor early, ran out of time: {}", max_time - fc::time_point::now() );
            fc_ilog( p2p_conn_log, "p2p client connections: {}/{}, peer connections: {}/{}",
                    counts.clients, max_client_count, counts.peers, supplied_peers.size() );
            start_conn_timer( std::chrono::milliseconds( 1 ), wit, timer_type::check ); // avoid exhausting
            return;
         }
         const connection_ptr& c = it->c;
         if (!bp_addresses_to_drop.empty() && !c->incoming()) {
            // prune the outbound connection (open, or closed and awaiting reconnect) of a bp peer
            // which is no longer within scheduling proximity; its own outbound side is pruned by
            // the peer, so the connection heals on both ends without either closing inbound ones
            const std::string& peer_addr = c->peer_address();
            if (bp_addresses_to_drop.contains(peer_addr) && !supplied_peers.contains(peer_addr)) {
               fc_ilog( p2p_conn_log, "pruning connection to bp peer no longer in scheduling proximity: '{}' - {}",
                        peer_addr, c->connection_id );
               c->close();
               ++num_rm;
               it = index.erase(it);
               continue;
            }
         }
         counts.add(*c);

         if (!c->socket_is_open() && c->state() != connection::connection_state::connecting) {
            if (!c->incoming()) {
               reconnecting.push_back(c);
            } else {
               ++num_rm;
               removing.push_back(c);
            }
         }
         ++it;
      }
      g.unlock();
      cleanup(std::move(reconnecting), std::move(removing));

      if( counts.clients > 0 || counts.peers > 0 ) {
         fc_ilog(p2p_conn_log, "p2p client connections: {}/{}, peer connections: {}/{} block producer peers: {}",
                 counts.clients, max_client_count, counts.peers, supplied_peers.size(), counts.bp_peers);
      }
      fc_dlog( p2p_conn_log, "connection monitor, removed {} connections", num_rm );
      start_conn_timer( connector_period, {}, timer_type::check );
   }

   // called from any thread
   void connections_manager::connection_statistics_monitor(const std::weak_ptr<connection>& from_connection) {
      assert(update_p2p_connection_metrics);
      auto from = from_connection.lock();
      std::shared_lock g(connections_mtx);
      const auto& index = connections.get<by_connection>();
      net_plugin::p2p_connection_counts counts;
      net_plugin::p2p_per_connection_metrics per_connection(index.size());
      for (auto it = index.begin(); it != index.end(); ++it) {
         const connection_ptr& c = it->c;
         counts.add(*c);
         fc::unique_lock g_conn(c->conn_mtx);
         if (c->unique_conn_node_id.empty()) { // still connecting, use temp id so that non-connected peers are reported
            if (!c->p2p_address.empty()) {
               c->unique_conn_node_id = fc::sha256::hash(c->p2p_address).short_id();
            } else if (!c->remote_endpoint_ip.empty()) {
               c->unique_conn_node_id = fc::sha256::hash(c->remote_endpoint_ip).short_id();
            } else {
               c->unique_conn_node_id = fc::sha256::hash(std::to_string(c->connection_id)).short_id();
            }
         }
         std::string conn_node_id = c->unique_conn_node_id;
         boost::asio::ip::address_v6::bytes_type addr = c->remote_endpoint_ip_array;
         std::string p2p_addr = c->p2p_address;
         g_conn.unlock();
         per_connection.peers.emplace_back(
            net_plugin::p2p_per_connection_metrics::connection_metric{
              .connection_id = c->connection_id
            , .address = addr
            , .port = c->get_remote_endpoint_port()
            , .accepting_blocks = c->is_blocks_connection()
            , .last_received_block = c->get_last_received_block_num()
            , .first_available_block = c->get_peer_start_block_num()
            , .last_available_block = c->get_peer_fork_db_head_block_num()
            , .unique_first_block_count = c->get_unique_blocks_rcvd_count()
            , .latency = c->get_peer_ping_time_ns()
            , .bytes_received = c->get_bytes_received()
            , .last_bytes_received = c->get_last_bytes_received()
            , .bytes_sent = c->get_bytes_sent()
            , .last_bytes_sent = c->get_last_bytes_sent()
            , .block_sync_bytes_received = c->get_block_sync_bytes_received()
            , .block_sync_bytes_sent = c->get_block_sync_bytes_sent()
            , .block_sync_throttling = c->get_block_sync_throttling()
            , .connection_start_time = c->connection_start_time
            , .peer_score = c->get_peer_score()
            , .p2p_address = p2p_addr
            , .unique_conn_node_id = conn_node_id
         });
      }
      g.unlock();
      update_p2p_connection_metrics({counts, std::move(per_connection)});
      start_conn_timer( connector_period, {}, timer_type::stats );
   }
} // namespace sysio
