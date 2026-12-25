#pragma once

#include <sysio/vm/stack_switch.hpp>

#include <cstddef>

namespace sysio { namespace chain { namespace sysvmoc {

extern "C" void sysvmoc_switch_stack(void* stack, void(*fn)(void*), void* data);

// Allows wasm code to run with a stack sized for the configurable max_call_depth and the largest frame of the module.
// It is assumed that the size rarely grows.
struct execution_stack {
   /// Native stack per call beyond the frame size LLVM reports, which includes the arguments of the calls the frame
   /// makes: the return address and alignment padding.
   static constexpr std::size_t frame_overhead_bytes = 64;
   /// Least number of inaccessible bytes below a mapped stack; it is at least one frame of the module.
   static constexpr std::size_t min_guard_bytes = 16*1024;
   /// Bytes of wasm frames the caller's stack is assumed to hold; more run on a mapped stack.
   static constexpr std::size_t caller_stack_frames_bytes = 4*1024*1024;
   /// Bytes a mapped stack keeps beyond its wasm frames, for the host functions they call.
   static constexpr std::size_t host_functions_bytes = 4*1024*1024;

   void * stack_top = nullptr;
   std::size_t stack_size = 0;
   /// Bytes of wasm frames the current stack holds.
   std::size_t frames_bytes_limit = caller_stack_frames_bytes;
   /// Inaccessible bytes below the mapped stack; none is mapped when 0.
   std::size_t guard_size = 0;

   execution_stack() = default;
   execution_stack(const execution_stack&) = delete;
   execution_stack& operator=(const execution_stack&) = delete;

   /// Ensures the stack holds `max_call_depth` frames of `max_frame_bytes`. A mapped stack reserves address space;
   /// memory is committed only as calls reach it.
   /// @return false when this node cannot map such a stack or protect its guard; the current stack is kept
   bool reserve(std::size_t max_call_depth, std::size_t max_frame_bytes);
   void reset();

   /// Run `f` on the execution stack, or on the caller's stack when none is mapped.
   /// `f` must return normally: the stack switch carries no unwind information, so an exception cannot cross it.
   /// A `siglongjmp` out of `f` must target a `sigsetjmp` called inside `f`, never one on the caller's stack.
   /// In AddressSanitizer builds the switch is announced to ASan (see sysio::vm::call_on_switched_stack).
   template<typename F>
   void run(F&& f) {
      if (stack_top) {
         sysio::vm::call_on_switched_stack(static_cast<char*>(stack_top) - stack_size, stack_size, f,
                                           [this](sysio::vm::stack_switch_entry entry, void* data) {
                                              sysvmoc_switch_stack(stack_top, entry, data);
                                           });
      } else {
         f();
      }
   }

   ~execution_stack() {
      reset();
   }
};

}}}
