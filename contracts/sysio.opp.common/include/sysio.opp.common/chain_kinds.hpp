#pragma once
/**
 * @file chain_kinds.hpp
 * @brief The chain kinds the depot serves, for every contract that checks one.
 *
 * `CHAIN_KIND_WIRE` is the depot self-row; the outpost kinds are the VM families an outpost is deployed on. Any other
 * value -- UNKNOWN, a reserved slot, or an integer the enum does not name, which action data can carry -- has no
 * outpost and no batch-operator support.
 */

#include <sysio/opp/types/types.pb.hpp>

namespace sysio::opp::registry {

/// Whether `kind` is a VM family the depot runs outposts on.
constexpr bool is_outpost_chain_kind(opp::types::ChainKind kind) {
   switch (kind) {
   case opp::types::CHAIN_KIND_EVM:
   case opp::types::CHAIN_KIND_SVM:
      return true;
   case opp::types::CHAIN_KIND_UNKNOWN:
   case opp::types::CHAIN_KIND_WIRE:
      return false;
   }
   return false;
}

/// Whether a `sysio.chains` row may carry `kind`: the depot's own kind or an outpost kind.
constexpr bool is_registrable_chain_kind(opp::types::ChainKind kind) {
   return kind == opp::types::CHAIN_KIND_WIRE || is_outpost_chain_kind(kind);
}

} // namespace sysio::opp::registry
