#include <sysio/chain/webassembly/interface.hpp>

namespace sysio { namespace chain { namespace webassembly {
   void* interface::memcpy( memcpy_params args ) const {
      auto [dest, src, length] = args;
      SYS_ASSERT((size_t)(std::abs((ptrdiff_t)(char*)dest - (ptrdiff_t)(const char*)src)) >= length,
            overlapping_memory_error, "memcpy can only accept non-aliasing pointers");
      return (char *)std::memcpy((char*)dest, (const char*)src, length);
   }

   void* interface::memmove( memcpy_params args ) const {
      auto [dest, src, length] = args;
      return (char *)std::memmove((char*)dest, (const char*)src, length);
   }

   void* interface::memset( memset_params args ) const {
      auto [dest, value, length] = args;
      return (char *)std::memset( (char*)dest, value, length );
   }

}}} // ns sysio::chain::webassembly
