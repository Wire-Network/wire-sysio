#pragma once

#include <sysio.system/peer_keys_constants.hpp>

#include <sysio/contract.hpp>
#include <sysio/crypto.hpp>
#include <sysio/kv_table.hpp>
#include <sysio/name.hpp>

#include <cstddef>
#include <string>
#include <optional>

namespace sysiosystem {

using sysio::name;
using sysio::public_key;

/// Position of the K1 key in `sysio::public_key`. K1, R1 and EM keys share one C++ type there, so only the
/// position tells them apart. This is not `fc::crypto::key_type_k1`, whose value is 1, the position of R1.
inline constexpr std::size_t k1_key_index = 0;

struct peerkey_key {
   uint64_t account;
   SYSLIB_SERIALIZE(peerkey_key, (account))
};

// -------------------------------------------------------------------------------------------------
// -------------------------------------------------------------------------------------------------
struct [[sysio::table("peerkeys"), sysio::contract("sysio.system")]] peer_key {
   struct v0_data {
      std::optional<public_key> pubkey; // peer key for network message authentication
      SYSLIB_SERIALIZE(v0_data, (pubkey))
   };

   name                  account;
   std::variant<v0_data> data;

   void                                    set_public_key(const public_key& key) { data = v0_data{key}; }
   const std::optional<sysio::public_key>& get_public_key() const {
      return std::visit([](auto& v) -> const std::optional<sysio::public_key>& { return v.pubkey; }, data);
   }

   SYSLIB_SERIALIZE(peer_key, (account)(data))
};

// -------------------------------------------------------------------------------------------------
// -------------------------------------------------------------------------------------------------
using peer_keys_table = sysio::kv::table<"peerkeys"_n, peerkey_key, peer_key>;

// -------------------------------------------------------------------------------------------------
// -------------------------------------------------------------------------------------------------
struct [[sysio::contract("sysio.system")]] peer_keys : public sysio::contract {
   
   peer_keys(name s, name code, sysio::datastream<const char*> ds)
      : sysio::contract(s, code, ds) {}

   struct peerkeys_t {
      name                      producer_name;
      std::optional<public_key> peer_key;

      SYSLIB_SERIALIZE(peerkeys_t, (producer_name)(peer_key))
   };

   using getpeerkeys_res_t = std::vector<peerkeys_t>;

   /**
    * Action to register a public key for a proposer or finalizer name.
    * This key will be used to validate a network peer's identity.
    * A proposer or finalizer can only have have one public key registered at a time.
    * If a key is already registered for `proposer_finalizer_name`, and `regpeerkey` is
    * called with a different key, the new key replaces the previous one in `peer_keys_table`
    *
    * Only a K1 key is accepted, the one type BP gossip signs with.
    */
   [[sysio::action]]
   void regpeerkey(const name& proposer_finalizer_name, const public_key& key);

   /**
    * Action to delete a public key for a proposer or finalizer name.
    *
    * An existing public key for a given account can be changed by calling `regpeerkey` again.
    */
   [[sysio::action]]
   void delpeerkey(const name& proposer_finalizer_name, const public_key& key);

   /**
    * Returns a list of up to peer_key_list::max_producers top producers (active *and* non-active, in votes rank order),
    * along with their peer public key if it was registered via the regpeerkey action.
    */
   [[sysio::action]]
   getpeerkeys_res_t getpeerkeys();

};

} // namespace sysiosystem