#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <boost/container/flat_set.hpp>
#include <boost/multiprecision/cpp_int.hpp>
#include <fc/nullable.hpp>
#include <fc/time.hpp>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <sysio.system/snapshot_attest_constants.hpp>
#include <sysio/chain/abi_serializer.hpp>
#include <sysio/chain/account_object.hpp>
#include <sysio/chain/application.hpp>
#include <sysio/chain/asset.hpp>
#include <sysio/chain/authority.hpp>
#include <sysio/chain/block.hpp>
#include <sysio/chain/config.hpp>
#include <sysio/chain/controller.hpp>
#include <sysio/chain/database_utils.hpp>
#include <sysio/chain/fixed_bytes.hpp>
#include <sysio/chain/kv_table_objects.hpp>
#include <sysio/chain/plugin_interface.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <sysio/chain/transaction.hpp>
#include <sysio/chain/types.hpp>
#include <sysio/chain_plugin/abi_serializer_cache.hpp>
#include <sysio/chain_plugin/account_query_db.hpp>
#include <sysio/chain_plugin/captured_abis.hpp>
#include <sysio/chain_plugin/get_info_db.hpp>
#include <sysio/chain_plugin/table_read.hpp>
#include <sysio/chain_plugin/tracked_votes.hpp>
#include <sysio/chain_plugin/trx_finality_status_processing.hpp>
#include <sysio/chain_plugin/trx_retry_db.hpp>
#include <sysio/signature_provider_manager_plugin/signature_provider_manager_plugin.hpp>
#include <variant>
#include <vector>

namespace fc { class variant; }

namespace sysio {
   namespace chain { class abi_resolver; }

   using chain::controller;
   using std::unique_ptr;
   using std::pair;
   using namespace appbase;
   using chain::name;
   using chain::uint128_t;
   using chain::public_key_type;
   using chain::transaction;
   using chain::transaction_id_type;
   using boost::container::flat_set;
   using chain::asset;
   using chain::symbol;
   using chain::authority;
   using chain::account_name;
   using chain::action_name;
   using chain::abi_def;
   using chain::abi_serializer;
   using chain::abi_serializer_cache_builder;
   using chain::abi_resolver;
   using chain::packed_transaction;

   enum class throw_on_yield { no, yes };

   /** Outcome of the safety-sensitive snaprecords table scan itself. */
   enum class snapshot_attestation_table_read_status {
      /// The scan succeeded; its rows can be inspected, including an empty result.
      success,
      /// The scan threw, timed out, shut down, or returned an embedded exception.
      failure,
   };

   /** Verification action selected for one snaprecords table-read outcome. */
   enum class snapshot_attestation_table_read_action {
      /// Inspect the successful result and apply record/absence policy.
      inspect_result,
      /// Retry the failed scan on a later irreversible block.
      retry,
      /// Grace expired at the live tip, so apply the normal missing-record trust policy.
      apply_missing_record_policy,
   };

   /** Classify a snaprecords scan without making one transient live-tip failure terminal. */
   constexpr snapshot_attestation_table_read_action classify_snapshot_attestation_table_read(
      snapshot_attestation_table_read_status status,
      bool caught_up,
      bool within_grace) {
      if (status == snapshot_attestation_table_read_status::success) {
         return snapshot_attestation_table_read_action::inspect_result;
      }
      return caught_up && !within_grace
                ? snapshot_attestation_table_read_action::apply_missing_record_policy
                : snapshot_attestation_table_read_action::retry;
   }

   /// Minimum decoder budget for safety-critical snapshot-attestation table reads.
   inline constexpr fc::microseconds snapshot_attestation_minimum_table_read_timeout{
      chain::config::default_abi_serializer_max_time_us};

   /** Keep internal attestation decoding independent from a smaller operator-facing ABI timeout. */
   constexpr fc::microseconds snapshot_attestation_table_read_timeout(
      fc::microseconds configured_timeout) {
      return configured_timeout < snapshot_attestation_minimum_table_read_timeout
                ? snapshot_attestation_minimum_table_read_timeout
                : configured_timeout;
   }

   /// Maximum number of bounded attestation-table reads before the caller fails closed.
   inline constexpr uint32_t snapshot_attestation_table_read_attempts = 3;

   /** Retry transient attestation-table read failures while preserving a terminal empty result. */
   template <typename Read>
   auto retry_snapshot_attestation_table_read(Read&& read) -> decltype(read()) {
      for (uint32_t attempt = 0; attempt < snapshot_attestation_table_read_attempts; ++attempt) {
         auto result = read();
         if (result) {
            return result;
         }
      }
      return {};
   }

   /** Decoded governance values consumed by native snapshot-attestation components. */
   struct snapshot_attestation_config {
      /// Fixed number of distinct provider votes required; zero means unconfigured.
      uint32_t min_providers = 0;
      /// Positive block-height interval between eligible snapshots.
      uint32_t block_spacing = sysiosystem::snapshot_attestation::default_block_spacing;

      /** Return whether governance has enabled snapshot attestation. */
      constexpr bool enabled() const noexcept { return min_providers > 0; }
   };

   /** Return whether a finalized height is inside the capped post-snapshot verification grace. */
   constexpr bool snapshot_attestation_within_grace(uint32_t snapshot_height,
                                                     uint32_t current_height,
                                                     uint32_t block_spacing) noexcept {
      return sysiosystem::snapshot_attestation::is_valid_block_spacing(block_spacing)
             && static_cast<uint64_t>(current_height)
                   < static_cast<uint64_t>(snapshot_height)
                        + sysiosystem::snapshot_attestation::snapshot_attestation_grace_blocks(
                           block_spacing);
   }

   /** Return whether an ABI declares the tables consumed during auto-fetched snapshot bootstrap. */
   bool has_required_snapshot_attestation_schema(const abi_def& abi);

   /** Read the fixed two-uint32 snapconfig KV row directly; absence yields production defaults.
    * Call only during startup or while the caller owns a controller read/write window.
    */
   snapshot_attestation_config read_snapshot_attestation_config(const chain::kv_store& store);

   /** Return whether endpoint metadata identifies the loaded configured-cadence head exactly. */
   bool snapshot_endpoint_block_matches(uint32_t advertised_block_num,
                                        uint32_t loaded_block_num,
                                        uint32_t block_spacing);

   /** Return whether endpoint metadata honors an optional specifically requested block. */
   bool snapshot_endpoint_request_matches(const std::optional<uint32_t>& requested_block_num,
                                          uint32_t advertised_block_num);

   /** Parse one complete decimal URL segment as a uint32 block number. */
   std::optional<uint32_t> parse_snapshot_endpoint_block_num(std::string_view segment);

   /** Return the canonical physical KV table identifier for final snapshot attestations. */
   inline uint16_t snapshot_attestation_table_id() {
      return chain::compute_table_id(
         chain::name{sysiosystem::snapshot_attestation::table_snaprecords}.to_uint64_t());
   }

   /** Return the canonical physical KV table identifier for snapshot attestation configuration. */
   inline uint16_t snapshot_attestation_config_table_id() {
      return chain::compute_table_id(
         chain::name{sysiosystem::snapshot_attestation::table_snapconfig}.to_uint64_t());
   }

   /** Compare both immutable tuple components loaded from a snapshot with an attested record. */
   bool snapshot_attestation_record_matches(
      const chain::block_id_type& loaded_block_id,
      const fc::crypto::blake3& loaded_snapshot_hash,
      const chain::block_id_type& attested_block_id,
      std::string_view attested_snapshot_hash);

   /// Plugins that read get_info in-process. get_info_db refreshes its cache on every irreversible block, and
   /// on every accepted block outside db_read_mode::IRREVERSIBLE, only while one of these is configured;
   /// otherwise get_info() fills the cache lazily and it is not refreshed thereafter. The list lives here
   /// rather than being registered by each consumer at runtime because get_info_db's refresh flag is fixed
   /// when chain_plugin's plugin_initialize constructs it, and appbase runs that before any dependent plugin
   /// initializes.
   inline constexpr auto get_info_consumer_plugins =
      std::to_array<std::string_view>({"sysio::chain_api_plugin", "sysio::alert_monitor_plugin"});

   /// True when any `plugin` option value names a get_info consumer. Substring match, because appbase lets
   /// one option value carry several plugin names; the option is a free-form list, so the match is
   /// deliberately loose and a longer name that contains a consumer's name matches as well.
   inline bool get_info_consumer_configured(const std::vector<std::string>& plugin_option_values) {
      return std::ranges::any_of(plugin_option_values, [](const std::string& value) {
         return std::ranges::any_of(get_info_consumer_plugins, [&value](std::string_view consumer) {
            return value.find(consumer) != std::string::npos;
         });
      });
   }

   /**
    * A resolver from an account to the serializer for its current ABI, null when it has none. Serializers come from
    * shared_abi_serializer_cache(), which builds one on a miss within `abi_serializer_max_time`, cut short at
    * `deadline`. A failed build throws when `yield_throw` is yes and resolves to null otherwise.
    */
   inline auto make_resolver(const controller& control, fc::microseconds abi_serializer_max_time,
                             throw_on_yield yield_throw, fc::time_point deadline = fc::time_point::maximum()) {
      return [&control, abi_serializer_max_time, yield_throw, deadline](const account_name& name)
                -> chain::abi_serializer_ptr {
         if (name.good()) {
            const auto* accnt = control.find_account_metadata( name );
            if( accnt != nullptr ) {
               try {
                  return chain_apis::shared_abi_serializer_cache().get( {accnt->abi.data(), accnt->abi.size()},
                                                                        abi_serializer_max_time, deadline );
               } catch( ... ) {
                  if( yield_throw == throw_on_yield::yes )
                     throw;
               }
            }
         }
         return {};
      };
   }

   template<class T>
   inline abi_resolver get_serializers_cache(const controller& db, const T& obj, const fc::microseconds& max_time) {
      return abi_resolver(abi_serializer_cache_builder(make_resolver(db, max_time, throw_on_yield::no)).add_serializers(obj).get());
   }

namespace chain_apis {
struct empty{};

/// Holds a transaction trace plus the ABIs of the accounts it names, copied (captured_abis::capture) when the trace was
/// produced.  The trace's action data is not eagerly serialized to JSON or to a variant tree -- instead, when the result
/// is emitted on the http thread pool, serializers for the copied ABIs are looked up (captured_abi_serializers) and the
/// trace is emitted directly via `abi_serializer::to_json_stream<transaction_trace>`.  Compared to an `fc::variant
/// processed` field this:
///   - moves the serializer builds + JSON emission off the main / chain thread;
///   - skips the intermediate variant tree allocation per response;
///   - preserves "ABIs at apply time, not fire time" semantics for `trx_retry_db` (the copies are the apply-time
///     snapshot).
/// `max_serialization_time` bounds each action's decode and, from where emission starts, building serializers and
/// decoding all the action data together; action data not decoded by then stays hex.  A trace that fails to decode for
/// any other reason is emitted undecoded.
struct streamed_processed_trace {
   chain::transaction_trace_ptr trace;
   captured_abis                abis;
   fc::microseconds             max_serialization_time;
};

struct linked_action {
   name                account;
   std::optional<name> action;
};

struct permission {
   name                                       perm_name;
   name                                       parent;
   authority                                  required_auth;
   std::optional<std::vector<linked_action>>  linked_actions;
};


// see specializations for uint64_t and double in source file
template<typename Type>
Type convert_to_type(const string& str, const string& desc) {
   try {
      return fc::variant(str).as<Type>();
   } FC_RETHROW_EXCEPTIONS(warn, "Could not convert {} string '{}' to key type.", desc, str )
}

uint64_t convert_to_type(const sysio::name &n, const string &desc);

template<>
uint64_t convert_to_type(const string& str, const string& desc);

template<>
double convert_to_type(const string& str, const string& desc);

class read_write;

class api_base {
public:
   static constexpr uint32_t max_return_items = 1000;
   /// Default of read_only's per-page byte limit for table queries; see read_only::set_max_return_bytes.
   static constexpr uint64_t default_max_return_bytes = 8 * 1024 * 1024;
   static void handle_db_exhaustion();
   static void handle_bad_alloc();

protected:
   struct send_transaction_params_t {
      bool return_failure_trace = true;
      bool retry_trx = false; ///< request transaction retry on validated transaction
      std::optional<uint16_t> retry_trx_num_blocks{}; ///< if retry_trx, report trace at specified blocks from executed or lib if not specified
      chain::transaction_metadata::trx_type trx_type;
      fc::variant transaction;
   };

   template<class API, class Result>
   static void send_transaction_gen(API& api, send_transaction_params_t params, chain::plugin_interface::next_function<Result> next);
};

class read_only : public api_base {
   const controller& db;
   const std::optional<get_info_db>& gidb;
   const std::optional<account_query_db>& aqdb;
   std::optional<tracked_votes>& last_tracked_votes;
   const fc::microseconds abi_serializer_max_time;
   const fc::microseconds http_max_response_time;
   bool  shorten_abi_errors = true;
   uint64_t max_return_bytes = default_max_return_bytes;
   const trx_finality_status_processing* trx_finality_status_proc;
public:
   /// Charges `bytes` against the transport's in-flight budget until the returned token is destroyed.
   using queued_bytes_reserver = std::function<std::shared_ptr<void>(size_t bytes)>;
private:
   /// Charges a block get_block_stream_async holds on the read-only queue; empty charges nothing.
   queued_bytes_reserver reserve_queued_bytes;
   friend class api_base;

   /// Phase-1 result for `get_table_rows` / `get_table_rows_stream`: the raw KV rows
   /// collected from chainbase plus the metadata Phase 2 needs to ABI-decode them.
   /// Kept as a private impl detail; the public interface returns variant- or
   /// stream-emitting closures built around this struct.
   struct table_rows_phase1 {
      chain::abi_def              abi;
      std::string                 tbl_name;
      /// Resolved BE-key decode plan (one shape per declared key field); unset when the
      /// table's key type is unrepresentable, in which case Phase 2 emits hex keys.
      std::optional<std::vector<chain::be_key_codec::key_shape>> key_shapes;
      size_t                      scope_key_count   = 0;
      /// Bytes of the requested scope's key prefix (0 when unscoped or no scope was given).
      size_t                      scope_prefix_size = 0;
      bool                        json              = true;
      bool                        show_payer        = false;
      bool                        more              = false;
      std::string                 next_key;
      std::vector<owned_table_row> rows;
   };

   /// Reservation-grade retained size of a Phase-1 collection held alive by a queued Phase-2
   /// `chain::deferred_call`: the raw row bytes and the parsed abi_def dominate.  Named apart
   /// from the `queued_payload_size` customization point on purpose -- a member of that name
   /// would hide the free overloads from unqualified calls inside read_only, ADL included.
   static size_t phase1_retained_size(const table_rows_phase1& hp);

public:
   static const string KEYi64;

   read_only(const controller&                      db,
             const std::optional<get_info_db>&      gidb,
             const std::optional<account_query_db>& aqdb,
             std::optional<tracked_votes>&          last_tracked_votes, // tracking_enabled of last_tracked_votes is set after it is constructed. const cannot be used here.
             const fc::microseconds&                abi_serializer_max_time,
             const fc::microseconds&                http_max_response_time,
             const trx_finality_status_processing*  trx_finality_status_proc)
      : db(db)
      , gidb(gidb)
      , aqdb(aqdb)
      , last_tracked_votes(last_tracked_votes)
      , abi_serializer_max_time(abi_serializer_max_time)
      , http_max_response_time(http_max_response_time)
      , trx_finality_status_proc(trx_finality_status_proc) {
   }

   void validate() const {}

   // return deadline for call
   fc::time_point start() const {
      validate();
      return fc::time_point::now().safe_add(http_max_response_time);
   }

   void set_shorten_abi_errors( bool f ) { shorten_abi_errors = f; }

   /// Charges the blocks get_block_stream_async holds on the read-only queue with `reserver`.
   void set_queued_bytes_reserver( queued_bytes_reserver reserver ) { reserve_queued_bytes = std::move(reserver); }

   /// Bytes of rows one get_table_rows or get_table_by_scope page may copy, whatever the deadline. The page ends with
   /// `more` after the row that reaches it, so a page always holds at least one row. `all_rows` calls are exempt.
   void set_max_return_bytes( uint64_t bytes ) { max_return_bytes = bytes; }

   void set_tracked_votes_tracking_enabled( bool flag ) {
      if (last_tracked_votes) {
         last_tracked_votes->set_tracking_enabled(flag);
      }
   }

   using get_info_params = empty;

   get_info_db::get_info_results get_info(const get_info_params&, const fc::time_point& deadline) const;

   struct get_transaction_status_params {
      chain::transaction_id_type           id;
   };

   struct get_transaction_status_results {
      string                               state;
      std::optional<uint32_t>              block_number;
      std::optional<chain::block_id_type>  block_id;
      std::optional<fc::time_point>        block_timestamp;
      std::optional<fc::time_point>        expiration;
      uint32_t                             head_number = 0;
      chain::block_id_type                 head_id;
      fc::time_point                       head_timestamp;
      uint32_t                             irreversible_number = 0;
      chain::block_id_type                 irreversible_id;
      fc::time_point                       irreversible_timestamp;
      chain::block_id_type                 earliest_tracked_block_id;
      uint32_t                             earliest_tracked_block_number = 0;
   };
   get_transaction_status_results get_transaction_status(const get_transaction_status_params& params, const fc::time_point& deadline) const;


   struct get_activated_protocol_features_params {
      std::optional<uint32_t>  lower_bound;
      std::optional<uint32_t>  upper_bound;
      uint32_t                 limit = std::numeric_limits<uint32_t>::max(); // ignored
      bool                     search_by_block_num = false;
      bool                     reverse = false;
      std::optional<uint32_t>  time_limit_ms; // ignored
   };

   struct get_activated_protocol_features_results {
      fc::variants             activated_protocol_features;
      std::optional<uint32_t>  more;
   };

   get_activated_protocol_features_results
   get_activated_protocol_features( const get_activated_protocol_features_params& params, const fc::time_point& deadline )const;

   struct producer_info {
      name                       producer_name;
   };

   // account_resource_info holds similar data members as in account_resource_limit, but decoupling making them independently to be refactored in future
   struct account_resource_info {
      int64_t used = 0;
      int64_t available = 0;
      int64_t max = 0;
      std::optional<chain::block_timestamp_type> last_usage_update_time;    // optional for backward nodeop support
      std::optional<int64_t> current_used;  // optional for backward nodeop support
      void set( const sysio::chain::resource_limits::account_resource_limit& arl)
      {
         used = arl.used;
         available = arl.available;
         max = arl.max;
         last_usage_update_time = arl.last_usage_update_time;
         current_used = arl.current_used;
      }
   };

   struct get_account_results {
      name                       account_name;
      uint32_t                   head_block_num = 0;
      fc::time_point             head_block_time;

      bool                       privileged = false;
      /// Retired by the retireacct action: the account has no permissions and can never sign, and its name stays taken. Its
      /// limits and usage read as zero once its resources are released.
      bool                       retired = false;
      fc::time_point             last_code_update;

      std::optional<asset>       core_liquid_balance;

      int64_t                    ram_quota  = 0;
      int64_t                    net_weight = 0;
      int64_t                    cpu_weight = 0;

      account_resource_info      net_limit;
      account_resource_info      cpu_limit;
      int64_t                    ram_usage = 0;

      vector<permission>         permissions;

      /// With `sysio.roa` deployed, the limits above as `owner`, `net_weight` and `cpu_weight` (assets in the chain's
      /// core symbol, an unlimited weight as 0) and `ram_bytes`. Null when the RAM limit is unlimited.
      fc::variant                total_resources;

      /// This node's subjective CPU bill of the account, in microseconds. `used` is the CPU charged to the account,
      /// pending plus still decaying. `max` is this node's `subjective-account-cpu-allowed-us`: the CPU, above the
      /// account's own CPU, that it may use as an authorizer per decay window.
      ///
      /// If this node exempts the account from subjective billing, or has subjective billing turned off, `used` is 0
      /// and `max` does not apply.
      std::optional<sysio::chain::resource_limits::account_resource_limit> subjective_cpu_bill_limit;
      /// This node's subjective NET bill of the account, as `subjective_cpu_bill_limit` but in bytes, with `max` from
      /// `subjective-account-net-allowed-bytes`.
      std::optional<sysio::chain::resource_limits::account_resource_limit> subjective_net_bill_limit;
      std::vector<linked_action> sysio_any_linked_actions;
   };

   struct get_account_params {
      name                  account_name;
      std::optional<symbol> expected_core_symbol;
   };
   using get_account_return_t = chain::deferred_call<get_account_results>;
   get_account_return_t get_account( const get_account_params& params, const fc::time_point& deadline )const;


   struct get_code_results {
      name                   account_name;
      string                 wast;
      string                 wasm;
      fc::sha256             code_hash;
      std::optional<abi_def> abi;
   };

   struct get_code_params {
      name account_name;
      bool code_as_wasm = true;
   };

   struct get_code_hash_results {
      name                   account_name;
      fc::sha256             code_hash;
   };

   struct get_code_hash_params {
      name account_name;
   };

   struct get_abi_results {
      name                   account_name;
      std::optional<abi_def> abi;
   };

   struct get_abi_params {
      name account_name;
   };

   struct get_raw_code_and_abi_results {
      name                   account_name;
      chain::blob            wasm;
      chain::blob            abi;
   };

   struct get_raw_code_and_abi_params {
      name                   account_name;
   };

   struct get_raw_abi_params {
      name                      account_name;
      std::optional<fc::sha256> abi_hash;
   };

   struct get_raw_abi_results {
      name                       account_name;
      fc::sha256                 code_hash;
      fc::sha256                 abi_hash;
      std::optional<chain::blob> abi;
   };


   get_code_results get_code( const get_code_params& params, const fc::time_point& deadline )const;
   get_code_hash_results get_code_hash( const get_code_hash_params& params, const fc::time_point& deadline )const;
   get_abi_results get_abi( const get_abi_params& params, const fc::time_point& deadline )const;
   get_raw_code_and_abi_results get_raw_code_and_abi( const get_raw_code_and_abi_params& params, const fc::time_point& deadline)const;
   get_raw_abi_results get_raw_abi( const get_raw_abi_params& params, const fc::time_point& deadline)const;


   struct get_required_keys_params {
      fc::variant transaction;
      flat_set<public_key_type> available_keys;
   };
   struct get_required_keys_result {
      flat_set<public_key_type> required_keys;
   };

   /**
    * The keys among `available_keys` that satisfy the authorizations the transaction declares.
    * @throws chain::deadline_exception once `deadline` passes while the authorizations are evaluated
    */
   get_required_keys_result get_required_keys( const get_required_keys_params& params, const fc::time_point& deadline)const;

   using get_transaction_id_params = transaction;
   using get_transaction_id_result = transaction_id_type;

   /**
    * Converts a `get_transaction_id` request to its transaction. An action that carries both `data` and `hex_data`
    * is read from `hex_data`; an action that carries only `data` must give it in hex form.
    *
    * @throws chain::invalid_http_request when the request is not an object, its `actions` is missing or not an array,
    *         an action is not an object, an action's only `data` is not a string, or the request decodes to an empty
    *         transaction
    */
   static get_transaction_id_params to_get_transaction_id_params( fc::variant request );

   get_transaction_id_result get_transaction_id( const get_transaction_id_params& params, const fc::time_point& deadline)const;

   struct get_raw_block_params {
      string block_num_or_id;
   };

   chain::signed_block_ptr get_raw_block(const get_raw_block_params& params, const fc::time_point& deadline) const;

   using get_block_params = get_raw_block_params;

   using get_block_stream_emit_fn = std::function<void(fc::json_writer&)>;

   /// Async streaming `/v1/chain/get_block` handler.  Runs `get_raw_block` on the http thread pool instead of the
   /// read-only queue.  Threading sequence:
   ///   - Phase 0 (http thread pool): registration uses `add_async_api_stream`, so the api method body runs on the
   ///     http worker that handled the request.  Does only `get_raw_block`, which is thread-safe per controller.
   ///   - Hop 1: the method posts onto `exec_queue::read_only` for the chainbase abi reads.  The block is charged
   ///     with the queued_bytes_reserver from before it is posted; the charge moves into the Phase-2 deferred
   ///     call, which bind_stream charges for the ABI copies only.
   ///   - Phase 1 (read-only queue): `prepare_block_stream(block)` copies the ABIs of the accounts the block names,
   ///     then fires the next callback with the Phase-2 deferred call.
   ///   - Hop 2: bind_stream::async posts the deferred call back to the http thread pool.
   ///   - Phase 2 (http thread pool): the deferred call constructs the emit_fn.
   ///   - Phase 3 (http thread pool, asio-inlined): bind_stream wraps the emit_fn in a `to_json_stream(emit_fn, w)`
   ///     adapter and hands it to `cb`; emit_fn looks up serializers for the copied ABIs and emits the block
   ///     (convert_block_stream).
   void get_block_stream_async(get_block_params params,
                                chain::next_function<get_block_stream_emit_fn> next) const;

   /**
    * Phase 1 of get_block_stream_async, on a thread that may read chain state: copies the ABIs of the accounts `block`
    * names and returns the call that, on any thread, makes the function emitting `block` as get_block returns it. The
    * block decodes with the ABIs as they are now.
    *
    * `block_charge`, when set, already charges the block: it moves into the emitting function, and the call's retained
    * size counts only the ABI copies.
    */
   chain::deferred_call<get_block_stream_emit_fn> prepare_block_stream(chain::signed_block_ptr block,
                                                                       std::shared_ptr<void> block_charge = {}) const;

   /**
    * `block` as get_block returns it, its action data decoded with serializers for `abis`, taken by
    * captured_abis::capture where chain state may be read. Call from any thread. abi_serializer_max_time bounds
    * each action's decode and, from the call, building serializers and decoding all the action data together.
    */
   fc::variant convert_block( const chain::signed_block_ptr& block, const captured_abis& abis ) const;
   /// Streaming counterpart of convert_block: emits the same JSON into `w`, under the same bounds.
   void        convert_block_stream( const chain::signed_block_ptr& block, const captured_abis& abis,
                                     fc::json_writer& w ) const;

   struct get_block_header_params {
      string block_num_or_id;
      bool include_extensions = false; // include block extensions (requires reading entire block off disk)
   };

   struct get_block_header_result {
      chain::block_id_type                  id;
      chain::signed_block_header            signed_block_header;
      std::optional<chain::extensions_type> block_extensions;
   };

   get_block_header_result get_block_header(const get_block_header_params& params, const fc::time_point& deadline) const;

   struct get_block_info_params {
      uint32_t block_num = 0;
      bool include_transactions = false; // add transaction_ids and action_count (reads the entire block off disk)
   };

   /// Typed result for `/v1/chain/get_block_info`.  Field order matches the variant shape the endpoint returned, so the
   /// streaming JSON output is byte-identical; `transaction_ids` and `action_count` are present only with
   /// `include_transactions`.
   struct get_block_info_results {
      uint32_t                                         block_num            = 0;
      uint16_t                                         ref_block_num        = 0;
      chain::block_id_type                             id;
      chain::block_timestamp_type                      timestamp;
      chain::account_name                              producer;
      chain::block_id_type                             previous;
      chain::checksum256_type                          transaction_mroot;
      chain::checksum256_type                          finality_mroot;
      chain::qc_claim_t                                qc_claim;
      std::vector<chain::signature_type>               producer_signatures;
      uint32_t                                         ref_block_prefix     = 0;
      std::optional<std::vector<transaction_id_type>>  transaction_ids;
      std::optional<uint64_t>                          action_count;
   };

   /**
    * Header summary of the block numbered `params.block_num`, read from the header alone. With
    * `params.include_transactions` it also carries what an explorer lists without the block body: `transaction_ids`,
    * the ids of the block's transaction receipts in block order, and `action_count`, the actions those transactions
    * carry. Inline actions and notifications are not counted, and the implicit onblock transaction is not in the
    * block. That reads the whole block from the fork database or block log, and the response grows by one id per
    * transaction.
    *
    * Reads blocks, not chain state, so it may run on the http thread pool.
    * @throws unknown_block_exception when no block has that number
    */
   get_block_info_results get_block_info(const get_block_info_params& params, const fc::time_point& deadline) const;

   struct get_block_header_state_params {
      string block_num_or_id;
   };

   fc::variant get_block_header_state(const get_block_header_state_params& params, const fc::time_point& deadline) const;

   struct get_table_rows_params {
      bool                 json = true;               ///< true = ABI-decode keys and values, false = return raw hex
      name                 code;                      ///< contract account
      string               table;                     ///< table name from ABI
      string               scope;                     ///< empty = unscoped query, non-empty = scope prefix (parsed via ABI key type)
      string               find;                      ///< exact key lookup (JSON obj or hex); errors if combined with lower/upper
      string               index_name;                ///< secondary index name (e.g. "byowner") or numeric position (e.g. "2")
      string               lower_bound;               ///< inclusive lower key; forward pagination feeds `next_key` here. json=true: a JSON key object, untagged hex (both within-scope), or a `0x` raw cursor (complete key, verbatim). json=false: hex of the complete key
      string               upper_bound;               ///< exclusive upper key
      uint32_t             limit = 50;                ///< max rows to return in a single page; the caller paginates by re-issuing with `lower_bound`/`upper_bound = next_key`. Capped per page by the deadline.
      std::optional<bool>  reverse;                   ///< iterate in reverse; pairs with `limit` to return the most recent N rows
      std::optional<bool>  show_payer;                ///< include RAM payer in each row
      std::optional<uint32_t> time_limit_ms;          ///< defaults to http-max-response-time-ms
      std::optional<bool>  values_only;               ///< return each row as just its `value` instead of `{key, value, payer?}`. With `json=false` each row is therefore a bare hex string, not an object.

      // ---- C++-only fields below. Not FC_REFLECT'd, so HTTP callers cannot set them. ----

      /// Walk the entire scan in a single call, ignoring `limit`, `time_limit_ms`, and the caller's deadline.
      /// On return, `more` is always `false` and `next_key` is empty. Only in-process callers (e.g. the OPP
      /// cron plugins) should set this; gating it off the HTTP surface prevents unbounded server work.
      bool                 all_rows = false;

      /// Post-pagination predicate -- rows returning `false` are dropped. Runs AFTER `values_only` so it sees the
      /// same shape the caller will consume.
      std::optional<std::function<bool(const fc::variant&)>> filter;
   };

   struct get_table_rows_result {
      fc::variants         rows;                      ///< array of {key: {...}, value: {...}, payer?: "..."} objects (or bare values when `values_only` is set)
      bool                 more = false;
      string               next_key;                  ///< pagination cursor -- feed to `lower_bound` forward, `upper_bound` in reverse. A scope-stripped key object, or a `0x` raw cursor (complete key) when the ABI cannot name the key
   };

   using get_table_rows_return_t = chain::deferred_call<get_table_rows_result>;

   /// Public table-rows query. Honors the per-caller scan bounds on `get_table_rows_params` (`limit`,
   /// `time_limit_ms`, `lower/upper_bound`, `find`, `index_name`, `reverse`) plus the C++-only behaviours
   /// `all_rows` (walk the entire scan, ignoring limit/deadline), `filter` (post-fetch predicate), and
   /// `values_only` (strip the `{key, value, payer?}` wrapper).
   get_table_rows_return_t get_table_rows( const get_table_rows_params& params, const fc::time_point& deadline )const;

   /// Streaming counterpart to `get_table_rows`.  Phase 1 (main thread) runs the same row-collection
   /// logic; Phase 2 (http thread pool) returns a closure that emits the response JSON directly into
   /// an `fc::json_writer` via `abi_serializer::binary_to_json_stream`, eliminating per-row variant
   /// allocations.  `filter` is intentionally not honored on this path since it is in-tree-only and
   /// requires a `fc::variant` to evaluate; in-tree callers continue using `get_table_rows()`.
   using get_table_rows_stream_emit_fn = std::function<void(fc::json_writer&)>;
   using get_table_rows_stream_return_t = chain::deferred_call<get_table_rows_stream_emit_fn>;
   get_table_rows_stream_return_t get_table_rows_stream( const get_table_rows_params& params, const fc::time_point& deadline )const;

   struct get_table_by_scope_params {
      name                 code; // mandatory
      name                 table; // optional, act as filter
      string               lower_bound; // lower bound of scope, optional
      string               upper_bound; // upper bound of scope, optional
      uint32_t             limit = 10;
      std::optional<bool>  reverse;
      std::optional<uint32_t> time_limit_ms; // defaults to http-max-response-time-ms
   };
   struct get_table_by_scope_result_row {
      name        code;
      name        scope;
      string      table;
   };
   struct get_table_by_scope_result {
      vector<get_table_by_scope_result_row> rows;
      string      more; ///< fill lower_bound with this value to fetch more rows
   };

   get_table_by_scope_result get_table_by_scope( const get_table_by_scope_params& params, const fc::time_point& deadline )const;

   struct get_currency_balance_params {
      name                  code;
      name                  account;
      std::optional<string> symbol;
   };

   vector<asset> get_currency_balance( const get_currency_balance_params& params, const fc::time_point& deadline )const;

   struct get_currency_stats_params {
      name           code;
      string         symbol;
   };


   struct get_currency_stats_result {
      asset          supply;
      asset          max_supply;
      account_name   issuer;
   };

   fc::variant get_currency_stats( const get_currency_stats_params& params, const fc::time_point& deadline )const;

   struct get_finalizer_info_params {
   };

   struct get_finalizer_info_result {
      // fc::nullable (not std::optional) pins the endpoint schema: both keys are always
      // present and serialize as an explicit JSON null when the policy does not exist,
      // matching the shape the earlier fc::variant-typed fields emitted.  A reflected
      // std::optional would omit the key entirely when disengaged, breaking clients that
      // access the key before testing it for null.
      fc::nullable<chain::finalizer_policy> active_finalizer_policy;  // current active policy. null if not existing
      fc::nullable<chain::finalizer_policy> pending_finalizer_policy; // current pending policy. null if not existing

      // Last tracked vote information for each of the finalizers in
      // active_finalizer_policy and pending_finalizer_policy.
      // if a finalizer votes on both active_finalizer_policy and pending_finalizer_policy,
      // the vote information on pending_finalizer_policy is used.
      std::vector<tracked_votes::vote_info>  last_tracked_votes;
   };

   get_finalizer_info_result get_finalizer_info( const get_finalizer_info_params& params, const fc::time_point& deadline )const;

   struct get_producers_params {
      bool        json = false;
      string      lower_bound;
      uint32_t    limit = 50;
      std::optional<uint32_t> time_limit_ms; // defaults to http-max-response-time-ms
   };

   struct get_producers_result {
      fc::variants        rows; ///< one row per item, either encoded as hex string or JSON object
      double              total_producer_vote_weight = 0; ///< always 0: producers come from the schedule
      string              more; ///< fill lower_bound with this value to fetch more rows
   };

   get_producers_result get_producers( const get_producers_params& params, const fc::time_point& deadline )const;

   struct get_producer_schedule_params {
   };

   struct get_producer_schedule_result {
      fc::variant active;
      fc::variant pending;
   };

   get_producer_schedule_result get_producer_schedule( const get_producer_schedule_params& params, const fc::time_point& deadline )const;

   struct compute_transaction_results {
       chain::transaction_id_type           transaction_id;
       chain_apis::streamed_processed_trace processed; // "processed" is expected JSON for trxs in clio
    };

   struct compute_transaction_params {
      fc::variant transaction;
   };

   void compute_transaction(compute_transaction_params params, chain::plugin_interface::next_function<compute_transaction_results> next );

   struct send_read_only_transaction_results {
      chain::transaction_id_type           transaction_id;
      chain_apis::streamed_processed_trace processed;
   };
   struct send_read_only_transaction_params {
      fc::variant transaction;
   };
   void send_read_only_transaction(send_read_only_transaction_params params, chain::plugin_interface::next_function<send_read_only_transaction_results> next );

   template<typename Function>
   void walk_key_value_table(const name& code, const name& scope, const name& table, Function f) const
   {
      // KV storage: iterate [scope:8B BE] prefix within table_id partition
      const auto table_id = chain::compute_table_id(table.to_uint64_t());
      char scope_prefix[chain::kv_scope_prefix_size];
      chain::kv_encode_be64(scope_prefix, scope.to_uint64_t());
      std::string_view scope_sv(scope_prefix, chain::kv_scope_prefix_size);

      auto cursor = db.kv().open_row_cursor();
      chain::kv_row stored;
      for (bool more = cursor->seek_lower({code, table_id, scope_sv}, stored);
           more && stored.code == code && stored.table_id == table_id; more = cursor->next(stored)) {
         auto kv = stored.key;
         if (kv.size() != chain::kv_scoped_key_size ||
             memcmp(kv.data(), scope_prefix, chain::kv_scope_prefix_size) != 0) break;

         // Create a temporary key_value_object-like view for the callback
         struct kv_row_view {
            uint64_t primary_key;
            chain::name payer;
            struct { const char* _data; size_t _size; const char* data() const { return _data; } size_t size() const { return _size; } } value;
         };

         kv_row_view row;
         row.primary_key = chain::kv_decode_be64(kv.data() + chain::kv_scope_prefix_size);
         row.payer = stored.payer;
         row.value._data = stored.value.data();
         row.value._size = stored.value.size();

         if (!f(row)) break;
      }
   }

   using get_accounts_by_authorizers_result = account_query_db::get_accounts_by_authorizers_result;
   using get_accounts_by_authorizers_params = account_query_db::get_accounts_by_authorizers_params;
   get_accounts_by_authorizers_result get_accounts_by_authorizers( const get_accounts_by_authorizers_params& args, const fc::time_point& deadline) const;

   chain::symbol extract_core_symbol()const;

   using get_consensus_parameters_params = empty;
   struct get_consensus_parameters_results {
     fc::variant                       chain_config; //filled as chain_config_v0, v1, etc depending on activated features
     std::optional<chain::wasm_config> wasm_config;
   };
   get_consensus_parameters_results get_consensus_parameters(const get_consensus_parameters_params&, const fc::time_point& deadline) const;

private:
   /// Phase 1 of `get_table_rows` / `get_table_rows_stream`: scans chainbase on the
   /// main thread and returns the raw KV rows plus the ABI metadata Phase 2 needs.
   /// Filter/post-pass options are applied by the caller's Phase 2 closure.
   table_rows_phase1 collect_table_rows_phase1(const get_table_rows_params& params, const fc::time_point& deadline) const;
};

class read_write : public api_base {
   controller& db;
   std::optional<trx_retry_db>& trx_retry;
   const fc::microseconds abi_serializer_max_time;
   const fc::microseconds http_max_response_time;
   const bool api_accept_transactions;
   friend class api_base;

public:
   read_write(controller& db, std::optional<trx_retry_db>& trx_retry,
              const fc::microseconds& abi_serializer_max_time, const fc::microseconds& http_max_response_time,
              bool api_accept_transactions);
   void validate() const;

   // return deadline for call
   fc::time_point start() const {
      validate();
      return http_max_response_time == fc::microseconds::maximum() ? fc::time_point::maximum()
                                                                   : fc::time_point::now() + http_max_response_time;
   }

   using push_transaction_params = fc::variant_object;
   struct push_transaction_results {
      chain::transaction_id_type  transaction_id;
      fc::variant                 processed; // "processed" is expected JSON for trxs in clio
   };
   void push_transaction(const push_transaction_params& params, chain::plugin_interface::next_function<push_transaction_results> next);


   using push_transactions_params  = vector<push_transaction_params>;
   using push_transactions_results = vector<push_transaction_results>;
   void push_transactions(const push_transactions_params& params, chain::plugin_interface::next_function<push_transactions_results> next);

   using send_transaction_params = push_transaction_params;
   /// Distinct from `push_transaction_results` -- send_transaction's `processed` is emitted via streaming directly
   /// from the trace + captured ABIs.  push_transaction stays on `fc::variant` because it post-processes the variant
   /// tree (inline_traces tree restructuring) before returning.
   struct send_transaction_results {
      chain::transaction_id_type           transaction_id;
      chain_apis::streamed_processed_trace processed;
   };
   void send_transaction(send_transaction_params params, chain::plugin_interface::next_function<send_transaction_results> next);

   struct send_transaction2_params {
      bool return_failure_trace = true;
      bool retry_trx = false; ///< request transaction retry on validated transaction
      std::optional<uint16_t> retry_trx_num_blocks{}; ///< if retry_trx, report trace at specified blocks from executed or lib if not specified
      fc::variant transaction;
   };
   void send_transaction2(send_transaction2_params params, chain::plugin_interface::next_function<send_transaction_results> next);

private:
   /// A pushed transaction's trace with the ABIs of the accounts its actions name, copied on the main thread when the
   /// transaction completed. Converting it to push_transaction_results can then run on any thread.
   struct pushed_trace {
      chain::transaction_trace_ptr trace;
      captured_abis                abis;
   };
   /// The error that ended a push, or its pushed_trace.
   using pushed_trace_or_error = std::variant<fc::exception_ptr, pushed_trace>;

   /// Packs `params` and pushes it; calls `next` on the main thread with the trace and its ABIs, or the error.
   void push_transaction_trace(const push_transaction_params& params,
                               chain::plugin_interface::next_function<pushed_trace> next);

   /// Pushes `(*params)[index]` and the transactions after it one at a time, collecting their outcomes in `pushed`,
   /// then calls `next` with a function that decodes all of them within one abi_serializer_max_time.
   void push_remaining(size_t index, std::shared_ptr<const push_transactions_params> params,
                       std::shared_ptr<std::vector<pushed_trace_or_error>> pushed,
                       chain::plugin_interface::next_function<push_transactions_results> next);
};

 //support for --key_types [sha256,ripemd160] and --encoding [dec/hex]
 constexpr const char i64[]       = "i64";
 constexpr const char i128[]      = "i128";
 constexpr const char i256[]      = "i256";
 constexpr const char float64[]   = "float64";
 constexpr const char float128[]  = "float128";
 constexpr const char sha256[]    = "sha256";
 constexpr const char ripemd160[] = "ripemd160";
 constexpr const char dec[]       = "dec";
 constexpr const char hex[]       = "hex";

/// Queued-payload size (http_detail::source_size_estimate ADL customization point) for
/// trace-bearing results: the generic reflected raw-pack cannot traverse
/// streamed_processed_trace (it is emitted, never wire-packed), so report the dominant
/// retained memory directly -- per-action payload bytes plus the captured ABI bytes.
/// Keeps the results visible to --http-max-bytes-in-flight-mb while they sit captured in
/// a queued stream_emitter.
size_t queued_payload_size(const streamed_processed_trace& t);
inline size_t queued_payload_size(const read_only::compute_transaction_results& r)        { return queued_payload_size(r.processed); }
inline size_t queued_payload_size(const read_only::send_read_only_transaction_results& r) { return queued_payload_size(r.processed); }
inline size_t queued_payload_size(const read_write::send_transaction_results& r)          { return queued_payload_size(r.processed); }

} // namespace chain_apis

/** Build the exact primary-key query shared by snapshot-attestation consumers. */
chain_apis::read_only::get_table_rows_params
make_snapshot_attestation_record_query(uint32_t block_num);

class chain_plugin : public plugin<chain_plugin> {
public:
   APPBASE_PLUGIN_REQUIRES((signature_provider_manager_plugin))

   chain_plugin();
   virtual ~chain_plugin();

   virtual void set_program_options(options_description& cli, options_description& cfg) override;

   void plugin_initialize(const variables_map& options);
   void plugin_startup();
   void plugin_shutdown();
   void handle_sighup() override;

   chain_apis::read_write get_read_write_api(const fc::microseconds& http_max_response_time);
   chain_apis::read_only get_read_only_api(const fc::microseconds& http_max_response_time) const;

   /** Construct a read-only API with independent request and ABI-decoder budgets. */
   chain_apis::read_only get_read_only_api(const fc::microseconds& http_max_response_time,
                                           const fc::microseconds& abi_serializer_max_time) const;

   /// Runs a `get_table_rows` scan and distinguishes a successful empty result from read failure.
   ///
   /// When called off the main app thread (typical case: a cron worker), the scan is posted onto the executor's
   /// read_only queue and the calling thread blocks on the result. Running through the queue ensures chainbase
   /// iteration happens during the controller's read window, avoiding races with block apply.
   ///
   /// When called from the main app thread (e.g. during `plugin_startup`), the scan runs inline. Posting + waiting
   /// would deadlock there because the main thread is the very thread that drains the queue; running inline is safe
   /// because the read-window discipline is already satisfied (write window: main thread is the sole chainbase
   /// mutator; read window: main thread is one of the legitimate readers).
   ///
   /// `shutdown_flag` is polled every 200ms on the off-thread path so the caller returns early on plugin shutdown
   /// instead of stalling up to `timeout` for the executor to drain. `abi_serializer_timeout` independently bounds
   /// ABI decoding, and `log_prefix` is an owned short tag (plugin name) used in error log lines.
   std::optional<chain_apis::read_only::get_table_rows_result>
   read_table_rows_checked(chain_apis::read_only::get_table_rows_params params,
                           fc::microseconds timeout,
                           fc::microseconds abi_serializer_timeout,
                           std::string log_prefix,
                           const std::atomic<bool>& shutdown_flag);

   /** Return the immutable startup snapshot configuration; restart to adopt governance changes. */
   const snapshot_attestation_config& get_snapshot_attestation_config() const;

   /** Run a table scan while preserving the legacy empty-result-on-failure behavior. */
   chain_apis::read_only::get_table_rows_result
   read_table_rows(chain_apis::read_only::get_table_rows_params params,
                   fc::microseconds timeout,
                   std::string_view log_prefix,
                   const std::atomic<bool>& shutdown_flag);

   void accept_transaction(const chain::packed_transaction_ptr& trx, chain::plugin_interface::next_function<chain::transaction_trace_ptr> next);

   // Only call this after plugin_initialize()!
   controller& chain();
   // Only call this after plugin_initialize()!
   const controller& chain() const;

   /** Return whether a loaded snapshot still awaits terminal on-chain attestation verification. */
   bool has_pending_snapshot_attestation() const;

   chain::chain_id_type get_chain_id() const;
   fc::microseconds get_abi_serializer_max_time() const;
   bool api_accept_transactions() const;
   // set true by other plugins if any plugin allows transactions
   bool accept_transactions() const;
   void enable_accept_transactions();
   // true if vote processing is enabled
   bool accept_votes() const;

   static void handle_guard_exception(const chain::guard_exception& e);

   bool account_queries_enabled() const;
   bool transaction_finality_status_enabled() const;

   // return variant of trace for logging, trace is modified to minimize log output
   fc::variant get_log_trx_trace(const chain::transaction_trace_ptr& trx_trace) const;
   // return variant of trx for logging, trace is modified to minimize log output
   fc::variant get_log_trx(const transaction& trx) const;

   const controller::config& chain_config() const;

private:

   unique_ptr<class chain_plugin_impl> my;
};

/// True when a signature by `key` alone satisfies the authority of `level`, as the chain's authority checker
/// evaluates a transaction's signatures (delegated account permissions included). Call only from the main app
/// thread or an executor read window.
bool key_alone_satisfies(const chain::controller& chain, const chain::permission_level& level,
                         const fc::crypto::public_key& key);

/// True when an action `code::action` may declare `level`, by the check a transaction gets: the permission
/// `level.actor` linked to it (`linkauth`), or `active` when none is, must be `level.permission` or a child of it.
/// Call only from the main app thread or an executor read window.
bool permission_satisfies_link(const chain::controller& chain, const chain::permission_level& level,
                               chain::name code, chain::name action);

} // namespace sysio

FC_REFLECT( sysio::chain_apis::linked_action, (account)(action) )
FC_REFLECT( sysio::chain_apis::permission, (perm_name)(parent)(required_auth)(linked_actions) )
FC_REFLECT(sysio::chain_apis::empty, )
FC_REFLECT(sysio::chain_apis::read_only::get_transaction_status_params, (id) )
FC_REFLECT(sysio::chain_apis::read_only::get_transaction_status_results, (state)(block_number)(block_id)(block_timestamp)(expiration)(head_number)(head_id)
           (head_timestamp)(irreversible_number)(irreversible_id)(irreversible_timestamp)(earliest_tracked_block_id)(earliest_tracked_block_number) )
FC_REFLECT(sysio::chain_apis::read_only::get_activated_protocol_features_params, (lower_bound)(upper_bound)(limit)(search_by_block_num)(reverse)(time_limit_ms) )
FC_REFLECT(sysio::chain_apis::read_only::get_activated_protocol_features_results, (activated_protocol_features)(more) )
FC_REFLECT(sysio::chain_apis::read_only::get_raw_block_params, (block_num_or_id))
FC_REFLECT(sysio::chain_apis::read_only::get_block_info_params, (block_num)(include_transactions))
FC_REFLECT(sysio::chain_apis::read_only::get_block_info_results,
           (block_num)(ref_block_num)(id)(timestamp)(producer)(previous)
           (transaction_mroot)(finality_mroot)(qc_claim)
           (producer_signatures)(ref_block_prefix)(transaction_ids)(action_count))
FC_REFLECT(sysio::chain_apis::read_only::get_block_header_state_params, (block_num_or_id))
FC_REFLECT(sysio::chain_apis::read_only::get_block_header_params, (block_num_or_id)(include_extensions))
FC_REFLECT(sysio::chain_apis::read_only::get_block_header_result, (id)(signed_block_header)(block_extensions))

FC_REFLECT( sysio::chain_apis::read_write::push_transaction_results, (transaction_id)(processed) )
FC_REFLECT( sysio::chain_apis::read_write::send_transaction_results, (transaction_id)(processed) )
FC_REFLECT( sysio::chain_apis::read_write::send_transaction2_params, (return_failure_trace)(retry_trx)(retry_trx_num_blocks)(transaction) )

// `all_rows` and `filter` deliberately excluded -- gated to in-process callers so HTTP cannot trigger a full-table walk
// or inject a predicate via the wire format.
FC_REFLECT( sysio::chain_apis::read_only::get_table_rows_params, (json)(code)(table)(scope)(find)(index_name)(lower_bound)(upper_bound)(limit)(reverse)(show_payer)(time_limit_ms)(values_only) )
FC_REFLECT( sysio::chain_apis::read_only::get_table_rows_result, (rows)(more)(next_key) );

FC_REFLECT( sysio::chain_apis::read_only::get_table_by_scope_params, (code)(table)(lower_bound)(upper_bound)(limit)(reverse)(time_limit_ms) )
FC_REFLECT( sysio::chain_apis::read_only::get_table_by_scope_result_row, (code)(scope)(table));
FC_REFLECT( sysio::chain_apis::read_only::get_table_by_scope_result, (rows)(more) );

FC_REFLECT( sysio::chain_apis::read_only::get_currency_balance_params, (code)(account)(symbol));
FC_REFLECT( sysio::chain_apis::read_only::get_currency_stats_params, (code)(symbol));
FC_REFLECT( sysio::chain_apis::read_only::get_currency_stats_result, (supply)(max_supply)(issuer));

FC_REFLECT_EMPTY( sysio::chain_apis::read_only::get_finalizer_info_params )
FC_REFLECT( sysio::chain_apis::read_only::get_finalizer_info_result, (active_finalizer_policy)(pending_finalizer_policy)(last_tracked_votes) );

FC_REFLECT( sysio::chain_apis::read_only::get_producers_params, (json)(lower_bound)(limit)(time_limit_ms) )
FC_REFLECT( sysio::chain_apis::read_only::get_producers_result, (rows)(total_producer_vote_weight)(more) );

FC_REFLECT_EMPTY( sysio::chain_apis::read_only::get_producer_schedule_params )
FC_REFLECT( sysio::chain_apis::read_only::get_producer_schedule_result, (active)(pending) );

FC_REFLECT( sysio::chain_apis::read_only::account_resource_info, (used)(available)(max)(last_usage_update_time)(current_used) )
FC_REFLECT( sysio::chain_apis::read_only::get_account_results,
            (account_name)(head_block_num)(head_block_time)(privileged)(retired)(last_code_update)
            (core_liquid_balance)(ram_quota)(net_weight)(cpu_weight)(net_limit)(cpu_limit)(ram_usage)(permissions)
            (total_resources)
            (subjective_cpu_bill_limit) (subjective_net_bill_limit) (sysio_any_linked_actions) )
// @swap code_hash
FC_REFLECT( sysio::chain_apis::read_only::get_code_results, (account_name)(code_hash)(wast)(wasm)(abi) )
FC_REFLECT( sysio::chain_apis::read_only::get_code_hash_results, (account_name)(code_hash) )
FC_REFLECT( sysio::chain_apis::read_only::get_abi_results, (account_name)(abi) )
FC_REFLECT( sysio::chain_apis::read_only::get_account_params, (account_name)(expected_core_symbol) )
FC_REFLECT( sysio::chain_apis::read_only::get_code_params, (account_name)(code_as_wasm) )
FC_REFLECT( sysio::chain_apis::read_only::get_code_hash_params, (account_name) )
FC_REFLECT( sysio::chain_apis::read_only::get_abi_params, (account_name) )
FC_REFLECT( sysio::chain_apis::read_only::get_raw_code_and_abi_params, (account_name) )
FC_REFLECT( sysio::chain_apis::read_only::get_raw_code_and_abi_results, (account_name)(wasm)(abi) )
FC_REFLECT( sysio::chain_apis::read_only::get_raw_abi_params, (account_name)(abi_hash) )
FC_REFLECT( sysio::chain_apis::read_only::get_raw_abi_results, (account_name)(code_hash)(abi_hash)(abi) )
FC_REFLECT( sysio::chain_apis::read_only::producer_info, (producer_name) )
FC_REFLECT( sysio::chain_apis::read_only::get_required_keys_params, (transaction)(available_keys) )
FC_REFLECT( sysio::chain_apis::read_only::get_required_keys_result, (required_keys) )
FC_REFLECT( sysio::chain_apis::read_only::compute_transaction_params, (transaction))
FC_REFLECT( sysio::chain_apis::read_only::compute_transaction_results, (transaction_id)(processed) )
FC_REFLECT( sysio::chain_apis::read_only::send_read_only_transaction_params, (transaction))
FC_REFLECT( sysio::chain_apis::read_only::send_read_only_transaction_results, (transaction_id)(processed) )
FC_REFLECT( sysio::chain_apis::read_only::get_consensus_parameters_results, (chain_config)(wasm_config))

namespace fc {
   /// JSON shape: emits the trace's reflected fields with action data decoded ABI-aware via the captured ABI bytes.
   /// Builds a fresh `abi_resolver` from `t.raw_abis` and calls `abi_serializer::to_json_stream<transaction_trace>` --
   /// matching the prior `abi_serializer::to_variant<transaction_trace>` output but skipping the variant tree.
   void to_json_stream(const sysio::chain_apis::streamed_processed_trace& t, fc::json_writer& w);
} // namespace fc
