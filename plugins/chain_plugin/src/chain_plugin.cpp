#include <sysio/chain_plugin/table_read.hpp>
#include <sysio/chain_plugin/chain_plugin.hpp>
#include <sysio/chain_plugin/mebibytes.hpp>
#include <sysio/chain_plugin/trx_retry_db.hpp>
#include <sysio/chain_plugin/tracked_votes.hpp>
#include <sysio/chain/block_log.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/authorization_manager.hpp>
#include <sysio/chain/code_object.hpp>
#include <sysio/chain/config.hpp>
#include <sysio/chain/wasm_interface.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <sysio/chain/controller.hpp>
#include <sysio/chain/contract_action_match.hpp>
#include <sysio/chain/snapshot.hpp>
#include <sysio.system/snapshot_attest_constants.hpp>
#include <sysio/chain/subjective_billing.hpp>
#include <sysio/chain/deep_mind.hpp>
#include <sysio/chain/kv_table_objects.hpp>
#include <sysio/chain_plugin/trx_finality_status_processing.hpp>
#include <sysio/chain/permission_link_object.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/chain/block_header_state_utils.hpp>
#include <sysio/chain/account_object.hpp>
#include <sysio/resource_monitor_plugin/resource_monitor_plugin.hpp>
#include <sysio/signature_provider_manager_plugin/signature_provider_manager_plugin.hpp>
#include <chainbase/environment.hpp>

#ifdef SYSIO_NATIVE_MODULE_RUNTIME_ENABLED
#include <sysio/chain/webassembly/native-module/native_module_overlay.hpp>
#endif

#include <boost/signals2/connection.hpp>
#include <boost/algorithm/string.hpp>
#include <boost/lexical_cast.hpp>

#include <fc/io/json.hpp>
#include <fc/scoped_exit.hpp>
#include <fc/variant.hpp>
#include <fc/network/http/http_client.hpp>
#include <fc/network/url.hpp>
#include <fc/crypto/hex.hpp>
#include <magic_enum/magic_enum.hpp>
#include <sysio/http_client_plugin/http_client_options.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string_view>


const std::string deep_mind_logger_name("dmlog");
sysio::chain::deep_mind_handler _deep_mind_log;

namespace {

constexpr sysio::outbound_http::transport_option_names
   snapshot_transport_option_names{
      .additional_ca_file =
         "snapshot-endpoint-additional-ca-file",
      .additional_ca_path =
         "snapshot-endpoint-additional-ca-path",
      .proxy = "snapshot-endpoint-proxy",
   };

namespace snapshot_attest = sysiosystem::snapshot_attestation;

/// Priority of every block channel delivery. One priority keeps deliveries in emission order for a subscriber of
/// several channels; medium is process_incoming_block's, so deliveries run between block-apply batches.
constexpr int block_channel_priority = appbase::priority::medium;

/// Fatal diagnostic when an auto-fetched snapshot remains unverifiable after the grace window.
constexpr auto snapshot_attestation_table_read_failure_log =
   "FATAL: Could not read the on-chain snapshot attestation for block #{} after syncing {} blocks "
   "past it. Auto-fetched snapshots require on-chain attestation for security. The node has been "
   "stopped rather than continuing with an unverified snapshot.";

/// Startup diagnostic when an auto-fetched snapshot omits the required system account.
constexpr auto snapshot_attestation_missing_system_account_message =
   "An auto-fetched snapshot must contain the '{}' system account to support snapshot attestation";

/// Startup diagnostic when an auto-fetched snapshot contains a malformed system ABI.
constexpr auto snapshot_attestation_invalid_system_abi_message =
   "The '{}' system account in the snapshot has an invalid ABI";

/// Startup diagnostic when an auto-fetched snapshot lacks a required attestation schema.
constexpr auto snapshot_attestation_incompatible_table_message =
   "The '{}' system account in an auto-fetched snapshot must declare compatible '{}' and '{}' table schemas";

/// Shared recovery diagnostic after a loaded snapshot fails its configuration preflight.
constexpr auto snapshot_attestation_config_failure_message =
   "Auto-fetched snapshot configuration check failed for '{}::{}': {}. Delete chain state in '{}' "
   "before restarting without --snapshot-endpoint";

/// Failure reason when governance has not enabled snapshot attestation.
constexpr auto snapshot_attestation_config_unset_reason =
   "min_providers must be configured before bootstrap";

/// Startup diagnostics for the fixed binary snapconfig representation.
constexpr auto snapshot_attestation_config_size_error = "snapconfig must contain two uint32 values";
constexpr auto snapshot_attestation_config_spacing_error = "snapconfig block_spacing must be greater than 0";
/// Startup must not expose a snapshot already rejected by replayed irreversible state.
constexpr auto snapshot_attestation_startup_verification_error =
   "Auto-fetched snapshot attestation verification failed during startup";

/// Startup diagnostic when endpoint metadata describes a different snapshot than the downloaded file.
constexpr auto snapshot_endpoint_block_mismatch_message =
   "Auto-fetched snapshot head #{} does not match endpoint metadata block #{}";

/// Startup diagnostic when endpoint metadata is missing from an auto-fetch operation.
constexpr auto snapshot_endpoint_metadata_missing_message =
   "Auto-fetched snapshot startup is missing its endpoint block metadata";

/// Startup diagnostic when a by-block endpoint returns a different block than requested.
constexpr auto snapshot_endpoint_requested_block_mismatch_message =
   "Snapshot endpoint returned block #{} for specifically requested block #{}";

/// Startup diagnostic when a numeric by-block URL segment does not fit the endpoint block type.
constexpr auto snapshot_endpoint_invalid_block_request_message =
   "Snapshot endpoint block path '{}' must be a decimal uint32 block number";

/// Log label for post-sync attestation record reads.
constexpr auto snapshot_attestation_record_log_prefix = "snapshot_attest";

/// Startup log for an auto-fetched snapshot entering strict post-sync verification.
constexpr auto snapshot_auto_fetched_loaded_log =
   "Auto-fetched snapshot loaded at block #{} with root hash {} on a {}-block cadence; "
   "will verify attestation after sync";

/// Startup log for an explicitly trusted manual snapshot.
constexpr auto snapshot_manual_loaded_log =
   "Trusted manual snapshot loaded at block #{}; on-chain attestation verification is disabled";

/// Fatal diagnostic when an auto-fetched snapshot never receives an attestation record.
constexpr auto snapshot_attestation_missing_record_log =
   "FATAL: No attested snapshot record found for block #{} after syncing {} blocks past it. "
   "Auto-fetched snapshots require on-chain attestation for security. The node has been stopped. "
   "It is highly recommended that you delete this chain state and acquire a snapshot from a trusted "
   "source before restarting.";

/// Fatal diagnostic when an auto-fetched snapshot disagrees with its attestation record.
constexpr auto snapshot_attestation_mismatch_log =
   "FATAL: Snapshot attestation mismatch for block #{}! On-chain block id/hash: {}/{}, loaded "
   "block id/hash: {}/{}. This snapshot does NOT match the on-chain attestation and MUST NOT be "
   "trusted - it may be corrupted or tampered with. The node has been stopped. It is highly "
   "recommended that you delete this chain state and acquire a new snapshot from a trusted source "
   "before restarting.";

/// Informational diagnostic after strict auto-fetched snapshot verification succeeds.
constexpr auto snapshot_attestation_verified_log =
   "Snapshot attestation verified successfully for block #{}: block id {} and hash {} "
   "match the on-chain record";

/// Fatal diagnostic when strict auto-fetched snapshot verification throws unexpectedly.
constexpr auto snapshot_attestation_verification_error_log =
   "FATAL: Error verifying snapshot attestation for block #{}: {}. "
   "The node has been stopped. It is highly recommended that you delete this chain state "
   "and acquire a new snapshot from a trusted source before restarting.";

/// Startup diagnostic when an endpoint advertises a snapshot that cannot receive an attestation.
constexpr auto snapshot_endpoint_unscheduled_block_message =
   "Snapshot endpoint returned unscheduled block #{}; auto-fetched snapshots must use exact "
   "{}-block cadence heights";

/// Off-thread table reads poll this interval so plugin shutdown and request deadlines take effect promptly.
constexpr std::chrono::milliseconds table_read_wait_poll_interval{200};

/** Log attended snapshot-bootstrap phase changes, transfer rate, percentage, and ETA. */
class snapshot_download_progress_logger {
public:
   /** Consume one transport status event. */
   void operator()(const fc::http_file_download_status& status) {
      const auto elapsed_seconds = static_cast<double>(status.elapsed.count()) / microseconds_per_second;
      if (status.phase != fc::http_file_download_phase::downloading &&
          status.phase != fc::http_file_download_phase::complete) {
         ilog("Snapshot download phase: {} (elapsed {:.1f}s; press Ctrl+C to cancel)",
              magic_enum::enum_name(status.phase), elapsed_seconds);
         return;
      }

      if (!_body_started_at) {
         _body_started_at = status.elapsed;
         _previous_status_at = status.elapsed;
         _previous_downloaded_bytes = status.downloaded_bytes;
      }

      const auto body_elapsed = status.elapsed - *_body_started_at;
      if (status.phase == fc::http_file_download_phase::complete) {
         const auto average_rate = rate_bytes_per_second(status.downloaded_bytes, body_elapsed);
         ilog("Snapshot download complete: {} bytes ({:.2f} MiB) in {:.1f}s, average {:.2f} MiB/s",
              status.downloaded_bytes, to_mebibytes(status.downloaded_bytes),
              static_cast<double>(body_elapsed.count()) / microseconds_per_second,
              to_mebibytes(average_rate));
         return;
      }

      const auto interval = status.elapsed - _previous_status_at;
      const auto interval_bytes = status.downloaded_bytes - _previous_downloaded_bytes;
      const auto current_rate = rate_bytes_per_second(interval_bytes, interval);
      _previous_status_at = status.elapsed;
      _previous_downloaded_bytes = status.downloaded_bytes;

      if (!status.total_bytes) {
         ilog("Downloaded {} bytes ({:.2f} MiB) at {:.2f} MiB/s; response size and ETA unavailable",
              status.downloaded_bytes, to_mebibytes(status.downloaded_bytes), to_mebibytes(current_rate));
         return;
      }

      const auto total_bytes = *status.total_bytes;
      const auto percentage = total_bytes == 0
                                 ? 100.0
                                 : 100.0 * static_cast<double>(status.downloaded_bytes) /
                                      static_cast<double>(total_bytes);
      if (current_rate == 0 || status.downloaded_bytes >= total_bytes) {
         ilog("Downloaded {} / {} bytes ({:.1f}%) at {:.2f} MiB/s; ETA unavailable",
              status.downloaded_bytes, total_bytes, percentage, to_mebibytes(current_rate));
         return;
      }

      const auto remaining_bytes = total_bytes - status.downloaded_bytes;
      const auto eta_seconds = static_cast<uint64_t>(
         std::ceil(static_cast<double>(remaining_bytes) / static_cast<double>(current_rate)));
      ilog("Downloaded {} / {} bytes ({:.1f}%) at {:.2f} MiB/s, ETA {}s",
           status.downloaded_bytes, total_bytes, percentage, to_mebibytes(current_rate), eta_seconds);
   }

private:
   static constexpr double microseconds_per_second = 1'000'000.0;

   /** Convert a byte count to MiB for operator-facing logs. */
   static double to_mebibytes(uint64_t bytes) {
      return static_cast<double>(bytes) / static_cast<double>(sysio::bytes_per_mebibyte);
   }

   /** Calculate whole bytes per second without overflowing intermediate integer arithmetic. */
   static uint64_t rate_bytes_per_second(uint64_t bytes, const fc::microseconds& elapsed) {
      if (bytes == 0 || elapsed.count() <= 0) {
         return 0;
      }
      return static_cast<uint64_t>(
         static_cast<double>(bytes) * microseconds_per_second / static_cast<double>(elapsed.count()));
   }

   std::optional<fc::microseconds> _body_started_at;
   fc::microseconds _previous_status_at;
   uint64_t _previous_downloaded_bytes = 0;
};

} // anonymous namespace

namespace std {
   // declare operator<< for boost program options of vector<string>
   std::ostream& operator<<(std::ostream& osm, const std::vector<std::string>& v) {
      auto size = v.size();
      osm << "{";
      for (size_t i = 0; i < size; ++i) {
         osm << v[i];
         if (i < size - 1) {
            osm << ", ";
         }
      }
      osm << "}";
      return osm;
   }
}

namespace sysio {

//declare operator<< and validate function for read_mode in the same namespace as read_mode itself
namespace chain {

std::ostream& operator<<(std::ostream& osm, sysio::chain::db_read_mode m) {
   if ( m == sysio::chain::db_read_mode::HEAD ) {
      osm << "head";
   } else if ( m == sysio::chain::db_read_mode::IRREVERSIBLE ) {
      osm << "irreversible";
   } else if ( m == sysio::chain::db_read_mode::SPECULATIVE ) {
      osm << "speculative";
   }

   return osm;
}

void validate(boost::any& v,
              const std::vector<std::string>& values,
              sysio::chain::db_read_mode* /* target_type */,
              int)
{
  using namespace boost::program_options;

  // Make sure no previous assignment to 'v' was made.
  validators::check_first_occurrence(v);

  // Extract the first string from 'values'. If there is more than
  // one string, it's an error, and exception will be thrown.
  std::string const& s = validators::get_single_string(values);

  if ( s == "head" ) {
     v = boost::any(sysio::chain::db_read_mode::HEAD);
  } else if ( s == "irreversible" ) {
     v = boost::any(sysio::chain::db_read_mode::IRREVERSIBLE);
  } else if ( s == "speculative" ) {
     v = boost::any(sysio::chain::db_read_mode::SPECULATIVE);
  } else {
     throw validation_error(validation_error::invalid_option_value);
  }
}

std::ostream& operator<<(std::ostream& osm, sysio::chain::validation_mode m) {
   if ( m == sysio::chain::validation_mode::FULL ) {
      osm << "full";
   } else if ( m == sysio::chain::validation_mode::LIGHT ) {
      osm << "light";
   }

   return osm;
}

void validate(boost::any& v,
              const std::vector<std::string>& values,
              sysio::chain::validation_mode* /* target_type */,
              int)
{
  using namespace boost::program_options;

  // Make sure no previous assignment to 'v' was made.
  validators::check_first_occurrence(v);

  // Extract the first string from 'values'. If there is more than
  // one string, it's an error, and exception will be thrown.
  std::string const& s = validators::get_single_string(values);

  if ( s == "full" ) {
     v = boost::any(sysio::chain::validation_mode::FULL);
  } else if ( s == "light" ) {
     v = boost::any(sysio::chain::validation_mode::LIGHT);
  } else {
     throw validation_error(validation_error::invalid_option_value);
  }
}

void validate(boost::any& v,
              const std::vector<std::string>& values,
              wasm_interface::vm_oc_enable* /* target_type */,
              int)
{
  using namespace boost::program_options;

  // Make sure no previous assignment to 'v' was made.
  validators::check_first_occurrence(v);

  // Extract the first string from 'values'. If there is more than
  // one string, it's an error, and exception will be thrown.
  std::string s = validators::get_single_string(values);
  boost::algorithm::to_lower(s);

  if (s == "auto") {
     v = boost::any(wasm_interface::vm_oc_enable::oc_auto);
  } else if (s == "all" || s == "true" || s == "on" || s == "yes" || s == "1") {
     v = boost::any(wasm_interface::vm_oc_enable::oc_all);
  } else if (s == "none" || s == "false" || s == "off" || s == "no" || s == "0") {
     v = boost::any(wasm_interface::vm_oc_enable::oc_none);
  } else {
     throw validation_error(validation_error::invalid_option_value);
  }
}

} // namespace chain

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::chain::config;
using namespace sysio::chain::plugin_interface;
using vm_type = wasm_interface::vm_type;
using fc::flat_map;

using boost::signals2::scoped_connection;

bool has_required_snapshot_attestation_schema(const abi_def& abi) {
   const auto table = std::ranges::find(abi.tables, snapshot_attest::table_snaprecords,
                                        &table_def::name);
   if (table == abi.tables.end()
       || table->type != snapshot_attest::type_snap_record
       || table->index_type != snapshot_attest::index_type_i64
       || table->table_id != snapshot_attestation_table_id()
       || table->key_names != std::vector<field_name>{snapshot_attest::field::block_num}
       || table->key_types != std::vector<type_name>{snapshot_attest::abi_type::uint64}) {
      return false;
   }

   const auto config_table = std::ranges::find(abi.tables, snapshot_attest::table_snapconfig,
                                               &table_def::name);
   if (config_table == abi.tables.end()
       || config_table->type != snapshot_attest::type_snap_config
       || config_table->index_type != snapshot_attest::index_type_i64
       || config_table->table_id != snapshot_attestation_config_table_id()
       || config_table->key_names != std::vector<field_name>{snapshot_attest::field::name}
       || config_table->key_types != std::vector<type_name>{snapshot_attest::abi_type::name}) {
      return false;
   }

   const auto record = std::ranges::find(abi.structs, snapshot_attest::type_snap_record,
                                         &struct_def::name);
   const std::vector<field_def> expected_fields = {
      {snapshot_attest::field::block_num, snapshot_attest::abi_type::uint32},
      {snapshot_attest::field::block_id, snapshot_attest::abi_type::checksum256},
      {snapshot_attest::field::snapshot_hash, snapshot_attest::abi_type::checksum256},
      {snapshot_attest::field::attested_at_block, snapshot_attest::abi_type::uint32},
   };
   if (record == abi.structs.end() || !record->base.empty()
       || record->fields.size() < expected_fields.size()
       || !std::equal(expected_fields.begin(), expected_fields.end(), record->fields.begin())) {
      return false;
   }

   const auto config = std::ranges::find(abi.structs, snapshot_attest::type_snap_config,
                                         &struct_def::name);
   const std::vector<field_def> expected_config_fields = {
      {snapshot_attest::field::min_providers, snapshot_attest::abi_type::uint32},
      {snapshot_attest::field::block_spacing, snapshot_attest::abi_type::uint32},
   };
   return config != abi.structs.end() && config->base.empty()
          && config->fields == expected_config_fields;
}

snapshot_attestation_config read_snapshot_attestation_config(const chain::kv_store& store) {
   const chain::name table_name{snapshot_attest::table_snapconfig};
   std::array<char, chain::kv_pri_key_size> key;
   chain::kv_encode_be64(key.data(), table_name.to_uint64_t());
   const auto row = store.find_row(
      config::system_account_name, chain::compute_table_id(table_name.to_uint64_t()),
      std::string_view{key.data(), key.size()});
   snapshot_attestation_config result;
   if (!row)
      return result;

   SYS_ASSERT(row->value.size() == sizeof(result.min_providers) + sizeof(result.block_spacing),
              plugin_config_exception, snapshot_attestation_config_size_error);
   fc::datastream<const char*> data(row->value.data(), row->value.size());
   fc::raw::unpack(data, result.min_providers);
   fc::raw::unpack(data, result.block_spacing);
   SYS_ASSERT(snapshot_attest::is_valid_block_spacing(result.block_spacing), plugin_config_exception,
              snapshot_attestation_config_spacing_error);
   return result;
}

bool snapshot_endpoint_block_matches(uint32_t advertised_block_num,
                                     uint32_t loaded_block_num,
                                     uint32_t block_spacing) {
   return advertised_block_num == loaded_block_num
          && snapshot_attest::is_scheduled_block(loaded_block_num, block_spacing);
}

bool snapshot_endpoint_request_matches(const std::optional<uint32_t>& requested_block_num,
                                       uint32_t advertised_block_num) {
   return !requested_block_num || *requested_block_num == advertised_block_num;
}

std::optional<uint32_t> parse_snapshot_endpoint_block_num(std::string_view segment) {
   if (segment.empty()) {
      return std::nullopt;
   }

   uint32_t block_num = 0;
   const char* const begin = segment.data();
   const char* const end = begin + segment.size();
   const auto [parsed_end, error] = std::from_chars(begin, end, block_num);
   if (error != std::errc{} || parsed_end != end) {
      return std::nullopt;
   }
   return block_num;
}

bool snapshot_attestation_record_matches(
   const block_id_type& loaded_block_id,
   const fc::crypto::blake3& loaded_snapshot_hash,
   const block_id_type& attested_block_id,
   std::string_view attested_snapshot_hash) {
   return loaded_block_id == attested_block_id
          && loaded_snapshot_hash.str() == attested_snapshot_hash;
}

chain_apis::read_only::get_table_rows_params
make_snapshot_attestation_record_query(uint32_t block_num) {
   chain_apis::read_only::get_table_rows_params params;
   params.json        = true;
   params.code        = config::system_account_name;
   params.scope       = config::system_account_name.to_string();
   params.table       = snapshot_attest::table_snaprecords;
   params.lower_bound = fc::json::to_string(
      fc::mutable_variant_object()(snapshot_attest::field::block_num, block_num),
      fc::time_point::maximum());
   params.limit       = 1;
   params.values_only = true;
   return params;
}

class chain_plugin_impl {
public:
   chain_plugin_impl()
   :accepted_block_header_channel(app().get_channel<channels::accepted_block_header>())
   ,accepted_block_channel(app().get_channel<channels::accepted_block>())
   ,irreversible_block_channel(app().get_channel<channels::irreversible_block>())
   ,applied_transaction_channel(app().get_channel<channels::applied_transaction>())
   ,incoming_transaction_async_method(app().get_method<incoming::methods::transaction_async>())
   {}

   std::filesystem::path             finalizers_dir;
   std::filesystem::path             blocks_dir;
   std::filesystem::path             state_dir;
   bool                              readonly = false;
   flat_map<uint32_t, block_id_type> loaded_checkpoints;
   bool                              accept_votes = false;
   bool                              accept_transactions     = false;
   bool                              api_accept_transactions = true;
   bool                              account_queries_enabled = false;

   std::optional<controller::config> chain_config;
   std::optional<controller>         chain;
   std::optional<genesis_state>      genesis;
   std::optional<vm_type>            wasm_runtime;
   fc::microseconds                  abi_serializer_max_time_us;
   std::optional<std::filesystem::path>          snapshot_path;

   /// Auto-fetched snapshot height awaiting post-sync attestation verification.
   std::optional<uint32_t>    snapshot_loaded_block_num;
   /// Block height advertised by the endpoint for the downloaded snapshot.
   std::optional<uint32_t>    snapshot_endpoint_block_num;
   /// Block ID loaded from the auto-fetched snapshot and compared with the attested tuple.
   block_id_type              snapshot_loaded_block_id;
   /// BLAKE3 root loaded from the auto-fetched snapshot and compared with the attested tuple.
   fc::crypto::blake3         snapshot_loaded_root_hash;
   /// Fixed startup configuration shared by provider, endpoint verification and snapshot serving.
   std::optional<snapshot_attestation_config> snapshot_attestation_startup_config;
   /// Whether the configured snapshot path was populated by --snapshot-endpoint.
   bool                       snapshot_auto_fetched = false;

   // --native-contract mappings: account -> path to .so
   std::vector<std::pair<chain::name, std::filesystem::path>> native_contracts;
#ifdef SYSIO_NATIVE_MODULE_RUNTIME_ENABLED
   webassembly::native_module::native_module_overlay native_overlay_;
#endif


   // retained references to channels for easy publication
   channels::accepted_block_header::channel_type&  accepted_block_header_channel;
   channels::accepted_block::channel_type&         accepted_block_channel;
   channels::irreversible_block::channel_type&     irreversible_block_channel;
   channels::applied_transaction::channel_type&    applied_transaction_channel;

   // retained references to methods for easy calling
   incoming::methods::transaction_async::method_type& incoming_transaction_async_method;

   // method provider handles
   methods::get_block_by_id::method_type::handle                     get_block_by_id_provider;
   methods::get_head_block_id::method_type::handle                   get_head_block_id_provider;

   // scoped connections for chain controller
   std::optional<scoped_connection>                                   accepted_block_header_connection;
   std::optional<scoped_connection>                                   accepted_block_connection;
   std::optional<scoped_connection>                                   irreversible_block_connection;
   std::optional<scoped_connection>                                   applied_transaction_connection;
   std::optional<scoped_connection>                                   block_start_connection;

   std::optional<chain_apis::get_info_db>                             _get_info_db;
   std::optional<chain_apis::account_query_db>                        _account_query_db;
   std::optional<chain_apis::trx_retry_db>                            _trx_retry_db;
   chain_apis::trx_finality_status_processing_ptr                     _trx_finality_status_processing;
   std::optional<chain_apis::tracked_votes>                           _last_tracked_votes;

   static void handle_guard_exception(const chain::guard_exception& e);
   void do_hard_replay(const variables_map& options);
   void enable_accept_transactions();
   void plugin_initialize(const variables_map& options);
   void plugin_startup();
   /// Validate an auto-fetched snapshot's table schemas before replay begins.
   void require_snapshot_attestation_schema() const;
   /// Read and validate auto-fetched snapshot configuration, with loaded-state recovery guidance.
   snapshot_attestation_config require_snapshot_attestation_configuration() const;
   /// Verify the loaded snapshot against its on-chain attestation. Invoked from the
   /// irreversible-block handler with the just-finalized block; retries on later finalized
   /// blocks until the attestation record appears or the node catches up to the chain tip.
   /// Return false only when verification rejects the snapshot, not on an unrelated shutdown request.
   bool verify_snapshot_attestation(const signed_block_ptr& lib_block);
   /// Download and hash-check a bounded snapshot from a remote provider, leaving snapshot_path
   /// pointing at the downloaded file for the normal snapshot-load path to consume.
   void fetch_snapshot_from_endpoint(
      const std::string& endpoint_url,
      const fc::http_file_download_options& download_options,
      fc::http::transport_options transport_options);

private:
   static void log_guard_exception(const chain::guard_exception& e);
};

chain_plugin::chain_plugin()
:my(new chain_plugin_impl()) {
   app().register_config_type<sysio::chain::db_read_mode>();
   app().register_config_type<sysio::chain::validation_mode>();
   app().register_config_type<chainbase::pinnable_mapped_file::map_mode>();
   app().register_config_type<sysio::chain::wasm_interface::vm_type>();
   app().register_config_type<sysio::chain::wasm_interface::vm_oc_enable>();
}

chain_plugin::~chain_plugin() = default;

void chain_plugin::set_program_options(options_description& cli, options_description& cfg)
{
   // build wasm_runtime help text
   std::string wasm_runtime_opt = "Override default WASM runtime (";
   std::string wasm_runtime_desc;
   std::string delim;
#ifdef SYSIO_SYS_VM_JIT_RUNTIME_ENABLED
   wasm_runtime_opt += " \"sys-vm-jit\"";
   wasm_runtime_desc += "\"sys-vm-jit\" : A WebAssembly runtime that compiles WebAssembly code to native x86 code prior to execution.\n";
   delim = ", ";
#endif

#ifdef SYSIO_SYS_VM_RUNTIME_ENABLED
   wasm_runtime_opt += delim + "\"sys-vm\"";
   wasm_runtime_desc += "\"sys-vm\" : A WebAssembly interpreter.\n";
   delim = ", ";
#endif

   wasm_runtime_opt += ")\n" + wasm_runtime_desc;

   std::string default_wasm_runtime_str= sysio::chain::wasm_interface::vm_type_string(sysio::chain::config::default_wasm_runtime);

   cfg.add_options()
         ("blocks-dir", bpo::value<std::filesystem::path>()->default_value("blocks"),
          "the location of the blocks directory (absolute path or relative to application data dir)")
         ("blocks-log-stride", bpo::value<uint32_t>(),
         "split the block log file when the head block number is the multiple of the stride\n"
         "When the stride is reached, the current block log and index will be renamed '<blocks-retained-dir>/blocks-<start num>-<end num>.log/index'\n"
         "and a new current block log and index will be created with the most recent block. All files following\n"
         "this format will be used to construct an extended block log.")
         ("max-retained-block-files", bpo::value<uint32_t>(),
          "the maximum number of blocks files to retain so that the blocks in those files can be queried.\n"
          "When the number is reached, the oldest block file would be moved to archive dir or deleted if the archive dir is empty.\n"
          "The retained block log files should not be manipulated by users." )
         ("blocks-retained-dir", bpo::value<std::filesystem::path>(),
          "the location of the blocks retained directory (absolute path or relative to blocks dir).\n"
          "If the value is empty, it is set to the value of blocks dir.")
         ("blocks-archive-dir", bpo::value<std::filesystem::path>(),
          "the location of the blocks archive directory (absolute path or relative to blocks dir).\n"
          "If the value is empty, blocks files beyond the retained limit will be deleted.\n"
          "All files in the archive directory are completely under user's control, i.e. they won't be accessed by nodeop anymore.")
         ("state-dir", bpo::value<std::filesystem::path>()->default_value(config::default_state_dir_name),
          "the location of the state directory (absolute path or relative to application data dir)")
         ("finalizers-dir", bpo::value<std::filesystem::path>()->default_value(config::default_finalizers_dir_name),
          "the location of the finalizers safety data directory (absolute path or relative to application data dir)")
         ("protocol-features-dir", bpo::value<std::filesystem::path>()->default_value("protocol_features"),
          "the location of the protocol_features directory (absolute path or relative to application config dir)")
         ("checkpoint", bpo::value<vector<string>>()->composing(), "Pairs of [BLOCK_NUM,BLOCK_ID] that should be enforced as checkpoints.")
         ("wasm-runtime", bpo::value<sysio::chain::wasm_interface::vm_type>()->value_name("runtime")->notifier([](const auto& vm){
            if(vm == wasm_interface::vm_type::sys_vm_oc)
               wlog("sys-vm-oc-forced mode is not supported. It is for development purposes only");
         })->default_value(sysio::chain::config::default_wasm_runtime, default_wasm_runtime_str), wasm_runtime_opt.c_str()
         )
#ifdef SYSIO_NATIVE_MODULE_RUNTIME_ENABLED
         ("native-contract", bpo::value<vector<string>>()->composing(),
          "Route execution of a contract through a native .so for debugger support.\n"
          "Format: account:/path/to/contract_native.so\n"
          "May be specified multiple times. Normal WASM runtime handles all other contracts.\n"
          "State data is automatically copied to .native-debug/ directories to protect originals.")
#endif
         ("profile-account", boost::program_options::value<vector<string>>()->composing(),
          "The name of an account whose code will be profiled")
         ("abi-serializer-max-time-ms", bpo::value<uint32_t>()->default_value(config::default_abi_serializer_max_time_us / 1000),
          "Override default maximum ABI serialization time allowed in ms")
         ("chain-state-db-size-mb", bpo::value<uint64_t>()->default_value(config::default_state_size / (1024  * 1024)), "Maximum size (in MiB) of the chain state database")
         ("chain-state-db-guard-size-mb", bpo::value<uint64_t>()->default_value(config::default_state_guard_size / (1024  * 1024)), "Safely shut down node when free space remaining in the chain state database drops below this size (in MiB).")
         ("signature-cpu-billable-pct", bpo::value<uint32_t>()->default_value(config::default_sig_cpu_bill_pct / config::percent_1),
          "Percentage of actual signature recovery cpu to bill. Whole number percentages, e.g. 50 for 50%")
         ("chain-threads", bpo::value<uint16_t>()->default_value(config::default_controller_thread_pool_size),
          "Number of worker threads in controller thread pool")
         ("vote-threads", bpo::value<uint16_t>(),
          "Number of worker threads in vote processor thread pool. If set to 0, voting disabled, votes are not propagatged on P2P network. Defaults to 4 on producer nodes.")
         ("contracts-console", bpo::bool_switch()->default_value(false),
          "print contract's output to console")
         ("deep-mind", bpo::bool_switch()->default_value(false),
          "print deeper information about chain operations")
         ("actor-whitelist", boost::program_options::value<vector<string>>()->composing()->multitoken(),
          "Account added to actor whitelist (may specify multiple times)")
         ("actor-blacklist", boost::program_options::value<vector<string>>()->composing()->multitoken(),
          "Account added to actor blacklist (may specify multiple times)")
         ("contract-whitelist", boost::program_options::value<vector<string>>()->composing()->multitoken(),
          "Contract account added to contract whitelist (may specify multiple times)")
         ("contract-blacklist", boost::program_options::value<vector<string>>()->composing()->multitoken(),
          "Contract account added to contract blacklist (may specify multiple times)")
         ("action-blacklist", boost::program_options::value<vector<string>>()->composing()->multitoken(),
          "Action (in the form code::action) added to action blacklist (may specify multiple times)")
         ("key-blacklist", boost::program_options::value<vector<string>>()->composing()->multitoken(),
          "Public key added to blacklist of keys that should not be included in authorities (may specify multiple times)")
         ("sender-bypass-whiteblacklist", boost::program_options::value<vector<string>>()->composing()->multitoken(),
          "Deferred transactions sent by accounts in this list do not have any of the subjective whitelist/blacklist checks applied to them (may specify multiple times)")
         ("read-mode", boost::program_options::value<sysio::chain::db_read_mode>()->default_value(sysio::chain::db_read_mode::HEAD),
          "Database read mode (\"head\", \"irreversible\", \"speculative\").\n"
          "In \"head\" mode: database contains state changes up to the head block; transactions received by the node are relayed if valid.\n"
          "In \"irreversible\" mode: database contains state changes up to the last irreversible block; "
          "transactions received by the node are speculatively executed and relayed if valid.\n"
          "In \"speculative\" mode: database contains state changes by transactions in the blockchain "
          "up to the head block as well as some transactions not yet included in the blockchain; transactions received by the node are relayed if valid.\n"
          )
         ( "api-accept-transactions", bpo::value<bool>()->default_value(true), "Allow API transactions to be evaluated and relayed if valid.")
         ("validation-mode", boost::program_options::value<sysio::chain::validation_mode>()->default_value(sysio::chain::validation_mode::FULL),
          "Chain validation mode (\"full\" or \"light\").\n"
          "In \"full\" mode all incoming blocks will be fully validated.\n"
          "In \"light\" mode all incoming blocks headers will be fully validated; transactions in those validated blocks will be trusted \n")
         ("disable-ram-billing-notify-checks", bpo::bool_switch()->default_value(false),
          "Disable the check which subjectively fails a transaction if a contract bills more RAM to another account within the context of a notification handler (i.e. when the receiver is not the code of the action).")
         ("trusted-producer", bpo::value<vector<string>>()->composing(), "Indicate a producer whose blocks headers signed by it will be fully validated, but transactions in those validated blocks will be trusted.")
         ("database-map-mode", bpo::value<chainbase::pinnable_mapped_file::map_mode>()->default_value(chainbase::pinnable_mapped_file::map_mode::mapped),
          "Database map mode (\"mapped\", \"mapped_private\", \"heap\", or \"locked\").\n"
          "In \"mapped\" mode database is memory mapped as a file.\n"
          "In \"mapped_private\" mode database is memory mapped as a file using a private mapping (no disk writeback until program exit).\n"
#ifndef _WIN32
          "In \"heap\" mode database is preloaded in to swappable memory and will use huge pages if available.\n"
          "In \"locked\" mode database is preloaded, locked in to memory, and will use huge pages if available.\n"
#endif
         )

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
         ("sys-vm-oc-cache-size-mb", bpo::value<uint64_t>()->default_value(sysvmoc::config().cache_size / (1024u*1024u)), "Maximum size (in MiB) of the SYS VM OC code cache")
         ("sys-vm-oc-compile-threads", bpo::value<uint64_t>()->default_value(1u)->notifier([](const auto t) {
               if(t == 0) {
                  elog("sys-vm-oc-compile-threads must be set to a non-zero value");
                  SYS_ASSERT(false, plugin_exception, "");
               }
         }), "Number of threads to use for SYS VM OC tier-up")
         ("sys-vm-oc-enable", bpo::value<chain::wasm_interface::vm_oc_enable>()->default_value(chain::wasm_interface::vm_oc_enable::oc_auto),
          "Enable SYS VM OC tier-up runtime ('auto', 'all', 'none').\n"
          "'auto' - SYS VM OC tier-up is enabled for sysio.* accounts, read-only trxs, and except on producers applying blocks.\n"
          "'all'  - SYS VM OC tier-up is enabled for all contract execution.\n"
          "'none' - SYS VM OC tier-up is completely disabled.\n")
         ("sys-vm-oc-whitelist", bpo::value<vector<string>>()->composing()->multitoken()->default_value(std::vector<string>{"wire"}),
          "SYS VM OC tier-up whitelist account suffixes for tier-up runtime 'auto'.")
#endif
         ("enable-account-queries", bpo::value<bool>()->default_value(false), "enable queries to find accounts by various metadata.")
         ("transaction-retry-max-storage-size-gb", bpo::value<uint64_t>(),
          "Maximum size (in GiB) allowed to be allocated for the Transaction Retry feature. Setting above 0 enables this feature.")
         ("transaction-retry-interval-sec", bpo::value<uint32_t>()->default_value(20),
          "How often, in seconds, to resend an incoming transaction to network if not seen in a block.\n"
          "Needs to be at least twice as large as p2p-dedup-cache-expire-time-sec.")
         ("transaction-retry-max-expiration-sec", bpo::value<uint32_t>()->default_value(120),
          "Maximum allowed transaction expiration for retry transactions, will retry transactions up to this value.\n"
          "Should be larger than transaction-retry-interval-sec.")
         ("transaction-finality-status-max-storage-size-gb", bpo::value<uint64_t>(),
          "Maximum size (in GiB) allowed to be allocated for the Transaction Finality Status feature. Setting above 0 enables this feature.")
         ("transaction-finality-status-success-duration-sec", bpo::value<uint64_t>()->default_value(config::default_max_transaction_finality_status_success_duration_sec),
          "Duration (in seconds) a successful transaction's Finality Status will remain available from being first identified.")
         ("transaction-finality-status-failure-duration-sec", bpo::value<uint64_t>()->default_value(config::default_max_transaction_finality_status_failure_duration_sec),
          "Duration (in seconds) a failed transaction's Finality Status will remain available from being first identified.")
         ("disable-replay-opts", bpo::bool_switch()->default_value(false),
          "disable optimizations that specifically target replay")
         ("integrity-hash-on-start", bpo::bool_switch(), "Log the state integrity hash on startup")
         ("integrity-hash-on-stop", bpo::bool_switch(), "Log the state integrity hash on shutdown");

    cfg.add_options()("block-log-retain-blocks", bpo::value<uint32_t>(), "If set to greater than 0, periodically prune the block log to store only configured number of most recent blocks.\n"
        "If set to 0, no blocks are be written to the block log; block log file is removed after startup.");


   cli.add_options()
         ("genesis-json", bpo::value<std::filesystem::path>(), "File to read Genesis State from")
         ("genesis-timestamp", bpo::value<string>(), "override the initial timestamp in the Genesis State file")
         ("print-genesis-json", bpo::bool_switch()->default_value(false),
          "extract genesis_state from blocks.log as JSON, print to console, and exit")
         ("extract-genesis-json", bpo::value<std::filesystem::path>(),
          "extract genesis_state from blocks.log as JSON, write into specified file, and exit")
         ("print-build-info", bpo::bool_switch()->default_value(false),
          "print build environment information to console as JSON and exit")
         ("extract-build-info", bpo::value<std::filesystem::path>(),
          "extract build environment information as JSON, write into specified file, and exit")
         ("force-all-checks", bpo::bool_switch()->default_value(false),
          "do not skip any validation checks while replaying blocks (useful for replaying blocks from untrusted source)")
         ("replay-blockchain", bpo::bool_switch()->default_value(false),
          "clear chain state database and replay all blocks")
         ("hard-replay-blockchain", bpo::bool_switch()->default_value(false),
          "clear chain state database, recover as many blocks as possible from the block log, and then replay those blocks")
         ("delete-all-blocks", bpo::bool_switch()->default_value(false),
          "clear chain state database and block log")
         ("truncate-at-block", bpo::value<uint32_t>()->default_value(0),
          "Stop hard replay / block log recovery at this block number (if non-zero). "
          "Can also be used with terminate-at-block to prune any received blocks from fork database on exit.")
         ("terminate-at-block", bpo::value<uint32_t>()->default_value(0),
          "Stops the node after reaching the specified block number (if non-zero). "
          "Use RPC endpoint /v1/producer/pause_at_block to pause at a specific block instead. "
          "Combine with truncate-at-block to prune blocks beyond the specified number from the fork database on exit.")
         ("snapshot", bpo::value<std::filesystem::path>(), "File to read Snapshot State from")
         ("snapshot-endpoint", bpo::value<std::string>(),
          "Fetch snapshot from URL and bootstrap.\n"
          "URL formats:\n"
          "  http://host:port           - fetches latest snapshot\n"
          "  http://host:port/50000     - fetches snapshot at block 50000\n"
          "  https://host:port          - fetches latest snapshot\n"
          "  https://host:port/50000    - fetches snapshot at block 50000\n"
          "Requires empty database (use --delete-all-blocks to clear existing data).")
         ;
      sysio::outbound_http::add_transport_program_options(
         cfg,
         snapshot_transport_option_names,
         "snapshot endpoint");

}

#define LOAD_VALUE_SET(options, op_name, container) \
if( options.count(op_name) ) { \
   const std::vector<std::string>& ops = options[op_name].as<std::vector<std::string>>(); \
   for( const auto& v : ops ) { \
      container.emplace( sysio::chain::name( v ) ); \
   } \
}

fc::time_point calculate_genesis_timestamp( string tstr ) {
   fc::time_point genesis_timestamp;
   if( strcasecmp (tstr.c_str(), "now") == 0 ) {
      genesis_timestamp = fc::time_point::now();
   } else {
      genesis_timestamp = time_point::from_iso_string( tstr );
   }

   auto epoch_us = genesis_timestamp.time_since_epoch().count();
   auto diff_us = epoch_us % config::block_interval_us;
   if (diff_us > 0) {
      auto delay_us = (config::block_interval_us - diff_us);
      genesis_timestamp += fc::microseconds(delay_us);
      dlog("pausing {} microseconds to the next interval", delay_us);
   }

   ilog( "Adjusting genesis timestamp to {}", genesis_timestamp );
   return genesis_timestamp;
}

void clear_directory_contents( const std::filesystem::path& p ) {
   using std::filesystem::directory_iterator;

   if( !std::filesystem::is_directory( p ) )
      return;

   for( directory_iterator enditr, itr{p}; itr != enditr; ++itr ) {
      std::filesystem::remove_all( itr->path() );
   }
}

namespace {
  // This can be removed when versions of sysio that support reversible chainbase state file no longer supported.
  void upgrade_from_reversible_to_fork_db(chain_plugin_impl* my) {
     std::filesystem::path old_fork_db = my->chain_config->state_dir / config::fork_db_filename;
     std::filesystem::path new_fork_db = my->blocks_dir / config::reversible_blocks_dir_name / config::fork_db_filename;
     if( std::filesystem::exists( old_fork_db ) && std::filesystem::is_regular_file( old_fork_db ) ) {
        bool copy_file = false;
        if( std::filesystem::exists( new_fork_db ) && std::filesystem::is_regular_file( new_fork_db ) ) {
           if( std::filesystem::last_write_time( old_fork_db ) > std::filesystem::last_write_time( new_fork_db ) ) {
              copy_file = true;
           }
        } else {
           copy_file = true;
           std::filesystem::create_directories( my->blocks_dir / config::reversible_blocks_dir_name );
        }
        if( copy_file ) {
           std::filesystem::rename( old_fork_db, new_fork_db );
        } else {
           std::filesystem::remove( old_fork_db );
        }
     }
  }
}

void
chain_plugin_impl::do_hard_replay(const variables_map& options) {
   ilog( "Hard replay requested: deleting state database" );
   clear_directory_contents( chain_config->state_dir );
   auto backup_dir = block_log::repair_log( blocks_dir, options.at( "truncate-at-block" ).as<uint32_t>(), config::reversible_blocks_dir_name);
}

void chain_plugin_impl::plugin_initialize(const variables_map& options) {
   try {
      ilog("initializing chain plugin");
      auto& sig_plug = app().get_plugin<signature_provider_manager_plugin>();
      if (!sig_plug.has_signature_providers(std::array{crypto::chain_key_type_wire})) {
         sig_plug.register_default_signature_providers({crypto::chain_key_type_wire});
      }
      // Only auto-register BLS default for producer nodes (finalizers).
      // Batch operator / underwriter nodes run in irreversible mode and must
      // not have finalizer keys configured.
      if (options.count("producer-name") &&
          !sig_plug.has_signature_providers(std::array{crypto::chain_key_type_wire_bls})) {
         sig_plug.register_default_signature_providers({crypto::chain_key_type_wire_bls});
      }

      auto producer_sig_prov = sig_plug.query_providers(std::nullopt,std::nullopt,crypto::chain_key_type_wire).front();
      fc::crypto::signature_provider_ptr finalizer_sig_prov;
      {
         auto bls_providers = sig_plug.query_providers(std::nullopt,std::nullopt,crypto::chain_key_type_wire_bls);
         if (!bls_providers.empty()) finalizer_sig_prov = bls_providers.front();
      }

      chain_config = controller::config();

      if( options.at( "print-build-info" ).as<bool>() || options.contains( "extract-build-info") ) {
         if( options.at( "print-build-info" ).as<bool>() ) {
            ilog( "Build environment JSON:\n{}", json::to_pretty_string( chainbase::environment() ) );
         }
         if( options.contains( "extract-build-info") ) {
            auto p = options.at( "extract-build-info" ).as<std::filesystem::path>();

            if( p.is_relative()) {
               p = std::filesystem::current_path() / p;
            }

            SYS_ASSERT( fc::json::save_to_file( chainbase::environment(), p, true ), misc_exception,
                        "Error occurred while writing build info JSON to '{}'",
                        p.string()
            );

            ilog( "Saved build info JSON to '{}'", p.string() );
         }

         SYS_THROW( node_management_success, "reported build environment information" );
      }

      LOAD_VALUE_SET( options, "sender-bypass-whiteblacklist", chain_config->sender_bypass_whiteblacklist );
      LOAD_VALUE_SET( options, "actor-whitelist", chain_config->actor_whitelist );
      LOAD_VALUE_SET( options, "actor-blacklist", chain_config->actor_blacklist );
      LOAD_VALUE_SET( options, "contract-whitelist", chain_config->contract_whitelist );
      LOAD_VALUE_SET( options, "contract-blacklist", chain_config->contract_blacklist );
      LOAD_VALUE_SET( options, "sys-vm-oc-whitelist", chain_config->sys_vm_oc_whitelist_suffixes);

      LOAD_VALUE_SET( options, "trusted-producer", chain_config->trusted_producers );

      if (!chain_config->sys_vm_oc_whitelist_suffixes.empty()) {
         const auto& wl = chain_config->sys_vm_oc_whitelist_suffixes;
         std::string s = std::accumulate(std::next(wl.begin()), wl.end(),
                                         wl.begin()->to_string(),
                                         [](std::string a, account_name b) -> std::string {
                                            return std::move(a) + ", " + b.to_string();
                                         });
         ilog("sys-vm-oc-whitelist accounts: {}", s);
      }
      if( options.count( "action-blacklist" )) {
         const std::vector<std::string>& acts = options["action-blacklist"].as<std::vector<std::string>>();
         auto& list = chain_config->action_blacklist;
         for( const auto& a : acts ) {
            auto pos = a.find( "::" );
            SYS_ASSERT( pos != std::string::npos, plugin_config_exception, "Invalid entry in action-blacklist: '{}'", a);
            account_name code( a.substr( 0, pos ));
            action_name act( a.substr( pos + 2 ));
            list.emplace( code, act );
         }
      }

      if( options.contains( "key-blacklist" )) {
         const std::vector<std::string>& keys = options["key-blacklist"].as<std::vector<std::string>>();
         auto& list = chain_config->key_blacklist;
         for( const auto& key_str : keys ) {
            list.emplace( public_key_type::from_string(key_str) );
         }
      }

      if( options.count( "finalizers-dir" )) {
         auto fd = options.at( "finalizers-dir" ).as<std::filesystem::path>();
         if( fd.is_relative())
            finalizers_dir = app().data_dir() / fd;
         else
            finalizers_dir = fd;
      }

      if( options.count( "blocks-dir" )) {
         auto bld = options.at( "blocks-dir" ).as<std::filesystem::path>();
         if( bld.is_relative())
            blocks_dir = app().data_dir() / bld;
         else
            blocks_dir = bld;
      }

      if( options.contains( "state-dir" )) {
         auto sd = options.at( "state-dir" ).as<std::filesystem::path>();
         if( sd.is_relative())
            state_dir = app().data_dir() / sd;
         else
            state_dir = sd;
      }

      protocol_feature_set pfs;
      {
         std::filesystem::path protocol_features_dir;
         auto pfd = options.at( "protocol-features-dir" ).as<std::filesystem::path>();
         if( pfd.is_relative())
            protocol_features_dir = app().config_dir() / pfd;
         else
            protocol_features_dir = pfd;

         pfs = initialize_protocol_features( protocol_features_dir );
      }

      if( options.contains("checkpoint") ) {
         auto cps = options.at("checkpoint").as<vector<string>>();
         loaded_checkpoints.reserve(cps.size());
         for( const auto& cp : cps ) {
            auto item = fc::json::from_string(cp).as<std::pair<uint32_t,block_id_type>>();
            auto itr = loaded_checkpoints.find(item.first);
            if( itr != loaded_checkpoints.end() ) {
               SYS_ASSERT( itr->second == item.second,
                           plugin_config_exception,
                          "redefining existing checkpoint at block number {}: original: {} new: {}",
                          item.first, itr->second, item.second
               );
            } else {
               loaded_checkpoints[item.first] = item.second;
            }
         }
      }

      if( options.contains( "wasm-runtime" ))
         wasm_runtime = options.at( "wasm-runtime" ).as<vm_type>();

      LOAD_VALUE_SET( options, "profile-account", chain_config->profile_accounts );

      if( options.count( "native-contract" )) {
         const auto& nc_opts = options["native-contract"].as<std::vector<std::string>>();
         for( const auto& nc : nc_opts ) {
            auto colon = nc.find(':');
            SYS_ASSERT( colon != std::string::npos && colon > 0 && colon + 1 < nc.size(),
                        plugin_config_exception,
                        "Invalid --native-contract format '{}'. Expected account:/path/to/contract.so", nc );
            auto acct = chain::name( nc.substr(0, colon) );
            auto so_path = std::filesystem::path( nc.substr(colon + 1) );
            SYS_ASSERT( std::filesystem::exists(so_path), plugin_config_exception,
                        "Native contract .so not found: {}", so_path.string() );
            native_contracts.emplace_back( acct, std::move(so_path) );
            ilog( "Native contract debug: {} -> {}", acct, native_contracts.back().second.string() );
         }
      }

      abi_serializer_max_time_us = fc::microseconds(options.at("abi-serializer-max-time-ms").as<uint32_t>() * 1000);

      chain_config->finalizers_dir = finalizers_dir;
      chain_config->blocks_dir = blocks_dir;
      chain_config->state_dir = state_dir;
      chain_config->read_only = readonly;

      if (auto resmon_plugin = app().find_plugin<resource_monitor_plugin>()) {
        resmon_plugin->monitor_directory(chain_config->blocks_dir);
        resmon_plugin->monitor_directory(chain_config->state_dir);
      }

      if( options.contains( "chain-state-db-size-mb" )) {
         chain_config->state_size = options.at( "chain-state-db-size-mb" ).as<uint64_t>() * 1024 * 1024;
         SYS_ASSERT( chain_config->state_size <= 8ull * 1024 * 1024 * 1024 * 1024, plugin_config_exception,
                     "The maximum supported size for the chain state db (chain-state-db-size-mb) is 8TiB" );
      }

      if( options.contains( "chain-state-db-guard-size-mb" ))
         chain_config->state_guard_size = options.at( "chain-state-db-guard-size-mb" ).as<uint64_t>() * 1024 * 1024;

      if( options.contains( "transaction-finality-status-max-storage-size-gb" )) {
         const uint64_t max_storage_size = options.at( "transaction-finality-status-max-storage-size-gb" ).as<uint64_t>() * 1024 * 1024 * 1024;
         if (max_storage_size > 0) {
            const fc::microseconds success_duration = fc::seconds(options.at( "transaction-finality-status-success-duration-sec" ).as<uint64_t>());
            const fc::microseconds failure_duration = fc::seconds(options.at( "transaction-finality-status-failure-duration-sec" ).as<uint64_t>());
            _trx_finality_status_processing.reset(
               new chain_apis::trx_finality_status_processing(max_storage_size, success_duration, failure_duration));
         }
      }

      if( options.count( "chain-threads" )) {
         chain_config->chain_thread_pool_size = options.at( "chain-threads" ).as<uint16_t>();
         SYS_ASSERT( chain_config->chain_thread_pool_size > 0, plugin_config_exception,
                     "chain-threads {} must be greater than 0", chain_config->chain_thread_pool_size );
      }

      if (options.count("producer-name") || options.count("vote-threads")) {
         chain_config->vote_thread_pool_size = options.count("vote-threads") ? options.at("vote-threads").as<uint16_t>() : 0;
         if (chain_config->vote_thread_pool_size == 0 && options.count("producer-name")) {
            chain_config->vote_thread_pool_size = config::default_vote_thread_pool_size;
            ilog("Setting vote-threads to {} on producing node", chain_config->vote_thread_pool_size);
         }
         accept_votes = chain_config->vote_thread_pool_size > 0;
      }

      chain_config->sig_cpu_bill_pct = options.at("signature-cpu-billable-pct").as<uint32_t>();
      SYS_ASSERT( chain_config->sig_cpu_bill_pct <= 100, plugin_config_exception,
                  "signature-cpu-billable-pct must be 0 - 100, {}", chain_config->sig_cpu_bill_pct );
      chain_config->sig_cpu_bill_pct *= config::percent_1;

      if( wasm_runtime )
         chain_config->wasm_runtime = *wasm_runtime;

      chain_config->force_all_checks = options.at( "force-all-checks" ).as<bool>();
      chain_config->disable_replay_opts = options.at( "disable-replay-opts" ).as<bool>();
      chain_config->contracts_console = options.at( "contracts-console" ).as<bool>();
      chain_config->allow_ram_billing_in_notify = options.at( "disable-ram-billing-notify-checks" ).as<bool>();

      chain_config->terminate_at_block = options.at( "terminate-at-block" ).as<uint32_t>();
      chain_config->truncate_at_block = options.at( "truncate-at-block" ).as<uint32_t>();

      chain_config->num_configured_p2p_peers = options.count( "p2p-peer-address" );

      // move fork_db to new location
      upgrade_from_reversible_to_fork_db( this );

      bool has_partitioned_block_log_options = options.contains("blocks-retained-dir") ||  options.contains("blocks-archive-dir")
         || options.contains("blocks-log-stride") || options.contains("max-retained-block-files");
      bool has_retain_blocks_option = options.contains("block-log-retain-blocks");

      SYS_ASSERT(!has_partitioned_block_log_options || !has_retain_blocks_option, plugin_config_exception,
         "block-log-retain-blocks cannot be specified together with blocks-retained-dir, blocks-archive-dir or blocks-log-stride or max-retained-block-files.");

      std::filesystem::path retained_dir;
      if (has_partitioned_block_log_options) {
         retained_dir = options.contains("blocks-retained-dir") ? options.at("blocks-retained-dir").as<std::filesystem::path>()
                                                                 : std::filesystem::path("");
         if (retained_dir.is_relative())
            retained_dir = std::filesystem::path{blocks_dir}/retained_dir;

         chain_config->blog = sysio::chain::partitioned_blocklog_config{
            .retained_dir = retained_dir,
            .archive_dir  = options.contains("blocks-archive-dir") ? options.at("blocks-archive-dir").as<std::filesystem::path>()
                                                               : std::filesystem::path("archive"),
            .stride       = options.contains("blocks-log-stride") ? options.at("blocks-log-stride").as<uint32_t>()
                                                               : UINT32_MAX,
            .max_retained_files = options.contains("max-retained-block-files")
                                       ? options.at("max-retained-block-files").as<uint32_t>()
                                       : UINT32_MAX,
         };
      } else if(has_retain_blocks_option) {
         uint32_t block_log_retain_blocks = options.at("block-log-retain-blocks").as<uint32_t>();
         if (block_log_retain_blocks == 0) {
            chain_config->blog = sysio::chain::empty_blocklog_config{};
         } else {
            SYS_ASSERT(cfile::supports_hole_punching(), plugin_config_exception,
                       "block-log-retain-blocks cannot be greater than 0 because the file system does not support hole "
                       "punching");
            chain_config->blog = sysio::chain::prune_blocklog_config{ .prune_blocks = block_log_retain_blocks };
         }
      }



      if( options.contains( "extract-genesis-json" ) || options.at( "print-genesis-json" ).as<bool>()) {
         std::optional<genesis_state> gs;

         gs = block_log::extract_genesis_state( blocks_dir, retained_dir );
         SYS_ASSERT( gs,
                     plugin_config_exception,
                     "Block log at '{}' does not contain a genesis state, it only has the chain-id.",
                     (blocks_dir / "blocks.log").generic_string()
         );


         if( options.at( "print-genesis-json" ).as<bool>()) {
            ilog( "Genesis JSON:\n{}", json::to_pretty_string( *gs ) );
         }

         if( options.contains( "extract-genesis-json" )) {
            auto p = options.at( "extract-genesis-json" ).as<std::filesystem::path>();

            if( p.is_relative()) {
               p = std::filesystem::current_path() / p;
            }

            SYS_ASSERT( fc::json::save_to_file( *gs, p, true ),
                        misc_exception,
                        "Error occurred while writing genesis JSON to '{}'",
                        p.generic_string()
            );

            ilog( "Saved genesis JSON to '{}'", p.generic_string() );
         }

         SYS_THROW( extract_genesis_state_exception, "extracted genesis state from blocks.log" );
      }

      uint32_t truncate_at_block = options.at( "truncate-at-block" ).as<uint32_t>();
      uint32_t terminate_at_block = options.at( "terminate-at-block" ).as<uint32_t>();
      if (truncate_at_block > 0 && terminate_at_block > 0) {
         SYS_ASSERT(truncate_at_block == terminate_at_block, plugin_config_exception,
                    "truncate-at-block {} must match terminate-at-block {}",
                    truncate_at_block, terminate_at_block);
      } else if (truncate_at_block > 0 && !options.at( "hard-replay-blockchain" ).as<bool>()) {
         wlog("truncate-at-block only applicable to --hard-replay-blockchain unless specified with --terminate-at-block");
      }

      if( options.at( "delete-all-blocks" ).as<bool>()) {
         ilog( "Deleting state database and blocks" );
         clear_directory_contents( chain_config->state_dir );
         clear_directory_contents( blocks_dir );
      } else if( options.at( "hard-replay-blockchain" ).as<bool>()) {
         do_hard_replay(options);
      } else if( options.at( "replay-blockchain" ).as<bool>()) {
         ilog( "Replay requested: deleting state database" );
         if (!options.count( "snapshot" )) {
            auto first_block = block_log::extract_first_block_num(blocks_dir, retained_dir);
            SYS_ASSERT(first_block == 1, plugin_config_exception,
                       "replay-blockchain without snapshot requested without a full block log, first block: {}", first_block);
         }
         clear_directory_contents( chain_config->state_dir );
      }

      // --snapshot-endpoint: fetch snapshot from remote node and bootstrap
      if (options.count("snapshot-endpoint")) {
         SYS_ASSERT(!options.contains("snapshot"), plugin_config_exception,
                    "--snapshot-endpoint is incompatible with --snapshot; use one or the other");

         const auto max_download_bytes = checked_mebibytes(
            options.at("chain-state-db-size-mb").as<uint64_t>(), "chain-state-db-size-mb");
         const fc::http_file_download_options download_options{
            .max_response_body_bytes = max_download_bytes,
            .retry_failed_reused_connection = true,
            .status_callback = [logger = snapshot_download_progress_logger{}](
                                  const fc::http_file_download_status& status) mutable { logger(status); },
         };
         auto transport_options =
            sysio::outbound_http::read_transport_options(
               options,
               snapshot_transport_option_names);
         try {
            fetch_snapshot_from_endpoint(
               options.at("snapshot-endpoint").as<std::string>(),
               download_options,
               std::move(transport_options));
         } catch (...) {
            if (app().is_quiting()) {
               SYS_THROW(chain::interrupt_exception, "Snapshot endpoint bootstrap interrupted");
            }
            throw;
         }
      }

      std::optional<chain_id_type> chain_id;
      if (options.contains( "snapshot" ) || snapshot_path) {
         if (!snapshot_path) {
            // Only read from CLI option if not already set by --snapshot-endpoint
            snapshot_path = options.at( "snapshot" ).as<std::filesystem::path>();
         }
         SYS_ASSERT( std::filesystem::exists(*snapshot_path), plugin_config_exception,
                     "Cannot load snapshot, {} does not exist", snapshot_path->generic_string() );

         // recover genesis information from the snapshot
         // used for validation code below; load_index() is cheap (no hash verification)
         threaded_snapshot_reader reader(*snapshot_path);
         reader.load_index();
         chain_id = controller::extract_chain_id(reader);

         SYS_ASSERT(
           !options.contains( "genesis-timestamp" ),
                 plugin_config_exception,
                 "--snapshot is incompatible with --genesis-timestamp as the snapshot contains genesis information");
         SYS_ASSERT(
           !options.contains( "genesis-json" ),
                     plugin_config_exception,
                     "--snapshot is incompatible with --genesis-json as the snapshot contains genesis information");

         auto shared_mem_path = chain_config->state_dir / "shared_memory.bin";
         auto chain_head_path = chain_config->state_dir / chain_head_filename;
         auto dedup_path      = chain_config->state_dir / config::transaction_dedup_filename;
         SYS_ASSERT(!std::filesystem::is_regular_file(shared_mem_path) &&
                    !std::filesystem::is_regular_file(chain_head_path) &&
                    !std::filesystem::is_regular_file(dedup_path),
                    plugin_config_exception,
                    "Snapshot can only be used to initialize an empty database, remove directory: {}",
                    chain_config->state_dir.generic_string());

         auto block_log_chain_id = block_log::extract_chain_id(blocks_dir, retained_dir);

         if (block_log_chain_id) {
            SYS_ASSERT( *chain_id == *block_log_chain_id,
                           plugin_config_exception,
                           "snapshot chain ID ({}) does not match the chain ID ({}) in the block log",
                           *chain_id,
                           *block_log_chain_id
               );
         }

      } else {

         chain_id = controller::extract_chain_id_from_db( chain_config->state_dir );

         auto chain_context = block_log::extract_chain_context( blocks_dir, retained_dir );
         std::optional<genesis_state> block_log_genesis;
         std::optional<chain_id_type> block_log_chain_id;

         if (chain_context) {
            std::visit(overloaded {
               [&](const genesis_state& gs) {
                  block_log_genesis = gs;
                  block_log_chain_id = gs.compute_chain_id();
               },
               [&](const chain_id_type& id) {
                  block_log_chain_id = id;
               }
            }, *chain_context);

            if( chain_id ) {
               SYS_ASSERT( *block_log_chain_id == *chain_id, block_log_exception,
                           "Chain ID in blocks.log ({}) does not match the existing "
                           " chain ID in state ({}).",
                           *block_log_chain_id,
                           *chain_id
               );
            } else if (block_log_genesis) {
               ilog( "Starting fresh blockchain state using genesis state extracted from blocks.log." );
               genesis = block_log_genesis;
               // Delay setting chain_id until later so that the code handling genesis-json below can know
               // that chain_id still only represents a chain ID extracted from the state (assuming it exists).
            }
         }

         if( options.contains( "genesis-json" ) ) {
            std::filesystem::path genesis_file = options.at( "genesis-json" ).as<std::filesystem::path>();
            if( genesis_file.is_relative()) {
               genesis_file = std::filesystem::current_path() / genesis_file;
            }

            SYS_ASSERT( std::filesystem::is_regular_file( genesis_file ),
                        plugin_config_exception,
                       "Specified genesis file '{}' does not exist.",
                       genesis_file.string());

            genesis_state provided_genesis = fc::json::from_file( genesis_file ).as<genesis_state>();

            if( options.contains( "genesis-timestamp" ) ) {
               provided_genesis.initial_timestamp = calculate_genesis_timestamp( options.at( "genesis-timestamp" ).as<string>() );

               ilog( "Using genesis state provided in '{}' but with adjusted genesis timestamp", genesis_file.string() );
            } else {
               ilog( "Using genesis state provided in '{}'", genesis_file.string() );
            }

            if( block_log_genesis ) {
               SYS_ASSERT( *block_log_genesis == provided_genesis, plugin_config_exception,
                           "Genesis state, provided via command line arguments, does not match the existing genesis state"
                           " in blocks.log. It is not necessary to provide genesis state arguments when a full blocks.log "
                           "file already exists."
               );
            } else {
               const auto& provided_genesis_chain_id = provided_genesis.compute_chain_id();
               if( chain_id ) {
                  SYS_ASSERT( provided_genesis_chain_id == *chain_id, plugin_config_exception,
                              "Genesis state, provided via command line arguments, has a chain ID ({}) "
                              "that does not match the existing chain ID in the database state ({}). "
                              "It is not necessary to provide genesis state arguments when an initialized database state already exists.",
                              provided_genesis_chain_id,
                              *chain_id
                  );
               } else {
                  if( block_log_chain_id ) {
                     SYS_ASSERT( provided_genesis_chain_id == *block_log_chain_id, plugin_config_exception,
                                 "Genesis state, provided via command line arguments, has a chain ID ({}) "
                                 "that does not match the existing chain ID in blocks.log ({}).",
                                 provided_genesis_chain_id,
                                 *block_log_chain_id
                     );
                  }

                  chain_id = provided_genesis_chain_id;

                  ilog( "Starting fresh blockchain state using provided genesis state." );
                  genesis = std::move(provided_genesis);
               }
            }
         } else {
            SYS_ASSERT(
              !options.contains( "genesis-timestamp" ),
                        plugin_config_exception,
                        "--genesis-timestamp is only valid if also passed in with --genesis-json");
         }

         if( !chain_id ) {
            if( genesis ) {
               // Uninitialized state database and genesis state extracted from block log
               chain_id = genesis->compute_chain_id();
            } else {
               // Uninitialized state database and no genesis state provided

               SYS_ASSERT( !block_log_chain_id, plugin_config_exception,
                           "Genesis state is necessary to initialize fresh blockchain state but genesis state could not be "
                           "found in the blocks log. Please either load from snapshot or find a blocks log that starts "
                           "from genesis."
               );

               ilog( "Starting fresh blockchain state using default genesis state." );
               if (options.count("producer-name")) {
                  SYS_ASSERT(finalizer_sig_prov, plugin_config_exception,
                              "Default genesis requires a BLS finalizer key but none is configured. "
                              "Producer nodes must provide a BLS key or use --genesis-json explicitly.");
                  genesis.emplace(producer_sig_prov->public_key, finalizer_sig_prov->public_key);
               } else {
                  genesis.emplace();
               }
               chain_id = genesis->compute_chain_id();
            }
         }
      }

      if ( options.contains("read-mode") ) {
         chain_config->read_mode = options.at("read-mode").as<db_read_mode>();
      }
      api_accept_transactions = options.at( "api-accept-transactions" ).as<bool>();

      if( api_accept_transactions ) {
         enable_accept_transactions();
      }

      if ( options.contains("validation-mode") ) {
         chain_config->block_validation_mode = options.at("validation-mode").as<validation_mode>();
      }

      chain_config->db_map_mode = options.at("database-map-mode").as<pinnable_mapped_file::map_mode>();

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
      if( options.contains("sys-vm-oc-cache-size-mb") )
         chain_config->sysvmoc_config.cache_size = options.at( "sys-vm-oc-cache-size-mb" ).as<uint64_t>() * 1024u * 1024u;
      if( options.contains("sys-vm-oc-compile-threads") )
         chain_config->sysvmoc_config.threads = options.at("sys-vm-oc-compile-threads").as<uint64_t>();
      chain_config->sysvmoc_tierup = options["sys-vm-oc-enable"].as<chain::wasm_interface::vm_oc_enable>();
#endif

      account_queries_enabled = options.at("enable-account-queries").as<bool>();

      chain_config->integrity_hash_on_start = options.at("integrity-hash-on-start").as<bool>();
      chain_config->integrity_hash_on_stop = options.at("integrity-hash-on-stop").as<bool>();

      // Native debug mode: operate on copied state to protect originals
      if( !native_contracts.empty() ) {
         namespace fs = std::filesystem;
         auto debug_state  = fs::path(chain_config->state_dir.string()  + ".native-debug");
         auto debug_blocks = fs::path(chain_config->blocks_dir.string() + ".native-debug");

         // Remove stale copies from previous debug sessions
         if( fs::exists(debug_state) )  fs::remove_all(debug_state);
         if( fs::exists(debug_blocks) ) fs::remove_all(debug_blocks);

         ilog("Native debug mode: copying state data for safe debugging...");
         if( fs::exists(chain_config->state_dir) )
            fs::copy(chain_config->state_dir,  debug_state,  fs::copy_options::recursive);
         else
            fs::create_directories(debug_state);

         if( fs::exists(chain_config->blocks_dir) )
            fs::copy(chain_config->blocks_dir, debug_blocks, fs::copy_options::recursive);
         else
            fs::create_directories(debug_blocks);

         chain_config->state_dir  = debug_state;
         chain_config->blocks_dir = debug_blocks;
         blocks_dir               = debug_blocks;

         ilog("Native debug mode: operating on copied state data.\n"
              "  Original chain data is untouched. Debug copies:\n"
              "    state:  {}\n"
              "    blocks: {}\n"
              "  Delete these directories when done debugging.",
              debug_state.string(), debug_blocks.string());
      }

      chain.emplace( *chain_config, std::move(pfs), *chain_id );

      if( options.contains( "transaction-retry-max-storage-size-gb" )) {
         SYS_ASSERT( !options.contains( "producer-name"), plugin_config_exception,
                     "Transaction retry not allowed on producer nodes." );
         const uint64_t max_storage_size = options.at( "transaction-retry-max-storage-size-gb" ).as<uint64_t>() * 1024 * 1024 * 1024;
         if( max_storage_size > 0 ) {
            const uint32_t p2p_dedup_time_s = options.at( "p2p-dedup-cache-expire-time-sec" ).as<uint32_t>();
            const uint32_t trx_retry_interval = options.at( "transaction-retry-interval-sec" ).as<uint32_t>();
            const uint32_t trx_retry_max_expire = options.at( "transaction-retry-max-expiration-sec" ).as<uint32_t>();
            SYS_ASSERT( trx_retry_interval >= 2 * p2p_dedup_time_s, plugin_config_exception,
                        "transaction-retry-interval-sec {} must be greater than 2 times p2p-dedup-cache-expire-time-sec {}",
                        trx_retry_interval, p2p_dedup_time_s );
            SYS_ASSERT( trx_retry_max_expire > trx_retry_interval, plugin_config_exception,
                        "transaction-retry-max-expiration-sec {} should be configured larger than transaction-retry-interval-sec {}",
                        trx_retry_max_expire, trx_retry_interval );
            _trx_retry_db.emplace( *chain, max_storage_size,
                                       fc::seconds(trx_retry_interval), fc::seconds(trx_retry_max_expire),
                                       abi_serializer_max_time_us );
         }
      }

      _last_tracked_votes.emplace(*chain);

      bool get_info_consumer = false;
      if (options.count("plugin"))
         get_info_consumer = get_info_consumer_configured(options.at("plugin").as<std::vector<std::string>>());

      // get_info_db refreshes per block only for an in-process consumer (see get_info_consumer_plugins).
      _get_info_db.emplace(*chain, get_info_consumer);

      // initialize deep mind logging
      if ( options.at( "deep-mind" ).as<bool>() ) {
         // The actual `fc::dmlog_sink` implementation that is currently used by deep mind
         // logger is using `stdout` to prints it's log line out. Deep mind logging outputs
         // massive amount of data out of the process, which can lead under pressure to some
         // of the system calls (i.e. `fwrite`) to fail abruptly without fully writing the
         // entire line.
         //
         // Recovering from errors on a buffered (line or full) and continuing retrying write
         // is merely impossible to do right, because the buffer is actually held by the
         // underlying `libc` implementation nor the operation system.
         //
         // To ensure good functionalities of deep mind tracer, the `stdout` is made unbuffered
         // and the actual `fc::dmlog_sink` deals with retry when facing error, enabling a much
         // more robust deep mind output.
         //
         // Changing the standard `stdout` behavior from buffered to unbuffered can is disruptive
         // and can lead to weird scenarios in the logging process if `stdout` is used there too.
         //
         // In a future version, the `fc::dmlog_sink` implementation will switch to a `FIFO` file
         // approach, which will remove the dependency on `stdout` and hence this call.
         //
         // For the time being, when `deep-mind = true` is activated, we set `stdout` here to
         // be an unbuffered I/O stream.
         setbuf(stdout, NULL);

         //verify configuration is correct
         SYS_ASSERT( options.at("api-accept-transactions").as<bool>() == false, plugin_config_exception,
            "api-accept-transactions must be set to false in order to enable deep-mind logging.");

         SYS_ASSERT( options.at("p2p-accept-transactions").as<bool>() == false, plugin_config_exception,
            "p2p-accept-transactions must be set to false in order to enable deep-mind logging.");

         _deep_mind_log.update_logger( deep_mind_logger_name );
         chain->enable_deep_mind( &_deep_mind_log );
      }

      get_block_by_id_provider = app().get_method<methods::get_block_by_id>().register_provider(
            [this]( block_id_type id ) -> signed_block_ptr {
               return chain->fetch_block_by_id( id );
            } );

      get_head_block_id_provider = app().get_method<methods::get_head_block_id>().register_provider( [this]() {
         return chain->head().id();
      } );

      // relay signals to channels
      accepted_block_header_connection = chain->accepted_block_header().connect(
            [this]( const block_signal_params& t ) {
               const auto& [ block, id ] = t;
               accepted_block_header_channel.publish( block_channel_priority, channels::block_params{ block, id } );
            } );

      accepted_block_connection = chain->accepted_block().connect( [this]( const block_signal_params& t ) {
         const auto& [ block, id ] = t;
         if (_account_query_db) {
            _account_query_db->commit_block(block);
         }

         if (_trx_retry_db) {
            _trx_retry_db->on_accepted_block(block->block_num());
         }

         if (_trx_finality_status_processing) {
            _trx_finality_status_processing->signal_accepted_block(block, id);
         }

         if (_last_tracked_votes) {
            _last_tracked_votes->on_accepted_block(block, id);
         }

         if (_get_info_db) {
            _get_info_db->on_accepted_block();
         }

         accepted_block_channel.publish( block_channel_priority, channels::block_params{ block, id } );
      } );

      irreversible_block_connection = chain->irreversible_block().connect( [this]( const block_signal_params& t ) {
         const auto& [ block, id ] = t;

         if (_trx_retry_db) {
            _trx_retry_db->on_irreversible_block(block);
         }

         if (_trx_finality_status_processing) {
            _trx_finality_status_processing->signal_irreversible_block(block, id);
         }

         if (_get_info_db) {
            _get_info_db->on_irreversible_block(block, id);
         }

         // Snapshot attestation verification after syncing past the snapshot block. May retry on
         // subsequent finalized blocks until the on-chain record syncs into state (see below).
         if (snapshot_loaded_block_num && block->block_num() > *snapshot_loaded_block_num) {
            verify_snapshot_attestation(block);
         }

         irreversible_block_channel.publish( block_channel_priority, channels::block_params{ block, id } );
      } );

      applied_transaction_connection = chain->applied_transaction().connect(
            [this]( std::tuple<const transaction_trace_ptr&, const packed_transaction_ptr&> t ) {
               const auto& [ trace, ptrx ] = t;
               if (_account_query_db) {
                  _account_query_db->cache_transaction_trace(trace);
               }

               if (_trx_retry_db) {
                  _trx_retry_db->on_applied_transaction(trace, ptrx);
               }

               if (_trx_finality_status_processing) {
                  _trx_finality_status_processing->signal_applied_transaction(trace, ptrx);
               }

               applied_transaction_channel.publish( priority::low, trace );
            } );

      if (_trx_finality_status_processing || _trx_retry_db) {
         block_start_connection = chain->block_start().connect(
            [this]( uint32_t block_num ) {
               if (_trx_retry_db) {
                  _trx_retry_db->on_block_start(block_num);
               }
               if (_trx_finality_status_processing) {
                  _trx_finality_status_processing->signal_block_start( block_num );
               }
            } );
      }

      contract_action_matches matches;
      matches.push_back(contract_action_match("s"_n, "utl"_n, contract_action_match::match_type::suffix));
      matches[0].add_action("batchw"_n, contract_action_match::match_type::exact);
      matches[0].add_action("snoop"_n, contract_action_match::match_type::exact);
      matches.push_back(contract_action_match("op"_n, "sysio"_n, contract_action_match::match_type::suffix));
      matches[1].add_action("regproducer"_n, contract_action_match::match_type::exact);
      matches[1].add_action("unregprod"_n, contract_action_match::match_type::exact);

      chain->initialize_root_extensions(std::move(matches));

      chain->add_indices();

   } FC_LOG_AND_RETHROW()
}

void chain_plugin::plugin_initialize(const variables_map& options) {
   handle_sighup(); // Sets loggers
   my->plugin_initialize(options);
}

void chain_plugin_impl::require_snapshot_attestation_schema() const {
   const auto* system_account = chain->find_account_metadata(config::system_account_name);
   SYS_ASSERT(system_account, plugin_config_exception, snapshot_attestation_missing_system_account_message,
              config::system_account_name);

   abi_def system_abi;
   SYS_ASSERT(abi_serializer::to_abi(system_account->abi, system_abi), plugin_config_exception,
              snapshot_attestation_invalid_system_abi_message,
              config::system_account_name);
   SYS_ASSERT(has_required_snapshot_attestation_schema(system_abi), plugin_config_exception,
              snapshot_attestation_incompatible_table_message,
              config::system_account_name, snapshot_attest::table_snaprecords,
              snapshot_attest::table_snapconfig);
}

snapshot_attestation_config
chain_plugin_impl::require_snapshot_attestation_configuration() const {
   snapshot_attestation_config attestation_config;
   try {
      attestation_config = read_snapshot_attestation_config(chain->kv());
   } catch (const plugin_config_exception& error) {
      SYS_THROW(plugin_config_exception, snapshot_attestation_config_failure_message,
                config::system_account_name, snapshot_attest::table_snapconfig,
                error.to_detail_string(), chain_config->state_dir.generic_string());
   }
   SYS_ASSERT(attestation_config.enabled(), plugin_config_exception,
              snapshot_attestation_config_failure_message,
              config::system_account_name, snapshot_attest::table_snapconfig,
              snapshot_attestation_config_unset_reason,
              chain_config->state_dir.generic_string());
   return attestation_config;
}

void chain_plugin_impl::plugin_startup()
{ try {
   try {
      auto shutdown = []() {
         dlog("controller shutdown, quitting...");
         return app().quit();
      };
      auto check_shutdown = [](){ return app().is_quiting(); };
      if (snapshot_path) {
         auto snapshot_reader = std::make_shared<threaded_snapshot_reader>(*snapshot_path);
         chain->startup(shutdown, check_shutdown, snapshot_reader, [this, snapshot_reader]() {
            if (snapshot_auto_fetched) {
               const uint32_t loaded_block_num = chain->head().block_num();
               SYS_ASSERT(snapshot_endpoint_block_num, plugin_config_exception,
                          snapshot_endpoint_metadata_missing_message);
               const uint32_t advertised_block_num = *snapshot_endpoint_block_num;
               SYS_ASSERT(advertised_block_num == loaded_block_num,
                          plugin_config_exception,
                          snapshot_endpoint_block_mismatch_message,
                          loaded_block_num, advertised_block_num);
               require_snapshot_attestation_schema();
               const auto attestation_config = require_snapshot_attestation_configuration();
               SYS_ASSERT(snapshot_endpoint_block_matches(
                             advertised_block_num, loaded_block_num, attestation_config.block_spacing),
                          plugin_config_exception, snapshot_attestation_config_failure_message,
                          config::system_account_name, snapshot_attest::table_snapconfig,
                          fmt::format(snapshot_endpoint_unscheduled_block_message,
                                      loaded_block_num, attestation_config.block_spacing),
                          chain_config->state_dir.generic_string());
               snapshot_loaded_block_num = loaded_block_num;
               snapshot_loaded_block_id = chain->head().id();
               snapshot_loaded_root_hash = snapshot_reader->get_root_hash();
               ilog(snapshot_auto_fetched_loaded_log, loaded_block_num, snapshot_loaded_root_hash.str(),
                    attestation_config.block_spacing);
            } else {
               ilog(snapshot_manual_loaded_log, chain->head().block_num());
            }
         });
      } else if( genesis )
         chain->startup(shutdown, check_shutdown, *genesis);
      else
         chain->startup(shutdown, check_shutdown);
   } catch (const database_guard_exception& e) {
      log_guard_exception(e);
      // make sure to properly close the db
      chain.reset();
      throw;
   }

   // A requested replay stop or interrupted startup must not initialize dependent plugins.
   // Preserve normal shutdown rather than reporting a configuration failure.
   if (app().is_quiting())
      return;
   // Replay may apply setsnpcfg, so all native consumers share the resulting startup state.
   snapshot_attestation_startup_config = snapshot_auto_fetched
      ? require_snapshot_attestation_configuration() : read_snapshot_attestation_config(chain->kv());
   if (snapshot_auto_fetched) {
      SYS_ASSERT(snapshot_loaded_block_num && snapshot_endpoint_block_num, plugin_config_exception,
                 snapshot_endpoint_metadata_missing_message);
      const auto loaded_block_num = *snapshot_loaded_block_num;

      // Irreversible callbacks during replay defer verification until this one configuration read.
      const auto irreversible = chain->fork_db_root();
      if (irreversible.block() && irreversible.block_num() > loaded_block_num) {
         SYS_ASSERT(verify_snapshot_attestation(irreversible.block()), plugin_config_exception,
                    snapshot_attestation_startup_verification_error);
      }
      if (app().is_quiting())
         return;
   }

   if(!readonly) {
      ilog("starting chain in read/write mode");
   }

   if (genesis) {
      ilog("Blockchain started; head block is #{}, genesis timestamp is {}",
           chain->head().block_num(), genesis->initial_timestamp);
   }
   else {
      ilog("Blockchain started; head block is #{}", chain->head().block_num());
   }

#ifdef SYSIO_NATIVE_MODULE_RUNTIME_ENABLED
   // Set up native contract dispatch via substitute_apply
   if( !native_contracts.empty() ) {
      const auto& db = chain->db();

      for( const auto& [acct, so_path] : native_contracts ) {
         const auto* meta = db.find<account_metadata_object, by_name>(acct);
         SYS_ASSERT( meta, plugin_config_exception,
                     "Native contract account '{}' not found on chain", acct );
         SYS_ASSERT( meta->code_hash != digest_type(), plugin_config_exception,
                     "Native contract account '{}' has no deployed code", acct );

         ilog("Native debug: {} (code_hash={}) -> {}", acct, meta->code_hash, so_path.string());
         native_overlay_.load(meta->code_hash, so_path);
      }

      chain->get_wasm_interface().substitute_apply =
         [this](const digest_type& code_hash, uint8_t vm_type,
                uint8_t vm_version, apply_context& context) -> bool {
            return native_overlay_(code_hash, vm_type, vm_version, context);
         };

      ilog("Native debug: {} contract(s) configured for native execution", native_overlay_.size());
   }
#endif

   chain_config.reset();

   if (account_queries_enabled) {
      account_queries_enabled = false;
      try {
         _account_query_db.emplace(*chain);
         account_queries_enabled = true;
      } FC_LOG_AND_DROP("Unable to enable account queries");
   }

} FC_CAPTURE_AND_RETHROW("") }

void chain_plugin::plugin_startup() {
   my->plugin_startup();
}

void chain_plugin::plugin_shutdown() {
   dlog("shutdown");
}

void chain_plugin::handle_sighup() {
   _deep_mind_log.update_logger( deep_mind_logger_name );
   fc::logger::update(vote_logger.get_name(), vote_logger);
}

chain_apis::read_write::read_write(controller& db,
                                   std::optional<trx_retry_db>& trx_retry,
                                   const fc::microseconds& abi_serializer_max_time,
                                   const fc::microseconds& http_max_response_time,
                                   bool api_accept_transactions)
: db(db)
, trx_retry(trx_retry)
, abi_serializer_max_time(abi_serializer_max_time)
, http_max_response_time(http_max_response_time)
, api_accept_transactions(api_accept_transactions)
{
}

void chain_apis::read_write::validate() const {
   SYS_ASSERT( api_accept_transactions, missing_chain_api_plugin_exception,
               "Not allowed, node has api-accept-transactions = false" );
}

chain_apis::read_write chain_plugin::get_read_write_api(const fc::microseconds& http_max_response_time) {
   return chain_apis::read_write(chain(), my->_trx_retry_db, get_abi_serializer_max_time(), http_max_response_time, api_accept_transactions());
}

chain_apis::read_only chain_plugin::get_read_only_api(const fc::microseconds& http_max_response_time) const {
   return get_read_only_api(http_max_response_time, get_abi_serializer_max_time());
}

chain_apis::read_only chain_plugin::get_read_only_api(
   const fc::microseconds& http_max_response_time,
   const fc::microseconds& abi_serializer_max_time) const {
   return chain_apis::read_only(chain(), my->_get_info_db, my->_account_query_db,
                                my->_last_tracked_votes, abi_serializer_max_time,
                                http_max_response_time, my->_trx_finality_status_processing.get());
}

std::optional<chain_apis::read_only::get_table_rows_result>
chain_plugin::read_table_rows_checked(chain_apis::read_only::get_table_rows_params params,
                                      fc::microseconds timeout,
                                      fc::microseconds abi_serializer_timeout,
                                      std::string log_prefix,
                                      const std::atomic<bool>& shutdown_flag) {
   using result_t = chain_apis::read_only::get_table_rows_result;
   using checked_result_t = std::optional<result_t>;
   const auto deadline = fc::time_point::now() + timeout;

   // Performs the actual chainbase scan and converts the result variant into a
   // `get_table_rows_result`. Any exception path or embedded fc::exception_ptr is logged and
   // returned as std::nullopt so safety-sensitive callers can distinguish failure from confirmed
   // absence. The owned `log_prefix` is captured by value because this lambda is moved
   // into the posted task below and may outlive the outer stack frame on timeout/shutdown.
   auto run_scan = [this, log_prefix, timeout, abi_serializer_timeout, deadline](
      chain_apis::read_only::get_table_rows_params& p) -> checked_result_t {
      try {
         auto ro      = get_read_only_api(timeout, abi_serializer_timeout);
         auto variant = ro.get_table_rows(p, deadline)();
         if (auto* err = std::get_if<fc::exception_ptr>(&variant)) {
            elog("{}: table read failed {}::{} -- {}",
                 log_prefix, p.code.to_string(), p.table, (*err)->to_string());
            return std::nullopt;
         }
         return std::get<result_t>(std::move(variant));
      } catch (const fc::exception& e) {
         elog("{}: table read threw {}::{} -- {}",
              log_prefix, p.code.to_string(), p.table, e.to_string());
      } catch (const std::exception& e) {
         elog("{}: table read threw {}::{} -- {}",
              log_prefix, p.code.to_string(), p.table, e.what());
      } catch (...) {
         elog("{}: table read threw unknown exception {}::{}",
              log_prefix, p.code.to_string(), p.table);
      }
      return std::nullopt;
   };

   // Main-thread fast path: posting onto the executor and then blocking the main thread on the
   // future would deadlock during `plugin_startup` (write window is the default, the read pool
   // is not yet active, and `application::exec()` has not started its loop, so nothing drains
   // the read_only queue while we wait). Running inline is safe because the read-window
   // discipline is already satisfied: in the write window the main thread is the sole chainbase
   // mutator, and in the read window the main thread is one of the legitimate readers.
   if (std::this_thread::get_id() == app().executor().get_main_thread_id()) {
      return run_scan(params);
   }

   // Pre-capture log fields; `params` is moved into the posted lambda below, so the outer error paths cannot read
   // from it.
   const std::string log_code  = params.code.to_string();
   const std::string log_table = params.table;

   // shared_ptr so the posted lambda and this stack frame each own a reference; if the waiter bails (shutdown or
   // deadline) the lambda can still safely write into the promise when the read_only queue eventually drains.
   auto prom = std::make_shared<std::promise<checked_result_t>>();
   auto fut  = prom->get_future();

   // Capturing `this` by raw pointer is safe: appbase drains the io_context and calls `exec.clear()` between
   // `shutdown_plugins()` and `destroy_plugins()` (see `libraries/appbase/include/appbase/application_base.hpp`),
   // so any lambda still queued when the plugin impl is about to be destroyed is destructed first.
   app().executor().post(appbase::priority::medium, appbase::exec_queue::read_only,
      [params = std::move(params), prom, run_scan = std::move(run_scan)]() mutable {
         prom->set_value(run_scan(params));
      });

   // Poll at the named interval so we can abandon the wait if the caller is shutting down or if the deadline
   // expires before the executor drains our lambda.
   while (fut.wait_for(table_read_wait_poll_interval) == std::future_status::timeout) {
      if (shutdown_flag.load(std::memory_order_relaxed)) {
         wlog("{}: abandoning table read on shutdown ({}::{})", log_prefix, log_code, log_table);
         return std::nullopt;
      }
      if (fc::time_point::now() >= deadline) {
         elog("{}: table read queue-wait exceeded {}ms ({}::{})",
              log_prefix, timeout.count() / 1000, log_code, log_table);
         return std::nullopt;
      }
   }
   return fut.get();
}

const snapshot_attestation_config& chain_plugin::get_snapshot_attestation_config() const {
   return my->snapshot_attestation_startup_config.value();
}

chain_apis::read_only::get_table_rows_result
chain_plugin::read_table_rows(chain_apis::read_only::get_table_rows_params params,
                              fc::microseconds timeout,
                              std::string_view log_prefix,
                              const std::atomic<bool>& shutdown_flag) {
   auto result = read_table_rows_checked(
      std::move(params), timeout, get_abi_serializer_max_time(), std::string{log_prefix}, shutdown_flag);
   return result ? std::move(*result) : chain_apis::read_only::get_table_rows_result{};
}

bool key_alone_satisfies(const chain::controller& chain, const chain::permission_level& level,
                         const fc::crypto::public_key& key) {
   try {
      chain.get_authorization_manager().check_authorization(level.actor, level.permission, {key}, {}, {}, true);
      return true;
   } catch (const fc::exception&) {
      // Unsatisfied, or the permission does not exist: either way this key cannot sign for `level`.
      return false;
   }
}

bool permission_satisfies_link(const chain::controller& chain, const chain::permission_level& level,
                               chain::name code, chain::name action) {
   try {
      // A transaction's own check, with `level` taken as signed so that only its link can fail.
      chain.get_authorization_manager().check_authorization({chain::action{{level}, code, action, {}}}, {}, {level});
      return true;
   } catch (const fc::exception&) {
      // Not linked so that `level` may declare it, or the permission does not exist.
      return false;
   }
}

void chain_plugin::accept_transaction(const chain::packed_transaction_ptr& trx, next_function<chain::transaction_trace_ptr> next) {
   my->incoming_transaction_async_method(trx, false, transaction_metadata::trx_type::input, false, std::move(next));
}

controller& chain_plugin::chain() { return *my->chain; }
const controller& chain_plugin::chain() const { return *my->chain; }

bool chain_plugin::has_pending_snapshot_attestation() const {
   return my->snapshot_loaded_block_num.has_value();
}

chain::chain_id_type chain_plugin::get_chain_id()const {
   return my->chain->get_chain_id();
}

fc::microseconds chain_plugin::get_abi_serializer_max_time() const {
   return my->abi_serializer_max_time_us;
}

bool chain_plugin::api_accept_transactions() const{
   return my->api_accept_transactions;
}

bool chain_plugin::accept_transactions() const {
   return my->accept_transactions;
}

void chain_plugin_impl::fetch_snapshot_from_endpoint(
   const std::string& endpoint_url,
   const fc::http_file_download_options& download_options,
   fc::http::transport_options transport_options) {
   // Check for existing chain data
   auto shared_mem_path = chain_config->state_dir / "shared_memory.bin";
   auto chain_head_path = chain_config->state_dir / chain_head_filename;
   SYS_ASSERT(!std::filesystem::is_regular_file(shared_mem_path) &&
              !std::filesystem::is_regular_file(chain_head_path),
              plugin_config_exception,
              "Cannot bootstrap from snapshot endpoint with existing chain data in {}. "
              "Rerun with --delete-all-blocks --snapshot-endpoint URL to remove "
              "existing blocks and state before bootstrapping.",
              chain_config->state_dir.generic_string());

   // Parse block number from URL if present (trailing path component)
   std::optional<uint32_t> request_block_num;
   std::string base_url = endpoint_url;
   {
      while (!base_url.empty() && base_url.back() == '/') base_url.pop_back();
      auto last_slash = base_url.rfind('/');
      if (last_slash != std::string::npos && last_slash > 7) { // past http://
         auto segment = base_url.substr(last_slash + 1);
         const bool all_digits =
            !segment.empty() && std::all_of(segment.begin(), segment.end(), [](unsigned char value) {
               return std::isdigit(value) != 0;
            });
         if (all_digits) {
            request_block_num = parse_snapshot_endpoint_block_num(segment);
            SYS_ASSERT(request_block_num, plugin_config_exception,
                       snapshot_endpoint_invalid_block_request_message, segment);
            base_url = base_url.substr(0, last_slash);
         }
      }
   }

   ilog("Fetching snapshot metadata from endpoint: {}",
        fc::http::sanitized_endpoint(fc::url(base_url)));

   fc::http_client http_client(std::move(transport_options));
   http_client.set_cancel_check([]() { return app().is_quiting(); });
   fc::variant metadata_response;
   if (request_block_num) {
      auto url = fc::url(base_url + "/v1/snapshot/by_block");
      fc::mutable_variant_object payload;
      payload("block_num", *request_block_num);
      metadata_response = http_client.post_sync(url, fc::variant(payload));
   } else {
      auto url = fc::url(base_url + "/v1/snapshot/latest");
      metadata_response = http_client.post_sync(url, fc::variant(fc::mutable_variant_object()));
   }

   const auto snap_block_num = metadata_response["block_num"].as<uint32_t>();
   if (request_block_num) {
      SYS_ASSERT(snapshot_endpoint_request_matches(request_block_num, snap_block_num),
                 plugin_config_exception, snapshot_endpoint_requested_block_mismatch_message,
                 snap_block_num, *request_block_num);
   }
   const auto snap_root_hash = metadata_response["root_hash"].as<fc::crypto::blake3>();

   ilog("Snapshot metadata: block #{}, hash {}", snap_block_num, snap_root_hash.str());

   // Determine snapshots directory (default alongside data-dir)
   auto snapshots_dir = app().data_dir() / "snapshots";
   if (!std::filesystem::exists(snapshots_dir)) {
      std::filesystem::create_directories(snapshots_dir);
   }

   auto download_dest = snapshots_dir / ("snapshot-bootstrap-" + std::to_string(snap_block_num) + ".bin");

   // Download the snapshot
   ilog("Downloading snapshot for block #{} to {}", snap_block_num, download_dest.string());
   {
      auto download_url = fc::url(base_url + "/v1/snapshot/download");
      fc::mutable_variant_object download_payload;
      download_payload("block_num", snap_block_num);
      http_client.post_to_file(
         download_url, fc::variant(download_payload), download_dest, download_options);
   }

   // Quick check: compare the root hash stored in the snapshot footer against
   // the hash advertised by the endpoint. This catches download corruption but
   // not sophisticated tampering (a tampered file could update the footer hash).
   // Full integrity verification happens during snapshot loading (validate()),
   // and on-chain attestation verification happens after syncing.
   ilog("Verifying snapshot root hash...");
   {
      chain::threaded_snapshot_reader reader(download_dest);
      reader.load_index(); // reads footer + section index (fast)
      auto stored_hash = reader.get_root_hash();

      SYS_ASSERT(stored_hash == snap_root_hash, plugin_config_exception,
                 "Snapshot root hash mismatch! Endpoint advertised: {}, file contains: {}. "
                 "The downloaded snapshot may be corrupted.",
                 snap_root_hash.str(), stored_hash.str());
   }

   ilog("Snapshot hash verified successfully. Proceeding with bootstrap from block #{}", snap_block_num);

   snapshot_path = download_dest;
   snapshot_auto_fetched = true;
   snapshot_endpoint_block_num = snap_block_num;
   snapshot_loaded_root_hash = snap_root_hash;
}

bool chain_plugin_impl::verify_snapshot_attestation(const signed_block_ptr& lib_block) {
   if (!snapshot_loaded_block_num || !snapshot_attestation_startup_config) return true;

   const auto snap_block_num = *snapshot_loaded_block_num;
   const auto caught_up_tolerance = fc::seconds(30);
   const bool caught_up =
      fc::time_point::now() - lib_block->timestamp.to_time_point() < caught_up_tolerance;
   const bool within_grace = snapshot_attestation_within_grace(
      snap_block_num, lib_block->block_num(), snapshot_attestation_startup_config->block_spacing);

   try {
      bool        have_record       = false;
      bool        table_read_failed = false;
      fc::variant record_row;
      // Read the attested record from the system contract's `snaprecords` table through the
      // supported read path, which performs ABI decoding and abstracts the table store. The
      // contract creates the table as records(get_self(), get_self().value), so both the
      // code and the scope are the system account.
      // Bounds on the unified table read are JSON key *objects* keyed by the table's ABI
      // key_names -- be_key_codec::encode_key rejects bare scalars -- so the bound must be
      // {"block_num": N}, not "N". A bare scalar throws inside the scan, which the checked
      // read reports as failure rather than confirmed absence.
      auto p = make_snapshot_attestation_record_query(snap_block_num);

      // verify_snapshot_attestation() runs on the main thread from the irreversible-block
      // handler during sync, so read_table_rows takes its inline main-thread fast path and
      // never consults the shutdown flag.
      static const std::atomic<bool> not_shutting_down{false};
      const auto table_read_timeout =
         snapshot_attestation_table_read_timeout(abi_serializer_max_time_us);
      const auto read_result = app().get_plugin<chain_plugin>().read_table_rows_checked(
         std::move(p), table_read_timeout, table_read_timeout,
         snapshot_attestation_record_log_prefix, not_shutting_down);
      switch (classify_snapshot_attestation_table_read(
         read_result ? snapshot_attestation_table_read_status::success
                     : snapshot_attestation_table_read_status::failure,
         caught_up, within_grace)) {
         case snapshot_attestation_table_read_action::retry:
            return true;
         case snapshot_attestation_table_read_action::apply_missing_record_policy:
            table_read_failed = true;
            break;
         case snapshot_attestation_table_read_action::inspect_result:
            break;
      }

      if (read_result) {
         const auto& rows = read_result->rows;
         if (!rows.empty() && rows[0].is_object()
             && rows[0].get_object()[snapshot_attest::field::block_num].as_uint64() == snap_block_num
             && rows[0].get_object()[snapshot_attest::field::attested_at_block].as_uint64()
                   <= lib_block->block_num()) {
            have_record = true;
            record_row  = rows[0];
         }
      }

      if (!have_record) {
         // The snaprecords row is created by votesnaphash transactions that only land a few blocks
         // after the snapshot height, so on a fresh bootstrap it may not have synced into state by
         // the time the first finalized block past the snapshot height arrives. A record above LIB
         // is likewise unusable and must share this bounded wait: an untrusted snapshot can forge
         // an attested_at_block that never becomes irreversible. Leave snapshot_loaded_block_num
         // set while retrying on later finalized blocks.
         // This is local, non-consensus bookkeeping, so comparing the finalized block time against
         // wall-clock to detect "caught up" is appropriate.
         if (!caught_up)
            return true; // retry on the next finalized block while still catching up

         // Even at the live tip a missing record is not yet conclusive -- the providers'
         // votesnaphash transactions (which must be generated, voted on, and reach quorum) may
         // still be in flight. Keep verification pending
         // for a deterministic window of finalized blocks past the snapshot height before
         // concluding the height was never attested.
         if (within_grace)
            return true; // retry on the next finalized block while the attestation can still arrive

         snapshot_loaded_block_num.reset();
         if (table_read_failed) {
            elog(snapshot_attestation_table_read_failure_log,
                 snap_block_num, lib_block->block_num() - snap_block_num);
         } else {
            elog(snapshot_attestation_missing_record_log,
                 snap_block_num, lib_block->block_num() - snap_block_num);
         }
         app().quit();
         return false;
      }

      // The record is present -- this attempt is terminal regardless of the outcome below.
      snapshot_loaded_block_num.reset();

      // Both tuple components are immutable. Matching only the height and root hash would accept
      // a record attested for a competing same-height block id.
      const auto& record = record_row.get_object();
      const auto attested_block_id = record[snapshot_attest::field::block_id].as<block_id_type>();
      const auto attested_snapshot_hash =
         record[snapshot_attest::field::snapshot_hash].as_string();
      if (!snapshot_attestation_record_matches(
             snapshot_loaded_block_id, snapshot_loaded_root_hash,
             attested_block_id, attested_snapshot_hash)) {
         elog(snapshot_attestation_mismatch_log,
              snap_block_num, attested_block_id, attested_snapshot_hash,
              snapshot_loaded_block_id, snapshot_loaded_root_hash.str());
         app().quit();
         return false;
      }

      ilog(snapshot_attestation_verified_log,
           snap_block_num, snapshot_loaded_block_id, snapshot_loaded_root_hash.str());
      return true;

   } catch (const fc::exception& e) {
      snapshot_loaded_block_num.reset();
      elog(snapshot_attestation_verification_error_log,
           snap_block_num, e.to_detail_string());
      app().quit();
   } catch (const std::exception& e) {
      snapshot_loaded_block_num.reset();
      elog(snapshot_attestation_verification_error_log,
           snap_block_num, e.what());
      app().quit();
   }
   return false;
}

void chain_plugin_impl::enable_accept_transactions() {
   accept_transactions = true;
}

void chain_plugin::enable_accept_transactions() {
   my->enable_accept_transactions();
}

bool chain_plugin::accept_votes() const {
   return my->accept_votes;
}


void chain_plugin_impl::log_guard_exception(const chain::guard_exception&e ) {
   if (e.code() == chain::database_guard_exception::code_value) {
      elog("Database has reached an unsafe level of usage, shutting down to avoid corrupting the database.  "
           "Please increase the value set for \"chain-state-db-size-mb\" and restart the process!");
   }

   dlog("Details: {}", e.to_detail_string());
}

void chain_plugin_impl::handle_guard_exception(const chain::guard_exception& e) {
   log_guard_exception(e);

   elog("database chain::guard_exception, quitting..."); // log string searched for in: tests/nodeop_under_min_avail_ram.py
   // quit the app
   app().quit();
}

void chain_plugin::handle_guard_exception(const chain::guard_exception& e) {
   chain_plugin_impl::handle_guard_exception(e);
}

void chain_apis::api_base::handle_db_exhaustion() {
   elog("database memory exhausted: increase chain-state-db-size-mb");
   //return 1 -- it's what programs/nodeop/main.cpp considers "BAD_ALLOC"
   std::_Exit(1);
}

void chain_apis::api_base::handle_bad_alloc() {
   elog("std::bad_alloc - memory exhausted");
   //return -2 -- it's what programs/nodeop/main.cpp reports for std::exception
   std::_Exit(-2);
}

bool chain_plugin::account_queries_enabled() const {
   return my->account_queries_enabled;
}

bool chain_plugin::transaction_finality_status_enabled() const {
   return my->_trx_finality_status_processing.get();
}

namespace chain_apis {

const string read_only::KEYi64 = "i64";

namespace {
   /// Dominant retained memory of a transaction trace held by a queued response closure:
   /// per-action payload bytes, console output, and return values.  A reservation-grade
   /// estimate, deliberately ignoring small fixed-size fields -- same semantics as
   /// detail::in_flight_sizeof.
   size_t trace_retained_size(const chain::transaction_trace& trace) {
      size_t sz = sizeof(trace);
      for (const auto& at : trace.action_traces) {
         sz += sizeof(at) + at.act.data.size() + at.console.size() + at.return_value.size();
      }
      return sz;
   }

   /// Same for a block held alive by a queued response closure.  Each receipt's
   /// packed_transaction already knows its own byte count, so this is a cheap walk over the
   /// receipt list rather than a full pack of the block.
   size_t block_retained_size(const chain::signed_block& block) {
      size_t sz = sizeof(block);
      for (const auto& receipt : block.transactions)
         sz += receipt.trx.get_estimated_size();
      return sz;
   }
}

get_info_db::get_info_results read_only::get_info(const read_only::get_info_params&, const fc::time_point&) const {
   SYS_ASSERT(gidb, plugin_config_exception, "get_info being accessed when not enabled");

   // To be able to run get_info on an http thread, get_info results are stored
   // in get_info_db and updated whenever accepted_block signal is received.
   return gidb->get_info();
}

read_only::get_transaction_status_results
read_only::get_transaction_status(const read_only::get_transaction_status_params& param, const fc::time_point&) const {
   SYS_ASSERT(trx_finality_status_proc, unsupported_feature, "Transaction Status Interface not enabled.  To enable, configure nodeop with '--transaction-finality-status-max-storage-size-gb <size>'.");

   trx_finality_status_processing::chain_state ch_state = trx_finality_status_proc->get_chain_state();

   const auto trx_st = trx_finality_status_proc->get_trx_state(param.id);
   // check if block_id is set to a valid value, since trx_finality_status_proc does not use optionals for the block data
   const auto trx_block_valid = trx_st && trx_st->block_id != chain::block_id_type{};

   return {
      trx_st ? trx_st->status : "UNKNOWN",
      trx_block_valid ? std::optional<uint32_t>(chain::block_header::num_from_id(trx_st->block_id)) : std::optional<uint32_t>{},
      trx_block_valid ? std::optional<chain::block_id_type>(trx_st->block_id) : std::optional<chain::block_id_type>{},
      trx_block_valid ? std::optional<fc::time_point>(trx_st->block_timestamp) : std::optional<fc::time_point>{},
      trx_st ? std::optional<fc::time_point>(trx_st->expiration) : std::optional<fc::time_point>{},
      chain::block_header::num_from_id(ch_state.head_id),
      ch_state.head_id,
      ch_state.head_block_timestamp,
      chain::block_header::num_from_id(ch_state.irr_id),
      ch_state.irr_id,
      ch_state.irr_block_timestamp,
      ch_state.earliest_tracked_block_id,
      chain::block_header::num_from_id(ch_state.earliest_tracked_block_id)
   };
}

read_only::get_activated_protocol_features_results
read_only::get_activated_protocol_features( const read_only::get_activated_protocol_features_params& params,
                                            const fc::time_point& deadline )const {
   read_only::get_activated_protocol_features_results result;
   const auto& pfm = db.get_protocol_feature_manager();

   uint32_t lower_bound_value = std::numeric_limits<uint32_t>::lowest();
   uint32_t upper_bound_value = std::numeric_limits<uint32_t>::max();

   if( params.lower_bound ) {
      lower_bound_value = *params.lower_bound;
   }

   if( params.upper_bound ) {
      upper_bound_value = *params.upper_bound;
   }

   if( upper_bound_value < lower_bound_value )
      return result;

   auto walk_range = [&]( auto itr, auto end_itr, auto&& convert_iterator ) {
      fc::mutable_variant_object mvo;
      mvo( "activation_ordinal", 0 );
      mvo( "activation_block_num", 0 );

      auto& activation_ordinal_value   = mvo["activation_ordinal"];
      auto& activation_block_num_value = mvo["activation_block_num"];

      // activated protocol features are naturally limited and unlikely to ever reach max_return_items
      for( ; itr != end_itr; ++itr ) {
         const auto& conv_itr = convert_iterator( itr );
         activation_ordinal_value   = conv_itr.activation_ordinal();
         activation_block_num_value = conv_itr.activation_block_num();

         result.activated_protocol_features.emplace_back( conv_itr->to_variant( false, &mvo ) );
      }
   };

   auto get_next_if_not_end = [&pfm]( auto&& itr ) {
      if( itr == pfm.cend() ) return itr;

      ++itr;
      return itr;
   };

   auto lower = ( params.search_by_block_num ? pfm.lower_bound( lower_bound_value )
                                             : pfm.at_activation_ordinal( lower_bound_value ) );

   auto upper = ( params.search_by_block_num ? pfm.upper_bound( upper_bound_value )
                                             : get_next_if_not_end( pfm.at_activation_ordinal( upper_bound_value ) ) );

   if( params.reverse ) {
      walk_range( std::make_reverse_iterator(upper), std::make_reverse_iterator(lower),
                  []( auto&& ritr ) { return --(ritr.base()); } );
   } else {
      walk_range( lower, upper, []( auto&& itr ) { return itr; } );
   }

   return result;
}

uint64_t convert_to_type(const sysio::name &n, const string &desc) {
   return n.to_uint64_t();
}

template<>
uint64_t convert_to_type(const string& str, const string& desc) {

   try {
      return boost::lexical_cast<uint64_t>(str.c_str(), str.size());
   } catch( ... ) { }

   try {
      auto trimmed_str = str;
      boost::trim(trimmed_str);
      name s(trimmed_str);
      return s.to_uint64_t();
   } catch( ... ) { }

   if (str.find(',') != string::npos) { // fix #6274 only match formats like 4,SYS
      try {
         auto symb = sysio::chain::symbol::from_string(str);
         return symb.value();
      } catch( ... ) { }
   }

   try {
      return ( sysio::chain::string_to_symbol( 0, str ) >> 8 );
   } catch( ... ) {
      SYS_ASSERT( false, chain_type_exception, "Could not convert {} string '{}' to any of the following: "
                        "uint64_t, valid name, or valid symbol (with or without the precision)",
                  desc, str);
   }
}

template<>
double convert_to_type(const string& str, const string& desc) {
   double val{};
   try {
      val = fc::variant(str).as<double>();
   } FC_RETHROW_EXCEPTIONS(warn, "Could not convert {} string '{}' to key type.", desc, str )

   SYS_ASSERT( !std::isnan(val), chain::contract_table_query_exception,
               "Converted {} string '{}' to NaN which is not a permitted value for the key type", desc, str );

   return val;
}

string get_table_type( const abi_def& abi, const string& table_name ) {
   for( const auto& t : abi.tables ) {
      if( t.name == table_name ){
         return t.index_type;
      }
   }
   SYS_ASSERT( false, chain::contract_table_query_exception, "Table {} is not specified in the ABI", table_name );
}

const chain::table_def& get_kv_table_def( const abi_def& abi, const string& table_name ) {
   for( const auto& t : abi.tables ) {
      if( t.name == table_name )
         return t;
   }
   SYS_ASSERT( false, chain::contract_table_query_exception, "Table {} is not specified in the ABI", table_name );
}

/// Strip the first \p count fields from a decoded key variant object.
/// Used to remove the scope prefix from keys returned to the client.
fc::variant strip_scope_fields(fc::variant&& full_key, size_t count) {
   if (count == 0) return std::move(full_key);
   auto& key_obj = full_key.get_object();
   fc::mutable_variant_object stripped;
   size_t idx = 0;
   for (auto it = key_obj.begin(); it != key_obj.end(); ++it, ++idx) {
      if (idx >= count)
         stripped(it->key(), it->value());
   }
   return fc::variant(std::move(stripped));
}

/// Render a json=true `next_key` for a key the codec could not NAME: the `0x` tag
/// `fc::from_hex` already understands, followed by the hex of the COMPLETE stored key.
///
/// Absolute, never scope-relative. A relative cursor has to be re-prefixed on the way
/// back in, and a key that is nothing but the scope prefix leaves an EMPTY remainder —
/// which reads as "no bound" and restarts the page instead of resuming it. The tag
/// lets the bound parser hand these bytes to the index untouched, so the scope prefix
/// is never added or removed by agreement between two sites.
std::string to_raw_cursor(std::string_view key) {
   return fc::to_hex(key.data(), static_cast<uint32_t>(key.size()), /*add_prefix=*/true);
}

/// Separates the secondary key from the primary key in a hex secondary-index cursor that names both.
constexpr char secondary_position_separator = ':';

/// Append a primary key to a hex secondary-index cursor, so it names one row among those sharing its secondary key.
std::string append_primary_position(std::string cursor, std::string_view primary_key) {
   cursor += secondary_position_separator;
   cursor += fc::to_hex(primary_key.data(), static_cast<uint32_t>(primary_key.size()));
   return cursor;
}

/// Render a json=true row `key` the codec could not NAME, the same way on the variant and
/// streaming paths. The hex is scope-relative, matching strip_scope_fields on the JSON path,
/// so the hex form and a decoded key describe the same key; untagged hex still means "within
/// the scope", so it remains feedable as a bound.
///
/// Except when the remainder is EMPTY — a row whose whole key is the scope prefix. "" reads
/// as no bound at all, so the displayed key would not be replayable; emit the tagged complete
/// key instead, which is (see to_raw_cursor).
std::string unnamed_key_to_hex(std::string_view key, size_t scope_prefix_size) {
   if (key.size() == scope_prefix_size)
      return to_raw_cursor(key);
   return fc::to_hex(key.data() + scope_prefix_size, static_cast<uint32_t>(key.size() - scope_prefix_size));
}

size_t read_only::phase1_retained_size(const read_only::table_rows_phase1& hp) {
   size_t sz = fc::raw::pack_size(hp.abi) + hp.next_key.size();
   for (const auto& row : hp.rows)
      sz += owned_table_row_bytes(row.key.size(), row.value.size());
   return sz;
}

read_only::table_rows_phase1
read_only::collect_table_rows_phase1( const read_only::get_table_rows_params& p, const fc::time_point& deadline ) const {
   abi_def abi = sysio::chain_apis::get_abi( db, p.code );
   const auto& tbl = get_kv_table_def( abi, p.table );

   // Capture key metadata for use in both phases.
   auto key_names = tbl.key_names;
   auto key_types = tbl.key_types;

   // Resolve the ABI-aware encode/decode plan once per request. nullopt when a
   // key type is genuinely unrepresentable. Key OUTPUT (the `key` field and the
   // `next_key` cursor) then falls back to bare hex, and the json=true BOUND
   // parser accepts hex straight back — so a cursor is always feedable, which is
   // what page two needs. The same escape covers a leaf the codec can decode but
   // cannot NAME (a slug_name with no canonical spelling).
   // No in-tree table declares such a key type today (uint256/int256 have no CDT
   // producer), so the nullopt branches below are defensive; the codec rejection
   // that drives them is unit-tested in be_key_codec_tests `rejections`.
   std::optional<std::vector<chain::be_key_codec::key_shape>> key_shapes;
   try {
      key_shapes = chain::be_key_codec::build_key_shapes(abi, key_names, key_types);
   } catch (const fc::exception& e) {
      // Unrepresentable key type (e.g. uint256/int256): leave key_shapes unset so
      // key output falls back to hex, which the bound parser takes back verbatim.
      // Log so the fallback is diagnosable.
      dlog("be_key_codec: table {} has no representable JSON key shape; keys render as hex "
           "and hex bounds are accepted on the way back in ({})",
           p.table, e.top_message());
   }

   // Use table_id from ABI (set by CDT's compute_table_id at compile time).
   const uint16_t table_id = tbl.table_id;

   // `all_rows` is a C++-only escape hatch (not FC_REFLECT'd) that walks the entire scan in a single call,
   // ignoring any caller-supplied `limit`, `time_limit_ms`, or `deadline`. In-tree callers that set it are driven
   // by a tick, not an RPC deadline, and need the whole table every call. HTTP callers cannot reach this path.
   fc::time_point params_deadline;
   if (p.all_rows) {
      params_deadline = fc::time_point::maximum();
   } else if (p.time_limit_ms) {
      params_deadline = std::min(fc::time_point::now().safe_add(fc::milliseconds(*p.time_limit_ms)), deadline);
   } else {
      params_deadline = deadline;
   }

   // --- Validate find vs bounds ---
   SYS_ASSERT(p.find.empty() || (p.lower_bound.empty() && p.upper_bound.empty()),
              chain::contract_table_query_exception,
              "Cannot combine 'find' with 'lower_bound' or 'upper_bound'");

   // Handle find: treat as exact key lookup by setting bounds to the same value.
   // `all_rows` uncaps the per-scan limit so the single call walks every row; `find` stays limit=1 because it's an
   // exact-match lookup.
   const string& effective_lower = p.find.empty() ? p.lower_bound : p.find;
   const string& effective_upper = p.find.empty() ? p.upper_bound : p.find;
   const uint32_t user_limit     = p.all_rows ? std::numeric_limits<uint32_t>::max() : p.limit;
   uint32_t effective_limit      = p.find.empty() ? user_limit : 1;

   // --- Scope handling ---
   // If key_names[0] == "scope", this table uses scoped keys. The scope field must
   // be prepended to all encoded bounds so B-tree iteration is naturally scoped.
   bool table_is_scoped = !key_names.empty() && key_names[0] == "scope";
   std::vector<char> scope_prefix_bytes; // encoded scope field (empty if unscoped)
   size_t scope_key_count = 0;          // number of key fields that form the scope prefix

   SYS_ASSERT(!table_is_scoped || p.find.empty() || !p.scope.empty(),
              chain::contract_table_query_exception,
              "Cannot use 'find' on a scoped table without specifying 'scope'");

   if (table_is_scoped) {
      if (!p.scope.empty()) {
         // Parse scope using ABI type to avoid ambiguity (fixes Spring #1379).
         // "11111" as name ≠ "11111" as uint64.  ABI key_types[0] tells us which.
         // Fallback: if ABI type parsing fails, try uint64 (handles "0" for name{}).
         const auto& scope_type = key_types.empty() ? string("name") : key_types[0];
         uint64_t scope_val = 0;
         if (scope_type == "name") {
            try {
               scope_val = name(p.scope).to_uint64_t();
            } catch (...) {
               // name() failed (e.g., "0") — fall back to uint64
               scope_val = convert_to_type<uint64_t>(p.scope, "scope");
            }
         } else {
            // uint64, symbol_code, etc. — use generic conversion
            scope_val = convert_to_type<uint64_t>(p.scope, "scope");
         }
         scope_prefix_bytes.resize(8);
         chain::kv_encode_be64(scope_prefix_bytes.data(), scope_val);
         scope_key_count = 1;
      }
      // else: scope is empty — iterate ALL scopes (no prefix filtering)
   }

   // Phase 1: Collect raw rows on the main thread; the caller's Phase 2 closure
   // ABI-decodes on the http thread pool.
   using raw_row       = owned_table_row;
   using http_params_t = table_rows_phase1;

   bool show_payer = p.show_payer.has_value() && *p.show_payer;
   http_params_t hp;
   hp.json       = p.json;
   hp.show_payer = show_payer;


   // --- Resolve index_name ---
   // Supports: empty (primary), named secondary ("byowner"), or numeric position ("2" = first secondary)
   std::string resolved_index_name;
   if (!p.index_name.empty()) {
      // Check if all digits → numeric position
      bool is_numeric = std::all_of(p.index_name.begin(), p.index_name.end(), ::isdigit);
      if (is_numeric) {
         uint64_t pos = fc::to_uint64(p.index_name);
         if (pos <= 1) {
            // Position 1 = primary — leave resolved_index_name empty
         } else {
            // Position 2 = first secondary, 3 = second, etc.
            size_t idx = static_cast<size_t>(pos - 2);
            SYS_ASSERT(idx < tbl.secondary_indexes.size(), chain::contract_table_query_exception,
               "Index position {} out of range for table '{}' (has {} secondary indexes)",
               pos, p.table, tbl.secondary_indexes.size());
            resolved_index_name = tbl.secondary_indexes[idx].name;
         }
      } else {
         resolved_index_name = p.index_name;
      }
   }

   // For secondary index queries, bounds are secondary key values (single field).
   // For primary queries, bounds are full primary key objects (minus scope if scoped).
   auto bound_key_shapes = key_shapes;
   if (!resolved_index_name.empty()) {
      // Secondary index: bound is a single value matching the index's key_type
      for (const auto& si : tbl.secondary_indexes) {
         if (si.name == resolved_index_name) {
            try {
               bound_key_shapes = std::vector<chain::be_key_codec::key_shape>{
                  chain::be_key_codec::build_key_shape(abi, si.name, si.key_type)};
            } catch (const fc::exception& e) {
               // Unrepresentable secondary key type: drop the shape so a JSON
               // bound rejects cleanly and hex bounds still work. Log the fallback.
               bound_key_shapes.reset();
               dlog("be_key_codec: secondary index {} on table {} has no representable JSON key shape; "
                    "JSON bounds will be rejected ({})", si.name, p.table, e.top_message());
            }
            break;
         }
      }
   } else if (scope_key_count > 0 && !p.scope.empty() && bound_key_shapes) {
      // Primary query with scope set: bounds represent the within-scope portion
      // (all key fields after scope). Strip the scope field from bound metadata.
      bound_key_shapes->erase(bound_key_shapes->begin(),
                              bound_key_shapes->begin() + static_cast<ptrdiff_t>(scope_key_count));
   }

   // A secondary index orders the rows that share a secondary key by primary key, so a cursor that ends a page inside
   // such a run names the primary key too. JSON spells it as the primary key's fields beside the index's field, the way
   // a row's `key` names them: within the scope, which is all a scoped table's index stores. Not possible when a
   // primary key field has the index's name; such a cursor takes the raw form.
   std::optional<std::vector<chain::be_key_codec::key_shape>> primary_position_shapes;
   if (!resolved_index_name.empty() && key_shapes) {
      primary_position_shapes = key_shapes;
      if (table_is_scoped)
         primary_position_shapes->erase(primary_position_shapes->begin());
      if (std::ranges::any_of(*primary_position_shapes,
                              [&](const auto& shape) { return shape.name == resolved_index_name; }))
         primary_position_shapes.reset();
   }

   // Parse bounds. When json=true the first NON-WHITESPACE character says which of
   // three forms a bound takes:
   //   '{'   a JSON key OBJECT — names the fields WITHIN the scope, so the scope
   //         prefix is prepended below
   //   "0x"  a RAW cursor — already the COMPLETE stored key, used verbatim
   //   else  bare hex — within-scope, like the object form
   // A cursor takes the raw form when the codec could not NAME the key (an
   // unrepresentable key type, or a slug_name with no canonical spelling); see
   // to_raw_cursor for why it carries the whole key rather than the remainder.
   // json=false is hex only and unchanged — the complete stored key, untagged.
   //
   // A secondary-index cursor may also name a primary key (see primary_position_shapes):
   // as the primary key's fields in the JSON object, or as `:` and the primary key's hex
   // after either hex form.
   struct parsed_bound {
      std::vector<char> bytes;
      /// The bytes are already a COMPLETE stored key, scope prefix included, so they
      /// are never prefixed again -- and must be checked to lie inside the scope.
      bool              complete = false;
      /// For a secondary index, the stored primary key that places the bound among the
      /// rows sharing its secondary key: the bound sits just before that row. Empty
      /// otherwise, which sorts before every primary key, so the bound sits before them all.
      std::vector<char> primary;
   };
   auto parse_bound = [&](const std::string& bound) {
      parsed_bound out;
      // Dispatch on the first non-whitespace character: fc::json::from_string accepts
      // leading whitespace, so `  {"code":"ETH"}` is a valid JSON bound and must not
      // reach the hex reader, which throws on the brace.
      //
      // An all-whitespace bound is refused rather than trimmed to nothing: the caller
      // only reaches here with a NON-empty bound, and silently turning one into zero
      // bytes would read downstream as "no bound" and restart the page.
      const size_t start = bound.find_first_not_of(" \t\n\r");
      SYS_ASSERT(start != std::string::npos, chain::contract_table_query_exception,
                 "Table {} bound is entirely whitespace", p.table);
      std::string body = bound.substr(start);
      if (p.json && body.starts_with('{')) {
         SYS_ASSERT(bound_key_shapes, chain::contract_table_query_exception,
                    "Table {} key type is not representable as a JSON bound; use hex bounds", p.table);
         const auto key_var = fc::json::from_string(body);
         out.bytes = chain::be_key_codec::encode_key(key_var, *bound_key_shapes);
         if (primary_position_shapes) {
            const auto& fields = key_var.get_object();
            if (std::ranges::any_of(*primary_position_shapes,
                                    [&](const auto& shape) { return fields.contains(shape.name.c_str()); }))
               out.primary = chain::be_key_codec::encode_key(key_var, *primary_position_shapes);
         }
         return out;
      }
      if (const size_t separator = body.find(secondary_position_separator); separator != std::string::npos) {
         SYS_ASSERT(!resolved_index_name.empty(), chain::contract_table_query_exception,
                    "Table {} bound '{}' names a primary key position, which only a secondary index bound can",
                    p.table, bound);
         const auto primary = fc::from_hex(fc::trim_hex_prefix(body.substr(separator + 1)));
         out.primary.assign(primary.begin(), primary.end());
         body.resize(separator);
      }
      // Which bounds are already COMPLETE keys:
      //   json=true  + "0x"  -> a raw cursor (fc::from_hex trims the tag itself; this
      //                        only has to NOTICE it)
      //   json=true  + hex   -> within-scope, like the key object
      //   json=false         -> always complete, by the contract this PR restores
      const std::string_view hex = fc::trim_hex_prefix(body);
      out.complete          = !p.json || hex.size() != body.size();
      const auto v          = fc::from_hex(hex);
      out.bytes.assign(v.begin(), v.end());
      // A complete bound carries its own scope, so nothing prefixes it — which makes it
      // the caller's word for where to start. Unchecked, that is a scope bypass:
      // `scope=B` with a bound naming scope A seeks into A while the default upper
      // bound is still the end of B, so the scan walks every scope in between; a bare
      // `0x` decodes to nothing and starts at the front of the table. `find` shares
      // this path, so it escapes its own scope the same way.
      //
      // Rejected rather than clamped — a bound naming another scope is a caller error,
      // and quietly returning a different range is how that stays invisible.
      if (out.complete && !scope_prefix_bytes.empty()) {
         SYS_ASSERT(out.bytes.size() >= scope_prefix_bytes.size()
                       && std::equal(scope_prefix_bytes.begin(), scope_prefix_bytes.end(),
                                     out.bytes.begin()),
                    chain::contract_table_query_exception,
                    "Table {} bound '{}' is outside scope {}", p.table, bound, p.scope);
      }
      return out;
   };

   std::vector<char> lb_bytes;
   std::vector<char> lb_primary;
   bool              lb_complete = false;
   if (!effective_lower.empty()) {
      auto parsed = parse_bound(effective_lower);
      lb_bytes    = std::move(parsed.bytes);
      lb_primary  = std::move(parsed.primary);
      lb_complete = parsed.complete;
   }
   std::vector<char> ub_bytes;
   std::vector<char> ub_primary;
   bool              ub_complete = false;
   bool has_upper = !effective_upper.empty();
   if (has_upper) {
      auto parsed = parse_bound(effective_upper);
      ub_bytes    = std::move(parsed.bytes);
      ub_primary  = std::move(parsed.primary);
      ub_complete = parsed.complete;
   }
   SYS_ASSERT(p.find.empty() || lb_primary.empty(), chain::contract_table_query_exception,
              "Table {} find '{}' names a primary key position; find takes a key, not a page cursor", p.table, p.find);

   // For find: upper bound must be exclusive, so increment the encoded bytes
   // to create an exclusive upper bound (find key + 1 byte).
   if (!p.find.empty() && has_upper) {
      ub_bytes.push_back('\0');
   }

   // Scope handling for bounds. Two INDEPENDENT jobs, and conflating them is what
   // produced the two defects this replaces.
   //
   //   CONFINEMENT — an ABSENT bound on a scoped table defaults to that scope's own
   //   range. Without it the scan walks the entire table_id partition, across every
   //   scope. This has nothing to do with how a supplied bound is encoded, and it
   //   applies to a secondary index exactly as it does to the primary; the secondary
   //   branch previously skipped it, so an unbounded scoped secondary query returned
   //   other scopes' rows.
   //
   //   PREFIXING — a SUPPLIED json=true bound names only the within-scope fields, so
   //   it needs the prefix. A json=false bound is the COMPLETE stored key by contract:
   //   it is what next_key emits, and what a caller assembles by hand (see the scoped
   //   secondary bounds in get_kv_rows_index_name_test). A raw `0x` cursor is complete
   //   as well. Neither is prefixed — the primary branch previously prefixed both,
   //   which pushed a json=false resume past the end of its own scope.
   //
   // Secondary keys are [scope:8B BE][sec_value:N] and primary keys [scope:8B BE][key],
   // so one prefix range bounds either.
   if (!scope_prefix_bytes.empty()) {
      auto prepend_scope = [&](const std::vector<char>& bound) -> std::vector<char> {
         std::vector<char> scoped;
         scoped.reserve(scope_prefix_bytes.size() + bound.size());
         scoped.insert(scoped.end(), scope_prefix_bytes.begin(), scope_prefix_bytes.end());
         scoped.insert(scoped.end(), bound.begin(), bound.end());
         return scoped;
      };

      if (effective_lower.empty())
         lb_bytes = scope_prefix_bytes;
      else if (!lb_complete)
         lb_bytes = prepend_scope(lb_bytes);

      if (has_upper) {
         if (!ub_complete)
            ub_bytes = prepend_scope(ub_bytes);
      } else if (auto scope_upper = primary_prefix_upper(scope_prefix_bytes)) {
         // No successor (an all-0xFF prefix) leaves the scan to stop at the table_id boundary.
         ub_bytes  = std::move(*scope_upper);
         has_upper = true;
      }
   }

   std::string_view lb_sv(lb_bytes.data(), lb_bytes.size());
   std::string_view ub_sv(ub_bytes.data(), ub_bytes.size());
   std::string_view lb_primary_sv(lb_primary.data(), lb_primary.size());
   std::string_view ub_primary_sv(ub_primary.data(), ub_primary.size());

   uint32_t limit = effective_limit;
   // Bound the per-page row count exactly as get_table_by_scope does: when the scan is subject to a finite
   // deadline, clamp the caller's limit to api_base::max_return_items so a single HTTP page cannot stage an
   // unbounded number of KV rows before the response byte budget is enforced. The caller recovers the
   // remaining rows through the existing more/next_key pagination. Two cases are intentionally exempt --
   // params_deadline is maximum() for both: an in-process all_rows full-table walk, and an operator-configured
   // unlimited http-max-response-time-ms (-1).
   if (params_deadline != fc::time_point::maximum() && limit > max_return_items)
      limit = max_return_items;
   // The page's copied bytes are bounded whatever the deadline, so neither an unlimited deadline nor large rows let one
   // request stage an unbounded copy; the page ends with more/next_key after the row that reaches the limit.
   const uint64_t max_page_bytes = p.all_rows ? std::numeric_limits<uint64_t>::max() : max_return_bytes;
   bool reverse = p.reverse.has_value() && *p.reverse;

   // --- Secondary index query path ---
   if (!resolved_index_name.empty()) {
      // Find the secondary index in the ABI
      uint16_t sec_tid = 0;
      bool found_idx = false;
      for (const auto& si : tbl.secondary_indexes) {
         if (si.name == resolved_index_name) {
            sec_tid = si.table_id;
            found_idx = true;
            break;
         }
      }
      SYS_ASSERT(found_idx, chain::contract_table_query_exception,
         "Secondary index '{}' not found in ABI for table '{}'", resolved_index_name, p.table);

      const auto& store = db.kv();

      // For scoped tables (multi_index, kv_multi_index, kv::scoped_table), the
      // contract stores pri_key as the in-scope portion only — the chain's
      // primary index keys these rows under [scope:8B BE][pri_key]. To look up
      // the primary row we must prepend the scope prefix; we also store the
      // full key in r.key so the downstream ABI decoder (which expects scope +
      // pk fields) can decode it. For unscoped kv::table, scope_prefix_bytes
      // is empty and the pri_key already represents the full primary key.
      auto fetch_primary = [&](const chain::kv_index_entry& sec_obj) -> raw_row {
         std::vector<char> full_key;
         full_key.reserve(scope_prefix_bytes.size() + sec_obj.pri_key.size());
         full_key.insert(full_key.end(), scope_prefix_bytes.begin(), scope_prefix_bytes.end());
         full_key.insert(full_key.end(), sec_obj.pri_key.begin(), sec_obj.pri_key.end());
         std::string_view full_sv(full_key.data(), full_key.size());
         const auto primary = store.find_row(p.code, table_id, full_sv);
         raw_row r;
         r.key = std::move(full_key);
         if (primary) {
            r.value.assign(primary->value.begin(), primary->value.end());
            r.payer = primary->payer;
         }
         return r;
      };

      // Whether a cursor at index row `at` must name its primary key: the row before it in the index shares its
      // secondary key, so the secondary key alone would put the cursor at the start of their run. A forward page
      // resumed there repeats rows, and can repeat the same page forever; a reverse one skips the rest of the run.
      const auto shares_secondary_key_with_previous = [&](const chain::kv_index_entry& at,
                                                          const chain::kv_index_cursor& cursor) {
         chain::kv_index_entry previous;
         return cursor.clone()->prev(previous) && previous.code == at.code && previous.table_id == at.table_id &&
                previous.sec_key == at.sec_key;
      };

      // Format a secondary-index `next_key` value at the row under `cursor`, naming its primary key
      // when shares_secondary_key_with_previous says the secondary key alone cannot place it.
      // When `p.json` is set, emit a JSON object matching the bound syntax (e.g.
      // `{"byowner":"u4"}`, or `{"byowner":"u3","id":4}` with the primary key) so
      // `upper_bound = next_key` round-trips through the bound parser, which expects
      // JSON when `p.json` is set. A key the codec cannot NAME falls back to a raw
      // cursor, which that parser feeds back verbatim — so next_key is always feedable.
      auto emit_secondary_next_key = [&](const chain::kv_index_cursor& cursor) {
         chain::kv_index_entry at;
         cursor.read(at);
         const std::string_view sk = at.sec_key;
         const std::optional<std::string_view> pk =
            shares_secondary_key_with_previous(at, cursor) ? std::optional{at.pri_key} : std::nullopt;
         if (p.json) {
            try {
               // The shape describes the WITHIN-SCOPE fields, so the decode sees the
               // remainder; the raw fallback below still carries the whole key.
               std::string_view sv = sk;
               if (!scope_prefix_bytes.empty() && sv.size() >= scope_prefix_bytes.size()) {
                  sv.remove_prefix(scope_prefix_bytes.size());
               }
               FC_ASSERT(bound_key_shapes, "be_key_codec: key shape unresolved");
               fc::mutable_variant_object key_obj(
                  chain::be_key_codec::decode_key(sv.data(), sv.size(), *bound_key_shapes).get_object());
               if (pk) {
                  FC_ASSERT(primary_position_shapes, "be_key_codec: primary key position not nameable");
                  const auto primary =
                     chain::be_key_codec::decode_key(pk->data(), pk->size(), *primary_position_shapes);
                  for (const auto& field : primary.get_object())
                     key_obj(field.key(), field.value());
               }
               hp.next_key = fc::json::to_string(fc::variant(std::move(key_obj)), fc::time_point::maximum());
               return;
            } catch (...) {
               hp.next_key = pk ? append_primary_position(to_raw_cursor(sk), *pk) : to_raw_cursor(sk);
               return;
            }
         }
         // json=false takes the stored key verbatim on the way back in.
         hp.next_key = fc::to_hex(sk.data(), sk.size());
         if (pk)
            hp.next_key = append_primary_position(std::move(hp.next_key), *pk);
      };

      // Bounds are positions (secondary key, primary key) in the index's own order. A bound without a primary key has
      // an empty one, which sorts first, so it sits before every row with its secondary key.
      const chain::kv_position lower_position{p.code, sec_tid, lb_sv, lb_primary_sv};
      const chain::kv_position upper_position{p.code, sec_tid, ub_sv, ub_primary_sv};
      const auto below_upper = [&](const chain::kv_index_entry& entry) {
         return std::pair{entry.sec_key, entry.pri_key} < std::pair{ub_sv, ub_primary_sv};
      };

      auto cursor = store.open_index_cursor();
      chain::kv_index_entry entry;
      if (!reverse) {
         bool on_entry = cursor->seek_lower(lower_position, entry);
         // Shared by the loop and the deadline cut, so a cut never reports a next row past the upper bound.
         const auto in_range = [&] {
            return on_entry && entry.code == p.code && entry.table_id == sec_tid && (!has_upper || below_upper(entry));
         };
         uint32_t count = 0;
         uint64_t bytes = 0;
         while (in_range()) {
            if (count >= limit) {
               hp.more = true;
               emit_secondary_next_key(*cursor);
               break;
            }
            const auto& row = hp.rows.emplace_back(fetch_primary(entry));
            bytes += owned_table_row_bytes(row.key.size(), row.value.size());
            ++count;
            on_entry = cursor->next(entry);
            if (fc::time_point::now() >= params_deadline || bytes >= max_page_bytes) {
               if (in_range()) {
                  hp.more = true;
                  emit_secondary_next_key(*cursor);
               }
               break;
            }
         }
      } else {
         // Reverse iteration.
         //
         // Resume cursor semantics: `next_key` is the LAST RETURNED row's position,
         // not the first unseen row's. Callers resume with
         // `upper_bound = next_key`; since `upper_bound` is exclusive and the
         // reverse loop starts at `lower_bound(upper_bound)` then `--itr`, the
         // next page yields the first row strictly below the last returned
         // one -- i.e. the first unseen row. Setting `next_key` to the first
         // unseen row's position instead would skip that row at every page boundary.
         chain::kv_index_entry begin;
         const bool begin_exists = store.open_index_cursor()->seek_lower(lower_position, begin);
         const auto same_position = [](const chain::kv_index_entry& a, const chain::kv_index_entry& b) {
            return a.code == b.code && a.table_id == b.table_id && a.sec_key == b.sec_key && a.pri_key == b.pri_key;
         };
         const auto at_begin = [&](bool exists, const chain::kv_index_entry& at) {
            return exists && begin_exists ? same_position(at, begin) : exists == begin_exists;
         };
         bool on_entry;
         if (!has_upper) {
            on_entry = cursor->seek_past_table(p.code, sec_tid, entry);
         } else if (std::pair{ub_sv, ub_primary_sv} < std::pair{lb_sv, lb_primary_sv}) {
            // An inverted range is empty. Seeking the upper bound would start the cursor below `begin`, and the walk
            // down could then step off the front of the index.
            on_entry = cursor->seek_lower(lower_position, entry);
         } else {
            on_entry = cursor->seek_lower(upper_position, entry);
         }
         uint32_t count = 0;
         uint64_t bytes = 0;
         if (!at_begin(on_entry, entry)) {
            do {
               on_entry = cursor->prev(entry);
               if (!on_entry || entry.code != p.code || entry.table_id != sec_tid) break;
               if (!lb_bytes.empty() && entry.sec_key < lb_sv) break;
               if (count >= limit) {
                  if (count > 0) {
                     hp.more = true;
                     // `next_key` names the last-returned row, one step above the row this cursor has just reached.
                     const auto last_added = cursor->clone();
                     chain::kv_index_entry last_returned;
                     last_added->next(last_returned);
                     emit_secondary_next_key(*last_added);
                  }
                  break;
               }
               const auto& row = hp.rows.emplace_back(fetch_primary(entry));
               bytes += owned_table_row_bytes(row.key.size(), row.value.size());
               ++count;
               if (fc::time_point::now() >= params_deadline || bytes >= max_page_bytes) {
                  if (!at_begin(on_entry, entry)) {
                     hp.more = true;
                     emit_secondary_next_key(*cursor);
                  }
                  break;
               }
            } while (!at_begin(on_entry, entry));
         }
      }

      hp.abi               = std::move(abi);
      hp.tbl_name          = p.table;
      hp.key_shapes        = std::move(key_shapes);
      hp.scope_key_count   = scope_key_count;
      hp.scope_prefix_size = scope_prefix_bytes.size();
      return hp;
   }

   // The primary collector is shared with in-process query consumers. Compatibility
   // mode retains this API's post-row deadline and reverse exclusive-upper cursor.
   primary_scan_request request{p.code, table_id, std::move(lb_bytes),
      has_upper ? std::optional<std::vector<char>>(std::move(ub_bytes)) : std::nullopt,
      reverse ? scan_direction::reverse : scan_direction::forward, limit};
   table_read_budget budget;
   budget.deadline  = params_deadline;
   budget.max_bytes = max_page_bytes;
   auto page = capture_primary_page(db, request, budget);
   hp.rows = std::move(page.rows);
   hp.more = page.more;
   if (page.more) {
      const auto& key = page.resume;
      if (p.json) {
         try {
            FC_ASSERT(key_shapes, "be_key_codec: key shape unresolved");
            auto full_key = chain::be_key_codec::decode_key(key.data(), key.size(), *key_shapes);
            hp.next_key = fc::json::to_string(strip_scope_fields(std::move(full_key), scope_key_count),
                                             fc::time_point::maximum());
         } catch (...) {
            hp.next_key = to_raw_cursor(std::string_view(key.data(), key.size()));
         }
      } else {
         // json=false takes the stored key verbatim on the way back in.
         hp.next_key = fc::to_hex(key.data(), static_cast<uint32_t>(key.size()));
      }
   }

   hp.abi               = std::move(abi);
   hp.tbl_name          = p.table;
   hp.key_shapes        = std::move(key_shapes);
   hp.scope_key_count   = scope_key_count;
   hp.scope_prefix_size = scope_prefix_bytes.size();
   return hp;
}

read_only::get_table_rows_return_t
read_only::get_table_rows( const read_only::get_table_rows_params& p, const fc::time_point& deadline ) const {
   auto hp = collect_table_rows_phase1(p, deadline);
   const size_t retained = phase1_retained_size(hp);
   auto phase2 = [hp = std::move(hp),
                  abi_serializer_max_time = abi_serializer_max_time,
                  shorten_abi_errors      = shorten_abi_errors,
                  all_rows                = p.all_rows,
                  values_only             = p.values_only.value_or(false),
                  filter                  = p.filter]() mutable
      -> chain::t_or_exception<read_only::get_table_rows_result> {
      read_only::get_table_rows_result result;

      abi_serializer abis;
      abis.set_abi(std::move(hp.abi), abi_serializer::create_yield_function(abi_serializer_max_time));
      auto value_type = abis.get_table_type(hp.tbl_name);

      for (auto& row : hp.rows) {
         fc::mutable_variant_object obj;

         // Decode key -- a key the codec cannot name falls back to hex, which the
         // json=true bound parser accepts back verbatim.
         if (hp.json) {
            try {
               FC_ASSERT(hp.key_shapes, "be_key_codec: key shape unresolved");
               auto full_key = chain::be_key_codec::decode_key(
                  row.key.data(), row.key.size(), *hp.key_shapes);
               obj("key", strip_scope_fields(std::move(full_key), hp.scope_key_count));
            } catch (...) {
               obj("key", unnamed_key_to_hex(std::string_view(row.key.data(), row.key.size()),
                                             hp.scope_prefix_size));
            }
         } else {
            obj("key", fc::to_hex(row.key.data(), static_cast<uint32_t>(row.key.size())));
         }

         // Decode value -- fall back to hex if ABI decode fails
         if (hp.json && !value_type.empty() && !row.value.empty()) {
            try {
               obj("value", abis.binary_to_variant(value_type, row.value,
                                                    abi_serializer::create_yield_function(abi_serializer_max_time),
                                                    shorten_abi_errors));
            } catch (...) {
               obj("value", fc::variant(row.value));
            }
         } else {
            obj("value", fc::variant(row.value));
         }

         if (hp.show_payer)
            obj("payer", row.payer.to_string());

         result.rows.emplace_back(std::move(obj));
      }

      result.more     = hp.more;
      result.next_key = std::move(hp.next_key);

      // --- Post-pass: C++-only wrapper behaviors ---
      // `all_rows` walked the whole scan; a resume cursor is meaningless on the way out.
      if (all_rows) {
         result.more = false;
         result.next_key.clear();
      }

      // `values_only` strips the `{key, value, payer?}` wrapper before `filter` runs so the predicate sees the same
      // shape the caller will consume.
      if (values_only) {
         for (auto& row : result.rows) {
            if (!row.is_object()) continue;
            const auto& row_obj = row.get_object();
            if (!row_obj.contains("value")) continue;
            // variant::operator=(const variant&) clears before reading -- copy into an independent variant first,
            // then move-assign.
            fc::variant value{row_obj["value"]};
            row = std::move(value);
         }
      }

      if (filter.has_value()) {
         const auto& predicate = *filter;
         std::erase_if(result.rows, [&](const fc::variant& row) {
            return !predicate(row);
         });
      }

      return result;
   };
   return {std::move(phase2), retained};
}

read_only::get_table_rows_stream_return_t
read_only::get_table_rows_stream( const read_only::get_table_rows_params& p, const fc::time_point& deadline ) const {
   SYS_ASSERT( !p.filter.has_value(), chain::contract_table_query_exception,
               "get_table_rows_stream does not support the 'filter' predicate; use get_table_rows() instead" );
   auto hp = collect_table_rows_phase1(p, deadline);
   const size_t retained = phase1_retained_size(hp);
   auto phase2 = [hp = std::move(hp),
                  abi_serializer_max_time = abi_serializer_max_time,
                  shorten_abi_errors      = shorten_abi_errors,
                  all_rows                = p.all_rows,
                  values_only             = p.values_only.value_or(false)]() mutable
      -> chain::t_or_exception<get_table_rows_stream_emit_fn> {
      // Build the abi_serializer on the http thread pool so the on-wire emit
      // closure doesn't pay the abi_def move-construction cost during emission.
      auto abis = std::make_shared<abi_serializer>();
      abis->set_abi(std::move(hp.abi), abi_serializer::create_yield_function(abi_serializer_max_time));
      auto value_type = abis->get_table_type(hp.tbl_name);

      const bool effective_more = !all_rows && hp.more;
      std::string effective_next_key = all_rows ? std::string{} : std::move(hp.next_key);

      return [hp                      = std::move(hp),
              abis                    = std::move(abis),
              value_type              = std::move(value_type),
              abi_serializer_max_time,
              shorten_abi_errors,
              values_only,
              effective_more,
              effective_next_key      = std::move(effective_next_key)]
             (fc::json_writer& w) mutable {
         auto emit_value = [&](const std::vector<char>& data) {
            if (hp.json && !value_type.empty() && !data.empty()) {
               // binary_to_json_stream writes tokens into `w` as it walks the ABI, so a
               // mid-decode throw (truncated value, ABI/type drift) leaves a half-written
               // fragment behind.  Rewind every byte written before falling back so the hex
               // string below lands at a clean value position instead of producing
               // structurally invalid JSON on the wire.
               const auto cp = w.checkpoint();
               try {
                  abis->binary_to_json_stream(value_type, data, w,
                                              abi_serializer::create_yield_function(abi_serializer_max_time),
                                              shorten_abi_errors);
                  return;
               } catch (...) {
                  w.rewind(cp);
               }
            }
            // Empty value or non-json mode: emit hex (matches the variant path's
            // fc::variant(vector<char>) -> to_hex on emit).
            w.value_hex(data.data(), data.size());
         };

         w.begin_object();
         w.key("rows");
         w.begin_array();
         for (auto& row : hp.rows) {
            if (values_only) {
               emit_value(row.value);
               continue;
            }
            w.begin_object();
            w.key("key");
            if (hp.json) {
               try {
                  FC_ASSERT(hp.key_shapes, "be_key_codec: key shape unresolved");
                  auto full_key = chain::be_key_codec::decode_key(
                     row.key.data(), row.key.size(), *hp.key_shapes);
                  fc::to_json_stream(strip_scope_fields(std::move(full_key), hp.scope_key_count), w);
               } catch (...) {
                  w.value_string(unnamed_key_to_hex(std::string_view(row.key.data(), row.key.size()),
                                                    hp.scope_prefix_size));
               }
            } else {
               w.value_hex(row.key.data(), row.key.size());
            }
            w.key("value");
            emit_value(row.value);
            if (hp.show_payer) {
               w.key("payer");
               w.value_string(row.payer.to_string());
            }
            w.end_object();
         }
         w.end_array();
         w.key("more");
         w.value_bool(effective_more);
         w.key("next_key");
         w.value_string(effective_next_key);
         w.end_object();
      };
   };
   return {std::move(phase2), retained};
}

read_only::get_table_by_scope_result read_only::get_table_by_scope( const read_only::get_table_by_scope_params& p,
                                                                    const fc::time_point& deadline )const {

   fc::time_point params_deadline = p.time_limit_ms ? std::min(fc::time_point::now().safe_add(fc::milliseconds(*p.time_limit_ms)), deadline) : deadline;

   read_only::get_table_by_scope_result result;

   // With scoped keys, table name is no longer in the key bytes — it's represented
   // by table_id (uint16_t) in the kv_object.  Keys are [scope:8B BE][pk:8B BE].
   // The by_code_key index sorts by (code, table_id, key).
   //
   // Pagination tokens are "table_name:scope_name".  We parse them into table_id + scope.
   // When p.table is set, we filter to a single table_id; otherwise iterate all table_ids.

   // Build reverse map from table_id → table name using the contract's ABI.
   // This is needed when iterating all tables (no p.table filter) so we can
   // return meaningful table names in the response.
   std::map<uint16_t, string> tid_to_name;
   if (!p.table) {
      try {
         const abi_def abi = sysio::chain_apis::get_abi(db, p.code);
         for (const auto& t : abi.tables) {
            uint16_t tid = t.table_id;
            if (!tid) {
               try {
                  tid = chain::compute_table_id(name(t.name).to_uint64_t());
               } catch (...) {
                  tid = chain::compute_string_table_id(t.name);
               }
            }
            tid_to_name[tid] = t.name;
         }
      } catch (...) {} // no ABI for this account
   }

   uint16_t lower_tid = 0;
   uint64_t lower_scope = 0;
   uint64_t upper_scope = std::numeric_limits<uint64_t>::max();

   // Parse lower_bound: supports "table:scope" (pagination token) or plain "scope"
   name lower_table_name;
   if (p.lower_bound.size()) {
      auto colon = p.lower_bound.find(':');
      if (colon != std::string::npos) {
         lower_table_name = name(convert_to_type<uint64_t>(p.lower_bound.substr(0, colon), "lower_bound table"));
         lower_tid = chain::compute_table_id(lower_table_name.to_uint64_t());
         lower_scope = convert_to_type<uint64_t>(p.lower_bound.substr(colon + 1), "lower_bound scope");
      } else {
         lower_scope = convert_to_type<uint64_t>(p.lower_bound, "lower_bound scope");
      }
   }

   uint16_t upper_tid = std::numeric_limits<uint16_t>::max();
   if (p.upper_bound.size()) {
      auto colon = p.upper_bound.find(':');
      if (colon != std::string::npos) {
         auto upper_table_name = name(convert_to_type<uint64_t>(p.upper_bound.substr(0, colon), "upper_bound table"));
         upper_tid = chain::compute_table_id(upper_table_name.to_uint64_t());
         upper_scope = convert_to_type<uint64_t>(p.upper_bound.substr(colon + 1), "upper_bound scope");
      } else {
         upper_scope = convert_to_type<uint64_t>(p.upper_bound, "upper_bound scope");
      }
   }

   if (upper_scope < lower_scope && lower_tid == 0)
      return result;

   uint32_t limit = p.limit;
   if (deadline != fc::time_point::maximum() && limit > max_return_items)
      limit = max_return_items;

   // When p.table is set, compute a single target table_id; otherwise iterate all.
   const uint16_t filter_tid = p.table ? chain::compute_table_id(p.table.to_uint64_t()) : uint16_t(0);

   // Build a seek key: [scope:8B BE][pk:8B zeros]
   auto make_seek_key = [](uint64_t scope) -> chain::kv_scoped_key_t {
      return chain::make_kv_scoped_key(scope, 0);
   };
   // Build a max seek key for reverse: [scope:8B BE][pk:8B 0xFF]
   auto make_seek_key_max = [](uint64_t scope) -> chain::kv_scoped_key_t {
      return chain::make_kv_scoped_key(scope, std::numeric_limits<uint64_t>::max());
   };

   auto cursor = db.kv().open_row_cursor();
   chain::kv_row row;
   bool on_row = false;

   // Check if the cursor is on a valid 16-byte scoped key for this code
   auto is_valid = [&]() -> bool {
      return on_row && row.code == p.code && row.key.size() == chain::kv_scoped_key_size;
   };

   // Extract scope from a 16-byte key (first 8 bytes)
   auto extract_scope = [](std::string_view kv) -> uint64_t {
      return chain::kv_decode_be64(kv.data());
   };

   // Resolve table_id to table name: use p.table when filtering, otherwise ABI reverse map
   // Resolve table_id to table name: use p.table when filtering, otherwise ABI reverse map
   auto table_name_for = [&](uint16_t tid) -> string {
      if (p.table) return p.table.to_string();
      auto it = tid_to_name.find(tid);
      return it != tid_to_name.end() ? it->second : string();
   };

   // As in get_table_rows, a page's bytes are bounded whatever the deadline: it ends with `more` after the row that
   // reaches max_return_bytes. Two row slots cover the row vector's growth.
   uint64_t bytes = 0;
   const auto add_row = [&](uint64_t scope_raw, uint16_t tid) {
      const auto& row =
         result.rows.emplace_back(get_table_by_scope_result_row{p.code, name(scope_raw), table_name_for(tid)});
      bytes += 2 * sizeof(get_table_by_scope_result_row) + row.table.size();
   };
   const auto page_full = [&] { return fc::time_point::now() >= params_deadline || bytes >= max_return_bytes; };

   bool reverse = p.reverse && *p.reverse;

   if (!reverse) {
      // Forward seek-skip iteration.
      // Determine starting table_id and scope.
      uint16_t cur_tid;
      uint64_t start_scope;
      if (p.table) {
         cur_tid = filter_tid;
         start_scope = lower_scope;
      } else {
         cur_tid = lower_tid;
         start_scope = lower_scope;
      }

      auto seek = make_seek_key(start_scope);
      on_row = cursor->seek_lower({p.code, cur_tid, seek.to_string_view()}, row);

      uint32_t count = 0;
      while (is_valid()) {
         uint16_t tid = row.table_id;

         // Table_id filter
         if (p.table) {
            if (tid != filter_tid) break;
         } else {
            // When iterating all table_ids, track current table_id
            cur_tid = tid;
         }

         uint64_t scope_raw = extract_scope(row.key);

         // Scope bounds
         if (scope_raw < lower_scope) {
            seek = make_seek_key(lower_scope);
            on_row = cursor->seek_lower({p.code, cur_tid, seek.to_string_view()}, row);
            continue;
         }
         if (scope_raw > upper_scope) {
            // Skip to next table_id
            if (p.table) break;
            if (cur_tid == std::numeric_limits<uint16_t>::max()) break;
            seek = make_seek_key(lower_scope);
            on_row = cursor->seek_lower({p.code, static_cast<uint16_t>(cur_tid + 1), seek.to_string_view()}, row);
            continue;
         }

         // Emit this (table_id, scope) pair, unless the page is full: a page holds at least one row, and ends at the
         // deadline or byte limit only here, where the next row is known to exist and be in range.
         if (count >= limit || (count > 0 && page_full())) {
            result.more = table_name_for(cur_tid) + ":" + name(scope_raw).to_string();
            break;
         }
         add_row(scope_raw, cur_tid);
         ++count;

         // Seek-skip to next scope: advance scope by 1, overflow to next table_id
         if (scope_raw < std::numeric_limits<uint64_t>::max()) {
            seek = make_seek_key(scope_raw + 1);
            on_row = cursor->seek_lower({p.code, cur_tid, seek.to_string_view()}, row);
         } else if (!p.table && cur_tid < std::numeric_limits<uint16_t>::max()) {
            seek = make_seek_key(lower_scope);
            on_row = cursor->seek_lower({p.code, static_cast<uint16_t>(cur_tid + 1), seek.to_string_view()}, row);
         } else {
            break;
         }
      }
   } else {
      // Reverse seek-skip iteration.
      uint16_t cur_tid;
      if (p.table) {
         cur_tid = filter_tid;
      } else {
         cur_tid = upper_tid;
      }

      auto seek = make_seek_key_max(upper_scope);
      on_row = cursor->seek_upper({p.code, cur_tid, seek.to_string_view()}, row);

      uint32_t count = 0;
      while (true) {
         on_row = cursor->prev(row);
         if (!is_valid()) break;

         uint16_t tid = row.table_id;

         // Table_id filter
         if (p.table) {
            if (tid != filter_tid) break;
         } else {
            cur_tid = tid;
         }

         uint64_t scope_raw = extract_scope(row.key);

         // Scope bounds
         if (scope_raw > upper_scope) {
            seek = make_seek_key_max(upper_scope);
            on_row = cursor->seek_upper({p.code, cur_tid, seek.to_string_view()}, row);
            continue;
         }
         if (scope_raw < lower_scope) {
            if (p.table) break;
            if (cur_tid == 0) break;
            seek = make_seek_key_max(upper_scope);
            on_row = cursor->seek_upper({p.code, static_cast<uint16_t>(cur_tid - 1), seek.to_string_view()}, row);
            continue;
         }

         // Emit this (table_id, scope) pair, unless the page is full: a page holds at least one row, and ends at the
         // deadline or byte limit only here, where the next row is known to exist and be in range.
         if (count >= limit || (count > 0 && page_full())) {
            result.more = table_name_for(cur_tid) + ":" + name(scope_raw).to_string();
            break;
         }
         add_row(scope_raw, cur_tid);
         ++count;

         // Seek-skip to previous scope
         if (scope_raw > 0) {
            seek = make_seek_key(scope_raw - 1);
         } else if (!p.table && cur_tid > 0) {
            seek = make_seek_key_max(upper_scope);
            on_row = cursor->seek_upper({p.code, static_cast<uint16_t>(cur_tid - 1), seek.to_string_view()}, row);
            continue;
         } else {
            break;
         }
         on_row = cursor->seek_upper({p.code, cur_tid, seek.to_string_view()}, row);
      }
   }

   return result;
}

vector<asset> read_only::get_currency_balance( const read_only::get_currency_balance_params& p, const fc::time_point& )const {
   const abi_def abi = sysio::chain_apis::get_abi( db, p.code );
   (void)get_table_type( abi, "accounts" );

   vector<asset> results;

   // KV storage: iterate [scope(account):8B BE][pk:8B BE] under table_id for "accounts"
   const uint16_t accounts_tid = chain::compute_table_id("accounts"_n.to_uint64_t());
   char scope_prefix[chain::kv_scope_prefix_size];
   chain::kv_encode_be64(scope_prefix, p.account.to_uint64_t());
   std::string_view scope_sv(scope_prefix, chain::kv_scope_prefix_size);

   auto row_cursor = db.kv().open_row_cursor();
   chain::kv_row row;
   for (bool more = row_cursor->seek_lower({p.code, accounts_tid, scope_sv}, row);
        more && row.code == p.code && row.table_id == accounts_tid; more = row_cursor->next(row)) {
      if (row.key.size() != chain::kv_scoped_key_size ||
          memcmp(row.key.data(), scope_prefix, chain::kv_scope_prefix_size) != 0) break;

      SYS_ASSERT(row.value.size() >= sizeof(asset), chain::asset_type_exception, "Invalid data on table");

      asset cursor;
      fc::datastream<const char*> ds(row.value.data(), row.value.size());
      fc::raw::unpack(ds, cursor);

      SYS_ASSERT(cursor.get_symbol().valid(), chain::asset_type_exception, "Invalid asset");

      if (!p.symbol || boost::iequals(cursor.symbol_name(), *p.symbol)) {
         results.emplace_back(cursor);
      }

      if (p.symbol && boost::iequals(cursor.symbol_name(), *p.symbol)) break;
   }

   return results;
}

fc::variant read_only::get_currency_stats( const read_only::get_currency_stats_params& p, const fc::time_point& )const {
   fc::mutable_variant_object results;

   const abi_def abi = sysio::chain_apis::get_abi( db, p.code );
   (void)get_table_type( abi, "stat" );

   uint64_t scope = ( sysio::chain::string_to_symbol( 0, boost::algorithm::to_upper_copy(p.symbol) ) >> 8 );

   walk_key_value_table(p.code, name(scope), "stat"_n, [&](const auto& obj){
      SYS_ASSERT( obj.value.size() >= sizeof(read_only::get_currency_stats_result), chain::asset_type_exception, "Invalid data on table");

      fc::datastream<const char *> ds(obj.value.data(), obj.value.size());
      read_only::get_currency_stats_result result;

      fc::raw::unpack(ds, result.supply);
      fc::raw::unpack(ds, result.max_supply);
      fc::raw::unpack(ds, result.issuer);

      results[result.supply.symbol_name()] = result;
      return true;
   });

   return results;
}

read_only::get_finalizer_info_result read_only::get_finalizer_info( const read_only::get_finalizer_info_params& p, const fc::time_point& ) const {
   read_only::get_finalizer_info_result result;

   // Finalizer keys present in active_finalizer_policy and pending_finalizer_policy.
   // Use std::set for eliminating duplications.
   std::set<fc::crypto::bls::public_key> finalizer_keys;

   // Populate a particular finalizer policy
   auto add_policy_to_result = [&](const finalizer_policy_ptr& from_policy,
                                   fc::nullable<chain::finalizer_policy>& to_policy) {
      if (from_policy) {
         to_policy = *from_policy;
         for (const auto& f: from_policy->finalizers) {
            finalizer_keys.insert(f.public_key);
         }
      }
   };

   // Populate active_finalizer_policy and pending_finalizer_policy
   add_policy_to_result(db.head_active_finalizer_policy(), result.active_finalizer_policy);
   add_policy_to_result(db.head_pending_finalizer_policy(), result.pending_finalizer_policy);

   // Populate last_tracked_votes
   if (last_tracked_votes) {
      for (const auto& k: finalizer_keys) {
         if (const auto& v = last_tracked_votes->get_last_vote_info(k)) {
            result.last_tracked_votes.emplace_back(*v);
         }
      }
   }

   // Sort last_tracked_votes by description
   std::sort( result.last_tracked_votes.begin(), result.last_tracked_votes.end(), []( const tracked_votes::vote_info& lhs, const tracked_votes::vote_info& rhs ) {
      return lhs.description < rhs.description;
   });

   return result;
}

read_only::get_producers_result
read_only::get_producers( const read_only::get_producers_params& params, const fc::time_point& deadline ) const {
   read_only::get_producers_result result;
   result.rows.reserve(db.active_producers().producers.size());

   for (const auto& p : db.active_producers().producers) {
      auto row = fc::mutable_variant_object()
         ("owner", p.producer_name)
         ("producer_authority", p.authority);

      // detect a legacy key and maintain API compatibility for those entries
      if (std::holds_alternative<block_signing_authority_v0>(p.authority)) {
         const auto& auth = std::get<block_signing_authority_v0>(p.authority);
         if (auth.keys.size() == 1 && auth.keys.back().weight == auth.threshold) {
            row("producer_key", auth.keys.back().key);
         }
      }

      result.rows.emplace_back(std::move(row));
   }

   return result;
}

read_only::get_producer_schedule_result read_only::get_producer_schedule( const read_only::get_producer_schedule_params& p, const fc::time_point& ) const {
   read_only::get_producer_schedule_result result;
   to_variant(db.active_producers(), result.active);
   if (const auto* pending = db.pending_producers())
      to_variant(*pending, result.pending);
   return result;
}

namespace {

/**
 * Reads a `block_num_or_id` request string as a decimal block number.
 *
 * @return the block number, or std::nullopt when the string is not an unsigned decimal integer and so can only be a
 *         block id
 * @throws chain::unknown_block_exception when the integer exceeds uint32_t: no such block number
 */
std::optional<uint32_t> parse_block_num(std::string_view block_num_or_id) {
   uint64_t block_num = 0;
   try {
      block_num = fc::to_uint64(block_num_or_id);
   } catch( const fc::exception& ) {
      return std::nullopt;
   }
   SYS_ASSERT( block_num <= std::numeric_limits<uint32_t>::max(), chain::unknown_block_exception,
               "Could not find block: {}", block_num_or_id );
   return static_cast<uint32_t>(block_num);
}

} // anonymous namespace

chain::signed_block_ptr read_only::get_raw_block(const read_only::get_raw_block_params& params, const fc::time_point&) const {
   signed_block_ptr block;

   SYS_ASSERT( !params.block_num_or_id.empty() && params.block_num_or_id.size() <= 64,
               chain::block_id_type_exception,
               "Invalid Block number or ID, must be greater than 0 and less than 65 characters"
   );

   const std::optional<uint32_t> block_num = parse_block_num(params.block_num_or_id);

   if( block_num ) {
      block = db.fetch_block_by_number( *block_num );
   } else {
      try {
         block = db.fetch_block_by_id( fc::variant(params.block_num_or_id).as<block_id_type>() );
      } SYS_RETHROW_EXCEPTIONS(chain::block_id_type_exception, "Invalid block ID: {}", params.block_num_or_id)
   }

   SYS_ASSERT( block, unknown_block_exception, "Could not find block: {}", params.block_num_or_id);

   return block;
}

void read_only::get_block_stream_async(get_block_params params,
                                        chain::next_function<get_block_stream_emit_fn> next) const {
   try {
      // Phase 0 (http thread pool):  block fetch.  get_raw_block is thread-safe per
      // controller.  The deadline argument is unused by the current get_raw_block
      // body; pass time_point::maximum so it's a no-op.
      chain::signed_block_ptr block = get_raw_block(params, fc::time_point::maximum());

      // The block waits on the read-only queue: charged from here, the charge moves into the deferred call.
      std::shared_ptr<void> queued_charge =
         reserve_queued_bytes ? reserve_queued_bytes(block_retained_size(*block)) : nullptr;

      // Hop 1:  post the ABI capture onto the read-only queue.  Phase 2 (emit_fn build)
      // returns to the http pool via the deferred alternative of next_function_variant.
      app().executor().post(appbase::priority::medium_low,
                            appbase::exec_queue::read_only,
         [this, block = std::move(block), queued_charge = std::move(queued_charge), next = std::move(next)]() mutable {
            try {
               next(prepare_block_stream(std::move(block), std::move(queued_charge)));
            } CATCH_AND_CALL(next);
         });
   } CATCH_AND_CALL(next);
}

chain::deferred_call<read_only::get_block_stream_emit_fn>
read_only::prepare_block_stream(chain::signed_block_ptr block, std::shared_ptr<void> block_charge) const {
   captured_abis abis = captured_abis::capture(db, *block);
   // The deferred call holds the block and the ABI copies alive while it waits on the http pool queue;
   // report what `block_charge` does not already cover so the transport can charge it.
   const size_t retained = (block_charge ? 0 : block_retained_size(*block)) + abis.abi_bytes();
   return {[this, block = std::move(block), abis = std::move(abis), block_charge = std::move(block_charge)]() mutable
              -> chain::t_or_exception<get_block_stream_emit_fn> {
              // Serializers are looked up while the block is emitted, so the decode budget counts from there.
              return get_block_stream_emit_fn{
                 [this, block = std::move(block), abis = std::move(abis),
                  block_charge = std::move(block_charge)](fc::json_writer& w) {
                    convert_block_stream(block, abis, w);
                 }};
           },
           retained};
}

read_only::get_block_header_result read_only::get_block_header(const read_only::get_block_header_params& params, const fc::time_point& deadline) const{
   SYS_ASSERT( !params.block_num_or_id.empty() && params.block_num_or_id.size() <= 64,
               chain::block_id_type_exception,
               "Invalid Block number or ID, must be greater than 0 and less than 65 characters"
   );

   const std::optional<uint32_t> block_num = parse_block_num(params.block_num_or_id);

   if (!params.include_extensions) {
      std::optional<signed_block_header> header;

      if( block_num ) {
         header = db.fetch_block_header_by_number( *block_num );
      } else {
         try {
            header = db.fetch_block_header_by_id( fc::variant(params.block_num_or_id).as<block_id_type>() );
         } SYS_RETHROW_EXCEPTIONS(chain::block_id_type_exception, "Invalid block ID: {}", params.block_num_or_id)
      }
      SYS_ASSERT( header, unknown_block_exception, "Could not find block header: {}", params.block_num_or_id);
      return { header->calculate_id(), std::move(*header), {}};
   } else {
      signed_block_ptr block;
      if( block_num ) {
         block = db.fetch_block_by_number( *block_num );
      } else {
         try {
            block = db.fetch_block_by_id( fc::variant(params.block_num_or_id).as<block_id_type>() );
         } SYS_RETHROW_EXCEPTIONS(chain::block_id_type_exception, "Invalid block ID: {}", params.block_num_or_id)
      }
      SYS_ASSERT( block, unknown_block_exception, "Could not find block header: {}", params.block_num_or_id);
      return { block->calculate_id(), static_cast<const signed_block_header&>(*block), block->block_extensions };
   }
}

fc::variant read_only::convert_block( const chain::signed_block_ptr& block, const captured_abis& abis ) const {
   const fc::time_point     deadline = fc::time_point::now().safe_add(abi_serializer_max_time);
   captured_abi_serializers serializers(abi_serializer_max_time, deadline);
   fc::variant              pretty_output;
   abi_serializer::to_variant( *block, pretty_output, serializers.resolver_for(abis), abi_serializer_max_time,
                               deadline );

   const auto block_id = block->calculate_id();
   uint32_t ref_block_prefix = block_id._hash[1];

   return fc::mutable_variant_object( std::move(pretty_output.get_object()) )
         ( "id", block_id )
         ( "block_num", block->block_num() )
         ( "ref_block_prefix", ref_block_prefix );
}

void read_only::convert_block_stream( const chain::signed_block_ptr& block, const captured_abis& abis,
                                      fc::json_writer& w ) const {
   const fc::time_point     deadline = fc::time_point::now().safe_add(abi_serializer_max_time);
   captured_abi_serializers serializers(abi_serializer_max_time, deadline);
   const auto               resolver = serializers.resolver_for(abis);
   chain::impl::stream_sink sink(w);
   chain::impl::abi_traverse_context ctx(abi_serializer::create_depth_yield_function(), abi_serializer_max_time);
   ctx.set_action_data_deadline(deadline);

   const auto block_id          = block->calculate_id();
   const uint32_t ref_block_pfx = block_id._hash[1];

   sink.begin_object();
   chain::impl::abi_to_variant::emit_signed_block_body(sink, *block, resolver, ctx);
   sink.key("id");
   sink.emit<chain::block_id_type>(block_id);
   sink.key("block_num");
   sink.value_uint64(block->block_num());
   sink.key("ref_block_prefix");
   sink.value_uint64(ref_block_pfx);
   sink.end_object();
}

read_only::get_block_info_results read_only::get_block_info(const get_block_info_params& params,
                                                            const fc::time_point&) const {
   // Only the header is read unless the transactions are asked for, which needs the whole block. A block that does
   // not exist reads as empty; a read or decode error propagates rather than reporting an unknown block.
   std::optional<signed_block_header> header_only;
   signed_block_ptr block;
   if (params.include_transactions)
      block = db.fetch_block_by_number( params.block_num );
   else
      header_only = db.fetch_block_header_by_number( params.block_num );
   const signed_block_header* header = block ? block.get() : header_only ? &*header_only : nullptr;

   SYS_ASSERT( header, unknown_block_exception, "Could not find block: {}", params.block_num);

   const auto id = header->calculate_id();
   const uint32_t ref_block_prefix = id._hash[1];

   get_block_info_results info{
      .block_num           = header->block_num(),
      .ref_block_num       = static_cast<uint16_t>(header->block_num()),
      .id                  = id,
      .timestamp           = header->timestamp,
      .producer            = header->producer,
      .previous            = header->previous,
      .transaction_mroot   = header->transaction_mroot,
      .finality_mroot      = header->finality_mroot,
      .qc_claim            = header->qc_claim,
      .producer_signatures = header->producer_signatures,
      .ref_block_prefix    = ref_block_prefix,
   };

   if (block) {
      // Unpacking the block already computed each transaction's id, so listing them costs only response size.
      std::vector<transaction_id_type> transaction_ids;
      transaction_ids.reserve(block->transactions.size());
      uint64_t action_count = 0;
      for (const auto& receipt : block->transactions) {
         transaction_ids.push_back(receipt.trx.id());
         action_count += receipt.trx.get_transaction().actions.size();
      }
      info.transaction_ids = std::move(transaction_ids);
      info.action_count    = action_count;
   }
   return info;
}

fc::variant read_only::get_block_header_state(const get_block_header_state_params& params, const fc::time_point&) const {
   signed_block_ptr sbp;
   const std::optional<uint32_t> block_num = parse_block_num(params.block_num_or_id);

   if( block_num ) {
      sbp = db.fetch_block_by_number(*block_num);
   } else {
      try {
         sbp = db.fetch_block_by_id(block_id_type(params.block_num_or_id));
      } SYS_RETHROW_EXCEPTIONS(chain::block_id_type_exception, "Invalid block ID: {}", params.block_num_or_id)
   }

   SYS_ASSERT( sbp, unknown_block_exception, "Could not find block: {}", params.block_num_or_id );

   fc::mutable_variant_object result;
   result
      ("block_num", sbp->block_num())
      ("id", sbp->calculate_id())
      ("header", static_cast<const signed_block_header&>(*sbp))
   ;
   return result;
}

namespace {

/**
 * Packs the transaction `request` into `ptrx` with the ABIs `db` holds now. Building serializers and converting
 * action data end by `deadline`, and each action's conversion within `max_action_time`. Running out of either throws
 * packed_transaction_type_exception rather than a deadline exception, since the transaction was not submitted.
 */
void pack_transaction_request(const controller& db, const fc::variant& request, packed_transaction& ptrx,
                              const fc::microseconds& max_action_time, const fc::time_point& deadline) {
   auto resolver = caching_resolver(make_resolver(db, max_action_time, throw_on_yield::yes, deadline));
   try {
      abi_serializer::from_variant(request, ptrx, resolver, abi_serializer::create_yield_function(deadline),
                                   max_action_time);
   } catch (const chain::abi_serialization_deadline_exception& e) {
      chain::packed_transaction_type_exception not_packed(
         FC_LOG_MESSAGE(warn, "Transaction not submitted: its action data was not converted within the time limit"));
      for (const fc::log_message& log : e.get_log())
         not_packed.append_log(log);
      throw not_packed;
   } SYS_RETHROW_EXCEPTIONS(chain::packed_transaction_type_exception, "Invalid packed transaction")
}

/**
 * push_transaction's `processed` output for `trace`: its action traces nested under the action that caused them,
 * action data decoded with `serializers` for the ABIs `abis` captured, each action within `max_action_time` and all
 * of them by `action_data_deadline`. The plain trace when that fails for any reason.
 */
fc::variant push_transaction_output(const transaction_trace_ptr& trace, const captured_abis& abis,
                                    captured_abi_serializers& serializers, const fc::microseconds& max_action_time,
                                    const fc::time_point& action_data_deadline) {
   fc::variant output;
   try {
      abi_serializer::to_variant(*trace, output, serializers.resolver_for(abis), max_action_time,
                                 action_data_deadline);

      // Create map of (closest_unnotified_ancestor_action_ordinal, global_sequence) with action trace
      std::map< std::pair<uint32_t, uint64_t>, fc::mutable_variant_object > act_traces_map;
      for( const auto& act_trace : output["action_traces"].get_array() ) {
         if (act_trace["receipt"].is_null() && act_trace["except"].is_null()) continue;
         auto closest_unnotified_ancestor_action_ordinal =
               act_trace["closest_unnotified_ancestor_action_ordinal"].as<fc::unsigned_int>().value;
         auto global_sequence = act_trace["receipt"].is_null() ?
                                    std::numeric_limits<uint64_t>::max() :
                                    act_trace["receipt"]["global_sequence"].as<uint64_t>();
         act_traces_map.emplace( std::make_pair( closest_unnotified_ancestor_action_ordinal,
                                                 global_sequence ),
                                 act_trace.get_object() );
      }

      std::function<fc::variants(uint32_t)> convert_act_trace_to_tree_struct =
      [&](uint32_t closest_unnotified_ancestor_action_ordinal) {
         fc::variants restructured_act_traces;
         auto it = act_traces_map.lower_bound(
                     std::make_pair( closest_unnotified_ancestor_action_ordinal, 0)
         );
         for( ;
            it != act_traces_map.end() && it->first.first == closest_unnotified_ancestor_action_ordinal; ++it )
         {
            auto& act_trace_mvo = it->second;

            auto action_ordinal = act_trace_mvo["action_ordinal"].as<fc::unsigned_int>().value;
            act_trace_mvo["inline_traces"] = convert_act_trace_to_tree_struct(action_ordinal);
            if (act_trace_mvo["receipt"].is_null()) {
               act_trace_mvo["receipt"] = fc::mutable_variant_object()
                  ("abi_sequence", 0)
                  ("act_digest", digest_type::hash(trace->action_traces[action_ordinal-1].act))
                  ("auth_sequence", flat_map<account_name,uint64_t>())
                  ("code_sequence", 0)
                  ("global_sequence", 0)
                  ("receiver", act_trace_mvo["receiver"])
                  ("recv_sequence", 0);
            }
            restructured_act_traces.push_back( std::move(act_trace_mvo) );
         }
         return restructured_act_traces;
      };

      fc::mutable_variant_object output_mvo(std::move(output.get_object()));
      output_mvo["action_traces"] = convert_act_trace_to_tree_struct(0);

      output = std::move(output_mvo);
   } catch (...) {
      // The transaction was processed, so its trace is reported whatever decoding it ran into.
      output = *trace;
   }
   return output;
}

} // anonymous namespace

void read_write::push_transaction_trace(const push_transaction_params& params, next_function<pushed_trace> next) {
   try {
      auto ptrx = std::make_shared<packed_transaction>();
      pack_transaction_request(db, params, *ptrx, abi_serializer_max_time,
                               fc::time_point::now().safe_add(http_max_response_time));
      ptrx->decompress();

      // Looked up on each call, so that the method is always the current application's.
      incoming::methods::transaction_async::method_type& on_incoming =
         app().get_method<incoming::methods::transaction_async>();
      on_incoming(ptrx, true, transaction_metadata::trx_type::input, false,
            [&db = db, next](const next_function_variant<transaction_trace_ptr>& result) -> void {
         if (std::holds_alternative<fc::exception_ptr>(result)) {
            next(std::get<fc::exception_ptr>(result));
         } else {
            try {
               const transaction_trace_ptr& trace = std::get<transaction_trace_ptr>(result);
               // The ABIs are copied now, on the main thread: the next transaction may change them.
               next(pushed_trace{trace, captured_abis::capture(db, *trace)});
            } CATCH_AND_CALL(next);
         }
      });
   } catch ( boost::interprocess::bad_alloc& ) {
      handle_db_exhaustion();
   } catch ( const std::bad_alloc& ) {
      handle_bad_alloc();
   } CATCH_AND_CALL(next);
}

void read_write::push_transaction(const read_write::push_transaction_params& params,
                                  next_function<read_write::push_transaction_results> next) {
   push_transaction_trace(params, [next, max_time = abi_serializer_max_time](
                                     next_function_variant<pushed_trace>&& result) {
      if (auto* error = std::get_if<fc::exception_ptr>(&result)) {
         next(std::move(*error));
         return;
      }
      using return_type = t_or_exception<push_transaction_results>;
      pushed_trace pushed = std::get<pushed_trace>(std::move(result));
      // The deferred call holds the trace and the ABI copies alive while it waits on the http pool queue.
      const size_t retained = trace_retained_size(*pushed.trace) + pushed.abis.abi_bytes();
      // The function passed to next() runs on the http thread pool. max_time bounds each action's decode and, from
      // there, building serializers for the trace's ABIs and decoding its action data together.
      next(chain::deferred_call<push_transaction_results>{
         [pushed = std::move(pushed), max_time]() -> return_type {
            try {
               const fc::time_point     deadline = fc::time_point::now().safe_add(max_time);
               captured_abi_serializers serializers(max_time, deadline);
               return return_type(push_transaction_results{
                  pushed.trace->id,
                  push_transaction_output(pushed.trace, pushed.abis, serializers, max_time, deadline)});
            } CATCH_AND_RETURN(return_type);
         },
         retained});
   });
}

void read_write::push_remaining(size_t index, std::shared_ptr<const push_transactions_params> params,
                                std::shared_ptr<std::vector<pushed_trace_or_error>> pushed,
                                next_function<push_transactions_results> next) {
   push_transaction_trace(params->at(index),
                          [this, index, params, pushed, next](next_function_variant<pushed_trace>&& result) {
      if (auto* error = std::get_if<fc::exception_ptr>(&result))
         pushed->emplace_back(std::move(*error));
      else
         pushed->emplace_back(std::get<pushed_trace>(std::move(result)));

      if (index + 1 < params->size()) {
         push_remaining(index + 1, params, pushed, next);
         return;
      }

      using return_type = t_or_exception<push_transactions_results>;
      // The deferred call holds every trace and its ABI copies alive while it waits on the http pool queue.
      size_t retained = 0;
      for (const pushed_trace_or_error& outcome : *pushed) {
         if (const auto* trace = std::get_if<pushed_trace>(&outcome))
            retained += trace_retained_size(*trace->trace) + trace->abis.abi_bytes();
      }
      // The function passed to next() runs on the http thread pool. max_time bounds each action's decode and, from
      // there, building serializers for the ABIs of all the traces and decoding their action data together.
      next(chain::deferred_call<push_transactions_results>{[pushed, max_time = abi_serializer_max_time]() -> return_type {
         try {
            const fc::time_point     deadline = fc::time_point::now().safe_add(max_time);
            captured_abi_serializers serializers(max_time, deadline);
            push_transactions_results results;
            results.reserve(pushed->size());
            const auto add_error = [&results](const fc::exception_ptr& e) {
               results.emplace_back(push_transaction_results{
                  transaction_id_type(), fc::mutable_variant_object("error", e->to_detail_string())});
            };
            for (const pushed_trace_or_error& outcome : *pushed) {
               if (const auto* error = std::get_if<fc::exception_ptr>(&outcome)) {
                  add_error(*error);
                  continue;
               }
               try {
                  const pushed_trace& trace = std::get<pushed_trace>(outcome);
                  results.emplace_back(push_transaction_results{
                     trace.trace->id,
                     push_transaction_output(trace.trace, trace.abis, serializers, max_time, deadline)});
               } CATCH_AND_CALL(add_error);
            }
            return return_type(std::move(results));
         } CATCH_AND_RETURN(return_type);
      }, retained});
   });
}

void read_write::push_transactions(const read_write::push_transactions_params& params, next_function<read_write::push_transactions_results> next) {
   try {
      SYS_ASSERT( params.size() <= 1000, too_many_tx_at_once, "Attempt to push too many transactions at once" );
      auto params_copy = std::make_shared<const push_transactions_params>(params.begin(), params.end());
      auto pushed = std::make_shared<std::vector<pushed_trace_or_error>>();
      pushed->reserve(params.size());

      push_remaining(0, std::move(params_copy), std::move(pushed), next);
   } catch ( boost::interprocess::bad_alloc& ) {
      handle_db_exhaustion();
   } catch ( const std::bad_alloc& ) {
      handle_bad_alloc();
   } CATCH_AND_CALL(next);
}

// called from read-exclusive thread for read-only
template<class API, class Result>
void api_base::send_transaction_gen(API &api, send_transaction_params_t params, next_function<Result> next) {
   try {
      auto ptrx = std::make_shared<packed_transaction>();
      pack_transaction_request(api.db, params.transaction, *ptrx, api.abi_serializer_max_time,
                               fc::time_point::now().safe_add(api.http_max_response_time));
      ptrx->decompress();

      bool retry = false;
      std::optional<uint16_t> retry_num_blocks;

      if constexpr (std::is_same_v<API, read_write>) {
         retry = params.retry_trx;
         retry_num_blocks = params.retry_trx_num_blocks;

         SYS_ASSERT( !retry || api.trx_retry.has_value(), unsupported_feature, "Transaction retry not enabled on node. transaction-retry-max-storage-size-gb is 0" );
         SYS_ASSERT( !retry || (ptrx->expiration() <= api.trx_retry->get_max_expiration_time()), tx_exp_too_far_exception,
                     "retry transaction expiration {} larger than allowed {}",
                     ptrx->expiration(), api.trx_retry->get_max_expiration_time() );
      }

      // Looked up on each call, so that the method is always the current application's.
      incoming::methods::transaction_async::method_type& on_incoming =
         app().get_method<incoming::methods::transaction_async>();
      on_incoming(ptrx, true, params.trx_type, params.return_failure_trace,
            [&api, ptrx, next, retry, retry_num_blocks](const next_function_variant<transaction_trace_ptr>& result) -> void {
            if( std::holds_alternative<fc::exception_ptr>( result ) ) {
               next( std::get<fc::exception_ptr>( result ) );
            } else {
               try {
                  auto trx_trace_ptr = std::get<transaction_trace_ptr>( result );
                  bool retried = false;
                  if constexpr (std::is_same_v<API, read_write>) {
                     if( retry && api.trx_retry.has_value() && !trx_trace_ptr->except) {
                        // will be ack'ed via next later
                        api.trx_retry->track_transaction( ptrx, retry_num_blocks,
                             [ptrx, next](const next_function_variant<std::unique_ptr<chain_apis::streamed_processed_trace>>& result ) {
                                if( std::holds_alternative<fc::exception_ptr>( result ) ) {
                                   next( std::get<fc::exception_ptr>( result ) );
                                } else {
                                   auto& processed = *std::get<std::unique_ptr<chain_apis::streamed_processed_trace>>( result );
                                   next( Result{ptrx->id(), std::move( processed )} );
                                }
                             } );
                        retried = true;
                     }
                  }
                  else {
                     (void)retry; // ref variable to avoid compilation warning
                     (void)retry_num_blocks; // ref variable to avoid compilation warning
                  }
                  if (!retried) {
                     // We are still on the thread that ran the transaction, so only the ABIs are copied here. The
                     // deferred call passed to `next()` below runs on the http thread pool and builds the
                     // streamed_processed_trace, which defers serializer builds + JSON emission to response-emit time.
                     using return_type = t_or_exception<Result>;
                     captured_abis abis = captured_abis::capture(api.db, *trx_trace_ptr);
                     // The deferred call holds the trace and the ABI copies alive while it waits on the http pool
                     // queue; report that so the transport can charge it.
                     const size_t retained = trace_retained_size(*trx_trace_ptr) + abis.abi_bytes();
                     next(chain::deferred_call<Result>{
                        [&api,
                         trx_trace_ptr,
                         abis = std::move(abis)]() mutable {
                           try {
                              const transaction_id_type& id = trx_trace_ptr->id;
                              return return_type(Result{id,
                                 chain_apis::streamed_processed_trace{ std::move(trx_trace_ptr),
                                                                        std::move(abis),
                                                                        api.abi_serializer_max_time }});
                           } CATCH_AND_RETURN(return_type);
                        },
                        retained});
                  }
               } CATCH_AND_CALL( next );
            }
         });
   } catch ( boost::interprocess::bad_alloc& ) {
      handle_db_exhaustion();
   } catch ( const std::bad_alloc& ) {
      handle_bad_alloc();
   } CATCH_AND_CALL(next);
}

void read_write::send_transaction(read_write::send_transaction_params params, next_function<read_write::send_transaction_results> next) {
   send_transaction_params_t gen_params { .return_failure_trace = false,
                                          .retry_trx            = false,
                                          .retry_trx_num_blocks = std::nullopt,
                                          .trx_type             = transaction_metadata::trx_type::input,
                                          .transaction          = std::move(params) };
   return send_transaction_gen(*this, std::move(gen_params), std::move(next));
}

void read_write::send_transaction2(read_write::send_transaction2_params params, next_function<read_write::send_transaction_results> next) {
   send_transaction_params_t gen_params  { .return_failure_trace = params.return_failure_trace,
                                           .retry_trx            = params.retry_trx,
                                           .retry_trx_num_blocks = std::move(params.retry_trx_num_blocks),
                                           .trx_type             = transaction_metadata::trx_type::input,
                                           .transaction          = std::move(params.transaction) };
   return send_transaction_gen(*this, std::move(gen_params), std::move(next));
}

read_only::get_abi_results read_only::get_abi( const get_abi_params& params, const fc::time_point& )const {
   try {
      get_abi_results result;
      result.account_name = params.account_name;
      const auto* accnt = db.find_account(params.account_name);
      SYS_ASSERT(accnt != nullptr, account_query_exception, "Account {} not found", params.account_name);

      if (const auto* accnt_metadata = db.find_account_metadata(params.account_name); accnt_metadata != nullptr) {
         if (abi_def abi; abi_serializer::to_abi(accnt_metadata->abi, abi)) {
            result.abi = std::move(abi);
         }
      }

      return result;
   } SYS_RETHROW_EXCEPTIONS(chain::account_query_exception, "unable to retrieve account abi")
}

read_only::get_code_results read_only::get_code( const get_code_params& params, const fc::time_point& )const {
   try {
   SYS_ASSERT( params.code_as_wasm, unsupported_feature, "Returning WAST from get_code is no longer supported" );
   get_code_results result;
   result.account_name = params.account_name;
   const auto* accnt_obj          = db.find_account( params.account_name );
   SYS_ASSERT(accnt_obj != nullptr, account_query_exception, "Account {} not found", params.account_name);
   const auto* accnt_metadata_obj = db.find_account_metadata( params.account_name );

   if (accnt_metadata_obj != nullptr) {
      if (accnt_metadata_obj->code_hash != digest_type()) {
         const auto& d        = db.db();
         const auto& code_obj = d.get<code_object, by_code_hash>(accnt_metadata_obj->code_hash);
         result.wasm          = string(code_obj.code.begin(), code_obj.code.end());
         result.code_hash     = code_obj.code_hash;
      }
      if (abi_def abi; abi_serializer::to_abi(accnt_metadata_obj->abi, abi)) {
         result.abi = std::move(abi);
      }
   }

   return result;
   } SYS_RETHROW_EXCEPTIONS(chain::account_query_exception, "unable to retrieve account code")
}

read_only::get_code_hash_results read_only::get_code_hash( const get_code_hash_params& params, const fc::time_point& )const {
   try {
      get_code_hash_results result;
      result.account_name   = params.account_name;
      const auto* accnt_obj = db.find_account(params.account_name);
      SYS_ASSERT(accnt_obj != nullptr, account_query_exception, "Account {} not found", params.account_name);
      const auto* accnt_metadata_obj = db.find_account_metadata(params.account_name);

      if (accnt_metadata_obj != nullptr && accnt_metadata_obj->code_hash != digest_type())
         result.code_hash = accnt_metadata_obj->code_hash;

      return result;
   } SYS_RETHROW_EXCEPTIONS(chain::account_query_exception, "unable to retrieve account code hash")
}

read_only::get_raw_code_and_abi_results read_only::get_raw_code_and_abi( const get_raw_code_and_abi_params& params, const fc::time_point& )const {
   try {
      get_raw_code_and_abi_results result;

      result.account_name   = params.account_name;
      const auto* accnt_obj = db.find_account(params.account_name);
      SYS_ASSERT(accnt_obj != nullptr, account_query_exception, "Account {} not found", params.account_name);
      const auto* accnt_metadata_obj = db.find_account_metadata(params.account_name);

      if (accnt_metadata_obj != nullptr) {
         if (accnt_metadata_obj->code_hash != digest_type()) {
            const auto& d        = db.db();
            const auto& code_obj = d.get<code_object, by_code_hash>(accnt_metadata_obj->code_hash);
            result.wasm          = blob{{code_obj.code.begin(), code_obj.code.end()}};
         }
         result.abi = blob{{accnt_metadata_obj->abi.begin(), accnt_metadata_obj->abi.end()}};
      }

      return result;
   } SYS_RETHROW_EXCEPTIONS(chain::account_query_exception, "unable to retrieve account code/abi")
}

read_only::get_raw_abi_results read_only::get_raw_abi( const get_raw_abi_params& params, const fc::time_point& )const {
   try {
      get_raw_abi_results result;
      result.account_name = params.account_name;

      const auto* accnt_obj = db.find_account(params.account_name);
      SYS_ASSERT(accnt_obj != nullptr, account_query_exception, "Account {} not found", params.account_name);
      const auto* accnt_metadata_obj = db.find_account_metadata(params.account_name);

      if (accnt_metadata_obj != nullptr) {
         result.abi_hash = fc::sha256::hash( accnt_metadata_obj->abi.data(), accnt_metadata_obj->abi.size() );
         if (accnt_metadata_obj->code_hash != digest_type())
            result.code_hash = accnt_metadata_obj->code_hash;
         if (!params.abi_hash || *params.abi_hash != result.abi_hash)
            result.abi = blob{{accnt_metadata_obj->abi.begin(), accnt_metadata_obj->abi.end()}};
      }

      return result;
   } SYS_RETHROW_EXCEPTIONS(chain::account_query_exception, "unable to retrieve account abi")
}

namespace {

/// Field names of `get_account`'s `total_resources`.
namespace total_resources_field {
const std::string owner = "owner";
const std::string net_weight = "net_weight";
const std::string cpu_weight = "cpu_weight";
const std::string ram_bytes = "ram_bytes";
} // namespace total_resources_field

/// A chain resource weight as an asset amount: an unlimited (negative) weight is 0, and the rest is capped at the
/// asset range.
int64_t resource_weight_amount(int64_t weight) {
   constexpr int64_t no_weight = 0;
   return std::clamp(weight, no_weight, asset::max_amount);
}

/**
 * An account's chain resource limits as `get_account`'s `total_resources`.
 *
 * The weights are in the chain's core symbol, the unit `sysio.roa` grants them in.
 *
 * @return `owner`, `net_weight` and `cpu_weight` as assets, and `ram_bytes`; null when the RAM limit is unlimited
 */
fc::variant total_resources_of(const read_only::get_account_results& account) {
   if (account.ram_quota < 0)
      return {};
   const symbol core_symbol;
   const asset net_weight(resource_weight_amount(account.net_weight), core_symbol);
   const asset cpu_weight(resource_weight_amount(account.cpu_weight), core_symbol);
   fc::mutable_variant_object resources;
   resources(total_resources_field::owner, account.account_name);
   resources(total_resources_field::net_weight, net_weight);
   resources(total_resources_field::cpu_weight, cpu_weight);
   resources(total_resources_field::ram_bytes, static_cast<uint64_t>(account.ram_quota));
   return fc::variant(std::move(resources));
}

} // anonymous namespace

read_only::get_account_return_t read_only::get_account( const get_account_params& params, const fc::time_point& ) const {
   try {
   get_account_results result;
   result.account_name = params.account_name;

   const auto& d = db.db();
   const auto& rm = db.get_resource_limits_manager();

   result.head_block_num  = db.head().block_num();
   result.head_block_time = db.head().block_time();

   const auto* accnt_obj = db.find_account(params.account_name);
   SYS_ASSERT(accnt_obj != nullptr, account_query_exception, "Account {} not found", params.account_name);
   const auto* accnt_metadata_obj = db.find_account_metadata(params.account_name);

   result.privileged       = accnt_metadata_obj != nullptr && accnt_metadata_obj->is_privileged();
   result.retired          =
      db.get_authorization_manager().find_permission({result.account_name, config::owner_name}) == nullptr;
   result.last_code_update = accnt_metadata_obj != nullptr ? accnt_metadata_obj->last_code_update : fc::time_point{};

   // A retired account whose resources were released has no limits or usage, which read as zero.
   if( rm.has_account_resources( result.account_name ) ) {
      rm.get_account_limits(result.account_name, result.ram_quota, result.net_weight, result.cpu_weight);

      uint32_t greylist_limit =
         db.is_resource_greylisted(result.account_name) ? 1 : config::maximum_elastic_resource_multiplier;
      const block_timestamp_type current_usage_time (db.head().block_time());
      result.net_limit.set(rm.get_account_net_limit_ex(result.account_name, greylist_limit, current_usage_time).first);
      result.cpu_limit.set(rm.get_account_cpu_limit_ex(result.account_name, greylist_limit, current_usage_time).first);
      result.ram_usage = rm.get_account_ram_usage( result.account_name );
   }

   const auto& sub_bill = db.get_subjective_billing();
   const auto  bill     = sub_bill.get_subjective_bill( result.account_name, fc::time_point::now() );
   sysio::chain::resource_limits::account_resource_limit subjective_cpu_bill_limit;
   subjective_cpu_bill_limit.used = bill.cpu.count();
   subjective_cpu_bill_limit.max = sub_bill.get_subjective_account_cpu_allowed().count();
   result.subjective_cpu_bill_limit = subjective_cpu_bill_limit;
   sysio::chain::resource_limits::account_resource_limit subjective_net_bill_limit;
   subjective_net_bill_limit.used = bill.net_bytes;
   subjective_net_bill_limit.max = sub_bill.get_subjective_account_net_allowed();
   result.subjective_net_bill_limit = subjective_net_bill_limit;

   // Gather permission and linked actions info as before
   const auto linked_action_map = ([&](){
      const auto& links = d.get_index<permission_link_index,by_permission_name>();
      auto iter = links.lower_bound(boost::make_tuple(params.account_name));

      std::multimap<name, linked_action> result_map;
      while (iter != links.end() && iter->account == params.account_name ) {
         auto action_name = iter->message_type.empty() ? std::optional<name>() : std::optional<name>(iter->message_type);
         result_map.emplace(iter->required_permission, linked_action{iter->code, action_name});
         ++iter;
      }

      return result_map;
   })();

   auto get_linked_actions = [&](chain::name perm_name) {
      auto link_bounds = linked_action_map.equal_range(perm_name);
      auto linked_actions = std::vector<linked_action>();
      linked_actions.reserve(linked_action_map.count(perm_name));
      for (auto link = link_bounds.first; link != link_bounds.second; ++link) {
         linked_actions.push_back(link->second);
      }
      return linked_actions;
   };

   const auto& permissions = d.get_index<permission_index,by_owner>();
   auto perm = permissions.lower_bound(boost::make_tuple(params.account_name));
   while (perm != permissions.end() && perm->owner == params.account_name) {
      name parent;

      // Don't lookup parent if null
      if( perm->parent._id ) {
         const auto* p = d.find<permission_object,by_id>( perm->parent );
         if( p ) {
            SYS_ASSERT(perm->owner == p->owner, invalid_parent_permission, "Invalid parent permission");
            parent = p->name;
         }
      }

      auto linked_actions = get_linked_actions(perm->name);
      result.permissions.push_back(permission{ perm->name, parent, perm->auth.to_authority(), std::move(linked_actions) });
      ++perm;
   }

   // add sysio.any linked authorizations
   result.sysio_any_linked_actions = get_linked_actions(chain::config::sysio_any_name);

   // With ROA deployed, report the core balance and the resource limits ROA manages.
   const auto* code_account = db.find_account_metadata(config::roa_account_name);
   if( abi_def abi; code_account != nullptr && abi_serializer::to_abi(code_account->abi, abi) ) {

      const auto token_code = "sysio.token"_n;

      auto core_symbol = extract_core_symbol();
      if (params.expected_core_symbol)
         core_symbol = *(params.expected_core_symbol);

      // KV: key = [scope(account):8B BE][pk(symbol_code):8B BE] under accounts table_id
      {
         auto key = chain::make_kv_scoped_key(params.account_name, core_symbol.to_symbol_code());
         auto key_sv = key.to_string_view();
         const uint16_t accounts_tid = chain::compute_table_id("accounts"_n.to_uint64_t());
         const auto balance = db.kv().find_row(token_code, accounts_tid, key_sv);
         if (balance && balance->value.size() >= sizeof(asset)) {
            asset bal;
            fc::datastream<const char*> ds(balance->value.data(), balance->value.size());
            fc::raw::unpack(ds, bal);
            if (bal.get_symbol().valid() && bal.get_symbol() == core_symbol)
               result.core_liquid_balance = bal;
         }
      }

      result.total_resources = total_resources_of(result);
   }
   // The result -- permissions and linked actions -- waits on the queue.
   const size_t retained = fc::raw::pack_size(result);
   return {[result = std::move(result)]() mutable -> chain::t_or_exception<read_only::get_account_results> {
              return std::move(result);
           },
           retained};
   } SYS_RETHROW_EXCEPTIONS(chain::account_query_exception, "unable to retrieve account info")
}

read_only::get_required_keys_result read_only::get_required_keys( const get_required_keys_params& params,
                                                                  const fc::time_point& deadline )const {
   const std::function<void()> checktime = [&deadline]() {
      SYS_ASSERT( fc::time_point::now() < deadline, chain::deadline_exception,
                  "get_required_keys exceeded its deadline {}", deadline );
   };
   transaction pretty_input;
   // The request deadline bounds packing, building serializers included.
   auto resolver = caching_resolver(make_resolver(db, abi_serializer_max_time, throw_on_yield::yes, deadline));
   try {
      abi_serializer::from_variant(params.transaction, pretty_input, resolver,
                                   abi_serializer::create_yield_function(deadline), abi_serializer_max_time);
   } catch (chain::abi_serialization_deadline_exception& e) {
      checktime(); // the request deadline is reported as it is while checking keys
      FC_RETHROW_EXCEPTION(e, warn, "Invalid transaction");
   } SYS_RETHROW_EXCEPTIONS(chain::transaction_type_exception, "Invalid transaction")

   SYS_ASSERT( pretty_input.delay_sec.value == 0, chain::transaction_type_exception, "delay_sec must be 0");
   auto required_keys_set =
      db.get_authorization_manager().get_required_keys( pretty_input, params.available_keys, checktime );
   get_required_keys_result result;
   result.required_keys = required_keys_set;
   return result;
}

void read_only::compute_transaction(compute_transaction_params params, next_function<compute_transaction_results> next) {
   send_transaction_params_t gen_params { .return_failure_trace = true,
                                          .retry_trx            = false,
                                          .retry_trx_num_blocks = std::nullopt,
                                          .trx_type             = transaction_metadata::trx_type::dry_run,
                                          .transaction          = std::move(params.transaction) };
   return send_transaction_gen(*this, std::move(gen_params), std::move(next));
}

void read_only::send_read_only_transaction(send_read_only_transaction_params params, next_function<send_read_only_transaction_results> next) {
   try {
      static bool read_only_enabled = app().executor().get_read_threads() > 0;
      SYS_ASSERT( read_only_enabled, unsupported_feature,
                  "read-only transactions execution not enabled on API node. Set read-only-threads > 0" );

      send_transaction_params_t gen_params { .return_failure_trace = false,
                                             .retry_trx            = false,
                                             .retry_trx_num_blocks = std::nullopt,
                                             .trx_type             = transaction_metadata::trx_type::read_only,
                                             .transaction          = std::move(params.transaction) };
      // run read-only trx exclusively on read-only threads
      app().executor().post(priority::low, exec_queue::read_exclusive, [this, gen_params{std::move(gen_params)}, next{std::move(next)}]() mutable {
         send_transaction_gen(*this, std::move(gen_params), std::move(next));
      });
   } catch ( boost::interprocess::bad_alloc& ) {
      handle_db_exhaustion();
   } catch ( const std::bad_alloc& ) {
      handle_bad_alloc();
   } CATCH_AND_CALL(next);
}

read_only::get_transaction_id_params read_only::to_get_transaction_id_params( fc::variant request ) {
   SYS_ASSERT( request.is_object(), chain::invalid_http_request, "Transaction object is missing or invalid" );
   fc::mutable_variant_object trx( request.get_object() );
   const fc::mutable_variant_object::iterator actions = trx.find( "actions" );
   SYS_ASSERT( actions != trx.end() && actions->value().is_array(), chain::invalid_http_request,
               "Transaction actions are missing or invalid" );
   // Actions are rewritten in place, so the transaction is assembled once whatever the number of actions.
   for( fc::variant& action : actions->value().get_array() ) {
      SYS_ASSERT( action.is_object(), chain::invalid_http_request, "Transaction contains invalid or empty action" );
      const fc::variant_object&        action_vo = action.get_object();
      const fc::variant_object::iterator data     = action_vo.find( "data" );
      if( data == action_vo.end() )
         continue;
      const fc::variant_object::iterator hex_data = action_vo.find( "hex_data" );
      if( hex_data == action_vo.end() ) {
         SYS_ASSERT( data->value().is_string(), chain::invalid_http_request,
                     "Request supports only un-exploded 'data' (hex form)" );
         continue;
      }
      fc::mutable_variant_object rewritten( action_vo );
      rewritten["data"] = hex_data->value();
      action = fc::variant( std::move( rewritten ) );
   }
   get_transaction_id_params result = fc::variant( std::move( trx ) ).as<get_transaction_id_params>();
   SYS_ASSERT( result.id() != transaction().id(), chain::invalid_http_request, "Invalid transaction object" );
   return result;
}

read_only::get_transaction_id_result read_only::get_transaction_id( const read_only::get_transaction_id_params& params, const fc::time_point& ) const {
   return params.id();
}


account_query_db::get_accounts_by_authorizers_result
read_only::get_accounts_by_authorizers( const account_query_db::get_accounts_by_authorizers_params& args, const fc::time_point& ) const
{
   SYS_ASSERT(aqdb.has_value(), plugin_config_exception, "Account Queries being accessed when not enabled");
   return aqdb->get_accounts_by_authorizers(args);
}

namespace detail {
   struct ram_market_exchange_state_t {
      asset  ignore1;
      asset  ignore2;
      double ignore3;
      asset  core_symbol;
      double ignore4;
   };
}

chain::symbol read_only::extract_core_symbol()const {
   symbol core_symbol(0);

   // The following code makes assumptions about the contract deployed on sysio.token account and how it stores its data.

   const uint16_t stat_tid = chain::compute_table_id("stat"_n.to_uint64_t());

   chain::kv_row row;
   if (db.kv().open_row_cursor()->seek_lower({"sysio.token"_n, stat_tid}, row) && row.code == "sysio.token"_n &&
       row.table_id == stat_tid) {
      if (row.key.size() == chain::kv_scoped_key_size) {
         vector<char> data(row.value.begin(), row.value.end());
         fc::datastream<const char*> ds(data.data(), data.size());
         read_only::get_currency_stats_result result;
         fc::raw::unpack(ds, result.supply);
         fc::raw::unpack(ds, result.max_supply);
         fc::raw::unpack(ds, result.issuer);
         return result.max_supply.get_symbol();
      }
   }

   return core_symbol;
}

read_only::get_consensus_parameters_results
read_only::get_consensus_parameters(const get_consensus_parameters_params&, const fc::time_point& ) const {
   get_consensus_parameters_results results;

   to_variant(db.get_global_properties().configuration, results.chain_config);
   results.wasm_config = db.get_global_properties().wasm_configuration;

   return results;
}

size_t queued_payload_size(const streamed_processed_trace& t) {
   size_t sz = t.abis.abi_bytes();
   if (t.trace)
      sz += trace_retained_size(*t.trace);
   return sz;
}

} // namespace chain_apis

fc::variant chain_plugin::get_log_trx_trace(const transaction_trace_ptr& trx_trace ) const {
    fc::variant pretty_output;
    try {
        abi_serializer::to_log_variant(trx_trace, pretty_output,
                                       caching_resolver(make_resolver(chain(), get_abi_serializer_max_time(), throw_on_yield::no)),
                                       get_abi_serializer_max_time());
    } catch (...) {
        pretty_output = trx_trace;
    }
    return pretty_output;
}

fc::variant chain_plugin::get_log_trx(const transaction& trx) const {
    fc::variant pretty_output;
    try {
        abi_serializer::to_log_variant(trx, pretty_output,
                                       caching_resolver(make_resolver(chain(), get_abi_serializer_max_time(), throw_on_yield::no)),
                                       get_abi_serializer_max_time());
    } catch (...) {
        pretty_output = trx;
    }
    return pretty_output;
}

const controller::config& chain_plugin::chain_config() const {
   SYS_ASSERT(my->chain_config.has_value(), plugin_exception, "chain_config not initialized");
   return *my->chain_config;
}
} // namespace sysio

namespace fc {
void to_json_stream(const sysio::chain_apis::streamed_processed_trace& t, fc::json_writer& w) {
   if (!t.trace) {
      w.value_null();
      return;
   }
   // Checkpoint before the streaming attempt so a mid-emit throw can rewind the writer
   // (truncate buffer + restore frame state) before the reflector-only fallback runs.
   // Without this, the fallback would continue writing into a partially-emitted object,
   // producing malformed JSON.
   const auto cp = w.checkpoint();
   try {
      // max_serialization_time bounds each action's decode and, from here, building serializers for the trace's ABIs
      // and decoding its action data together.
      const fc::time_point deadline = fc::time_point::now().safe_add(t.max_serialization_time);
      sysio::chain_apis::captured_abi_serializers serializers(t.max_serialization_time, deadline);
      sysio::chain::abi_serializer::to_json_stream(*t.trace, w, serializers.resolver_for(t.abis),
                                                   t.max_serialization_time, deadline);
   } catch (...) {
      // A response-budget abort ends the response; the writer would refuse the fallback anyway.
      if (w.guard_abort())
         throw;
      w.rewind(cp);
      // The transaction was processed, so its trace is reported whatever decoding ran into: emit it via the
      // reflector with no ABI-aware action data decode.
      to_json_stream(*t.trace, w);
   }
}
} // namespace fc

FC_REFLECT( sysio::chain_apis::detail::ram_market_exchange_state_t, (ignore1)(ignore2)(ignore3)(core_symbol)(ignore4) )
