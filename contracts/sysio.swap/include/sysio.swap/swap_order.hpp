#pragma once

#include <sysio/asset.hpp>
#include <sysio/kv_scoped_table.hpp>
#include <sysio/system.hpp>

#include <vector>

namespace sysio::opp::swap_order {

inline constexpr name swap_account = "sysio.swap"_n;
inline constexpr name source_approval_action = "onsrcorder"_n;
inline constexpr name source_update_action = "onsrcupdate"_n;
inline constexpr name order_move_action = "ordmove"_n;
inline constexpr name order_finish_action = "finishorder"_n;
inline constexpr name order_return_action = "desyndorder"_n;
inline constexpr name order_done_action = "doneorder"_n;

/// Maximum initial authorization lifetime, in seconds, for either order declaration path.
inline constexpr uint64_t max_order_lifetime_sec = 30 * 24 * 60 * 60;

/// In-flight stages are visible only within the atomic execution transaction.
enum class state : uint8_t { pending, exchanging, returning, cancelled, executed, proposed };

/// Holder-scoped order nonce.
struct order_key {
   uint64_t id;
   SYSLIB_SERIALIZE(order_key, (id))
};

/// Signed destination parameters for outpost settlement.
struct order_settlement {
   std::vector<char> linked_key;
   std::vector<char> token_account;
   std::vector<char> pool;
   std::vector<char> terms_id;
   uint64_t min_native;
   /// Unix timestamp in seconds, at most 30 days after the WIRE declaration.
   uint64_t deadline;
   SYSLIB_SERIALIZE(order_settlement, (linked_key)(token_account)(pool)(terms_id)(min_native)(deadline))
};

/// Authorization, relaxable minima and execution state for one exact-input order.
struct [[sysio::table("swaporders")]] order_record {
   asset input;
   asset min_return;
   uint64_t max_fee;
   order_settlement destination;
   state status;
   asset output;
   uint64_t grant_version;
   /// Number of already queued conversion snapshots superseded by the current terms.
   uint64_t revision = 0;
   /// Origin replay protection is independent of holder-signed WIRE changes.
   uint64_t source_revision = 0;
   int64_t conversion_amount = 0;
   bool conversion_cancelled = false;
   bool conversion_queued = false;
   std::vector<char> source_key;
   SYSLIB_SERIALIZE(order_record, (input)(min_return)(max_fee)(destination)(status)(output)(grant_version)
                                  (revision)(source_revision)(conversion_amount)(conversion_cancelled)(conversion_queued)(source_key))
};

using orders = kv::scoped_table<"swaporders"_n, order_key, order_record>;

struct holder_key {
   name holder;
   SYSLIB_SERIALIZE(holder_key, (holder))
};

struct [[sysio::table("swapgrants")]] keeper_grant {
   name keeper;
   uint64_t version;
   SYSLIB_SERIALIZE(keeper_grant, (keeper)(version))
};

using keeper_grants = kv::table<"swapgrants"_n, holder_key, keeper_grant>;

inline constexpr size_t ethereum_key_size = 33;
inline constexpr size_t solana_key_size = 32;

/// Only the named contract can originate this inline action.
inline void require_sender(name account) {
   check(get_sender() == account, "swap order: invalid inline sender");
   require_auth(permission_level{account, "active"_n});
}

} // namespace sysio::opp::swap_order
