#pragma once

#include <sysio/chain/types.hpp>
#include <sysio/chain/webassembly/common.hpp>
#include <sysio/chain/webassembly/sys-vm.hpp>

#include <sysio/vm/backend.hpp>
#include <sysio/vm/host_function.hpp>

namespace sysio { namespace chain { namespace webassembly {
   namespace detail {
      /// The argument types an intrinsic may take. Byte buffers are spans of char, which carry no alignment
      /// requirement; single values are integers, names, or a value_ptr to an integer; memcpy_params and
      /// memset_params validate their own ranges.
      template <typename T>
      struct is_whitelisted_type {
         static constexpr bool value = (std::is_integral_v<T> || std::is_same_v<name, T> ||
                                        std::is_same_v<memcpy_params, T> || std::is_same_v<memset_params, T>) &&
                                       !(std::is_pointer_v<T> || std::is_reference_v<T>);
      };
      template <typename T>
      struct is_whitelisted_type<vm::span<T>> {
         static constexpr bool value = std::is_same_v<std::remove_const_t<T>, char>;
      };
      template <typename T>
      struct is_whitelisted_type<value_ptr<T>> {
         static constexpr bool value = std::is_integral_v<std::remove_const_t<T>>;
      };

      /// Whether an argument names wasm memory the intrinsic writes.
      template <typename T>
      struct is_writable_buffer : std::false_type {};
      template <typename T>
      struct is_writable_buffer<vm::span<T>> : std::bool_constant<!std::is_const_v<T>> {};
      template <typename T>
      struct is_writable_buffer<value_ptr<T>> : std::bool_constant<!std::is_const_v<T>> {};

      template <typename T>
      inline constexpr bool is_buffer_v = vm::is_span_type_v<T> || vm::is_argument_proxy_type_v<T>;

      template <typename T>
      vm::span<const char> to_span(const value_ptr<T>& val) {
         return {static_cast<const char*>(val.get_original_pointer()), sizeof(T)};
      }

      template <typename T>
      vm::span<T> to_span(const vm::span<T>& val) { return val; }
   }

   template <typename T>
   inline static constexpr bool is_whitelisted_type_v = detail::is_whitelisted_type<T>::value;

   template <typename T, typename U>
   inline static bool is_aliasing(const T& s1, const U& s2) {
      std::uintptr_t a_begin = reinterpret_cast<std::uintptr_t>(s1.data());
      std::uintptr_t a_end   = a_begin + s1.size_bytes();

      std::uintptr_t b_begin = reinterpret_cast<std::uintptr_t>(s2.data());
      std::uintptr_t b_end   = b_begin + s2.size_bytes();

      // Aliasing iff the intersection of intervals [a_begin, a_end) and [b_begin, b_end) has non-zero size.

      if (a_begin > b_begin) {
         std::swap(a_begin, b_begin);
         std::swap(a_end, b_end);
      }

      if (a_end <= b_begin) // intersection interval with non-zero size does not exist
         return false;

      // Intersection interval is [b_begin, std::min(a_end, b_end)).

      if (std::min(a_end, b_end) == b_begin) // intersection interval has zero size
         return false;

      return true;
   }

   /// Refuses `arg` if it overlaps one of `rest` and either of the two is writable.
   template <typename Arg, typename... Rest>
   void assert_no_writable_overlap_with(const Arg& arg, const Rest&... rest) {
      if constexpr (detail::is_buffer_v<Arg>) {
         const auto check = [&arg]<typename Other>(const Other& other) {
            if constexpr (detail::is_buffer_v<Other> &&
                          (detail::is_writable_buffer<Arg>::value || detail::is_writable_buffer<Other>::value))
               SYS_ASSERT(!is_aliasing(detail::to_span(arg), detail::to_span(other)), wasm_exception,
                          "pointers not allowed to alias");
         };
         (check(rest), ...);
      }
   }

   inline void assert_no_writable_overlap() {}

   /// Refuses a call where a writable buffer overlaps any other buffer argument. Read-only buffers may overlap each
   /// other, and arguments that are not buffers are ignored. core_precondition applies it to contracts run as WASM, and
   /// the native exports (libraries/testing/native_intrinsic_exports.cpp) to contracts run natively.
   template <typename Arg, typename... Rest>
   void assert_no_writable_overlap(const Arg& arg, const Rest&... rest) {
      assert_no_writable_overlap_with(arg, rest...);
      assert_no_writable_overlap(rest...);
   }

   SYS_VM_PRECONDITION(privileged_check,
         SYS_VM_INVOKE_ONCE([&](auto&&...) {
            SYS_ASSERT(ctx.get_host().get_context().is_privileged(), unaccessible_api,
                       "{} does not have permission to call this API", ctx.get_host().get_context().get_receiver());
         }));

   /// Checks every argument type against the whitelist, and the buffers for overlap.
   SYS_VM_PRECONDITION(core_precondition,
         static_assert((is_whitelisted_type_v<std::decay_t<decltype(args)>> && ...), "whitelisted type violation");
         assert_no_writable_overlap(args...));

}}} // ns sysio::chain::webassembly
