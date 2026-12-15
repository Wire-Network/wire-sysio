#include <sysio/chain/webassembly/interface.hpp>
#include <sysio/chain/apply_context.hpp>

namespace sysio { namespace chain { namespace webassembly {
   uint32_t interface::get_active_producers( span<char> producers ) const {
      const auto active_producers = context.get_active_producers();
      // The buffer is a byte span: the CDT passes its length in bytes, and each name is 8 bytes.
      return copy_to_buffer( { reinterpret_cast<const char*>( active_producers.data() ),
                               active_producers.size() * sizeof(chain::account_name) },
                             producers, reader_result::bytes_copied );
   }
}}} // ns sysio::chain::webassembly
