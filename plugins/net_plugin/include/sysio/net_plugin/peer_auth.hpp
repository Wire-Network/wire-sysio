#pragma once

/// @file peer_auth.hpp
/// @brief Peer-to-peer authentication for net_plugin connections.
///
/// ## Protocol overview
///
/// After the TCP handshake and the initial `handshake_message` exchange, each
/// peer optionally authenticates by sending a `peer_auth_message{key, sig}`.
/// Whether authentication is required depends on the `allowed-connection`
/// configuration (see `possible_connections`).
///
/// The authentication exchange works as follows:
///
///   1. Both peers exchange `handshake_message`, which contains each node's
///      random `node_id`, an `auth_nonce` drawn at random for the session,
///      and the `chain_id`.
///
///   2. If `needs_auth()` is true, each peer signs, for the other:
///
///          digest = SHA-256(verifier_node_id || signer_node_id || chain_id || verifier_auth_nonce)
///
///      The verifier's node id comes first, so the digest a peer signs differs
///      from the one it verifies, and its own signature sent back to it fails.
///      The verifier's nonce is new each session, so a signature from another
///      session fails.
///
///   3. The dialer signs once the responder's handshake arrives. The responder
///      signs only after the dialer's signature verifies, so it signs nothing
///      for a peer that has not authenticated. Each sends
///      `peer_auth_message{public_key, signature}`.
///
///   4. The receiver recomputes the expected digest (from its own perspective),
///      recovers the signer from the signature, checks it matches the claimed
///      key, and then checks `is_key_authorized()` against the local policy.
///
/// An invalid signature, mismatched key or unauthorized key is rejected on
/// receipt with `go_away(authentication)`, which the peer does not redial.
/// A peer that has not authenticated within the grace window
/// (`session_grace_expired`) is closed with `go_away(benign_other)` and may
/// redial, because a timeout is no evidence against its key. The same window
/// bounds the handshake, also when no authentication is required.
///
/// ## Connection policies (`possible_connections`)
///
///   - `None`      — reject all peers (node is isolated).
///   - `Any`       — accept all peers without authentication.
///   - `Producers` — require auth; accept keys known to the producer plugin.
///   - `Specified` — require auth; accept keys listed in `allowed_peers` or
///                   present in `private_keys`.
///
///   Policies can be OR'd together (e.g. `Producers | Specified`).
///
/// ## Key authorization sources (checked in order)
///
///   1. `allowed_peers`       — explicit public key allow-list (`--peer-key`).
///   2. `private_keys`        — locally configured key pairs (`--peer-private-key`).
///   3. `is_producer_key_func`— callback into the producer plugin to check
///                              whether the key belongs to a registered producer.

#include <sysio/chain/types.hpp>
#include <fc/io/raw.hpp>
#include <fc/crypto/sha256.hpp>
#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <vector>

namespace sysio::peer_auth {
   using namespace chain;

   enum possible_connections : char {
      None = 0,
      Producers = 1 << 0,
      Specified = 1 << 1,
      Any = 1 << 2
   };

   /// Compute the digest a peer_auth_message signs, from the signer to the verifier.
   /// digest = SHA-256(verifier_node_id || signer_node_id || chain_id || verifier_auth_nonce)
   /// @param verifier_node_id    node id of the peer that verifies the signature
   /// @param signer_node_id      node id of the peer that signs
   /// @param chain_id            chain both peers are on
   /// @param verifier_auth_nonce auth_nonce of the verifier's session, from its handshake
   inline fc::sha256 compute_auth_digest(const fc::sha256&    verifier_node_id,
                                         const fc::sha256&    signer_node_id,
                                         const chain_id_type& chain_id,
                                         const fc::sha256&    verifier_auth_nonce) {
      fc::sha256::encoder enc;
      fc::raw::pack(enc, verifier_node_id);
      fc::raw::pack(enc, signer_node_id);
      fc::raw::pack(enc, chain_id);
      fc::raw::pack(enc, verifier_auth_nonce);
      return enc.result();
   }

   /// Returns true once `grace` has passed since the session started; a peer that has not completed its
   /// handshake, and authenticated when required, by then is closed. An honest dialer signs once the
   /// acceptor's handshake reaches it, about one round trip into the session, and the acceptor once the
   /// dialer's signature reaches it, about two round trips into the dialer's session, so `grace` must
   /// exceed two round trips.
   /// @param session_start start of the session, or `time_point::min()` when no session is open
   /// @param now           time of the check; earlier than `session_start` if taken before a reconnect
   /// @param grace         time allowed to handshake and authenticate; net_plugin uses the heartbeat timeout
   inline bool session_grace_expired(std::chrono::steady_clock::time_point session_start,
                                     std::chrono::steady_clock::time_point now,
                                     std::chrono::milliseconds grace) {
      return session_start != std::chrono::steady_clock::time_point::min() && now - session_start >= grace;
   }

   /// Encapsulates peer authentication policy: which connections are allowed,
   /// which keys are trusted, and how to sign/verify authentication digests.
   struct peer_auth_config {
      possible_connections allowed_connections{None};
      std::vector<public_key_type> allowed_peers;
      std::map<public_key_type, private_key_type> private_keys;
      std::function<bool(const public_key_type&)> is_producer_key_func;

      /// Returns true when the current connection policy requires authentication.
      bool needs_auth() const {
         return (allowed_connections & (Producers | Specified)) != 0;
      }

      /// Returns the initial authenticated flag for a new or reset connection.
      bool initial_peer_authenticated() const {
         return !needs_auth();
      }

      /// Check whether a given public key is authorized to connect under the
      /// current policy. Does not log — callers should log on failure.
      bool is_key_authorized(const public_key_type& key) const {
         if (allowed_connections == None)
            return false;
         if (allowed_connections == Any)
            return true;
         if (allowed_connections & (Producers | Specified)) {
            if (std::find(allowed_peers.begin(), allowed_peers.end(), key) != allowed_peers.end())
               return true;
            if (private_keys.count(key))
               return true;
            if (is_producer_key_func && is_producer_key_func(key))
               return true;
            return false;
         }
         return true;
      }

      /// Return the first configured private key's public key for use as
      /// authentication identity. Returns empty key if none configured.
      public_key_type get_authentication_key() const {
         if (!private_keys.empty())
            return private_keys.begin()->first;
         return {};
      }

      /// Sign a digest using the private key corresponding to `signer`, as `fc::crypto::signing_purpose::message`.
      /// Returns a default (empty) signature if the key is not found.
      signature_type sign_compact(const public_key_type& signer, const fc::sha256& digest) const {
         auto it = private_keys.find(signer);
         if (it != private_keys.end())
            return it->second.sign(digest, fc::crypto::signing_purpose::message);
         return {};
      }
   };

} // namespace sysio::peer_auth
