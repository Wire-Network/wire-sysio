#pragma once

#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/wasm_interface.hpp>
#include <sysio/chain/wasm_sysio_constraints.hpp>
#include <fc/io/datastream.hpp>
#include <sysio/vm/host_function.hpp>
#include <sysio/vm/argument_proxy.hpp>
#include <sysio/vm/span.hpp>
#include <sysio/vm/types.hpp>

#include <algorithm>
#include <cstring>
#include <span>

namespace sysio { namespace chain { namespace webassembly {
   // forward declaration
   class interface;
}}} // ns sysio::chain::webassembly

// TODO need to fix up wasm_tests to not use this macro
#define SYSIO_INJECTED_MODULE_NAME "sysio_injection"

namespace sysio { namespace chain {

   class apply_context;
   class transaction_context;

   inline static constexpr auto sysio_injected_module_name = SYSIO_INJECTED_MODULE_NAME;

   template <typename T, std::size_t Extent = sysio::vm::dynamic_extent>
   using span = sysio::vm::span<T, Extent>;

   /// A single-value out-param, such as an `int64_t*`: one wasm pointer, bounds-checked, with the value copied in and
   /// out whatever the address's alignment.
   template <typename T>
   using value_ptr = sysio::vm::argument_proxy<T*>;

   struct memcpy_params {
      void* dst;
      const void* src;
      vm::wasm_size_t size;
   };

   struct memset_params {
      const void* dst;
      const int32_t val;
      vm::wasm_size_t size;
   };

   /// sysio_exit takes 0 only. The host gives the code no meaning, so a protocol feature can still define one.
   inline void assert_exit_code(int32_t code) {
      constexpr int32_t accepted_code = 0;
      SYS_ASSERT(code == accepted_code, wasm_execution_error, "sysio_exit code must be {}, got {}", accepted_code,
                 code);
   }

   /// Converts a wasm argument the host reads as a flag. Anything but 0 or 1 aborts, so a protocol feature can give
   /// other values a meaning without having to keep accepting what contracts passed before.
   inline bool checked_bool(uint32_t value) {
      SYS_ASSERT(value <= 1, wasm_execution_error, "intrinsic flag must be 0 or 1, got {}", value);
      return value == 1;
   }

   /// Aborts when a packed intrinsic argument has bytes left after unpacking, which a later format could read as new
   /// fields.
   inline void assert_all_unpacked(const fc::datastream<const char*>& ds, const char* what) {
      SYS_ASSERT(ds.remaining() == 0, wasm_execution_error, "{}: {} trailing bytes after the packed argument", what,
                 ds.remaining());
   }

   /// Aborts unless a buffer whose size the intrinsic fixes has exactly that size. A wrong size is a caller bug, not a
   /// data-dependent outcome, so it throws rather than returning a failure code.
   inline void assert_buffer_size(size_t actual, size_t expected, const char* intrinsic, const char* what) {
      SYS_ASSERT(actual == expected, wasm_execution_error, "{}: {} must be {} bytes, got {}", intrinsic, what,
                 expected, actual);
   }

   /// What a variable-size reader returns for a buffer that is not empty. For an empty buffer every reader returns the
   /// full size.
   enum class reader_result {
      full_size,   ///< the full size of the result
      bytes_copied ///< the bytes copied, `min(buffer size, full size)`: read_action_data, read_transaction and
                   ///< get_active_producers, which return what Antelope returns
   };

   /// Copies a variable-size result into a caller buffer under the one output rule every intrinsic follows: a zero-size
   /// buffer skips the copy and a short buffer receives the prefix. Returns the full size for an empty buffer, and
   /// otherwise what `returns` names.
   inline uint32_t copy_to_buffer(std::span<const char> result, std::span<char> buffer,
                                  reader_result returns = reader_result::full_size) {
      const size_t copy_size = std::min(result.size(), buffer.size());
      if (copy_size > 0)
         std::memcpy(buffer.data(), result.data(), copy_size);
      if (returns == reader_result::bytes_copied && !buffer.empty())
         return static_cast<uint32_t>(copy_size);
      return static_cast<uint32_t>(result.size());
   }

   // define the type converter for sysio
   template<typename Interface>
   struct basic_type_converter : public sysio::vm::type_converter<webassembly::interface, Interface> {
      using base_type = sysio::vm::type_converter<webassembly::interface, Interface>;
      using sysio::vm::type_converter<webassembly::interface, Interface>::type_converter;
      using base_type::from_wasm;
      using base_type::to_wasm;

      SYS_VM_FROM_WASM(bool, (uint32_t value)) { return checked_bool(value); }

      SYS_VM_FROM_WASM(memcpy_params, (vm::wasm_ptr_t dst, vm::wasm_ptr_t src, vm::wasm_size_t size)) {
         auto d = this->template validate_pointer<char>(dst, size);
         auto s = this->template validate_pointer<char>(src, size);
         return { d, s, size };
      }

      SYS_VM_FROM_WASM(memset_params, (vm::wasm_ptr_t dst, int32_t val, vm::wasm_size_t size)) {
         auto d = this->template validate_pointer<char>(dst, size);
         return { d, val, size };
      }

      template <typename T>
      auto from_wasm(vm::wasm_ptr_t ptr, vm::tag<T> = {}) const
         -> std::enable_if_t< vm::is_argument_proxy_type_v<T> &&
                              std::is_pointer_v<typename T::proxy_type>, T> {
         static_assert(!T::is_legacy(), "intrinsics take value_ptr, never a legacy-aligned argument_proxy");
         auto p = this->template validate_pointer<typename T::pointee_type>(ptr, 1);
         return {p};
      }
      SYS_VM_FROM_WASM(name, (uint64_t e)) { return name{e}; }
      uint64_t to_wasm(name&& n) { return n.to_uint64_t(); }
   };

   using type_converter = basic_type_converter<sysio::vm::execution_interface>;

   using sys_vm_host_functions_t = sysio::vm::registered_host_functions<webassembly::interface,
                                                                        sysio::vm::execution_interface,
                                                                        sysio::chain::type_converter>;
   using wasm_size_t = sysio::vm::wasm_size_t;

}} // sysio::chain
