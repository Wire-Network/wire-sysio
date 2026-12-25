#include <sysio/chain/webassembly/sys-vm-oc/stack.hpp>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>

using namespace sysio::chain::sysvmoc;

bool execution_stack::reserve(std::size_t max_call_depth, std::size_t max_frame_bytes) {
   const std::size_t page_size = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
   auto round_up_to_page = [page_size](std::size_t bytes, std::size_t& rounded) {
      if(__builtin_add_overflow(bytes, page_size - 1, &rounded))
         return false;
      rounded = rounded / page_size * page_size;
      return true;
   };
   std::size_t frame_bytes = 0;
   std::size_t frames_bytes = 0;
   if(__builtin_add_overflow(max_frame_bytes, frame_overhead_bytes, &frame_bytes) ||
      __builtin_mul_overflow(max_call_depth, frame_bytes, &frames_bytes))
      return false;
   // A mapped stack is kept only while its guard is at least a frame.
   if(frames_bytes <= frames_bytes_limit && (stack_top == nullptr || frame_bytes <= guard_size))
      return true;

   // Whole pages keep the top of the stack aligned as the ABI requires.
   std::size_t new_guard_size = 0;
   std::size_t usable_size = 0;
   std::size_t new_stack_size = 0;
   if(!round_up_to_page(std::max(min_guard_bytes, frame_bytes), new_guard_size) ||
      __builtin_add_overflow(frames_bytes, host_functions_bytes, &usable_size) ||
      !round_up_to_page(usable_size, usable_size) ||
      __builtin_add_overflow(new_guard_size, usable_size, &new_stack_size))
      return false;
   void * ptr = mmap(nullptr, new_stack_size, PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANON|MAP_NORESERVE, 0, 0);
   if(ptr == MAP_FAILED)
      return false;
   if(mprotect(ptr, new_guard_size, PROT_NONE) != 0) {
      munmap(ptr, new_stack_size);
      return false;
   }
   reset();
   stack_top = (char*)ptr + new_stack_size;
   stack_size = new_stack_size;
   frames_bytes_limit = frames_bytes;
   guard_size = new_guard_size;
   return true;
}

void execution_stack::reset() {
   if(stack_top) {
      munmap((char*)stack_top - stack_size, stack_size);
      stack_top = nullptr;
      stack_size = 0;
      frames_bytes_limit = caller_stack_frames_bytes;
      guard_size = 0;
   }
}
