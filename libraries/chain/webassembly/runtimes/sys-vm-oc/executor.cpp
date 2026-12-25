#include <sysio/chain/webassembly/sys-vm-oc/executor.hpp>
#include <sysio/chain/webassembly/sys-vm-oc/chained_signal_handler.hpp>
#include <sysio/chain/webassembly/sys-vm-oc/code_cache.hpp>
#include <sysio/chain/webassembly/sys-vm-oc/memory.hpp>
#include <sysio/chain/webassembly/sys-vm-oc/thread_exec_mem.hpp>
#include <sysio/chain/webassembly/sys-vm-oc/intrinsic_mapping.hpp>
#include <sysio/chain/webassembly/sys-vm-oc/intrinsic.hpp>
#include <sysio/chain/webassembly/sys-vm-oc/sys-vm-oc.h>
#include <sysio/chain/webassembly/sys-vm-oc.hpp>
#include <sysio/chain/webassembly/common.hpp>
#include <sysio/chain/wasm_sysio_constraints.hpp>
#include <sysio/chain/apply_context.hpp>
#include <sysio/chain/transaction_context.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/types.hpp>
#include <sysio/chain/global_property_object.hpp>

#include <fc/scoped_exit.hpp>

#include <boost/hana/equal.hpp>

#include <algorithm>
#include <limits>
#include <optional>

#include "IR/Types.h"

#include <asm/prctl.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/mman.h>

#if defined(__has_feature)
#if __has_feature(shadow_call_stack)
#error SYS VM OC is not compatible with Clang ShadowCallStack
#endif
#endif

extern "C" int arch_prctl(int code, unsigned long* addr);

namespace sysio::chain::sysvmoc {

static constexpr auto signal_sentinel = 0x4D56534F45534559ul;

static chained_signal_handler chained_handler;
static void segv_handler(int sig, siginfo_t* info, void* ctx)  {
   control_block* cb_in_main_segment;

   //a 0 GS value is an indicator an executor hasn't been active on this thread recently
   uint64_t current_gs = sys_vm_oc_getgs();
   if(sys_vm_oc_getgs() == 0)
      goto notus;

   cb_in_main_segment = reinterpret_cast<control_block*>(current_gs - memory::cb_offset);

   //as a double check that the control block pointer is what we expect, look for the magic
   if(cb_in_main_segment->magic != signal_sentinel)
      goto notus;

   //was wasm running? If not, this SEGV was not due to us
   if(cb_in_main_segment->is_running == false)
      goto notus;

   //was the segfault within code?
   if((uintptr_t)info->si_addr >= cb_in_main_segment->execution_thread_code_start &&
      (uintptr_t)info->si_addr < cb_in_main_segment->execution_thread_code_start+cb_in_main_segment->execution_thread_code_length)
         siglongjmp(*cb_in_main_segment->jmp, SYSVMOC_EXIT_CHECKTIME_FAIL);

   //was the segfault within data?
   if((uintptr_t)info->si_addr >= cb_in_main_segment->execution_thread_memory_start &&
      (uintptr_t)info->si_addr < cb_in_main_segment->execution_thread_memory_start+cb_in_main_segment->execution_thread_memory_length)
         siglongjmp(*cb_in_main_segment->jmp, SYSVMOC_EXIT_SEGV);

notus:
   if(chained_handler(sig, info, ctx))
      return;
   ::signal(sig, SIG_DFL);
   ::raise(sig);
   __builtin_unreachable();
}

static intrinsic grow_memory_intrinsic SYSVMOC_INTRINSIC_INIT_PRIORITY("sysvmoc_internal.grow_memory", IR::FunctionType::get(IR::ResultType::i32,{IR::ValueType::i32,IR::ValueType::i32}),
  (void*)&sys_vm_oc_grow_memory,
  require_intrinsic_index<find_intrinsic_index("sysvmoc_internal.grow_memory")>::value
);

//This is effectively overriding the sysio_exit intrinsic in wasm_interface
static void sysio_exit(int32_t code) {
   webassembly::sysvmoc::check_host_call_depth();

   int exit_kind = SYSVMOC_EXIT_CLEAN_EXIT;
   try {
      assert_exit_code(code);
   }
   catch(...) {
      *reinterpret_cast<std::exception_ptr*>(sys_vm_oc_get_exception_ptr()) = std::current_exception();
      exit_kind = SYSVMOC_EXIT_EXCEPTION;
   }
   siglongjmp(*sys_vm_oc_get_jmp_buf(), exit_kind);
   __builtin_unreachable();
}
static intrinsic sysio_exit_intrinsic("env.sysio_exit", IR::FunctionType::get(IR::ResultType::none,{IR::ValueType::i32}), (void*)&sysio_exit,
  require_intrinsic_index<find_intrinsic_index("env.sysio_exit")>::value
);

/// Stores a copy of `e` for executor::execute() to rethrow once wasm is left with SYSVMOC_EXIT_EXCEPTION.
template <typename E>
static void store_internal_exception(const E& e) {
   *reinterpret_cast<std::exception_ptr*>(sys_vm_oc_get_exception_ptr()) = std::make_exception_ptr(e);
}

/**
 * Leaves wasm from an intrinsic with an `exception_type` built from the FC_LOG_MESSAGE arguments that follow.
 *
 * siglongjmp runs no destructors. The exception and its log message are temporaries of the first statement, so they
 * are destroyed before the jump. Nothing else with a destructor may be alive in any frame up to the sigsetjmp in
 * executor::execute().
 */
#define SYSVMOC_THROW_INTERNAL_EXCEPTION(exception_type, ...)                       \
   do {                                                                             \
      store_internal_exception(exception_type(FC_LOG_MESSAGE(error, __VA_ARGS__))); \
      siglongjmp(*sys_vm_oc_get_jmp_buf(), SYSVMOC_EXIT_EXCEPTION);                 \
      __builtin_unreachable();                                                      \
   } while (0)

/// Defines and registers the `module.name` trap intrinsic, which leaves wasm and never returns.
#define DEFINE_SYSVMOC_TRAP_INTRINSIC(module,name) \
	[[noreturn]] void name(); \
	static intrinsic name##Function SYSVMOC_INTRINSIC_INIT_PRIORITY(#module "." #name,IR::FunctionType::get(),(void*)&name, \
     require_intrinsic_index<find_intrinsic_index(#module "." #name)>::value \
   ); \
	void name()

DEFINE_SYSVMOC_TRAP_INTRINSIC(sysvmoc_internal,depth_assert) {
   SYSVMOC_THROW_INTERNAL_EXCEPTION(wasm_execution_error, "Exceeded call depth maximum");
}

DEFINE_SYSVMOC_TRAP_INTRINSIC(sysvmoc_internal,div0_or_overflow) {
   SYSVMOC_THROW_INTERNAL_EXCEPTION(wasm_execution_error, "Division by 0 or integer overflow trapped");
}

DEFINE_SYSVMOC_TRAP_INTRINSIC(sysvmoc_internal,indirect_call_mismatch) {
   SYSVMOC_THROW_INTERNAL_EXCEPTION(wasm_execution_error, "Indirect call function type mismatch");
}

DEFINE_SYSVMOC_TRAP_INTRINSIC(sysvmoc_internal,indirect_call_oob) {
   SYSVMOC_THROW_INTERNAL_EXCEPTION(wasm_execution_error, "Indirect call index out of bounds");
}

DEFINE_SYSVMOC_TRAP_INTRINSIC(sysvmoc_internal,unreachable) {
   SYSVMOC_THROW_INTERNAL_EXCEPTION(wasm_execution_error, "Unreachable reached");
}

static void sys_vm_oc_check_memcpy_params(int32_t dest, int32_t src, int32_t length) {
   //this stands in for a call to the memcpy host function, so it uses one level of call depth like that call
   webassembly::sysvmoc::check_host_call_depth();

   //make sure dest & src are zexted when converted from signed 32-bit to signed ptrdiff_t; length should always be small but do it too
   const unsigned udest = dest;
   const unsigned usrc = src;
   const unsigned ulength = length;

   //this must remain the same behavior as the memcpy host function
   if((size_t)(std::abs((ptrdiff_t)udest - (ptrdiff_t)usrc)) >= ulength)
      return;
   SYSVMOC_THROW_INTERNAL_EXCEPTION(overlapping_memory_error, "memcpy can only accept non-aliasing pointers");
}

static intrinsic check_memcpy_params_intrinsic("sysvmoc_internal.check_memcpy_params", IR::FunctionType::get(IR::ResultType::none,{IR::ValueType::i32,IR::ValueType::i32,IR::ValueType::i32}),
  (void*)&sys_vm_oc_check_memcpy_params,
  require_intrinsic_index<find_intrinsic_index("sysvmoc_internal.check_memcpy_params")>::value
);

struct executor_signal_init {
   executor_signal_init() {
      struct sigaction sig_action{}, old_sig_action{};
      sig_action.sa_sigaction = segv_handler;
      sigemptyset(&sig_action.sa_mask);
      sig_action.sa_flags = SA_SIGINFO | SA_NODEFER;
      sigaction(SIGSEGV, &sig_action, &old_sig_action);
      chained_handler = chained_signal_handler(old_sig_action);
   }
};

executor::executor(const code_cache_base& cc) {
   //if we're the first executor created, go setup the signal handling. For now we'll just leave this attached forever
   static executor_signal_init the_executor_signal_init;

   struct stat s;
   FC_ASSERT(fstat(cc.fd(), &s) == 0, "executor failed to get code cache size");
   code_mapping = (uint8_t*)mmap(nullptr, s.st_size, PROT_EXEC|PROT_READ, MAP_SHARED, cc.fd(), 0);
   FC_ASSERT(code_mapping != MAP_FAILED, "failed to map code cache in to executor");
   code_mapping_size = s.st_size;
   mapping_is_executable = true;
}

void executor::execute(const code_descriptor& code, memory& mem, apply_context& context) {
   if(mapping_is_executable == false) {
      mprotect(code_mapping, code_mapping_size, PROT_EXEC|PROT_READ);
      mapping_is_executable = true;
   }

   const wasm_config& config = context.control.get_global_properties().wasm_configuration;
   const uint64_t max_call_depth = config.max_call_depth;
   // Clamped like sys-vm clamps it.
   const uint64_t max_pages =
      std::min<uint64_t>(config.max_pages, sysio::chain::wasm_constraints::max_addressable_pages);
   SYS_ASSERT(stack.reserve(max_call_depth, code.max_frame_bytes), wasm_execution_error,
              "failed to map a wasm stack for max_call_depth {}", max_call_depth);
   SYS_ASSERT(code.starting_memory_pages <= (int)max_pages, wasm_execution_error, "Initial memory out of range");
   // Every data segment must end within the initial memory, which a module without memory does not have.
   const uint64_t initial_memory_bytes =
      static_cast<uint64_t>(std::max(code.starting_memory_pages, 0)) * sysio::chain::wasm_constraints::wasm_page_size;
   SYS_ASSERT(code.data_end <= initial_memory_bytes, wasm_execution_error, "data segment out of range");

   //prepare initial memory, mutable globals, and table data
   if(code.starting_memory_pages > 0 ) {
      uint64_t initial_page_offset = std::min(static_cast<std::size_t>(code.starting_memory_pages), mem.size_of_memory_slice_mapping()/memory::stride - 1);
      if(initial_page_offset < static_cast<uint64_t>(code.starting_memory_pages)) {
         mprotect(mem.full_page_memory_base() + initial_page_offset * sysio::chain::wasm_constraints::wasm_page_size,
                  (code.starting_memory_pages - initial_page_offset) * sysio::chain::wasm_constraints::wasm_page_size, PROT_READ | PROT_WRITE);
      }
      sys_vm_oc_setgs((uint64_t)mem.zero_page_memory_base()+initial_page_offset*memory::stride);
      memset(mem.full_page_memory_base(), 0,
             static_cast<size_t>(code.starting_memory_pages) * sysio::chain::wasm_constraints::wasm_page_size);
   }
   else
      sys_vm_oc_setgs((uint64_t)mem.zero_page_memory_base());

   void* globals;
   if(code.initdata_prologue_size > memory::max_prologue_size) {
      globals_buffer.resize(code.initdata_prologue_size);
      memcpy(globals_buffer.data(), code_mapping + code.initdata_begin, code.initdata_prologue_size);
      memcpy(mem.full_page_memory_base() - memory::max_prologue_size,
             code_mapping + code.initdata_begin + code.initdata_prologue_size - memory::max_prologue_size,
             code.initdata_size - code.initdata_prologue_size + memory::max_prologue_size);
      globals = globals_buffer.data() + globals_buffer.size();
   } else {
      memcpy(mem.full_page_memory_base() - code.initdata_prologue_size, code_mapping + code.initdata_begin, code.initdata_size);
      globals = mem.full_page_memory_base();
   }

   control_block* const cb = mem.get_control_block();
   cb->magic = signal_sentinel;
   cb->execution_thread_code_start = (uintptr_t)code_mapping;
   cb->execution_thread_code_length = code_mapping_size;
   cb->execution_thread_memory_start = (uintptr_t)mem.start_of_memory_slices();
   cb->execution_thread_memory_length = mem.size_of_memory_slice_mapping();
   cb->ctx = &context;
   executors_exception_ptr = nullptr;
   cb->eptr = &executors_exception_ptr;
   // The counter is 32 bits wide: the largest limit saturates it, one call short.
   cb->current_call_depth_remaining = static_cast<unsigned>(
      std::min<uint64_t>(max_call_depth + 1, std::numeric_limits<unsigned>::max()));
   cb->current_linear_memory_pages = code.starting_memory_pages;
   cb->max_linear_memory_pages = max_pages;
   cb->first_invalid_memory_address =
      static_cast<int64_t>(code.starting_memory_pages) * sysio::chain::wasm_constraints::wasm_page_size;
   cb->full_linear_memory_start = (char*)mem.full_page_memory_base();
   cb->jmp = &executors_sigjmp_buf;
   cb->bounce_buffers = &executors_bounce_buffers;
   cb->running_code_base = (uintptr_t)(code_mapping + code.code_begin);
   cb->is_running = true;
   cb->globals = globals;

   context.trx_context.transaction_timer.set_expiration_callback([](void* user) {
      executor* self = (executor*)user;
      syscall(SYS_mprotect, self->code_mapping, self->code_mapping_size, PROT_NONE);
      self->mapping_is_executable = false;
   }, this);

   auto cleanup = fc::make_scoped_exit([cb, &tt=context.trx_context.transaction_timer, &mem=mem](){
      cb->is_running = false;
      cb->bounce_buffers->clear();
      tt.set_expiration_callback(nullptr, nullptr);

      int64_t base_pages = mem.size_of_memory_slice_mapping()/memory::stride - 1;
      if(cb->current_linear_memory_pages > base_pages) {
         mprotect(mem.full_page_memory_base() + base_pages * sysio::chain::wasm_constraints::wasm_page_size,
                  (cb->current_linear_memory_pages - base_pages) * sysio::chain::wasm_constraints::wasm_page_size, PROT_NONE);
      }
   });

   context.trx_context.checktime(); //catch any expiration that might have occurred before setting up callback

   void(*apply_func)(uint64_t, uint64_t, uint64_t) = (void(*)(uint64_t, uint64_t, uint64_t))(cb->running_code_base + code.apply_offset);

   // Empty when wasm returns normally.
   std::optional<sysvmoc_exitcode> early_exit;
   // sigsetjmp is called on the execution stack, so every siglongjmp out of wasm lands in a live frame higher on
   // that same stack. glibc's fortified longjmp aborts on a jump down to another stack.
   stack.run([&]{
      switch(sigsetjmp(*cb->jmp, 0)) {
         case 0:
            std::visit(overloaded {
               [&](const no_offset&) {},
               [&](const intrinsic_ordinal& i) {
                  void(*start_func)() = (void(*)())(*(uintptr_t*)((uintptr_t)mem.zero_page_memory_base() - memory::first_intrinsic_offset - i.ordinal*8));
                  start_func();
               },
               [&](const code_offset& offs) {
                  void(*start_func)() = (void(*)())(cb->running_code_base + offs.offset);
                  start_func();
               }
            }, code.start);
            apply_func(context.get_receiver().to_uint64_t(), context.get_action().account.to_uint64_t(), context.get_action().name.to_uint64_t());
            break;
         case SYSVMOC_EXIT_CLEAN_EXIT:
            early_exit = SYSVMOC_EXIT_CLEAN_EXIT;
            break;
         case SYSVMOC_EXIT_CHECKTIME_FAIL:
            early_exit = SYSVMOC_EXIT_CHECKTIME_FAIL;
            break;
         case SYSVMOC_EXIT_SEGV:
            early_exit = SYSVMOC_EXIT_SEGV;
            break;
         case SYSVMOC_EXIT_EXCEPTION:
            early_exit = SYSVMOC_EXIT_EXCEPTION;
            break;
      }
   });

   // Reported from the caller's stack: nothing may unwind through execution_stack::run.
   if(early_exit) {
      switch(*early_exit) {
         case SYSVMOC_EXIT_CLEAN_EXIT: //clean sysio_exit
            break;
         case SYSVMOC_EXIT_CHECKTIME_FAIL:
            context.trx_context.checktime();
            break;
         case SYSVMOC_EXIT_SEGV:
            SYS_ASSERT(false, wasm_execution_error, "access violation");
            break;
         case SYSVMOC_EXIT_EXCEPTION:
            std::rethrow_exception(*cb->eptr);
            break;
      }
   }
}

bool executor::reserve_stack(const code_descriptor& code, uint64_t max_call_depth) {
   return stack.reserve(max_call_depth, code.max_frame_bytes);
}

executor::~executor() {
   sys_vm_oc_setgs(0);
   munmap(code_mapping, code_mapping_size);
}

thread_local thread_exec_mem::ro_thread_exec_mem thread_exec_mem::ro_thread_state{};

} // namespace sysio::chain::sysvmoc
