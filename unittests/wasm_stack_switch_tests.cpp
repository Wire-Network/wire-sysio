#include <sysio/chain/webassembly/sys-vm-oc/stack.hpp>
#include <sysio/vm/allocator.hpp>
#include <sysio/vm/config.hpp>

#include <boost/test/unit_test.hpp>

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <limits>

#include <sys/mman.h>
#include <unistd.h>

#if SYS_VM_HAS_ADDRESS_SANITIZER
#   include <sanitizer/asan_interface.h>
#endif

namespace {

/// Calls and the frame size of each that take more stack than execution_stack leaves to the caller's, so it maps one.
constexpr std::size_t mapped_call_depth  = 1024;
constexpr std::size_t mapped_frame_bytes = 16 * 1024;
/// More than stack_allocator leaves to the caller's stack, so it maps a stack of its own.
constexpr std::size_t mapped_stack_bytes = 2 * sysio::vm::stack_allocator::host_stack_size;
/// Bytes of its own frame the probe poisons; a multiple of ASan's 8-byte shadow granularity.
constexpr std::size_t probe_bytes = 64;

/// What probe() saw on the stack it ran on.
struct probe_result {
   std::uintptr_t frame         = 0;     ///< An address in the probe's frame, taken while the frame was live.
   bool           asan_poisoned = false; ///< In ASan builds: whether poisoning that frame took effect.
   bool           asan_cleared  = false; ///< In ASan builds: whether a no-return call then cleared the poison.
};

/// Poisons part of its own frame, as the redzones of the frames a siglongjmp jumps over are, then makes the call
/// AddressSanitizer makes before every siglongjmp and throw. ASan clears the stack it is on from the stack pointer up,
/// but only when it knows which stack that is: on a stack it was not told about it skips the cleanup ("ASan is ignoring
/// requested __asan_handle_no_return") and the poison stays.
///
/// Not instrumented, so `frame_bytes` is on the real stack: ASan's stack-use-after-return detection would otherwise
/// place it on a heap-allocated fake stack, which no stack cleanup touches. Whether the poisoning took effect is
/// recorded too: with ASan's `allow_user_poisoning=0` it does nothing, and the cleanup check would pass vacuously.
[[gnu::noinline, gnu::no_sanitize_address]] probe_result probe() {
   alignas(16) char frame_bytes[probe_bytes];
   probe_result     result{reinterpret_cast<std::uintptr_t>(frame_bytes)};
#if SYS_VM_HAS_ADDRESS_SANITIZER
   __asan_poison_memory_region(frame_bytes, sizeof(frame_bytes));
   result.asan_poisoned = __asan_region_is_poisoned(frame_bytes, sizeof(frame_bytes)) != nullptr;
   __asan_handle_no_return();
   result.asan_cleared = __asan_region_is_poisoned(frame_bytes, sizeof(frame_bytes)) == nullptr;
   __asan_unpoison_memory_region(frame_bytes, sizeof(frame_bytes));
#endif
   return result;
}

/// Whether `address` lies in the `size` bytes below `top`.
bool on_stack(std::uintptr_t address, const void* top, std::size_t size) {
   const auto top_address = reinterpret_cast<std::uintptr_t>(top);
   return address < top_address && address >= top_address - size;
}

} // namespace

BOOST_AUTO_TEST_SUITE(wasm_stack_switch_tests)

// The probe on the thread's own stack, where ASan always knows the bounds: a failure below is the stack switch's.
BOOST_AUTO_TEST_CASE(thread_stack) {
   const probe_result result = probe();
   BOOST_CHECK(result.frame != 0);
#if SYS_VM_HAS_ADDRESS_SANITIZER
   BOOST_REQUIRE(result.asan_poisoned);
   BOOST_CHECK(result.asan_cleared);
#endif
}

// sys-vm-jit runs generated code on the stack stack_allocator maps when a module's worst case outgrows the caller's.
BOOST_AUTO_TEST_CASE(sys_vm_jit_stack_allocator) {
#if SYS_VM_TARGET_X86_64 || SYS_VM_HAS_AARCH64_JIT_BACKEND
   sysio::vm::stack_allocator stack(mapped_stack_bytes);
   BOOST_REQUIRE(stack.top() != nullptr);
   probe_result result;
   stack.run([&] { result = probe(); });
   BOOST_CHECK(on_stack(result.frame, stack.top(), mapped_stack_bytes));
#if SYS_VM_HAS_ADDRESS_SANITIZER
   BOOST_REQUIRE(result.asan_poisoned);
   BOOST_CHECK(result.asan_cleared);
#endif
#endif
}

// SYS VM OC runs wasm on the stack execution_stack maps once max_call_depth frames outgrow the caller's stack.
BOOST_AUTO_TEST_CASE(sys_vm_oc_execution_stack) {
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
   sysio::chain::sysvmoc::execution_stack stack;
   BOOST_REQUIRE(stack.reserve(mapped_call_depth, mapped_frame_bytes));
   BOOST_REQUIRE(stack.stack_top != nullptr);
   probe_result result;
   stack.run([&] { result = probe(); });
   BOOST_CHECK(on_stack(result.frame, stack.stack_top, stack.stack_size));
#if SYS_VM_HAS_ADDRESS_SANITIZER
   BOOST_REQUIRE(result.asan_poisoned);
   BOOST_CHECK(result.asan_cleared);
#endif
#endif
}

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
// The guard below a mapped stack is at least one frame, and a stack that cannot be mapped leaves the current one.
BOOST_AUTO_TEST_CASE(sys_vm_oc_execution_stack_guard) {
   constexpr std::size_t large_frame_bytes = 1024 * 1024;
   sysio::chain::sysvmoc::execution_stack stack;
   BOOST_REQUIRE(stack.reserve(mapped_call_depth, mapped_frame_bytes));
   BOOST_CHECK_GE(stack.guard_size, mapped_frame_bytes);
   BOOST_CHECK_LT(stack.guard_size, large_frame_bytes);

   // Two large frames fit the mapped stack, but one of them does not fit its guard.
   BOOST_REQUIRE(stack.reserve(2, large_frame_bytes));
   BOOST_CHECK_GE(stack.guard_size, large_frame_bytes);

   const void* const mapped_top = stack.stack_top;
   BOOST_CHECK(!stack.reserve(std::numeric_limits<std::size_t>::max(), mapped_frame_bytes));
   BOOST_CHECK(stack.stack_top == mapped_top);
}

#if !SYS_VM_HAS_ADDRESS_SANITIZER
// A stack whose guard cannot be protected is not used. The process is at its limit of memory mappings, where the kernel
// still maps a stack but does not split a guard off it. Not in ASan builds: ASan maps shadow memory for every mmap, and
// aborts when it cannot.
BOOST_AUTO_TEST_CASE(sys_vm_oc_execution_stack_guard_not_protected) {
   std::ifstream max_map_count_file("/proc/sys/vm/max_map_count");
   std::size_t max_map_count = 0;
   max_map_count_file >> max_map_count;
   BOOST_REQUIRE(max_map_count > 0);

   sysio::chain::sysvmoc::execution_stack stack;
   BOOST_REQUIRE(stack.reserve(mapped_call_depth, mapped_frame_bytes));
   const void* const mapped_top   = stack.stack_top;
   const std::size_t mapped_size  = stack.stack_size;
   const std::size_t mapped_guard = stack.guard_size;

   // Every other page of the region becomes a mapping of its own until no mapping can be split any more.
   const std::size_t page_size   = static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
   const std::size_t region_size = (max_map_count + 2) * page_size;
   void* const region = mmap(nullptr, region_size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
   BOOST_REQUIRE(region != MAP_FAILED);
   bool at_limit = false;
   for(std::size_t offset = page_size; !at_limit && offset < region_size; offset += 2 * page_size)
      at_limit = mprotect(static_cast<char*>(region) + offset, page_size, PROT_READ) != 0;
   const bool reserved = stack.reserve(2 * mapped_call_depth, mapped_frame_bytes);
   munmap(region, region_size);

   BOOST_REQUIRE(at_limit);
   BOOST_CHECK(!reserved);
   BOOST_CHECK(stack.stack_top == mapped_top);
   BOOST_CHECK_EQUAL(stack.stack_size, mapped_size);
   BOOST_CHECK_EQUAL(stack.guard_size, mapped_guard);

   BOOST_CHECK(stack.reserve(2 * mapped_call_depth, mapped_frame_bytes));
   BOOST_CHECK_GT(stack.stack_size, mapped_size);
}
#endif
#endif

BOOST_AUTO_TEST_SUITE_END()
