#pragma once

#include <string>
#include <sysio/kv_table.hpp>

namespace sysio::opp {

inline constexpr name chains_account = "sysio.chains"_n;

struct depot_identity_key {
   uint64_t id = 0;
   uint64_t primary_key() const { return id; }
   SYSLIB_SERIALIZE(depot_identity_key, (id))
};

/// The transaction-signing chain ID recorded during depot bootstrap.
struct [[sysio::table("depotid"), sysio::contract("sysio.chains")]] depot_identity {
   std::string chain_id;
   SYSLIB_SERIALIZE(depot_identity, (chain_id))
};

using depot_identity_t = sysio::kv::table<"depotid"_n, depot_identity_key, depot_identity>;

} // namespace sysio::opp
