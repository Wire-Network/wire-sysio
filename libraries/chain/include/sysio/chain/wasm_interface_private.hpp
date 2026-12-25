#pragma once

#include <sysio/chain/wasm_interface.hpp>
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
#include <sysio/chain/webassembly/sys-vm-oc.hpp>
#include <sysio/chain/webassembly/sys-vm-oc/thread_exec_mem.hpp>
#else
#define _REGISTER_SYSVMOC_INTRINSIC(CLS, MOD, METHOD, WASM_SIG, NAME, SIG)
#endif
#include <sysio/chain/webassembly/runtime_interface.hpp>
#include <sysio/chain/wasm_sysio_injection.hpp>
#include <sysio/chain/transaction_context.hpp>
#include <sysio/chain/code_object.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/chain/exceptions.hpp>
#include <fc/scoped_exit.hpp>
#include <fc/thread_utils.hpp>

#include "IR/Module.h"
#include "Platform/Platform.h"
#include "WAST/WAST.h"
#include "IR/Validate.h"

#include <sysio/chain/webassembly/sys-vm.hpp>
#include <sysio/vm/allocator.hpp>

#ifdef SYSIO_NATIVE_MODULE_RUNTIME_ENABLED
#include <sysio/chain/webassembly/native-module/native-module.hpp>
#endif

#include <mutex>

using namespace fc;
using namespace sysio::chain::webassembly;
using namespace IR;

using boost::multi_index_container;

namespace sysio { namespace chain {

   namespace sysvmoc { struct config; }

   struct wasm_interface_impl {
      struct wasm_cache_entry {
         digest_type                                          code_hash;
         uint32_t                                             last_block_num_used;
         std::unique_ptr<wasm_instantiated_module_interface>  module;
         uint8_t                                              vm_type = 0;
         uint8_t                                              vm_version = 0;
      };
      struct by_hash;
      struct by_last_block_num;

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
struct sysvmoc_tier {
   // Called from main thread
   sysvmoc_tier(const std::filesystem::path& d, const sysvmoc::config& c, const chainbase::database& db,
                sysvmoc::code_cache_async::compile_complete_callback cb)
      : cc(d, c, db, std::move(cb))
      , exec_mem(cc) {}

   // Called from read-only threads
   void init_thread_local_data() { exec_mem.init_thread_local_data(); }

   sysvmoc::code_cache_async cc;

   // Per-thread executor/memory, always paired with this tier's code cache. Multiple tiers can
   // exist in one process (one per controller, e.g. in a validating tester); an executor's
   // mapping of one tier's cache file must never execute another tier's descriptor offsets.
   sysvmoc::thread_exec_mem exec_mem;
};
#endif

      wasm_interface_impl(wasm_interface::vm_type vm, wasm_interface::vm_oc_enable sysvmoc_tierup, const chainbase::database& d,
                          platform_timer& main_thread_timer, const std::filesystem::path data_dir,
                          const sysvmoc::config& sysvmoc_config, bool profile)
         : db(d)
         , main_thread_timer(main_thread_timer)
         , wasm_runtime_time(vm)
         , sysvmoc_tierup(sysvmoc_tierup)
      {
#ifdef SYSIO_SYS_VM_RUNTIME_ENABLED
         if(vm == wasm_interface::vm_type::sys_vm)
            runtime_interface = std::make_unique<webassembly::sys_vm_runtime::sys_vm_runtime<sysio::vm::interpreter>>();
#endif
#ifdef SYSIO_SYS_VM_JIT_RUNTIME_ENABLED
         if(vm == wasm_interface::vm_type::sys_vm_jit) {
#ifdef __x86_64__
            if(profile) {
               sysio::vm::set_profile_interval_us(200);
               runtime_interface = std::make_unique<webassembly::sys_vm_runtime::sys_vm_profile_runtime>();
            } else
#endif
            {
               runtime_interface = std::make_unique<webassembly::sys_vm_runtime::sys_vm_runtime<sysio::vm::jit>>();
            }
         }
#endif
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
         if(vm == wasm_interface::vm_type::sys_vm_oc)
            runtime_interface = std::make_unique<webassembly::sysvmoc::sysvmoc_runtime>(data_dir, sysvmoc_config, d);
#endif
#ifdef SYSIO_NATIVE_MODULE_RUNTIME_ENABLED
         if(vm == wasm_interface::vm_type::native_module) {
            // Create a sys-vm interpreter as fallback for contracts without native .so
            auto fallback = std::make_unique<webassembly::sys_vm_runtime::sys_vm_runtime<sysio::vm::interpreter>>();
            runtime_interface = std::make_unique<webassembly::native_module::native_runtime>(std::move(fallback));
         }
#endif
         if(!runtime_interface)
            SYS_THROW(wasm_exception, "{} wasm runtime not supported on this platform and/or configuration", vm);

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
         if(sysvmoc_tierup != wasm_interface::vm_oc_enable::oc_none) {
            SYS_ASSERT(vm != wasm_interface::vm_type::sys_vm_oc, wasm_exception, "You can't use SYS VM OC as the base runtime when tier up is activated");
            sysvmoc = std::make_unique<sysvmoc_tier>(data_dir, sysvmoc_config, d, [this](boost::asio::io_context& ctx, const digest_type& code_id, fc::time_point queued_time) {
               async_compile_complete(ctx, code_id, queued_time);
            });
         }
#endif
      }

      ~wasm_interface_impl() = default;

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
      // called from async thread
      void async_compile_complete(boost::asio::io_context& ctx, const digest_type& code_id, fc::time_point queued_time) {
         if (executing_code_hash.load() == code_id) { // is action still executing?
            auto elapsed = fc::time_point::now() - queued_time;
            auto expire_in = std::max(fc::microseconds(0), fc::milliseconds(500) - elapsed);
            std::shared_ptr<boost::asio::steady_timer> timer = std::make_shared<boost::asio::steady_timer>(ctx);
            timer->expires_after(std::chrono::microseconds(expire_in.count()));
            timer->async_wait([timer, this, code_id](const boost::system::error_code& ec) {
               if (ec)
                  return;
               if (executing_code_hash.load() == code_id) {
                  ilog("SYS VM OC tier up interrupting {}", code_id);
                  sys_vm_oc_compile_interrupt = true;
                  main_thread_timer.interrupt_timer();
               }
            });
         }
      }
#endif

      void apply( const digest_type& code_hash, const uint8_t& vm_type, const uint8_t& vm_version, apply_context& context ) {
         // A compile interrupt can land on an action after the one it was meant for; either way it is spent when the
         // action it landed on ends.
         auto clear_interrupt = fc::make_scoped_exit([this]() { sys_vm_oc_compile_interrupt = false; });
         bool attempt_tierup = false;
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
         attempt_tierup = sysvmoc && (sysvmoc_tierup == wasm_interface::vm_oc_enable::oc_all || context.should_use_sys_vm_oc());
         if (attempt_tierup) {
            const chain::sysvmoc::code_descriptor* cd = nullptr;
            chain::sysvmoc::code_cache_base::get_cd_failure failure = chain::sysvmoc::code_cache_base::get_cd_failure::temporary;
            try {
               // Ideally all validator nodes would switch to using oc before block producer nodes so that validators
               // are never overwhelmed. Compile whitelisted account contracts first on non-produced blocks. This makes
               // it more likely that validators will switch to the oc compiled contract before the block producer runs
               // an action for the contract with oc.
               chain::sysvmoc::code_cache_async::mode m;
               m.whitelisted = context.is_sys_vm_oc_whitelisted();
               m.high_priority = m.whitelisted && context.is_applying_block();
               m.write_window = context.control.is_write_window();
               cd = sysvmoc->cc.get_descriptor_for_code(m, context.get_receiver(), code_hash, vm_version, failure);
            } catch (...) {
               // swallow errors here, if SYS VM OC has gone in to the weeds we shouldn't bail: continue to try and run baseline
               // In the future, consider moving bits of SYs VM that can fire exceptions and such out of this call path
               static bool once_is_enough;
               if (!once_is_enough)
                  elog("SYS VM OC has encountered an unexpected failure");
               once_is_enough = true;
            }
            if (cd) {
               // A stack this node cannot map runs the action on the base runtime instead, as none of it has run yet.
               const uint32_t max_call_depth =
                  context.control.get_global_properties().wasm_configuration.max_call_depth;
               if (sysvmoc->exec_mem.get_executor().reserve_stack(*cd, max_call_depth)) {
                  if (!context.is_applying_block()) // read_only_trx_test.py looks for this log statement
                     tlog("{} speculatively executing {} with sys vm oc", context.get_receiver(), code_hash);
                  sysvmoc->exec_mem.get_executor().execute(*cd, sysvmoc->exec_mem.get_memory(), context);
                  return;
               }
               dlog("SYS VM OC cannot map a stack for code {} under max_call_depth {}; running {} on the base runtime",
                    code_hash, max_call_depth, context.get_receiver());
            }
         }
#endif
         // Do not allow oc interrupt if no undo as the transaction needs to be undone to restart it.
         // Do not allow oc interrupt if implicit or scheduled. There are two implicit trxs: onblock and onerror.
         //   The onerror trx of deferred trxs is implicit. Interrupt needs to be disabled for deferred trxs because
         //   they capture all exceptions, explicitly handle undo stack, and directly call trx_context.execute_action.
         //   Not allowing interrupt for onblock seems rather harmless, so instead of distinguishing between onerror and
         //   onblock, just disallow for all implicit.
         // Do not allow oc interrupt once the transaction has been restarted for one: it is not restarted again.
         const bool allow_oc_interrupt = attempt_tierup && context.is_applying_block() &&
                                         context.trx_context.has_undo() &&
                                         !context.trx_context.is_implicit() &&
                                         !context.trx_context.has_restarted_for_oc() &&
                                         !context.control.is_replaying();
         auto ex = fc::make_scoped_exit([&]() {
            if (allow_oc_interrupt)
               executing_code_hash.store({}); // indicate no longer executing
         });
         if (allow_oc_interrupt)
            executing_code_hash.store(code_hash);
         try {
            get_instantiated_module(code_hash, vm_type, vm_version, context.trx_context)->apply(context);
         } catch (const interrupt_exception& e) {
            if (allow_oc_interrupt && sys_vm_oc_compile_interrupt && main_thread_timer.timer_state() == platform_timer::state_t::interrupted) {
               ++sys_vm_oc_compile_interrupt_count;
               dlog("SYS VM OC compile complete interrupt of {} <= {}::{} code {}, interrupt #{}",
                    context.get_receiver(), context.get_action().account,
                    context.get_action().name, code_hash, sys_vm_oc_compile_interrupt_count);
               SYS_THROW(interrupt_oc_exception, "SYS VM OC compile complete interrupt of {} <= {}::{} code {}, interrupt #{}",
                         context.get_receiver(), context.get_action().account,
                         context.get_action().name, code_hash, sys_vm_oc_compile_interrupt_count);
            }
            throw;
         }
      }

      // used for testing
      uint64_t get_sys_vm_oc_compile_interrupt_count() const { return sys_vm_oc_compile_interrupt_count; }

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
      // used for testing
      bool is_sys_vm_oc_tierup_compiled(const digest_type& code_hash) const {
         return sysvmoc && sysvmoc->cc.is_cached(code_hash);
      }
#endif

      bool is_code_cached(const digest_type& code_hash, const uint8_t& vm_type, const uint8_t& vm_version) const {
         // This method is only called from tests; performance is not critical.
         // No need for an additional check if we should lock or not.
         std::lock_guard g(instantiation_cache_mutex);
         wasm_cache_index::iterator it = wasm_instantiation_cache.find( boost::make_tuple(code_hash, vm_type, vm_version) );
         return it != wasm_instantiation_cache.end();
      }

      void code_block_num_last_used(const digest_type& code_hash, uint8_t vm_type, uint8_t vm_version,
                                    block_num_type first_used_block_num, block_num_type block_num_last_used)
      {
         // The caller of this method apply_sysio_setcode has asserted that
         // the transaction is not read-only, implying we are
         // in write window. Read-only threads are not running.
         // Safe to update the cache without locking.
         wasm_cache_index::iterator it = wasm_instantiation_cache.find(boost::make_tuple(code_hash, vm_type, vm_version));
         if(it != wasm_instantiation_cache.end()) {
            if (first_used_block_num == block_num_last_used) {
               // First used and no longer needed in the same block, erase immediately, do not wait for LIB.
               // Since created and destroyed in the same block, likely will not be needed in a forked block.
               // Prevents many setcodes in the same block using up space in the cache.
               wasm_instantiation_cache.erase(it);
            } else {
               wasm_instantiation_cache.modify(it, [block_num_last_used](wasm_cache_entry& e) {
                  e.last_block_num_used = block_num_last_used;
               });
            }
         }

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
         // see comment above
         if (first_used_block_num == block_num_last_used && sysvmoc)
            sysvmoc->cc.free_code(code_hash, vm_version);
#endif
      }

      // reports each code_hash and vm_version that will be erased to callback
      void current_lib(uint32_t lib) {
         // producer_plugin has asserted irreversible_block signal is called
         // in write window. Read-only threads are not running.
         // Safe to update the cache without locking.
         // Anything last used before or on the LIB can be evicted.
         const auto first_it = wasm_instantiation_cache.get<by_last_block_num>().begin();
         const auto last_it  = wasm_instantiation_cache.get<by_last_block_num>().upper_bound(lib);
#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
         if(sysvmoc) for(auto it = first_it; it != last_it; it++)
            sysvmoc->cc.free_code(it->code_hash, it->vm_version);
#endif
         wasm_instantiation_cache.get<by_last_block_num>().erase(first_it, last_it);
      }

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
      bool is_sys_vm_oc_enabled() const {
         return (sysvmoc || wasm_runtime_time == wasm_interface::vm_type::sys_vm_oc);
      }
#endif

      const std::unique_ptr<wasm_instantiated_module_interface>& get_instantiated_module(
         const digest_type&   code_hash,
         const uint8_t&       vm_type,
         const uint8_t&       vm_version,
         transaction_context& trx_context)
      {
         if (trx_context.control.is_write_window()) {
            // When in write window (either read only threads are not enabled or
            // they are not schedued to run), only main thread is processing
            // transactions. No need to lock.
            return get_or_build_instantiated_module(code_hash, vm_type, vm_version, trx_context);
         } else {
            std::lock_guard g(instantiation_cache_mutex);
            return get_or_build_instantiated_module(code_hash, vm_type, vm_version, trx_context);
         }
      }

      // Locked by the caller if required.
      const std::unique_ptr<wasm_instantiated_module_interface>& get_or_build_instantiated_module(
         const digest_type&   code_hash,
         const uint8_t&       vm_type,
         const uint8_t&       vm_version,
         transaction_context& trx_context )
      {
         wasm_cache_index::iterator it = wasm_instantiation_cache.find( boost::make_tuple(code_hash, vm_type, vm_version) );
         if (it != wasm_instantiation_cache.end()) {
            // An instantiated module's module should never be null.
            assert(it->module);
            return it->module;
         }

         const code_object* codeobject = &db.get<code_object,by_code_hash>(boost::make_tuple(code_hash, vm_type, vm_version));
         it = wasm_instantiation_cache.emplace( wasm_interface_impl::wasm_cache_entry {
            .code_hash = code_hash,
            .last_block_num_used = UINT32_MAX,
            .module = nullptr,
            .vm_type = vm_type,
            .vm_version = vm_version
         } ).first;
         auto timer_pause = fc::make_scoped_exit([&](){
            trx_context.resume_billing_timer();
         });
         trx_context.pause_billing_timer();
         wasm_instantiation_cache.modify(it, [&](auto& c) {
            c.module = runtime_interface->instantiate_module(codeobject->code.data(), codeobject->code.size(), code_hash, vm_type, vm_version);
         });
         return it->module;
      }

      std::unique_ptr<wasm_runtime_interface> runtime_interface;

      typedef boost::multi_index_container<
         wasm_cache_entry,
         indexed_by<
            ordered_unique<tag<by_hash>,
               composite_key< wasm_cache_entry,
                  member<wasm_cache_entry, digest_type, &wasm_cache_entry::code_hash>,
                  member<wasm_cache_entry, uint8_t,     &wasm_cache_entry::vm_type>,
                  member<wasm_cache_entry, uint8_t,     &wasm_cache_entry::vm_version>
               >
            >,
            ordered_non_unique<tag<by_last_block_num>, member<wasm_cache_entry, uint32_t, &wasm_cache_entry::last_block_num_used>>
         >
      > wasm_cache_index;
      mutable std::mutex instantiation_cache_mutex;
      wasm_cache_index wasm_instantiation_cache;

      const chainbase::database& db;
      platform_timer& main_thread_timer;
      const wasm_interface::vm_type wasm_runtime_time;
      const wasm_interface::vm_oc_enable sysvmoc_tierup;
      large_atomic<digest_type> executing_code_hash{};
      std::atomic<bool> sys_vm_oc_compile_interrupt{false};
      uint32_t sys_vm_oc_compile_interrupt_count{0}; // for testing

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
      std::unique_ptr<struct sysvmoc_tier> sysvmoc{nullptr}; // used by all threads
#endif
   };

} } // sysio::chain
