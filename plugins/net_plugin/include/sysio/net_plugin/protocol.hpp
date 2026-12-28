#pragma once
#include <sysio/chain/block.hpp>
#include <sysio/chain/vote_message.hpp>
#include <sysio/chain/types.hpp>
#include <fc/io/raw.hpp>

namespace sysio {
   using namespace chain;
   using namespace fc;

   constexpr auto message_header_size = sizeof(uint32_t);

   using connection_id_t = uint32_t;
   using vote_id_type = fc::sha256;

   /// Base Wire net protocol version accepted by the P2P handshake.
   inline constexpr uint16_t wire_protocol_base_version = 1;

   /// Compute a deterministic vote ID from the non-signature fields of a vote_message.
   /// vote_id = SHA-256(block_id || strong || serialized_finalizer_key)
   inline vote_id_type compute_vote_id(const vote_message& v) {
      auto enc = fc::sha256::encoder();
      fc::raw::pack(enc, v.block_id);
      fc::raw::pack(enc, v.strong);
      fc::raw::pack(enc, v.finalizer_key);
      return enc.result();
   }

   /// Identifies a transaction together with its signatures: copies of a transaction with different signatures have one
   /// transaction id but different digests. A type of its own, so that a transaction id cannot be used in its place.
   struct trx_digest_type {
      digest_type value;

      trx_digest_type() = default;
      explicit trx_digest_type(const packed_transaction& trx) : value(trx.digest()) {}

      bool operator==(const trx_digest_type&) const = default;
      friend std::size_t hash_value(const trx_digest_type& d) { return fc::hash_value(d.value); }
   };

   constexpr auto format_as(const trx_digest_type& d) { return d.value.str(); }

   struct handshake_message {
      uint16_t              network_version = 0;    ///< network protocol version
      chain_id_type         chain_id;               ///< used to identify chain
      fc::sha256            node_id;                ///< used to identify peers and prevent self-connect
      fc::sha256            auth_nonce;             ///< random for each session; a peer_auth_message to us covers it
      block_id_type         fork_db_root_id;        ///< irreversible block id
      block_id_type         fork_db_head_id;        ///< fork db head block id
      block_id_type         chain_head_id;          ///< controller's chain head
      int16_t               generation = 0;         ///< handshake generation counter
      string                p2p_address;
      string                agent;
   };

   /// see peer_auth.hpp
   struct peer_auth_message {
      chain::public_key_type  key;   ///< node's identity public key
      chain::signature_type   sig;   ///< sign(sha256(remote_node_id || my_node_id || chain_id || remote auth_nonce))
   };


  enum class go_away_reason {
    no_reason, ///< no reason to go away
    self, ///< the connection is to itself
    duplicate, ///< the connection is redundant
    wrong_chain, ///< the peer's chain id doesn't match
    wrong_version, ///< the peer's network version doesn't match
    forked, ///< the peer's irreversible blocks are different
    validation, ///< the peer sent a block that failed validation
    benign_other, ///< reasons such as a timeout. not fatal but warrant resetting
    fatal_other, ///< a catch-all for errors we don't have discriminated
    authentication ///< peer failed authenicatio
  };

  constexpr auto reason_str( go_away_reason rsn ) {
    switch (rsn ) {
    case go_away_reason::no_reason : return "no reason";
    case go_away_reason::self : return "self connect";
    case go_away_reason::duplicate : return "duplicate";
    case go_away_reason::wrong_chain : return "wrong chain";
    case go_away_reason::wrong_version : return "wrong version";
    case go_away_reason::forked : return "chain is forked";
    case go_away_reason::validation : return "invalid block";
    case go_away_reason::authentication : return "authentication failure";
    case go_away_reason::fatal_other : return "some other failure";
    case go_away_reason::benign_other : return "some other non-fatal condition, possibly unknown block";
    default : return "some crazy reason";
    }
  }

  struct go_away_message {
    go_away_reason reason{go_away_reason::no_reason};
    fc::sha256 node_id; ///< for duplicate notification
  };

  struct time_message {
            int64_t  org{0};       //!< origin timestamp, in nanoseconds
            int64_t  rec{0};       //!< receive timestamp, in nanoseconds
            int64_t  xmt{0};       //!< transmit timestamp, in nanoseconds
    mutable int64_t  dst{0};       //!< destination timestamp, in nanoseconds
  };

  constexpr auto format_as( const time_message& tm ) {
    return fmt::format("time_message(org={}, rec={}, xmt={}, dst={})", tm.org, tm.rec, tm.xmt, tm.dst);
  }

  struct peer_status_notice {
    bool          lib_sync{false};
    block_id_type fork_db_root_id;
    block_id_type fork_db_head_id;
    uint32_t      earliest_available_block_num{0};
  };

  struct block_request_message {
    block_id_type my_head_id;
  };

  struct block_nack_request_message {
    block_id_type target_id;
    block_id_type my_head_id;
  };

   struct sync_request_message {
      uint32_t start_block{0};
      uint32_t end_block{0};
   };

   constexpr auto format_as( const sync_request_message& r ) {
      return fmt::format("sync_request_message(start={}, end={})", r.start_block, r.end_block);
    }

   struct block_nack_message {
      block_id_type id;
   };

   struct block_notice_message {
      block_id_type previous;
      block_id_type id;
   };

   struct transaction_message {
      trx_digest_type       digest; ///< of trx
      packed_transaction    trx;
   };

   /// The sender has the transaction of this digest.
   struct transaction_notice_message {
      trx_digest_type digest;
   };

   struct gossip_bp_peers_message {
      struct bp_peer_info_v1 {
         std::string               server_endpoint;      // externally available address to connect to
         std::string               outbound_ip_address;  // outbound ip address for firewall
         block_timestamp_type      expiration;           // head block to remove bp_peer
      };
      // bp_peer_info_v2 can derive from bp_peer_info_v1, so old peers can still unpack bp_peer_info_v1 from bp_peer::bp_peer_info
      struct bp_peer {
         unsigned_int              version = 1;
         sysio::name               producer_name;
         std::vector<char>         bp_peer_info;         // serialized bp_peer_info

         digest_type digest(const chain_id_type& chain_id) const;
      };
      struct signed_bp_peer : bp_peer {
         signature_type  sig; // signature over bp_peer

         std::optional<bp_peer_info_v1> cached_bp_peer_info; // not serialized

         const std::string& server_endpoint() const     { assert(cached_bp_peer_info); return cached_bp_peer_info->server_endpoint; }
         const std::string& outbound_ip_address() const { assert(cached_bp_peer_info); return cached_bp_peer_info->outbound_ip_address; }
         block_timestamp_type expiration() const        { assert(cached_bp_peer_info); return cached_bp_peer_info->expiration; }
      };

      std::vector<signed_bp_peer> peers;
   };

   using net_message = std::variant<handshake_message,
                                    go_away_message,
                                    time_message,
                                    peer_status_notice,
                                    block_request_message,
                                    sync_request_message,
                                    signed_block,
                                    transaction_message,
                                    vote_message,
                                    block_nack_message,
                                    block_nack_request_message,
                                    block_notice_message,
                                    gossip_bp_peers_message,
                                    transaction_notice_message,
                                    peer_auth_message>;

   // see protocol net_message
   enum class msg_type_t {
      handshake_message          = fc::get_index<net_message, handshake_message>(),
      go_away_message            = fc::get_index<net_message, go_away_message>(),
      time_message               = fc::get_index<net_message, time_message>(),
      peer_status_notice         = fc::get_index<net_message, peer_status_notice>(),
      block_request_message      = fc::get_index<net_message, block_request_message>(),
      sync_request_message       = fc::get_index<net_message, sync_request_message>(),
      signed_block               = fc::get_index<net_message, signed_block>(),
      transaction_message        = fc::get_index<net_message, transaction_message>(),
      vote_message               = fc::get_index<net_message, vote_message>(),
      block_nack_message         = fc::get_index<net_message, block_nack_message>(),
      block_nack_request_message = fc::get_index<net_message, block_nack_request_message>(),
      block_notice_message       = fc::get_index<net_message, block_notice_message>(),
      gossip_bp_peers_message    = fc::get_index<net_message, gossip_bp_peers_message>(),
      transaction_notice_message = fc::get_index<net_message, transaction_notice_message>(),
      peer_auth_message          = fc::get_index<net_message, peer_auth_message>(),
      unknown
   };

   constexpr uint32_t to_index(msg_type_t net_msg) {
      static_assert( std::variant_size_v<net_message> == static_cast<uint32_t>(msg_type_t::unknown));
      return static_cast<uint32_t>(net_msg);
   }

   /// Returns true when a message is safe to process before the peer session is established.
   constexpr bool is_pre_session_control_message(msg_type_t net_msg) {
      switch( net_msg ) {
      case msg_type_t::handshake_message:
      case msg_type_t::go_away_message:
      case msg_type_t::time_message:
      case msg_type_t::peer_auth_message:
         return true;
      default:
         return false;
      }
   }

   constexpr msg_type_t to_msg_type_t(size_t v) {
      static_assert( std::variant_size_v<net_message> == static_cast<size_t>(msg_type_t::unknown));
      SYS_ASSERT(v < to_index(msg_type_t::unknown), plugin_exception, "Invalid net_message index: {}", v);
      return static_cast<msg_type_t>(v);
   }

} // namespace sysio

FC_REFLECT( sysio::handshake_message,
            (network_version)(chain_id)(node_id)(auth_nonce)
            (fork_db_root_id)(fork_db_head_id)(chain_head_id)
            (generation)(p2p_address)(agent) )
FC_REFLECT( sysio::peer_auth_message, (key)(sig) )
FC_REFLECT( sysio::go_away_message, (reason)(node_id) )
FC_REFLECT( sysio::time_message, (org)(rec)(xmt)(dst) )
FC_REFLECT( sysio::peer_status_notice, (lib_sync)(fork_db_root_id)(fork_db_head_id)(earliest_available_block_num) )
FC_REFLECT( sysio::block_request_message, (my_head_id) )
FC_REFLECT( sysio::block_nack_request_message, (target_id)(my_head_id) )
FC_REFLECT( sysio::sync_request_message, (start_block)(end_block) )
FC_REFLECT( sysio::block_nack_message, (id) )
FC_REFLECT( sysio::block_notice_message, (previous)(id) )
FC_REFLECT( sysio::trx_digest_type, (value) )
FC_REFLECT( sysio::transaction_message, (digest)(trx) )
FC_REFLECT( sysio::transaction_notice_message, (digest) )
FC_REFLECT( sysio::gossip_bp_peers_message::bp_peer_info_v1, (server_endpoint)(outbound_ip_address)(expiration) )
FC_REFLECT( sysio::gossip_bp_peers_message::bp_peer, (version)(producer_name)(bp_peer_info) )
FC_REFLECT_DERIVED(sysio::gossip_bp_peers_message::signed_bp_peer, (sysio::gossip_bp_peers_message::bp_peer), (sig) )
FC_REFLECT( sysio::gossip_bp_peers_message, (peers) )
