#include <sysio/state_history/create_deltas.hpp>
#include <sysio/state_history/serialization.hpp>

#include <algorithm>
#include <map>
#include <tuple>
#include <vector>

namespace sysio {
namespace state_history {

namespace {

/// A chainbase row in a block's deltas: the row as it now stands, or as it stood before the block removed it.
template <typename T>
struct row_delta {
   const T* row;
   bool     present; ///< false when the block removed the row
};

template <typename T>
using row_deltas = std::vector<row_delta<T>>;

/// One table of a block's deltas: its name, its row count, and a callable that packs those rows.
template <typename PackRows>
struct delta_table {
   const char* name;
   uint64_t    num_rows;
   PackRows    pack_rows;
};

/// Packs one table_delta_v0 row: whether the row exists, then the row as length-prefixed bytes.
template <typename Stream, typename Row, typename PackRow>
void pack_row_v0(Stream& ds, bool present, const Row& row, const PackRow& pack_row) {
   fc::raw::pack(ds, present);
   fc::datastream<size_t> ps;
   pack_row(ps, row);
   fc::raw::pack(ds, fc::unsigned_int(ps.tellp()));
   pack_row(ds, row);
}

/// Packs a table that has rows. A table without rows is left out of the deltas.
template <typename Stream, typename PackRows>
void pack_table(Stream& ds, const delta_table<PackRows>& table) {
   if (table.num_rows == 0)
      return;
   // table_delta = std::variant<table_delta_v0> and fc::unsigned_int struct_version
   fc::raw::pack(ds, fc::unsigned_int(0));
   fc::raw::pack(ds, table.name);
   fc::raw::pack(ds, fc::unsigned_int(static_cast<uint32_t>(table.num_rows)));
   table.pack_rows(ds);
}

/// Whether two usage accumulators differ in any field SHiP exports.
bool usage_changed(const chain::resource_limits::usage_accumulator& old,
                   const chain::resource_limits::usage_accumulator& curr) {
   return old.last_ordinal != curr.last_ordinal || old.value_ex != curr.value_ex || old.consumed != curr.consumed;
}

/// Whether a modified row changed a field its table exports. Without an overload below, every field counts.
template <typename T>
bool include_delta(const T& old, const T& curr) {
   return true;
}

bool include_delta(const chain::resource_limits::resource_limits_state_object& old,
                   const chain::resource_limits::resource_limits_state_object& curr) {
   return                                                                          //
       usage_changed(old.average_block_net_usage, curr.average_block_net_usage) || //
       usage_changed(old.average_block_cpu_usage, curr.average_block_cpu_usage) || //
       old.total_net_weight != curr.total_net_weight ||                            //
       old.total_cpu_weight != curr.total_cpu_weight ||                            //
       old.total_ram_bytes != curr.total_ram_bytes ||                              //
       old.virtual_net_limit != curr.virtual_net_limit ||                          //
       old.virtual_cpu_limit != curr.virtual_cpu_limit;
}

bool include_delta(const chain::account_metadata_object& old, const chain::account_metadata_object& curr) {
   return                                               //
       old.name != curr.name ||                         //
       old.is_privileged() != curr.is_privileged() ||   //
       old.last_code_update != curr.last_code_update || //
       old.vm_type != curr.vm_type ||                   //
       old.vm_version != curr.vm_version ||             //
       old.code_hash != curr.code_hash;
}

bool include_delta(const chain::code_object& old, const chain::code_object& curr) { //
   // code_object data that is exported by SHiP is never modified they are only deleted or created,
   // see serialization of history_serial_wrapper<sysio::chain::code_object>
   return false;
}

bool include_delta(const chain::protocol_state_object& old, const chain::protocol_state_object& curr) {
   return old.activated_protocol_features != curr.activated_protocol_features;
}

/// Whether a resource_object changed a field of its `resource_limits` row.
bool resource_limits_changed(const chain::resource_limits::resource_object& old,
                             const chain::resource_limits::resource_object& curr) {
   return old.net_weight != curr.net_weight || old.cpu_weight != curr.cpu_weight || old.ram_bytes != curr.ram_bytes;
}

/// Whether a resource_object changed a field of its `resource_usage` row.
bool resource_usage_changed(const chain::resource_limits::resource_object& old,
                            const chain::resource_limits::resource_object& curr) {
   return usage_changed(old.net_usage, curr.net_usage) || usage_changed(old.cpu_usage, curr.cpu_usage) ||
          old.ram_usage != curr.ram_usage;
}

/// The rows of `index` the last undo session modified in a way `include` keeps, removed, or created, in that order.
template <typename Index, typename Include>
row_deltas<typename Index::value_type> collect_deltas(const Index& index, const Include& include) {
   const auto                             undo = index.last_undo_session();
   row_deltas<typename Index::value_type> deltas;
   for (const auto& old : undo.old_values) {
      const auto& row = index.get(old.id);
      if (include(old, row))
         deltas.push_back({&row, true});
   }
   for (const auto& removed : undo.removed_values)
      deltas.push_back({&removed, false});
   for (const auto& created : undo.new_values)
      deltas.push_back({&created, true});
   return deltas;
}

/// collect_deltas for a table that exports a whole object, so the object's include_delta overload decides.
template <typename Index>
row_deltas<typename Index::value_type> collect_deltas(const Index& index) {
   return collect_deltas(index, [](const auto& old, const auto& curr) { return include_delta(old, curr); });
}

/**
 * The rows of the `account` table, which exports an account's name and ABI. An account_object holds only the name and
 * the recv_sequence and auth_sequence counters, so its modifications never make a row. The ABI is on
 * account_metadata_object, and a change to it makes a row for an account the block neither created nor removed.
 * Rows run as in collect_deltas: ABI changes, then removals, then creations.
 */
row_deltas<chain::account_object> collect_account_deltas(const chainbase::database& db) {
   const auto& metadata         = db.get_index<chain::account_metadata_index>();
   const auto  account_changes  = db.get_index<chain::account_index>().last_undo_session();
   const auto  metadata_changes = metadata.last_undo_session();

   row_deltas<chain::account_object> deltas;

   // A created account's row already carries the ABI the block left it with, and a removed account's row needs none.
   // The created accounts are the tail of the by-id order, from the first one in new_values.
   const auto add_abi_change = [&](chain::account_name name) {
      const chain::account_object* account = db.find<chain::account_object, chain::by_name>(name);
      if (account == nullptr)
         return;
      const bool created = !account_changes.new_values.empty() && account->id >= account_changes.new_values.front().id;
      if (!created)
         deltas.push_back({account, true});
   };
   for (const auto& old : metadata_changes.old_values) {
      if (old.abi != metadata.get(old.id).abi)
         add_abi_change(old.name);
   }
   for (const auto& removed : metadata_changes.removed_values) {
      if (removed.abi.size() != 0)
         add_abi_change(removed.name);
   }
   for (const auto& created : metadata_changes.new_values) {
      if (created.abi.size() != 0)
         add_abi_change(created.name);
   }

   for (const auto& removed : account_changes.removed_values)
      deltas.push_back({&removed, false});
   for (const auto& created : account_changes.new_values)
      deltas.push_back({&created, true});
   return deltas;
}

/// The name of each permission the block removed, by id.
using removed_permission_names = std::map<chain::permission_object::id_type, chain::permission_name>;

removed_permission_names collect_removed_permission_names(const chainbase::database& db) {
   removed_permission_names names;
   for (const auto& removed : db.get_index<chain::permission_index>().last_undo_session().removed_values)
      names.emplace(removed.id, removed.name);
   return names;
}

/// The name of the parent of `row`, empty for `owner`. The block may have removed the parent along with `row`, as
/// retireacct removes `owner` with `active`.
chain::permission_name parent_name(const chainbase::database& db, const removed_permission_names& removed,
                                   const chain::permission_object& row) {
   if (row.parent._id == 0)
      return {};
   if (const chain::permission_object* parent = db.find<chain::permission_object>(row.parent))
      return parent->name;
   const auto it = removed.find(row.parent);
   SYS_ASSERT(it != removed.end(), chain::plugin_exception, "can not find parent of permission_object");
   return it->second;
}

} // namespace

void pack_deltas(boost::iostreams::filtering_ostreambuf& obuf, const chainbase::database& db, const chain::kv_store& kv,
                 bool full_snapshot) {

   fc::datastream<boost::iostreams::filtering_ostreambuf&> ds{obuf};

   const auto pack_row = [&db](auto& out, const auto& row) {
      fc::raw::pack(out, make_history_serial_wrapper(db, row));
   };
   const auto pack_resource_limits_row = [&db](auto& out, const auto& row) {
      fc::raw::pack(out, make_history_serial_wrapper(db, row, history_serial_wrapper_enum_t::resource_limits));
   };
   const auto pack_resource_usage_row = [&db](auto& out, const auto& row) {
      fc::raw::pack(out, make_history_serial_wrapper(db, row, history_serial_wrapper_enum_t::resource_usage));
   };
   const removed_permission_names removed_permissions =
       full_snapshot ? removed_permission_names{} : collect_removed_permission_names(db);
   const auto pack_permission_row = [&db, &removed_permissions](auto& out, const chain::permission_object& row) {
      fc::raw::pack(out, history_permission_row{row, parent_name(db, removed_permissions, row), db});
   };

   // The rows of `index` the block changed, or none for a full snapshot, which packs every row of the table instead.
   const auto block_deltas = [full_snapshot](const auto& index, const auto&... include) {
      return full_snapshot ? decltype(collect_deltas(index, include...)){} : collect_deltas(index, include...);
   };

   // A table of chainbase rows: every row of `index` for a full snapshot, otherwise `deltas`.
   const auto chainbase_table = [full_snapshot](const char* name, const auto& index, auto deltas, const auto& pack) {
      const uint64_t num_rows  = full_snapshot ? index.indices().size() : deltas.size();
      auto           pack_rows = [full_snapshot, &index, deltas = std::move(deltas), pack](auto& out) {
         if (full_snapshot) {
            for (const auto& row : index.indices())
               pack_row_v0(out, true, row, pack);
         } else {
            for (const auto& delta : deltas)
               pack_row_v0(out, delta.present, *delta.row, pack);
         }
      };
      return delta_table<decltype(pack_rows)>{name, num_rows, std::move(pack_rows)};
   };

   // A table of the KV store, read through the kv_store members given. Its rows come from the engine in key order, so
   // they read the same whichever engine holds them, and removals go first, so a client mirroring an index never holds
   // an entry at its old and new positions at once.
   const auto kv_table = [full_snapshot, &kv, pack_row](const char* name, auto count_rows, auto open_cursor,
                                                        auto changed_rows) {
      auto deltas = full_snapshot ? decltype((kv.*changed_rows)()){} : (kv.*changed_rows)();
      std::stable_partition(deltas.begin(), deltas.end(), [](const auto& delta) { return !delta.present; });
      const uint64_t num_rows  = full_snapshot ? (kv.*count_rows)() : deltas.size();
      auto           pack_rows = [full_snapshot, &kv, open_cursor, deltas = std::move(deltas), pack_row](auto& out) {
         if (full_snapshot) {
            auto                                            cursor = (kv.*open_cursor)();
            typename decltype(deltas)::value_type::row_type row;
            for (bool more = cursor->seek_lower({}, row); more; more = cursor->next(row))
               pack_row_v0(out, true, row, pack_row);
         } else {
            for (const auto& delta : deltas)
               pack_row_v0(out, delta.present, delta.row, pack_row);
         }
      };
      return delta_table<decltype(pack_rows)>{name, num_rows, std::move(pack_rows)};
   };

   const auto& account          = db.get_index<chain::account_index>();
   const auto& account_metadata = db.get_index<chain::account_metadata_index>();
   const auto& code             = db.get_index<chain::code_index>();
   const auto& global_property  = db.get_index<chain::global_property_multi_index>();
   const auto& protocol_state   = db.get_index<chain::protocol_state_multi_index>();
   const auto& permission       = db.get_index<chain::permission_index>();
   const auto& permission_link  = db.get_index<chain::permission_link_index>();
   const auto& resource         = db.get_index<chain::resource_limits::resource_index>();
   const auto& resource_state   = db.get_index<chain::resource_limits::resource_limits_state_index>();
   const auto& resource_config  = db.get_index<chain::resource_limits::resource_limits_config_index>();

   row_deltas<chain::account_object> account_deltas =
       full_snapshot ? row_deltas<chain::account_object>{} : collect_account_deltas(db);

   // Every table, in the order it is packed. The table count and the tables both come from this one list.
   // All KV rows are emitted as "contract_row_kv" with table_id; clients resolve table_id to a table name via the
   // contract ABI.
   using chain::kv_store;
   const std::tuple tables{
       chainbase_table("account", account, std::move(account_deltas), pack_row),
       chainbase_table("account_metadata", account_metadata, block_deltas(account_metadata), pack_row),
       chainbase_table("code", code, block_deltas(code), pack_row),
       kv_table("contract_row_kv", &kv_store::row_count, &kv_store::open_row_cursor, &kv_store::row_deltas),
       kv_table("contract_index_kv", &kv_store::index_entry_count, &kv_store::open_index_cursor,
                &kv_store::index_entry_deltas),
       chainbase_table("global_property", global_property, block_deltas(global_property), pack_row),
       chainbase_table("protocol_state", protocol_state, block_deltas(protocol_state), pack_row),
       chainbase_table("permission", permission, block_deltas(permission), pack_permission_row),
       chainbase_table("permission_link", permission_link, block_deltas(permission_link), pack_row),
       chainbase_table("resource_limits", resource, block_deltas(resource, resource_limits_changed),
                       pack_resource_limits_row),
       chainbase_table("resource_usage", resource, block_deltas(resource, resource_usage_changed),
                       pack_resource_usage_row),
       chainbase_table("resource_limits_state", resource_state, block_deltas(resource_state), pack_row),
       chainbase_table("resource_limits_config", resource_config, block_deltas(resource_config), pack_row)};

   std::apply(
       [&ds](const auto&... table) {
          const uint32_t num_tables = (0u + ... + static_cast<uint32_t>(table.num_rows != 0));
          fc::raw::pack(ds, fc::unsigned_int(num_tables));
          (pack_table(ds, table), ...);
       },
       tables);

   obuf.pubsync();
}

} // namespace state_history
} // namespace sysio
