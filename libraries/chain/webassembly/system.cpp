#include <sysio/chain/webassembly/interface.hpp>
#include <sysio/chain/transaction_context.hpp>
#include <sysio/chain/apply_context.hpp>
#include <sysio/chain/resource_limits.hpp>

namespace sysio { namespace chain { namespace webassembly {
   uint64_t interface::current_time() const {
      return static_cast<uint64_t>( context.control.pending_block_time().time_since_epoch().count() );
   }

   bool interface::is_feature_activated( span<const char> feature_digest ) const {
      assert_buffer_size( feature_digest.size(), sizeof(digest_type), "is_feature_activated", "feature digest" );
      digest_type digest;
      std::memcpy( digest.data(), feature_digest.data(), sizeof(digest_type) );
      return context.control.is_protocol_feature_activated( digest );
   }

   name interface::get_sender() const {
      return context.get_sender();
   }

   uint32_t interface::get_block_num() const {
      return context.control.pending_block_num();
   }

   int64_t interface::get_ram_usage(account_name account) const {
      if (context.is_released_account(account))
         return 0;
      return context.control.get_resource_limits_manager().get_account_ram_usage(account);
   }

}}} // ns sysio::chain::webassembly
