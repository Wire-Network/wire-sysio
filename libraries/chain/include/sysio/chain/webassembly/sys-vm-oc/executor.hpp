#pragma once

#include <sysio/chain/webassembly/sys-vm-oc/stack.hpp>

#include <stdint.h>
#include <stddef.h>
#include <exception>
#include <setjmp.h>

#include <list>
#include <vector>
#include <cstddef>

namespace sysio { namespace chain {

class apply_context;

namespace sysvmoc {

class code_cache_base;
class memory;
struct code_descriptor;

/**
 * The `sysvmoc_internal.depth_assert` trap intrinsic: leaves wasm with a wasm_execution_error for exceeding the
 * maximum call depth. Host functions call it through webassembly::sysvmoc::check_host_call_depth().
 */
[[noreturn]] void depth_assert();

class executor {
   public:
      executor(const code_cache_base& cc);
      ~executor();

      void execute(const code_descriptor& code, memory& mem, apply_context& context);

      /// Maps the stack `code` needs under `max_call_depth`, as execute() does first.
      /// @return false when this node cannot map it; execute() would then fail before running any wasm
      bool reserve_stack(const code_descriptor& code, uint64_t max_call_depth);

   private:
      uint8_t* code_mapping;
      size_t code_mapping_size;
      bool mapping_is_executable;

      std::exception_ptr executors_exception_ptr;
      sigjmp_buf executors_sigjmp_buf;
      std::list<std::vector<std::byte>> executors_bounce_buffers;
      std::vector<std::byte> globals_buffer;
      execution_stack stack;
};

}}}
