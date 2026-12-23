#include <algorithm>
#include <array>
#include <boost/asio.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/program_options.hpp>
#include <boost/signals2/connection.hpp>
#include <boost/test/unit_test.hpp>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <sysio/chain/abi_serializer.hpp>
#include <sysio/chain/app.hpp>
#include <sysio/chain/config.hpp>
#include <sysio/chain/contract_root_object.hpp>
#include <sysio/chain/snapshot.hpp>
#include <sysio/chain_plugin/chain_plugin.hpp>
#include <sysio/chain_plugin/snapshot_attestation_tracker.hpp>
#include <sysio/http_client_plugin/http_client_options.hpp>
#include <sysio.system/snapshot_attest_constants.hpp>
#include <sysio/testing/kv_map_store.hpp>
#include <sysio/testing/tester.hpp>
#include <fc/io/raw.hpp>
#include <snapshot_attest_fixture.hpp>
#include <stdint.h>
#include <string>
#include <string_view>
#include <test_ports.hpp>
#include <thread>
#include <tuple>
#include <vector>

namespace {

namespace snapshot_attest = sysiosystem::snapshot_attestation;
namespace http = boost::beast::http;

/** Shared command-line and fixture constants for chain-plugin configuration tests. */
constexpr auto chain_plugin_test_program_name = "test_chain_plugin";
constexpr auto snapshot_option_name = "--snapshot";
constexpr auto snapshot_endpoint_option_name = "--snapshot-endpoint";
constexpr auto blocks_dir_option_name = "--blocks-dir";
constexpr auto config_dir_option_name = "--config-dir";
constexpr auto data_dir_option_name = "--data-dir";
constexpr auto terminate_at_block_option_name = "--terminate-at-block";
constexpr auto truncate_at_block_option_name = "--truncate-at-block";
constexpr auto read_mode_option_name = "--read-mode";
constexpr auto snapshot_without_attestation_table_filename =
   "snapshot-without-attestation-table.bin";
constexpr auto valid_snapshot_filename = "snapshot-with-valid-attestation.bin";
constexpr auto damaged_snapshot_filename = "snapshot-with-damaged-data.bin";
constexpr auto unconfigured_snapshot_filename = "snapshot-without-enabled-attestation.bin";
constexpr auto unscheduled_snapshot_filename = "snapshot-at-unscheduled-height.bin";
constexpr auto tampered_snapshot_filename = "snapshot-with-rewritten-config.bin";
/// Forged snapshot carrying a final attestation for its own height.
constexpr auto unfinalized_attestation_snapshot_filename = "snapshot-with-unfinalized-attestation.bin";
/// Snapshot whose state differs from the one its height's providers attest.
constexpr auto altered_snapshot_filename = "snapshot-with-altered-state.bin";
/// Table of the extra row that alters a snapshot's state without affecting any action.
constexpr auto altered_state_table = "extrarow";
constexpr auto snapshot_metadata_path = "/v1/snapshot/latest";
constexpr auto snapshot_by_block_path = "/v1/snapshot/by_block";
constexpr auto snapshot_download_path = "/v1/snapshot/download";
constexpr auto snapshot_root_hash_field = "root_hash";
constexpr auto json_content_type = "application/json";
constexpr auto binary_content_type = "application/octet-stream";
constexpr auto loopback_address = "127.0.0.1";
constexpr auto loopback_url_prefix = "http://127.0.0.1:";
constexpr auto url_path_separator = "/";
constexpr auto incompatible_index_type = "i128";
constexpr auto incompatible_record_type = "other_record";
constexpr auto loaded_block_seed = "loaded block";
constexpr auto other_block_seed = "other block";
constexpr auto invalid_block_segment = "not-a-block";
constexpr auto loaded_snapshot_hash =
   "000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f";
constexpr auto other_snapshot_hash =
   "1f1e1d1c1b1a191817161514131211100f0e0d0c0b0a09080706050403020100";
constexpr auto unconfigured_attestation_error_fragment = "min_providers must be configured before bootstrap";
/// Recovery instruction required when loaded state fails attestation configuration preflight.
constexpr auto delete_loaded_chain_state_error_fragment = "Delete chain state in";
constexpr auto rejected_attestation_error_fragment = "attestation verification failed during startup";
constexpr uint16_t incompatible_table_id = 0;
constexpr uint32_t snapshot_source_block_count = 3;
constexpr uint32_t snapshot_block_log_extension_block_count = 3;
constexpr uint32_t attestation_finality_block_count = 24;
/// Same live-tip tolerance used by snapshot verification's caught-up predicate.
constexpr uint32_t snapshot_caught_up_tolerance_seconds = 30;
constexpr uint32_t snapshot_endpoint_response_count = 2;

/** Node-HTTP ports consumed by this test process's local servers and refusal fixtures. */
sysio::testing::test_port_allocator node_http_ports{sysio::testing::port_category::node_http};

/** Serve one snapshot endpoint metadata response and its binary download on loopback. */
class snapshot_endpoint_server {
public:
   /** Start a bounded two-request server for the supplied scheduled snapshot. */
   snapshot_endpoint_server(uint32_t block_num, const fc::crypto::blake3& root_hash,
                            const std::filesystem::path& snapshot_path)
      : metadata_body(fc::json::to_string(
           fc::mutable_variant_object()(snapshot_attest::field::block_num, block_num)
              (snapshot_root_hash_field, root_hash.str()),
           fc::time_point::maximum()))
      , snapshot_body(read_snapshot(snapshot_path))
      , acceptor(io, tcp::endpoint(boost::asio::ip::make_address(loopback_address), node_http_ports.next()))
      , port(acceptor.local_endpoint().port())
      , worker([this] { serve(); }) {}

   snapshot_endpoint_server(const snapshot_endpoint_server&) = delete;
   snapshot_endpoint_server& operator=(const snapshot_endpoint_server&) = delete;

   /** Stop an unused accept and join the server thread. */
   ~snapshot_endpoint_server() {
      // Wake every accept the bounded worker could still be waiting on. If it already returned,
      // the extra loopback connects are harmlessly queued until the acceptor closes.
      for (uint32_t response_index = 0; response_index < snapshot_endpoint_response_count;
           ++response_index) {
         boost::system::error_code error;
         boost::asio::io_context connector_io;
         tcp::socket socket(connector_io);
         socket.connect(tcp::endpoint(boost::asio::ip::make_address(loopback_address), port), error);
         socket.close(error);
      }
      if (worker.joinable()) {
         worker.join();
      }
      boost::system::error_code error;
      acceptor.close(error);
   }

   /** Return the loopback base URL selected for the server. */
   std::string url() const {
      return loopback_url_prefix + std::to_string(port);
   }

private:
   using tcp = boost::asio::ip::tcp;

   /** Read a snapshot file without altering its binary bytes. */
   static std::string read_snapshot(const std::filesystem::path& path) {
      std::ifstream input(path, std::ios::binary);
      return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
   }

   /** Serve the metadata request followed by the snapshot download request. */
   void serve() {
      for (uint32_t response_index = 0; response_index < snapshot_endpoint_response_count;
           ++response_index) {
         boost::system::error_code error;
         tcp::socket socket(io);
         acceptor.accept(socket, error);
         if (error) {
            return;
         }

         boost::beast::flat_buffer request_buffer;
         http::request<http::string_body> request;
         http::read(socket, request_buffer, request, error);
         if (error) {
            return;
         }

         const std::string target(request.target().data(), request.target().size());
         const bool is_metadata = target == snapshot_metadata_path || target == snapshot_by_block_path;
         const bool is_download = target == snapshot_download_path;
         http::response<http::string_body> response{
            is_metadata || is_download ? http::status::ok : http::status::not_found,
            request.version()};
         response.set(http::field::content_type,
                      is_metadata ? json_content_type : binary_content_type);
         response.keep_alive(false);
         if (is_metadata) {
            response.body() = metadata_body;
         } else if (is_download) {
            response.body() = snapshot_body;
         }
         response.prepare_payload();
         http::write(socket, response, error);
      }
   }

   /// Serialized response for `/v1/snapshot/latest`.
   std::string metadata_body;
   /// Exact snapshot bytes returned by `/v1/snapshot/download`.
   std::string snapshot_body;
   /// Event loop owned by the server thread.
   boost::asio::io_context io;
   /// Loopback listener retained until teardown.
   tcp::acceptor acceptor;
   /// Port retained by this test process's registry lease.
   uint16_t port;
   /// Worker serving the bounded request sequence.
   std::thread worker;
};

/** Write a production-shaped snapshot and return its deterministic root hash. */
fc::crypto::blake3 write_chain_plugin_snapshot(
   sysio::chain::controller& control, const std::filesystem::path& snapshot_path) {
   auto writer = std::make_shared<sysio::chain::threaded_snapshot_writer>(snapshot_path);
   control.write_snapshot(writer);
   // chain_plugin enables root-extension tracking while the tester fixture does not.
   writer->write_section<sysio::chain::contract_root_object>([](auto&) {});
   writer->finalize();
   return writer->get_root_hash();
}

/** Advance a snapshot source until its retained block log includes the snapshot head. */
template <typename Tester>
void extend_block_log_past_snapshot(Tester& source) {
   source.produce_blocks(snapshot_block_log_extension_block_count);
}

/** Model an endpoint rewriting the fixed binary configuration without an authorized action. */
void rewrite_snapshot_configuration(sysio::chain::controller& control, const std::vector<char>& value) {
   const sysio::chain::name table_name{snapshot_attest::table_snapconfig};
   std::array<char, sysio::chain::kv_pri_key_size> key;
   sysio::chain::kv_encode_be64(key.data(), table_name.to_uint64_t());
   auto& store = const_cast<sysio::chain::kv_store&>(control.kv());
   const auto row = store.find_row(
      sysio::chain::config::system_account_name, sysio::chain::compute_table_id(table_name.to_uint64_t()),
      std::string_view{key.data(), key.size()});
   BOOST_REQUIRE(row.has_value());
   store.update_row(*row, row->payer, std::string_view{value.data(), value.size()});
}

/** Build the exact attestation ABI fragment required before auto-fetched snapshot replay. */
sysio::chain::abi_def make_snapshot_attestation_abi() {
   sysio::chain::abi_def abi;
   abi.tables.emplace_back(
      snapshot_attest::table_snaprecords,
      snapshot_attest::index_type_i64,
      std::vector<sysio::chain::field_name>{snapshot_attest::field::block_num},
      std::vector<sysio::chain::type_name>{snapshot_attest::abi_type::uint64},
      snapshot_attest::type_snap_record,
      sysio::snapshot_attestation_table_id());
   abi.tables.emplace_back(
      snapshot_attest::table_snapconfig,
      snapshot_attest::index_type_i64,
      std::vector<sysio::chain::field_name>{snapshot_attest::field::name},
      std::vector<sysio::chain::type_name>{snapshot_attest::abi_type::name},
      snapshot_attest::type_snap_config,
      sysio::snapshot_attestation_config_table_id());
   abi.structs.emplace_back(
      snapshot_attest::type_snap_record,
      "",
      std::vector<sysio::chain::field_def>{
         {snapshot_attest::field::block_num, snapshot_attest::abi_type::uint32},
         {snapshot_attest::field::block_id, snapshot_attest::abi_type::checksum256},
         {snapshot_attest::field::snapshot_hash, snapshot_attest::abi_type::checksum256},
         {snapshot_attest::field::attested_at_block, snapshot_attest::abi_type::uint32},
      });
   abi.structs.emplace_back(
      snapshot_attest::type_snap_config,
      "",
      std::vector<sysio::chain::field_def>{
         {snapshot_attest::field::min_providers, snapshot_attest::abi_type::uint32},
         {snapshot_attest::field::block_spacing, snapshot_attest::abi_type::uint32},
      });
   abi.action_results.value.emplace_back(sysio::chain::action_name{snapshot_attest::action_votesnaphash},
                                   snapshot_attest::result_type_votesnaphash);
   return abi;
}

/** Keep only the block log of a closed source: drop the reversible blocks its clean shutdown persisted. */
void drop_reversible_blocks(const std::string& blocks_dir) {
   std::filesystem::remove(std::filesystem::path{blocks_dir} / sysio::chain::config::reversible_blocks_dir_name
                           / sysio::chain::config::fork_db_filename);
}

/** Return the pending-attestation marker path in the default state directory of `node_dir`. */
std::filesystem::path pending_attestation_marker(const std::string& node_dir) {
   return std::filesystem::path{node_dir} / "state" / sysio::snapshot_attestation_pending_filename;
}

/** Path of the chain state database under a node's data directory. */
std::filesystem::path shared_memory_file(const std::string& node_dir) {
   return std::filesystem::path{node_dir} / sysio::chain::config::default_state_dir_name / "shared_memory.bin";
}

/** Initialize chain_plugin on existing directories without a snapshot, as a plain restart does. */
sysio::chain::exit_code::exit_code restart_chain_plugin(const std::string& blocks_dir, const std::string& node_dir) {
   sysio::chain::application exe({.enable_resource_monitor = false});
   std::array args{
      chain_plugin_test_program_name,
      blocks_dir_option_name, blocks_dir.c_str(),
      config_dir_option_name, node_dir.c_str(),
      data_dir_option_name, node_dir.c_str(),
   };
   return exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()));
}

/** Write a snapshot of `control` with one extra row in an unused table, and return its root hash. */
fc::crypto::blake3 write_altered_chain_plugin_snapshot(
   sysio::chain::controller& control, const std::filesystem::path& snapshot_path) {
   const sysio::chain::name table_name{altered_state_table};
   std::array<char, sysio::chain::kv_pri_key_size> key;
   sysio::chain::kv_encode_be64(key.data(), table_name.to_uint64_t());
   constexpr std::array<char, 1> value{1};
   auto& store = const_cast<sysio::chain::kv_store&>(control.kv());
   const auto row = store.insert_row(
      sysio::chain::config::system_account_name, sysio::chain::compute_table_id(table_name.to_uint64_t()),
      sysio::chain::config::system_account_name, std::string_view{key.data(), key.size()},
      std::string_view{value.data(), value.size()});
   BOOST_REQUIRE(row.has_value());
   const auto root_hash = write_chain_plugin_snapshot(control, snapshot_path);
   store.erase_row(*row);
   return root_hash;
}

/** Return the snapshot hash of the final record for `block_num` in `control`'s state. */
fc::sha256 read_recorded_snapshot_hash(const sysio::chain::controller& control, uint32_t block_num) {
   std::array<char, sysio::chain::kv_pri_key_size> key;
   sysio::chain::kv_encode_be64(key.data(), block_num);
   const auto row = control.kv().find_row(
      sysio::chain::config::system_account_name, sysio::snapshot_attestation_table_id(),
      std::string_view{key.data(), key.size()});
   BOOST_REQUIRE(row.has_value());
   auto record = fc::raw::unpack<sysio::snapshot_attestation_record>(
      std::vector<char>(row->value.begin(), row->value.end()));
   return record.snapshot_hash;
}

/** Replace the snapshot hash of the final record for `block_num` in `control`'s state. */
void rewrite_recorded_snapshot_hash(sysio::chain::controller& control, uint32_t block_num,
                                    const fc::sha256& snapshot_hash) {
   std::array<char, sysio::chain::kv_pri_key_size> key;
   sysio::chain::kv_encode_be64(key.data(), block_num);
   auto& store = const_cast<sysio::chain::kv_store&>(control.kv());
   const auto row = store.find_row(
      sysio::chain::config::system_account_name, sysio::snapshot_attestation_table_id(),
      std::string_view{key.data(), key.size()});
   BOOST_REQUIRE(row.has_value());
   auto record = fc::raw::unpack<sysio::snapshot_attestation_record>(
      std::vector<char>(row->value.begin(), row->value.end()));
   record.snapshot_hash = snapshot_hash;
   const auto value = fc::raw::pack(record);
   store.update_row(*row, row->payer, std::string_view{value.data(), value.size()});
}

/**
 * Apply `source`'s blocks after `from_block_num` to `node`, the way a syncing node applies blocks it receives. Stops
 * once the application quits, as the controller then applies no more blocks.
 */
template <typename Tester>
void sync_blocks_from(const Tester& source, sysio::chain::controller& node, uint32_t from_block_num) {
   for (uint32_t block_num = from_block_num + 1;
        block_num <= source.control->head().block_num() && !appbase::app().is_quiting(); ++block_num) {
      const auto block = source.control->fetch_block_by_number(block_num);
      BOOST_REQUIRE(block);
      node.accept_block(block->calculate_id(), block);
      while (!appbase::app().is_quiting()
             && node.apply_blocks({}, {}).status
                   == sysio::chain::controller::apply_blocks_result_t::status_t::incomplete) {
      }
   }
}

/** Initialize chain_plugin with one snapshot response-size limit override. */
sysio::chain::exit_code::exit_code initialize_with_snapshot_size_limit(std::string_view option_name,
                                                                       std::string_view option_value) {
   fc::temp_directory tmp;
   sysio::chain::application exe({.enable_resource_monitor = false});

   const auto tmp_path = tmp.path().string();
   const auto endpoint_url = node_http_ports.next_loopback_url();
   std::vector<std::string> arguments{
      chain_plugin_test_program_name,
      "--snapshot-endpoint",
      endpoint_url,
      config_dir_option_name,
      tmp_path,
      data_dir_option_name,
      tmp_path,
      "--" + std::string(option_name),
      std::string(option_value),
   };
   std::vector<char*> argv;
   argv.reserve(arguments.size());
   for (auto& argument : arguments) {
      argv.push_back(argument.data());
   }

   return exe.init<sysio::chain_plugin>(static_cast<int>(argv.size()), argv.data());
}

} // anonymous namespace

BOOST_AUTO_TEST_CASE(chain_plugin_default_tests) {
   fc::temp_directory  tmp;
   sysio::chain::application exe({
      .enable_resource_monitor = false
   });

   auto tmp_path = tmp.path().string();
   std::array          args = {
       chain_plugin_test_program_name, "--blocks-log-stride", "10", config_dir_option_name,
       tmp_path.c_str(), data_dir_option_name, tmp_path.c_str(),
   };

   BOOST_CHECK(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data())) == sysio::chain::exit_code::SUCCESS);
   auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();

   auto* config = std::get_if<sysio::chain::partitioned_blocklog_config>(&plugin.chain_config().blog);
   BOOST_REQUIRE(config);
   BOOST_CHECK_EQUAL(config->max_retained_files, UINT32_MAX);
   BOOST_CHECK_EQUAL(config->stride, 10);

}

/** A transient attestation read is retried, while a confirmed empty read is terminal. */
BOOST_AUTO_TEST_CASE(snapshot_attestation_table_read_retry_policy) {
   uint32_t successful_attempts = 0;
   const auto successful_read = sysio::retry_snapshot_attestation_table_read(
      [&]() -> std::optional<uint32_t> {
         ++successful_attempts;
         if (successful_attempts < sysio::snapshot_attestation_table_read_attempts) {
            return std::nullopt;
         }
         return successful_attempts;
      });
   BOOST_REQUIRE(successful_read);
   BOOST_CHECK_EQUAL(*successful_read, sysio::snapshot_attestation_table_read_attempts);

   uint32_t failed_attempts = 0;
   const auto failed_read = sysio::retry_snapshot_attestation_table_read(
      [&]() -> std::optional<uint32_t> {
         ++failed_attempts;
         return std::nullopt;
      });
   BOOST_CHECK(!failed_read);
   BOOST_CHECK_EQUAL(failed_attempts, sysio::snapshot_attestation_table_read_attempts);

   uint32_t empty_attempts = 0;
   const auto empty_read = sysio::retry_snapshot_attestation_table_read(
      [&]() -> std::optional<sysio::chain_apis::read_only::get_table_rows_result> {
         ++empty_attempts;
         return sysio::chain_apis::read_only::get_table_rows_result{};
      });
   BOOST_REQUIRE(empty_read);
   BOOST_CHECK(empty_read->rows.empty());
   BOOST_CHECK_EQUAL(empty_attempts, 1u);
}

/** Require the table keys, ordered record field prefix and vote result consumed by bootstrap verification. */
BOOST_AUTO_TEST_CASE(snapshot_attestation_required_schema_policy) {
   const auto valid_abi = make_snapshot_attestation_abi();
   BOOST_REQUIRE(sysio::has_required_snapshot_attestation_schema(valid_abi));

   auto extended_record = valid_abi;
   extended_record.structs.front().fields.push_back({"future_extension", snapshot_attest::abi_type::uint64});
   BOOST_CHECK(sysio::has_required_snapshot_attestation_schema(extended_record));

   auto wrong_index = valid_abi;
   wrong_index.tables.front().index_type = incompatible_index_type;
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(wrong_index));

   auto wrong_table_id = valid_abi;
   wrong_table_id.tables.front().table_id = incompatible_table_id;
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(wrong_table_id));

   auto wrong_key = valid_abi;
   wrong_key.tables.front().key_types.front() = snapshot_attest::abi_type::uint32;
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(wrong_key));

   auto wrong_key_name = valid_abi;
   wrong_key_name.tables.front().key_names.front() = snapshot_attest::field::block_id;
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(wrong_key_name));

   auto wrong_record_type = valid_abi;
   wrong_record_type.tables.front().type = incompatible_record_type;
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(wrong_record_type));

   auto missing_field = valid_abi;
   missing_field.structs.front().fields.pop_back();
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(missing_field));

   auto wrong_field_type = valid_abi;
   wrong_field_type.structs.front().fields[1].type = snapshot_attest::abi_type::uint64;
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(wrong_field_type));

   auto reordered_fields = valid_abi;
   std::swap(reordered_fields.structs.front().fields[1], reordered_fields.structs.front().fields[2]);
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(reordered_fields));

   auto missing_config_table = valid_abi;
   missing_config_table.tables.pop_back();
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(missing_config_table));

   auto wrong_config_table_id = valid_abi;
   wrong_config_table_id.tables.back().table_id = incompatible_table_id;
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(wrong_config_table_id));

   auto wrong_config_field = valid_abi;
   wrong_config_field.structs.back().fields.front().type = snapshot_attest::abi_type::uint64;
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(wrong_config_field));

   auto missing_config_field = valid_abi;
   missing_config_field.structs.back().fields.pop_back();
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(missing_config_field));

   auto reordered_config_fields = valid_abi;
   std::swap(reordered_config_fields.structs.back().fields[0],
             reordered_config_fields.structs.back().fields[1]);
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(reordered_config_fields));

   auto extended_config = valid_abi;
   extended_config.structs.back().fields.push_back(
      {"future_extension", snapshot_attest::abi_type::uint64});
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(extended_config));

   auto missing_vote_result = valid_abi;
   missing_vote_result.action_results.value.clear();
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(missing_vote_result));

   auto required_vote_result = valid_abi;
   required_vote_result.action_results.value.front().result_type = snapshot_attest::type_snap_record;
   BOOST_CHECK(!sysio::has_required_snapshot_attestation_schema(required_vote_result));
}

/** Direct KV reads use the real contract key and two uint32 fields, without an ABI table query. */
BOOST_FIXTURE_TEST_CASE(snapshot_attestation_startup_config_reads_kv,
                       snapshot_attest_test_support::snapshot_attest_fixture) {
   const auto empty = sysio::read_snapshot_attestation_config(control->kv());
   BOOST_CHECK(!empty.enabled());
   BOOST_CHECK_EQUAL(empty.block_spacing, snapshot_attest::default_block_spacing);

   constexpr uint32_t smallest_spacing = 1;
   set_snap_config(snapshot_attest_test_support::single_provider_minimum, smallest_spacing);
   const auto first = sysio::read_snapshot_attestation_config(control->kv());
   BOOST_CHECK(first.enabled());
   BOOST_CHECK_EQUAL(first.min_providers, snapshot_attest_test_support::single_provider_minimum);
   BOOST_CHECK_EQUAL(first.block_spacing, smallest_spacing);

   constexpr auto largest_spacing = std::numeric_limits<uint32_t>::max();
   set_snap_config(snapshot_attest_test_support::single_provider_minimum, largest_spacing);
   const auto updated = sysio::read_snapshot_attestation_config(control->kv());
   BOOST_CHECK_EQUAL(updated.block_spacing, largest_spacing);
   BOOST_CHECK_EQUAL(first.block_spacing, smallest_spacing);
}

/** Configuration reads use the selected KV engine, not the controller's chainbase tables. */
BOOST_AUTO_TEST_CASE(snapshot_attestation_startup_config_reads_map_kv) {
   const auto store = sysio::testing::make_map_kv_store();
   const auto empty = sysio::read_snapshot_attestation_config(*store);
   BOOST_CHECK(!empty.enabled());
   BOOST_CHECK_EQUAL(empty.block_spacing, snapshot_attest::default_block_spacing);

   const sysio::chain::name table_name{snapshot_attest::table_snapconfig};
   std::array<char, sysio::chain::kv_pri_key_size> key;
   sysio::chain::kv_encode_be64(key.data(), table_name.to_uint64_t());
   constexpr auto minimum = snapshot_attest_test_support::single_provider_minimum;
   constexpr auto spacing = snapshot_attest_test_support::test_block_spacing;
   std::array<char, sizeof(minimum) + sizeof(spacing)> value;
   fc::datastream<char*> data(value.data(), value.size());
   fc::raw::pack(data, minimum);
   fc::raw::pack(data, spacing);
   BOOST_REQUIRE(store->insert_row(sysio::chain::config::system_account_name,
      sysio::chain::compute_table_id(table_name.to_uint64_t()), sysio::chain::config::system_account_name,
      std::string_view{key.data(), key.size()}, std::string_view{value.data(), value.size()}).has_value());

   const auto actual = sysio::read_snapshot_attestation_config(*store);
   BOOST_CHECK_EQUAL(actual.min_providers, minimum);
   BOOST_CHECK_EQUAL(actual.block_spacing, spacing);
}

/** Half-cadence grace is exclusive, capped independently of untrusted state, and overflow safe. */
BOOST_AUTO_TEST_CASE(snapshot_attestation_grace_boundary_policy) {
   constexpr uint32_t snapshot_height = 1'000;
   constexpr uint32_t even_spacing = 10;
   constexpr uint32_t odd_spacing = 5;

   BOOST_CHECK(sysio::snapshot_attestation_within_grace(
      snapshot_height, snapshot_height + even_spacing / 2 - 1, even_spacing));
   BOOST_CHECK(!sysio::snapshot_attestation_within_grace(
      snapshot_height, snapshot_height + even_spacing / 2, even_spacing));

   // Odd cadences deliberately use floor(S / 2).
   BOOST_CHECK(sysio::snapshot_attestation_within_grace(
      snapshot_height, snapshot_height + odd_spacing / 2 - 1, odd_spacing));
   BOOST_CHECK(!sysio::snapshot_attestation_within_grace(
      snapshot_height, snapshot_height + odd_spacing / 2, odd_spacing));

   constexpr auto default_grace = snapshot_attest::default_block_spacing / 2;
   for (const auto spacing : {snapshot_attest::default_block_spacing,
                              std::numeric_limits<uint32_t>::max()}) {
      BOOST_CHECK(sysio::snapshot_attestation_within_grace(
         snapshot_height, snapshot_height + default_grace - 1, spacing));
      BOOST_CHECK(!sysio::snapshot_attestation_within_grace(
         snapshot_height, snapshot_height + default_grace, spacing));
   }

   constexpr uint32_t near_max_height = std::numeric_limits<uint32_t>::max() - 1;
   BOOST_CHECK(sysio::snapshot_attestation_within_grace(
      near_max_height, std::numeric_limits<uint32_t>::max(),
      snapshot_attest_test_support::test_block_spacing));
}

/** Match both the loaded block id and root hash against the attested tuple. */
BOOST_AUTO_TEST_CASE(snapshot_attestation_record_tuple_policy) {
   const auto loaded_block_id = fc::sha256::hash(std::string{loaded_block_seed});
   const auto other_block_id = fc::sha256::hash(std::string{other_block_seed});
   const fc::crypto::blake3 loaded_hash(loaded_snapshot_hash);
   const fc::crypto::blake3 other_hash(other_snapshot_hash);

   BOOST_CHECK(sysio::snapshot_attestation_record_matches(
      loaded_block_id, loaded_hash, loaded_block_id, loaded_hash.str()));
   BOOST_CHECK(!sysio::snapshot_attestation_record_matches(
      loaded_block_id, loaded_hash, other_block_id, loaded_hash.str()));
   BOOST_CHECK(!sysio::snapshot_attestation_record_matches(
      loaded_block_id, loaded_hash, loaded_block_id, other_hash.str()));
}

/** Require endpoint metadata to identify the loaded scheduled snapshot head exactly. */
BOOST_AUTO_TEST_CASE(snapshot_endpoint_block_identity_policy) {
   constexpr uint32_t block_spacing = snapshot_attest_test_support::test_block_spacing;
   constexpr uint32_t scheduled_block = block_spacing * 2;
   constexpr uint32_t other_scheduled_block = block_spacing * 3;
   constexpr uint32_t unscheduled_block = scheduled_block + 1;
   constexpr uint64_t first_unsupported_block =
      static_cast<uint64_t>(std::numeric_limits<uint32_t>::max()) + 1;

   BOOST_CHECK(sysio::snapshot_endpoint_block_matches(
      scheduled_block, scheduled_block, block_spacing));
   BOOST_CHECK(!sysio::snapshot_endpoint_block_matches(
      scheduled_block, other_scheduled_block, block_spacing));
   BOOST_CHECK(!sysio::snapshot_endpoint_block_matches(
      unscheduled_block, unscheduled_block, block_spacing));
   BOOST_CHECK(!sysio::snapshot_endpoint_block_matches(
      scheduled_block, scheduled_block, 0));
   BOOST_CHECK(sysio::snapshot_endpoint_request_matches(std::nullopt, scheduled_block));
   BOOST_CHECK(sysio::snapshot_endpoint_request_matches(
      std::optional<uint32_t>{scheduled_block}, scheduled_block));
   BOOST_CHECK(!sysio::snapshot_endpoint_request_matches(
      std::optional<uint32_t>{scheduled_block}, other_scheduled_block));

   const auto parsed_scheduled_block =
      sysio::parse_snapshot_endpoint_block_num(std::to_string(scheduled_block));
   BOOST_REQUIRE(parsed_scheduled_block);
   BOOST_CHECK_EQUAL(*parsed_scheduled_block, scheduled_block);

   const auto parsed_maximum_block = sysio::parse_snapshot_endpoint_block_num(
      std::to_string(std::numeric_limits<uint32_t>::max()));
   BOOST_REQUIRE(parsed_maximum_block);
   BOOST_CHECK_EQUAL(*parsed_maximum_block, std::numeric_limits<uint32_t>::max());

   BOOST_CHECK(!sysio::parse_snapshot_endpoint_block_num(std::to_string(first_unsupported_block)));
   BOOST_CHECK(!sysio::parse_snapshot_endpoint_block_num(invalid_block_segment));
}

/** get_info_db refreshes per block only while an in-process get_info consumer is configured. */
BOOST_AUTO_TEST_CASE(get_info_consumer_plugin_policy) {
   BOOST_CHECK(!sysio::get_info_consumer_configured({}));
   BOOST_CHECK(!sysio::get_info_consumer_configured({"sysio::net_plugin", "sysio::producer_plugin"}));
   BOOST_CHECK(sysio::get_info_consumer_configured({"sysio::chain_api_plugin"}));
   BOOST_CHECK(sysio::get_info_consumer_configured({"sysio::alert_monitor_plugin"}));
   // appbase lets one `plugin` value carry several names; the match is per name, not per value.
   BOOST_CHECK(sysio::get_info_consumer_configured({"sysio::net_plugin sysio::alert_monitor_plugin"}));
   // The match is deliberately loose: a longer name that contains a consumer's name matches.
   BOOST_CHECK(sysio::get_info_consumer_configured({"sysio::chain_api_plugin_extended"}));
}

/** Auto-fetch a scheduled snapshot, replay its later attestation, and finish verification. */
BOOST_FIXTURE_TEST_CASE(
   chain_plugin_accepts_attested_auto_fetched_snapshot,
   snapshot_attest_test_support::snapshot_attest_fixture) {
   set_snap_config(snapshot_attest_test_support::single_provider_minimum,
                   snapshot_attest_test_support::test_block_spacing);
   control->abort_block();

   const auto snapshot_block_num = control->head().block_num();
   const auto snapshot_block_id = control->head().id();
   BOOST_REQUIRE_EQUAL(snapshot_block_num, snapshot_attest_test_support::test_block_spacing);

   fc::temp_directory snapshot_dir;
   const auto snapshot_path = snapshot_dir.path() / valid_snapshot_filename;
   const auto snapshot_root_hash = write_chain_plugin_snapshot(*control, snapshot_path);
   const auto contract_hash =
      snapshot_attest_test_support::to_contract_snapshot_hash(snapshot_root_hash);

   produce_block();
   vote_snapshot(snapshot_attest_test_support::producer_account,
                 snapshot_block_id, contract_hash);
   const auto attestation_block_num = produce_block()->block_num();
   // Retained blocks can change cadence after the snapshot: classify the loaded height
   // before replay, but retain the post-replay value for the running node.
   constexpr uint32_t replayed_spacing = 19;
   static_assert(snapshot_attest_test_support::test_block_spacing % replayed_spacing != 0);
   set_snap_config(snapshot_attest_test_support::single_provider_minimum, replayed_spacing);
   produce_blocks(attestation_finality_block_count);
   BOOST_REQUIRE_GT(last_irreversible_block_num(), attestation_block_num);

   const auto source_blocks_path = get_config().blocks_dir.string();
   validate_and_close();
   drop_reversible_blocks(source_blocks_path);

   snapshot_endpoint_server endpoint(snapshot_block_num, snapshot_root_hash, snapshot_path);
   fc::temp_directory node_dir;
   const auto node_path = node_dir.path().string();
   {
      sysio::chain::application exe({.enable_resource_monitor = false});
      const auto endpoint_url = endpoint.url() + url_path_separator + std::to_string(snapshot_block_num);
      std::array args{
         chain_plugin_test_program_name,
         snapshot_endpoint_option_name,
         endpoint_url.c_str(),
         blocks_dir_option_name,
         source_blocks_path.c_str(),
         config_dir_option_name,
         node_path.c_str(),
         data_dir_option_name,
         node_path.c_str(),
      };

      BOOST_REQUIRE(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()))
                    == sysio::chain::exit_code::SUCCESS);
      auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();
      BOOST_REQUIRE(!plugin.has_pending_snapshot_attestation());
      plugin.plugin_startup();

      BOOST_CHECK_GE(plugin.chain().head().block_num(), attestation_block_num);
      BOOST_CHECK(!plugin.has_pending_snapshot_attestation());
      BOOST_CHECK(!appbase::app().is_quiting());
      BOOST_CHECK_EQUAL(plugin.get_snapshot_attestation_config().block_spacing, replayed_spacing);
      plugin.plugin_shutdown();
   }

   // Verified state carries no pending marker, so a plain restart reuses it.
   BOOST_CHECK(!std::filesystem::exists(pending_attestation_marker(node_path)));
   BOOST_CHECK(restart_chain_plugin(source_blocks_path, node_path) == sysio::chain::exit_code::SUCCESS);
}

/**
 * A snapshot that does not match its hashes, or the root hash its endpoint advertised, is rejected before any state is
 * created. A rejected download is deleted, so a retry on the same directories succeeds; a local file is kept.
 */
BOOST_FIXTURE_TEST_CASE(chain_plugin_rejects_damaged_snapshot_before_creating_state,
                       snapshot_attest_test_support::snapshot_attest_fixture) {
   set_snap_config(snapshot_attest_test_support::single_provider_minimum,
                   snapshot_attest_test_support::test_block_spacing);
   control->abort_block();
   const auto snapshot_block_num = control->head().block_num();

   fc::temp_directory snapshot_dir;
   const auto intact_path = snapshot_dir.path() / valid_snapshot_filename;
   const auto damaged_path = snapshot_dir.path() / damaged_snapshot_filename;
   const auto snapshot_root_hash = write_chain_plugin_snapshot(*control, intact_path);
   std::filesystem::copy_file(intact_path, damaged_path);
   {
      // Overwrite one byte in the middle of the section data; the index and footer stay intact.
      std::fstream damaged(damaged_path, std::ios::binary | std::ios::in | std::ios::out);
      const auto position = static_cast<std::streamoff>(std::filesystem::file_size(damaged_path) / 2);
      damaged.seekg(position);
      const char original = static_cast<char>(damaged.get());
      damaged.seekp(position);
      damaged.put(static_cast<char>(~original));
   }
   extend_block_log_past_snapshot(*this);
   const auto source_blocks_path = get_config().blocks_dir.string();
   validate_and_close();
   drop_reversible_blocks(source_blocks_path);

   fc::temp_directory node_dir;
   const auto node_path = node_dir.path().string();
   const auto initializes = [&](const char* option_name, const std::string& option_value) {
      sysio::chain::application exe({.enable_resource_monitor = false});
      std::array args{
         chain_plugin_test_program_name,
         option_name, option_value.c_str(),
         blocks_dir_option_name, source_blocks_path.c_str(),
         config_dir_option_name, node_path.c_str(),
         data_dir_option_name, node_path.c_str(),
      };
      return exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()))
             == sysio::chain::exit_code::SUCCESS;
   };

   BOOST_CHECK(!initializes(snapshot_option_name, damaged_path.string()));
   BOOST_CHECK(std::filesystem::exists(damaged_path));
   BOOST_CHECK(!std::filesystem::exists(shared_memory_file(node_path)));

   const auto download_path = node_dir.path() / "snapshots"
                              / ("snapshot-bootstrap-" + std::to_string(snapshot_block_num) + ".bin");
   struct endpoint_case {
      std::string             description;
      std::filesystem::path   served_path;
      fc::crypto::blake3      advertised_root_hash;
      bool                    accepted;
   };
   for (const auto& endpoint_case : {
           endpoint_case{"damaged data", damaged_path, snapshot_root_hash, false},
           endpoint_case{"other root hash", intact_path, fc::crypto::blake3(other_snapshot_hash), false},
           endpoint_case{"intact", intact_path, snapshot_root_hash, true}}) {
      BOOST_TEST_CONTEXT(endpoint_case.description) {
         snapshot_endpoint_server endpoint(snapshot_block_num, endpoint_case.advertised_root_hash,
                                           endpoint_case.served_path);
         BOOST_CHECK_EQUAL(initializes(snapshot_endpoint_option_name, endpoint.url()), endpoint_case.accepted);
         BOOST_CHECK_EQUAL(std::filesystem::exists(download_path), endpoint_case.accepted);
         BOOST_CHECK_EQUAL(std::filesystem::exists(shared_memory_file(node_path)), endpoint_case.accepted);
      }
   }
}

/** An auto-fetch refuses to start over retained reversible blocks, and starts once only the block log remains. */
BOOST_FIXTURE_TEST_CASE(chain_plugin_rejects_auto_fetch_with_retained_reversible_blocks,
                       snapshot_attest_test_support::snapshot_attest_fixture) {
   set_snap_config(snapshot_attest_test_support::single_provider_minimum,
                   snapshot_attest_test_support::test_block_spacing);
   control->abort_block();
   const auto snapshot_block_num = control->head().block_num();
   BOOST_REQUIRE_EQUAL(snapshot_block_num, snapshot_attest_test_support::test_block_spacing);

   fc::temp_directory snapshot_dir;
   const auto snapshot_path = snapshot_dir.path() / valid_snapshot_filename;
   const auto snapshot_root_hash = write_chain_plugin_snapshot(*control, snapshot_path);
   extend_block_log_past_snapshot(*this);
   const auto source_blocks_path = get_config().blocks_dir.string();
   validate_and_close();
   const auto fork_db_path = std::filesystem::path{source_blocks_path}
                             / sysio::chain::config::reversible_blocks_dir_name
                             / sysio::chain::config::fork_db_filename;
   BOOST_REQUIRE(std::filesystem::is_regular_file(fork_db_path));

   snapshot_endpoint_server endpoint(snapshot_block_num, snapshot_root_hash, snapshot_path);
   const auto endpoint_url = endpoint.url();
   for (const bool retained_reversible_blocks : {true, false}) {
      BOOST_TEST_CONTEXT("retained_reversible_blocks=" << retained_reversible_blocks) {
         if (!retained_reversible_blocks) {
            drop_reversible_blocks(source_blocks_path);
         }
         fc::temp_directory node_dir;
         sysio::chain::application exe({.enable_resource_monitor = false});
         const auto node_path = node_dir.path().string();
         std::array args{
            chain_plugin_test_program_name,
            snapshot_endpoint_option_name, endpoint_url.c_str(),
            blocks_dir_option_name, source_blocks_path.c_str(),
            config_dir_option_name, node_path.c_str(),
            data_dir_option_name, node_path.c_str(),
         };
         BOOST_CHECK_EQUAL(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()))
                              == sysio::chain::exit_code::SUCCESS,
                           !retained_reversible_blocks);
      }
   }
}

/** A restart refuses state whose auto-fetched snapshot is unverified: here its vote is irreversible but not covered. */
BOOST_FIXTURE_TEST_CASE(chain_plugin_refuses_restart_before_snapshot_attestation_verifies,
                       snapshot_attest_test_support::snapshot_attest_fixture) {
   set_snap_config(snapshot_attest_test_support::single_provider_minimum,
                   snapshot_attest_test_support::test_block_spacing);
   control->abort_block();
   const auto snapshot_block_num = control->head().block_num();
   const auto snapshot_block_id = control->head().id();
   BOOST_REQUIRE_EQUAL(snapshot_block_num, snapshot_attest_test_support::test_block_spacing);

   fc::temp_directory snapshot_dir;
   const auto snapshot_path = snapshot_dir.path() / valid_snapshot_filename;
   const auto snapshot_root_hash = write_chain_plugin_snapshot(*control, snapshot_path);
   produce_block();
   vote_snapshot(snapshot_attest_test_support::producer_account, snapshot_block_id,
                 snapshot_attest_test_support::to_contract_snapshot_hash(snapshot_root_hash));
   const auto vote_block_num = control->head().block_num();
   while (last_irreversible_block_num() < vote_block_num) {
      produce_block();
   }
   // The retained block log ends at the vote block, before any block whose QC claim reaches it.
   BOOST_REQUIRE_EQUAL(last_irreversible_block_num(), vote_block_num);
   const auto source_blocks_path = get_config().blocks_dir.string();
   validate_and_close();
   drop_reversible_blocks(source_blocks_path);

   snapshot_endpoint_server endpoint(snapshot_block_num, snapshot_root_hash, snapshot_path);
   fc::temp_directory node_dir;
   const auto node_path = node_dir.path().string();
   {
      sysio::chain::application exe({.enable_resource_monitor = false});
      const auto endpoint_url = endpoint.url();
      std::array args{
         chain_plugin_test_program_name,
         snapshot_endpoint_option_name, endpoint_url.c_str(),
         blocks_dir_option_name, source_blocks_path.c_str(),
         config_dir_option_name, node_path.c_str(),
         data_dir_option_name, node_path.c_str(),
      };
      BOOST_REQUIRE(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()))
                    == sysio::chain::exit_code::SUCCESS);
      auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();
      plugin.plugin_startup();
      BOOST_REQUIRE_EQUAL(plugin.chain().fork_db_root().block_num(), vote_block_num);
      BOOST_CHECK(plugin.has_pending_snapshot_attestation());
      BOOST_CHECK(!appbase::app().is_quiting());
      plugin.plugin_shutdown();
   }

   BOOST_CHECK(std::filesystem::exists(pending_attestation_marker(node_path)));
   BOOST_CHECK(restart_chain_plugin(source_blocks_path, node_path) != sysio::chain::exit_code::SUCCESS);
}

/**
 * Verification compares the tuple the finalizing vote returned, so it rejects a snapshot whose state differs from the
 * attested one even when the node's own record for the height carries the loaded root hash.
 */
BOOST_FIXTURE_TEST_CASE(
   chain_plugin_rejects_auto_fetched_snapshot_whose_state_differs_from_attestation,
   snapshot_attest_test_support::snapshot_attest_fixture) {
   set_snap_config(snapshot_attest_test_support::single_provider_minimum,
                   snapshot_attest_test_support::test_block_spacing);
   control->abort_block();

   const auto snapshot_block_num = control->head().block_num();
   const auto snapshot_block_id = control->head().id();
   BOOST_REQUIRE_EQUAL(snapshot_block_num, snapshot_attest_test_support::test_block_spacing);

   fc::temp_directory snapshot_dir;
   const auto attested_root_hash =
      write_chain_plugin_snapshot(*control, snapshot_dir.path() / valid_snapshot_filename);
   const auto altered_path = snapshot_dir.path() / altered_snapshot_filename;
   const auto altered_root_hash = write_altered_chain_plugin_snapshot(*control, altered_path);
   BOOST_REQUIRE(altered_root_hash != attested_root_hash);

   produce_block();
   const auto attested_contract_hash =
      snapshot_attest_test_support::to_contract_snapshot_hash(attested_root_hash);
   vote_snapshot(snapshot_attest_test_support::producer_account, snapshot_block_id, attested_contract_hash);
   produce_blocks(attestation_finality_block_count);
   const auto source_blocks_path = get_config().blocks_dir.string();
   // The served snapshot deliberately differs from the independent validator's state.
   skip_validate = true;
   close();
   drop_reversible_blocks(source_blocks_path);

   snapshot_endpoint_server endpoint(snapshot_block_num, altered_root_hash, altered_path);
   fc::temp_directory node_dir;
   const auto node_path = node_dir.path().string();
   {
      sysio::chain::application exe({.enable_resource_monitor = false});
      const auto endpoint_url = endpoint.url();
      std::array args{
         chain_plugin_test_program_name,
         snapshot_endpoint_option_name, endpoint_url.c_str(),
         blocks_dir_option_name, source_blocks_path.c_str(),
         config_dir_option_name, node_path.c_str(),
         data_dir_option_name, node_path.c_str(),
      };
      BOOST_REQUIRE(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()))
                    == sysio::chain::exit_code::SUCCESS);
      auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();

      // Every receipt stays as the network computed it while the node's record takes the loaded root hash.
      const auto altered_contract_hash =
         snapshot_attest_test_support::to_contract_snapshot_hash(altered_root_hash);
      bool record_rewritten = false;
      boost::signals2::scoped_connection rewrite_record = plugin.chain().applied_transaction().connect(
         [&](std::tuple<const sysio::chain::transaction_trace_ptr&, const sysio::chain::packed_transaction_ptr&> t) {
            const auto& trace = std::get<0>(t);
            const bool is_vote = std::ranges::any_of(trace->action_traces, [](const auto& action) {
               return action.act.name == sysio::chain::action_name{snapshot_attest::action_votesnaphash};
            });
            if (is_vote && !record_rewritten) {
               rewrite_recorded_snapshot_hash(plugin.chain(), snapshot_block_num, altered_contract_hash);
               record_rewritten = true;
            }
         });

      BOOST_CHECK_EXCEPTION(plugin.plugin_startup(), sysio::chain::plugin_config_exception,
         [](const auto& error) {
            return error.to_detail_string().find(rejected_attestation_error_fragment) != std::string::npos;
         });
      BOOST_REQUIRE(record_rewritten);
      BOOST_CHECK_EQUAL(read_recorded_snapshot_hash(plugin.chain(), snapshot_block_num), altered_contract_hash);
      BOOST_CHECK(!plugin.has_pending_snapshot_attestation());
      BOOST_CHECK(appbase::app().is_quiting());
   }

   // The rejected state keeps its pending marker, so a plain restart refuses it.
   BOOST_CHECK(std::filesystem::exists(pending_attestation_marker(node_path)));
   BOOST_CHECK(restart_chain_plugin(source_blocks_path, node_path) != sysio::chain::exit_code::SUCCESS);
}

/**
 * A node bootstrapped without retained blocks takes the attested tuple from the blocks it syncs: the attested snapshot
 * verifies, and one whose state differs fails even though the node's record for the height carries the loaded root.
 */
BOOST_AUTO_TEST_CASE(chain_plugin_verifies_auto_fetched_snapshot_from_synced_blocks) {
   for (const auto& [altered, read_mode] : {std::pair{false, "head"}, std::pair{true, "head"},
                                            std::pair{false, "irreversible"}, std::pair{true, "irreversible"}}) {
      BOOST_TEST_CONTEXT("altered=" << altered << ", read-mode=" << read_mode) {
         snapshot_attest_test_support::snapshot_attest_fixture source;
         source.set_snap_config(snapshot_attest_test_support::single_provider_minimum,
                                snapshot_attest_test_support::test_block_spacing);
         source.control->abort_block();
         const auto snapshot_block_num = source.control->head().block_num();
         const auto snapshot_block_id = source.control->head().id();
         BOOST_REQUIRE_EQUAL(snapshot_block_num, snapshot_attest_test_support::test_block_spacing);

         fc::temp_directory snapshot_dir;
         const auto attested_path = snapshot_dir.path() / valid_snapshot_filename;
         const auto attested_root_hash = write_chain_plugin_snapshot(*source.control, attested_path);
         const auto served_path = altered ? snapshot_dir.path() / altered_snapshot_filename : attested_path;
         const auto served_root_hash =
            altered ? write_altered_chain_plugin_snapshot(*source.control, served_path) : attested_root_hash;

         source.produce_block();
         source.vote_snapshot(snapshot_attest_test_support::producer_account, snapshot_block_id,
                              snapshot_attest_test_support::to_contract_snapshot_hash(attested_root_hash));
         source.produce_blocks(attestation_finality_block_count);

         snapshot_endpoint_server endpoint(snapshot_block_num, served_root_hash, served_path);
         fc::temp_directory node_dir;
         sysio::chain::application exe({.enable_resource_monitor = false});
         const auto node_path = node_dir.path().string();
         const auto endpoint_url = endpoint.url();
         std::array args{
            chain_plugin_test_program_name,
            snapshot_endpoint_option_name, endpoint_url.c_str(),
            read_mode_option_name, read_mode,
            config_dir_option_name, node_path.c_str(),
            data_dir_option_name, node_path.c_str(),
         };
         BOOST_REQUIRE(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()))
                       == sysio::chain::exit_code::SUCCESS);
         auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();
         plugin.plugin_startup();
         BOOST_REQUIRE(plugin.has_pending_snapshot_attestation());

         const auto served_contract_hash = snapshot_attest_test_support::to_contract_snapshot_hash(served_root_hash);
         bool record_rewritten = false;
         boost::signals2::scoped_connection rewrite_record = plugin.chain().applied_transaction().connect(
            [&](std::tuple<const sysio::chain::transaction_trace_ptr&,
                           const sysio::chain::packed_transaction_ptr&> t) {
               const auto& trace = std::get<0>(t);
               const bool is_vote = std::ranges::any_of(trace->action_traces, [](const auto& action) {
                  return action.act.name == sysio::chain::action_name{snapshot_attest::action_votesnaphash};
               });
               if (altered && is_vote && !record_rewritten) {
                  rewrite_recorded_snapshot_hash(plugin.chain(), snapshot_block_num, served_contract_hash);
                  record_rewritten = true;
               }
            });

         sync_blocks_from(source, plugin.chain(), snapshot_block_num);
         BOOST_CHECK_EQUAL(read_recorded_snapshot_hash(plugin.chain(), snapshot_block_num), served_contract_hash);
         BOOST_CHECK_EQUAL(record_rewritten, altered);
         BOOST_CHECK(!plugin.has_pending_snapshot_attestation());
         BOOST_CHECK_EQUAL(appbase::app().is_quiting(), altered);
         plugin.plugin_shutdown();
         // The served snapshot may deliberately differ from the independent validator's state.
         source.skip_validate = true;
      }
   }
}

/** A final record carried in the loaded state attests nothing; the missing-attestation sync and grace limits apply. */
BOOST_AUTO_TEST_CASE(chain_plugin_bounds_unfinalized_snapshot_attestation_wait) {
   struct scenario {
      bool caught_up;
      bool grace_exhausted;
   };
   constexpr std::array scenarios{
      scenario{false, true}, scenario{true, false}, scenario{true, true}};
   constexpr auto grace_blocks = snapshot_attest::snapshot_attestation_grace_blocks(
      snapshot_attest_test_support::test_block_spacing);

   for (const auto& [caught_up, grace_exhausted] : scenarios) {
      BOOST_TEST_CONTEXT("caught_up=" << caught_up << ", grace_exhausted=" << grace_exhausted) {
         snapshot_attest_test_support::snapshot_attest_fixture source;
         source.set_snap_config(snapshot_attest_test_support::single_provider_minimum);
         source.control->abort_block();
         const auto snapshot_height = source.control->head().block_num();
         const auto snapshot_block_id = source.control->head().id();
         BOOST_REQUIRE_EQUAL(snapshot_height, snapshot_attest_test_support::test_block_spacing);

         fc::temp_directory snapshot_dir;
         const auto snapshot_path = snapshot_dir.path() / unfinalized_attestation_snapshot_filename;
         const auto honest_hash = write_chain_plugin_snapshot(*source.control, snapshot_path);
         const auto contract_hash = snapshot_attest_test_support::to_contract_snapshot_hash(honest_hash);
         const uint32_t recorded_attestation_height = snapshot_height + 1;
         const auto record_value = fc::raw::pack(std::make_tuple(
            snapshot_height, snapshot_block_id, contract_hash, recorded_attestation_height));
         std::array<char, sysio::chain::kv_pri_key_size> record_key;
         sysio::chain::kv_encode_be64(record_key.data(), snapshot_height);
         // Both controllers carry the record, so the vote below is a no-op on each and their receipts agree.
         for (const auto* control : {source.control.get(), source.validating_node.get()}) {
            auto& store = const_cast<sysio::chain::kv_store&>(control->kv());
            BOOST_REQUIRE(store.insert_row(
               sysio::chain::config::system_account_name, sysio::snapshot_attestation_table_id(),
               sysio::chain::config::system_account_name,
               std::string_view{record_key.data(), record_key.size()},
               std::string_view{record_value.data(), record_value.size()}).has_value());
         }
         const auto forged_hash = write_chain_plugin_snapshot(*source.control, snapshot_path);

         // A real vote for the honest tuple cannot repair the forged final record.
         source.produce_block();
         source.vote_snapshot(snapshot_attest_test_support::producer_account,
                              snapshot_block_id, contract_hash);
         source.produce_block();
         BOOST_REQUIRE(source.get_row_by_id(
            sysio::chain::config::system_account_name, sysio::chain::config::system_account_name,
            sysio::chain::name{snapshot_attest::table_snaprecords}, snapshot_height) == record_value);

         if (grace_exhausted) {
            source.produce_blocks(grace_blocks, true);
         }
         if (caught_up) {
            source.produce_block(fc::time_point::now() - source.control->head().block_time());
         }
         source.produce_blocks(attestation_finality_block_count);
         const auto irreversible = source.control->fork_db_root();
         BOOST_REQUIRE(irreversible.block());
         BOOST_REQUIRE_EQUAL(!sysio::snapshot_attestation_within_grace(
            snapshot_height, irreversible.block_num(), snapshot_attest_test_support::test_block_spacing),
            grace_exhausted);
         BOOST_REQUIRE_EQUAL(fc::time_point::now() - irreversible.block()->timestamp.to_time_point()
                                < fc::seconds(snapshot_caught_up_tolerance_seconds), caught_up);
         const auto source_blocks_path = source.get_config().blocks_dir.string();
         // The endpoint tampering deliberately differs from the independent validator's state.
         source.skip_validate = true;
         source.close();
         drop_reversible_blocks(source_blocks_path);

         snapshot_endpoint_server endpoint(snapshot_height, forged_hash, snapshot_path);
         fc::temp_directory node_dir;
         sysio::chain::application exe({.enable_resource_monitor = false});
         const auto node_path = node_dir.path().string();
         const auto endpoint_url = endpoint.url();
         std::array args{
            chain_plugin_test_program_name,
            snapshot_endpoint_option_name, endpoint_url.c_str(),
            blocks_dir_option_name, source_blocks_path.c_str(),
            config_dir_option_name, node_path.c_str(),
            data_dir_option_name, node_path.c_str(),
         };
         BOOST_REQUIRE(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()))
                       == sysio::chain::exit_code::SUCCESS);
         auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();
         if (caught_up && grace_exhausted) {
            BOOST_CHECK_EXCEPTION(plugin.plugin_startup(), sysio::chain::plugin_config_exception,
               [](const auto& error) {
                  return error.to_detail_string().find(rejected_attestation_error_fragment) != std::string::npos;
               });
            BOOST_CHECK(!plugin.has_pending_snapshot_attestation());
            BOOST_CHECK(appbase::app().is_quiting());
         } else {
            plugin.plugin_startup();
            BOOST_CHECK(plugin.has_pending_snapshot_attestation());
            BOOST_CHECK(!appbase::app().is_quiting());
            plugin.plugin_shutdown();
         }
      }
   }
}

/** Reject an auto-fetched snapshot before startup completes when attestation remains disabled. */
BOOST_FIXTURE_TEST_CASE(
   chain_plugin_rejects_auto_fetched_snapshot_without_enabled_config,
   snapshot_attest_test_support::snapshot_attest_fixture) {
   produce_block();
   control->abort_block();

   const auto snapshot_block_num = control->head().block_num();
   BOOST_REQUIRE_EQUAL(snapshot_block_num, snapshot_attest_test_support::test_block_spacing);

   fc::temp_directory snapshot_dir;
   const auto snapshot_path = snapshot_dir.path() / unconfigured_snapshot_filename;
   const auto snapshot_root_hash = write_chain_plugin_snapshot(*control, snapshot_path);
   extend_block_log_past_snapshot(*this);
   const auto source_blocks_path = get_config().blocks_dir.string();
   validate_and_close();
   drop_reversible_blocks(source_blocks_path);

   snapshot_endpoint_server endpoint(snapshot_block_num, snapshot_root_hash, snapshot_path);
   fc::temp_directory node_dir;
   sysio::chain::application exe({.enable_resource_monitor = false});
   const auto node_path = node_dir.path().string();
   const auto endpoint_url = endpoint.url();
   std::array args{
      chain_plugin_test_program_name,
      snapshot_endpoint_option_name,
      endpoint_url.c_str(),
      blocks_dir_option_name,
      source_blocks_path.c_str(),
      config_dir_option_name,
      node_path.c_str(),
      data_dir_option_name,
      node_path.c_str(),
   };

   BOOST_REQUIRE(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()))
                 == sysio::chain::exit_code::SUCCESS);
   auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();
   BOOST_CHECK_EXCEPTION(
      plugin.plugin_startup(), sysio::chain::plugin_config_exception,
      [](const sysio::chain::plugin_config_exception& error) {
         const auto detail = error.to_detail_string();
         return detail.find(unconfigured_attestation_error_fragment) != std::string::npos
                && detail.find(delete_loaded_chain_state_error_fragment) != std::string::npos;
      });
}

/** Reject endpoint metadata whose loaded head is outside the cadence stored in that snapshot. */
BOOST_FIXTURE_TEST_CASE(
   chain_plugin_rejects_auto_fetched_snapshot_at_unscheduled_height,
   snapshot_attest_test_support::snapshot_attest_fixture) {
   set_snap_config(snapshot_attest_test_support::single_provider_minimum,
                   snapshot_attest_test_support::test_block_spacing);
   produce_block();
   control->abort_block();

   const auto snapshot_block_num = control->head().block_num();
   BOOST_REQUIRE_EQUAL(snapshot_block_num,
                       snapshot_attest_test_support::test_block_spacing + 1);

   fc::temp_directory snapshot_dir;
   const auto snapshot_path = snapshot_dir.path() / unscheduled_snapshot_filename;
   const auto snapshot_root_hash = write_chain_plugin_snapshot(*control, snapshot_path);
   extend_block_log_past_snapshot(*this);
   const auto source_blocks_path = get_config().blocks_dir.string();
   validate_and_close();
   drop_reversible_blocks(source_blocks_path);

   snapshot_endpoint_server endpoint(snapshot_block_num, snapshot_root_hash, snapshot_path);
   fc::temp_directory node_dir;
   sysio::chain::application exe({.enable_resource_monitor = false});
   const auto node_path = node_dir.path().string();
   const auto endpoint_url = endpoint.url();
   std::array args{
      chain_plugin_test_program_name,
      snapshot_endpoint_option_name,
      endpoint_url.c_str(),
      blocks_dir_option_name,
      source_blocks_path.c_str(),
      config_dir_option_name,
      node_path.c_str(),
      data_dir_option_name,
      node_path.c_str(),
   };

   BOOST_REQUIRE(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()))
                 == sysio::chain::exit_code::SUCCESS);
   auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();
   BOOST_CHECK_EXCEPTION(
      plugin.plugin_startup(), sysio::chain::plugin_config_exception,
      [](const sysio::chain::plugin_config_exception& error) {
         const auto detail = error.to_detail_string();
         return detail.find("unscheduled block") != std::string::npos
                && detail.find(delete_loaded_chain_state_error_fragment) != std::string::npos;
      });
}

/** A snapshot cannot buy a longer verification grace by rewriting spacing to its own height. */
BOOST_FIXTURE_TEST_CASE(chain_plugin_caps_grace_for_snapshot_with_rewritten_spacing,
                       snapshot_attest_test_support::snapshot_attest_fixture) {
   set_snap_config(snapshot_attest_test_support::single_provider_minimum);
   constexpr auto snapshot_height = snapshot_attest::default_block_spacing
                                    + snapshot_attest_test_support::test_block_spacing + 1;
   produce_blocks(snapshot_height - control->head().block_num(), true);
   control->abort_block();
   BOOST_REQUIRE_EQUAL(control->head().block_num(), snapshot_height);
   rewrite_snapshot_configuration(*control, fc::raw::pack(std::make_pair(
      snapshot_attest_test_support::single_provider_minimum, snapshot_height)));
   fc::temp_directory snapshot_dir;
   const auto snapshot_path = snapshot_dir.path() / tampered_snapshot_filename;
   const auto snapshot_root_hash = write_chain_plugin_snapshot(*control, snapshot_path);
   constexpr auto capped_grace = snapshot_attest::default_block_spacing / 2;
   produce_blocks(capped_grace, true);
   // Only activate the existing caught-up predicate with wall-clock time; cadence and
   // grace are still counted strictly by block height, never by slots or elapsed time.
   produce_block(fc::time_point::now() - control->head().block_time());
   produce_blocks(attestation_finality_block_count);
   const auto irreversible = control->fork_db_root();
   BOOST_REQUIRE(irreversible.block());
   BOOST_REQUIRE_GE(irreversible.block_num(), snapshot_height + capped_grace);
   BOOST_REQUIRE_LT(irreversible.block_num(), snapshot_height + snapshot_height / 2);
   BOOST_REQUIRE(fc::time_point::now() - irreversible.block()->timestamp.to_time_point()
                 < fc::seconds(snapshot_caught_up_tolerance_seconds));
   const auto source_blocks_path = get_config().blocks_dir.string();
   // Tampering deliberately diverges from the fixture's independent validator.
   skip_validate = true;
   close();
   drop_reversible_blocks(source_blocks_path);

   snapshot_endpoint_server endpoint(snapshot_height, snapshot_root_hash, snapshot_path);
   fc::temp_directory node_dir;
   sysio::chain::application exe({.enable_resource_monitor = false});
   const auto node_path = node_dir.path().string();
   const auto endpoint_url = endpoint.url();
   std::array args{
      chain_plugin_test_program_name,
      snapshot_endpoint_option_name, endpoint_url.c_str(),
      blocks_dir_option_name, source_blocks_path.c_str(),
      config_dir_option_name, node_path.c_str(),
      data_dir_option_name, node_path.c_str(),
   };
   BOOST_REQUIRE(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()))
                 == sysio::chain::exit_code::SUCCESS);
   auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();
   BOOST_CHECK_EXCEPTION(plugin.plugin_startup(), sysio::chain::plugin_config_exception,
      [](const auto& error) {
         return error.to_detail_string().find(rejected_attestation_error_fragment) != std::string::npos;
      });
   const auto spacing = plugin.get_snapshot_attestation_config().block_spacing;
   BOOST_REQUIRE_EQUAL(spacing, snapshot_height);
   BOOST_CHECK(!plugin.has_pending_snapshot_attestation());
   BOOST_CHECK(appbase::app().is_quiting());
}

/** Every malformed loaded configuration reports how to remove unverified state before a restart. */
BOOST_AUTO_TEST_CASE(chain_plugin_rejects_malformed_snapshot_config_with_recovery_guidance) {
   const auto valid_quorum = snapshot_attest_test_support::single_provider_minimum;
   for (const auto& value : {fc::raw::pack(valid_quorum),
                             fc::raw::pack(std::make_pair(valid_quorum, uint32_t{0}))}) {
      snapshot_attest_test_support::snapshot_attest_fixture source;
      source.set_snap_config(valid_quorum);
      source.produce_block();
      source.control->abort_block();
      const auto height = source.control->head().block_num();
      rewrite_snapshot_configuration(*source.control, value);
      fc::temp_directory snapshot_dir;
      const auto snapshot_path = snapshot_dir.path() / tampered_snapshot_filename;
      const auto root_hash = write_chain_plugin_snapshot(*source.control, snapshot_path);
      extend_block_log_past_snapshot(source);
      const auto source_blocks_path = source.get_config().blocks_dir.string();
      source.skip_validate = true;
      source.close();
      drop_reversible_blocks(source_blocks_path);

      snapshot_endpoint_server endpoint(height, root_hash, snapshot_path);
      fc::temp_directory node_dir;
      sysio::chain::application exe({.enable_resource_monitor = false});
      const auto node_path = node_dir.path().string();
      const auto endpoint_url = endpoint.url();
      std::array args{
         chain_plugin_test_program_name,
         snapshot_endpoint_option_name, endpoint_url.c_str(),
         blocks_dir_option_name, source_blocks_path.c_str(),
         config_dir_option_name, node_path.c_str(),
         data_dir_option_name, node_path.c_str(),
      };
      BOOST_REQUIRE(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()))
                    == sysio::chain::exit_code::SUCCESS);
      auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();
      BOOST_CHECK_EXCEPTION(plugin.plugin_startup(), sysio::chain::plugin_config_exception,
         [](const auto& error) {
            return error.to_detail_string().find(delete_loaded_chain_state_error_fragment) != std::string::npos;
         });
   }
}

/** A manual --snapshot is an operator-trusted escape hatch without an attestation schema gate. */
BOOST_AUTO_TEST_CASE(chain_plugin_accepts_trusted_manual_snapshot_without_attestation_table) {
   sysio::testing::tester source(sysio::testing::setup_policy::full);

   sysio::chain::abi_def system_abi;
   const auto* system_account = source.control->find_account_metadata(
      sysio::chain::config::system_account_name);
   BOOST_REQUIRE(system_account != nullptr);
   BOOST_REQUIRE(sysio::chain::abi_serializer::to_abi(system_account->abi,
                                                       system_abi));
   BOOST_REQUIRE(std::none_of(
      system_abi.tables.begin(), system_abi.tables.end(),
      [](const sysio::chain::table_def& table) {
         return table.name == snapshot_attest::table_snaprecords;
      }));
   source.produce_blocks(snapshot_source_block_count);
   source.control->abort_block();
   const auto snapshot_block_num = source.head().block_num();

   fc::temp_directory snapshot_dir;
   const auto snapshot_path = snapshot_dir.path() / snapshot_without_attestation_table_filename;
   auto writer = std::make_shared<sysio::chain::threaded_snapshot_writer>(snapshot_path);
   source.control->write_snapshot(writer);
   // chain_plugin enables root-extension tracking while this system-contract fixture does not.
   // Supply the empty section that a snapshot from a production node always contains.
   writer->write_section<sysio::chain::contract_root_object>([](auto&) {});
   writer->finalize();

   extend_block_log_past_snapshot(source);
   const auto source_blocks_path = source.get_config().blocks_dir.string();
   source.close();

   fc::temp_directory node_dir;
   sysio::chain::application exe({.enable_resource_monitor = false});
   const auto node_path = node_dir.path().string();
   const auto snapshot_path_string = snapshot_path.string();
   std::array args{
      chain_plugin_test_program_name,
      snapshot_option_name,
      snapshot_path_string.c_str(),
      blocks_dir_option_name,
      source_blocks_path.c_str(),
      config_dir_option_name,
      node_path.c_str(),
      data_dir_option_name,
      node_path.c_str(),
   };

   BOOST_REQUIRE(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()))
                 == sysio::chain::exit_code::SUCCESS);
   auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();
   plugin.plugin_startup();
   BOOST_CHECK_GE(plugin.chain().head().block_num(), snapshot_block_num);
   BOOST_CHECK(!plugin.has_pending_snapshot_attestation());
   BOOST_CHECK(!appbase::app().is_quiting());
   plugin.plugin_shutdown();
}

/** Snapshot replay must capture a governance change from the retained block log at startup. */
BOOST_FIXTURE_TEST_CASE(snapshot_attestation_startup_config_follows_snapshot_replay,
                       snapshot_attest_test_support::snapshot_attest_fixture) {
   set_snap_config(snapshot_attest_test_support::single_provider_minimum);
   control->abort_block();
   fc::temp_directory snapshot_dir;
   const auto snapshot_path = snapshot_dir.path() / valid_snapshot_filename;
   write_chain_plugin_snapshot(*control, snapshot_path);
   const auto terminate_block = std::to_string(control->head().block_num() + 1);

   constexpr uint32_t updated_spacing = 19;
   produce_block();
   set_snap_config(snapshot_attest_test_support::single_provider_minimum, updated_spacing);
   produce_blocks(attestation_finality_block_count);
   const auto source_blocks_path = get_config().blocks_dir.string();
   validate_and_close();

   fc::temp_directory node_dir;
   const auto node_path = node_dir.path().string();
   const auto snapshot_path_string = snapshot_path.string();
   std::array args{
      chain_plugin_test_program_name,
      snapshot_option_name, snapshot_path_string.c_str(),
      blocks_dir_option_name, source_blocks_path.c_str(),
      config_dir_option_name, node_path.c_str(),
      data_dir_option_name, node_path.c_str(),
   };
   {
      sysio::chain::application exe({.enable_resource_monitor = false});
      BOOST_REQUIRE(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data()))
                    == sysio::chain::exit_code::SUCCESS);
      auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();
      plugin.plugin_startup();
      BOOST_CHECK_EQUAL(plugin.get_snapshot_attestation_config().block_spacing, updated_spacing);
      BOOST_CHECK_EQUAL(sysio::read_snapshot_attestation_config(plugin.chain().kv()).block_spacing,
                        updated_spacing);
      BOOST_CHECK(!appbase::app().is_quiting());
      plugin.plugin_shutdown();
   }

   // A deliberate replay stop must still exit successfully, without exposing partial startup state.
   fc::temp_directory stopped_node_dir;
   const auto stopped_node_path = stopped_node_dir.path().string();
   std::vector<const char*> stopped_args(args.begin(), args.end());
   stopped_args.insert(stopped_args.end(), {
      terminate_at_block_option_name, terminate_block.c_str(),
      truncate_at_block_option_name, terminate_block.c_str(),
   });
   const auto config_option = std::find(stopped_args.begin(), stopped_args.end(), config_dir_option_name);
   const auto data_option = std::find(stopped_args.begin(), stopped_args.end(), data_dir_option_name);
   *(config_option + 1) = stopped_node_path.c_str();
   *(data_option + 1) = stopped_node_path.c_str();
   sysio::chain::application stopped_exe({.enable_resource_monitor = false});
   BOOST_REQUIRE(stopped_exe.init<sysio::chain_plugin>(stopped_args.size(), const_cast<char**>(stopped_args.data()))
                 == sysio::chain::exit_code::SUCCESS);
   BOOST_CHECK(stopped_exe.exec() == sysio::chain::exit_code::SUCCESS);
   BOOST_CHECK(appbase::app().is_quiting());
}

/** Verify snapshot endpoint registration and removal of endpoint-specific resource knobs. */
BOOST_AUTO_TEST_CASE(chain_plugin_snapshot_endpoint_option_registration) {
   sysio::chain::application exe({.enable_resource_monitor = false});
   sysio::chain_plugin plugin;
   boost::program_options::options_description cli;
   boost::program_options::options_description cfg;
   boost::program_options::options_description options;
   plugin.set_program_options(cli, cfg);
   options.add(cli).add(cfg);

   const auto endpoint_url = node_http_ports.next_loopback_url();
   std::array arguments{
      chain_plugin_test_program_name,
      "--snapshot-endpoint", endpoint_url.c_str(),
   };
   boost::program_options::variables_map variables;
   boost::program_options::store(
      boost::program_options::parse_command_line(arguments.size(), const_cast<char**>(arguments.data()), options),
      variables);
   boost::program_options::notify(variables);

   BOOST_CHECK_EQUAL(variables.at("snapshot-endpoint").as<std::string>(), endpoint_url);
   BOOST_CHECK(options.find_nothrow("snapshot-endpoint-additional-ca-file", false) != nullptr);
   BOOST_CHECK(options.find_nothrow("snapshot-endpoint-additional-ca-path", false) != nullptr);
   BOOST_CHECK(options.find_nothrow("snapshot-endpoint-proxy", false) != nullptr);

   constexpr std::array removed_options{
      "snapshot-endpoint-connect-timeout-ms",
      "snapshot-endpoint-header-timeout-ms",
      "snapshot-endpoint-idle-timeout-ms",
      "snapshot-endpoint-total-timeout-ms",
      "snapshot-endpoint-max-download-size-mb",
      "snapshot-endpoint-min-disk-free-mb",
   };
   for (const auto* option_name : removed_options) {
      BOOST_CHECK(options.find_nothrow(option_name, false) == nullptr);
   }
}

/** Process-wide transport fallbacks remain unambiguous after caller option sets are aggregated. */
BOOST_AUTO_TEST_CASE(outbound_http_global_option_registration) {
   namespace bpo = boost::program_options;
   bpo::options_description global;
   bpo::options_description ethereum;
   bpo::options_description solana;
   bpo::options_description debugging;
   bpo::options_description signing;
   bpo::options_description snapshot;
   bpo::options_description alert_monitor;
   bpo::options_description options;

   sysio::outbound_http::add_global_transport_program_options(global);
   sysio::outbound_http::add_transport_program_options(
      ethereum,
      {"outpost-ethereum-additional-ca-file", "outpost-ethereum-additional-ca-path", "outpost-ethereum-proxy"},
      "Ethereum RPC");
   sysio::outbound_http::add_transport_program_options(
      solana,
      {"outpost-solana-additional-ca-file", "outpost-solana-additional-ca-path", "outpost-solana-proxy"},
      "Solana RPC");
   sysio::outbound_http::add_transport_program_options(
      debugging,
      {"ext-debugging-additional-ca-file", "ext-debugging-additional-ca-path", "ext-debugging-proxy"},
      "external-debugging");
   sysio::outbound_http::add_transport_program_options(
      signing,
      {"http-client-additional-ca-file", "http-client-additional-ca-path", "http-client-proxy"},
      "shared KIOD/signing");
   sysio::outbound_http::add_transport_program_options(
      snapshot,
      {"snapshot-endpoint-additional-ca-file", "snapshot-endpoint-additional-ca-path", "snapshot-endpoint-proxy"},
      "snapshot endpoint");
   sysio::outbound_http::add_transport_program_options(
      alert_monitor,
      {"alert-monitor-additional-ca-file", "alert-monitor-additional-ca-path", "alert-monitor-proxy"},
      "alert monitor");
   options.add(global).add(ethereum).add(solana).add(debugging).add(signing).add(snapshot).add(alert_monitor);

   const auto proxy_url = node_http_ports.next_loopback_url();
   std::array arguments{
      chain_plugin_test_program_name,
      "--outbound-http-additional-ca-file", "/tmp/wire-global-ca.pem",
      "--outbound-http-additional-ca-path", "/tmp/wire-global-ca",
      "--outbound-http-proxy", proxy_url.c_str(),
      "--outpost-solana-additional-ca-file", "/tmp/wire-solana-ca.pem",
   };
   bpo::variables_map variables;
   bpo::store(
      bpo::parse_command_line(arguments.size(), const_cast<char**>(arguments.data()), options),
      variables);
   bpo::notify(variables);

   BOOST_CHECK_EQUAL(
      variables.at("outbound-http-additional-ca-file").as<std::filesystem::path>(),
      std::filesystem::path("/tmp/wire-global-ca.pem"));
   BOOST_CHECK_EQUAL(
      variables.at("outbound-http-additional-ca-path").as<std::filesystem::path>(),
      std::filesystem::path("/tmp/wire-global-ca"));
   BOOST_CHECK_EQUAL(
      variables.at("outbound-http-proxy").as<std::string>(),
      proxy_url);

   const auto solana_options =
      sysio::outbound_http::read_transport_options(
         variables,
         {"outpost-solana-additional-ca-file", "outpost-solana-additional-ca-path", "outpost-solana-proxy"});
   BOOST_REQUIRE(solana_options.additional_ca_file);
   BOOST_CHECK_EQUAL(*solana_options.additional_ca_file, std::filesystem::path("/tmp/wire-solana-ca.pem"));
   BOOST_REQUIRE(solana_options.additional_ca_path);
   BOOST_CHECK_EQUAL(*solana_options.additional_ca_path, std::filesystem::path("/tmp/wire-global-ca"));
   BOOST_REQUIRE(solana_options.proxy);
   BOOST_CHECK_EQUAL(*solana_options.proxy, proxy_url);
}

/** Verify that the snapshot response-size limit rejects zero and overflow before connecting. */
BOOST_AUTO_TEST_CASE(chain_plugin_snapshot_endpoint_option_validation) {
   constexpr std::array invalid_options{
      std::pair{"chain-state-db-size-mb", "0"},
      std::pair{"chain-state-db-size-mb", "17592186044416"},
   };

   for (const auto& [option_name, option_value] : invalid_options) {
      BOOST_TEST_CONTEXT(option_name << '=' << option_value) {
         BOOST_CHECK(initialize_with_snapshot_size_limit(option_name, option_value) != sysio::chain::exit_code::SUCCESS);
      }
   }
}

#ifdef SYSIO_SYS_VM_OC_RUNTIME_ENABLED
/** Verify the default SYS VM OC whitelist when the OC runtime is compiled into this build. */
BOOST_AUTO_TEST_CASE(chain_plugin_default_sys_vm_oc_whitelist) {
   fc::temp_directory  tmp;
   sysio::chain::application exe({
      .enable_resource_monitor = false
   });

   auto tmp_path = tmp.path().string();
   std::array          args = {
       chain_plugin_test_program_name, config_dir_option_name, tmp_path.c_str(),
       data_dir_option_name, tmp_path.c_str(),
   };

   BOOST_CHECK(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data())) == sysio::chain::exit_code::SUCCESS);
   auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();

   BOOST_CHECK(plugin.chain().is_sys_vm_oc_whitelisted(sysio::chain::name{"wire"}));
   BOOST_CHECK(plugin.chain().is_sys_vm_oc_whitelisted(sysio::chain::name{"core.wire"}));
   BOOST_CHECK(plugin.chain().is_sys_vm_oc_whitelisted(sysio::chain::name{"xs.wire"}));
   BOOST_CHECK(!plugin.chain().is_sys_vm_oc_whitelisted(sysio::chain::name{"vault"}));
   BOOST_CHECK(!plugin.chain().is_sys_vm_oc_whitelisted(sysio::chain::name{"xs"}));
   BOOST_CHECK(!plugin.chain().is_sys_vm_oc_whitelisted(sysio::chain::name{""}));
}

/** Verify command-line overrides for the SYS VM OC whitelist on builds that include the OC runtime. */
BOOST_AUTO_TEST_CASE(chain_plugin_sys_vm_oc_whitelist) {
   fc::temp_directory  tmp;
   sysio::chain::application exe({
      .enable_resource_monitor = false
   });

   auto tmp_path = tmp.path().string();
   std::array          args = {
      chain_plugin_test_program_name, "--sys-vm-oc-whitelist", "hello", config_dir_option_name,
      tmp_path.c_str(), data_dir_option_name, tmp_path.c_str(),
  };

   BOOST_CHECK(exe.init<sysio::chain_plugin>(args.size(), const_cast<char**>(args.data())) == sysio::chain::exit_code::SUCCESS);
   auto& plugin = appbase::app().get_plugin<sysio::chain_plugin>();
   BOOST_CHECK(plugin.chain().is_sys_vm_oc_whitelisted(sysio::chain::name{"hello"}));
   BOOST_CHECK(plugin.chain().is_sys_vm_oc_whitelisted(sysio::chain::name{"xs.hello"}));
   BOOST_CHECK(!plugin.chain().is_sys_vm_oc_whitelisted(sysio::chain::name{"wire"}));
}
#endif
