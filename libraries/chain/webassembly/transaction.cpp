#include <sysio/chain/webassembly/interface.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/chain/apply_context.hpp>

namespace sysio { namespace chain { namespace webassembly {
   /// Unpacks the action a contract passed to send_inline.
   static action unpack_inline_action( span<const char> data, const char* intrinsic ) {
      action act;
      fc::datastream<const char*> ds( data.data(), data.size() );
      fc::raw::unpack( ds, act );
      assert_all_unpacked( ds, intrinsic );
      return act;
   }

   void interface::send_inline( span<const char> data ) {
      // Inline actions are created during execution, outside the input transaction's net usage limit, so this caps each
      // one.
      const uint32_t max_inline_action_size = context.control.get_global_properties().configuration.max_inline_action_size;
      SYS_ASSERT( data.size() <= max_inline_action_size, inline_action_too_big,
                  "inline action too big: {} bytes, the limit is {}", data.size(), max_inline_action_size );

      context.execute_inline(unpack_inline_action(data, "send_inline"));
   }

}}} // ns sysio::chain::webassembly
