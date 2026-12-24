#pragma once
#include <sysio/chain/wasm_interface.hpp>
#include <fc/time.hpp>
#include <fc/utility.hpp>

namespace sysio::chain::config {

  typedef __uint128_t uint128_t;

  const static auto default_finalizers_dir_name = "finalizers";
  const static auto default_blocks_dir_name     = "blocks";
  const static auto reversible_blocks_dir_name  = "reversible";

  const static auto default_state_dir_name      = "state";
  const static auto fork_db_filename            = "fork_db.dat";
  const static auto safety_filename             = "safety.dat";
  const static auto chain_head_filename         = "chain_head.dat";
  const static auto transaction_dedup_filename  = "transaction_dedup.bin";
  static constexpr auto default_state_size            = 1*1024*1024*1024ll;
  static constexpr auto default_state_guard_size      =    128*1024*1024ll;

  /// Bytes in one MiB, the unit of the `*-mb` options.
  static constexpr uint64_t bytes_per_mebibyte = 1024 * 1024;


  static constexpr auto system_account_name    { "sysio"_n };
  static constexpr auto null_account_name      { "sysio.null"_n };
  static constexpr auto producers_account_name { "sysio.prods"_n };
  static constexpr auto roa_account_name       { "sysio.roa"_n };

  /// The system contract action the implicit transaction at the start of every block runs, and nothing else may.
  static constexpr auto onblock_action_name { "onblock"_n };

  /// True for sysio and every sysio.* account. Callers that grant a system contract more also require it to be
  /// privileged.
  constexpr bool is_system_account( name account ) { return account.prefix() == system_account_name; }

  // Active permission of producers account requires greater than 2/3 of the producers to authorize
  static constexpr auto majority_producers_permission_name { "prod.major"_n }; // greater than 1/2 of producers needed to authorize
  static constexpr auto minority_producers_permission_name { "prod.minor"_n }; // greater than 1/3 of producers needed to authorize0

  static constexpr auto sysio_auth_scope       { "sysio.auth"_n };
  static constexpr auto sysio_all_scope        { "sysio.all"_n };

  static constexpr auto active_name     { "active"_n };
  static constexpr auto owner_name      { "owner"_n };
  static constexpr auto sysio_any_name  { "sysio.any"_n };
  static constexpr auto sysio_code_name { "sysio.code"_n };
  static constexpr auto sysio_payer_name { "sysio.payer"_n };

  static constexpr int      block_interval_ms = 500;
  static constexpr int      block_interval_us = block_interval_ms*1000;
  static constexpr uint64_t block_timestamp_epoch = 1735689600000ull; // epoch is year 2025.
  /// Clock skew tolerated between nodes. A block timestamped more than this after the local clock is from the future.
  static constexpr fc::microseconds allowed_clock_skew = fc::seconds(15);

  /** Percentages are fixed point with a denominator of 10,000 */
  static constexpr int percent_100 = 10000;
  static constexpr int percent_1   = 100;

  static constexpr uint32_t account_cpu_usage_average_window_ms  = 24*60*60*1000l;
  static constexpr uint32_t account_net_usage_average_window_ms  = 24*60*60*1000l;
  static constexpr uint32_t block_cpu_usage_average_window_ms    = 60*1000l;
  static constexpr uint32_t block_size_average_window_ms         = 60*1000l;
  static constexpr uint32_t maximum_elastic_resource_multiplier  = 1000;

  static constexpr uint32_t   rate_limiting_precision        = 1000*1000;

  static constexpr uint32_t   default_max_block_net_usage                  = 1024 * 1024; /// at 500ms blocks and 200byte trx, this enables ~10,000 TPS burst
  static constexpr uint32_t   default_target_block_net_usage_pct           = 10 * percent_1; /// we target 1000 TPS
  static constexpr uint32_t   default_max_transaction_net_usage            = default_max_block_net_usage / 2;
  static constexpr uint32_t   default_net_usage_leeway                     = 500; // bytes of NET leeway for transactions
  static constexpr uint32_t   transaction_id_net_usage                     = 32; // 32 bytes for the size of a transaction id

  static constexpr uint32_t   default_max_block_cpu_usage                  = 200'000; /// max block cpu usage in microseconds
  static constexpr uint32_t   default_target_block_cpu_usage_pct           = 10 * percent_1;
  static constexpr uint32_t   default_max_transaction_cpu_usage            = 3*default_max_block_cpu_usage/4; /// max trx cpu usage in microseconds
  static constexpr uint32_t   default_min_transaction_cpu_usage            = 100; /// min trx cpu usage in microseconds (10000 TPS equiv)
  static constexpr uint32_t   default_subjective_cpu_leeway_us             = 31000; /// default subjective cpu leeway in microseconds
  static constexpr uint32_t   default_subjective_cpu_us                    = 300000; /// default subjective cpu given to each account
  /// Genesis value of chain_config::notify_cpu_stipend, in microseconds
  static constexpr uint32_t   default_notify_cpu_stipend                   = 100;
  /// Genesis value of chain_config::max_transaction_inline_bytes
  static constexpr uint32_t   default_max_transaction_inline_bytes         = 2 * 1024 * 1024;
  /// Least chain_config::max_transaction_inline_bytes that validate() accepts: a setparams sent inline still fits
  static constexpr uint32_t   min_max_transaction_inline_bytes             = 10 * 1024;
  /// Billable NET of a minimal sysio.token::transfer: 98 bytes of transaction overhead with one K1 signature, plus the
  /// 77-byte action with one authorization and a 10-character memo.
  static constexpr uint32_t   minimal_transfer_net_usage                   = 175;
  /// Default subjective NET given to each account: as many minimal transfers as the default subjective CPU covers at
  /// the minimum transaction CPU (300 ms / 100 us = 3,000 transfers, 525,000 bytes).
  static constexpr uint32_t   default_subjective_net_bytes                 =
     default_subjective_cpu_us / default_min_transaction_cpu_usage * minimal_transfer_net_usage;

  static constexpr uint32_t   default_max_trx_lifetime                     = 60*60; // 1 hour
  static constexpr uint32_t   default_max_inline_action_size               = 512 * 1024;   // 512 KiB
  static constexpr uint16_t   default_max_inline_action_depth              = 4;
  static constexpr uint16_t   default_max_auth_depth                       = 6;
  static constexpr uint32_t   default_sig_cpu_bill_pct                     = 50 * percent_1; // billable percentage of signature recovery
  static constexpr uint32_t   default_produce_block_offset_ms              = 450;
  static constexpr uint32_t   default_production_pause_vote_timeout_ms     = 6u*1000u; // 6 seconds
  static constexpr uint16_t   default_controller_thread_pool_size          = 6;
  static constexpr uint16_t   default_vote_thread_pool_size                = 4;
  static constexpr uint32_t   default_max_action_return_value_size         = 1024;
  static constexpr uint32_t   default_max_reversible_blocks                = 3600u;
  static constexpr uint32_t   default_incoming_trx_max_signatures          = 256u; ///< default most signatures a transaction received over p2p or the API may carry

  static constexpr uint32_t   default_max_transaction_finality_status_success_duration_sec = 180;
  static constexpr uint32_t   default_max_transaction_finality_status_failure_duration_sec = 180;

  static_assert(MAX_SIZE_OF_BYTE_ARRAYS == 20*1024*1024, "Changing MAX_SIZE_OF_BYTE_ARRAYS breaks consensus. Make sure this is expected");

  static constexpr uint32_t default_max_wasm_mutable_global_bytes = 1024;
  static constexpr uint32_t default_max_wasm_table_elements       = 1024;
  static constexpr uint32_t default_max_wasm_section_elements     = 8192;
  static constexpr uint32_t default_max_wasm_linear_memory_init   = 64*1024;
  static constexpr uint32_t default_max_wasm_func_local_bytes     = 8192;
  static constexpr uint32_t default_max_wasm_nested_structures    = 1024;
  static constexpr uint32_t default_max_wasm_symbol_bytes         = 8192;
  static constexpr uint32_t default_max_wasm_module_bytes         = 4*1024*1024; ///< largest module `setcode` accepts
  static constexpr uint32_t default_max_wasm_code_bytes           = 4*1024*1024; ///< largest function body `setcode` accepts
  static constexpr uint32_t default_max_wasm_pages                = 528;
  static constexpr uint32_t default_max_wasm_call_depth           = 251;

  static constexpr uint32_t   min_max_transaction_net_usage  = 10*1024;
  // Lower bound enforced on max_transaction_net_usage by chain_config::validate(). Should be large
  // enough that a corrective setparams transaction always fits, allowing recovery from badly set
  // blockchain parameters without a hard fork (unless net_usage_leeway is set to 0 and so are the
  // net limits of all accounts that can help with resetting blockchain parameters).

  static constexpr uint32_t   fixed_net_overhead_of_packed_trx = 16; // fixed NET overhead per packed_transaction (sigs, extensions, header)

  static constexpr uint32_t   fixed_overhead_shared_vector_ram_bytes = 16; ///< overhead accounts for fixed portion of size of shared_vector field
  static constexpr uint32_t   overhead_per_row_per_index_ram_bytes = 32;    ///< overhead accounts for basic tracking structures in a row per index
  /// RAM billed for one KV row on top of its key and value bytes. A protocol constant, not a measurement: the layout
  /// of kv_object and the choice of storage engine can both change without moving this price. docs/kv-ram-billing.md
  /// shows where it sits against what a row stores. It has to be a multiple of billable_alignment.
  static constexpr uint32_t   kv_row_overhead_ram_bytes          = 112;
  /// RAM billed for one KV secondary index entry on top of its secondary and primary key bytes. A protocol constant
  /// for the same reason as kv_row_overhead_ram_bytes.
  static constexpr uint32_t   kv_index_entry_overhead_ram_bytes  = 112;
  static constexpr uint32_t   setcode_ram_bytes_multiplier       = 10;     ///< multiplier on contract size to account for multiple copies and cached compilation

  static constexpr uint32_t   hashing_checktime_block_size       = 10*1024;  /// call checktime from hashing intrinsic once per this number of bytes

  /// Pairs per Miller loop in bls_pairing; keeps line coefficients within 612 KiB and the extra squarings under 2%.
  static constexpr uint32_t   bls_pairing_batch_size             = 32;

  /// Consensus limit bounding one uninterrupted libsodium Ed25519 verification.
  static constexpr uint32_t   max_ed25519_message_size          = 65'536;

  /// Consensus limit, in bytes, on a signature's variable-size component (`fc::crypto::signature::variable_size()`:
  /// WebAuthn authenticator data plus client data JSON).
  static constexpr uint32_t   max_signature_variable_size       = 16'384;

  /// Consensus limit, in bytes, on each of the base and the modulus that mod_exp accepts.
  static constexpr uint32_t   max_mod_exp_operand_size          = 8'192;

  // KV default limits — on-chain consensus values are in chain_config
  static constexpr uint32_t   default_max_kv_key_size           = 256;       ///< maximum KV primary key size in bytes
  static constexpr uint32_t   default_max_kv_value_size         = 256*1024;  ///< maximum KV value size (256 KiB)
  static constexpr uint32_t   default_max_kv_secondary_key_size = 256;       ///< maximum KV secondary key size in bytes
  // KV absolute upper bounds (governance cannot exceed these)
  static constexpr uint32_t   max_kv_key_size_limit             = 512;       ///< absolute max for primary and secondary key sizes
  static constexpr uint32_t   max_kv_value_size_limit           = 1024*1024; ///< absolute max for value size (1 MiB)
  // Iterator limit is hardcoded (ephemeral per-transaction, bounded by CPU)
  static constexpr uint32_t   max_kv_iterators                  = 1024;

#ifdef SYSIO_SYS_VM_JIT_RUNTIME_ENABLED
  static constexpr auto default_wasm_runtime = sysio::chain::wasm_interface::vm_type::sys_vm_jit;
#else
  const static sysio::chain::wasm_interface::vm_type default_wasm_runtime = sysio::chain::wasm_interface::vm_type::sys_vm;
#endif

  /// Stack a thread that runs contracts needs. sys-vm-oc and sys-vm-jit run wasm on the calling thread's stack until
  /// their bound for it passes 4 MiB, then on a stack they map; the rest is for host functions and the frames below.
  static constexpr std::size_t contract_thread_stack_size = 8*1024*1024;

  /// default deadline for abi serialization methods
  static constexpr uint32_t   default_abi_serializer_max_time_us = 100*1000;

  /**
 *  The number of sequential blocks produced by a single producer
 */
  static constexpr int producer_repetitions = 12;
  static constexpr int max_producers = 125; ///< most producers (proposers) a schedule may hold

  static constexpr size_t maximum_tracked_dpos_confirmations = 1024;     ///<
  static_assert(maximum_tracked_dpos_confirmations >= ((max_producers * 2 / 3) + 1) * producer_repetitions, "Settings never allow for DPOS irreversibility" );

  /**
   * Maximum number of finalizers in the finalizer set
   */
  static constexpr size_t max_finalizers = 64*1024; // largest allowed finalizer policy diff
  static constexpr size_t max_finalizer_description_size = 256;

  /**
 * The number of blocks produced per round is based upon all producers having a chance
 * to produce all of their consecutive blocks.
 */
  //const static int blocks_per_round = producer_count * producer_repetitions;

  static constexpr int irreversible_threshold_percent= 70 * percent_1;

  static constexpr uint64_t billable_alignment = 16;

  template<typename T>
  struct billable_size;

  template<typename T>
  constexpr uint64_t billable_size_v = ((billable_size<T>::value + billable_alignment - 1) / billable_alignment) * billable_alignment;


} // namespace sysio::chain::config

constexpr uint64_t SYS_PERCENT(uint64_t value, uint32_t percentage) {
   return (value * percentage) / sysio::chain::config::percent_100;
}

template<typename Number>
Number SYS_PERCENT_CEIL(Number value, uint32_t percentage) {
   return ((value * percentage) + sysio::chain::config::percent_100 - sysio::chain::config::percent_1)  / sysio::chain::config::percent_100;
}
