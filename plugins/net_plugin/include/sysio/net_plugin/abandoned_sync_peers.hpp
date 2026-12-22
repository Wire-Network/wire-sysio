#pragma once

#include <sysio/net_plugin/protocol.hpp>

#include <algorithm>
#include <optional>
#include <vector>

namespace sysio {

/**
 * Peers whose blocks already on their way build on blocks dropped when blocks staged from another peer failed their QC
 * or producer signature checks (a failed handoff): the peer whose block had the staged blocks checked, and the sync
 * source closed then, if any. Until one of a peer's blocks links again, a block of its that does not link is dropped
 * without penalty rather than rejected.
 *
 * The peers come from the failed handoff itself, not from the sync manager's request state: a peer whose range ended
 * just before the handoff is no longer the sync source, yet its blocks are still queued.
 *
 * Not thread safe: net_plugin's dispatcher strand owns it.
 */
class abandoned_sync_peers {
public:
   /// A failed handoff: blocks on their way from `trigger`, whose block had the staged blocks checked, and from
   /// `closed_source`, the sync source closed then, if any, build on dropped blocks. Replaces the peers of an earlier
   /// failed handoff, since sync starts over from the fork database root at each.
   void abandon(connection_id_t trigger, std::optional<connection_id_t> closed_source) {
      peers_.assign({trigger});
      if (closed_source && *closed_source != trigger)
         peers_.push_back(*closed_source);
   }

   /// A block from `cid` linked: its later blocks are judged as any other peer's.
   void linked(connection_id_t cid) { std::erase(peers_, cid); }

   /// Whether a block from `cid` that does not link is dropped without penalty.
   bool is_abandoned(connection_id_t cid) const { return std::ranges::find(peers_, cid) != peers_.end(); }

private:
   std::vector<connection_id_t> peers_; ///< at most two: a failed handoff's trigger and closed sync source
};

} // namespace sysio
