#pragma once

#include <sysio/chain/types.hpp>
#include <sysio/chain/config.hpp>
#include <sysio/chain/chain_config_helper.hpp>

namespace sysio { namespace chain {

/**
 * @brief Producer-voted blockchain configuration parameters
 *
 * This object stores the blockchain configuration, which is set by the block producers. Block producers each vote for
 * their preference for each of the parameters in this object, and the blockchain runs according to the median of the
 * values specified by the producers.
 */
struct chain_config_v0 {

   //order must match parameters as ids are used in serialization
   enum {
      max_block_net_usage_id,
      target_block_net_usage_pct_id,
      max_transaction_net_usage_id,
      net_usage_leeway_id,
      max_block_cpu_usage_id,
      target_block_cpu_usage_pct_id,
      max_transaction_cpu_usage_id,
      min_transaction_cpu_usage_id,
      max_transaction_lifetime_id,
      max_inline_action_size_id,
      max_inline_action_depth_id,
      max_authority_depth_id,
      max_action_return_value_size_id,
      max_kv_key_size_id,
      max_kv_value_size_id,
      max_kv_secondary_key_size_id,
      notify_cpu_stipend_id,
      max_transaction_inline_bytes_id,
      PARAMS_COUNT
   };

   uint64_t   max_block_net_usage;                 ///< the maxiumum net usage in instructions for a block
   uint32_t   target_block_net_usage_pct;          ///< the target percent (1% == 100, 100%= 10,000) of maximum net usage; exceeding this triggers congestion handling
   uint32_t   max_transaction_net_usage;           ///< the maximum objectively measured net usage that the chain will allow regardless of account limits
   uint32_t   net_usage_leeway;

   uint32_t   max_block_cpu_usage;                 ///< the maxiumum billable cpu usage (in microseconds) for a block
   uint32_t   target_block_cpu_usage_pct;          ///< the target percent (1% == 100, 100%= 10,000) of maximum cpu usage; exceeding this triggers congestion handling
   uint32_t   max_transaction_cpu_usage;           ///< the maximum billable cpu usage (in microseconds) that the chain will allow regardless of account limits
   uint32_t   min_transaction_cpu_usage;           ///< the minimum billable cpu usage (in microseconds) that the chain requires

   uint32_t   max_transaction_lifetime;            ///< the maximum number of seconds that an input transaction's expiration can be ahead of the time of the block in which it is first included
   uint32_t   max_inline_action_size;              ///< maximum allowed size (in bytes) of an inline action
   uint16_t   max_inline_action_depth;             ///< recursion depth limit on sending inline actions
   uint16_t   max_authority_depth;                 ///< recursion depth limit for checking if an authority is satisfied

   uint32_t   max_action_return_value_size = config::default_max_action_return_value_size; ///< size limit for action return value
   uint32_t   max_kv_key_size             = config::default_max_kv_key_size;               ///< maximum KV primary key size in bytes
   uint32_t   max_kv_value_size           = config::default_max_kv_value_size;             ///< maximum KV value size in bytes
   uint32_t   max_kv_secondary_key_size   = config::default_max_kv_secondary_key_size;     ///< maximum KV secondary key size in bytes

   /// CPU (in microseconds) of a notified contract that the entry paying for the notifying frame covers: the contract
   /// pays only past it, and 0 means no stipend. Applied where CPU is measured; validators bill a receipt's entries as
   /// given.
   uint32_t   notify_cpu_stipend          = config::default_notify_cpu_stipend;

   /// Bytes the inline actions and notifications of one transaction may carry together, each counted as its packed
   /// action. The input actions are not counted.
   uint32_t   max_transaction_inline_bytes = config::default_max_transaction_inline_bytes;

   void validate()const;

   inline const chain_config_v0& v0() const {
      return *this;
   }
   
   template<typename Stream>
   friend Stream& operator << ( Stream& out, const chain_config_v0& c ) {
      return c.log(out) << "\n";
   }

   friend inline bool operator ==( const chain_config_v0& lhs, const chain_config_v0& rhs ) {
      return   std::tie(   lhs.max_block_net_usage,
                           lhs.target_block_net_usage_pct,
                           lhs.max_transaction_net_usage,
                           lhs.net_usage_leeway,
                           lhs.max_block_cpu_usage,
                           lhs.target_block_cpu_usage_pct,
                           lhs.max_transaction_cpu_usage,
                           lhs.min_transaction_cpu_usage,
                           lhs.max_transaction_lifetime,
                           lhs.max_inline_action_size,
                           lhs.max_inline_action_depth,
                           lhs.max_authority_depth,
                           lhs.max_action_return_value_size,
                           lhs.max_kv_key_size,
                           lhs.max_kv_value_size,
                           lhs.max_kv_secondary_key_size,
                           lhs.notify_cpu_stipend,
                           lhs.max_transaction_inline_bytes
                        )
               ==
               std::tie(   rhs.max_block_net_usage,
                           rhs.target_block_net_usage_pct,
                           rhs.max_transaction_net_usage,
                           rhs.net_usage_leeway,
                           rhs.max_block_cpu_usage,
                           rhs.target_block_cpu_usage_pct,
                           rhs.max_transaction_cpu_usage,
                           rhs.min_transaction_cpu_usage,
                           rhs.max_transaction_lifetime,
                           rhs.max_inline_action_size,
                           rhs.max_inline_action_depth,
                           rhs.max_authority_depth,
                           rhs.max_action_return_value_size,
                           rhs.max_kv_key_size,
                           rhs.max_kv_value_size,
                           rhs.max_kv_secondary_key_size,
                           rhs.notify_cpu_stipend,
                           rhs.max_transaction_inline_bytes
                        );
   };

   friend inline bool operator !=( const chain_config_v0& lhs, const chain_config_v0& rhs ) { return !(lhs == rhs); }

protected:
   template<typename Stream>
   Stream& log(Stream& out) const{
      return out << "Max Block Net Usage: " << max_block_net_usage << ", "
                     << "Target Block Net Usage Percent: " << ((double)target_block_net_usage_pct / (double)config::percent_1) << "%, "
                     << "Max Transaction Net Usage: " << max_transaction_net_usage << ", "
                     << "Net Usage Leeway: " << net_usage_leeway << ", "

                     << "Max Block CPU Usage: " << max_block_cpu_usage << ", "
                     << "Target Block CPU Usage Percent: " << ((double)target_block_cpu_usage_pct / (double)config::percent_1) << "%, "
                     << "Max Transaction CPU Usage: " << max_transaction_cpu_usage << ", "
                     << "Min Transaction CPU Usage: " << min_transaction_cpu_usage << ", "

                     << "Max Transaction Lifetime: " << max_transaction_lifetime << ", "
                     << "Max Inline Action Size: " << max_inline_action_size << ", "
                     << "Max Inline Action Depth: " << max_inline_action_depth << ", "
                     << "Max Authority Depth: " << max_authority_depth << ", "
                     << "Max Action Return Value Size: " << max_action_return_value_size << ", "
                     << "Max KV Key Size: " << max_kv_key_size << ", "
                     << "Max KV Value Size: " << max_kv_value_size << ", "
                     << "Max KV Secondary Key Size: " << max_kv_secondary_key_size << ", "
                     << "Notify CPU Stipend: " << notify_cpu_stipend << ", "
                     << "Max Transaction Inline Bytes: " << max_transaction_inline_bytes;
   }
};

class controller;

struct config_entry_validator{
   const controller& control;

   bool operator()(uint32_t id) const;
};

// Single-version chain config. When adding new parameters in the future,
// create chain_config_v1 and update the using alias.
using chain_config = chain_config_v0;
using config_range = data_range<chain_config, config_entry_validator>;

} } // namespace sysio::chain

FC_REFLECT(sysio::chain::chain_config_v0,
           (max_block_net_usage)(target_block_net_usage_pct)
           (max_transaction_net_usage)(net_usage_leeway)

           (max_block_cpu_usage)(target_block_cpu_usage_pct)
           (max_transaction_cpu_usage)(min_transaction_cpu_usage)

           (max_transaction_lifetime)
           (max_inline_action_size)(max_inline_action_depth)(max_authority_depth)

           (max_action_return_value_size)
           (max_kv_key_size)(max_kv_value_size)(max_kv_secondary_key_size)
           (notify_cpu_stipend)(max_transaction_inline_bytes)
)

namespace fc {

/**
 * @brief This is for packing data_entry<chain_config_v0, ...> 
 * that is used as part of packing data_range<chain_config_v0, ...>
 * @param s datastream
 * @param entry contains config reference and particular id
 * @throws config_parse_error if id is unknown
 */
template <typename DataStream>
inline DataStream &operator<<(DataStream &s, const sysio::chain::data_entry<sysio::chain::chain_config_v0, sysio::chain::config_entry_validator> &entry){
   using namespace sysio::chain;

   //initial requirements were to skip packing field if it is not activated.
   //this approach allows to spam this function with big buffer so changing this behavior
   SYS_ASSERT(entry.is_allowed(), unsupported_feature, "config id {} is no allowed", entry.id);
   
   switch (entry.id){
      case chain_config_v0::max_block_net_usage_id:
      fc::raw::pack(s, entry.config.max_block_net_usage);
      break;
      case chain_config_v0::target_block_net_usage_pct_id:
      fc::raw::pack(s, entry.config.target_block_net_usage_pct);
      break;
      case chain_config_v0::max_transaction_net_usage_id:
      fc::raw::pack(s, entry.config.max_transaction_net_usage);
      break;
      case chain_config_v0::net_usage_leeway_id:
      fc::raw::pack(s, entry.config.net_usage_leeway);
      break;
      case chain_config_v0::max_block_cpu_usage_id:
      fc::raw::pack(s, entry.config.max_block_cpu_usage);
      break;
      case chain_config_v0::target_block_cpu_usage_pct_id:
      fc::raw::pack(s, entry.config.target_block_cpu_usage_pct);
      break;
      case chain_config_v0::max_transaction_cpu_usage_id:
      fc::raw::pack(s, entry.config.max_transaction_cpu_usage);
      break;
      case chain_config_v0::min_transaction_cpu_usage_id:
      fc::raw::pack(s, entry.config.min_transaction_cpu_usage);
      break;
      case chain_config_v0::max_transaction_lifetime_id:
      fc::raw::pack(s, entry.config.max_transaction_lifetime);
      break;
      case chain_config_v0::max_inline_action_size_id:
      fc::raw::pack(s, entry.config.max_inline_action_size);
      break;
      case chain_config_v0::max_inline_action_depth_id:
      fc::raw::pack(s, entry.config.max_inline_action_depth);
      break;
      case chain_config_v0::max_authority_depth_id:
      fc::raw::pack(s, entry.config.max_authority_depth);
      break;
      case chain_config_v0::max_action_return_value_size_id:
      fc::raw::pack(s, entry.config.max_action_return_value_size);
      break;
      case chain_config_v0::max_kv_key_size_id:
      fc::raw::pack(s, entry.config.max_kv_key_size);
      break;
      case chain_config_v0::max_kv_value_size_id:
      fc::raw::pack(s, entry.config.max_kv_value_size);
      break;
      case chain_config_v0::max_kv_secondary_key_size_id:
      fc::raw::pack(s, entry.config.max_kv_secondary_key_size);
      break;
      case chain_config_v0::notify_cpu_stipend_id:
      fc::raw::pack(s, entry.config.notify_cpu_stipend);
      break;
      case chain_config_v0::max_transaction_inline_bytes_id:
      fc::raw::pack(s, entry.config.max_transaction_inline_bytes);
      break;
      default:
      FC_THROW_EXCEPTION(config_parse_error, "DataStream& operator<<: no such id: {}", entry.id);
   }
   return s;
}

/**
 * @brief This is for unpacking data_entry<chain_config_v0, ...> 
 * that is used as part of unpacking data_range<chain_config_v0, ...>
 * @param s datastream
 * @param entry contains config reference and particular id
 * @throws unsupported_feature if protocol feature for particular id is not activated
 */
template <typename DataStream>
inline DataStream &operator>>(DataStream &s, sysio::chain::data_entry<sysio::chain::chain_config_v0, sysio::chain::config_entry_validator> &entry){
   using namespace sysio::chain;

   SYS_ASSERT(entry.is_allowed(), sysio::chain::unsupported_feature, "config id {} is no allowed", entry.id);

   switch (entry.id){
      case chain_config_v0::max_block_net_usage_id:
      fc::raw::unpack(s, entry.config.max_block_net_usage);
      break;
      case chain_config_v0::target_block_net_usage_pct_id:
      fc::raw::unpack(s, entry.config.target_block_net_usage_pct);
      break;
      case chain_config_v0::max_transaction_net_usage_id:
      fc::raw::unpack(s, entry.config.max_transaction_net_usage);
      break;
      case chain_config_v0::net_usage_leeway_id:
      fc::raw::unpack(s, entry.config.net_usage_leeway);
      break;
      case chain_config_v0::max_block_cpu_usage_id:
      fc::raw::unpack(s, entry.config.max_block_cpu_usage);
      break;
      case chain_config_v0::target_block_cpu_usage_pct_id:
      fc::raw::unpack(s, entry.config.target_block_cpu_usage_pct);
      break;
      case chain_config_v0::max_transaction_cpu_usage_id:
      fc::raw::unpack(s, entry.config.max_transaction_cpu_usage);
      break;
      case chain_config_v0::min_transaction_cpu_usage_id:
      fc::raw::unpack(s, entry.config.min_transaction_cpu_usage);
      break;
      case chain_config_v0::max_transaction_lifetime_id:
      fc::raw::unpack(s, entry.config.max_transaction_lifetime);
      break;
      case chain_config_v0::max_inline_action_size_id:
      fc::raw::unpack(s, entry.config.max_inline_action_size);
      break;
      case chain_config_v0::max_inline_action_depth_id:
      fc::raw::unpack(s, entry.config.max_inline_action_depth);
      break;
      case chain_config_v0::max_authority_depth_id:
      fc::raw::unpack(s, entry.config.max_authority_depth);
      break;
      case chain_config_v0::max_action_return_value_size_id:
      fc::raw::unpack(s, entry.config.max_action_return_value_size);
      break;
      case chain_config_v0::max_kv_key_size_id:
      fc::raw::unpack(s, entry.config.max_kv_key_size);
      break;
      case chain_config_v0::max_kv_value_size_id:
      fc::raw::unpack(s, entry.config.max_kv_value_size);
      break;
      case chain_config_v0::max_kv_secondary_key_size_id:
      fc::raw::unpack(s, entry.config.max_kv_secondary_key_size);
      break;
      case chain_config_v0::notify_cpu_stipend_id:
      fc::raw::unpack(s, entry.config.notify_cpu_stipend);
      break;
      case chain_config_v0::max_transaction_inline_bytes_id:
      fc::raw::unpack(s, entry.config.max_transaction_inline_bytes);
      break;
      default:
      FC_THROW_EXCEPTION(sysio::chain::config_parse_error, "DataStream& operator<<: no such id: {}", entry.id);
   }

   return s;
}

/**
 * @brief Packs config stream in the following format:
 * |varuint32:sequence_length | varuint32:parameter_id | <various>:parameter_value | ... 
 * @param s datastream
 * @param selection contains ids range to pack
 * @throws config_parse_error on duplicate or unknown id in selection
 */
template<typename DataStream, typename T>
inline DataStream& operator<<( DataStream& s, const sysio::chain::data_range<T, sysio::chain::config_entry_validator>& selection ) {
   using namespace sysio::chain;
   
   fc::unsigned_int size = selection.ids.size();
   fc::raw::pack(s, size);

   //vector here serves as hash map where key is always an index
   std::vector<bool> visited(T::PARAMS_COUNT, false);
   for (auto uid : selection.ids){
      uint32_t id = uid;
      SYS_ASSERT(id < visited.size(), config_parse_error, "provided id {} should be less than {}", id, visited.size());
      SYS_ASSERT(!visited[id], config_parse_error, "duplicate id provided: {}", id);
      visited[id] = true;

      fc::raw::pack(s, fc::unsigned_int(id));
      fc::raw::pack(s, data_entry(selection.config, id, selection.validator));
   }

   return s;
}

/**
 * @brief Unpacks config stream in the following format:
 * |varuint32:sequence_length | varuint32:parameter_id | <various>:parameter_value | ... 
 * @param s datastream
 * @param selection contains config reference where values will be unpacked
 * @throws config_parse_error on duplicate or unknown id in stream
 */
template<typename DataStream, typename T>
inline DataStream& operator>>( DataStream& s, sysio::chain::data_range<T, sysio::chain::config_entry_validator>& selection ) {
   using namespace sysio::chain;
   
   fc::unsigned_int length;
   fc::raw::unpack(s, length);

   //vector here serves as hash map where key is always an index
   std::vector<bool> visited(T::PARAMS_COUNT, false);
   for (uint32_t i = 0; i < length; ++i) {
      fc::unsigned_int id;
      fc::raw::unpack(s, id);
      
      SYS_ASSERT(id.value < visited.size(), config_parse_error, "provided id {} should be less than {}", id, visited.size());
      SYS_ASSERT(!visited[id], config_parse_error, "duplicate id provided: {}", id);
      visited[id] = true;

      data_entry<T, config_entry_validator> cfg_entry(selection.config, id, selection.validator);
      fc::raw::unpack(s, cfg_entry);
   }
   return s;
}

} //namespace fc