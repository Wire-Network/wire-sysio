#pragma once

#include <fc/bitutil.hpp>
#include <fc/io/json.hpp>
#include <fc/io/raw.hpp>

#include <sysio/chain/abi_def.hpp>
#include <sysio/chain/asset.hpp>
#include <sysio/chain/block.hpp>
#include <sysio/chain/name.hpp>
#include <sysio/chain/types.hpp>

#include <sysio/trace_api/common.hpp>
#include <sysio/trace_api/data_log.hpp>
#include <sysio/trace_api/metadata_log.hpp>

namespace sysio::trace_api {
   /**
    * Utilities that make writing tests easier
    */

   namespace test_common {
      /// Simulate lookup deadline exhaustion after a fixed number of checks.
      struct lookup_budget {
         static constexpr auto exhausted_message = "Test transaction lookup budget exhausted";

         size_t limit;
         size_t checks = 0;

         void operator()() {
            if (++checks > limit)
               throw yield_exception(exhausted_message);
         }
      };

      inline fc::sha256 operator""_h(const char* input, std::size_t) {
         return fc::sha256(input);
      }

      inline chain::name operator""_n(const char* input, std::size_t) {
         return chain::name(input);
      }

      inline chain::asset operator""_t(const char* input, std::size_t) {
         return chain::asset::from_string(input);
      }

      inline auto get_private_key( chain::name keyname, std::string role = "owner" ) {
         auto secret = fc::sha256::hash( keyname.to_string() + role );
         return chain::private_key_type::regenerate<fc::ecc::private_key_shim>( secret.to_uint64_array() );
      }

      inline auto get_public_key( chain::name keyname, std::string role = "owner" ) {
         return get_private_key( keyname, role ).get_public_key();
      }

      inline chain::bytes make_transfer_data( chain::name from, chain::name to, chain::asset quantity, std::string&& memo) {
         fc::datastream<size_t> ps;
         fc::raw::pack(ps, from, to, quantity, memo);
         chain::bytes result( ps.tellp());

         if( result.size()) {
            fc::datastream<char *> ds( result.data(), size_t( result.size()));
            fc::raw::pack(ds, from, to, quantity, memo);
         }
         return result;
      }

      inline auto make_block( chain::block_id_type previous, uint32_t height, uint32_t slot, chain::name producer,
                              std::vector<chain::packed_transaction> trxs ) {
         auto block = std::make_shared<chain::signed_block>();
         for( auto& trx : trxs ) {
            block->transactions.emplace_back( trx );
         }
         block->producer = producer;
         block->timestamp = chain::block_timestamp_type(slot);
         // make sure previous contains correct block # so block_header::block_num() returns correct value
         if( previous == chain::block_id_type() ) {
            previous._hash[0] &= 0xffffffff00000000;
            previous._hash[0] += fc::endian_reverse_u32(height - 1);
         }
         block->previous = previous;

         auto priv_key = get_private_key( block->producer, "active" );
         auto pub_key = get_public_key( block->producer, "active" );

         auto header_bmroot = chain::digest_type::hash( std::make_pair( block->digest(), chain::digest_type{}));
         auto sig_digest = chain::digest_type::hash( std::make_pair( header_bmroot, chain::digest_type{} ));
         block->producer_signatures = {priv_key.sign( sig_digest )};

         return block;
      }

      inline void to_kv_helper(const fc::variant& v, std::function<void(const std::string&, const std::string&)>&& append){
         if (v.is_object() ) {
            const auto& obj = v.get_object();
            static const std::string sep = ".";

            for (const auto& entry: obj) {
               to_kv_helper( entry.value(), [&append, &entry](const std::string& path, const std::string& value){
                  append(sep + entry.key() + path, value);
               });
            }
         } else if (v.is_array()) {
            const auto& arr = v.get_array();
            for (size_t idx = 0; idx < arr.size(); idx++) {
               const auto& entry = arr.at(idx);
               to_kv_helper( entry, [&append, idx](const std::string& path, const std::string& value){
                  append(std::string("[") + std::to_string(idx) + std::string("]") + path, value);
               });
            }
         } else if (!v.is_null()) {
            append("", v.as_string());
         }
      }

      inline auto to_kv(const fc::variant& v) {
         std::map<std::string, std::string> result;
         to_kv_helper(v, [&result](const std::string& k, const std::string& v){
            result.emplace(k, v);
         });
         return result;
      }
   }

   // TODO: promote these to the main files?
   // I prefer not to have these operators but they are convenient for BOOST TEST integration
   //

   inline bool operator==(const authorization_trace_v0& lhs, const authorization_trace_v0& rhs) {
      return
         lhs.actor == rhs.actor &&
         lhs.permission == rhs.permission;
   }

   inline bool operator==(const account_delta_v0& lhs, const account_delta_v0& rhs) {
      return lhs.account == rhs.account && lhs.delta == rhs.delta;
   }

   inline bool operator==(const action_trace_v0& lhs, const action_trace_v0& rhs) {
      return
         lhs.action_ordinal == rhs.action_ordinal &&
         lhs.creator_action_ordinal == rhs.creator_action_ordinal &&
         lhs.closest_unnotified_ancestor_action_ordinal == rhs.closest_unnotified_ancestor_action_ordinal &&
         lhs.global_sequence == rhs.global_sequence &&
         lhs.recv_sequence == rhs.recv_sequence &&
         lhs.auth_sequence == rhs.auth_sequence &&
         lhs.code_sequence == rhs.code_sequence &&
         lhs.abi_sequence == rhs.abi_sequence &&
         lhs.receiver == rhs.receiver &&
         lhs.account == rhs.account &&
         lhs.action == rhs.action &&
         lhs.authorization == rhs.authorization &&
         lhs.data == rhs.data &&
         lhs.return_value == rhs.return_value &&
         lhs.account_ram_deltas == rhs.account_ram_deltas &&
         lhs.cpu_usage_us == rhs.cpu_usage_us &&
         lhs.net_usage == rhs.net_usage;
   }

   inline bool operator==(const transaction_trace_v0& lhs, const transaction_trace_v0& rhs) {
      return
         lhs.id == rhs.id &&
         lhs.actions == rhs.actions &&
         lhs.cpu_usage_us == rhs.cpu_usage_us &&
         lhs.net_usage_words == rhs.net_usage_words &&
         lhs.signatures == rhs.signatures &&
         lhs.trx_header.expiration == rhs.trx_header.expiration &&
         lhs.trx_header.ref_block_num == rhs.trx_header.ref_block_num &&
         lhs.trx_header.ref_block_prefix == rhs.trx_header.ref_block_prefix &&
         lhs.trx_header.max_net_usage_words == rhs.trx_header.max_net_usage_words &&
         lhs.trx_header.max_cpu_usage_ms == rhs.trx_header.max_cpu_usage_ms &&
         lhs.trx_header.delay_sec == rhs.trx_header.delay_sec &&
         lhs.block_num == rhs.block_num &&
         lhs.block_time == rhs.block_time &&
         lhs.producer_block_id == rhs.producer_block_id;
   }

   inline bool operator==(const block_trace_v0 &lhs, const block_trace_v0 &rhs) {
      return
         lhs.id == rhs.id &&
         lhs.number == rhs.number &&
         lhs.previous_id == rhs.previous_id &&
         lhs.timestamp == rhs.timestamp &&
         lhs.producer == rhs.producer &&
         lhs.transaction_mroot == rhs.transaction_mroot &&
         lhs.finality_mroot == rhs.finality_mroot &&
         lhs.transactions == rhs.transactions;
   }

   inline std::ostream& operator<<(std::ostream &os, const block_trace_v0 &bt) {
      os << fc::json::to_string( bt, fc::time_point::maximum() );
      return os;
   }

   inline bool operator==(const block_entry_v0& lhs, const block_entry_v0& rhs) {
      return
         lhs.id == rhs.id &&
         lhs.number == rhs.number &&
         lhs.offset == rhs.offset;
   }

   inline bool operator!=(const block_entry_v0& lhs, const block_entry_v0& rhs) {
      return !(lhs == rhs);
   }

   inline bool operator==(const lib_entry_v0& lhs, const lib_entry_v0& rhs) {
      return
         lhs.lib == rhs.lib;
   }

   inline bool operator!=(const lib_entry_v0& lhs, const lib_entry_v0& rhs) {
      return !(lhs == rhs);
   }

   inline std::ostream& operator<<(std::ostream& os, const block_entry_v0& be) {
      os << fc::json::to_string(be, fc::time_point::maximum());
      return os;
   }

   inline std::ostream& operator<<(std::ostream& os, const lib_entry_v0& le) {
      os << fc::json::to_string(le, fc::time_point::maximum());
      return os;
   }
}

namespace fc {
   template<typename ...Ts>
   std::ostream& operator<<(std::ostream &os, const std::variant<Ts...>& v ) {
      os << fc::json::to_string(v, fc::time_point::maximum());
      return os;
   }

   inline std::ostream& operator<<(std::ostream &os, const fc::microseconds& t ) {
      os << t.count();
      return os;
   }

}

namespace sysio::chain {
   inline bool operator==(const abi_def& lhs, const abi_def& rhs) {
      return fc::raw::pack(lhs) == fc::raw::pack(rhs);
   }

   inline bool operator!=(const abi_def& lhs, const abi_def& rhs) {
      return !(lhs == rhs);
   }

   inline std::ostream& operator<<(std::ostream& os, const abi_def& abi) {
      os << fc::json::to_string(abi, fc::time_point::maximum());
      return os;
   }
}

namespace std {
   /*
    * operator for printing to_kv entries
    */
   inline ostream& operator<<(ostream& os, const pair<string, string>& entry) {
      os << entry.first + "=" + entry.second;
      return os;
   }
}
