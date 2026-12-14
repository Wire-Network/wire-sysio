#pragma once

#include <sysio/chain/types.hpp>
#include <sysio/chain/webassembly/common.hpp>
#include <sysio/chain/webassembly/sys-vm.hpp>

#include <sysio/vm/backend.hpp>
#include <sysio/vm/host_function.hpp>

#include <algorithm>
#include <cstdint>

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

   /// Whether the two buffers share a byte. An empty buffer shares none.
   template <typename T, typename U>
   inline bool is_aliasing(const T& a, const U& b) {
      const auto a_begin = reinterpret_cast<std::uintptr_t>(a.data());
      const auto b_begin = reinterpret_cast<std::uintptr_t>(b.data());
      return std::max(a_begin, b_begin) < std::min(a_begin + a.size_bytes(), b_begin + b.size_bytes());
   }

   /// Out of line, so that the overlap test inlines into every host call.
   [[noreturn, gnu::cold, gnu::noinline]] inline void throw_aliasing() {
      SYS_THROW(wasm_exception, "pointers not allowed to alias");
   }

   /// Refuses `arg` if it overlaps one of `rest` and either of the two is writable.
   template <typename Arg, typename... Rest>
   void assert_no_writable_overlap_with(const Arg& arg, const Rest&... rest) {
      if constexpr (detail::is_buffer_v<Arg>) {
         const auto check = [&arg]<typename Other>(const Other& other) {
            if constexpr (detail::is_buffer_v<Other> &&
                          (detail::is_writable_buffer<Arg>::value || detail::is_writable_buffer<Other>::value))
               if (is_aliasing(detail::to_span(arg), detail::to_span(other))) [[unlikely]]
                  throw_aliasing();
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

   /// Refuses a contract whose account is not privileged.
   inline void assert_privileged(const apply_context& context) {
      SYS_ASSERT(context.is_privileged(), unaccessible_api, "{} does not have permission to call this API",
                 context.get_receiver());
   }

   SYS_VM_PRECONDITION(privileged_check,
         SYS_VM_INVOKE_ONCE([&](auto&&...) { assert_privileged(ctx.get_host().get_context()); }));

   /// Checks every argument type against the whitelist, and the buffers for overlap.
   SYS_VM_PRECONDITION(core_precondition,
         static_assert((is_whitelisted_type_v<std::decay_t<decltype(args)>> && ...), "whitelisted type violation");
         assert_no_writable_overlap(args...));

}}} // ns sysio::chain::webassembly
