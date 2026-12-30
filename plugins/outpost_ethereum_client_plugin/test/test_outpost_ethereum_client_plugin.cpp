#include <gsl-lite/gsl-lite.hpp>

#include <boost/test/unit_test.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/process/v1/io.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <iomanip>
#include <limits>
#include <map>
#include <memory>
#include <thread>
#include <optional>
#include <set>
#include <sstream>
#include <vector>

#include <fc/crypto/ethereum/ethereum_types.hpp>
#include <fc/crypto/ethereum/ethereum_utils.hpp>
#include <fc/crypto/hex.hpp>
#include <fc/crypto/keccak256.hpp>
#include <fc/crypto/signer.hpp>
#include <fc/network/ethereum/ethereum_client.hpp>
#include <fc/network/ethereum/ethereum_abi.hpp>
#include <fc/network/ethereum/ethereum_rlp_encoder.hpp>
#include <fc/network/ethereum/ethereum_transaction_policy.hpp>
#include <fc/network/http/http_client.hpp>
#include <fc/network/json_rpc/json_rpc_client.hpp>
#include <fc/string.hpp>
#include <fc/task/deadline.hpp>
#include <magic_enum/magic_enum.hpp>

#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/types.hpp>
#include <sysio/signature_provider_manager_plugin/signature_provider_manager_plugin.hpp>
#include <fc-test/build_info.hpp>
#include <fc-test/execution_api_strictness.hpp>
#include <fc-test/crypto_utils.hpp>
#include "startup_rpc_server.hpp"

#include <sysio/outpost_ethereum_client_plugin.hpp>
#include <sysio/outpost_ethereum_client_plugin/outpost_ethereum_client.hpp>
#include <sysio/opp/opp.hpp>
#include <sysio/opp/opp.pb.h>

#include <secp256k1_recovery.h>

using namespace std::literals;

using namespace fc::crypto;
using namespace fc::crypto::ethereum;
using namespace fc::network::ethereum;
namespace eth = fc::network::ethereum;

using namespace fc::test;

using sysio::signature_provider_manager_plugin;

namespace {
/* RLP encoding test data 01 */
std::pair<std::string, std::string> test_str_01{"test123", "c88774657374313233"};

/* RLP vector of encoding tests */
std::vector<std::pair<std::string, std::string>> test_str_pairs{
   test_str_01
};

std::string test_tx_01_sig{"setNumber(uint256)"};
std::vector<std::string> test_tx_01_sig_params{"60"};
std::string test_tx_01_sig_encoded{"3fb5c1cb000000000000000000000000000000000000000000000000000000000000003c"};

/* RLP tx 01 */
eip1559_tx test_tx_01{
   .chain_id = 31337,
   .nonce = 13,
   .max_priority_fee_per_gas = 2000000000,
   .max_fee_per_gas = 2000101504,
   .gas_limit = 0x18c80,
   .to = to_address("5FbDB2315678afecb367f032d93F642f64180aa3"),
   .value = 0,
   .data = fc::from_hex(test_tx_01_sig_encoded),
   .access_list = {}
};

/* RLP Encoded result of `test_tx_01` */
std::vector<std::uint8_t> test_tx_01_unsigned_result{
   0x02, 0xf8, 0x4e, 0x82, 0x7a, 0x69, 0x0d, 0x84, 0x77, 0x35, 0x94, 0x00,
   0x84, 0x77, 0x37, 0x20, 0x80, 0x83, 0x01, 0x8c, 0x80, 0x94, 0x5f, 0xbd,
   0xb2, 0x31, 0x56, 0x78, 0xaf, 0xec, 0xb3, 0x67, 0xf0, 0x32, 0xd9, 0x3f,
   0x64, 0x2f, 0x64, 0x18, 0x0a, 0xa3, 0x80, 0xa4, 0x3f, 0xb5, 0xc1, 0xcb,
   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
   0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x3c, 0xc0
};

std::string test_tx_01_r      = "93166a3ed10a4050dce7261c4ca8bcba16a1731117c453a326a1742c959b33f0";
std::string test_tx_01_s      = "7c17a232cd69ce93f21a30579a2a94309b2d71918043134b4c5df5788078a0e4";
fc::uint256 test_tx_01_v      = 0;
std::string test_tx_01_result =
   "02f84e827a690d8477359400847737208083018c80945fbdb2315678afecb367f032d93f642f64180aa380a43fb5c1cb000000000000000000000000000000000000000000000000000000000000003cc0";

}

namespace {

namespace bp = boost::process;
std::string program_name{"test_outpost_ethereum_client_plugin"};
/**
 * Sig provider tester app resources
 */
struct sig_provider_tester {

   appbase::scoped_app app{};

   sysio::signature_provider_manager_plugin& plugin() { return app->get_plugin<signature_provider_manager_plugin>(); }
};

/**
 * Creates a tester/app scoped instance
 *
 * @tparam args additional args to pass to `scoped_app`
 * @return `unique_ptr<sig_provider_tester>`
 */

// Overload that accepts a vector of strings for arguments
std::unique_ptr<sig_provider_tester> create_app(const std::vector<std::string>& args) {
   auto tester = std::make_unique<sig_provider_tester>();

   // Build argv as vector<char*> pointing to the underlying string buffers
   std::vector<char*> argv;
   argv.reserve(args.size() + 1);
   argv.push_back(program_name.data()); // program name
   for (auto& s : args) {
      argv.push_back(const_cast<char*>(s.c_str()));
   }

   BOOST_CHECK(tester->app->initialize<sysio::signature_provider_manager_plugin>(argv.size(), argv.data()));

   return tester;
}

template <typename... Args>
   requires((std::same_as<std::decay_t<Args>, std::string>) && ...)
std::unique_ptr<sig_provider_tester> create_app(Args&&... extra_args) {
   std::vector<std::string> args_vec = {std::forward<Args>(extra_args)...};
   return create_app(args_vec);
}

constexpr std::string_view test_contract_abi_counter_json_file_01 = "ethereum-abi-counter-01.json";
using namespace fc::network::ethereum;
auto counter_abi_filename = fc::test::get_test_fixtures_path() / std::filesystem::path(test_contract_abi_counter_json_file_01);
auto counter_abis = [](){return fc::network::ethereum::abi::parse_contracts(std::filesystem::path(counter_abi_filename.generic_string()));};

struct ethereum_contract_test_counter_client : fc::network::ethereum::ethereum_contract_client {

   ethereum_contract_tx_fn<fc::variant, fc::uint256> set_number;
   ethereum_contract_call_fn<fc::variant> get_number;
   ethereum_contract_test_counter_client(const ethereum_client_ptr& client,
                                         const address_compat_type& contract_address_compat)
      : ethereum_contract_client(client, contract_address_compat, counter_abis()),
   set_number(create_tx<fc::variant, fc::uint256>(get_abi("setNumber"))),
   get_number(create_call<fc::variant>(get_abi("number"))) {

   };
};

}

namespace {

constexpr std::string_view opp_abi_fixture = "ethereum-abi-opp-current.json";
constexpr std::string_view opp_inbound_abi_fixture = "ethereum-abi-opp-inbound-current.json";
constexpr std::string_view hex_prefix = "0x";
/// keccak256("publishOutboundEnvelope(uint32,bytes[])")[0..4).
constexpr std::string_view publish_outbound_envelope_selector = "002f9ec9";
/// `publishOutboundEnvelope(7, [0x01, 0x0203])` as ethers encodes it: the selector, the epoch, the array's offset,
/// its length, each element's offset, then each element's length and right-padded bytes.
constexpr std::string_view publish_outbound_envelope_sample_call =
   "002f9ec9"
   "0000000000000000000000000000000000000000000000000000000000000007"
   "0000000000000000000000000000000000000000000000000000000000000040"
   "0000000000000000000000000000000000000000000000000000000000000002"
   "0000000000000000000000000000000000000000000000000000000000000040"
   "0000000000000000000000000000000000000000000000000000000000000080"
   "0000000000000000000000000000000000000000000000000000000000000001"
   "0100000000000000000000000000000000000000000000000000000000000000"
   "0000000000000000000000000000000000000000000000000000000000000002"
   "0203000000000000000000000000000000000000000000000000000000000000";
/// Event topics of OPP's outbound events, written out (ethers' `id` of each signature).
constexpr std::string_view outbound_message_topic =
   "895af6fa873e9be57d6f5d8441a24dcd8c8095b9ee95d71f00f22ee8b4d54874";
constexpr std::string_view opp_envelope_topic =
   "e93b186dfb145614c1bb2c64e844f7211236c8c919656e5e745d6cdb6260d887";
constexpr std::string_view outbound_epoch_finalized_topic =
   "6d56e08ad3eb28d90a0927caa9bfff03a2cf834d458f0ca06be1080cd1dd53c5";
/// The outbound chain from the zero word after folding in `0x01`, then `0x0203`, as ethers computes
/// `keccak256(head || keccak256(message))`.
constexpr std::string_view chain_after_first_sample  =
   "da3ec3047785a8790d22651e9558633c8f3e4b1944915624d08722693b7a37be";
constexpr std::string_view chain_after_second_sample =
   "4420cc3bec4a75f279448346041195f3a1bce41b942ae95adde502b63e1253ce";
constexpr std::string_view test_opp_address = "5FbDB2315678afecb367f032d93F642f64180aa3";
const std::string latest_slot_test_rpc_url = startup_test::unused_url();
constexpr std::string_view latest_slot_test_entry_id = "latest-slot-test";
constexpr std::string_view latest_slot_test_private_key =
   "0xac0974bec39a17e36ba4a6b4d238ff944bacb478cbed5efcae784d7bf4f2ff80";
constexpr std::string_view latest_slot_test_public_key =
   "0x8318535b54105d4a7aae60c08fc45f9687181b4fdfc625bd1a753fa7397fed7535"
   "47f11ca8696646f2f3acb08e31016afac23e630c5d11f59f61fef57b0d2aa5";
constexpr size_t evm_abi_word_bytes = 32;
constexpr size_t hex_chars_per_byte = 2;
constexpr size_t evm_abi_word_hex_chars = evm_abi_word_bytes * hex_chars_per_byte;
constexpr size_t evm_function_selector_bytes = 4;
constexpr size_t evm_address_bytes = 20;
constexpr size_t evm_address_hex_chars = evm_address_bytes * hex_chars_per_byte;
constexpr size_t evm_function_selector_hex_chars = evm_function_selector_bytes * hex_chars_per_byte;
/// The offset word that opens a lone dynamic value's ABI encoding: its tail starts one word in.
constexpr uint64_t single_dynamic_value_offset_bytes = evm_abi_word_bytes;
/// The offset of `OutboundMessage`'s `message`, after the static `chainHash` word and the offset itself.
constexpr uint64_t outbound_message_data_offset_bytes = 2 * evm_abi_word_bytes;
constexpr uint64_t test_outpost_chain_code = 1;
constexpr uint32_t test_evm_chain_id = 31337;
constexpr uint32_t test_wire_epoch = 7;
constexpr uint32_t test_stale_wire_epoch = test_wire_epoch - 1;
constexpr uint32_t test_different_wire_epoch = test_wire_epoch + 1;
constexpr int64_t test_rpc_deadline_seconds = 1;
constexpr size_t over_cap_envelope_bytes = sysio::OPP_MAX_ENVELOPE_BYTES + 1;
constexpr char malformed_envelope_byte = static_cast<char>(0xff);
constexpr char oversized_envelope_fill_byte = static_cast<char>(0x01);
/// The outbound fixtures' chain state: the published cursor, and the epoch finalized after it.
constexpr uint64_t test_cursor_message_end   = 3;
constexpr uint64_t test_first_message_block  = 60;
constexpr uint64_t test_published_block      = 70;
constexpr uint64_t test_finalized_timestamp  = 1'700'000'000'000;

// ── Whole-envelope `epochIn` fixtures ────────────────────────────────────
constexpr std::string_view test_opp_inbound_address = "e7f1725E7734CE288F8367e1Bb143E90bb3F0512";
/// keccak256("epochIn(uint32,bytes)")[0..4).
constexpr std::string_view epoch_in_selector = "004e356a";
/// keccak256("epochIn(uint32,uint16,uint16,uint32,bytes)")[0..4) — the retired chunked form.
constexpr std::string_view retired_chunked_epoch_in_selector = "c3e558bc";
/// keccak256("epochIn(bytes)")[0..4) — the retired single-transaction form.
constexpr std::string_view retired_single_bytes_epoch_in_selector = "cfae3118";
constexpr size_t epoch_in_input_count = 2;
/// The digest consensus settled on, a digest that diverges from it, and the
/// zero word the outpost reports for a relay that never delivered.
constexpr std::string_view settled_digest_word =
   "1111111111111111111111111111111111111111111111111111111111111111";
constexpr std::string_view divergent_digest_word =
   "2222222222222222222222222222222222222222222222222222222222222222";
constexpr std::string_view zero_digest_word =
   "0000000000000000000000000000000000000000000000000000000000000000";
/// A mid-size envelope — large enough that a chunked relay would have split it.
constexpr size_t mid_envelope_bytes = 20'000;
/// `derive_buffered_gas_limit` applies a ×1.2 buffer, so a policy pinned at
/// EIP-7825's per-transaction cap rejects any estimate above 13 981 013.
constexpr uint64_t under_cap_gas_estimate = 13'000'000;
constexpr uint64_t under_cap_buffered_gas_limit = 15'600'000;
constexpr uint64_t over_cap_gas_estimate = 14'000'000;
/// A policy ceiling below EIP-7825's cap, to prove the floor follows the policy.
constexpr uint64_t below_cap_policy_gas_limit = 9'000'000;

/// JSON-RPC error code anvil/geth report for a reverted call.
constexpr int contract_revert_rpc_code = 3;
/// JSON-RPC parse error: the node never executed the call, so nothing on chain changed.
constexpr int json_rpc_parse_error_code = -32700;
/// The server error geth answers a read pinned to a block it does not have yet
/// with ("header not found") — what a load-balanced backend behind the one that
/// confirmed the relay's transaction returns.
constexpr int              unknown_block_rpc_code    = -32000;
constexpr std::string_view unknown_block_rpc_message = "header not found";

/// JSON-RPC's invalid-params code, and the refusal a geth-backed hoodi endpoint
/// answered every `eth_call` with on 2026-10-29 while the relay sent its
/// calldata without the `0x` prefix.
constexpr int              invalid_params_rpc_code    = -32602;
constexpr std::string_view malformed_calldata_message =
   "invalid argument 0: json: cannot unmarshal hex string without 0x prefix into Go struct field "
   "TransactionArgs.data of type hexutil.Bytes";

/// A one-address custom error the client has no reading for — the same shape as
/// `AccessManagedUnauthorized(address)`, a different selector.
constexpr std::string_view unrelated_address_error_selector = "dca69e67";
/// Any address that is not this relay's signer, for the revert naming a different operator.
constexpr std::string_view test_other_operator_address = "0x00000000000000000000000000000000deadbeef";

/** ABI-encode a one-address custom error the way a node returns it in `error.data`. */
std::string encode_address_revert(std::string_view selector, std::string_view address_hex) {
   std::string_view address = address_hex;
   if (address.starts_with("0x") || address.starts_with("0X")) address.remove_prefix(2);
   return "0x" + std::string(selector) + std::string(64 - address.size(), '0') + std::string(address);
}

/** Build a controllable endpoint on a registry-issued port. */
startup_test::rpc_server chain_id_rpc_server(std::string result_json = "\"0x7a69\"") {
   return startup_test::rpc_server{std::move(result_json)};
}

/** Build the canonical named Ethereum signature-provider test spec. */
std::string named_ethereum_signature_provider(std::string name = "signer-a",
                                              std::string chain_kind = "ethereum") {
   return name + "," + chain_kind + ",ethereum," + std::string(latest_slot_test_public_key) +
          ",KEY:" + std::string(latest_slot_test_private_key);
}

/** Build a provider with Ethereum targeting but a valid non-Ethereum key type. */
std::string ethereum_target_with_wire_key_provider() {
   const auto fixture = fc::test::load_keygen_fixture("wire", 1);
   return fc::crypto::to_signature_provider_spec(
      "signer-a",
      fc::crypto::chain_kind_ethereum,
      fixture.chain_key_type,
      fixture.public_key,
      fc::test::to_private_key_spec(fixture.private_key));
}

/** Initialize the complete outpost plugin with the supplied configuration arguments. */
void initialize_outpost_plugin(const std::vector<std::string>& configuration_arguments,
                               const std::function<void(sysio::outpost_ethereum_client_plugin&)>& check = {}) {
   appbase::scoped_app test_application{};
   std::vector<std::string> arguments{"test_outpost_ethereum_client_plugin"};
   arguments.insert(arguments.end(), configuration_arguments.begin(), configuration_arguments.end());

   std::vector<char*> argv;
   argv.reserve(arguments.size());
   for (auto& argument : arguments) {
      argv.emplace_back(argument.data());
   }

   BOOST_REQUIRE(test_application->initialize<sysio::outpost_ethereum_client_plugin>(argv.size(), argv.data()));
   auto& plugin = test_application->get_plugin<sysio::outpost_ethereum_client_plugin>();
   if (check) check(plugin);
}

/** Poll with a bounded test deadline; discovery itself has no cumulative retry limit. */
bool wait_for_client(sysio::outpost_ethereum_client_plugin& plugin, const std::string& id,
                     std::chrono::seconds timeout = std::chrono::seconds(5)) {
   const auto end = std::chrono::steady_clock::now() + timeout;
   while (std::chrono::steady_clock::now() < end) {
      if (auto entry = plugin.get_client(id); entry && entry->client) return true;
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
   }
   return false;
}

auto load_abi_fixture(std::string_view filename) {
   auto path = fc::test::get_test_fixtures_path() / std::filesystem::path(filename);
   return fc::network::ethereum::abi::parse_contracts(std::filesystem::path(path.generic_string()));
}

/// Encode an unsigned integer as one 32-byte Ethereum ABI word.
std::string abi_word(uint64_t value) {
   std::ostringstream stream;
   stream << std::hex << std::setfill('0') << std::setw(evm_abi_word_hex_chars) << value;
   return stream.str();
}

/// Encode the raw return bytes for the `dispatchSpill(uint32)` view — four
/// static outputs, so the words are simply concatenated with no offset table.
std::string encode_dispatch_spill_result(bool     tipped,
                                         uint16_t dispatched,
                                         bool     complete,
                                         bool     finalized) {
   return std::string(hex_prefix) + abi_word(tipped ? 1 : 0) + abi_word(dispatched) +
          abi_word(complete ? 1 : 0) + abi_word(finalized ? 1 : 0);
}

/// Encode the raw return bytes for a single-`bytes32` view.
std::string encode_word_result(std::string_view word) {
   BOOST_REQUIRE_EQUAL(word.size(), evm_abi_word_hex_chars);
   return std::string(hex_prefix) + std::string(word);
}

/// Encode the raw return bytes for the single-output `nextEpochIndex()` view.
std::string encode_next_epoch_index_result(uint32_t next_epoch_index) {
   return std::string(hex_prefix) + abi_word(next_epoch_index);
}

/// ABI-encode one address as the single word an `address` getter returns.
std::string encode_address_word(std::string_view address_hex) {
   std::string_view address = address_hex;
   if (address.starts_with("0x") || address.starts_with("0X")) address.remove_prefix(2);
   return std::string(hex_prefix) + std::string(evm_abi_word_hex_chars - address.size(), '0') +
          std::string(address);
}

/// One `epochIn` invocation as the stubbed typed wrapper observed it.
struct observed_delivery_call {
   uint32_t    epoch_index;
   std::string envelope_hex;
   uint64_t    gas_budget;
};

/// The head block the scripted chain reports when a tick starts; each
/// confirmed call lands one block later.
constexpr uint64_t test_head_block = 100;
/// The block the outbound fixtures' epochs are finalized in, so that the head is the first block of seat 0's turn
/// to publish.
constexpr uint64_t test_tip_block =
   test_head_block - sysio::outpost_ethereum_client_detail::PUBLICATION_FINALIZER_BLOCKS;
/// Blocks in one seat's turn to publish.
constexpr uint64_t publication_turn_blocks = sysio::outpost_ethereum_client_detail::PUBLICATION_TURN_BLOCKS;
/// Fee RPC answers for the scripted chain: a 10 wei tip over a 45 wei base
/// fee, so the derived `max_fee_per_gas` is 100 wei and the policy's
/// total-cost term never binds under the maximum policy.
constexpr std::string_view test_priority_fee_hex = "0xa";
constexpr std::string_view test_base_fee_hex     = "0x2d";
/// The same fees as numbers: the tip, and the `2 * base + tip` fee cap derived from them.
constexpr uint64_t test_scripted_tip     = 10;
constexpr uint64_t test_scripted_max_fee = 100;
/// The JSON-RPC error code the scripted node refuses a transaction with (geth's invalid-input code).
constexpr int test_refused_send_rpc_code = -32000;

/// The block parameter a read pinned to `block` carries.
std::string pinned_block_hex(uint64_t block) { return format_rpc_quantity(fc::uint256{block}); }

/// `word` with the `0x` prefix.
std::string prefixed(std::string_view word) { return std::string(hex_prefix) + std::string(word); }

/// Encode `getFinalizedOutbound(uint32)`'s five static words.
std::string encode_finalized_outbound_result(std::string_view end_hash, uint64_t message_end, uint64_t timestamp_ms,
                                             uint64_t first_message_block, uint64_t published_block) {
   return std::string(hex_prefix) + std::string(end_hash) + abi_word(message_end) + abi_word(timestamp_ms) +
          abi_word(first_message_block) + abi_word(published_block);
}

/// The record `getFinalizedOutbound` answers for an epoch never finalized: all zeros.
std::string encode_unfinalized_outbound_result() {
   return encode_finalized_outbound_result(std::string(evm_abi_word_hex_chars, '0'), 0, 0, 0, 0);
}

/// Encode `publishedOutboundCursor()`'s two static words.
std::string encode_outbound_cursor_result(std::string_view chain_hash, uint64_t message_end) {
   return std::string(hex_prefix) + std::string(chain_hash) + abi_word(message_end);
}

/// `outboundEnvelopes(uint32)` returns `(uint32 epochIndex, uint64 emittedAt, bytes32 checksum)`.
std::string encode_outbound_record_result(uint64_t epoch, const fc::sha256& checksum) {
   constexpr uint64_t emitted_at = 1'700'000'000;
   return std::string(hex_prefix) + abi_word(epoch) + abi_word(emitted_at) + checksum.str();
}

/// The record `outboundEnvelopes` answers for an epoch with none: all zeros.
std::string encode_absent_outbound_record_result() { return encode_outbound_record_result(0, fc::sha256{}); }

/// The checksum OPP records for an envelope it publishes: the `keccak256` of its bytes.
fc::sha256 published_checksum(const std::vector<char>& envelope) {
   return fc::sha256(sysio::outpost_ethereum_client_detail::envelope_digest_word(envelope));
}

/// One `bytes` value's ABI tail: its length word, then the bytes right-padded to whole words.
std::string abi_bytes_tail(const std::vector<char>& bytes) {
   auto data_hex = bytes.empty() ? std::string{} : fc::to_hex(bytes.data(), static_cast<uint32_t>(bytes.size()));
   data_hex.append((evm_abi_word_hex_chars - (data_hex.size() % evm_abi_word_hex_chars)) % evm_abi_word_hex_chars, '0');
   return abi_word(bytes.size()) + data_hex;
}

/// An OPP event log as a node returns it, at `block`.
fc::variant opp_log(uint64_t block, const std::vector<std::string>& topics, std::string data_hex,
                    uint32_t log_index = 0) {
   fc::variants topic_variants;
   for (const auto& topic : topics) topic_variants.emplace_back(topic);
   return fc::mutable_variant_object("address", std::string(hex_prefix) + std::string(test_opp_address))(
      "topics", std::move(topic_variants))("data", std::string(hex_prefix) + std::move(data_hex))(
      "blockNumber", pinned_block_hex(block))("logIndex", format_rpc_quantity(fc::uint256{log_index}));
}

/// An `OutboundMessage(messageIndex, chainHash, message)` log.
fc::variant outbound_message_log(uint64_t block, uint64_t index, std::string_view chain_hash,
                                 const std::vector<char>& message, uint32_t log_index = 0) {
   return opp_log(block, {std::string(hex_prefix) + std::string(outbound_message_topic),
                          std::string(hex_prefix) + abi_word(index)},
                  std::string(chain_hash) + abi_word(outbound_message_data_offset_bytes) + abi_bytes_tail(message),
                  log_index);
}

/// The `OutboundEpochFinalized(epochIndex, firstMessage, messageEnd, endHash, timestampMs)` log of the call that
/// finalized `epoch` in `block`.
fc::variant outbound_epoch_finalized_log(uint64_t block, uint32_t epoch, uint64_t first_message, uint64_t message_end,
                                         std::string_view end_hash, uint64_t timestamp_ms = test_finalized_timestamp) {
   return opp_log(block, {prefixed(outbound_epoch_finalized_topic), prefixed(abi_word(epoch))},
                  abi_word(first_message) + abi_word(message_end) + std::string(end_hash) + abi_word(timestamp_ms));
}

/// An `OPPEnvelope(data)` log.
fc::variant opp_envelope_log(uint64_t block, const std::vector<char>& envelope) {
   return opp_log(block, {std::string(hex_prefix) + std::string(opp_envelope_topic)},
                  abi_word(single_dynamic_value_offset_bytes) + abi_bytes_tail(envelope));
}

/// A receipt block number with a leading zero, which the execution API does not allow.
constexpr auto non_canonical_block_quantity = "0x01";
/// Event topics of the `OPPInbound` events a delivery receipt carries —
/// `keccak256` of each signature, written out so the tests pin the client's own
/// hashing rather than restate it.
constexpr std::string_view epoch_delivery_topic =
   "cafc00e7c35f462868d78e8228850e885bd0870978967c446c6bb67122a3fb28";
constexpr std::string_view epoch_consensus_topic =
   "a77ed82a4a8c2f7b412630e92b1c8f59e6645b05820a8b0ed43ae5fac990491c";
constexpr std::string_view epoch_dispatch_progressed_topic =
   "1aaaa8b219dd84dddbfc5836221ae6ca620f0ec0711a5fb907846becfacc9500";
constexpr std::string_view epoch_complete_topic =
   "e784b22f2061de501b77364cab02ee109528afe4ddc8d423d076f6b49021b58e";
/// Selectors of the `epochIn` refusals the relay classifies, written out the
/// same way (`keccak256(signature)[0..4]`).
constexpr std::string_view dispatch_underfunded_selector         = "e76ff350";
constexpr std::string_view finalize_underfunded_selector         = "4a1faa63";
constexpr std::string_view handler_gas_exhausted_selector        = "a117d554";
constexpr std::string_view non_sequential_epoch_selector         = "fa7d07a0";
constexpr std::string_view operator_already_delivered_selector   = "208216ac";
constexpr std::string_view not_active_operator_selector          = "abc01454";
constexpr std::string_view digest_mismatch_selector              = "40d6b4cd";
constexpr std::string_view outbound_epoch_not_published_selector = "33ec9123";
/// `keccak256` of the empty byte string, pinning `envelope_digest_word`.
constexpr std::string_view keccak256_of_empty =
   "c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470";
/// A group of three: a strict majority is two.
constexpr uint32_t test_group_size = 3;
constexpr uint32_t test_majority   = test_group_size / 2 + 1;
/// A policy ceiling under what a full-cap envelope needs, for the refusal to build on it.
constexpr uint64_t undeliverable_policy_gas_limit = 2'000'000;
/// wire-ethereum `OPPInbound.FinalizeOutboundGasFloor`: the gas the outpost needs left to close an epoch's
/// outbound envelope.
constexpr uint64_t outpost_finalize_gas_floor = 300'000;
/// One ether, for the total-cost ceiling.
constexpr uint64_t one_ether_wei = 1'000'000'000'000'000'000ULL;
constexpr uint64_t hundred_gwei  = 100'000'000'000ULL;

/// The head block's timestamp on the scripted chain.
constexpr uint64_t test_head_timestamp = 1'700'000'000;
/// How far the scripted chain's finalized block trails its head: two blocks
/// and 24 seconds, the shape of a local anvil with one slot per epoch.
constexpr uint64_t test_finalized_lag_blocks  = 2;
constexpr uint64_t test_finalized_lag_seconds = 24;

/// How the scripted node answers one `eth_sendRawTransaction`.
enum class scripted_send {
   /// Accepted: the node reports the hash of the bytes and holds them.
   accepted,
   /// Refused with a JSON-RPC error, as a replacement that does not raise every fee enough is.
   refused,
   /// Refused as already known: the backend the send reaches holds the bytes.
   already_known,
   /// Accepted and held, but the response is lost on the way back.
   response_lost
};

/// The receipt the scripted chain reports for a call that landed in `block`.
fc::variant landed_receipt(uint64_t block, std::string_view status = "0x1") {
   return fc::mutable_variant_object("status", std::string(status))("blockNumber", pinned_block_hex(block))(
      "logs", fc::variants{});
}

/// How the scripted node fails the `eth_getLogs` calls past `scripted_rpc::log_queries_before_outage`.
enum class scripted_log_outage {
   /// Refused at once, as a node that drops the request.
   refused,
   /// Held until the caller's deadline passes, then failed as the transport fails a request it ran out of time
   /// for.
   stalled,
};

/// The chain-level RPCs the relay issues outside the typed wrappers
/// (`eth_blockNumber`, the fee pair, the head and finalized blocks, and what
/// the journal settle reads and sends), answered from a script so the real
/// client never dials its dead endpoint for them. Anything else still does, and
/// fails loudly.
struct scripted_rpc {
   fc::uint256 head_block{test_head_block};
   size_t      block_number_reads = 0;
   uint64_t    finalized_lag_blocks  = test_finalized_lag_blocks;
   uint64_t    finalized_lag_seconds = test_finalized_lag_seconds;
   /// `eth_getTransactionReceipt` answers by hash; any other hash has none.
   std::map<std::string, fc::variant> receipts;
   /// Hashes `eth_getTransactionByHash` knows.
   std::set<std::string> known_hashes;
   /// `eth_getTransactionCount` at `latest`, at `pending`, and at any other
   /// block (the read confirmation's).
   fc::uint256 latest_nonce{0};
   fc::uint256 pending_nonce{0};
   fc::uint256 settled_nonce{0};
   /// Run on every `eth_getTransactionCount` at `latest`, which only the journal's settle reads: what the chain does
   /// while the relay settles its journal.
   std::function<void()> on_latest_nonce_read;
   /// The base fee every scripted block reports.
   std::string base_fee_hex{test_base_fee_hex};
   /// The tip `eth_maxPriorityFeePerGas` reports.
   std::string priority_fee_hex{test_priority_fee_hex};
   /// `keccak256` of every raw transaction sent, in order, accepted or not.
   std::vector<std::string> sent_hashes;
   /// Per send, in order, how the node answers; sends past the end are accepted.
   std::vector<scripted_send> send_outcomes;
   /// The logs `eth_getLogs` filters by address, event topic and block range.
   std::vector<fc::variant> logs;
   /// Every `eth_getLogs` filter, in order, but those for `OutboundEpochFinalized` alone.
   std::vector<fc::variant_object> log_filters;
   /// Every `eth_getLogs` filter for `OutboundEpochFinalized` alone, in order: what the publication turns read. They
   /// are kept out of `log_filters`, and out of any outage, so cases about the message and envelope logs count and
   /// fail only those.
   std::vector<fc::variant_object> finalization_log_filters;
   /// How many `eth_getLogs` calls the node answers before an outage leaves the rest unanswered; unset, it answers
   /// every one.
   std::optional<size_t> log_queries_before_outage;
   /// How the outage fails the calls it leaves unanswered.
   scripted_log_outage log_outage = scripted_log_outage::refused;

   /// Record that the transaction `hash` at `nonce` landed in `block`: its
   /// receipt appears and the signer's counts move past its nonce.
   void land(const std::string& hash, uint64_t nonce, uint64_t block, std::string_view status = "0x1") {
      receipts[hash] = landed_receipt(block, status);
      latest_nonce   = std::max(latest_nonce, fc::uint256{nonce + 1});
      pending_nonce  = std::max(pending_nonce, latest_nonce);
   }

   /// The block the reads at the default read confirmation are made at: the
   /// finalized block, which is fresher than 12 confirmations here.
   uint64_t settled_block() const { return head_block.convert_to<uint64_t>() - finalized_lag_blocks; }
};

class scripted_ethereum_client final : public ethereum_client {
public:
   scripted_ethereum_client(const fc::crypto::signature_provider_ptr& provider, ethereum_transaction_policy policy,
                            std::shared_ptr<scripted_rpc> script)
      : ethereum_client(provider, std::variant<std::string, fc::url>{std::string(latest_slot_test_rpc_url)},
                        std::move(policy))
      , _script(std::move(script)) {}

   /// Every request is held to what geth parses before it is answered, so a
   /// shape only anvil accepts fails here rather than on a real network.
   fc::variant execute(const std::string& method, const fc::variant& params) override {
      fc::test::execution_api::require_conformant(method, params);
      if (const auto scripted = answer(method, params)) return *scripted;
      return ethereum_client::execute(method, params);
   }
   fc::variant execute_idempotent(const std::string& method, const fc::variant& params) override {
      fc::test::execution_api::require_conformant(method, params);
      if (const auto scripted = answer(method, params)) return *scripted;
      return ethereum_client::execute_idempotent(method, params);
   }

private:
   std::optional<fc::variant> answer(const std::string& method, const fc::variant& params) {
      const auto first_param = [&]() { return params.get_array().front().as_string(); };
      if (method == "eth_blockNumber") {
         ++_script->block_number_reads;
         return fc::variant(format_rpc_quantity(_script->head_block));
      }
      if (method == "eth_maxPriorityFeePerGas") return fc::variant(_script->priority_fee_hex);
      if (method == "eth_getBlockByNumber") {
         const bool finalized = first_param() == eth::to_string(block_tag_t::finalized);
         const auto number    = finalized ? fc::uint256{_script->head_block - _script->finalized_lag_blocks}
                                          : _script->head_block;
         const auto timestamp = finalized ? test_head_timestamp - _script->finalized_lag_seconds : test_head_timestamp;
         return fc::variant(fc::mutable_variant_object("baseFeePerGas", _script->base_fee_hex)(
            "number", format_rpc_quantity(number))("timestamp", format_rpc_quantity(fc::uint256{timestamp})));
      }
      if (method == "eth_getTransactionReceipt") {
         const auto receipt = _script->receipts.find(first_param());
         return receipt == _script->receipts.end() ? fc::variant() : receipt->second;
      }
      if (method == "eth_getTransactionByHash") {
         const auto hash = first_param();
         return _script->known_hashes.contains(hash) ? fc::variant(fc::mutable_variant_object("hash", hash))
                                                     : fc::variant();
      }
      if (method == "eth_getTransactionCount") {
         const auto block = params.get_array().at(1).as_string();
         if (block == eth::to_string(block_tag_t::latest) && _script->on_latest_nonce_read) {
            _script->on_latest_nonce_read();
         }
         const auto count = block == eth::to_string(block_tag_t::pending) ? _script->pending_nonce
                            : block == eth::to_string(block_tag_t::latest) ? _script->latest_nonce
                                                                           : _script->settled_nonce;
         return fc::variant(format_rpc_quantity(count));
      }
      if (method == "eth_getLogs") {
         const auto& filter = params.get_array().front().get_object();
         // A topic position is one topic or an OR-array of them; the client sends either.
         const auto& wanted = filter["topics"].get_array().front();
         const auto& only   = wanted.is_array() && wanted.get_array().size() == 1 ? wanted.get_array().front() : wanted;
         const bool  finalization_only =
            only.is_string() && fc::to_lower(only.as_string()) == prefixed(outbound_epoch_finalized_topic);
         (finalization_only ? _script->finalization_log_filters : _script->log_filters).push_back(filter);
         if (!finalization_only && _script->log_queries_before_outage &&
             _script->log_filters.size() > *_script->log_queries_before_outage) {
            if (_script->log_outage == scripted_log_outage::stalled) {
               // The real transport holds a request no longer than the caller's scoped deadline.
               const auto deadline = fc::task::current_deadline();
               FC_ASSERT(deadline.has_value(), "a stalled eth_getLogs needs the caller's deadline to run out");
               std::this_thread::sleep_for(std::chrono::microseconds((*deadline - fc::time_point::now()).count()));
               FC_THROW_EXCEPTION(fc::timeout_exception, "the scripted node held eth_getLogs past the deadline");
            }
            FC_THROW_EXCEPTION(fc::timeout_exception, "the scripted node did not answer eth_getLogs");
         }
         const auto from    = parse_rpc_quantity(filter["fromBlock"], "fromBlock");
         const auto to      = parse_rpc_quantity(filter["toBlock"], "toBlock");
         const auto address = fc::to_lower(filter["address"].as_string());
         std::set<std::string> topics;
         const auto& first_position = filter["topics"].get_array().front();
         if (first_position.is_array()) {
            for (const auto& topic : first_position.get_array()) topics.insert(fc::to_lower(topic.as_string()));
         } else {
            topics.insert(fc::to_lower(first_position.as_string()));
         }
         fc::variants matching;
         for (const auto& log : _script->logs) {
            const auto& entry = log.get_object();
            const auto  block = parse_rpc_quantity(entry["blockNumber"], "blockNumber");
            if (fc::to_lower(entry["address"].as_string()) != address) continue;
            if (!topics.contains(fc::to_lower(entry["topics"].get_array().front().as_string()))) continue;
            if (block < from || block > to) continue;
            matching.push_back(log);
         }
         return fc::variant(std::move(matching));
      }
      if (method == "eth_sendRawTransaction") {
         const auto raw  = first_param();
         const auto hash = "0x" + fc::crypto::keccak256::hash(std::span<const uint8_t>(fc::from_hex(raw))).str();
         const auto send = _script->sent_hashes.size();
         _script->sent_hashes.push_back(hash);
         const auto outcome =
            send < _script->send_outcomes.size() ? _script->send_outcomes[send] : scripted_send::accepted;
         if (outcome == scripted_send::refused) {
            throw fc::network::json_rpc::json_rpc_error(test_refused_send_rpc_code,
                                                        "replacement transaction underpriced");
         }

         _script->known_hashes.insert(hash);
         if (outcome == scripted_send::already_known) {
            throw fc::network::json_rpc::json_rpc_error(test_refused_send_rpc_code, "already known");
         }
         if (outcome == scripted_send::response_lost) {
            FC_THROW_EXCEPTION(fc::timeout_exception, "the scripted send's response was lost");
         }
         return fc::variant(hash);
      }
      return std::nullopt;
   }

   std::shared_ptr<scripted_rpc> _script;
};

/// Encode the raw return bytes for the `pendingConsensusForDigest(bytes32)`
/// view — three static outputs, concatenated.
std::string encode_pending_consensus_result(uint32_t next_epoch, uint32_t agreeing, uint32_t group_size) {
   return std::string(hex_prefix) + abi_word(next_epoch) + abi_word(agreeing) + abi_word(group_size);
}

/// One receipt log entry as a node returns it.
fc::variant receipt_log(std::string_view address, const std::vector<std::string>& topics, std::string data_hex) {
   fc::variants topic_variants;
   for (const auto& topic : topics) topic_variants.emplace_back(topic);
   return fc::mutable_variant_object("address", std::string(address))("topics", std::move(topic_variants))(
      "data", std::string(hex_prefix) + std::move(data_hex));
}

fc::variant epoch_delivery_log(std::string_view address, uint32_t epoch, std::string_view operator_hex,
                               std::string_view digest_word) {
   return receipt_log(address, {prefixed(epoch_delivery_topic), prefixed(abi_word(epoch)),
                                encode_address_word(operator_hex)},
                      std::string(digest_word));
}
fc::variant epoch_consensus_log(std::string_view address, uint32_t epoch, std::string_view digest_word,
                                uint32_t count) {
   return receipt_log(address, {prefixed(epoch_consensus_topic), prefixed(abi_word(epoch))},
                      std::string(digest_word) + abi_word(count));
}
fc::variant epoch_dispatch_progressed_log(std::string_view address, uint32_t epoch, uint16_t dispatched) {
   return receipt_log(address, {prefixed(epoch_dispatch_progressed_topic), prefixed(abi_word(epoch))},
                      abi_word(dispatched));
}
fc::variant epoch_complete_log(std::string_view address, uint32_t epoch) {
   return receipt_log(address, {prefixed(epoch_complete_topic)}, abi_word(epoch));
}

/// A node's refusal of `epochIn` with one of the contract's custom errors: the
/// execution-reverted code and the selector followed by `words` zero words.
fc::network::json_rpc::json_rpc_error epoch_in_refusal(std::string_view selector, size_t words) {
   std::string data = prefixed(selector);
   for (size_t i = 0; i < words; ++i) data += abi_word(0);
   return fc::network::json_rpc::json_rpc_error(contract_revert_rpc_code, "execution reverted", fc::variant(data));
}

/// A node's refusal of a read pinned to a block it has not seen yet — a
/// load-balanced backend behind the one that confirmed the relay's call.
fc::network::json_rpc::json_rpc_error unknown_block_refusal() {
   return fc::network::json_rpc::json_rpc_error(unknown_block_rpc_code, std::string(unknown_block_rpc_message));
}

/// A node's refusal of the read's parameters: the same answer on every retry.
fc::network::json_rpc::json_rpc_error malformed_calldata_refusal() {
   return fc::network::json_rpc::json_rpc_error(invalid_params_rpc_code, std::string(malformed_calldata_message));
}

/// `getOutboundCut(uint64)` returns `(bytes32 endHash, uint64 messageEnd, uint64 firstMessageBlock)`.
std::string encode_outbound_cut_result(std::string_view end_hash, uint64_t message_end, uint64_t first_message_block) {
   return std::string(hex_prefix) + std::string(end_hash) + abi_word(message_end) + abi_word(first_message_block);
}

/// One `uint` view result.
std::string encode_uint_result(uint64_t value) { return std::string(hex_prefix) + abi_word(value); }

/// The gas the stubbed publication is signed with.
constexpr uint64_t test_publication_gas = 1'000'000;

/// What a stubbed OPP answers, and every publication sent to it. Reads at the read confirmation's block and at
/// any other block (the head, or a receipt's) are answered apart where the two can differ.
struct scripted_opp {
   /// `getFinalizedOutbound` per epoch at the read confirmation; an epoch without one reads as never finalized.
   std::map<uint32_t, std::string> finalized;
   /// `getFinalizedOutbound` per epoch at any other block; an epoch without one reads as at the read confirmation.
   std::map<uint32_t, std::string> head_finalized;
   uint32_t                        settled_latest_published = 0;
   uint32_t                        head_latest_published    = 0;
   uint32_t                        latest_finalized         = 0;
   uint64_t                        cuts_assigned            = 0;
   /// `getOutboundCut` of each early-closed envelope waiting for an epoch, in order.
   std::vector<std::string>        waiting_cuts;
   uint64_t                        open_first_block         = 0;
   std::string cursor = encode_outbound_cursor_result(std::string(evm_abi_word_hex_chars, '0'), 0);
   /// Every publication sent: the epoch, and the messages as hex. Each one is the latest published at the head
   /// from then on.
   std::vector<std::pair<uint32_t, std::vector<std::string>>> publications;
   /// The block every `getFinalizedOutbound` read was pinned to.
   std::vector<block_number_or_tag_t>                          finalized_read_blocks;
   /// `outboundEnvelopes` per epoch at the read confirmation; an epoch without one, or a read at any other block,
   /// reads as no record.
   std::map<uint32_t, std::string>                             envelope_records;
   /// The block every `outboundEnvelopes` read was pinned to.
   std::vector<block_number_or_tag_t>                          envelope_record_read_blocks;
   /// Thrown by the publication stub before anything is signed, when set.
   std::optional<fc::network::json_rpc::json_rpc_error>        publication_refusal;
   /// Publications (1-based) whose receipt wait runs out: the stub signs and records them and throws the timeout,
   /// and the head does not show them published.
   std::set<size_t>                                            unconfirmed_publications;
   /// A publication only reads pinned at or after its block see: the block, and the epoch it published.
   std::optional<std::pair<uint64_t, uint32_t>>                later_publication;

   /// Record `epoch` finalized at the read confirmation, and as the latest finalized from then on.
   void finalize(uint32_t epoch, std::string_view end_hash, uint64_t message_end, uint64_t published_block = 0) {
      finalized[epoch] = encode_finalized_outbound_result(end_hash, message_end, test_finalized_timestamp,
                                                          test_first_message_block, published_block);
      latest_finalized = std::max(latest_finalized, epoch);
   }

   /// Record `checksum` as the digest of the envelope published for `epoch`, at the read confirmation.
   void record_publication(uint32_t epoch, const fc::sha256& checksum) {
      envelope_records[epoch] = encode_outbound_record_result(epoch, checksum);
   }
};

/// Replace every `opp` view and the publication with answers from `script` over the scripted chain. The stubs
/// hold `script` by address, so it must outlive `opp`'s use.
void stub_opp(sysio::opp_contract_client& opp, scripted_opp& script, const std::shared_ptr<scripted_rpc>& rpc,
              const std::shared_ptr<sysio::ethereum_client_entry_t>& entry) {
   auto*      raw     = &script;
   const auto settled = [rpc](const block_number_or_tag_t& block) {
      return block == block_number_or_tag_t{pinned_block_hex(rpc->settled_block())};
   };
   opp.finalized_outbound = [raw, settled](const block_number_or_tag_t& block, uint32_t& epoch) {
      raw->finalized_read_blocks.push_back(block);
      if (!settled(block)) {
         if (const auto record = raw->head_finalized.find(epoch); record != raw->head_finalized.end()) {
            return fc::variant(record->second);
         }
      }
      const auto record = raw->finalized.find(epoch);
      return fc::variant(record == raw->finalized.end() ? encode_unfinalized_outbound_result() : record->second);
   };
   opp.latest_outbound_epoch = [raw, settled](const block_number_or_tag_t& block) {
      uint32_t published = settled(block) ? raw->settled_latest_published : raw->head_latest_published;
      if (raw->later_publication && std::holds_alternative<std::string>(block) &&
          parse_rpc_quantity(fc::variant(std::get<std::string>(block)), "block") >= raw->later_publication->first) {
         published = std::max(published, raw->later_publication->second);
      }
      return fc::variant(encode_uint_result(published));
   };
   opp.published_outbound_cursor = [raw](const block_number_or_tag_t&) { return fc::variant(raw->cursor); };
   opp.latest_finalized_outbound_epoch = [raw](const block_number_or_tag_t&) {
      return fc::variant(encode_uint_result(raw->latest_finalized));
   };
   opp.outbound_cuts_assigned = [raw](const block_number_or_tag_t&) {
      return fc::variant(encode_uint_result(raw->cuts_assigned));
   };
   opp.outbound_cut_count = [raw](const block_number_or_tag_t&) {
      return fc::variant(encode_uint_result(raw->cuts_assigned + raw->waiting_cuts.size()));
   };
   opp.outbound_cut = [raw](const block_number_or_tag_t&, uint64_t& cut) {
      const bool waiting = cut > raw->cuts_assigned && cut <= raw->cuts_assigned + raw->waiting_cuts.size();
      return fc::variant(waiting ? raw->waiting_cuts[cut - raw->cuts_assigned - 1]
                                 : encode_outbound_cut_result(std::string(evm_abi_word_hex_chars, '0'), 0, 0));
   };
   opp.open_envelope_first_block = [raw](const block_number_or_tag_t&) {
      return fc::variant(encode_uint_result(raw->open_first_block));
   };
   opp.outbound_envelopes = [raw, settled](const block_number_or_tag_t& block, uint32_t& epoch) {
      raw->envelope_record_read_blocks.push_back(block);
      const auto record = settled(block) ? raw->envelope_records.find(epoch) : raw->envelope_records.end();
      return fc::variant(record == raw->envelope_records.end() ? encode_absent_outbound_record_result()
                                                               : record->second);
   };
   // Signed at the node's pending nonce and landed in a fresh block, as the journaled call is.
   opp.publish_outbound_envelope = [raw, rpc, entry](uint32_t& epoch, fc::variants& messages, fc::time_point,
                                                     sysio::ethereum_submission& submission) -> sysio::epoch_in_receipt {
      if (raw->publication_refusal) throw *raw->publication_refusal;
      std::vector<std::string> hex;
      for (const auto& message : messages) hex.push_back(message.as_string());
      raw->publications.emplace_back(epoch, std::move(hex));
      const bool unconfirmed = raw->unconfirmed_publications.contains(raw->publications.size());
      if (!unconfirmed) raw->head_latest_published = std::max(raw->head_latest_published, epoch);
      const auto       nonce = rpc->pending_nonce;
      const eip1559_tx transaction{.chain_id                 = test_evm_chain_id,
                                   .nonce                    = nonce,
                                   .max_priority_fee_per_gas = test_scripted_tip,
                                   .max_fee_per_gas          = test_scripted_max_fee,
                                   .gas_limit                = test_publication_gas,
                                   .to                       = fc::crypto::ethereum::to_address(std::string(test_opp_address)),
                                   .value                    = 0,
                                   .data                     = {},
                                   .access_list              = {}};
      const auto signed_tx = entry->client->sign_transaction(transaction, "publishOutboundEnvelope");
      submission           = sysio::ethereum_submission{
                   .purpose     = sysio::submission_purpose::publish,
                   .epoch_index = epoch,
                   .transaction = transaction,
                   .attempts    = {{.tx_hash = signed_tx.tx_hash,
                                    .fees    = {.max_priority_fee_per_gas = fc::uint256{test_scripted_tip},
                                                .max_fee_per_gas          = fc::uint256{test_scripted_max_fee}},
                                    .raw_hex = signed_tx.raw_hex}},
                   .state       = sysio::submission_state::pending,
                   .landed_at   = std::nullopt,
      };
      if (unconfirmed) {
         rpc->known_hashes.insert(signed_tx.tx_hash);
         rpc->pending_nonce = std::max(rpc->pending_nonce, fc::uint256{nonce + 1});
         FC_THROW_EXCEPTION(fc::timeout_exception, "scripted receipt wait for publication {} ran out",
                            raw->publications.size());
      }
      const uint64_t block = rpc->head_block.convert_to<uint64_t>() + raw->publications.size();
      rpc->land(signed_tx.tx_hash, nonce.convert_to<uint64_t>(), block);
      return sysio::epoch_in_receipt{.tx_hash = signed_tx.tx_hash, .block_number = fc::uint256{block}, .logs = {}};
   };
}

/// The `batchOpGroups` slot the stubbed OPPInbound authorizes for the epoch it takes next.
constexpr uint64_t test_group_index = 2;

/// The address seated at `seat` of the stubbed group when the relay is not: one no signer holds.
std::string peer_operator_address(uint64_t seat) {
   constexpr uint64_t peer_address_base = 0xa000;
   return prefixed(abi_word(peer_address_base + seat).substr(evm_abi_word_hex_chars - evm_address_hex_chars));
}

/// The group a stubbed OPPInbound authorizes to relay the epoch it takes next, and the relay's seat in it: what
/// decides whose turn it is to publish a waiting outbound epoch.
struct scripted_roster {
   uint32_t                next_epoch  = test_different_wire_epoch;
   uint32_t                group_size  = test_group_size;
   bool                    mapped      = true;
   /// The relay's seat; `std::nullopt` leaves it out of the group.
   std::optional<uint32_t> own_seat    = 0;
   /// The relay's signer address, set once the relay is built.
   std::string             relay_address;
   /// Every `pendingConsensus` and `batchOpGroups` read.
   size_t                  consensus_reads = 0;
   size_t                  seat_reads      = 0;
};

/// Replace `inbound`'s roster views with answers from `roster`, which must outlive `inbound`'s use.
void stub_roster(sysio::opp_inbound_contract_client& inbound, scripted_roster& roster) {
   auto* raw = &roster;
   inbound.pending_consensus = [raw](const block_number_or_tag_t&) {
      ++raw->consensus_reads;
      return fc::variant(encode_pending_consensus_result(raw->next_epoch, 0, raw->group_size));
   };
   inbound.authorized_group_index_for = [raw](const block_number_or_tag_t&, uint32_t& epoch) {
      BOOST_CHECK_EQUAL(epoch, raw->next_epoch);
      return fc::variant(std::string(hex_prefix) + abi_word(test_group_index) + abi_word(raw->mapped ? 1 : 0));
   };
   inbound.batch_op_groups = [raw](const block_number_or_tag_t&, uint64_t& group, uint64_t& seat) {
      ++raw->seat_reads;
      BOOST_CHECK_EQUAL(group, test_group_index);
      BOOST_REQUIRE_LT(seat, raw->group_size);
      const auto holder = raw->own_seat == seat ? raw->relay_address : peer_operator_address(seat);
      return fc::variant(encode_address_word(holder) + abi_word(0));
   };
}

/// Harness binding a real `outpost_ethereum_client` to a stubbed OPPInbound
/// wrapper over a scripted chain.
///
/// `ethereum_client::get_contract` caches one typed wrapper per address, so a
/// wrapper materialized here is the SAME object the client resolves in its
/// constructor — replacing its `std::function` members intercepts every RPC at
/// the typed callable boundary. The stubbed `epochIn` confirms in a fresh block
/// each time and answers with a receipt the case scripts; every view records
/// the block it was pinned to.
struct whole_envelope_delivery_fixture {
   ~whole_envelope_delivery_fixture() {
      outpost.reset();
      opp.reset();
      inbound.reset();
      tester.reset();
      appbase::application::reset_app_singleton();
   }

   std::unique_ptr<sig_provider_tester>                tester;
   std::shared_ptr<scripted_rpc>                       rpc;
   std::shared_ptr<sysio::ethereum_client_entry_t>     entry;
   std::vector<fc::network::ethereum::abi::contract>   abis;
   std::shared_ptr<sysio::opp_inbound_contract_client> inbound;
   std::unique_ptr<sysio::outpost_ethereum_client>     outpost;
   /// OPP, once `attach_opp` gives the relay one: what it answers and what was published to it.
   std::string                                         opp_address;
   std::shared_ptr<sysio::opp_contract_client>         opp;
   scripted_opp                                        opp_script;
   /// The group taking turns to publish a waiting outbound epoch, and the relay's seat in it.
   scripted_roster                                     roster;

   /// Every `epochIn` that confirmed.
   std::vector<observed_delivery_call> delivery_calls;
   /// The budget of every `epochIn` attempt, refused ones included.
   std::vector<uint64_t>               attempted_budgets;
   /// The receipt deadline of every `epochIn` attempt, refused ones included.
   std::vector<fc::time_point>         attempted_deadlines;
   /// Per attempt, in order, a refusal the stub throws instead of confirming;
   /// attempts past the end confirm.
   std::vector<std::optional<fc::network::json_rpc::json_rpc_error>> refusals;
   /// Run when the stub refuses an attempt (0-based), before it throws: what
   /// the chain did that the refusal reveals.
   std::function<void(size_t)> on_refusal;
   /// Per `dispatchSpill` read attempt, in order, an error the stub throws
   /// instead of answering — a backend that cannot serve the pinned block yet.
   /// Attempts past the end answer. A refused attempt consumes no response.
   std::vector<std::optional<fc::network::json_rpc::json_rpc_error>> spill_read_refusals;
   size_t                              next_epoch_reads    = 0;
   size_t                              spill_reads         = 0;
   /// Every `dispatchSpill` read attempt, refused ones included.
   size_t                              spill_read_attempts = 0;
   size_t                              settlement_reads = 0;
   size_t                              consensus_reads  = 0;
   /// The block parameter of every stubbed view read, in order.
   std::vector<std::string>            read_blocks;
   /// The digest every `pendingConsensusForDigest` read asked about.
   std::vector<std::string>            consensus_digests;

   /// Responses the stubbed `nextEpochIndex` view returns, one per read; the
   /// last one repeats. The default is an outpost on the delivered epoch.
   std::vector<std::string> next_epoch_index_responses{encode_next_epoch_index_result(test_wire_epoch)};
   /// Responses the stubbed `dispatchSpill` view returns, one per read in
   /// order; the last one repeats. The default is the never-tipped cursor.
   std::vector<std::string> spill_responses{encode_dispatch_spill_result(false, 0, false, false)};
   /// Responses the stubbed `epochDeliveries(epoch, self)` view returns, one
   /// per read; the last repeats. The default: nothing recorded on the first
   /// read, a record on every read after it (the delivery landed).
   std::vector<std::string> own_delivery_responses{encode_word_result(zero_digest_word),
                                                   encode_word_result(settled_digest_word)};
   /// Response the stubbed `pendingEpochHash` view returns.
   std::string pending_hash_response = encode_word_result(settled_digest_word);
   /// Response the stubbed `pendingConsensusForDigest` view returns. The
   /// default: this relay alone has delivered.
   std::string consensus_response = encode_pending_consensus_result(test_wire_epoch, 1, test_group_size);
   /// An error the stubbed `pendingConsensusForDigest` view throws instead of answering.
   std::optional<fc::network::json_rpc::json_rpc_error> consensus_refusal;
   /// Receipt logs per confirmed call, in order; the last repeats. The default
   /// is the delivery record alone. `std::nullopt` entries use the default.
   std::vector<std::optional<fc::variants>> receipt_logs;
   /// Wall-clock the FIRST stubbed `epochIn` burns before returning, standing in
   /// for a slow chain. Applied only to the first call so a deadline set below
   /// it expires deterministically at the next pre-flight check.
   std::chrono::milliseconds first_call_delay{0};
   /// Delivery calls (1-based) whose receipt wait runs out: the stub fills the
   /// submission and throws the timeout instead of confirming.
   std::set<size_t> unconfirmed_calls;
   /// Delivery calls (1-based) whose send a backend refuses as already known:
   /// the stub fills the submission and throws the refusal, as `epochIn` does.
   std::set<size_t> already_known_calls;
   /// Delivery calls (1-based) whose receipt carries a block number the client
   /// refuses: the stub fills the submission and parses that receipt, as `epochIn` does.
   std::set<size_t> refused_receipt_calls;
   /// Run after each delivery call (1-based) confirms: what the chain does next.
   std::function<void(size_t)> on_confirm;
   /// What the views answer at the read confirmation's block. Unset: the last
   /// scripted response, the state the tick ends on. Reads there are counted
   /// in `settled_reads` and consume none of the scripted responses.
   std::optional<std::string> settled_next_epoch_index_response;
   std::optional<std::string> settled_spill_response;
   std::optional<std::string> settled_own_delivery_response;
   size_t                     settled_reads = 0;

   template <typename T>
   static const T& response_at(const std::vector<T>& responses, size_t n) {
      return responses[std::min(n, responses.size() - 1)];
   }

   /// Script the outpost as settled on `envelope`'s own digest with this relay
   /// as its deliverer — the shape every continuation case needs. The record
   /// appears from the `recorded_from_read`-th read on: 0 when the tick finds
   /// it already there (a resume), 1 when the tick's own delivery lands it.
   void settle_on(const std::vector<char>& envelope, size_t recorded_from_read = 0) {
      const auto digest = sysio::outpost_ethereum_client_detail::envelope_digest_word(envelope);
      own_delivery_responses.assign(recorded_from_read, encode_word_result(zero_digest_word));
      own_delivery_responses.push_back(encode_word_result(digest));
      pending_hash_response = encode_word_result(digest);
   }

   /// The relay as the batch operator would build it again on the same client
   /// entry, after a `setoutpost` redeploy: nothing carried over but the entry.
   void rebuild_outpost() {
      outpost = std::make_unique<sysio::outpost_ethereum_client>(entry, opp_address,
                                                                 std::string(test_opp_inbound_address), abis,
                                                                 test_outpost_chain_code, test_evm_chain_id);
   }

   /// Give the relay OPP too, stubbed from `opp_script`, as a batch operator's relay has: the calls that finalize
   /// an epoch are then followed by its publication. `left_out` names an ABI entry the set lacks, as an ABI file of
   /// another OPP build may.
   void attach_opp(std::optional<std::string_view> left_out = std::nullopt) {
      opp_address = std::string(test_opp_address);
      auto opp_abis = load_abi_fixture(opp_abi_fixture);
      if (left_out) {
         std::erase_if(opp_abis, [&](const fc::network::ethereum::abi::contract& entry) {
            return entry.name == *left_out;
         });
      }
      abis.insert(abis.end(), opp_abis.begin(), opp_abis.end());
      opp = entry->client->get_contract<sysio::opp_contract_client>(opp_address, opp_abis);
      BOOST_REQUIRE(opp);
      stub_opp(*opp, opp_script, rpc, entry);
      rebuild_outpost();
   }

   /// The relay as a restarted node builds it: a new journal, so nothing it
   /// signed before is on record.
   void restart_outpost() {
      entry->submissions = std::make_shared<sysio::ethereum_submission_journal>();
      rebuild_outpost();
   }

   /// The only submission in the journal.
   sysio::ethereum_submission only_submission() const {
      const auto submissions = outpost->submissions();
      BOOST_REQUIRE_EQUAL(submissions.size(), 1u);
      return submissions.front();
   }

   /// The distinct blocks the view reads were pinned to, adjacent repeats collapsed.
   std::vector<std::string> blocks_read() const {
      std::vector<std::string> blocks;
      for (const auto& block : read_blocks) {
         if (blocks.empty() || blocks.back() != block) blocks.push_back(block);
      }
      return blocks;
   }
};

/// Build an envelope of exactly `size` bytes whose content varies per index, so
/// a mis-sliced payload cannot accidentally compare equal to the right one.
std::vector<char> make_envelope(size_t size) {
   std::vector<char> envelope(size);
   for (size_t i = 0; i < size; ++i) {
      envelope[i] = static_cast<char>((i * 31 + 7) & 0xff);
   }
   return envelope;
}

/// Serialize a minimal protobuf envelope carrying only its epoch index.
std::vector<char> serialize_envelope(uint32_t epoch) {
   sysio::opp::Envelope envelope;
   envelope.set_epoch_index(epoch);
   const auto serialized = envelope.SerializeAsString();
   return {serialized.begin(), serialized.end()};
}

/// Serialize a protobuf envelope whose one message carries `attestations`
/// attestations of `payload_bytes` each — the shape the delivery budget is
/// sized from.
std::vector<char> serialize_envelope_with_attestations(uint32_t epoch, uint32_t attestations,
                                                       size_t payload_bytes) {
   sysio::opp::Envelope envelope;
   envelope.set_epoch_index(epoch);
   auto* payload = envelope.add_messages()->mutable_payload();
   for (uint32_t i = 0; i < attestations; ++i) {
      auto* entry = payload->add_attestations();
      entry->set_data(std::string(payload_bytes, static_cast<char>('a' + (i % 26))));
      entry->set_data_size(static_cast<uint32_t>(payload_bytes));
   }
   const auto serialized = envelope.SerializeAsString();
   return {serialized.begin(), serialized.end()};
}

/// The app, signer, chain connection and client entry every relay fixture
/// stands on. The connection points at a port nothing listens on, so a wrapper
/// a case forgot to stub fails loudly instead of dialing anything; the few
/// chain-level RPCs the relay issues itself are answered by `rpc`.
struct relay_test_stack {
   std::unique_ptr<sig_provider_tester>             tester;
   fc::crypto::signature_provider_ptr               sig_provider;
   std::shared_ptr<scripted_rpc>                    rpc;
   ethereum_client_ptr                              eth_client;
   std::shared_ptr<sysio::ethereum_client_entry_t>  entry;
};

/// How the relay's signer signs.
enum class test_signer {
   /// The local key: RFC 6979 nonces, so a digest always gets the same signature.
   deterministic,
   /// A remote signer whose every signature of a digest is new, as AWS KMS's are.
   randomized
};

/// The extra entropy libsecp256k1's RFC 6979 nonce function takes, in bytes.
constexpr size_t secp256k1_nonce_entropy_bytes = 32;

/// `local`'s key behind a remote signer that signs every digest with fresh nonce entropy, as AWS KMS does:
/// each signature is valid, low-S and recovers to the key, and no two are alike.
fc::crypto::signature_provider_ptr randomized_signer(const fc::crypto::signature_provider_ptr& local) {
   BOOST_REQUIRE(local->private_key);
   const auto secret     = local->private_key->get<fc::em::private_key_shim>().serialize();
   auto       remote     = std::make_shared<fc::crypto::signature_provider_t>(*local);
   remote->private_key   = std::nullopt;
   remote->self_verified = std::make_shared<std::atomic<bool>>(false);
   remote->sign_keccak = [secret, signings = std::make_shared<std::atomic<uint64_t>>(0)](
                            const fc::crypto::keccak256& digest) {
      static const secp256k1_context* context = secp256k1_context_create(SECP256K1_CONTEXT_NONE);
      // Each signing's own entropy, so no two signatures of a digest are alike.
      std::array<unsigned char, secp256k1_nonce_entropy_bytes> entropy{};
      const uint64_t signing = ++*signings;
      std::memcpy(entropy.data(), &signing, sizeof(signing));
      secp256k1_ecdsa_recoverable_signature signature;
      FC_ASSERT(secp256k1_ecdsa_sign_recoverable(context, &signature,
                                                 digest.data(),
                                                 reinterpret_cast<const unsigned char*>(secret.data()),
                                                 secp256k1_nonce_function_rfc6979, entropy.data()) == 1);
      fc::em::compact_signature compact{};
      int                       recovery_id = 0;
      secp256k1_ecdsa_recoverable_signature_serialize_compact(context, compact.data(), &recovery_id, &signature);
      compact.back() = static_cast<unsigned char>(fc::crypto::ethereum::v_offset + recovery_id);
      return fc::crypto::signature(fc::crypto::signature::storage_type(fc::em::signature_shim(compact)));
   };
   return remote;
}

/// The maximum policy, with `max_gas_limit` overridden when a case needs a ceiling.
ethereum_transaction_policy relay_test_policy(fc::uint256 max_gas_limit = maximum_ethereum_transaction_policy_value()) {
   return ethereum_transaction_policy{
      .client_id = std::string(latest_slot_test_entry_id),
      .chain_id = test_evm_chain_id,
      .max_priority_fee_per_gas = maximum_ethereum_transaction_policy_value(),
      .max_fee_per_gas = maximum_ethereum_transaction_policy_value(),
      .max_gas_limit = max_gas_limit,
      .max_total_native_cost = maximum_ethereum_transaction_policy_value(),
   };
}

relay_test_stack create_relay_test_stack(ethereum_transaction_policy transaction_policy = relay_test_policy(),
                                         test_signer                 signer             = test_signer::deterministic) {
   relay_test_stack stack;
   stack.tester = create_app();

   stack.sig_provider = stack.tester->plugin().create_provider(
      std::string(latest_slot_test_entry_id),
      chain_kind_ethereum,
      chain_key_type_ethereum,
      std::string(latest_slot_test_public_key),
      to_private_key_spec(std::string(latest_slot_test_private_key)));
   if (signer == test_signer::randomized) stack.sig_provider = randomized_signer(stack.sig_provider);

   stack.rpc        = std::make_shared<scripted_rpc>();
   stack.eth_client = std::make_shared<scripted_ethereum_client>(stack.sig_provider, std::move(transaction_policy),
                                                                 stack.rpc);

   stack.entry = std::make_shared<sysio::ethereum_client_entry_t>();
   stack.entry->id = latest_slot_test_entry_id;
   stack.entry->signature_provider = stack.sig_provider;
   stack.entry->client = stack.eth_client;
   stack.entry->chain_id = test_evm_chain_id;
   return stack;
}

/// Stand up a `whole_envelope_delivery_fixture`. The stubs capture it by
/// reference, so it must not be moved after this returns.
std::unique_ptr<whole_envelope_delivery_fixture>
create_whole_envelope_delivery_fixture(ethereum_transaction_policy transaction_policy = relay_test_policy(),
                                       test_signer                 signer             = test_signer::deterministic) {
   auto fixture = std::make_unique<whole_envelope_delivery_fixture>();
   auto stack = create_relay_test_stack(std::move(transaction_policy), signer);
   fixture->tester = std::move(stack.tester);
   fixture->rpc    = stack.rpc;
   fixture->entry  = stack.entry;
   auto eth_client = stack.eth_client;

   fixture->abis     = load_abi_fixture(opp_inbound_abi_fixture);
   const auto& abis  = fixture->abis;
   const std::string inbound_address{test_opp_inbound_address};
   fixture->inbound =
      eth_client->get_contract<sysio::opp_inbound_contract_client>(inbound_address, abis);
   BOOST_REQUIRE(fixture->inbound);

   auto* raw = fixture.get();
   raw->inbound->epoch_in = [raw, inbound_address](uint32_t& epoch_index, std::string& envelope_hex,
                                                   uint64_t gas_budget, fc::time_point deadline,
                                                   sysio::ethereum_submission& submission) -> sysio::epoch_in_receipt {
      const size_t attempt = raw->attempted_budgets.size();
      raw->attempted_budgets.push_back(gas_budget);
      raw->attempted_deadlines.push_back(deadline);
      if (attempt < raw->refusals.size() && raw->refusals[attempt]) {
         if (raw->on_refusal) raw->on_refusal(attempt);
         throw *raw->refusals[attempt];
      }

      raw->delivery_calls.push_back(observed_delivery_call{epoch_index, envelope_hex, gas_budget});
      if (raw->delivery_calls.size() == 1 && raw->first_call_delay.count() > 0) {
         std::this_thread::sleep_for(raw->first_call_delay);
      }
      const size_t call = raw->delivery_calls.size();
      // Signed at the node's pending nonce, as `create_default_tx` signs it.
      const auto       nonce = raw->rpc->pending_nonce;
      const eip1559_tx transaction{.chain_id                 = test_evm_chain_id,
                                   .nonce                    = nonce,
                                   .max_priority_fee_per_gas = test_scripted_tip,
                                   .max_fee_per_gas          = test_scripted_max_fee,
                                   .gas_limit                = gas_budget,
                                   .to                       = fc::crypto::ethereum::to_address(inbound_address),
                                   .value                    = 0,
                                   .data                     = fc::from_hex(envelope_hex),
                                   .access_list              = {}};
      const auto signed_tx = raw->entry->client->sign_transaction(transaction, "epochIn");
      const auto hash      = signed_tx.tx_hash;
      submission           = sysio::ethereum_submission{
                   .purpose     = sysio::submission_purpose::epoch_in,
                   .epoch_index = epoch_index,
                   .transaction = transaction,
                   .attempts    = {{.tx_hash = hash,
                                    .fees    = {.max_priority_fee_per_gas = fc::uint256{test_scripted_tip},
                                                .max_fee_per_gas          = fc::uint256{test_scripted_max_fee}},
                                    .raw_hex = signed_tx.raw_hex}},
                   .state       = sysio::submission_state::pending,
                   .landed_at   = std::nullopt,
      };
      if (raw->unconfirmed_calls.contains(call)) {
         FC_THROW_EXCEPTION(fc::timeout_exception, "scripted receipt wait for call {} ran out", call);
      }
      if (raw->already_known_calls.contains(call)) {
         throw fc::network::json_rpc::json_rpc_error(test_refused_send_rpc_code, "already known");
      }
      if (raw->refused_receipt_calls.contains(call)) {
         return sysio::parse_epoch_in_receipt(
            hash, fc::mutable_variant_object("status", "0x1")("blockNumber", non_canonical_block_quantity));
      }
      sysio::epoch_in_receipt receipt;
      receipt.tx_hash      = hash;
      receipt.block_number = fc::uint256{test_head_block + call};
      raw->rpc->land(hash, nonce.convert_to<uint64_t>(), test_head_block + call);
      if (raw->on_confirm) raw->on_confirm(call);
      const auto scripted  = raw->receipt_logs.empty()
                                ? std::nullopt
                                : whole_envelope_delivery_fixture::response_at(raw->receipt_logs, call - 1);
      receipt.logs = scripted ? *scripted
                              : fc::variants{epoch_delivery_log(inbound_address, epoch_index,
                                                                raw->outpost->signer_address_hex(),
                                                                settled_digest_word)};
      return receipt;
   };
   // Every bookkeeping read is pinned to a block number — the head the tick
   // started at, or the block the last call confirmed in — never a tag. A read
   // at the read confirmation's block is the settled check, answered apart.
   const auto at_settled = [raw](const block_number_or_tag_t& block) {
      BOOST_REQUIRE(std::holds_alternative<std::string>(block));
      return std::get<std::string>(block) == pinned_block_hex(raw->rpc->settled_block());
   };
   const auto note_pinned = [raw](const block_number_or_tag_t& block) {
      BOOST_REQUIRE(std::holds_alternative<std::string>(block));
      raw->read_blocks.push_back(std::get<std::string>(block));
   };
   raw->inbound->next_epoch_index = [raw, note_pinned, at_settled](const block_number_or_tag_t& block) -> fc::variant {
      if (at_settled(block)) {
         ++raw->settled_reads;
         return fc::variant(raw->settled_next_epoch_index_response.value_or(raw->next_epoch_index_responses.back()));
      }
      note_pinned(block);
      return fc::variant(
         whole_envelope_delivery_fixture::response_at(raw->next_epoch_index_responses, raw->next_epoch_reads++));
   };
   raw->inbound->dispatch_spill =
      [raw, note_pinned, at_settled](const block_number_or_tag_t& block, uint32_t& epoch_index) -> fc::variant {
         if (at_settled(block)) {
            return fc::variant(raw->settled_spill_response.value_or(raw->spill_responses.back()));
         }
         note_pinned(block);
         BOOST_CHECK_EQUAL(epoch_index, test_wire_epoch);
         const size_t attempt = raw->spill_read_attempts++;
         if (attempt < raw->spill_read_refusals.size() && raw->spill_read_refusals[attempt]) {
            throw *raw->spill_read_refusals[attempt];
         }
         return fc::variant(whole_envelope_delivery_fixture::response_at(raw->spill_responses, raw->spill_reads++));
      };
   raw->inbound->epoch_deliveries =
      [raw, note_pinned, at_settled](const block_number_or_tag_t& block, uint32_t& epoch_index,
                                     std::string& operator_address) -> fc::variant {
         if (at_settled(block)) {
            return fc::variant(raw->settled_own_delivery_response.value_or(raw->own_delivery_responses.back()));
         }
         note_pinned(block);
         BOOST_CHECK_EQUAL(epoch_index, test_wire_epoch);
         BOOST_CHECK_EQUAL(operator_address, raw->outpost->signer_address_hex());
         return fc::variant(
            whole_envelope_delivery_fixture::response_at(raw->own_delivery_responses, raw->settlement_reads++));
      };
   raw->inbound->pending_epoch_hash =
      [raw, note_pinned, at_settled](const block_number_or_tag_t& block) -> fc::variant {
      if (!at_settled(block)) note_pinned(block);
      return fc::variant(raw->pending_hash_response);
   };
   raw->inbound->pending_consensus_for_digest =
      [raw, note_pinned](const block_number_or_tag_t& block, std::string& digest) -> fc::variant {
         note_pinned(block);
         ++raw->consensus_reads;
         raw->consensus_digests.push_back(digest);
         if (raw->consensus_refusal) throw *raw->consensus_refusal;
         return fc::variant(raw->consensus_response);
      };
   stub_roster(*raw->inbound, raw->roster);

   fixture->rebuild_outpost();
   fixture->roster.relay_address = fixture->outpost->signer_address_hex();
   return fixture;
}

/// Assert that every observed `epochIn` carried `envelope` whole, addressed to
/// `epoch_index`.
void check_delivery_calls(const std::vector<observed_delivery_call>& calls,
                          const std::vector<char>&                   envelope,
                          uint32_t                                   epoch_index,
                          size_t                                     expected_calls) {
   BOOST_REQUIRE_EQUAL(calls.size(), expected_calls);
   const auto expected_hex = fc::to_hex(envelope.data(), static_cast<uint32_t>(envelope.size()));
   for (const auto& call : calls) {
      BOOST_CHECK_EQUAL(call.epoch_index, epoch_index);
      BOOST_CHECK_EQUAL(call.envelope_hex, expected_hex);
   }
}

// ── `crank_outpost` fixtures ─────────────────────────────────────────────
constexpr std::string_view syndication_pool_abi_fixture = "ethereum-abi-syndication-pool.json";
constexpr std::string_view zero_evm_address = "0x0000000000000000000000000000000000000000";
/// `ATTESTATION_BLACKHOLE` in wire-ethereum's `OPPCommon.sol`.
constexpr std::string_view attestation_blackhole_address = "0x000000000000000000000000000000000000dead";
constexpr std::string_view test_syndication_pool_address = "0xCf7Ed3AccA5a467e9e704C703E8D87F634fB0Fc9";
constexpr std::string_view test_moved_syndication_pool_address = "0xDc64a140Aa3E981100a9becA4E685f962f0cF6C9";
/// `keccak256("WIRE_NoYield()")[0..4]` and the pool's other two refusals, written out so these
/// tests pin the client's own hashing of the signatures rather than restating it.
constexpr std::string_view no_yield_selector             = "053716d1";
constexpr std::string_view yield_below_deadband_selector = "45441430";
constexpr std::string_view pool_underbacked_selector     = "358cc7e9";
/// `keccak256("EnforcedPause()")[0..4]`: OpenZeppelin `Pausable`'s refusal, which
/// `realizeYield()`'s `whenNotPaused` raises while the pool's panic role has frozen it.
constexpr std::string_view enforced_pause_selector       = "d93c0665";
/// `AccessManagedUnauthorized(address)`: what a signer without the `yield_operator` role gets.
constexpr std::string_view access_managed_unauthorized_selector = "068ca9d8";
constexpr uint64_t test_yield_delta    = 5;
constexpr uint64_t test_yield_deadband = 10;

/// ABI-encode a two-`uint64` custom error the way a node returns it in `error.data`.
std::string encode_two_word_revert(std::string_view selector, uint64_t first, uint64_t second) {
   return std::string(hex_prefix) + std::string(selector) + abi_word(first) + abi_word(second);
}

/// A `crank_outpost` stand: a real `outpost_ethereum_client` over the OPPInbound ABI (plus the
/// pool's, unless the case leaves it out), its `attestationHandlers` view stubbed, and a pool
/// wrapper bound through `bind_stub_pool` whose `realizeYield` records the call or throws what
/// the case scripts.
struct crank_fixture {
   ~crank_fixture() {
      pool.reset();
      outpost.reset();
      inbound.reset();
      tester.reset();
      appbase::application::reset_app_singleton();
   }

   std::unique_ptr<sig_provider_tester>                     tester;
   ethereum_client_ptr                                      eth_client;
   std::vector<fc::network::ethereum::abi::contract>        abis;
   std::shared_ptr<sysio::opp_inbound_contract_client>      inbound;
   std::shared_ptr<sysio::syndication_pool_contract_client> pool;
   std::unique_ptr<sysio::outpost_ethereum_client>          outpost;

   /// Every attestation type the stubbed `attestationHandlers` view was asked for.
   std::vector<uint16_t> handler_reads;
   /// Response the stubbed view returns; the default is `address(0)`, nothing registered.
   std::string handler_response = encode_address_word(zero_evm_address);
   size_t      realize_calls = 0;
   /// When set, the stubbed `realizeYield` write throws it.
   std::optional<fc::network::json_rpc::json_rpc_error> realize_failure;

   /// Bind a pool wrapper at `address` whose `realizeYield` is this fixture's recording stub.
   void bind_stub_pool(std::string_view address) {
      const std::string pool_address{address};
      pool = eth_client->get_contract<sysio::syndication_pool_contract_client>(pool_address, abis);
      BOOST_REQUIRE(pool);
      pool->realize_yield = [this]() -> fc::variant {
         ++realize_calls;
         if (realize_failure) throw *realize_failure;
         return fc::variant(std::string(hex_prefix) + abi_word(realize_calls));
      };
      outpost->bind_syndication_pool(pool_address, pool);
   }
};

std::unique_ptr<crank_fixture> create_crank_fixture(bool with_pool_abi = true) {
   auto fixture = std::make_unique<crank_fixture>();
   auto stack = create_relay_test_stack();
   fixture->tester     = std::move(stack.tester);
   fixture->eth_client = stack.eth_client;

   fixture->abis = load_abi_fixture(opp_inbound_abi_fixture);
   if (with_pool_abi) {
      const auto pool_abis = load_abi_fixture(syndication_pool_abi_fixture);
      fixture->abis.insert(fixture->abis.end(), pool_abis.begin(), pool_abis.end());
   }
   const std::string inbound_address{test_opp_inbound_address};
   fixture->inbound =
      fixture->eth_client->get_contract<sysio::opp_inbound_contract_client>(inbound_address, fixture->abis);
   BOOST_REQUIRE(fixture->inbound);

   auto* raw = fixture.get();
   raw->inbound->attestation_handlers =
      [raw](const block_number_or_tag_t& block, uint16_t& attestation_type) -> fc::variant {
         // The routing table is configuration, not delivered content: read at `latest`.
         BOOST_CHECK(std::holds_alternative<block_tag_t>(block));
         BOOST_CHECK(std::get<block_tag_t>(block) == block_tag_t::latest);
         raw->handler_reads.push_back(attestation_type);
         return fc::variant(raw->handler_response);
      };

   fixture->outpost = std::make_unique<sysio::outpost_ethereum_client>(
      stack.entry,
      /*opp_addr=*/std::string{},
      inbound_address,
      fixture->abis,
      test_outpost_chain_code,
      test_evm_chain_id);
   return fixture;
}

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(outpost_ethereum_client_plugin)

BOOST_AUTO_TEST_CASE(authenticated_transport_options_are_registered) {
   sysio::outpost_ethereum_client_plugin plugin;
   boost::program_options::options_description cli, cfg;
   plugin.set_program_options(cli, cfg);

   std::set<std::string> option_names;
   for (const auto& option : cfg.options())
      option_names.insert(option->long_name());

   BOOST_CHECK(option_names.contains("outpost-ethereum-additional-ca-file"));
   BOOST_CHECK(option_names.contains("outpost-ethereum-additional-ca-path"));
   BOOST_CHECK(option_names.contains("outpost-ethereum-proxy"));
   BOOST_CHECK(option_names.contains("outpost-ethereum-client-config-file"));
}

// ---------------------------------------------------------------------------
//  Startup configuration validation
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(startup_accepts_explicit_locally_authoritative_chain_id) {
   auto rpc_server = chain_id_rpc_server();
   BOOST_CHECK_NO_THROW(initialize_outpost_plugin({
      "--signature-provider",
      named_ethereum_signature_provider(),
      "--outpost-ethereum-client",
      "client-a,signer-a," + rpc_server.url() + ",31337",
   }));
}

BOOST_AUTO_TEST_CASE(startup_resolves_three_field_client_chain_id_from_rpc) {
   auto rpc_server = chain_id_rpc_server();
   initialize_outpost_plugin({
      "--signature-provider", named_ethereum_signature_provider(),
      "--outpost-ethereum-client", "client-a,signer-a," + rpc_server.url()
   }, [&](auto& plugin) {
      BOOST_CHECK(!plugin.get_client("client-a")->client);
      BOOST_CHECK_EQUAL(rpc_server.requests.load(), 0u);
      plugin.plugin_startup();
      BOOST_REQUIRE(wait_for_client(plugin, "client-a"));
      BOOST_CHECK_EQUAL(plugin.get_client("client-a")->chain_id, test_evm_chain_id);
      plugin.plugin_shutdown();
   });
}

BOOST_AUTO_TEST_CASE(startup_accepts_maximum_registered_chain_id) {
   auto rpc_server = chain_id_rpc_server("\"0xffffffff\"");
   BOOST_CHECK_NO_THROW(initialize_outpost_plugin({
      "--signature-provider",
      named_ethereum_signature_provider(),
      "--outpost-ethereum-client",
      "client-a,signer-a," + rpc_server.url() + ",4294967295",
   }));
}

BOOST_AUTO_TEST_CASE(startup_rejects_client_without_matching_named_signature_provider) {
   auto rpc_server = chain_id_rpc_server();
   BOOST_CHECK_THROW(initialize_outpost_plugin({
      "--signature-provider",
      named_ethereum_signature_provider("other-signer"),
      "--outpost-ethereum-client",
      "client-a,signer-a," + rpc_server.url() + ",31337",
   }), sysio::chain::plugin_config_exception);
}

BOOST_AUTO_TEST_CASE(startup_rejects_anonymous_signature_provider_reference) {
   auto rpc_server = chain_id_rpc_server();
   const std::string anonymous_provider =
      "ethereum,ethereum," + std::string(latest_slot_test_public_key) +
      ",KEY:" + std::string(latest_slot_test_private_key);
   BOOST_CHECK_THROW(initialize_outpost_plugin({
      "--signature-provider",
      anonymous_provider,
      "--outpost-ethereum-client",
      "client-a,key-0," + rpc_server.url() + ",31337",
   }), sysio::chain::plugin_config_exception);
}

BOOST_AUTO_TEST_CASE(startup_rejects_named_signer_for_wrong_chain) {
   auto rpc_server = chain_id_rpc_server();
   BOOST_CHECK_THROW(initialize_outpost_plugin({
      "--signature-provider",
      named_ethereum_signature_provider("signer-a", "wire"),
      "--outpost-ethereum-client",
      "client-a,signer-a," + rpc_server.url() + ",31337",
   }), sysio::chain::plugin_config_exception);
}

BOOST_AUTO_TEST_CASE(startup_rejects_named_signer_with_wrong_key_type) {
   auto rpc_server = chain_id_rpc_server();
   BOOST_CHECK_THROW(initialize_outpost_plugin({
      "--signature-provider",
      ethereum_target_with_wire_key_provider(),
      "--outpost-ethereum-client",
      "client-a,signer-a," + rpc_server.url() + ",31337",
   }), sysio::chain::plugin_config_exception);
}

/// A KIOD provider can sign WIRE digests with an EM key, but cannot sign Ethereum transactions.
BOOST_AUTO_TEST_CASE(startup_rejects_named_signer_without_ethereum_transaction_signing) {
   auto rpc_server = chain_id_rpc_server();
   const auto provider = "signer-a,ethereum,ethereum," + std::string(latest_slot_test_public_key) +
                         ",KIOD:" + rpc_server.url() + "/v1/wallet/sign_digest";
   BOOST_CHECK_EXCEPTION(initialize_outpost_plugin({
      "--signature-provider", provider,
      "--outpost-ethereum-client", "client-a,signer-a," + rpc_server.url() + ",31337",
   }), sysio::chain::plugin_config_exception, [](const auto& e) {
      const auto message = e.top_message();
      return message.find("client-a") != std::string::npos &&
             message.find("local EM key or a keccak signing function") != std::string::npos;
   });
   BOOST_CHECK_EQUAL(rpc_server.requests.load(), 0u);
}

/// An RPC URL the transport cannot use is refused at startup, naming the client but not echoing the URL, with or
/// without a configured chain id.
BOOST_AUTO_TEST_CASE(startup_rejects_unsupported_rpc_url_without_echoing_it) {
   for (const std::string url : {"ws://127.0.0.1:8545", "http://bad host:8545", "http://127.0.0.1:8545/#secret-key"}) {
      for (const std::string chain_id : {"", ",31337"}) {
         BOOST_TEST_CONTEXT(url << chain_id) {
            BOOST_CHECK_EXCEPTION(initialize_outpost_plugin({
               "--signature-provider",
               named_ethereum_signature_provider(),
               "--outpost-ethereum-client",
               "client-a,signer-a," + url + chain_id,
            }), sysio::chain::plugin_config_exception, [&](const fc::exception& error) {
               const std::string detail = error.to_detail_string();
               return detail.find("client-a") != std::string::npos && detail.find(url) == std::string::npos;
            });
         }
      }
   }
}

BOOST_AUTO_TEST_CASE(startup_uses_configured_id_without_querying_different_rpc_id) {
   auto rpc_server = chain_id_rpc_server();
   initialize_outpost_plugin({
      "--signature-provider", named_ethereum_signature_provider(),
      "--outpost-ethereum-client", "client-a,signer-a," + rpc_server.url() + ",1"
   }, [&](auto& plugin) {
      BOOST_REQUIRE(plugin.get_client("client-a")->client);
      BOOST_CHECK_EQUAL(plugin.get_client("client-a")->chain_id, 1u);
      BOOST_CHECK_EQUAL(rpc_server.requests.load(), 0u);
   });
}

BOOST_AUTO_TEST_CASE(startup_accepts_configured_id_with_refused_rpc) {
   initialize_outpost_plugin({
      "--signature-provider", named_ethereum_signature_provider(),
      "--outpost-ethereum-client", "client-a,signer-a," + startup_test::unused_url() + ",31337"
   }, [](auto& plugin) { BOOST_REQUIRE(plugin.get_client("client-a")->client); });
}

BOOST_AUTO_TEST_CASE(deferred_discovery_recovers_after_refusal_beyond_old_grace) {
   const auto port = startup_test::next_port();
   const auto url = "http://127.0.0.1:" + std::to_string(port);
   auto healthy = chain_id_rpc_server();
   initialize_outpost_plugin({
      "--signature-provider", named_ethereum_signature_provider(),
      "--outpost-ethereum-client", "client-a,signer-a," + url,
      "--outpost-ethereum-client", "client-b,signer-a," + healthy.url()
   }, [&](auto& plugin) {
      auto pending = plugin.get_client("client-a");
      plugin.plugin_startup();
      BOOST_REQUIRE(wait_for_client(plugin, "client-b"));
      std::this_thread::sleep_for(std::chrono::seconds(6));
      BOOST_CHECK(!plugin.get_client("client-a")->client);
      startup_test::rpc_server late{"\"0x7a69\"", port};
      BOOST_REQUIRE(wait_for_client(plugin, "client-a"));
      BOOST_CHECK_EQUAL(plugin.get_client("client-a")->chain_id, test_evm_chain_id);
      BOOST_CHECK(!pending->client); // Previously published snapshots never mutate.
      plugin.plugin_shutdown();
   });
}

BOOST_AUTO_TEST_CASE(deferred_discovery_recovers_after_real_request_timeouts) {
   auto rpc_server = chain_id_rpc_server();
   rpc_server.hang = true;
   initialize_outpost_plugin({
      "--signature-provider", named_ethereum_signature_provider(),
      "--outpost-ethereum-client", "client-a,signer-a," + rpc_server.url()
   }, [&](auto& plugin) {
      plugin.plugin_startup();
      std::this_thread::sleep_for(std::chrono::seconds(6));
      BOOST_CHECK(!plugin.get_client("client-a")->client);
      BOOST_CHECK_GE(rpc_server.requests.load(), 2u);
      BOOST_CHECK_LE(rpc_server.requests.load(), 4u);
      rpc_server.hang = false;
      BOOST_REQUIRE(wait_for_client(plugin, "client-a"));
      plugin.plugin_shutdown();
   });
}

BOOST_AUTO_TEST_CASE(shutdown_cancels_hanging_discovery_request) {
   auto rpc_server = chain_id_rpc_server();
   rpc_server.hang = true;
   initialize_outpost_plugin({
      "--signature-provider", named_ethereum_signature_provider(),
      "--outpost-ethereum-client", "client-a,signer-a," + rpc_server.url()
   }, [&](auto& plugin) {
      plugin.plugin_startup();
      const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
      while (!rpc_server.requests && std::chrono::steady_clock::now() < end)
         std::this_thread::sleep_for(std::chrono::milliseconds(20));
      BOOST_REQUIRE(rpc_server.requests.load());
      const auto start = std::chrono::steady_clock::now();
      plugin.plugin_shutdown();
      BOOST_CHECK(std::chrono::steady_clock::now() - start < std::chrono::seconds(1));
      BOOST_CHECK(!plugin.get_client("client-a")->client);
   });
}

BOOST_AUTO_TEST_CASE(shutdown_interrupts_discovery_backoff) {
   initialize_outpost_plugin({
      "--signature-provider", named_ethereum_signature_provider(),
      "--outpost-ethereum-client", "client-a,signer-a," + startup_test::unused_url()
   }, [](auto& plugin) {
      plugin.plugin_startup();
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      const auto start = std::chrono::steady_clock::now();
      plugin.plugin_shutdown();
      BOOST_CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(500));
   });
}

BOOST_AUTO_TEST_CASE(deferred_discovery_never_publishes_invalid_remote_chain_id) {
   for (const auto result : {"\"not-a-chain-id\"", "\"0x0\"", "\"0x100000000\"",
                             "\"0x10000000000000000000000000000000000000000000000000000000000007a69\""}) {
      auto rpc_server = chain_id_rpc_server(result);
      initialize_outpost_plugin({
         "--signature-provider", named_ethereum_signature_provider(),
         "--outpost-ethereum-client", "client-a,signer-a," + rpc_server.url()
      }, [&](auto& plugin) {
         plugin.plugin_startup();
         BOOST_CHECK(!wait_for_client(plugin, "client-a", std::chrono::seconds(1)));
         BOOST_CHECK_EQUAL(plugin.get_client("client-a")->chain_id, 0u);
         plugin.plugin_shutdown();
      });
   }
}

BOOST_AUTO_TEST_CASE(startup_rejects_malformed_configured_chain_id_as_plugin_configuration) {
   auto rpc_server = chain_id_rpc_server();
   BOOST_CHECK_THROW(initialize_outpost_plugin({
      "--signature-provider",
      named_ethereum_signature_provider(),
      "--outpost-ethereum-client",
      "client-a,signer-a," + rpc_server.url() + ",not-a-chain-id",
   }), sysio::chain::plugin_config_exception);
}

BOOST_AUTO_TEST_CASE(startup_rejects_chain_id_that_cannot_match_registered_outpost_id) {
   auto rpc_server = chain_id_rpc_server();
   BOOST_CHECK_THROW(initialize_outpost_plugin({
      "--signature-provider",
      named_ethereum_signature_provider(),
      "--outpost-ethereum-client",
      "client-a,signer-a," + rpc_server.url() + ",4294998633",
   }), sysio::chain::plugin_config_exception);
}

BOOST_AUTO_TEST_CASE(startup_rejects_configured_chain_id_wider_than_uint256_without_wraparound) {
   auto rpc_server = chain_id_rpc_server();
   BOOST_CHECK_THROW(initialize_outpost_plugin({
      "--signature-provider",
      named_ethereum_signature_provider(),
      "--outpost-ethereum-client",
      "client-a,signer-a," + rpc_server.url() +
         ",115792089237316195423570985008687907853269984665640564039457584007913129671273",
   }), sysio::chain::plugin_config_exception);
}



// ---------------------------------------------------------------------------
//  OPP typed contract client tests
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(opp_contract_client_construction) try {
   auto abis = load_abi_fixture(opp_abi_fixture);
   BOOST_CHECK(!abis.empty());

   // Construction resolves every required ABI entry. A null RPC client is
   // sufficient here because the generated callables are not invoked.
   auto client = std::make_shared<sysio::opp_contract_client>(
      ethereum_client_ptr{},
      address_compat_type{std::string(test_opp_address)},
      abis);
   BOOST_REQUIRE(client);
   BOOST_CHECK(client->publish_outbound_envelope);
   BOOST_CHECK(client->finalized_outbound);
   BOOST_CHECK(client->latest_outbound_epoch);
   BOOST_CHECK(client->published_outbound_cursor);
   BOOST_CHECK(client->outbound_envelopes);
   BOOST_CHECK(client->latest_finalized_outbound_epoch);
   BOOST_CHECK(client->pending_outbound);
   BOOST_CHECK(client->outbound_cut_count);
   BOOST_CHECK(client->outbound_cuts_assigned);
   BOOST_CHECK(client->outbound_cut);
   BOOST_CHECK(client->open_envelope_first_block);
   BOOST_CHECK(client->has_abi(sysio::opp_abi_name::event_outbound_message));
   BOOST_CHECK(client->has_abi(sysio::opp_abi_name::event_envelope));
   BOOST_CHECK(client->has_abi(sysio::opp_abi_name::event_epoch_finalized));

   // The outbound surface is the hash chain: no stored envelope, no emit, and no retired finalizer.
   for (auto& c : abis) {
      BOOST_CHECK_NE(c.name, "getLatestOutboundEnvelope");
      BOOST_CHECK_NE(c.name, "emitOutboundEnvelope");
      BOOST_CHECK_NE(c.name, "finalizeEpoch");
   }
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(opp_inbound_contract_client_construction) try {
   auto abis = load_abi_fixture(opp_inbound_abi_fixture);
   BOOST_CHECK(!abis.empty());

   // Every ABI entry the typed `opp_inbound_contract_client` binds at
   // construction: the whole-envelope write and the four views the
   // deliver-or-continue decision reads — and none of the retired staged-chunk surface.
   bool has_epoch_in = false, has_next_epoch = false, has_spill = false;
   bool has_deliveries = false, has_pending_hash = false;
   bool has_discard = false, has_chunk_state = false;
   for (auto& c : abis) {
      if (c.name == "epochIn") has_epoch_in = true;
      if (c.name == "nextEpochIndex") has_next_epoch = true;
      if (c.name == "dispatchSpill") has_spill = true;
      if (c.name == "epochDeliveries") has_deliveries = true;
      if (c.name == "pendingEpochHash") has_pending_hash = true;
      if (c.name == "discardEnvelopeChunks") has_discard = true;
      if (c.name == "envelopeChunkState") has_chunk_state = true;
   }
   BOOST_CHECK(has_epoch_in);
   BOOST_CHECK(has_next_epoch);
   BOOST_CHECK(has_spill);
   BOOST_CHECK(has_deliveries);
   BOOST_CHECK(has_pending_hash);
   BOOST_CHECK(!has_discard);
   BOOST_CHECK(!has_chunk_state);
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(epoch_in_abi_encoding_whole_envelope) try {
   auto abis = load_abi_fixture(opp_inbound_abi_fixture);

   // Find the epochIn ABI entry
   const eth::abi::contract* epoch_in_abi = nullptr;
   for (auto& c : abis) {
      if (c.name == "epochIn") { epoch_in_abi = &c; break; }
   }
   BOOST_REQUIRE(epoch_in_abi != nullptr);

   // Whole-envelope delivery: (uint32 epochIndex, bytes envelopeData).
   BOOST_REQUIRE_EQUAL(epoch_in_abi->inputs.size(), epoch_in_input_count);
   BOOST_CHECK(epoch_in_abi->inputs[0].type == eth::abi::data_type::uint32);
   BOOST_CHECK(epoch_in_abi->inputs[1].type == eth::abi::data_type::bytes);

   // Encode the two params — this is what the batch operator does.
   std::string test_envelope_hex = "120c0a040800100012040800100028deeef5ce06300138";
   auto encoded = contract_encode_data(
      *epoch_in_abi,
      std::vector<fc::variant>{fc::variant(uint64_t{test_wire_epoch}), fc::variant(test_envelope_hex)});
   BOOST_CHECK(!encoded.empty());

   // Neither retired form's selector survives.
   BOOST_CHECK_EQUAL(encoded.substr(0, evm_function_selector_hex_chars),
                     std::string(epoch_in_selector));
   BOOST_CHECK(encoded.substr(0, evm_function_selector_hex_chars) !=
               std::string(retired_chunked_epoch_in_selector));
   BOOST_CHECK(encoded.substr(0, evm_function_selector_hex_chars) !=
               std::string(retired_single_bytes_epoch_in_selector));

   // Verify that encoding with 0 params still throws
   BOOST_CHECK_THROW(
      contract_encode_data(*epoch_in_abi, std::vector<fc::variant>{}),
      fc::assert_exception
   );
} FC_LOG_AND_RETHROW();

/// `publishOutboundEnvelope(uint32, bytes[])` encodes its message list exactly as ethers does.
BOOST_AUTO_TEST_CASE(publish_outbound_envelope_abi_encoding_matches_ethers) try {
   auto abis = load_abi_fixture(opp_abi_fixture);
   auto client = std::make_shared<sysio::opp_contract_client>(
      ethereum_client_ptr{}, address_compat_type{std::string(test_opp_address)}, abis);
   const auto& abi = client->get_abi(sysio::opp_abi_name::publish_outbound_envelope);
   BOOST_REQUIRE_EQUAL(abi.inputs.size(), 2u);
   BOOST_CHECK(abi.inputs[0].type == eth::abi::data_type::uint32);

   const fc::variants messages{fc::variant(std::string("01")), fc::variant(std::string("0203"))};
   const auto encoded = contract_encode_data(
      abi, std::vector<fc::variant>{fc::variant(uint64_t{test_wire_epoch}), fc::variant(messages)});
   BOOST_CHECK_EQUAL(encoded.substr(0, evm_function_selector_hex_chars), std::string(publish_outbound_envelope_selector));
   BOOST_CHECK_EQUAL(encoded, std::string(publish_outbound_envelope_sample_call));
} FC_LOG_AND_RETHROW();

/// The relay folds messages into the outbound chain as `OPP._chainOutbound` does, which ethers pins.
BOOST_AUTO_TEST_CASE(outbound_chain_hash_matches_the_contracts_fold) try {
   namespace detail = sysio::outpost_ethereum_client_detail;
   const std::string zero(evm_abi_word_hex_chars, '0');
   const std::vector<char> first{0x01};
   const std::vector<char> second{0x02, 0x03};

   BOOST_CHECK_EQUAL(detail::outbound_chain_hash(zero, {}), zero);
   BOOST_CHECK_EQUAL(detail::outbound_chain_hash(zero, {first}), std::string(chain_after_first_sample));
   BOOST_CHECK_EQUAL(detail::outbound_chain_hash(zero, {first, second}), std::string(chain_after_second_sample));
   // Folding is resumable: from the first point, the second message lands on the same hash.
   BOOST_CHECK_EQUAL(detail::outbound_chain_hash(std::string("0x") + std::string(chain_after_first_sample), {second}),
                     std::string(chain_after_second_sample));
   // Order matters.
   BOOST_CHECK_NE(detail::outbound_chain_hash(zero, {second, first}), std::string(chain_after_second_sample));
   BOOST_CHECK_THROW(detail::outbound_chain_hash("0x01", {first}), fc::exception);
} FC_LOG_AND_RETHROW();

namespace {

/// One followed message.
sysio::outpost_ethereum_client_detail::outbound_message followed(uint64_t index, std::string_view chain_hash,
                                                                std::vector<char> message, uint64_t block) {
   return {.index = index, .chain_hash = std::string(chain_hash), .message = std::move(message), .block = block};
}

/// Bytes each attestation of `encoded_outbound_message` carries.
constexpr size_t test_attestation_bytes = 3;

/// An encoded `Message` whose one attestation carries `fill` bytes: a message the envelope's parser accepts.
std::vector<char> encoded_outbound_message(char fill) {
   sysio::opp::Message message;
   auto* entry = message.mutable_payload()->add_attestations();
   entry->set_data(std::string(test_attestation_bytes, fill));
   entry->set_data_size(static_cast<uint32_t>(test_attestation_bytes));
   const auto bytes = message.SerializeAsString();
   return {bytes.begin(), bytes.end()};
}

/// The envelope OPP publishes for `epoch`: its header, naming `previous` (the checksum of the envelope published
/// before it; the empty field when there is none), then `messages` framed as `Envelope.messages`.
std::vector<char> published_envelope(uint32_t epoch, uint64_t timestamp_ms, const std::optional<fc::sha256>& previous,
                                     const std::vector<std::vector<char>>& messages) {
   sysio::opp::Envelope envelope;
   envelope.set_epoch_index(epoch);
   envelope.set_epoch_timestamp(timestamp_ms);
   if (previous) envelope.set_previous_envelope_hash(std::string(previous->data(), previous->data_size()));
   for (const auto& message : messages) {
      BOOST_REQUIRE(envelope.add_messages()->ParseFromArray(message.data(), static_cast<int>(message.size())));
   }
   const auto bytes = envelope.SerializeAsString();
   return {bytes.begin(), bytes.end()};
}

} // namespace

/// The cache holds only a run it can check: each message chains from the one before it, from where it started.
/// A gap, a broken link, or a different message at a held index is a discontinuity; a repeat is not.
BOOST_AUTO_TEST_CASE(outbound_message_cache_holds_only_a_chain_it_can_check) try {
   namespace detail = sysio::outpost_ethereum_client_detail;
   using result     = detail::follow_result;
   const std::string zero(evm_abi_word_hex_chars, '0');
   const std::string first_hash{chain_after_first_sample};
   const std::string second_hash{chain_after_second_sample};
   const std::vector<char> first{0x01};
   const std::vector<char> second{0x02, 0x03};
   const uint64_t c = test_cursor_message_end;

   detail::outbound_message_cache cache;
   BOOST_CHECK(!cache.started());
   BOOST_CHECK(cache.follow(followed(c, first_hash, first, 1)) == result::discontinuous);

   // Every start and every clear moves the generation; taking messages in and forgetting them does not.
   const uint64_t unstarted = cache.generation();
   cache.reset({.chain_hash = zero, .message_end = c});
   const uint64_t generation = cache.generation();
   BOOST_CHECK_NE(generation, unstarted);
   BOOST_CHECK(cache.follow(followed(c - 1, first_hash, first, 1)) == result::behind);
   BOOST_CHECK(cache.follow(followed(c + 1, second_hash, second, 2)) == result::discontinuous);   // a gap
   BOOST_CHECK(cache.follow(followed(c, second_hash, first, 1)) == result::discontinuous);       // a broken link
   BOOST_CHECK(cache.follow(followed(c, first_hash, first, 1)) == result::appended);
   BOOST_CHECK(cache.follow(followed(c, first_hash, first, 1)) == result::duplicate);
   BOOST_CHECK(cache.follow(followed(c + 1, second_hash, second, 2)) == result::appended);
   BOOST_CHECK(cache.follow(followed(c + 1, second_hash, first, 3)) == result::discontinuous);   // replaced
   BOOST_CHECK_EQUAL(cache.end(), c + 2);

   const auto both = cache.between({.chain_hash = zero, .message_end = c}, {.chain_hash = second_hash, .message_end = c + 2});
   BOOST_REQUIRE(both);
   BOOST_CHECK(*both == (std::vector<std::vector<char>>{first, second}));
   const auto last = cache.between({.chain_hash = first_hash, .message_end = c + 1},
                                   {.chain_hash = second_hash, .message_end = c + 2});
   BOOST_REQUIRE(last);
   BOOST_CHECK(*last == (std::vector<std::vector<char>>{second}));
   const auto none = cache.between({.chain_hash = first_hash, .message_end = c + 1},
                                   {.chain_hash = first_hash, .message_end = c + 1});
   BOOST_REQUIRE(none);
   BOOST_CHECK(none->empty());
   // An end the held messages do not reach, or reach with another hash, or a start off the chain: nothing.
   BOOST_CHECK(!cache.between({.chain_hash = zero, .message_end = c}, {.chain_hash = second_hash, .message_end = c + 3}));
   BOOST_CHECK(!cache.between({.chain_hash = zero, .message_end = c}, {.chain_hash = first_hash, .message_end = c + 2}));
   BOOST_CHECK(!cache.between({.chain_hash = second_hash, .message_end = c}, {.chain_hash = second_hash, .message_end = c + 2}));

   BOOST_CHECK_EQUAL(cache.begin(), c);
   cache.forget_before(c + 1);
   BOOST_CHECK_EQUAL(cache.begin(), c + 1);
   BOOST_CHECK(!cache.between({.chain_hash = zero, .message_end = c}, {.chain_hash = second_hash, .message_end = c + 2}));
   BOOST_CHECK(cache.between({.chain_hash = first_hash, .message_end = c + 1},
                             {.chain_hash = second_hash, .message_end = c + 2}));
   BOOST_CHECK(cache.follow(followed(c, first_hash, first, 1)) == result::behind);
   BOOST_CHECK_EQUAL(cache.generation(), generation);

   cache.clear();
   BOOST_CHECK(!cache.started());
   BOOST_CHECK_EQUAL(cache.end(), 0u);
   BOOST_CHECK_NE(cache.generation(), generation);
} FC_LOG_AND_RETHROW();

/// A publication matches the settled finalization only with the epoch, the timestamp, the previous envelope's
/// settled checksum (the empty field before the first) and exactly the messages that chain from the epoch's start
/// to its finalized end.
BOOST_AUTO_TEST_CASE(envelope_matches_only_the_finalized_envelope) try {
   namespace detail = sysio::outpost_ethereum_client_detail;
   const std::string zero(evm_abi_word_hex_chars, '0');
   const auto earlier  = encoded_outbound_message('a');
   const auto first    = encoded_outbound_message('b');
   const auto second   = encoded_outbound_message('c');
   const auto previous = fc::sha256::hash(std::string("previous envelope"));
   const auto other    = fc::sha256::hash(std::string("another envelope"));
   const detail::outbound_chain_point start{.chain_hash  = detail::outbound_chain_hash(zero, {earlier}),
                                            .message_end = test_cursor_message_end + 1};
   const detail::finalized_outbound finalized{
      .end = {.chain_hash = detail::outbound_chain_hash(start.chain_hash, {first, second}),
              .message_end = start.message_end + 2},
      .timestamp_ms = test_finalized_timestamp,
      .first_message_block = test_first_message_block,
      .published_block = 0,
   };
   const auto matches = [&](const std::vector<char>& envelope) {
      return detail::envelope_matches_finalized(envelope, test_wire_epoch, finalized, start, previous);
   };
   const auto envelope = [&](uint32_t epoch, uint64_t timestamp_ms, const std::vector<std::vector<char>>& messages) {
      return published_envelope(epoch, timestamp_ms, previous, messages);
   };

   BOOST_CHECK(matches(envelope(test_wire_epoch, test_finalized_timestamp, {first, second})));
   BOOST_CHECK(!matches(envelope(test_different_wire_epoch, test_finalized_timestamp, {first, second})));
   BOOST_CHECK(!matches(envelope(test_wire_epoch, test_finalized_timestamp + 1, {first, second})));
   BOOST_CHECK(!matches(envelope(test_wire_epoch, test_finalized_timestamp, {first, earlier})));
   BOOST_CHECK(!matches(envelope(test_wire_epoch, test_finalized_timestamp, {first})));
   // The previous epoch's last message carried along: one message too many from the epoch's start.
   BOOST_CHECK(!matches(envelope(test_wire_epoch, test_finalized_timestamp, {earlier, first, second})));
   BOOST_CHECK(!matches(std::vector<char>{malformed_envelope_byte}));

   // The right messages under the wrong predecessor: another envelope's digest, or none at all.
   BOOST_CHECK(!matches(published_envelope(test_wire_epoch, test_finalized_timestamp, other, {first, second})));
   BOOST_CHECK(!matches(published_envelope(test_wire_epoch, test_finalized_timestamp, std::nullopt, {first, second})));

   // The outpost's first envelope names no predecessor: the empty field matches, and any digest does not.
   const auto matches_first = [&](const std::vector<char>& candidate) {
      return detail::envelope_matches_finalized(candidate, test_wire_epoch, finalized, start, std::nullopt);
   };
   BOOST_CHECK(
      matches_first(published_envelope(test_wire_epoch, test_finalized_timestamp, std::nullopt, {first, second})));
   BOOST_CHECK(
      !matches_first(published_envelope(test_wire_epoch, test_finalized_timestamp, previous, {first, second})));
} FC_LOG_AND_RETHROW();

/// A finalization event matches a record only on the same end hash, end message and timestamp; the block the epoch
/// was published in is not part of its finalization.
BOOST_AUTO_TEST_CASE(same_finalization_requires_the_same_end_and_timestamp) try {
   namespace detail = sysio::outpost_ethereum_client_detail;
   const detail::finalized_epoch_event noted{
      .epoch_index   = test_wire_epoch,
      .first_message = test_cursor_message_end,
      .end = {.chain_hash = std::string(chain_after_second_sample), .message_end = test_cursor_message_end + 2},
      .timestamp_ms  = test_finalized_timestamp,
   };
   const detail::finalized_outbound settled{
      .end                 = noted.end,
      .timestamp_ms        = test_finalized_timestamp,
      .first_message_block = test_first_message_block,
      .published_block     = 0,
   };
   BOOST_CHECK(detail::same_finalization(noted, settled));

   auto published            = settled;
   published.published_block = test_published_block;
   BOOST_CHECK(detail::same_finalization(noted, published));

   auto other_hash           = settled;
   other_hash.end.chain_hash = std::string(chain_after_first_sample);
   BOOST_CHECK(!detail::same_finalization(noted, other_hash));

   auto other_end            = settled;
   other_end.end.message_end = test_cursor_message_end + 1;
   BOOST_CHECK(!detail::same_finalization(noted, other_end));

   auto other_time         = settled;
   other_time.timestamp_ms = test_finalized_timestamp + 1;
   BOOST_CHECK(!detail::same_finalization(noted, other_time));
} FC_LOG_AND_RETHROW();

/// Turns are counted from the tip block: the finalizer's blocks first, no seat's, then each seat in order for its
/// turn's blocks, exactly one seat at every head, and after the last seat the order starts again. A seat outside the
/// group and an empty group are never due, and the top of the block range does not overflow.
BOOST_AUTO_TEST_CASE(publication_turn_due_counts_turns_from_the_tip_block) try {
   namespace detail = sysio::outpost_ethereum_client_detail;
   constexpr uint64_t tip        = test_tip_block;
   constexpr uint64_t first_turn = tip + detail::PUBLICATION_FINALIZER_BLOCKS;
   constexpr uint32_t group      = test_group_size;
   constexpr uint64_t last_block = std::numeric_limits<uint64_t>::max();
   const auto         seat_due   = [&](uint64_t head) -> std::optional<uint32_t> {
      std::optional<uint32_t> due;
      for (uint32_t seat = 0; seat < group; ++seat) {
         if (!detail::publication_turn_due(tip, seat, group, head)) continue;
         BOOST_CHECK_MESSAGE(!due, "two seats are due at block " << head);
         due = seat;
      }
      return due;
   };

   BOOST_CHECK(!seat_due(0));
   BOOST_CHECK(!seat_due(tip - 1));
   for (uint64_t head = tip; head < first_turn; ++head) BOOST_CHECK(!seat_due(head));
   for (uint64_t round = 0; round < 2; ++round) {
      for (uint32_t seat = 0; seat < group; ++seat) {
         for (uint64_t block = 0; block < publication_turn_blocks; ++block) {
            const uint64_t head = first_turn + (round * group + seat) * publication_turn_blocks + block;
            BOOST_CHECK_EQUAL(seat_due(head).value_or(group), seat);
         }
      }
   }

   BOOST_CHECK(!detail::publication_turn_due(tip, group, group, first_turn));
   BOOST_CHECK(!detail::publication_turn_due(tip, 0, 0, first_turn));
   BOOST_CHECK(!detail::publication_turn_due(last_block, 0, group, last_block));
   BOOST_CHECK(detail::publication_turn_due(last_block - detail::PUBLICATION_FINALIZER_BLOCKS, 0, group, last_block));
   BOOST_CHECK(detail::publication_turn_due(0, 0, 1, last_block));
} FC_LOG_AND_RETHROW();

namespace {

/// An outpost reading OPP's outbound side, with the typed views stubbed per epoch and the logs scripted on the
/// fake node. Reads at the read confirmation see `settled_*`; the head check before a publication sees `head_*`.
struct outbound_read_fixture : scripted_opp {
   relay_test_stack                                    stack;
   std::shared_ptr<sysio::opp_contract_client>         typed_opp;
   std::shared_ptr<sysio::opp_inbound_contract_client> inbound;
   scripted_roster                                     roster;
   std::unique_ptr<sysio::outpost_ethereum_client>     outpost;

   std::vector<char> read(uint32_t epoch) {
      return outpost->read_inbound_envelope(epoch, fc::seconds(test_rpc_deadline_seconds));
   }
   /// Read `epoch` at `head`.
   std::vector<char> read_at(uint32_t epoch, uint64_t head) {
      stack.rpc->head_block = fc::uint256{head};
      return read(epoch);
   }
   void follow() { outpost->follow_outpost(fc::seconds(test_rpc_deadline_seconds)); }
};

/// An outpost reading OPP's outbound side, with OPPInbound only for its roster: seat 0 of a group of
/// `test_group_size`, so a waiting epoch finalized in `test_tip_block` is the relay's to publish at the default head.
/// `with_inbound` false leaves OPPInbound out, as a relay that only reads.
std::unique_ptr<outbound_read_fixture> create_outbound_read_fixture(bool with_inbound = true) {
   auto fixture   = std::make_unique<outbound_read_fixture>();
   fixture->stack = create_relay_test_stack();
   const std::string opp_address{test_opp_address};
   auto abis = load_abi_fixture(opp_abi_fixture);
   fixture->typed_opp = fixture->stack.eth_client->get_contract<sysio::opp_contract_client>(opp_address, abis);
   stub_opp(*fixture->typed_opp, *fixture, fixture->stack.rpc, fixture->stack.entry);
   std::string inbound_address;
   if (with_inbound) {
      inbound_address          = std::string(test_opp_inbound_address);
      const auto inbound_abis  = load_abi_fixture(opp_inbound_abi_fixture);
      fixture->inbound =
         fixture->stack.eth_client->get_contract<sysio::opp_inbound_contract_client>(inbound_address, inbound_abis);
      stub_roster(*fixture->inbound, fixture->roster);
      abis.insert(abis.end(), inbound_abis.begin(), inbound_abis.end());
   }
   fixture->outpost = std::make_unique<sysio::outpost_ethereum_client>(
      fixture->stack.entry, opp_address, inbound_address, abis, test_outpost_chain_code, test_evm_chain_id);
   fixture->roster.relay_address = fixture->outpost->signer_address_hex();
   return fixture;
}

/// The two-message epoch the publication cases finalize: `0x01` and `0x0203` after a zero-word cursor at message
/// `test_cursor_message_end`, scripted on `opp` and as logs on `rpc` from `test_first_message_block` on, finalized
/// in `test_tip_block`. The finalization's log comes first, so a case dropping the last log drops a message.
void script_two_message_epoch(scripted_opp& opp, scripted_rpc& rpc, uint32_t epoch) {
   opp.cursor = encode_outbound_cursor_result(std::string(evm_abi_word_hex_chars, '0'), test_cursor_message_end);
   opp.finalize(epoch, chain_after_second_sample, test_cursor_message_end + 2);
   rpc.logs = {
      outbound_epoch_finalized_log(test_tip_block, epoch, test_cursor_message_end, test_cursor_message_end + 2,
                                   chain_after_second_sample),
      outbound_message_log(test_first_message_block, test_cursor_message_end, chain_after_first_sample, {0x01}),
      outbound_message_log(test_first_message_block + 1, test_cursor_message_end + 1, chain_after_second_sample,
                           {0x02, 0x03}),
   };
}

} // namespace

/// Nothing is read, and nothing published, for an epoch the outpost has not finalized: its record is read at the
/// read confirmation and at the head, and nothing else, no turns either.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_waits_for_the_finalized_epoch) try {
   auto fixture = create_outbound_read_fixture();
   BOOST_CHECK(fixture->read(test_wire_epoch).empty());
   BOOST_CHECK(fixture->publications.empty());
   BOOST_CHECK(fixture->stack.rpc->log_filters.empty());
   BOOST_CHECK(fixture->stack.rpc->finalization_log_filters.empty());
   BOOST_CHECK_EQUAL(fixture->roster.consensus_reads, 0u);
   BOOST_REQUIRE_EQUAL(fixture->finalized_read_blocks.size(), 2u);
   BOOST_CHECK(fixture->finalized_read_blocks.front() ==
               block_number_or_tag_t{pinned_block_hex(fixture->stack.rpc->settled_block())});
   BOOST_CHECK(fixture->finalized_read_blocks.back() == block_number_or_tag_t{pinned_block_hex(test_head_block)});
} FC_LOG_AND_RETHROW();

/// A finalized, unpublished epoch that is next in line is published on the relay's turn from its `OutboundMessage`
/// logs, read from the envelope's first-message block to the head (nothing was followed), re-chained against the
/// finalized end first.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_publishes_the_next_finalized_epoch) try {
   auto fixture = create_outbound_read_fixture();
   fixture->settled_latest_published = test_stale_wire_epoch;
   fixture->head_latest_published    = test_stale_wire_epoch;
   script_two_message_epoch(*fixture, *fixture->stack.rpc, test_wire_epoch);

   BOOST_CHECK(fixture->read(test_wire_epoch).empty());

   BOOST_REQUIRE_EQUAL(fixture->publications.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->publications.front().first, test_wire_epoch);
   BOOST_REQUIRE_EQUAL(fixture->publications.front().second.size(), 2u);
   BOOST_CHECK_EQUAL(fc::to_lower(fixture->publications.front().second[0]), "01");
   BOOST_CHECK_EQUAL(fc::to_lower(fixture->publications.front().second[1]), "0203");
   BOOST_REQUIRE_EQUAL(fixture->stack.rpc->log_filters.size(), 1u);
   const auto& filter = fixture->stack.rpc->log_filters.front();
   BOOST_CHECK_EQUAL(filter["fromBlock"].as_string(), pinned_block_hex(test_first_message_block));
   BOOST_CHECK_EQUAL(filter["toBlock"].as_string(), pinned_block_hex(test_head_block));
} FC_LOG_AND_RETHROW();

/// An epoch with no messages publishes with an empty list, and reads no logs to do it.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_publishes_an_empty_epoch_without_reading_logs) try {
   auto fixture = create_outbound_read_fixture();
   fixture->settled_latest_published = test_stale_wire_epoch;
   fixture->head_latest_published    = test_stale_wire_epoch;
   fixture->cursor = encode_outbound_cursor_result(chain_after_first_sample, test_cursor_message_end);
   fixture->finalize(test_wire_epoch, chain_after_first_sample, test_cursor_message_end);
   fixture->stack.rpc->logs = {outbound_epoch_finalized_log(test_tip_block, test_wire_epoch, test_cursor_message_end,
                                                            test_cursor_message_end, chain_after_first_sample)};

   BOOST_CHECK(fixture->read(test_wire_epoch).empty());
   BOOST_REQUIRE_EQUAL(fixture->publications.size(), 1u);
   BOOST_CHECK(fixture->publications.front().second.empty());
   BOOST_CHECK(fixture->stack.rpc->log_filters.empty());
} FC_LOG_AND_RETHROW();

/// A publication read from the logs reads only as far as the epoch's last message. Here the epoch's messages all
/// lie in the first of three ranges to the head, and the node holds every later query past the deadline (or
/// refuses it): the envelope is still published, from that one query.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_publishes_from_the_logs_only_as_far_as_the_epoch_reaches) try {
   constexpr uint64_t stretch = 2'500;
   for (const auto outage : magic_enum::enum_values<scripted_log_outage>()) {
      BOOST_TEST_CONTEXT("outage " << magic_enum::enum_name(outage)) {
         auto fixture = create_outbound_read_fixture();
         fixture->settled_latest_published = test_stale_wire_epoch;
         fixture->head_latest_published    = test_stale_wire_epoch;
         script_two_message_epoch(*fixture, *fixture->stack.rpc, test_wire_epoch);
         auto& rpc                     = *fixture->stack.rpc;
         const uint64_t head           = test_first_message_block + stretch;
         rpc.head_block                = fc::uint256{head};
         rpc.log_queries_before_outage = 1;
         rpc.log_outage                = outage;
         rpc.logs.front()              = outbound_epoch_finalized_log(
            head - sysio::outpost_ethereum_client_detail::PUBLICATION_FINALIZER_BLOCKS, test_wire_epoch,
            test_cursor_message_end, test_cursor_message_end + 2, chain_after_second_sample);

         BOOST_CHECK(fixture->read(test_wire_epoch).empty());
         BOOST_REQUIRE_EQUAL(fixture->publications.size(), 1u);
         BOOST_CHECK_EQUAL(fixture->publications.front().second.size(), 2u);
         BOOST_REQUIRE_EQUAL(rpc.log_filters.size(), 1u);
         BOOST_CHECK_EQUAL(rpc.log_filters.front()["fromBlock"].as_string(),
                           pinned_block_hex(test_first_message_block));
      }
   }
} FC_LOG_AND_RETHROW();

/// Nothing is paid for a publication that would revert or do nothing: messages missing from the logs, messages
/// that do not chain to the finalized end, or an epoch another relay already published at the head.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_does_not_publish_what_the_outpost_would_refuse) try {
   {
      auto fixture = create_outbound_read_fixture();
      fixture->settled_latest_published = test_stale_wire_epoch;
      fixture->head_latest_published    = test_stale_wire_epoch;
      script_two_message_epoch(*fixture, *fixture->stack.rpc, test_wire_epoch);
      fixture->stack.rpc->logs.pop_back();
      BOOST_CHECK(fixture->read(test_wire_epoch).empty());
      BOOST_CHECK(fixture->publications.empty());
      BOOST_CHECK_EQUAL(fixture->roster.consensus_reads, 1u);   // On its turn.
   }
   {
      auto fixture = create_outbound_read_fixture();
      fixture->settled_latest_published = test_stale_wire_epoch;
      fixture->head_latest_published    = test_stale_wire_epoch;
      script_two_message_epoch(*fixture, *fixture->stack.rpc, test_wire_epoch);
      fixture->finalize(test_wire_epoch, chain_after_first_sample, test_cursor_message_end + 2);
      fixture->stack.rpc->logs.front() =
         outbound_epoch_finalized_log(test_tip_block, test_wire_epoch, test_cursor_message_end,
                                      test_cursor_message_end + 2, chain_after_first_sample);
      BOOST_CHECK(fixture->read(test_wire_epoch).empty());
      BOOST_CHECK(fixture->publications.empty());
      BOOST_CHECK_EQUAL(fixture->roster.consensus_reads, 1u);   // On its turn.
   }
   {
      auto fixture = create_outbound_read_fixture();
      fixture->settled_latest_published = test_stale_wire_epoch;
      fixture->head_latest_published    = test_wire_epoch;
      script_two_message_epoch(*fixture, *fixture->stack.rpc, test_wire_epoch);
      BOOST_CHECK(fixture->read(test_wire_epoch).empty());
      BOOST_CHECK(fixture->publications.empty());
   }
} FC_LOG_AND_RETHROW();

namespace {

/// An outbound read fixture with `test_wire_epoch` finalized over two messages in `test_tip_block` and waiting for
/// publication.
std::unique_ptr<outbound_read_fixture> create_waiting_epoch_fixture(bool with_inbound = true) {
   auto fixture                      = create_outbound_read_fixture(with_inbound);
   fixture->settled_latest_published = test_stale_wire_epoch;
   fixture->head_latest_published    = test_stale_wire_epoch;
   script_two_message_epoch(*fixture, *fixture->stack.rpc, test_wire_epoch);
   return fixture;
}

/// The first head of the turn after `turns` whole turns past the finalizer's blocks of an epoch finalized in
/// `test_tip_block`.
constexpr uint64_t turn_start(uint64_t turns) { return test_head_block + turns * publication_turn_blocks; }

} // namespace

/// A member publishes a waiting epoch only on its own turn, counted from the block the epoch was finalized in. Seat 1
/// of three sends nothing, and reads no messages, from the tip block through the finalizer's blocks and seat 0's
/// turn, and publishes once its own turn comes. The tip block and the seat are read once for the epoch, not per
/// poll.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_publishes_only_on_its_turn) try {
   auto fixture             = create_waiting_epoch_fixture();
   fixture->roster.own_seat = 1;

   for (uint64_t head = test_tip_block; head < turn_start(1); ++head) {
      BOOST_CHECK(fixture->read_at(test_wire_epoch, head).empty());
   }
   BOOST_CHECK(fixture->publications.empty());
   BOOST_CHECK(fixture->stack.rpc->log_filters.empty());

   BOOST_CHECK(fixture->read_at(test_wire_epoch, turn_start(1)).empty());
   BOOST_REQUIRE_EQUAL(fixture->publications.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->publications.front().first, test_wire_epoch);
   BOOST_CHECK_EQUAL(fixture->publications.front().second.size(), 2u);
   BOOST_REQUIRE_EQUAL(fixture->stack.rpc->finalization_log_filters.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->stack.rpc->finalization_log_filters.front()["fromBlock"].as_string(),
                     pinned_block_hex(test_first_message_block));
   BOOST_CHECK_EQUAL(fixture->roster.consensus_reads, 1u);
   BOOST_CHECK_EQUAL(fixture->roster.seat_reads, 2u);
} FC_LOG_AND_RETHROW();

/// After the last seat's turn the order starts again: a member that missed its turn publishes on its next one, a
/// whole round of the group later, and on no other seat's turn in between.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_takes_its_turn_again_after_the_whole_group) try {
   auto fixture = create_waiting_epoch_fixture();
   for (uint64_t head = turn_start(1); head < turn_start(test_group_size); ++head) {
      BOOST_CHECK(fixture->read_at(test_wire_epoch, head).empty());
   }
   BOOST_CHECK(fixture->publications.empty());

   BOOST_CHECK(fixture->read_at(test_wire_epoch, turn_start(test_group_size)).empty());
   BOOST_REQUIRE_EQUAL(fixture->publications.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->publications.front().first, test_wire_epoch);
} FC_LOG_AND_RETHROW();

/// A reorg that finalizes the epoch again, in a later block, restarts the turns from that block: once the record at
/// the head is no longer the finalization the turns were read for, the relay reads them again. The head that was
/// seat 1's turn under the first finalization is seat 0's under the second.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_reads_the_turns_again_for_a_new_finalization) try {
   constexpr uint64_t refinalized_later_ms = 12'000;
   auto               fixture              = create_waiting_epoch_fixture();
   const uint64_t     head                 = turn_start(1);
   BOOST_CHECK(fixture->read_at(test_wire_epoch, head).empty());
   BOOST_CHECK(fixture->publications.empty());

   fixture->head_finalized[test_wire_epoch] = encode_finalized_outbound_result(
      chain_after_second_sample, test_cursor_message_end + 2, test_finalized_timestamp + refinalized_later_ms,
      test_first_message_block, 0);
   fixture->stack.rpc->logs.front() = outbound_epoch_finalized_log(
      head - sysio::outpost_ethereum_client_detail::PUBLICATION_FINALIZER_BLOCKS, test_wire_epoch,
      test_cursor_message_end, test_cursor_message_end + 2, chain_after_second_sample,
      test_finalized_timestamp + refinalized_later_ms);

   BOOST_CHECK(fixture->read_at(test_wire_epoch, head).empty());
   BOOST_REQUIRE_EQUAL(fixture->publications.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->stack.rpc->finalization_log_filters.size(), 2u);
   BOOST_CHECK_EQUAL(fixture->roster.consensus_reads, 2u);
} FC_LOG_AND_RETHROW();

/// A relay with no turn publishes nothing at any head of a whole round of turns: one holding no seat in the group
/// relaying the next epoch, one whose OPPInbound maps that epoch to no group, and one without OPPInbound at all.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_publishes_nothing_without_a_seat) try {
   const auto read_a_round = [](outbound_read_fixture& fixture) {
      for (uint64_t head = test_tip_block; head < turn_start(test_group_size + 1); ++head) {
         BOOST_CHECK(fixture.read_at(test_wire_epoch, head).empty());
      }
      BOOST_CHECK(fixture.publications.empty());
      BOOST_CHECK(fixture.stack.rpc->log_filters.empty());
   };
   {
      auto fixture             = create_waiting_epoch_fixture();
      fixture->roster.own_seat = std::nullopt;
      read_a_round(*fixture);
      BOOST_CHECK_EQUAL(fixture->roster.seat_reads, test_group_size);
   }
   {
      auto fixture           = create_waiting_epoch_fixture();
      fixture->roster.mapped = false;
      read_a_round(*fixture);
      BOOST_CHECK_EQUAL(fixture->roster.seat_reads, 0u);
   }
   {
      auto fixture = create_waiting_epoch_fixture(/*with_inbound=*/false);
      read_a_round(*fixture);
      BOOST_CHECK(fixture->stack.rpc->finalization_log_filters.empty());
   }
} FC_LOG_AND_RETHROW();

/// Turns are counted only from a call found finalizing the epoch as the head's record holds it. With no such log back
/// to the epoch's first message (a log of another finalization of the epoch does not count), nothing is published
/// and the turns are looked for again next poll; once the log is found, the relay publishes on its turn.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_publishes_nothing_until_it_finds_the_finalizing_call) try {
   constexpr uint64_t other_timestamp_ms = 12'000;
   auto               fixture            = create_waiting_epoch_fixture();
   auto&              rpc                = *fixture->stack.rpc;
   const auto         finalizing_log     = rpc.logs.front();
   rpc.logs.front() =
      outbound_epoch_finalized_log(test_tip_block, test_wire_epoch, test_cursor_message_end,
                                   test_cursor_message_end + 2, chain_after_second_sample,
                                   test_finalized_timestamp + other_timestamp_ms);
   BOOST_CHECK(fixture->read(test_wire_epoch).empty());
   BOOST_CHECK(fixture->publications.empty());
   BOOST_CHECK_EQUAL(rpc.finalization_log_filters.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->roster.consensus_reads, 0u);

   rpc.logs.front() = finalizing_log;
   BOOST_CHECK(fixture->read(test_wire_epoch).empty());
   BOOST_REQUIRE_EQUAL(fixture->publications.size(), 1u);
   BOOST_CHECK_EQUAL(rpc.finalization_log_filters.size(), 2u);
} FC_LOG_AND_RETHROW();

/// A waiting epoch is published at the head on the relay's turn before its finalization settles at the read
/// confirmation; it is delivered only once that is settled.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_publishes_before_the_finalization_settles) try {
   auto fixture                             = create_waiting_epoch_fixture();
   fixture->head_finalized[test_wire_epoch] = fixture->finalized.at(test_wire_epoch);
   fixture->finalized.erase(test_wire_epoch);

   BOOST_CHECK(fixture->read(test_wire_epoch).empty());
   BOOST_REQUIRE_EQUAL(fixture->publications.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->publications.front().first, test_wire_epoch);
} FC_LOG_AND_RETHROW();

/// A publication decided on the relay's turn is decided again where the chain stands once the journal is settled:
/// when settling let the chain move into another seat's turn, nothing is sent, and the relay publishes on its next
/// turn.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_publishes_nothing_once_its_turn_ended_while_settling) try {
   auto  fixture = create_waiting_epoch_fixture();
   auto& rpc     = *fixture->stack.rpc;
   rpc.on_latest_nonce_read = [&rpc]() { rpc.head_block = fc::uint256{turn_start(2)}; };
   BOOST_CHECK(fixture->read(test_wire_epoch).empty());
   BOOST_CHECK(fixture->publications.empty());

   rpc.on_latest_nonce_read = nullptr;
   BOOST_CHECK(fixture->read_at(test_wire_epoch, turn_start(test_group_size)).empty());
   BOOST_REQUIRE_EQUAL(fixture->publications.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->publications.front().first, test_wire_epoch);
} FC_LOG_AND_RETHROW();

/// A relay does not publish the epoch again behind its own earlier publication of it, sent but with its receipt not
/// yet seen. Settling the journal on its next turn waits that publication out, and one that landed past the block the
/// new publication was decided at has the epoch read again there: no longer waiting, nothing more is sent.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_does_not_publish_again_behind_its_own_publication) try {
   auto fixture                      = create_waiting_epoch_fixture();
   fixture->unconfirmed_publications = {1};
   BOOST_CHECK_THROW(fixture->read(test_wire_epoch), sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_REQUIRE_EQUAL(fixture->publications.size(), 1u);
   const auto submissions = fixture->outpost->submissions();
   BOOST_REQUIRE_EQUAL(submissions.size(), 1u);
   BOOST_CHECK(submissions.front().purpose == sysio::submission_purpose::publish);

   // It lands in the block after the head, which the next read still finds the epoch waiting at.
   const uint64_t landed = test_head_block + 1;
   fixture->stack.rpc->land(submissions.front().attempts.front().tx_hash,
                            submissions.front().transaction.nonce.convert_to<uint64_t>(), landed);
   fixture->later_publication = std::pair{landed, test_wire_epoch};

   BOOST_CHECK(fixture->read(test_wire_epoch).empty());
   BOOST_CHECK_EQUAL(fixture->publications.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->outpost->submissions().size(), 1u);
} FC_LOG_AND_RETHROW();

/// A published epoch is read from the `OPPEnvelope` logs of the block the outpost recorded, picking this epoch's
/// envelope out of any others there and skipping what does not decode. The checksum it is checked against is read
/// at the same settled block as the record naming that block.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_reads_the_publication_the_outpost_recorded) try {
   auto fixture = create_outbound_read_fixture();
   fixture->settled_latest_published = test_wire_epoch;
   fixture->finalize(test_wire_epoch, chain_after_second_sample, test_cursor_message_end + 2, test_published_block);
   const auto matching = serialize_envelope(test_wire_epoch);
   fixture->record_publication(test_wire_epoch, published_checksum(matching));
   fixture->stack.rpc->logs = {
      opp_envelope_log(test_published_block, serialize_envelope(test_stale_wire_epoch)),
      opp_envelope_log(test_published_block, std::vector<char>{malformed_envelope_byte}),
      opp_envelope_log(test_published_block, std::vector<char>(over_cap_envelope_bytes, oversized_envelope_fill_byte)),
      opp_envelope_log(test_published_block, matching),
      opp_envelope_log(test_published_block + 1, serialize_envelope(test_different_wire_epoch)),
   };

   BOOST_CHECK(fixture->read(test_wire_epoch) == matching);
   BOOST_CHECK(fixture->publications.empty());
   BOOST_REQUIRE_EQUAL(fixture->stack.rpc->log_filters.size(), 1u);
   const auto& filter = fixture->stack.rpc->log_filters.front();
   BOOST_CHECK_EQUAL(filter["fromBlock"].as_string(), pinned_block_hex(test_published_block));
   BOOST_CHECK_EQUAL(filter["toBlock"].as_string(), pinned_block_hex(test_published_block));
   const block_number_or_tag_t settled_block{pinned_block_hex(fixture->stack.rpc->settled_block())};
   BOOST_REQUIRE_EQUAL(fixture->finalized_read_blocks.size(), 1u);
   BOOST_CHECK(fixture->finalized_read_blocks.front() == settled_block);
   BOOST_REQUIRE_EQUAL(fixture->envelope_record_read_blocks.size(), 1u);
   BOOST_CHECK(fixture->envelope_record_read_blocks.front() == settled_block);

   // The recorded block carrying no envelope of this epoch reads as nothing yet.
   fixture->stack.rpc->logs = {opp_envelope_log(test_published_block, serialize_envelope(test_different_wire_epoch))};
   BOOST_CHECK(fixture->read(test_wire_epoch).empty());
} FC_LOG_AND_RETHROW();

/// Only the envelope whose digest the outpost recorded at the read confirmation is delivered from the block that
/// record names. The logs come from another read than the record, possibly from a node on another fork: a log of
/// the same epoch with other bytes is skipped, and with no checksum to check against nothing is read at all.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_delivers_only_the_settled_checksum) try {
   auto fixture = create_outbound_read_fixture();
   fixture->settled_latest_published = test_wire_epoch;
   fixture->finalize(test_wire_epoch, chain_after_second_sample, test_cursor_message_end + 2, test_published_block);
   const auto settled = published_envelope(test_wire_epoch, test_finalized_timestamp, std::nullopt, {});
   const auto forked  = published_envelope(test_wire_epoch, test_finalized_timestamp + 1, std::nullopt, {});
   fixture->record_publication(test_wire_epoch, published_checksum(settled));

   // The block holds only a log of the epoch with other bytes: nothing is delivered.
   fixture->stack.rpc->logs = {opp_envelope_log(test_published_block, forked)};
   BOOST_CHECK(fixture->read(test_wire_epoch).empty());

   // Beside the settled one it is skipped, whichever comes first.
   fixture->stack.rpc->logs = {opp_envelope_log(test_published_block, forked),
                               opp_envelope_log(test_published_block, settled)};
   BOOST_CHECK(fixture->read(test_wire_epoch) == settled);

   // No checksum at the read confirmation, though the finalized record there names a publication (reads that
   // disagree): nothing is read, and nothing delivered.
   fixture->envelope_records.clear();
   const auto log_reads = fixture->stack.rpc->log_filters.size();
   BOOST_CHECK(fixture->read(test_wire_epoch).empty());
   BOOST_CHECK_EQUAL(fixture->stack.rpc->log_filters.size(), log_reads);
   BOOST_CHECK(fixture->publications.empty());
} FC_LOG_AND_RETHROW();

/// Reads follow the read confirmation: at a tag confirmation, the finalized record is read at the tag itself.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_reads_at_the_read_confirmation) try {
   for (const auto tag : {block_tag_t::finalized, block_tag_t::safe}) {
      auto fixture = create_outbound_read_fixture();
      fixture->stack.entry->read_confirmation = ethereum_read_confirmation{.tag = tag};
      fixture->read(test_wire_epoch);
      BOOST_REQUIRE_EQUAL(fixture->finalized_read_blocks.size(), 2u);
      BOOST_CHECK(fixture->finalized_read_blocks.front() == block_number_or_tag_t{tag});
   }
} FC_LOG_AND_RETHROW();

namespace {

/// What `script_head_publication` scripts: the epoch's messages, and the settled checksum of the previous epoch's
/// envelope, which the epoch's header names.
struct head_publication {
   std::vector<std::vector<char>> messages;
   fc::sha256                     previous;
};

/// Script `epoch` as finalized at the read confirmation over two parseable messages after the previous epoch's
/// end, the previous epoch as published there under a checksum, and `epoch` as published at the head in
/// `test_published_block`.
head_publication script_head_publication(outbound_read_fixture& fixture, uint32_t epoch) {
   namespace detail = sysio::outpost_ethereum_client_detail;
   const std::string zero(evm_abi_word_hex_chars, '0');
   std::vector<std::vector<char>> messages{encoded_outbound_message('b'), encoded_outbound_message('c')};
   const auto end_hash = detail::outbound_chain_hash(zero, messages);
   const auto previous = fc::sha256::hash(std::string("previous envelope"));
   fixture.finalized[epoch - 1] = encode_finalized_outbound_result(zero, test_cursor_message_end,
                                                                   test_finalized_timestamp, test_first_message_block, 0);
   fixture.record_publication(epoch - 1, previous);
   fixture.finalized[epoch] = encode_finalized_outbound_result(end_hash, test_cursor_message_end + 2,
                                                               test_finalized_timestamp, test_first_message_block, 0);
   fixture.head_finalized[epoch] = encode_finalized_outbound_result(
      end_hash, test_cursor_message_end + 2, test_finalized_timestamp, test_first_message_block, test_published_block);
   return {.messages = std::move(messages), .previous = previous};
}

} // namespace

/// Once the finalization is settled the envelope is fixed: a publication at the head that matches it is
/// delivered without waiting for its own block to settle. The previous epoch's checksum it names is read at the
/// read confirmation.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_delivers_a_head_publication_that_matches_the_settled_record) try {
   auto       fixture  = create_outbound_read_fixture();
   const auto scripted = script_head_publication(*fixture, test_wire_epoch);
   const auto envelope =
      published_envelope(test_wire_epoch, test_finalized_timestamp, scripted.previous, scripted.messages);
   fixture->stack.rpc->logs = {opp_envelope_log(test_published_block, envelope)};

   BOOST_CHECK(fixture->read(test_wire_epoch) == envelope);
   BOOST_CHECK(fixture->publications.empty());
   BOOST_REQUIRE_EQUAL(fixture->stack.rpc->log_filters.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->stack.rpc->log_filters.front()["fromBlock"].as_string(),
                     pinned_block_hex(test_published_block));
   BOOST_REQUIRE_EQUAL(fixture->envelope_record_read_blocks.size(), 1u);
   BOOST_CHECK(fixture->envelope_record_read_blocks.front() ==
               block_number_or_tag_t{pinned_block_hex(fixture->stack.rpc->settled_block())});
} FC_LOG_AND_RETHROW();

/// A publication at the head that does not match the settled finalization is not delivered.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_refuses_a_head_publication_that_does_not_match) try {
   {
      auto       fixture  = create_outbound_read_fixture();
      const auto scripted = script_head_publication(*fixture, test_wire_epoch);
      fixture->stack.rpc->logs = {opp_envelope_log(
         test_published_block,
         published_envelope(test_wire_epoch, test_finalized_timestamp + 1, scripted.previous, scripted.messages))};
      BOOST_CHECK(fixture->read(test_wire_epoch).empty());
   }
   {
      auto       fixture  = create_outbound_read_fixture();
      const auto scripted = script_head_publication(*fixture, test_wire_epoch);
      fixture->stack.rpc->logs = {opp_envelope_log(
         test_published_block, published_envelope(test_wire_epoch, test_finalized_timestamp, scripted.previous,
                                                  {encoded_outbound_message('b'), encoded_outbound_message('x')}))};
      BOOST_CHECK(fixture->read(test_wire_epoch).empty());
   }
} FC_LOG_AND_RETHROW();

/// A publication at the head must name the previous epoch's settled checksum: one naming another digest, or none,
/// is not delivered, and while that checksum cannot be read at the read confirmation nothing is read at all.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_refuses_a_head_publication_with_the_wrong_predecessor) try {
   for (const auto& named : {std::optional{fc::sha256::hash(std::string("another envelope"))},
                             std::optional<fc::sha256>{}}) {
      auto       fixture  = create_outbound_read_fixture();
      const auto scripted = script_head_publication(*fixture, test_wire_epoch);
      fixture->stack.rpc->logs = {opp_envelope_log(
         test_published_block,
         published_envelope(test_wire_epoch, test_finalized_timestamp, named, scripted.messages))};
      BOOST_CHECK(fixture->read(test_wire_epoch).empty());
      BOOST_CHECK(fixture->publications.empty());
   }
   {
      auto       fixture  = create_outbound_read_fixture();
      const auto scripted = script_head_publication(*fixture, test_wire_epoch);
      fixture->envelope_records.erase(test_wire_epoch - 1);
      fixture->stack.rpc->logs = {opp_envelope_log(
         test_published_block,
         published_envelope(test_wire_epoch, test_finalized_timestamp, scripted.previous, scripted.messages))};
      BOOST_CHECK(fixture->read(test_wire_epoch).empty());
      BOOST_CHECK(fixture->stack.rpc->log_filters.empty());
   }
} FC_LOG_AND_RETHROW();

/// The first epoch the outpost finalized has no predecessor: its publication at the head names none, and one that
/// names a digest is not delivered.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_delivers_the_first_head_publication_naming_no_predecessor) try {
   namespace detail = sysio::outpost_ethereum_client_detail;
   const std::string                    zero(evm_abi_word_hex_chars, '0');
   const std::vector<std::vector<char>> messages{encoded_outbound_message('b'), encoded_outbound_message('c')};
   const auto                           end_hash = detail::outbound_chain_hash(zero, messages);
   const auto script_first_epoch = [&](outbound_read_fixture& fixture) {
      fixture.finalized[test_wire_epoch] = encode_finalized_outbound_result(
         end_hash, messages.size(), test_finalized_timestamp, test_first_message_block, 0);
      fixture.head_finalized[test_wire_epoch] = encode_finalized_outbound_result(
         end_hash, messages.size(), test_finalized_timestamp, test_first_message_block, test_published_block);
   };
   {
      auto fixture = create_outbound_read_fixture();
      script_first_epoch(*fixture);
      const auto envelope = published_envelope(test_wire_epoch, test_finalized_timestamp, std::nullopt, messages);
      fixture->stack.rpc->logs = {opp_envelope_log(test_published_block, envelope)};
      BOOST_CHECK(fixture->read(test_wire_epoch) == envelope);
      BOOST_CHECK(fixture->envelope_record_read_blocks.empty());
   }
   {
      auto fixture = create_outbound_read_fixture();
      script_first_epoch(*fixture);
      fixture->stack.rpc->logs = {opp_envelope_log(
         test_published_block, published_envelope(test_wire_epoch, test_finalized_timestamp,
                                                  fc::sha256::hash(std::string("previous envelope")), messages))};
      BOOST_CHECK(fixture->read(test_wire_epoch).empty());
   }
} FC_LOG_AND_RETHROW();

/// A publication at the head is not read while the finalization it publishes is not yet settled.
BOOST_AUTO_TEST_CASE(read_inbound_envelope_waits_for_the_finalization_to_settle) try {
   auto       fixture  = create_outbound_read_fixture();
   const auto scripted = script_head_publication(*fixture, test_wire_epoch);
   fixture->finalized.erase(test_wire_epoch);
   fixture->stack.rpc->logs = {opp_envelope_log(
      test_published_block,
      published_envelope(test_wire_epoch, test_finalized_timestamp, scripted.previous, scripted.messages))};

   BOOST_CHECK(fixture->read(test_wire_epoch).empty());
   BOOST_CHECK(fixture->stack.rpc->log_filters.empty());
} FC_LOG_AND_RETHROW();

/// Following starts at the first message past the published cursor (the first unpublished finalized envelope's
/// first-message block), reads every block from there to the head, and then only the blocks after it. What it
/// holds is what the next publication carries, with no logs read for it.
BOOST_AUTO_TEST_CASE(follow_outpost_reads_every_block_from_the_first_unpublished_message) try {
   auto fixture = create_outbound_read_fixture();
   fixture->settled_latest_published = test_stale_wire_epoch;
   fixture->head_latest_published    = test_stale_wire_epoch;
   fixture->latest_finalized         = test_wire_epoch;
   script_two_message_epoch(*fixture, *fixture->stack.rpc, test_wire_epoch);
   auto& rpc = *fixture->stack.rpc;

   fixture->follow();
   BOOST_REQUIRE_EQUAL(rpc.log_filters.size(), 1u);
   BOOST_CHECK_EQUAL(rpc.log_filters[0]["fromBlock"].as_string(), pinned_block_hex(test_first_message_block));
   BOOST_CHECK_EQUAL(rpc.log_filters[0]["toBlock"].as_string(), pinned_block_hex(test_head_block));

   rpc.head_block = fc::uint256{test_head_block + 1};
   fixture->follow();
   BOOST_REQUIRE_EQUAL(rpc.log_filters.size(), 2u);
   BOOST_CHECK_EQUAL(rpc.log_filters[1]["fromBlock"].as_string(), pinned_block_hex(test_head_block + 1));
   BOOST_CHECK_EQUAL(rpc.log_filters[1]["toBlock"].as_string(), pinned_block_hex(test_head_block + 1));
   fixture->follow();   // No new block: nothing read.
   BOOST_CHECK_EQUAL(rpc.log_filters.size(), 2u);

   // On the relay's next turn, the followed messages are what it publishes.
   BOOST_CHECK(fixture->read_at(test_wire_epoch, turn_start(test_group_size)).empty());
   BOOST_REQUIRE_EQUAL(fixture->publications.size(), 1u);
   BOOST_REQUIRE_EQUAL(fixture->publications.front().second.size(), 2u);
   BOOST_CHECK_EQUAL(fc::to_lower(fixture->publications.front().second[0]), "01");
   BOOST_CHECK_EQUAL(fc::to_lower(fixture->publications.front().second[1]), "0203");
   BOOST_CHECK_EQUAL(rpc.log_filters.size(), 2u);
} FC_LOG_AND_RETHROW();

/// Messages the outpost's published cursor has passed are forgotten, whoever published them: a publication that
/// needs them again (here, after a reorg undid the one that passed them) reads them from the logs.
BOOST_AUTO_TEST_CASE(follow_outpost_forgets_what_the_outpost_published) try {
   auto fixture = create_outbound_read_fixture();
   fixture->settled_latest_published = test_stale_wire_epoch;
   fixture->head_latest_published    = test_stale_wire_epoch;
   fixture->latest_finalized         = test_wire_epoch;
   script_two_message_epoch(*fixture, *fixture->stack.rpc, test_wire_epoch);
   auto&      rpc    = *fixture->stack.rpc;
   const auto cursor = fixture->cursor;
   fixture->follow();
   BOOST_REQUIRE_EQUAL(rpc.log_filters.size(), 1u);

   // Another relay published the epoch: the cursor passed both messages.
   fixture->cursor = encode_outbound_cursor_result(chain_after_second_sample, test_cursor_message_end + 2);
   rpc.head_block  = fc::uint256{test_head_block + 1};
   fixture->follow();
   BOOST_REQUIRE_EQUAL(rpc.log_filters.size(), 2u);

   fixture->cursor = cursor;
   BOOST_CHECK(fixture->read_at(test_wire_epoch, turn_start(test_group_size)).empty());
   BOOST_REQUIRE_EQUAL(fixture->publications.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->publications.front().second.size(), 2u);
   BOOST_REQUIRE_EQUAL(rpc.log_filters.size(), 3u);
   BOOST_CHECK_EQUAL(rpc.log_filters[2]["fromBlock"].as_string(), pinned_block_hex(test_first_message_block));
} FC_LOG_AND_RETHROW();

/// A long idle stretch is read in ranges no wider than a hosted RPC allows, block after block, none skipped.
BOOST_AUTO_TEST_CASE(follow_outpost_reads_a_long_stretch_in_bounded_ranges) try {
   constexpr uint64_t max_range = 1'000;
   constexpr uint64_t stretch   = 2'500;
   auto fixture = create_outbound_read_fixture();
   fixture->open_first_block      = test_first_message_block;
   fixture->stack.rpc->head_block = fc::uint256{test_first_message_block + stretch};

   fixture->follow();
   const auto& filters = fixture->stack.rpc->log_filters;
   BOOST_REQUIRE_EQUAL(filters.size(), 3u);
   uint64_t next = test_first_message_block;
   for (const auto& filter : filters) {
      const auto from = parse_rpc_quantity(filter["fromBlock"], "fromBlock").convert_to<uint64_t>();
      const auto to   = parse_rpc_quantity(filter["toBlock"], "toBlock").convert_to<uint64_t>();
      BOOST_CHECK_EQUAL(from, next);
      BOOST_CHECK_LE(to - from + 1, max_range);
      next = to + 1;
   }
   BOOST_CHECK_EQUAL(next, test_first_message_block + stretch + 1);
} FC_LOG_AND_RETHROW();

/// A catch-up whose later range fails keeps every range it finished: each range is taken in and the cursor moved
/// past it before the next is read, so the next follow resumes at the range that failed instead of starting over,
/// whether the node refused that range or held it until the follow's deadline ran out. A catch-up longer than one
/// deadline therefore still gets through.
BOOST_AUTO_TEST_CASE(follow_outpost_keeps_the_ranges_a_failed_catch_up_finished) try {
   constexpr uint64_t stretch = 2'500;
   for (const auto outage : magic_enum::enum_values<scripted_log_outage>()) {
      BOOST_TEST_CONTEXT("outage " << magic_enum::enum_name(outage)) {
         auto  fixture = create_outbound_read_fixture();
         auto& rpc     = *fixture->stack.rpc;
         fixture->open_first_block     = test_first_message_block;
         rpc.head_block                = fc::uint256{test_first_message_block + stretch};
         rpc.log_queries_before_outage = 1;
         rpc.log_outage                = outage;

         BOOST_CHECK_THROW(fixture->follow(), fc::timeout_exception);
         BOOST_REQUIRE_EQUAL(rpc.log_filters.size(), 2u);
         const auto finished_to =
            parse_rpc_quantity(rpc.log_filters[0]["toBlock"], "toBlock").convert_to<uint64_t>();

         rpc.log_queries_before_outage.reset();
         fixture->follow();
         BOOST_REQUIRE_GT(rpc.log_filters.size(), 2u);
         // The retry starts after the range the first call finished, and reads on to the head.
         BOOST_CHECK_EQUAL(parse_rpc_quantity(rpc.log_filters[2]["fromBlock"], "fromBlock").convert_to<uint64_t>(),
                           finished_to + 1);
         BOOST_CHECK_EQUAL(parse_rpc_quantity(rpc.log_filters.back()["toBlock"], "toBlock").convert_to<uint64_t>(),
                           test_first_message_block + stretch);
      }
   }
} FC_LOG_AND_RETHROW();

/// Following starts at the first envelope that holds a message: an early-closed envelope waiting for an epoch,
/// else the open envelope; with nothing pending it starts at the next block.
BOOST_AUTO_TEST_CASE(follow_outpost_starts_at_the_first_envelope_holding_a_message) try {
   constexpr uint64_t cut_first_block  = 80;
   constexpr uint64_t open_first_block = 90;
   {
      auto fixture = create_outbound_read_fixture();
      fixture->cuts_assigned    = 1;
      fixture->waiting_cuts     = {encode_outbound_cut_result(chain_after_first_sample, 4, cut_first_block)};
      fixture->open_first_block = open_first_block;
      fixture->follow();
      BOOST_REQUIRE_EQUAL(fixture->stack.rpc->log_filters.size(), 1u);
      BOOST_CHECK_EQUAL(fixture->stack.rpc->log_filters[0]["fromBlock"].as_string(), pinned_block_hex(cut_first_block));
   }
   {
      auto fixture = create_outbound_read_fixture();
      fixture->open_first_block = open_first_block;
      fixture->follow();
      BOOST_REQUIRE_EQUAL(fixture->stack.rpc->log_filters.size(), 1u);
      BOOST_CHECK_EQUAL(fixture->stack.rpc->log_filters[0]["fromBlock"].as_string(), pinned_block_hex(open_first_block));
   }
   {
      auto fixture = create_outbound_read_fixture();
      fixture->follow();
      BOOST_CHECK(fixture->stack.rpc->log_filters.empty());
      fixture->stack.rpc->head_block = fc::uint256{test_head_block + 1};
      fixture->follow();
      BOOST_REQUIRE_EQUAL(fixture->stack.rpc->log_filters.size(), 1u);
      BOOST_CHECK_EQUAL(fixture->stack.rpc->log_filters[0]["fromBlock"].as_string(),
                        pinned_block_hex(test_head_block + 1));
   }
} FC_LOG_AND_RETHROW();

/// A followed message replaced by a reorg breaks the chain the cache holds: the next follow starts again from
/// the outpost's state and reads the pending epoch's blocks again.
BOOST_AUTO_TEST_CASE(follow_outpost_starts_again_when_a_followed_message_is_replaced) try {
   auto fixture = create_outbound_read_fixture();
   fixture->settled_latest_published = test_stale_wire_epoch;
   fixture->head_latest_published    = test_stale_wire_epoch;
   fixture->latest_finalized         = test_wire_epoch;
   script_two_message_epoch(*fixture, *fixture->stack.rpc, test_wire_epoch);
   auto& rpc = *fixture->stack.rpc;
   fixture->follow();

   rpc.head_block = fc::uint256{test_head_block + 1};
   rpc.logs.push_back(outbound_message_log(test_head_block + 1, test_cursor_message_end + 1, chain_after_first_sample,
                                           {0x09}));
   fixture->follow();
   fixture->follow();
   BOOST_REQUIRE_EQUAL(rpc.log_filters.size(), 3u);
   BOOST_CHECK_EQUAL(rpc.log_filters[2]["fromBlock"].as_string(), pinned_block_hex(test_first_message_block));
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(read_emitted_envelope_digest_reads_the_outpost_record) try {
   auto clean_app = gsl_lite::finally([]() {
      appbase::application::reset_app_singleton();
   });
   auto tester = create_app();
   auto sig_provider = tester->plugin().create_provider(
      std::string(latest_slot_test_entry_id),
      chain_kind_ethereum,
      chain_key_type_ethereum,
      std::string(latest_slot_test_public_key),
      to_private_key_spec(std::string(latest_slot_test_private_key)));

   const std::string opp_address{test_opp_address};
   auto make_outpost = [&](std::vector<fc::network::ethereum::abi::contract> abis) {
      ethereum_transaction_policy transaction_policy{
         .client_id = std::string(latest_slot_test_entry_id),
         .chain_id = test_evm_chain_id,
         .max_priority_fee_per_gas = maximum_ethereum_transaction_policy_value(),
         .max_fee_per_gas = maximum_ethereum_transaction_policy_value(),
         .max_gas_limit = maximum_ethereum_transaction_policy_value(),
         .max_total_native_cost = maximum_ethereum_transaction_policy_value(),
      };
      auto eth_client = std::make_shared<scripted_ethereum_client>(sig_provider, std::move(transaction_policy),
                                                                   std::make_shared<scripted_rpc>());
      auto typed_opp = eth_client->get_contract<sysio::opp_contract_client>(opp_address, abis);
      auto entry = std::make_shared<sysio::ethereum_client_entry_t>();
      entry->id = latest_slot_test_entry_id;
      entry->signature_provider = sig_provider;
      entry->client = eth_client;
      entry->chain_id = test_evm_chain_id;
      auto outpost = std::make_shared<sysio::outpost_ethereum_client>(
         entry, opp_address, "", abis, test_outpost_chain_code, test_evm_chain_id);
      return std::make_pair(typed_opp, outpost);
   };

   auto [typed_opp, outpost] = make_outpost(load_abi_fixture(opp_abi_fixture));
   BOOST_REQUIRE(typed_opp->outbound_envelopes);
   auto set_response = [&](std::string response) {
      typed_opp->outbound_envelopes =
         [response = std::move(response)](const block_number_or_tag_t& block, uint32_t& epoch) -> fc::variant {
            BOOST_CHECK(block == block_number_or_tag_t{pinned_block_hex(scripted_rpc{}.settled_block())});
            BOOST_CHECK_EQUAL(epoch, test_wire_epoch);
            return fc::variant(response);
         };
   };
   const auto deadline = fc::seconds(test_rpc_deadline_seconds);
   const auto digest   = fc::sha256::hash(std::string("emitted envelope"));

   set_response(encode_outbound_record_result(test_wire_epoch, digest));
   const auto read = outpost->read_emitted_envelope_digest(test_wire_epoch, deadline);
   BOOST_REQUIRE(read.has_value());
   BOOST_CHECK(*read == digest);

   // An absent mapping entry reads as all zeros: nothing emitted, or pruned.
   set_response(encode_outbound_record_result(0, fc::sha256{}));
   BOOST_CHECK(!outpost->read_emitted_envelope_digest(test_wire_epoch, deadline).has_value());

   // A record for another epoch, or no data at all, is a failed read rather than an answer.
   set_response(encode_outbound_record_result(test_stale_wire_epoch, digest));
   BOOST_CHECK_THROW(outpost->read_emitted_envelope_digest(test_wire_epoch, deadline), fc::exception);
   set_response(std::string(hex_prefix));
   BOOST_CHECK_THROW(outpost->read_emitted_envelope_digest(test_wire_epoch, deadline), fc::exception);
   set_response(encode_outbound_record_result(test_wire_epoch, digest) + abi_word(0));   // more than one record
   BOOST_CHECK_THROW(outpost->read_emitted_envelope_digest(test_wire_epoch, deadline), fc::exception);
} FC_LOG_AND_RETHROW();

/// `pendingOutbound()` returns `(uint32 latestFinalizedOutboundEpoch_, uint256 pendingMessageCount_,
/// uint64 oldestPendingTimestampMs, uint64 oldestPendingBlock)`.
std::string encode_pending_outbound_result(uint64_t epoch, uint64_t pending, uint64_t oldest_ms,
                                           uint64_t oldest_block) {
   return std::string(hex_prefix) + abi_word(epoch) + abi_word(pending) + abi_word(oldest_ms) + abi_word(oldest_block);
}

/// The outpost's backlog view decodes into the relay's report at the read confirmation: the latest finalized epoch,
/// the messages no epoch has finalized, and the outpost's estimate of the oldest one's time. A result that is not
/// the view's four words is a failed read rather than an empty backlog.
BOOST_AUTO_TEST_CASE(read_outbound_backlog_reads_the_outpost_view) try {
   auto clean_app = gsl_lite::finally([]() {
      appbase::application::reset_app_singleton();
   });
   auto tester = create_app();
   auto sig_provider = tester->plugin().create_provider(
      std::string(latest_slot_test_entry_id),
      chain_kind_ethereum,
      chain_key_type_ethereum,
      std::string(latest_slot_test_public_key),
      to_private_key_spec(std::string(latest_slot_test_private_key)));

   const std::string opp_address{test_opp_address};
   const auto        abis = load_abi_fixture(opp_abi_fixture);
   auto eth_client = std::make_shared<scripted_ethereum_client>(sig_provider, relay_test_policy(),
                                                                std::make_shared<scripted_rpc>());
   auto typed_opp = eth_client->get_contract<sysio::opp_contract_client>(opp_address, abis);
   auto entry = std::make_shared<sysio::ethereum_client_entry_t>();
   entry->id = latest_slot_test_entry_id;
   entry->signature_provider = sig_provider;
   entry->client = eth_client;
   entry->chain_id = test_evm_chain_id;
   auto outpost = std::make_shared<sysio::outpost_ethereum_client>(
      entry, opp_address, "", abis, test_outpost_chain_code, test_evm_chain_id);

   BOOST_REQUIRE(typed_opp->pending_outbound);
   const auto settled = block_number_or_tag_t{pinned_block_hex(scripted_rpc{}.settled_block())};
   size_t     reads   = 0;
   // The view answers at the settled block, so the epoch, the count and the date cannot disagree.
   const auto set_response = [&](fc::variant response) {
      typed_opp->pending_outbound = [&reads, settled, response = std::move(response)](const block_number_or_tag_t& block) {
         BOOST_CHECK(block == settled);
         ++reads;
         return response;
      };
   };
   const auto deadline = fc::seconds(test_rpc_deadline_seconds);
   constexpr uint64_t pending      = 4;
   constexpr uint64_t oldest_ms    = 1'800'000'000'000;
   constexpr uint64_t oldest_block = 24'000'017;

   set_response(fc::variant(encode_pending_outbound_result(test_wire_epoch, pending, oldest_ms, oldest_block)));
   const sysio::outbound_backlog backlog = outpost->read_outbound_backlog(deadline);
   BOOST_CHECK_EQUAL(backlog.outbound_epoch, test_wire_epoch);
   BOOST_CHECK_EQUAL(backlog.pending_count, pending);
   BOOST_CHECK_EQUAL(backlog.oldest_pending_ms, oldest_ms);
   BOOST_CHECK_EQUAL(reads, 1u);

   // Nothing pending: the outpost reports no date.
   set_response(fc::variant(encode_pending_outbound_result(test_wire_epoch, 0, 0, 0)));
   const sysio::outbound_backlog empty = outpost->read_outbound_backlog(deadline);
   BOOST_CHECK_EQUAL(empty.outbound_epoch, test_wire_epoch);
   BOOST_CHECK_EQUAL(empty.pending_count, 0u);
   BOOST_CHECK_EQUAL(empty.oldest_pending_ms, 0u);

   // Before the outpost's first finalized envelope, every message is pending.
   set_response(fc::variant(encode_pending_outbound_result(0, pending, oldest_ms, oldest_block)));
   const sysio::outbound_backlog first = outpost->read_outbound_backlog(deadline);
   BOOST_CHECK_EQUAL(first.outbound_epoch, 0u);
   BOOST_CHECK_EQUAL(first.pending_count, pending);

   // A count past uint32 reports the most a report carries.
   set_response(
      fc::variant(encode_pending_outbound_result(test_wire_epoch, uint64_t{1} << 40, oldest_ms, oldest_block)));
   BOOST_CHECK_EQUAL(outpost->read_outbound_backlog(deadline).pending_count, std::numeric_limits<uint32_t>::max());

   // A short, long, empty or non-string result is a failed read, never an empty backlog.
   const std::string good = encode_pending_outbound_result(test_wire_epoch, pending, oldest_ms, oldest_block);
   for (const fc::variant& bad : {fc::variant(good.substr(0, good.size() - evm_abi_word_hex_chars)),
                                  fc::variant(good + abi_word(0)), fc::variant(std::string(hex_prefix)),
                                  fc::variant()}) {
      set_response(bad);
      BOOST_CHECK_THROW(outpost->read_outbound_backlog(deadline), fc::exception);
   }

   // An expired deadline reads nothing.
   set_response(fc::variant(good));
   const size_t before = reads;
   BOOST_CHECK_THROW(outpost->read_outbound_backlog(fc::microseconds(0)), fc::timeout_exception);
   BOOST_CHECK_EQUAL(reads, before);
} FC_LOG_AND_RETHROW();

// ---------------------------------------------------------------------------
//  Whole-envelope WIRE -> Ethereum delivery
// ---------------------------------------------------------------------------

/// The most an `epochIn` may be funded with follows the client's policy
/// ceiling and never exceeds EIP-7825's cap.
BOOST_AUTO_TEST_CASE(delivery_gas_ceiling_is_the_policy_ceiling_bounded_by_the_cap) try {
   auto policy = relay_test_policy();
   BOOST_CHECK_EQUAL(sysio::delivery_gas_ceiling(policy), sysio::EIP_7825_TX_GAS_CAP);

   policy.max_gas_limit = fc::uint256{sysio::EIP_7825_TX_GAS_CAP};
   BOOST_CHECK_EQUAL(sysio::delivery_gas_ceiling(policy), sysio::EIP_7825_TX_GAS_CAP);

   policy.max_gas_limit = fc::uint256{below_cap_policy_gas_limit};
   BOOST_CHECK_EQUAL(sysio::delivery_gas_ceiling(policy), below_cap_policy_gas_limit);
} FC_LOG_AND_RETHROW();

/// At a fee, the ceiling is also what the policy's total-cost term pays for:
/// one ether at a hundred gwei is ten million gas, under the cap; a zero fee
/// or an ample budget leaves the static ceiling in force.
BOOST_AUTO_TEST_CASE(delivery_gas_ceiling_is_bounded_by_the_total_cost_at_the_fee) try {
   auto policy = relay_test_policy();
   policy.max_total_native_cost = fc::uint256{one_ether_wei};
   constexpr uint64_t affordable_at_hundred_gwei = one_ether_wei / hundred_gwei;
   static_assert(affordable_at_hundred_gwei < sysio::EIP_7825_TX_GAS_CAP);

   BOOST_CHECK_EQUAL(sysio::delivery_gas_ceiling(policy, fc::uint256{hundred_gwei}), affordable_at_hundred_gwei);
   BOOST_CHECK_EQUAL(sysio::delivery_gas_ceiling(policy, fc::uint256{0}), sysio::EIP_7825_TX_GAS_CAP);
   BOOST_CHECK_EQUAL(sysio::delivery_gas_ceiling(policy, fc::uint256{1}), sysio::EIP_7825_TX_GAS_CAP);
   // The static ceiling still binds when it is the lower of the two.
   policy.max_gas_limit = fc::uint256{below_cap_policy_gas_limit};
   BOOST_CHECK_EQUAL(sysio::delivery_gas_ceiling(policy, fc::uint256{1}), below_cap_policy_gas_limit);
   BOOST_CHECK_EQUAL(sysio::delivery_gas_ceiling(policy, fc::uint256{hundred_gwei}),
                     std::min(affordable_at_hundred_gwei, below_cap_policy_gas_limit));
} FC_LOG_AND_RETHROW();

/// A delivery is funded to what it has left to carry — fixed cost, bytes, an
/// allowance per attestation still to dispatch, the close — doubled per spill
/// already met this tick and never past the ceiling; an envelope the relay
/// cannot read is funded to the ceiling outright.
BOOST_AUTO_TEST_CASE(delivery_gas_budget_follows_the_remaining_work_and_escalates_to_the_ceiling) try {
   constexpr uint64_t bytes   = 1'000;
   constexpr uint64_t ceiling = sysio::EIP_7825_TX_GAS_CAP;
   const auto budget = [&](uint32_t remaining, uint32_t escalations) {
      return sysio::delivery_gas_budget(sysio::delivery_gas_request{
         .envelope_bytes = bytes, .remaining_attestations = remaining, .escalations = escalations, .ceiling = ceiling});
   };
   const uint64_t base = sysio::DELIVERY_FIXED_GAS + bytes * sysio::DELIVERY_GAS_PER_BYTE + sysio::FINALIZE_GAS_ALLOWANCE;

   BOOST_CHECK_EQUAL(budget(0, 0), base);
   BOOST_CHECK_EQUAL(budget(1, 0), base + sysio::ATTESTATION_GAS_ALLOWANCE);
   BOOST_CHECK_EQUAL(budget(3, 0), base + 3 * sysio::ATTESTATION_GAS_ALLOWANCE);
   // Each spill doubles, and the ceiling is where doubling stops.
   BOOST_CHECK_EQUAL(budget(1, 1), 2 * (base + sysio::ATTESTATION_GAS_ALLOWANCE));
   BOOST_CHECK_EQUAL(budget(1, 2), 4 * (base + sysio::ATTESTATION_GAS_ALLOWANCE));
   BOOST_CHECK_EQUAL(budget(1, 3), ceiling);
   BOOST_CHECK_EQUAL(budget(1, 40), ceiling);
   // A full envelope's worth of attestations is above the ceiling on its own.
   BOOST_CHECK_EQUAL(budget(70, 0), ceiling);
   // Unreadable: the ceiling, whatever else is known.
   BOOST_CHECK_EQUAL(sysio::delivery_gas_budget(sysio::delivery_gas_request{
                        .envelope_bytes = bytes, .remaining_attestations = std::nullopt, .escalations = 0, .ceiling = ceiling}),
                     ceiling);
   // Counting is the relay's own read of the envelope.
   BOOST_CHECK_EQUAL(*sysio::outpost_ethereum_client_detail::count_envelope_attestations(
                        serialize_envelope_with_attestations(test_wire_epoch, 3, 16)),
                     3u);
   BOOST_CHECK(!sysio::outpost_ethereum_client_detail::count_envelope_attestations(make_envelope(mid_envelope_bytes)));
   // The least ceiling the relay accepts is one full-cap delivery's worth.
   BOOST_CHECK_EQUAL(sysio::DELIVERY_MINIMUM_GAS_CEILING,
                     sysio::DELIVERY_FIXED_GAS + sysio::OPP_MAX_ENVELOPE_BYTES * sysio::DELIVERY_GAS_PER_BYTE +
                        sysio::ATTESTATION_GAS_ALLOWANCE + sysio::FINALIZE_GAS_ALLOWANCE);
   BOOST_CHECK(sysio::DELIVERY_MINIMUM_GAS_CEILING < sysio::EIP_7825_TX_GAS_CAP);
   // The close is funded to the outpost's own floor for it, no more: a call with only the close left
   // costs the tip's fixed cost, its bytes and that floor.
   BOOST_CHECK_EQUAL(sysio::FINALIZE_GAS_ALLOWANCE, outpost_finalize_gas_floor);
} FC_LOG_AND_RETHROW();

/// A relay that delivers is refused a policy whose ceiling cannot complete a
/// full-cap envelope; one that only reads the outpost (no OPPInbound address)
/// is not, since it never funds a delivery.
BOOST_AUTO_TEST_CASE(relay_refuses_a_policy_ceiling_below_one_full_delivery) try {
   static_assert(undeliverable_policy_gas_limit < sysio::DELIVERY_MINIMUM_GAS_CEILING);
   auto stack = create_relay_test_stack(relay_test_policy(fc::uint256{undeliverable_policy_gas_limit}));
   auto abis  = load_abi_fixture(opp_inbound_abi_fixture);
   const auto opp_abis = load_abi_fixture(opp_abi_fixture);
   abis.insert(abis.end(), opp_abis.begin(), opp_abis.end());

   BOOST_CHECK_THROW(sysio::outpost_ethereum_client(stack.entry, std::string{}, std::string(test_opp_inbound_address),
                                                    abis, test_outpost_chain_code, test_evm_chain_id),
                     sysio::chain::plugin_config_exception);
   BOOST_CHECK_NO_THROW(sysio::outpost_ethereum_client(stack.entry, std::string(test_opp_address), std::string{},
                                                       abis, test_outpost_chain_code, test_evm_chain_id));

   stack.tester.reset();
   appbase::application::reset_app_singleton();
} FC_LOG_AND_RETHROW();

/// A relay that delivers is built on a policy ceiling of exactly one full-cap delivery's worth: the least
/// ceiling it accepts is what that delivery costs, and nothing on top.
BOOST_AUTO_TEST_CASE(relay_accepts_a_policy_ceiling_of_one_full_delivery) try {
   auto stack = create_relay_test_stack(relay_test_policy(fc::uint256{sysio::DELIVERY_MINIMUM_GAS_CEILING}));
   auto abis  = load_abi_fixture(opp_inbound_abi_fixture);
   const auto opp_abis = load_abi_fixture(opp_abi_fixture);
   abis.insert(abis.end(), opp_abis.begin(), opp_abis.end());

   BOOST_CHECK_NO_THROW(sysio::outpost_ethereum_client(stack.entry, std::string{}, std::string(test_opp_inbound_address),
                                                       abis, test_outpost_chain_code, test_evm_chain_id));

   stack.tester.reset();
   appbase::application::reset_app_singleton();
} FC_LOG_AND_RETHROW();

/// Across a tipped-and-spilled epoch the budget tracks the outpost's cursor:
/// everything before the tip, what remains after it, only the close once
/// dispatch is complete — each continuation doubled for the spill before it.
/// Every read is pinned: the head when the tick starts, then the block each
/// confirmed call landed in.
BOOST_AUTO_TEST_CASE(delivery_funds_each_call_to_its_remaining_work) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = serialize_envelope_with_attestations(test_wire_epoch, 2, 64);
   fixture->spill_responses = {
      encode_dispatch_spill_result(false, 0, false, false),   // before the delivery
      encode_dispatch_spill_result(true, 1, false, false),    // tipped, spilled after 1
      encode_dispatch_spill_result(true, 2, true, false),     // dispatched, close outstanding
      encode_dispatch_spill_result(true, 2, true, true),      // finalized
   };
   fixture->settle_on(envelope, /*recorded_from_read=*/1);

   const auto tx = fixture->outpost->deliver_outbound_envelope(
      test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));
   BOOST_CHECK(!tx.empty());
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 3);

   const auto expected = [&](uint32_t remaining, uint32_t escalations) {
      return sysio::delivery_gas_budget(sysio::delivery_gas_request{
         .envelope_bytes         = envelope.size(),
         .remaining_attestations = remaining,
         .escalations            = escalations,
         .ceiling                = sysio::EIP_7825_TX_GAS_CAP});
   };
   BOOST_CHECK_EQUAL(fixture->delivery_calls[0].gas_budget, expected(2, 0));
   BOOST_CHECK_EQUAL(fixture->delivery_calls[1].gas_budget, expected(1, 1));
   BOOST_CHECK_EQUAL(fixture->delivery_calls[2].gas_budget, expected(0, 2));
   BOOST_CHECK(fixture->delivery_calls[0].gas_budget < fixture->delivery_calls[1].gas_budget);
   BOOST_CHECK(fixture->delivery_calls[0].gas_budget < sysio::EIP_7825_TX_GAS_CAP);

   // One head read, then a read at each of the three receipt blocks.
   BOOST_CHECK_EQUAL(fixture->rpc->block_number_reads, 1u);
   const std::vector<std::string> expected_blocks{pinned_block_hex(test_head_block), pinned_block_hex(test_head_block + 1),
                                                  pinned_block_hex(test_head_block + 2), pinned_block_hex(test_head_block + 3)};
   const auto blocks = fixture->blocks_read();
   BOOST_CHECK_EQUAL_COLLECTIONS(blocks.begin(), blocks.end(), expected_blocks.begin(), expected_blocks.end());
} FC_LOG_AND_RETHROW();

/// The deliver-or-continue decision table, exercised without an EVM node.
BOOST_AUTO_TEST_CASE(delivery_decision_table) try {
   namespace detail = sysio::outpost_ethereum_client_detail;
   using action     = detail::delivery_action;
   using settlement = detail::delivery_settlement;

   const detail::dispatch_spill untipped{};
   const detail::dispatch_spill mid_flight{.tipped = true, .dispatched = 3, .complete = false, .finalized = false};
   const detail::dispatch_spill emit_pending{.tipped = true, .dispatched = 9, .complete = true, .finalized = false};
   const detail::dispatch_spill finalized{.tipped = true, .dispatched = 9, .complete = true, .finalized = true};
   const auto decide = [](uint32_t next, const detail::dispatch_spill& spill, settlement s) {
      return detail::decide_delivery(next, test_wire_epoch, spill, s);
   };

   // Not tipped, nothing recorded: deliver.
   BOOST_CHECK(decide(test_wire_epoch, untipped, settlement::never_delivered) == action::deliver);
   // Not tipped, recorded: the tip waits on the rest of the group; nothing this relay sends can tip it.
   BOOST_CHECK(decide(test_wire_epoch, untipped, settlement::recorded) == action::await_peers);

   // Tipped and unfinished: the outpost lets any caller continue with the agreed bytes, so every relay goes on to
   // the continuation, which checks the bytes it holds; its own record, settled, missing or a minority's, decides
   // nothing.
   for (const auto spill : {mid_flight, emit_pending}) {
      for (const auto s : {settlement::settled, settlement::never_delivered, settlement::divergent}) {
         BOOST_CHECK(decide(test_wire_epoch, spill, s) == action::continue_dispatch);
      }
   }

   // Closed, by either signal: nothing to send.
   BOOST_CHECK(decide(test_wire_epoch, finalized, settlement::settled) == action::already_finalized);
   BOOST_CHECK(decide(test_different_wire_epoch, untipped, settlement::never_delivered) == action::already_finalized);
   BOOST_CHECK(decide(test_different_wire_epoch, untipped, settlement::recorded) == action::already_finalized);
   BOOST_CHECK(decide(test_different_wire_epoch, mid_flight, settlement::settled) == action::already_finalized);

   // The outpost has not reached this epoch: a delivery would be refused as non-sequential.
   BOOST_CHECK(decide(test_stale_wire_epoch, untipped, settlement::never_delivered) == action::outpost_behind);
   BOOST_CHECK(decide(test_stale_wire_epoch, untipped, settlement::recorded) == action::outpost_behind);
   BOOST_CHECK(decide(test_stale_wire_epoch, mid_flight, settlement::settled) == action::outpost_behind);
} FC_LOG_AND_RETHROW();

/// This relay's record is classified against the settled digest only once the
/// epoch tipped; a malformed word is an error, never "nothing recorded".
BOOST_AUTO_TEST_CASE(delivery_settlement_classification) try {
   namespace detail = sysio::outpost_ethereum_client_detail;
   using settlement = detail::delivery_settlement;

   BOOST_CHECK(detail::classify_settlement(zero_digest_word, settled_digest_word, false) == settlement::never_delivered);
   BOOST_CHECK(detail::classify_settlement(zero_digest_word, settled_digest_word, true) == settlement::never_delivered);
   BOOST_CHECK(detail::classify_settlement(settled_digest_word, settled_digest_word, false) == settlement::recorded);
   BOOST_CHECK(detail::classify_settlement(divergent_digest_word, settled_digest_word, false) == settlement::recorded);
   BOOST_CHECK(detail::classify_settlement(settled_digest_word, settled_digest_word, true) == settlement::settled);
   BOOST_CHECK(detail::classify_settlement(divergent_digest_word, settled_digest_word, true) == settlement::divergent);
   // Checksum casing on either side does not split a match.
   const std::string upper{"1111111111111111111111111111111111111111111111111111111111111111"};
   BOOST_CHECK(detail::classify_settlement(upper, settled_digest_word, true) == settlement::settled);

   BOOST_CHECK_THROW(detail::classify_settlement("", settled_digest_word, true), fc::exception);
   BOOST_CHECK_THROW(detail::classify_settlement(settled_digest_word, "0x", true), fc::exception);
   BOOST_CHECK_THROW(detail::classify_settlement(std::string(settled_digest_word) + "0", settled_digest_word, true),
                     fc::exception);
} FC_LOG_AND_RETHROW();

/// The progress invariant: every field the outpost moves counts as progress,
/// and nothing else does.
BOOST_AUTO_TEST_CASE(advanced_tracks_every_cursor_field) try {
   namespace detail = sysio::outpost_ethereum_client_detail;
   const detail::delivery_progress before{.next_epoch_index = test_wire_epoch,
                                          .spill            = {},
                                          .own_digest       = std::string(zero_digest_word),
                                          .settled_digest   = std::string(zero_digest_word)};
   BOOST_CHECK(!detail::advanced(before, before));

   auto recorded = before;
   recorded.own_digest = std::string(settled_digest_word);
   BOOST_CHECK(detail::advanced(before, recorded));
   auto tipped = before;
   tipped.spill.tipped = true;
   BOOST_CHECK(detail::advanced(before, tipped));
   auto dispatched = tipped;
   dispatched.spill.dispatched = 1;
   BOOST_CHECK(detail::advanced(tipped, dispatched));
   BOOST_CHECK(!detail::advanced(dispatched, dispatched));
   auto complete = dispatched;
   complete.spill.complete = true;
   BOOST_CHECK(detail::advanced(dispatched, complete));
   auto finalized = complete;
   finalized.spill.finalized = true;
   BOOST_CHECK(detail::advanced(complete, finalized));
   auto next_epoch = before;
   next_epoch.next_epoch_index = test_different_wire_epoch;
   BOOST_CHECK(detail::advanced(before, next_epoch));
   // The settled digest changing on its own is another epoch's business, not progress here.
   auto resettled = before;
   resettled.settled_digest = std::string(settled_digest_word);
   BOOST_CHECK(!detail::advanced(before, resettled));
} FC_LOG_AND_RETHROW();

/// The `epochIn` refusals are identified by selector AND shape, exactly as the
/// pool's are, and only for a call the node executed.
BOOST_AUTO_TEST_CASE(epoch_in_revert_selectors_are_pinned) try {
   namespace detail = sysio::outpost_ethereum_client_detail;
   using revert     = detail::epoch_in_revert;
   const auto data  = [](std::string_view selector, size_t words) {
      return epoch_in_refusal(selector, words).data.as_string();
   };

   BOOST_CHECK(detail::classify_epoch_in_revert(contract_revert_rpc_code, data(dispatch_underfunded_selector, 2)) ==
               revert::dispatch_underfunded);
   BOOST_CHECK(detail::classify_epoch_in_revert(contract_revert_rpc_code, data(finalize_underfunded_selector, 2)) ==
               revert::finalize_underfunded);
   BOOST_CHECK(detail::classify_epoch_in_revert(contract_revert_rpc_code, data(handler_gas_exhausted_selector, 3)) ==
               revert::handler_gas_exhausted);
   BOOST_CHECK(detail::classify_epoch_in_revert(contract_revert_rpc_code, data(non_sequential_epoch_selector, 2)) ==
               revert::non_sequential_epoch);
   BOOST_CHECK(detail::classify_epoch_in_revert(contract_revert_rpc_code, data(operator_already_delivered_selector, 2)) ==
               revert::operator_already_delivered);
   BOOST_CHECK(detail::classify_epoch_in_revert(contract_revert_rpc_code, data(not_active_operator_selector, 1)) ==
               revert::not_active_operator);
   BOOST_CHECK(detail::classify_epoch_in_revert(contract_revert_rpc_code, data(digest_mismatch_selector, 2)) ==
               revert::digest_mismatch);
   BOOST_CHECK(detail::classify_epoch_in_revert(contract_revert_rpc_code,
                                                data(outbound_epoch_not_published_selector, 1)) ==
               revert::outbound_epoch_not_published);

   // Wrong shape, wrong selector, a protocol error, or no bytes: not a known refusal.
   BOOST_CHECK(!detail::classify_epoch_in_revert(contract_revert_rpc_code, data(dispatch_underfunded_selector, 1)));
   BOOST_CHECK(!detail::classify_epoch_in_revert(contract_revert_rpc_code, data(finalize_underfunded_selector, 3)));
   BOOST_CHECK(!detail::classify_epoch_in_revert(contract_revert_rpc_code, data(not_active_operator_selector, 2)));
   BOOST_CHECK(!detail::classify_epoch_in_revert(contract_revert_rpc_code, data(no_yield_selector, 0)));
   BOOST_CHECK(!detail::classify_epoch_in_revert(json_rpc_parse_error_code, data(dispatch_underfunded_selector, 2)));
   BOOST_CHECK(!detail::classify_epoch_in_revert(contract_revert_rpc_code, ""));
   BOOST_CHECK(!detail::classify_epoch_in_revert(contract_revert_rpc_code, "0x"));
} FC_LOG_AND_RETHROW();

/// A confirmed call's receipt is summarised from the `OPPInbound` events in it,
/// for this epoch and this relay only; logs from other contracts, other epochs
/// and other operators are ignored.
BOOST_AUTO_TEST_CASE(delivery_receipts_summarise_the_outposts_events) try {
   namespace detail = sysio::outpost_ethereum_client_detail;
   const std::string inbound{test_opp_inbound_address};
   const std::string self{test_other_operator_address};
   const std::string other{test_syndication_pool_address};

   const auto nothing = detail::summarize_delivery_receipt({}, inbound, test_wire_epoch, self);
   BOOST_CHECK(!nothing.recorded && !nothing.tipped && !nothing.dispatched && !nothing.finalized);

   const fc::variants full{
      epoch_delivery_log(inbound, test_wire_epoch, self, settled_digest_word),
      epoch_consensus_log(inbound, test_wire_epoch, settled_digest_word, test_group_size),
      epoch_dispatch_progressed_log(inbound, test_wire_epoch, 4),
      epoch_complete_log(inbound, test_wire_epoch),
   };
   const auto summary = detail::summarize_delivery_receipt(full, inbound, test_wire_epoch, self);
   BOOST_CHECK(summary.recorded);
   BOOST_CHECK(summary.tipped);
   BOOST_REQUIRE(summary.dispatched.has_value());
   BOOST_CHECK_EQUAL(*summary.dispatched, 4u);
   BOOST_CHECK(summary.finalized);
   // Addresses compare without their checksum casing.
   std::string upper_inbound = inbound;
   std::ranges::transform(upper_inbound, upper_inbound.begin(), [](unsigned char c) { return std::toupper(c); });
   BOOST_CHECK(detail::summarize_delivery_receipt(full, upper_inbound, test_wire_epoch, self).recorded);

   const fc::variants foreign{
      epoch_delivery_log(other, test_wire_epoch, self, settled_digest_word),            // another contract
      epoch_delivery_log(inbound, test_wire_epoch, other, settled_digest_word),         // another operator
      epoch_consensus_log(inbound, test_different_wire_epoch, settled_digest_word, 1),  // another epoch
      epoch_dispatch_progressed_log(inbound, test_different_wire_epoch, 4),
      epoch_complete_log(inbound, test_different_wire_epoch),
      fc::variant("not a log object"),
   };
   const auto ignored = detail::summarize_delivery_receipt(foreign, inbound, test_wire_epoch, self);
   BOOST_CHECK(!ignored.recorded && !ignored.tipped && !ignored.dispatched && !ignored.finalized);

   // The receipt parser keeps the block and the logs, and refuses a receipt without a block.
   const auto parsed = sysio::parse_epoch_in_receipt(
      "0x1", fc::mutable_variant_object("blockNumber", pinned_block_hex(test_head_block))("logs", full));
   BOOST_CHECK_EQUAL(parsed.tx_hash, "0x1");
   BOOST_CHECK_EQUAL(parsed.block_number, fc::uint256{test_head_block});
   BOOST_CHECK_EQUAL(parsed.logs.size(), full.size());
   BOOST_CHECK(sysio::parse_epoch_in_receipt("0x1", fc::mutable_variant_object("blockNumber", "0x1")).logs.empty());
   BOOST_CHECK_THROW(sysio::parse_epoch_in_receipt("0x1", fc::mutable_variant_object("logs", full)), fc::exception);
   BOOST_CHECK_THROW(sysio::parse_epoch_in_receipt("0x1", fc::variant("0x1")), fc::exception);
   // The block number is a canonical QUANTITY: no leading zero, and the `0x` prefix.
   for (const auto block : {non_canonical_block_quantity, "1"}) {
      try {
         sysio::parse_epoch_in_receipt("0x1", fc::mutable_variant_object("blockNumber", block));
         BOOST_FAIL("expected a non-canonical receipt block number to be refused");
      } catch (const ethereum_transaction_policy_exception& rejection) {
         BOOST_CHECK(rejection.reason() == ethereum_transaction_policy_reason::rpc_quantity_invalid);
      }
   }

   // The digest the relay compares against the settled one is keccak256 of the bytes.
   BOOST_CHECK_EQUAL(detail::envelope_digest_word({}), keccak256_of_empty);
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(delivery_rejects_empty_and_over_cap_envelopes) try {
   auto fixture = create_whole_envelope_delivery_fixture();

   BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                        test_wire_epoch, {}, fc::seconds(test_rpc_deadline_seconds)),
                     fc::assert_exception);

   std::vector<char> over_cap(sysio::OPP_MAX_ENVELOPE_BYTES + 1, oversized_envelope_fill_byte);
   BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                        test_wire_epoch, over_cap, fc::seconds(test_rpc_deadline_seconds)),
                     fc::assert_exception);

   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 0u);
   BOOST_CHECK_EQUAL(fixture->next_epoch_reads, 0u);
   BOOST_CHECK_EQUAL(fixture->spill_reads, 0u);
} FC_LOG_AND_RETHROW();

/// The dominant case: the whole envelope goes in ONE call, and once the
/// delivery is recorded without tipping (the rest of the group has yet to
/// deliver) the tick stops rather than re-sending a paid no-op.
BOOST_AUTO_TEST_CASE(delivery_sends_the_whole_envelope_in_one_call) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(sysio::OPP_MAX_ENVELOPE_BYTES);

   const auto tx = fixture->outpost->deliver_outbound_envelope(
      test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

   BOOST_CHECK(!tx.empty());
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
   // Opaque bytes carry no attestation count to size a budget from: the
   // ceiling, and the contract judges them.
   BOOST_CHECK_EQUAL(fixture->delivery_calls[0].gas_budget, sysio::EIP_7825_TX_GAS_CAP);
   // Read at the head before the delivery, and once more at the receipt's
   // block after it to learn it was recorded and did not tip.
   BOOST_CHECK_EQUAL(fixture->next_epoch_reads, 2u);
   BOOST_CHECK_EQUAL(fixture->spill_reads, 2u);
   BOOST_CHECK_EQUAL(fixture->settlement_reads, 2u);
   const std::vector<std::string> expected_blocks{pinned_block_hex(test_head_block), pinned_block_hex(test_head_block + 1)};
   const auto blocks = fixture->blocks_read();
   BOOST_CHECK_EQUAL_COLLECTIONS(blocks.begin(), blocks.end(), expected_blocks.begin(), expected_blocks.end());
} FC_LOG_AND_RETHROW();

/// A delivery for an epoch the outpost has already moved past is
/// abandoned before a single transaction is signed — it would only buy a late
/// no-op — and the EMPTY tx id marks the epoch handled.
BOOST_AUTO_TEST_CASE(delivery_skips_when_the_outpost_epoch_advanced) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->next_epoch_index_responses = {encode_next_epoch_index_result(test_different_wire_epoch)};

   const auto tx = fixture->outpost->deliver_outbound_envelope(
      test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

   BOOST_CHECK(tx.empty());
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 0u);
   BOOST_CHECK_EQUAL(fixture->next_epoch_reads, 1u);
} FC_LOG_AND_RETHROW();

/// The cursor's own `finalized` flag closes the epoch even when the epoch
/// cursor read has not caught up with it.
BOOST_AUTO_TEST_CASE(delivery_skips_an_epoch_the_cursor_reports_finalized) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->spill_responses = {encode_dispatch_spill_result(true, 5, true, true)};

   const auto tx = fixture->outpost->deliver_outbound_envelope(
      test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

   BOOST_CHECK(tx.empty());
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 0u);
   BOOST_CHECK_EQUAL(fixture->next_epoch_reads, 1u);
} FC_LOG_AND_RETHROW();

/// An outpost still on an earlier epoch cannot take this delivery yet: nothing
/// is sent, and the tick ends in the retry exception rather than marking the
/// epoch handled.
BOOST_AUTO_TEST_CASE(delivery_waits_for_an_outpost_that_is_behind) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->next_epoch_index_responses = {encode_next_epoch_index_result(test_stale_wire_epoch)};

   BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                        test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 0u);
   BOOST_CHECK_EQUAL(fixture->attempted_budgets.size(), 0u);
} FC_LOG_AND_RETHROW();

/// A delivery that tips and spills is continued in the SAME tick: the relay
/// re-supplies the envelope until the outpost reports the epoch finalized.
BOOST_AUTO_TEST_CASE(delivery_that_tips_and_spills_continues_in_the_same_tick) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(sysio::OPP_MAX_ENVELOPE_BYTES);
   fixture->spill_responses = {
      encode_dispatch_spill_result(false, 0, false, false),   // before the delivery
      encode_dispatch_spill_result(true, 4, false, false),    // tipped, spilled after 4
      encode_dispatch_spill_result(true, 11, true, false),    // dispatched, close outstanding
      encode_dispatch_spill_result(true, 11, true, true),     // finalized
   };
   fixture->settle_on(envelope, /*recorded_from_read=*/1);

   const auto tx = fixture->outpost->deliver_outbound_envelope(
      test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

   BOOST_CHECK(!tx.empty());
   // The delivery, then two continuations — every one carrying the whole envelope.
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 3);
   BOOST_CHECK_EQUAL(fixture->spill_reads, 4u);
   BOOST_CHECK_EQUAL(fixture->settlement_reads, 4u);
} FC_LOG_AND_RETHROW();

/// Resume: a tick that finds the epoch already tipped on this relay's digest
/// picks the continuation up without a fresh delivery — the contract would
/// refuse one, and the relay does not pay to find that out.
BOOST_AUTO_TEST_CASE(delivery_continues_a_tipped_epoch_it_delivered_until_it_finalizes) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->spill_responses = {
      encode_dispatch_spill_result(true, 3, false, false),
      encode_dispatch_spill_result(true, 3, true, false),
      encode_dispatch_spill_result(true, 3, true, true),
   };
   fixture->settle_on(envelope);

   const auto tx = fixture->outpost->deliver_outbound_envelope(
      test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

   BOOST_CHECK(!tx.empty());
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 2);
   BOOST_CHECK_EQUAL(fixture->settlement_reads, 3u);
} FC_LOG_AND_RETHROW();

namespace {

/// The `OutboundMessage` log a receipt carries for message `index`.
fc::variant outbound_message_receipt_log(uint64_t index, std::string_view chain_hash, const std::vector<char>& message) {
   return receipt_log(test_opp_address, {prefixed(outbound_message_topic), prefixed(abi_word(index))},
                      std::string(chain_hash) + abi_word(outbound_message_data_offset_bytes) + abi_bytes_tail(message));
}

/// The `OutboundEpochFinalized` log a receipt carries.
fc::variant outbound_epoch_finalized_receipt_log(uint32_t epoch, uint64_t first_message, uint64_t message_end,
                                                 std::string_view end_hash) {
   return receipt_log(test_opp_address, {prefixed(outbound_epoch_finalized_topic), prefixed(abi_word(epoch))},
                      abi_word(first_message) + abi_word(message_end) + std::string(end_hash) +
                         abi_word(test_finalized_timestamp));
}

/// Script a delivery whose one call tips and finalizes `test_wire_epoch`, with the relay following OPP and
/// holding one message (`0x01`, message `test_cursor_message_end`) of the epoch's open envelope. The receipt is
/// left to the case. Returns the envelope.
std::vector<char> script_followed_delivery(whole_envelope_delivery_fixture& fixture,
                                           std::optional<std::string_view> left_out_abi = std::nullopt) {
   fixture.attach_opp(left_out_abi);
   auto& opp = fixture.opp_script;
   opp.cursor = encode_outbound_cursor_result(std::string(evm_abi_word_hex_chars, '0'), test_cursor_message_end);
   opp.head_latest_published = test_stale_wire_epoch;
   opp.latest_finalized      = test_stale_wire_epoch;
   opp.open_first_block      = test_first_message_block;
   fixture.rpc->logs = {
      outbound_message_log(test_first_message_block, test_cursor_message_end, chain_after_first_sample, {0x01})};
   fixture.outpost->follow_outpost(fc::seconds(test_rpc_deadline_seconds));
   BOOST_REQUIRE_EQUAL(fixture.rpc->log_filters.size(), 1u);

   auto envelope = make_envelope(mid_envelope_bytes);
   fixture.settle_on(envelope, 1);
   fixture.spill_responses = {encode_dispatch_spill_result(false, 0, false, false),
                              encode_dispatch_spill_result(true, 1, true, true)};
   return envelope;
}

/// The `OPPInbound` logs of the call that tips and finalizes `test_wire_epoch` on `envelope`.
fc::variants finalizing_call_logs(whole_envelope_delivery_fixture& fixture, const std::vector<char>& envelope) {
   const std::string inbound{test_opp_inbound_address};
   const auto        digest = sysio::outpost_ethereum_client_detail::envelope_digest_word(envelope);
   return {
      epoch_delivery_log(inbound, test_wire_epoch, fixture.outpost->signer_address_hex(), digest),
      epoch_consensus_log(inbound, test_wire_epoch, digest, test_group_size),
      epoch_complete_log(inbound, test_wire_epoch),
   };
}

/// The outpost's record of `test_wire_epoch` past the read confirmation, finalized over `message_end` messages
/// ending at `end_hash` and not yet published: what the head holds once a call finalized it.
void finalize_at_the_head(whole_envelope_delivery_fixture& fixture, std::string_view end_hash, uint64_t message_end,
                          uint64_t timestamp_ms = test_finalized_timestamp) {
   fixture.opp_script.head_finalized[test_wire_epoch] =
      encode_finalized_outbound_result(end_hash, message_end, timestamp_ms, test_first_message_block, 0);
}

/// `script_followed_delivery`, with the call emitting a second message (`0x0203`) and finalizing the epoch over
/// both, as the record at the head then shows. Returns the envelope.
std::vector<char> script_finalizing_delivery(whole_envelope_delivery_fixture& fixture,
                                             std::optional<std::string_view> left_out_abi = std::nullopt) {
   auto envelope = script_followed_delivery(fixture, left_out_abi);
   auto logs     = finalizing_call_logs(fixture, envelope);
   logs.push_back(outbound_message_receipt_log(test_cursor_message_end + 1, chain_after_second_sample, {0x02, 0x03}));
   logs.push_back(outbound_epoch_finalized_receipt_log(test_wire_epoch, test_cursor_message_end,
                                                       test_cursor_message_end + 2, chain_after_second_sample));
   fixture.receipt_logs = {std::move(logs)};
   finalize_at_the_head(fixture, chain_after_second_sample, test_cursor_message_end + 2);
   return envelope;
}

} // namespace

namespace {

/// A tick later than the call's: the head past the call's block, and the call's finalization settled at the
/// read confirmation, as `finalized_end` with `test_finalized_timestamp`.
void settle_finalization(whole_envelope_delivery_fixture& fixture, std::string_view finalized_end, uint64_t message_end,
                         uint64_t timestamp_ms = test_finalized_timestamp) {
   constexpr uint64_t blocks_past_the_call = 3;
   fixture.rpc->head_block = fc::uint256{test_head_block + blocks_past_the_call};
   fixture.opp_script.finalized[test_wire_epoch] = encode_finalized_outbound_result(
      finalized_end, message_end, timestamp_ms, test_first_message_block, 0);
   fixture.opp_script.latest_finalized = std::max(fixture.opp_script.latest_finalized, test_wire_epoch);
}

/// One delivery tick for `envelope`.
std::string deliver_tick(whole_envelope_delivery_fixture& fixture, const std::vector<char>& envelope) {
   return fixture.outpost->deliver_outbound_envelope(test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));
}

} // namespace

/// The relay whose call finalized the epoch publishes the envelope that call closed in the call's own tick, from the
/// block the call landed in, without waiting for the finalization to settle. The messages come from the follow job
/// and the call's receipt, with no logs read and no turns looked up, and the publication is journaled behind the
/// call. A later tick sends nothing more.
BOOST_AUTO_TEST_CASE(delivery_publishes_the_envelope_its_call_finalized_at_once) try {
   auto        fixture      = create_whole_envelope_delivery_fixture();
   const auto  envelope     = script_finalizing_delivery(*fixture);
   const auto& publications = fixture->opp_script.publications;

   BOOST_CHECK(!deliver_tick(*fixture, envelope).empty());

   BOOST_REQUIRE_EQUAL(publications.size(), 1u);
   BOOST_CHECK_EQUAL(publications.front().first, test_wire_epoch);
   BOOST_REQUIRE_EQUAL(publications.front().second.size(), 2u);
   BOOST_CHECK_EQUAL(fc::to_lower(publications.front().second[0]), "01");
   BOOST_CHECK_EQUAL(fc::to_lower(publications.front().second[1]), "0203");
   BOOST_CHECK_EQUAL(fixture->rpc->log_filters.size(), 1u);
   BOOST_CHECK(fixture->rpc->finalization_log_filters.empty());
   BOOST_CHECK_EQUAL(fixture->roster.consensus_reads, 0u);

   const auto submissions = fixture->outpost->submissions();
   BOOST_REQUIRE_EQUAL(submissions.size(), 2u);
   BOOST_CHECK(submissions[0].purpose == sysio::submission_purpose::epoch_in);
   BOOST_CHECK(submissions[1].purpose == sysio::submission_purpose::publish);
   BOOST_CHECK_EQUAL(submissions[1].epoch_index, test_wire_epoch);

   BOOST_CHECK(deliver_tick(*fixture, envelope).empty());
   BOOST_CHECK_EQUAL(publications.size(), 1u);
} FC_LOG_AND_RETHROW();

/// A record at the call's block that is not the finalization the call's receipt reports (one read from a node on
/// another fork) is not published from the delivery path: the publication is left to the group's turns, and the
/// delivery does not fail.
BOOST_AUTO_TEST_CASE(delivery_does_not_publish_a_finalization_its_receipt_does_not_report) try {
   constexpr uint64_t refinalized_later_ms = 12'000;
   auto               fixture              = create_whole_envelope_delivery_fixture();
   const auto         envelope             = script_finalizing_delivery(*fixture);
   finalize_at_the_head(*fixture, chain_after_second_sample, test_cursor_message_end + 2,
                        test_finalized_timestamp + refinalized_later_ms);

   BOOST_CHECK(!deliver_tick(*fixture, envelope).empty());
   BOOST_CHECK(fixture->opp_script.publications.empty());
   BOOST_CHECK_EQUAL(fixture->outpost->submissions().size(), 1u);
} FC_LOG_AND_RETHROW();

/// A finalizer whose own blocks pass while it settles its journal before publishing publishes only if the chain has
/// reached its own seat's turn: there it is seat 1's, so seat 1 publishes and seat 0 leaves it to seat 1.
BOOST_AUTO_TEST_CASE(delivery_finalizer_past_its_own_blocks_publishes_only_on_its_turn) try {
   namespace detail = sysio::outpost_ethereum_client_detail;
   constexpr uint64_t call_block = test_head_block + 1;
   // Seat 1's turn, past the call's block by more than the read confirmation's depth.
   constexpr uint64_t into_the_turns = call_block + detail::PUBLICATION_FINALIZER_BLOCKS + publication_turn_blocks;
   for (const uint32_t own_seat : {0u, 1u}) {
      BOOST_TEST_CONTEXT("seat " << own_seat) {
         auto       fixture        = create_whole_envelope_delivery_fixture();
         const auto envelope       = script_finalizing_delivery(*fixture);
         fixture->roster.own_seat  = own_seat;
         fixture->rpc->logs.push_back(outbound_epoch_finalized_log(call_block, test_wire_epoch, test_cursor_message_end,
                                                                   test_cursor_message_end + 2,
                                                                   chain_after_second_sample));
         fixture->on_confirm = [raw = fixture.get(), into_the_turns](size_t) {
            raw->rpc->head_block             = fc::uint256{into_the_turns};
            raw->opp_script.latest_finalized = test_wire_epoch;
         };

         BOOST_CHECK(!deliver_tick(*fixture, envelope).empty());
         BOOST_CHECK_EQUAL(fixture->opp_script.publications.size(), own_seat == 1 ? 1u : 0u);
         BOOST_CHECK_EQUAL(fixture->rpc->finalization_log_filters.size(), 1u);
      }
   }
} FC_LOG_AND_RETHROW();

/// Only the relay whose call finalized the epoch publishes from the delivery path. One that found the epoch
/// already finalized leaves the publication to the read path, so the group does not race to pay for it.
BOOST_AUTO_TEST_CASE(delivery_does_not_publish_an_epoch_another_relay_finalized) try {
   auto       fixture  = create_whole_envelope_delivery_fixture();
   const auto envelope = script_followed_delivery(*fixture);
   fixture->spill_responses = {encode_dispatch_spill_result(true, 1, true, true)};
   settle_finalization(*fixture, chain_after_first_sample, test_cursor_message_end + 1);

   BOOST_CHECK(deliver_tick(*fixture, envelope).empty());
   BOOST_CHECK(fixture->delivery_calls.empty());
   BOOST_CHECK(fixture->opp_script.publications.empty());
} FC_LOG_AND_RETHROW();

/// A publication that fails never fails the delivery: the group publishes the epoch in turn.
BOOST_AUTO_TEST_CASE(delivery_survives_a_publication_that_fails) try {
   auto       fixture  = create_whole_envelope_delivery_fixture();
   const auto envelope = script_finalizing_delivery(*fixture);
   fixture->opp_script.publication_refusal = epoch_in_refusal(non_sequential_epoch_selector, 2);

   BOOST_CHECK(!deliver_tick(*fixture, envelope).empty());
   BOOST_CHECK(fixture->opp_script.publications.empty());
   BOOST_CHECK_EQUAL(fixture->outpost->submissions().size(), 1u);
} FC_LOG_AND_RETHROW();

/// Nor does a finalizing call's receipt the relay cannot read for the publication, whatever is thrown: here an ABI set
/// without `OutboundEpochFinalized`, whose lookup throws `std::out_of_range` rather than an `fc::exception`.
BOOST_AUTO_TEST_CASE(delivery_survives_a_receipt_it_cannot_read_for_the_publication) try {
   auto       fixture  = create_whole_envelope_delivery_fixture();
   const auto envelope = script_finalizing_delivery(*fixture, "OutboundEpochFinalized");

   BOOST_CHECK(!deliver_tick(*fixture, envelope).empty());
   BOOST_CHECK(fixture->opp_script.publications.empty());
   BOOST_CHECK_EQUAL(fixture->outpost->submissions().size(), 1u);
} FC_LOG_AND_RETHROW();

/// Messages race the call that finalizes the epoch. One another transaction adds in the call's block, ahead of
/// it, belongs to the epoch, though the follow job has not reached that block: the relay reads it from the logs,
/// from the envelope's first-message block on. One added after the call in the same block belongs to the next
/// envelope and is left out. What decides both is the end the call's finalization settled at: the list published
/// runs from the published cursor to exactly that message, on exactly that hash.
BOOST_AUTO_TEST_CASE(delivery_publishes_the_messages_the_call_finalized_whatever_raced_it) try {
   namespace detail    = sysio::outpost_ethereum_client_detail;
   auto       fixture  = create_whole_envelope_delivery_fixture();
   const auto envelope = script_followed_delivery(*fixture);

   const uint64_t          c = test_cursor_message_end;
   const uint64_t          call_block = test_head_block + 1;
   const std::vector<char> followed{0x01};
   const std::vector<char> ahead{0x04};
   const std::vector<char> emitted{0x05};
   const std::vector<char> after{0x06};
   const std::string       ahead_hash   = detail::outbound_chain_hash(chain_after_first_sample, {ahead});
   const std::string       emitted_hash = detail::outbound_chain_hash(ahead_hash, {emitted});
   const std::string       after_hash   = detail::outbound_chain_hash(emitted_hash, {after});
   // The call's block, in order: the message added ahead of the call, the one the call emitted, and the one
   // added after it.
   fixture->rpc->logs = {
      outbound_message_log(test_first_message_block, c, chain_after_first_sample, followed),
      outbound_message_log(call_block, c + 1, ahead_hash, ahead, 1),
      outbound_message_log(call_block, c + 2, emitted_hash, emitted, 2),
      outbound_message_log(call_block, c + 3, after_hash, after, 3),
   };
   auto logs = finalizing_call_logs(*fixture, envelope);
   logs.push_back(outbound_message_receipt_log(c + 2, emitted_hash, emitted));
   logs.push_back(outbound_epoch_finalized_receipt_log(test_wire_epoch, c, c + 3, emitted_hash));
   fixture->receipt_logs = {std::move(logs)};
   finalize_at_the_head(*fixture, emitted_hash, c + 3);

   BOOST_CHECK(!deliver_tick(*fixture, envelope).empty());

   const auto& publications = fixture->opp_script.publications;
   BOOST_REQUIRE_EQUAL(publications.size(), 1u);
   BOOST_CHECK_EQUAL(publications.front().first, test_wire_epoch);
   BOOST_REQUIRE_EQUAL(publications.front().second.size(), 3u);
   BOOST_CHECK_EQUAL(fc::to_lower(publications.front().second[0]), "01");
   BOOST_CHECK_EQUAL(fc::to_lower(publications.front().second[1]), "04");
   BOOST_CHECK_EQUAL(fc::to_lower(publications.front().second[2]), "05");

   // The follow job's read, then the one read that filled the gap, up to the call's block.
   const auto& filters = fixture->rpc->log_filters;
   BOOST_REQUIRE_EQUAL(filters.size(), 2u);
   BOOST_CHECK_EQUAL(filters[1]["fromBlock"].as_string(), pinned_block_hex(test_first_message_block));
   BOOST_CHECK_EQUAL(filters[1]["toBlock"].as_string(), pinned_block_hex(call_block));
} FC_LOG_AND_RETHROW();

namespace {

/// A relay with OPP whose outpost finalized `test_stale_wire_epoch` over two messages, scripted as logs, and
/// published through `published`.
void script_previous_epoch(whole_envelope_delivery_fixture& fixture, uint32_t published) {
   fixture.attach_opp();
   script_two_message_epoch(fixture.opp_script, *fixture.rpc, test_stale_wire_epoch);
   fixture.opp_script.settled_latest_published = published;
   fixture.opp_script.head_latest_published    = published;
}

} // namespace

/// The outpost takes in no epoch while the envelope answering the one before it waits for publication. A relay
/// that finds it waiting on its turn publishes it first, journaled ahead of the delivery, and decides the delivery
/// again from the block the publication landed in.
BOOST_AUTO_TEST_CASE(delivery_publishes_the_waiting_envelope_before_its_epoch_in) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   script_previous_epoch(*fixture, test_stale_wire_epoch - 1);
   fixture->own_delivery_responses = {encode_word_result(zero_digest_word), encode_word_result(zero_digest_word),
                                      encode_word_result(settled_digest_word)};

   BOOST_CHECK(!deliver_tick(*fixture, envelope).empty());

   const auto& publications = fixture->opp_script.publications;
   BOOST_REQUIRE_EQUAL(publications.size(), 1u);
   BOOST_CHECK_EQUAL(publications.front().first, test_stale_wire_epoch);
   BOOST_REQUIRE_EQUAL(publications.front().second.size(), 2u);
   BOOST_CHECK_EQUAL(fc::to_lower(publications.front().second[0]), "01");
   BOOST_CHECK_EQUAL(fc::to_lower(publications.front().second[1]), "0203");
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);

   const auto submissions = fixture->outpost->submissions();
   BOOST_REQUIRE_EQUAL(submissions.size(), 2u);
   BOOST_CHECK(submissions[0].purpose == sysio::submission_purpose::publish);
   BOOST_CHECK_EQUAL(submissions[0].epoch_index, test_stale_wire_epoch);
   BOOST_CHECK(submissions[1].purpose == sysio::submission_purpose::epoch_in);
   BOOST_CHECK_EQUAL(submissions[1].epoch_index, test_wire_epoch);
} FC_LOG_AND_RETHROW();

/// Off its turn, a relay that finds the previous epoch's envelope waiting sends nothing: no publication, and no
/// `epochIn` the outpost would refuse. The tick ends for a later one.
BOOST_AUTO_TEST_CASE(delivery_leaves_the_waiting_envelope_to_another_members_turn) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   script_previous_epoch(*fixture, test_stale_wire_epoch - 1);
   fixture->roster.own_seat = 1;

   BOOST_CHECK_THROW(deliver_tick(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK(fixture->opp_script.publications.empty());
   BOOST_CHECK(fixture->attempted_budgets.empty());
   BOOST_CHECK(fixture->outpost->submissions().empty());
   BOOST_CHECK_EQUAL(fixture->roster.consensus_reads, 1u);
} FC_LOG_AND_RETHROW();

namespace {

/// A delivery fixture whose relay, on seat 0's turn, sent the previous epoch's publication and saw no receipt for it:
/// the journal holds it pending. Returns that submission.
sysio::ethereum_submission script_pending_publication(whole_envelope_delivery_fixture& fixture,
                                                      const std::vector<char>&         envelope) {
   script_previous_epoch(fixture, test_stale_wire_epoch - 1);
   fixture.opp_script.unconfirmed_publications = {1};
   BOOST_CHECK_THROW(deliver_tick(fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_REQUIRE_EQUAL(fixture.opp_script.publications.size(), 1u);
   const auto published = fixture.only_submission();
   BOOST_REQUIRE(published.purpose == sysio::submission_purpose::publish);
   return published;
}

/// Check that what replaced `published` at its nonce is a cancel, the one transaction sent since: the publication's
/// signing is kept apart and was not sent again.
void check_replaced_by_a_cancel(const whole_envelope_delivery_fixture& fixture,
                                const sysio::ethereum_submission&      published) {
   const auto replaced = fixture.only_submission();
   BOOST_CHECK(replaced.purpose == sysio::submission_purpose::cancel);
   BOOST_CHECK(replaced.transaction.nonce == published.transaction.nonce);
   BOOST_CHECK(replaced.transaction.to == fixture.entry->client->get_signer_address());
   BOOST_CHECK(replaced.transaction.data.empty());
   BOOST_REQUIRE_EQUAL(replaced.replaced_attempts.size(), 1u);
   BOOST_CHECK_EQUAL(replaced.replaced_attempts.front().tx_hash, published.attempts.front().tx_hash);
   BOOST_REQUIRE_EQUAL(replaced.attempts.size(), 1u);
   BOOST_REQUIRE_EQUAL(fixture.rpc->sent_hashes.size(), 1u);
   BOOST_CHECK_EQUAL(fixture.rpc->sent_hashes.front(), replaced.attempts.front().tx_hash);
   BOOST_CHECK_NE(fixture.rpc->sent_hashes.front(), published.attempts.front().tx_hash);
   BOOST_CHECK_EQUAL(fixture.opp_script.publications.size(), 1u);
}

} // namespace

/// A publication left pending is sent again only while it is still the relay's to send. Priced out once the chain is in
/// another seat's turn, what goes out at its nonce is a zero-value cancel, the publication's signing kept apart; still
/// on its own turn, the publication itself is replaced at higher fees.
BOOST_AUTO_TEST_CASE(a_pending_publication_off_its_turn_is_replaced_by_a_cancel) {
   constexpr std::string_view priced_out_base_fee_hex = "0x100";
   for (const bool turn_passed : {true, false}) {
      BOOST_TEST_CONTEXT("turn passed " << turn_passed) {
         auto       fixture   = create_whole_envelope_delivery_fixture();
         const auto envelope  = make_envelope(mid_envelope_bytes);
         const auto published = script_pending_publication(*fixture, envelope);

         fixture->rpc->head_block   = fc::uint256{turn_passed ? test_head_block + publication_turn_blocks
                                                              : test_head_block + publication_turn_blocks - 1};
         fixture->rpc->base_fee_hex = std::string(priced_out_base_fee_hex);
         BOOST_CHECK_THROW(deliver_tick(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);

         if (turn_passed) {
            check_replaced_by_a_cancel(*fixture, published);
         } else {
            const auto replaced = fixture->only_submission();
            BOOST_CHECK(replaced.purpose == sysio::submission_purpose::publish);
            BOOST_CHECK(replaced.transaction.gas_limit == fc::uint256{test_publication_gas});
            BOOST_CHECK(replaced.replaced_attempts.empty());
            BOOST_REQUIRE_EQUAL(replaced.attempts.size(), 2u);
            BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), 1u);
            BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.front(), replaced.attempts.back().tx_hash);
         }
      }
   }
}

/// A publication the node dropped is sent again off the relay's turn only as a cancel, even at the fees it was signed
/// at: the publication's recorded bytes are never re-broadcast.
BOOST_AUTO_TEST_CASE(a_dropped_publication_off_its_turn_is_sent_again_only_as_a_cancel) {
   auto       fixture   = create_whole_envelope_delivery_fixture();
   const auto envelope  = make_envelope(mid_envelope_bytes);
   const auto published = script_pending_publication(*fixture, envelope);

   // The node holds nothing at the nonce any more, and the market is where the publication was signed.
   fixture->rpc->known_hashes.clear();
   fixture->rpc->pending_nonce = fixture->rpc->latest_nonce;
   fixture->rpc->head_block    = fc::uint256{test_head_block + publication_turn_blocks};
   BOOST_CHECK_THROW(deliver_tick(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);

   check_replaced_by_a_cancel(*fixture, published);
   BOOST_CHECK(fixture->only_submission().attempts.front().fees == published.attempts.front().fees);
}

/// A waiting envelope whose messages this relay cannot yet assemble blocks the delivery: nothing is sent, no
/// `epochIn` the outpost would refuse and no publication it would revert, and the tick ends for a later one.
BOOST_AUTO_TEST_CASE(delivery_sends_nothing_while_the_waiting_envelope_cannot_be_published) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   script_previous_epoch(*fixture, test_stale_wire_epoch - 1);
   fixture->rpc->logs.pop_back();

   BOOST_CHECK_THROW(deliver_tick(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK(fixture->opp_script.publications.empty());
   BOOST_CHECK(fixture->attempted_budgets.empty());
   BOOST_CHECK(fixture->outpost->submissions().empty());
   BOOST_CHECK_EQUAL(fixture->roster.consensus_reads, 1u);   // On its turn,
   BOOST_CHECK(!fixture->rpc->log_filters.empty());          // it looked for the messages.
} FC_LOG_AND_RETHROW();

/// The publication the pinned read showed can be gone by the time the call is estimated: a reorg dropped it. The
/// outpost refuses the call (`OPP_OutboundEpochNotPublished`); the relay reads again at the head, publishes the
/// envelope that waits there, and then delivers.
BOOST_AUTO_TEST_CASE(delivery_publishes_first_when_the_outpost_refuses_for_a_waiting_envelope) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   script_previous_epoch(*fixture, test_stale_wire_epoch);
   fixture->refusals   = {epoch_in_refusal(outbound_epoch_not_published_selector, 1)};
   fixture->on_refusal = [raw = fixture.get()](size_t) {
      raw->opp_script.head_latest_published = test_stale_wire_epoch - 1;
   };
   fixture->own_delivery_responses = {encode_word_result(zero_digest_word), encode_word_result(zero_digest_word),
                                      encode_word_result(zero_digest_word), encode_word_result(settled_digest_word)};

   BOOST_CHECK(!deliver_tick(*fixture, envelope).empty());

   BOOST_REQUIRE_EQUAL(fixture->opp_script.publications.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->opp_script.publications.front().first, test_stale_wire_epoch);
   BOOST_CHECK_EQUAL(fixture->attempted_budgets.size(), 2u);
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
} FC_LOG_AND_RETHROW();

/// A continuation is sent only with the bytes consensus settled on: an
/// envelope whose digest is not the settled one is this relay's problem to
/// report, not the outpost's to refuse for a fee.
BOOST_AUTO_TEST_CASE(delivery_does_not_continue_with_an_envelope_that_is_not_the_settled_digest) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->spill_responses        = {encode_dispatch_spill_result(true, 3, false, false)};
   fixture->own_delivery_responses = {encode_word_result(settled_digest_word)};
   fixture->pending_hash_response  = encode_word_result(settled_digest_word);

   const auto tx = fixture->outpost->deliver_outbound_envelope(
      test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

   BOOST_CHECK(tx.empty());
   BOOST_CHECK_EQUAL(fixture->attempted_budgets.size(), 0u);
} FC_LOG_AND_RETHROW();

/// A member of the group that never delivered arrives after the majority tipped the epoch: it carries the
/// dispatch on with the agreed bytes, which the outpost admits without recording it.
BOOST_AUTO_TEST_CASE(delivery_continues_a_tipped_epoch_it_arrived_late_for) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->spill_responses        = {encode_dispatch_spill_result(true, 2, false, false),
                                      encode_dispatch_spill_result(true, 9, true, true)};
   fixture->own_delivery_responses = {encode_word_result(zero_digest_word)};
   fixture->pending_hash_response =
      encode_word_result(sysio::outpost_ethereum_client_detail::envelope_digest_word(envelope));

   const auto tx = fixture->outpost->deliver_outbound_envelope(
      test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

   BOOST_CHECK(!tx.empty());
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
} FC_LOG_AND_RETHROW();

/// A late member whose envelope is not the agreed one has nothing to continue with, and pays for nothing.
BOOST_AUTO_TEST_CASE(delivery_does_not_continue_late_with_bytes_that_are_not_the_settled_digest) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->spill_responses        = {encode_dispatch_spill_result(true, 2, false, false)};
   fixture->own_delivery_responses = {encode_word_result(zero_digest_word)};

   const auto tx = fixture->outpost->deliver_outbound_envelope(
      test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

   BOOST_CHECK(tx.empty());
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 0u);
} FC_LOG_AND_RETHROW();

/// A relay that delivered a minority digest and now holds the agreed bytes carries the dispatch on: the outpost
/// checks the bytes of a continuation, not who sends it or what it delivered.
BOOST_AUTO_TEST_CASE(delivery_continues_from_the_agreed_bytes_after_delivering_a_minority_digest) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->spill_responses        = {encode_dispatch_spill_result(true, 2, false, false),
                                      encode_dispatch_spill_result(true, 9, true, true)};
   fixture->own_delivery_responses = {encode_word_result(divergent_digest_word)};
   fixture->pending_hash_response =
      encode_word_result(sysio::outpost_ethereum_client_detail::envelope_digest_word(envelope));

   const auto tx = fixture->outpost->deliver_outbound_envelope(
      test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

   BOOST_CHECK(!tx.empty());
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
} FC_LOG_AND_RETHROW();

/// A relay whose delivery settled on a DIFFERENT digest — a minority envelope
/// — must not resume the epoch from its own divergent bytes.
BOOST_AUTO_TEST_CASE(delivery_does_not_continue_from_a_minority_digest) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->spill_responses        = {encode_dispatch_spill_result(true, 2, false, false)};
   fixture->own_delivery_responses = {encode_word_result(divergent_digest_word)};

   const auto tx = fixture->outpost->deliver_outbound_envelope(
      test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

   BOOST_CHECK(tx.empty());
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 0u);
} FC_LOG_AND_RETHROW();

/// A recorded, untipped delivery is never re-sent, however many of the group
/// agree: the outpost tips on the delivery that completes a strict majority,
/// so only a peer's delivery can settle it. The tick reads the outpost's tally
/// for its log and reports the epoch handled. The ordinary first delivery of a
/// tick (`delivery_sends_the_whole_envelope_in_one_call`) is the
/// recorded-untipped-after-a-send case, which reads no tally.
BOOST_AUTO_TEST_CASE(a_recorded_untipped_delivery_sends_nothing_and_awaits_its_peers) try {
   for (const uint32_t agreeing : {uint32_t{1}, test_majority, test_group_size}) {
      BOOST_TEST_CONTEXT("agreeing " << agreeing) {
         auto fixture  = create_whole_envelope_delivery_fixture();
         auto envelope = make_envelope(mid_envelope_bytes);
         fixture->own_delivery_responses = {encode_word_result(settled_digest_word)};
         fixture->consensus_response     = encode_pending_consensus_result(test_wire_epoch, agreeing, test_group_size);

         const auto tx = fixture->outpost->deliver_outbound_envelope(
            test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

         BOOST_CHECK(tx.empty());
         BOOST_CHECK_EQUAL(fixture->attempted_budgets.size(), 0u);
         BOOST_CHECK_EQUAL(fixture->consensus_reads, 1u);
         BOOST_REQUIRE_EQUAL(fixture->consensus_digests.size(), 1u);
         BOOST_CHECK_EQUAL(fixture->consensus_digests.front(), prefixed(settled_digest_word));
      }
   }
} FC_LOG_AND_RETHROW();

/// The tally a recorded, untipped tick reads is for its log line only: a node
/// that refuses it, or answers something that does not decode, leaves the
/// epoch handled with nothing sent rather than failing the tick.
BOOST_AUTO_TEST_CASE(a_recorded_untipped_delivery_is_handled_when_its_tally_is_unreadable) try {
   for (const bool refused : {true, false}) {
      BOOST_TEST_CONTEXT("tally " << (refused ? "refused" : "truncated")) {
         auto fixture  = create_whole_envelope_delivery_fixture();
         auto envelope = make_envelope(mid_envelope_bytes);
         fixture->own_delivery_responses = {encode_word_result(settled_digest_word)};
         if (refused) {
            fixture->consensus_refusal = malformed_calldata_refusal();
         } else {
            fixture->consensus_response = std::string(hex_prefix) + abi_word(test_wire_epoch);
         }

         std::string tx;
         BOOST_CHECK_NO_THROW(tx = fixture->outpost->deliver_outbound_envelope(
                                 test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds)));

         BOOST_CHECK(tx.empty());
         BOOST_CHECK_EQUAL(fixture->attempted_budgets.size(), 0u);
         BOOST_CHECK_EQUAL(fixture->consensus_reads, 1u);
      }
   }
} FC_LOG_AND_RETHROW();

/// A call that confirms but moves nothing — no record, no tip, no dispatch
/// progress — was under-funded for the attestation at the cursor: the next is
/// funded double, and a call at the ceiling that still moves nothing ends the
/// tick in the retry exception instead of a fourth paid no-op.
BOOST_AUTO_TEST_CASE(delivery_escalates_after_a_call_that_advanced_nothing_and_stops_at_the_ceiling) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = serialize_envelope_with_attestations(test_wire_epoch, 1, 16);
   // The outpost never records the delivery, whatever is sent.
   fixture->own_delivery_responses = {encode_word_result(zero_digest_word)};
   fixture->receipt_logs           = {fc::variants{}};

   BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                        test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds)),
                     sysio::chain::outpost_delivery_incomplete_exception);

   const auto expected = [&](uint32_t escalations) {
      return sysio::delivery_gas_budget(sysio::delivery_gas_request{
         .envelope_bytes         = envelope.size(),
         .remaining_attestations = 1,
         .escalations            = escalations,
         .ceiling                = sysio::EIP_7825_TX_GAS_CAP});
   };
   // The calls double from the first budget until one is funded to the ceiling.
   uint32_t to_ceiling = 0;
   while (expected(to_ceiling) < sysio::EIP_7825_TX_GAS_CAP) ++to_ceiling;
   BOOST_REQUIRE_GE(to_ceiling, 2u);
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, to_ceiling + 1);
   for (uint32_t escalation = 0; escalation < to_ceiling; ++escalation) {
      BOOST_CHECK_EQUAL(fixture->delivery_calls[escalation].gas_budget, expected(escalation));
   }
   BOOST_CHECK_EQUAL(fixture->delivery_calls[to_ceiling].gas_budget, sysio::EIP_7825_TX_GAS_CAP);
   // Each read after a send was pinned to that send's block.
   BOOST_CHECK_EQUAL(fixture->blocks_read().size(), to_ceiling + 2);

   // The next tick finds the same stall and climbs to the ceiling the same way; the stall is reported at error
   // once, and at debug after.
   fixture->delivery_calls.clear();
   BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                        test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), to_ceiling + 1);
} FC_LOG_AND_RETHROW();

/// Every `epochIn` attempt, the retry after a refusal included, waits for its
/// receipt until the delivery's own deadline rather than for a fixed budget of
/// its own, so a deadline sized past one slow block lets a single wait outlast it.
BOOST_AUTO_TEST_CASE(delivery_awaits_each_receipt_until_the_delivery_deadline) try {
   /// Longer than the 15 s the library's default retry budget gives one wait.
   constexpr int64_t long_delivery_deadline_seconds = 60;
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = serialize_envelope_with_attestations(test_wire_epoch, 2, 64);
   fixture->refusals = {epoch_in_refusal(dispatch_underfunded_selector, 2)};

   const auto before = fc::time_point::now();
   const auto tx     = fixture->outpost->deliver_outbound_envelope(test_wire_epoch, envelope,
                                                                   fc::seconds(long_delivery_deadline_seconds));
   const auto after  = fc::time_point::now();

   BOOST_CHECK(!tx.empty());
   BOOST_REQUIRE_EQUAL(fixture->attempted_deadlines.size(), 2u);
   for (const auto& deadline : fixture->attempted_deadlines) {
      BOOST_CHECK(deadline >= before + fc::seconds(long_delivery_deadline_seconds));
      BOOST_CHECK(deadline <= after + fc::seconds(long_delivery_deadline_seconds));
   }
} FC_LOG_AND_RETHROW();

/// A node refusal for gas below the ceiling — short of the dispatch floor, or of the floor for closing an epoch
/// whose dispatch is complete — is retried once at the ceiling; one at the ceiling is the stalled-epoch report,
/// with nothing sent.
BOOST_AUTO_TEST_CASE(delivery_retries_a_gas_refusal_at_the_ceiling_and_reports_one_there) try {
   for (const auto selector : {dispatch_underfunded_selector, finalize_underfunded_selector}) {
      BOOST_TEST_CONTEXT("refusal " << selector) {
         auto fixture  = create_whole_envelope_delivery_fixture();
         auto envelope = serialize_envelope_with_attestations(test_wire_epoch, 2, 64);
         fixture->refusals = {epoch_in_refusal(selector, 2)};

         const auto tx = fixture->outpost->deliver_outbound_envelope(
            test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

         BOOST_CHECK(!tx.empty());
         check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
         BOOST_REQUIRE_EQUAL(fixture->attempted_budgets.size(), 2u);
         BOOST_CHECK(fixture->attempted_budgets[0] < sysio::EIP_7825_TX_GAS_CAP);
         BOOST_CHECK_EQUAL(fixture->attempted_budgets[1], sysio::EIP_7825_TX_GAS_CAP);
         BOOST_CHECK_EQUAL(fixture->delivery_calls[0].gas_budget, sysio::EIP_7825_TX_GAS_CAP);
      }
   }
   {
      auto fixture  = create_whole_envelope_delivery_fixture();
      auto envelope = make_envelope(mid_envelope_bytes);   // unreadable: funded to the ceiling outright
      fixture->refusals = {epoch_in_refusal(handler_gas_exhausted_selector, 3)};

      BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                           test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds)),
                        sysio::chain::outpost_delivery_incomplete_exception);
      BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 0u);
      BOOST_REQUIRE_EQUAL(fixture->attempted_budgets.size(), 1u);
      BOOST_CHECK_EQUAL(fixture->attempted_budgets[0], sysio::EIP_7825_TX_GAS_CAP);
   }
   // Any other refusal is the job's to see.
   {
      auto fixture  = create_whole_envelope_delivery_fixture();
      auto envelope = make_envelope(mid_envelope_bytes);
      fixture->refusals = {fc::network::json_rpc::json_rpc_error(json_rpc_parse_error_code, "parse error")};

      BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                           test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds)),
                        fc::network::json_rpc::json_rpc_error);
      BOOST_CHECK_EQUAL(fixture->attempted_budgets.size(), 1u);
   }
} FC_LOG_AND_RETHROW();

/// A refusal that says the outpost moved under the read — here, the epoch
/// finalized between the read and the send — is answered by a fresh read at
/// the head, not a guess; one that survives fresh reads is reported.
BOOST_AUTO_TEST_CASE(delivery_rereads_at_the_head_after_a_stale_refusal) try {
   {
      auto fixture  = create_whole_envelope_delivery_fixture();
      auto envelope = make_envelope(mid_envelope_bytes);
      fixture->refusals                   = {epoch_in_refusal(non_sequential_epoch_selector, 2)};
      fixture->next_epoch_index_responses = {encode_next_epoch_index_result(test_wire_epoch),
                                             encode_next_epoch_index_result(test_different_wire_epoch)};

      const auto tx = fixture->outpost->deliver_outbound_envelope(
         test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

      BOOST_CHECK(tx.empty());
      BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 0u);
      BOOST_CHECK_EQUAL(fixture->attempted_budgets.size(), 1u);
      BOOST_CHECK_EQUAL(fixture->next_epoch_reads, 2u);
      BOOST_CHECK_EQUAL(fixture->rpc->block_number_reads, 2u);
   }
   {
      auto fixture  = create_whole_envelope_delivery_fixture();
      auto envelope = make_envelope(mid_envelope_bytes);
      fixture->refusals = {epoch_in_refusal(not_active_operator_selector, 1),
                           epoch_in_refusal(not_active_operator_selector, 1),
                           epoch_in_refusal(not_active_operator_selector, 1)};
      fixture->own_delivery_responses = {encode_word_result(zero_digest_word)};

      BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                           test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds)),
                        fc::network::json_rpc::json_rpc_error);
      BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 0u);
      BOOST_CHECK_EQUAL(fixture->attempted_budgets.size(), 3u);
   }
} FC_LOG_AND_RETHROW();

/// A progress read refused by a backend that has not seen the pinned block yet
/// is retried AT THAT BLOCK, never taken as "not tipped" (which would send a
/// duplicate delivery) and never re-read at a fresh head. Covered at the
/// tick-start head and at the block the relay's own call just confirmed in.
BOOST_AUTO_TEST_CASE(delivery_retries_a_progress_read_the_backend_cannot_serve_yet) try {
   const std::vector<std::string> expected_blocks{pinned_block_hex(test_head_block),
                                                  pinned_block_hex(test_head_block + 1)};
   // Refused once at the head, before anything is sent.
   {
      auto fixture  = create_whole_envelope_delivery_fixture();
      auto envelope = make_envelope(mid_envelope_bytes);
      fixture->spill_read_refusals = {unknown_block_refusal()};

      const auto tx = fixture->outpost->deliver_outbound_envelope(
         test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

      BOOST_CHECK(!tx.empty());
      check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
      // Three attempts at the cursor: refused at the head, answered at the head,
      // answered at the receipt's block. Only the answers consume a response.
      BOOST_CHECK_EQUAL(fixture->spill_read_attempts, 3u);
      BOOST_CHECK_EQUAL(fixture->spill_reads, 2u);
      // The refused attempt's earlier reads are discarded and re-read whole.
      BOOST_CHECK_EQUAL(fixture->next_epoch_reads, 3u);
      const auto blocks = fixture->blocks_read();
      BOOST_CHECK_EQUAL_COLLECTIONS(blocks.begin(), blocks.end(), expected_blocks.begin(), expected_blocks.end());
      BOOST_CHECK_EQUAL(fixture->rpc->block_number_reads, 1u);
   }
   // Refused once at the receipt's block, right after the relay's own delivery.
   {
      auto fixture  = create_whole_envelope_delivery_fixture();
      auto envelope = make_envelope(mid_envelope_bytes);
      fixture->spill_read_refusals = {std::nullopt, unknown_block_refusal()};

      const auto tx = fixture->outpost->deliver_outbound_envelope(
         test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

      BOOST_CHECK(!tx.empty());
      // ONE delivery: the refused read did not read as "nothing recorded".
      check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
      BOOST_CHECK_EQUAL(fixture->spill_read_attempts, 3u);
      BOOST_CHECK_EQUAL(fixture->spill_reads, 2u);
      BOOST_CHECK_EQUAL(fixture->next_epoch_reads, 3u);
      // The retry stayed on the receipt's block; the head was never re-read.
      const auto blocks = fixture->blocks_read();
      BOOST_CHECK_EQUAL_COLLECTIONS(blocks.begin(), blocks.end(), expected_blocks.begin(), expected_blocks.end());
      BOOST_CHECK_EQUAL(fixture->rpc->block_number_reads, 1u);
   }
} FC_LOG_AND_RETHROW();

/// A backend can recover after the former ten-second cap without abandoning
/// the pinned block or sending a duplicate transaction.
BOOST_AUTO_TEST_CASE(delivery_progress_retry_survives_more_than_ten_seconds_of_backend_lag) try {
   // Backoffs of 250 ms, 500 ms, then eleven 1 s waits exceed the old budget.
   constexpr size_t lagging_read_attempts = 13;
   constexpr auto delivery_budget = fc::seconds(60);
   auto fixture = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->spill_read_refusals.assign(lagging_read_attempts, unknown_block_refusal());

   const auto tx = fixture->outpost->deliver_outbound_envelope(test_wire_epoch, envelope, delivery_budget);

   BOOST_CHECK(!tx.empty());
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
   BOOST_CHECK_EQUAL(fixture->spill_read_attempts, lagging_read_attempts + 2);
   const std::vector<std::string> expected_blocks{pinned_block_hex(test_head_block),
                                                 pinned_block_hex(test_head_block + 1)};
   const auto blocks = fixture->blocks_read();
   BOOST_CHECK_EQUAL_COLLECTIONS(blocks.begin(), blocks.end(), expected_blocks.begin(), expected_blocks.end());
   BOOST_CHECK_EQUAL(fixture->rpc->block_number_reads, 1u);
} FC_LOG_AND_RETHROW();

/// A backend that never catches up to the pinned block within the tick's
/// deadline ends the tick in a timeout — which the job retries — never in a
/// decision taken without the read, and never in a second, paid delivery.
BOOST_AUTO_TEST_CASE(delivery_times_out_rather_than_guess_when_the_pinned_block_never_serves) try {
   /// More refusals than the retry's backoff can attempt inside the deadline.
   constexpr size_t persistent_refusal_attempts = 64;
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->spill_read_refusals.push_back(std::nullopt);   // the head read before the delivery answers
   fixture->spill_read_refusals.insert(fixture->spill_read_refusals.end(), persistent_refusal_attempts,
                                       unknown_block_refusal());

   try {
      fixture->outpost->deliver_outbound_envelope(test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));
      BOOST_FAIL("a pinned block the node never serves must end the tick in a timeout");
   } catch (const fc::timeout_exception& timeout) {
      // The timeout carries the node's last refusal, so the log names why the
      // block never served instead of a bare deadline.
      BOOST_CHECK_NE(timeout.to_detail_string().find(unknown_block_rpc_message), std::string::npos);
   }

   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
   // The read was retried, not abandoned after the first refusal …
   BOOST_CHECK_GT(fixture->spill_read_attempts, 2u);
   BOOST_CHECK_EQUAL(fixture->spill_reads, 1u);
   // … and every retry stayed pinned to the receipt's block.
   const std::vector<std::string> expected_blocks{pinned_block_hex(test_head_block),
                                                  pinned_block_hex(test_head_block + 1)};
   const auto blocks = fixture->blocks_read();
   BOOST_CHECK_EQUAL_COLLECTIONS(blocks.begin(), blocks.end(), expected_blocks.begin(), expected_blocks.end());
   BOOST_CHECK_EQUAL(fixture->rpc->block_number_reads, 1u);
} FC_LOG_AND_RETHROW();

/// Transport timeouts retain their cause, with neutral context only when an
/// earlier RPC refusal exists; they must not be labeled as retry-budget expiry.
BOOST_AUTO_TEST_CASE(progress_transport_timeout_preserves_its_cause_and_optional_refusal) try {
   constexpr std::string_view transport_timeout_message = "HTTP response header deadline exceeded";
   constexpr std::string_view refusal_context = "last RPC refusal:";
   constexpr std::string_view incorrect_budget_context = "pinned read's budget";
   constexpr auto delivery_budget = fc::seconds(10);
   for (const bool with_prior_refusal : {false, true}) {
      auto fixture = create_whole_envelope_delivery_fixture();
      auto envelope = make_envelope(mid_envelope_bytes);
      size_t attempts = 0;
      fixture->inbound->dispatch_spill =
         [&](const block_number_or_tag_t&, uint32_t&) -> fc::variant {
            ++attempts;
            if (with_prior_refusal && attempts == 1) throw unknown_block_refusal();
            FC_THROW_EXCEPTION(fc::timeout_exception, "{}", std::string(transport_timeout_message));
         };
      try {
         fixture->outpost->deliver_outbound_envelope(test_wire_epoch, envelope, delivery_budget);
         BOOST_FAIL("a transport timeout must propagate");
      } catch (const fc::timeout_exception& timeout) {
         const auto detail = timeout.to_detail_string();
         BOOST_CHECK_NE(detail.find(transport_timeout_message), std::string::npos);
         BOOST_CHECK_EQUAL(detail.find(refusal_context) != std::string::npos, with_prior_refusal);
         BOOST_CHECK_EQUAL(detail.find(unknown_block_rpc_message) != std::string::npos, with_prior_refusal);
         BOOST_CHECK_EQUAL(detail.find(incorrect_budget_context), std::string::npos);
      }
      BOOST_CHECK_EQUAL(attempts, with_prior_refusal ? 2u : 1u);
      BOOST_CHECK(fixture->delivery_calls.empty());
   }
} FC_LOG_AND_RETHROW();

/// A progress read the node refuses for its PARAMETERS -- what a geth-backed
/// endpoint answers a request only anvil accepts -- is not a backend behind
/// the pinned block. It fails the tick at once with the node's own reason,
/// never retried for the pinned read's whole budget and never reported as a
/// timeout, which is how the hoodi relay's `-32602` hid for a day as "Timeout".
BOOST_AUTO_TEST_CASE(delivery_fails_the_tick_at_once_on_a_progress_read_the_node_refuses_as_malformed) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->spill_read_refusals = {malformed_calldata_refusal()};

   try {
      fixture->outpost->deliver_outbound_envelope(test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));
      BOOST_FAIL("a refusal of the read's parameters must fail the tick");
   } catch (const fc::network::json_rpc::json_rpc_error& refusal) {
      BOOST_CHECK_EQUAL(refusal.code, invalid_params_rpc_code);
      BOOST_CHECK_EQUAL(refusal.top_message(), std::string(malformed_calldata_message));
   }
   // One attempt, no waiting out a budget the retry could never satisfy.
   BOOST_CHECK_EQUAL(fixture->spill_read_attempts, 1u);
   // Nothing was sent on a read that never completed.
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 0u);
   BOOST_CHECK_EQUAL(fixture->attempted_budgets.size(), 0u);
} FC_LOG_AND_RETHROW();

/// Which refusals the pinned read waits out: the ways geth, erigon, besu, reth
/// and nethermind say a block is not served there -- and nothing else.
BOOST_AUTO_TEST_CASE(block_unavailable_refusals_are_told_apart_from_request_refusals) try {
   using sysio::outpost_ethereum_client_detail::is_block_unavailable_refusal;
   // geth and erigon: the generic code with their messages, including pruned state.
   BOOST_CHECK(is_block_unavailable_refusal(unknown_block_rpc_code, "header not found"));
   BOOST_CHECK(is_block_unavailable_refusal(unknown_block_rpc_code, "unknown block"));
   BOOST_CHECK(is_block_unavailable_refusal(
      unknown_block_rpc_code, "missing trie node 0ab3 (path ) state 0ab3 is not available, not found"));
   BOOST_CHECK(
      is_block_unavailable_refusal(unknown_block_rpc_code, "historical state not available in path scheme yet"));
   // besu capitalises; the match is case-insensitive.
   BOOST_CHECK(is_block_unavailable_refusal(unknown_block_rpc_code, "Block not found"));
   // reth and nethermind: EIP-1474's resource-not-found code, whatever the message.
   BOOST_CHECK(is_block_unavailable_refusal(-32001, "header not found"));
   BOOST_CHECK(is_block_unavailable_refusal(-32001, "Resource not found"));

   // A refusal of the request is not a block the node lacks.
   BOOST_CHECK(!is_block_unavailable_refusal(invalid_params_rpc_code, std::string(malformed_calldata_message)));
   BOOST_CHECK(!is_block_unavailable_refusal(-32601, "the method eth_call does not exist/is not available"));
   BOOST_CHECK(!is_block_unavailable_refusal(contract_revert_rpc_code, "execution reverted"));
   BOOST_CHECK(!is_block_unavailable_refusal(unknown_block_rpc_code, "insufficient funds for gas * price + value"));
   BOOST_CHECK(!is_block_unavailable_refusal(unknown_block_rpc_code, ""));
} FC_LOG_AND_RETHROW();

/// A tick sends at most `MAX_CONTINUATIONS_PER_TICK` calls; an epoch still
/// open after that is handed to the next tick through the retry exception,
/// never marked handled.
BOOST_AUTO_TEST_CASE(delivery_ends_the_tick_at_the_continuation_bound) try {
   constexpr uint16_t continuation_bound = 32;
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   // Every call dispatches one more attestation and spills again.
   for (uint16_t dispatched = 1; dispatched <= continuation_bound + 1; ++dispatched) {
      fixture->spill_responses.push_back(encode_dispatch_spill_result(true, dispatched, false, false));
   }
   fixture->spill_responses.erase(fixture->spill_responses.begin());   // drop the never-tipped default
   fixture->settle_on(envelope);

   BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                        test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, continuation_bound);
   // The bound was decided from a read AFTER the last send, at its block.
   BOOST_CHECK_EQUAL(fixture->spill_reads, continuation_bound + 1u);
} FC_LOG_AND_RETHROW();

/// The cursor readers fail closed: a spill word that does not decode, or a
/// digest that is not one 32-byte word, is an error, never "not tipped" or
/// "never delivered" — either of which would send a fresh delivery into an
/// epoch that may already have settled.
BOOST_AUTO_TEST_CASE(delivery_fails_closed_on_malformed_cursor_reads) try {
   {
      auto fixture  = create_whole_envelope_delivery_fixture();
      auto envelope = make_envelope(mid_envelope_bytes);
      fixture->spill_responses = {std::string(hex_prefix) + abi_word(1)};   // one word of four
      BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                           test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds)),
                        fc::exception);
      BOOST_CHECK_EQUAL(fixture->attempted_budgets.size(), 0u);
   }
   {
      auto fixture  = create_whole_envelope_delivery_fixture();
      auto envelope = make_envelope(mid_envelope_bytes);
      fixture->own_delivery_responses = {std::string(hex_prefix)};   // no word at all
      BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                           test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds)),
                        fc::exception);
      BOOST_CHECK_EQUAL(fixture->attempted_budgets.size(), 0u);
   }
   {
      auto fixture  = create_whole_envelope_delivery_fixture();
      auto envelope = make_envelope(mid_envelope_bytes);
      fixture->next_epoch_index_responses = {"0xzz"};
      // The ABI decoder's own refusal of a non-hex response, not an fc::exception.
      BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                           test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds)),
                        std::exception);
      BOOST_CHECK_EQUAL(fixture->attempted_budgets.size(), 0u);
   }
} FC_LOG_AND_RETHROW();

/// A transport failure on a continuation propagates after the delivery that
/// landed stands: the tick abandons, nothing is rolled back, and the next tick
/// resumes from the outpost's cursor.
BOOST_AUTO_TEST_CASE(delivery_propagates_a_transport_failure_on_a_continuation) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(sysio::OPP_MAX_ENVELOPE_BYTES);
   fixture->spill_responses = {
      encode_dispatch_spill_result(false, 0, false, false),
      encode_dispatch_spill_result(true, 4, false, false),
   };
   fixture->settle_on(envelope, /*recorded_from_read=*/1);
   fixture->refusals = {std::nullopt, fc::network::json_rpc::json_rpc_error(json_rpc_parse_error_code, "gateway timeout")};

   BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                        test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds)),
                     fc::network::json_rpc::json_rpc_error);
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
   BOOST_CHECK_EQUAL(fixture->attempted_budgets.size(), 2u);
} FC_LOG_AND_RETHROW();

/// Mid-sequence deadline expiry, the scenario the cursor exists for: the
/// delivery outlasts the whole budget, so the continuation's pre-flight
/// `throw_if_past_deadline` abandons the tick with nothing rolled back, and the
/// next tick continues from the cursor instead of re-delivering.
BOOST_AUTO_TEST_CASE(delivery_abandons_on_deadline_then_continues_next_tick) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(sysio::OPP_MAX_ENVELOPE_BYTES);

   constexpr int64_t delivery_budget_ms = 50;
   fixture->first_call_delay = std::chrono::milliseconds{delivery_budget_ms * 4};
   fixture->spill_responses = {
      encode_dispatch_spill_result(false, 0, false, false),
      encode_dispatch_spill_result(true, 6, false, false),
   };
   fixture->settle_on(envelope, /*recorded_from_read=*/1);

   BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(
                        test_wire_epoch, envelope, fc::milliseconds(delivery_budget_ms)),
                     fc::timeout_exception);

   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);

   // Next tick: the outpost reports the epoch tipped on our digest with six
   // attestations routed, and the relay continues rather than re-delivering.
   fixture->delivery_calls.clear();
   fixture->first_call_delay = std::chrono::milliseconds{0};
   fixture->spill_reads = 0;
   fixture->spill_responses = {
      encode_dispatch_spill_result(true, 6, false, false),
      encode_dispatch_spill_result(true, 6, true, true),
   };

   const auto tx = fixture->outpost->deliver_outbound_envelope(
      test_wire_epoch, envelope, fc::seconds(test_rpc_deadline_seconds));

   BOOST_CHECK(!tx.empty());
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
} FC_LOG_AND_RETHROW();

// ── read confirmation ────────────────────────────────────────────────────

/// A tag confirmation reads at the tag; `latest` reads the configured depth
/// below the head, or the finalized block when that is fresher, or the
/// finalized block outright while finality lags past the limit.
BOOST_AUTO_TEST_CASE(read_confirmation_resolves_the_block_to_read_at) try {
   auto stack = create_relay_test_stack();
   auto& rpc  = *stack.rpc;
   const auto resolve = [&](const ethereum_read_confirmation& confirmation) {
      return stack.eth_client->resolve_read_block(confirmation);
   };

   for (const auto tag : {block_tag_t::finalized, block_tag_t::safe}) {
      const auto read = resolve(ethereum_read_confirmation{.tag = tag});
      BOOST_CHECK(read.block == block_number_or_tag_t{tag});
      BOOST_CHECK(!read.finality_fallback);
   }

   // A finalized block two behind the head is fresher than 12 confirmations.
   auto read = resolve(ethereum_read_confirmation_defaults);
   BOOST_CHECK(read.block == block_number_or_tag_t{pinned_block_hex(test_head_block - test_finalized_lag_blocks)});
   BOOST_CHECK(!read.finality_fallback);
   BOOST_CHECK(read.finality_lag == fc::seconds(test_finalized_lag_seconds));

   // Mainnet's shape: finality ~70 blocks behind, so the read is 12 deep.
   constexpr uint64_t mainnet_finalized_lag_blocks  = 70;
   constexpr uint64_t mainnet_finalized_lag_seconds = 70 * 12;
   rpc.finalized_lag_blocks  = mainnet_finalized_lag_blocks;
   rpc.finalized_lag_seconds = mainnet_finalized_lag_seconds;
   read = resolve(ethereum_read_confirmation_defaults);
   const uint64_t twelve_deep = test_head_block - (default_read_confirmations - 1);
   BOOST_CHECK(read.block == block_number_or_tag_t{pinned_block_hex(twelve_deep)});
   BOOST_CHECK(!read.finality_fallback);

   // One confirmation is the head itself.
   read = resolve(ethereum_read_confirmation{.tag = block_tag_t::latest, .confirmations = 1});
   BOOST_CHECK(read.block == block_number_or_tag_t{pinned_block_hex(test_head_block)});

   // Finality lagging past the limit: the finalized block, whatever the depth.
   rpc.finalized_lag_seconds = default_max_finality_lag.to_seconds() + 1;
   read = resolve(ethereum_read_confirmation_defaults);
   BOOST_CHECK(read.finality_fallback);
   BOOST_CHECK(read.block == block_number_or_tag_t{pinned_block_hex(test_head_block - mainnet_finalized_lag_blocks)});
   BOOST_CHECK(read.finality_lag == fc::seconds(default_max_finality_lag.to_seconds() + 1));

   // Exactly at the limit is not past it.
   rpc.finalized_lag_seconds = default_max_finality_lag.to_seconds();
   BOOST_CHECK(!resolve(ethereum_read_confirmation_defaults).finality_fallback);

   // A depth below genesis reads at whichever of genesis and finalized is later.
   read = resolve(ethereum_read_confirmation{.tag = block_tag_t::latest, .confirmations = 1000});
   BOOST_CHECK(read.block == block_number_or_tag_t{pinned_block_hex(test_head_block - mainnet_finalized_lag_blocks)});
} FC_LOG_AND_RETHROW();

/// A read confirmation no read can be made at is refused before any RPC.
BOOST_AUTO_TEST_CASE(read_confirmation_refuses_what_no_read_can_be_made_at) try {
   auto stack = create_relay_test_stack();
   for (const auto& confirmation :
        {ethereum_read_confirmation{.tag = block_tag_t::earliest},
         ethereum_read_confirmation{.tag = block_tag_t::pending},
         ethereum_read_confirmation{.tag = block_tag_t::latest, .confirmations = 0},
         ethereum_read_confirmation{.tag = block_tag_t::latest, .max_finality_lag = fc::milliseconds(999)}}) {
      BOOST_CHECK_THROW(validate_read_confirmation(confirmation), fc::invalid_arg_exception);
      BOOST_CHECK_THROW(stack.eth_client->resolve_read_block(confirmation), fc::invalid_arg_exception);
   }
   BOOST_CHECK_NO_THROW(validate_read_confirmation(ethereum_read_confirmation_defaults));
} FC_LOG_AND_RETHROW();

// ── delivery settled at the read confirmation ────────────────────────────

/// A delivery the head shows recorded is not reported handled until the read
/// confirmation shows it too: the tick ends in the retry exception, and a
/// later tick that finds it there returns.
BOOST_AUTO_TEST_CASE(delivery_is_handled_only_once_the_read_confirmation_shows_it) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->settled_own_delivery_response = encode_word_result(zero_digest_word);

   BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(test_wire_epoch, envelope,
                                                                 fc::seconds(test_rpc_deadline_seconds)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
   BOOST_CHECK_EQUAL(fixture->settled_reads, 1u);

   // Next tick: recorded at the head, so nothing is sent; still not at the
   // read confirmation, so still not handled.
   fixture->delivery_calls.clear();
   BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(test_wire_epoch, envelope,
                                                                 fc::seconds(test_rpc_deadline_seconds)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK(fixture->delivery_calls.empty());

   // The record reaches the read confirmation: handled, still with nothing sent.
   fixture->settled_own_delivery_response.reset();
   const auto tx = fixture->outpost->deliver_outbound_envelope(test_wire_epoch, envelope,
                                                               fc::seconds(test_rpc_deadline_seconds));
   BOOST_CHECK(tx.empty());
   BOOST_CHECK(fixture->delivery_calls.empty());
} FC_LOG_AND_RETHROW();

/// An epoch the head shows the outpost past is handled only once the read
/// confirmation shows it closed, tipped or carrying this relay's delivery.
BOOST_AUTO_TEST_CASE(a_closed_epoch_is_handled_only_once_the_read_confirmation_shows_it) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->next_epoch_index_responses        = {encode_next_epoch_index_result(test_different_wire_epoch)};
   fixture->settled_next_epoch_index_response = encode_next_epoch_index_result(test_wire_epoch);
   fixture->settled_spill_response            = encode_dispatch_spill_result(false, 0, false, false);
   fixture->settled_own_delivery_response     = encode_word_result(zero_digest_word);

   BOOST_CHECK_THROW(fixture->outpost->deliver_outbound_envelope(test_wire_epoch, envelope,
                                                                 fc::seconds(test_rpc_deadline_seconds)),
                     sysio::chain::outpost_delivery_incomplete_exception);

   for (const auto& [next_epoch, spill] :
        {std::pair{encode_next_epoch_index_result(test_different_wire_epoch),
                   encode_dispatch_spill_result(false, 0, false, false)},
         std::pair{encode_next_epoch_index_result(test_wire_epoch),
                   encode_dispatch_spill_result(true, 1, false, false)}}) {
      fixture->settled_next_epoch_index_response = next_epoch;
      fixture->settled_spill_response            = spill;
      BOOST_CHECK(fixture->outpost->deliver_outbound_envelope(test_wire_epoch, envelope,
                                                              fc::seconds(test_rpc_deadline_seconds))
                     .empty());
   }
   BOOST_CHECK(fixture->delivery_calls.empty());
} FC_LOG_AND_RETHROW();

// ── the signer's journal ─────────────────────────────────────────────────

/// A short tick for the cases that wait out a pending call.
constexpr int64_t in_flight_tick_ms = 1500;

/// The scripted base fee that prices out a call signed at the scripted fees:
/// its whole fee cap, so the call pays no tip at all.
const std::string pricing_out_base_fee_hex = format_rpc_quantity(fc::uint256{test_scripted_max_fee});

/// Deliver `envelope` for the test epoch with a deadline of `deadline`.
std::string deliver(whole_envelope_delivery_fixture& fixture, const std::vector<char>& envelope,
                    fc::microseconds deadline = fc::seconds(test_rpc_deadline_seconds)) {
   return fixture.outpost->deliver_outbound_envelope(test_wire_epoch, envelope, deadline);
}

/// A call whose receipt wait runs out stays in the journal, pending, and the
/// tick ends in the retry exception rather than an error.
BOOST_AUTO_TEST_CASE(an_epoch_in_without_a_receipt_stays_pending_in_the_journal) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->unconfirmed_calls = {1};

   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
   const auto submission = fixture->only_submission();
   BOOST_CHECK(submission.purpose == sysio::submission_purpose::epoch_in);
   BOOST_CHECK(submission.state == sysio::submission_state::pending);
   BOOST_CHECK_EQUAL(submission.epoch_index, test_wire_epoch);
   BOOST_CHECK(submission.transaction.nonce == fc::uint256{0});
   BOOST_REQUIRE_EQUAL(submission.attempts.size(), 1u);
   // The signed bytes are kept beside the hash computed from them.
   const auto& attempt = submission.attempts.front();
   BOOST_REQUIRE(!attempt.raw_hex.empty());
   BOOST_CHECK_EQUAL(attempt.tx_hash,
                     "0x" + fc::crypto::keccak256::hash(std::span<const uint8_t>(fc::from_hex(attempt.raw_hex))).str());
} FC_LOG_AND_RETHROW();

/// A call whose receipt the client refuses after the send stays in the journal,
/// pending, as one without a receipt does: the node may hold it.
BOOST_AUTO_TEST_CASE(an_epoch_in_with_a_refused_receipt_stays_pending_in_the_journal) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->refused_receipt_calls = {1};

   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
   const auto submission = fixture->only_submission();
   BOOST_CHECK(submission.purpose == sysio::submission_purpose::epoch_in);
   BOOST_CHECK(submission.state == sysio::submission_state::pending);
   BOOST_CHECK_EQUAL(submission.attempts.size(), 1u);
} FC_LOG_AND_RETHROW();

/// The next tick finds the pending call's receipt, reads the outpost from the
/// block it landed in, and sends nothing a second time. The call stays in the
/// journal, landed, until its nonce is used at the read confirmation.
BOOST_AUTO_TEST_CASE(a_landed_epoch_in_is_not_sent_again) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->unconfirmed_calls = {1};
   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);

   constexpr uint64_t landed_block = test_head_block + 3;
   fixture->rpc->land(fixture->only_submission().attempts.front().tx_hash, 0, landed_block);
   fixture->delivery_calls.clear();
   fixture->read_blocks.clear();

   BOOST_CHECK(deliver(*fixture, envelope).empty());
   BOOST_CHECK(fixture->delivery_calls.empty());
   BOOST_CHECK(fixture->rpc->sent_hashes.empty());
   const auto submission = fixture->only_submission();
   BOOST_CHECK(submission.state == sysio::submission_state::landed);
   BOOST_CHECK(submission.landed_at == fc::uint256{landed_block});
   // Read where the call landed, past the head a lagging backend reports.
   const auto blocks = fixture->blocks_read();
   BOOST_REQUIRE(!blocks.empty());
   BOOST_CHECK_EQUAL(blocks.front(), pinned_block_hex(landed_block));
} FC_LOG_AND_RETHROW();

/// A call that reverted still used its nonce: it is settled, and the outpost's
/// state decides what to send next, at the next nonce.
BOOST_AUTO_TEST_CASE(a_reverted_epoch_in_is_settled) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->unconfirmed_calls = {1};
   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   fixture->rpc->land(fixture->only_submission().attempts.front().tx_hash, 0, test_head_block + 1, "0x0");
   // Nothing recorded where it landed: deliver again, and the second call lands it.
   fixture->settlement_reads = 0;

   BOOST_CHECK(!deliver(*fixture, envelope).empty());
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 2u);
   const auto submissions = fixture->outpost->submissions();
   BOOST_REQUIRE_EQUAL(submissions.size(), 2u);
   BOOST_CHECK(submissions.front().state == sysio::submission_state::landed);
   BOOST_CHECK(submissions.back().transaction.nonce == fc::uint256{1});
} FC_LOG_AND_RETHROW();

/// A call whose nonce is used at the read confirmation is forgotten without its receipt being read again, so a
/// receipt that would not parse does not hold the signer on it.
BOOST_AUTO_TEST_CASE(a_settled_epoch_in_whose_late_receipt_does_not_read_is_forgotten) try {
   constexpr auto malformed_block_quantity = "not-a-quantity";
   auto           fixture                  = create_whole_envelope_delivery_fixture();
   const auto     envelope                 = script_finalizing_delivery(*fixture);
   fixture->unconfirmed_calls              = {1};
   BOOST_CHECK_THROW(deliver_tick(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);

   const auto hash = fixture->only_submission().attempts.front().tx_hash;
   fixture->rpc->land(hash, 0, test_head_block + 1);
   fixture->rpc->receipts[hash] = fc::mutable_variant_object("status", "0x1")("blockNumber", malformed_block_quantity)(
      "logs", fixture->receipt_logs.front());
   fixture->rpc->settled_nonce = 1;

   BOOST_CHECK_NO_THROW(deliver_tick(*fixture, envelope));
   BOOST_CHECK(fixture->outpost->submissions().empty());
} FC_LOG_AND_RETHROW();

/// A call still pending at a price the market includes is waited for, not
/// replaced; while it is pending nothing else is sent.
BOOST_AUTO_TEST_CASE(a_pending_epoch_in_at_a_fair_price_is_waited_for) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->unconfirmed_calls = {1};
   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   fixture->rpc->known_hashes.insert(fixture->only_submission().attempts.front().tx_hash);
   fixture->rpc->pending_nonce = 1;
   fixture->delivery_calls.clear();

   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK(fixture->delivery_calls.empty());
   BOOST_CHECK(fixture->rpc->sent_hashes.empty());
   const auto submission = fixture->only_submission();
   BOOST_CHECK(submission.state == sysio::submission_state::pending);
   BOOST_CHECK_EQUAL(submission.attempts.size(), 1u);
} FC_LOG_AND_RETHROW();

/// A call the base fee has priced out is replaced at its nonce, every fee
/// raised past what nodes require of a replacement, and both hashes are
/// watched; the replacement's receipt settles it.
BOOST_AUTO_TEST_CASE(a_priced_out_epoch_in_is_replaced_at_its_nonce) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->unconfirmed_calls = {1};
   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   fixture->rpc->known_hashes.insert(fixture->only_submission().attempts.front().tx_hash);
   fixture->rpc->pending_nonce = 1;
   fixture->rpc->base_fee_hex  = pricing_out_base_fee_hex;
   fixture->delivery_calls.clear();

   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), 1u);
   const auto replaced = fixture->only_submission();
   BOOST_CHECK(replaced.transaction.nonce == fc::uint256{0});
   BOOST_REQUIRE_EQUAL(replaced.attempts.size(), 2u);
   BOOST_CHECK_EQUAL(replaced.attempts.back().tx_hash, fixture->rpc->sent_hashes.front());
   // The tip: 10 raised by an eighth and a wei. The fee cap: the market's
   // `2 * base + tip`, above 100 raised the same way.
   const auto& fees = replaced.attempts.back().fees;
   BOOST_CHECK(fees.max_priority_fee_per_gas == fc::uint256{test_scripted_tip + test_scripted_tip / 8 + 1});
   BOOST_CHECK(fees.max_fee_per_gas == fc::uint256{2 * test_scripted_max_fee + test_scripted_tip});
   BOOST_CHECK(fixture->delivery_calls.empty());

   // The replacement lands.
   fixture->rpc->land(replaced.attempts.back().tx_hash, 0, test_head_block + 2);
   BOOST_CHECK_NO_THROW(deliver(*fixture, envelope));
   BOOST_CHECK(fixture->only_submission().state == sysio::submission_state::landed);
   BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.size(), 1u);
   BOOST_CHECK(fixture->delivery_calls.empty());
} FC_LOG_AND_RETHROW();

/// A call the node no longer holds is sent again at its nonce. The market asks
/// no more than it paid, so it goes out as the bytes it was signed as.
BOOST_AUTO_TEST_CASE(an_epoch_in_the_node_dropped_is_sent_again) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->unconfirmed_calls = {1};
   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);

   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), 1u);
   const auto resent = fixture->only_submission();
   BOOST_CHECK(resent.transaction.nonce == fc::uint256{0});
   BOOST_REQUIRE_EQUAL(resent.attempts.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.front(), resent.attempts.front().tx_hash);
} FC_LOG_AND_RETHROW();

/// A signer whose signatures are not deterministic, as AWS KMS's are not,
/// would give the same call at the same fees a new hash on every signing, and a
/// node holding the first would refuse it as an underpriced replacement. A
/// resend at fees already signed at sends the recorded bytes, so the call
/// keeps one hash however often it is re-sent.
BOOST_AUTO_TEST_CASE(a_resend_at_recorded_fees_sends_the_recorded_bytes_whatever_the_signer) try {
   auto fixture  = create_whole_envelope_delivery_fixture(relay_test_policy(), test_signer::randomized);
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->unconfirmed_calls = {1};
   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   const auto signed_once = fixture->only_submission().attempts.front();

   // The signer does give the same transaction another signature.
   const auto signed_again =
      fixture->entry->client->sign_transaction(fixture->only_submission().transaction, "epochIn");
   BOOST_CHECK_NE(signed_again.tx_hash, signed_once.tx_hash);

   // The node drops the call twice; each time it goes out as the bytes signed first.
   for (size_t drop = 1; drop <= 2; ++drop) {
      fixture->rpc->known_hashes.clear();
      BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                        sysio::chain::outpost_delivery_incomplete_exception);
      BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), drop);
      BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.back(), signed_once.tx_hash);
      const auto resent = fixture->only_submission();
      BOOST_REQUIRE_EQUAL(resent.attempts.size(), 1u);
      BOOST_CHECK_EQUAL(resent.attempts.front().raw_hex, signed_once.raw_hex);
   }
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 1u);
} FC_LOG_AND_RETHROW();

/// A nonce something else used ends the wait, and the outpost's state decides
/// what to send next.
BOOST_AUTO_TEST_CASE(an_epoch_in_nonce_used_elsewhere_is_superseded) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->unconfirmed_calls = {1};
   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   fixture->rpc->latest_nonce  = 1;
   fixture->rpc->pending_nonce = 1;
   // Nothing recorded at the head: deliver again, and the second call lands it.
   fixture->settlement_reads = 0;

   BOOST_CHECK(!deliver(*fixture, envelope).empty());
   BOOST_CHECK(fixture->rpc->sent_hashes.empty());
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 2u);
   const auto submissions = fixture->outpost->submissions();
   BOOST_REQUIRE_EQUAL(submissions.size(), 2u);
   BOOST_CHECK(submissions.front().state == sysio::submission_state::superseded);
   BOOST_CHECK(submissions.back().transaction.nonce == fc::uint256{1});
} FC_LOG_AND_RETHROW();

/// A call that landed is kept until its nonce is used at the read
/// confirmation, and forgotten then.
BOOST_AUTO_TEST_CASE(a_landed_epoch_in_is_forgotten_once_the_read_confirmation_holds_its_nonce) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   BOOST_CHECK(!deliver(*fixture, envelope).empty());
   BOOST_CHECK(fixture->only_submission().state == sysio::submission_state::landed);

   fixture->rpc->settled_nonce = 1;
   BOOST_CHECK(deliver(*fixture, envelope).empty());
   BOOST_CHECK(fixture->outpost->submissions().empty());
} FC_LOG_AND_RETHROW();

/// A call that landed and that a reorg then put back in the mempool, priced
/// out by a risen base fee, is replaced at its own nonce: nothing is queued
/// behind it at the next one.
BOOST_AUTO_TEST_CASE(a_landed_epoch_in_a_reorg_returns_to_the_mempool_is_replaced_at_its_nonce) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   // Landed at the head, not yet at the read confirmation.
   fixture->settled_own_delivery_response = encode_word_result(zero_digest_word);
   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
   const auto landed = fixture->only_submission();
   BOOST_CHECK(landed.state == sysio::submission_state::landed);

   // The reorg drops its block; the node puts the call back in its mempool,
   // where the risen base fee prices it out, and the outpost no longer shows it.
   const auto hash = landed.attempts.front().tx_hash;
   fixture->rpc->receipts.erase(hash);
   fixture->rpc->latest_nonce  = 0;
   fixture->rpc->pending_nonce = 1;
   fixture->rpc->known_hashes.insert(hash);
   fixture->rpc->base_fee_hex  = pricing_out_base_fee_hex;
   fixture->own_delivery_responses = {encode_word_result(zero_digest_word)};
   fixture->settlement_reads       = 0;
   fixture->delivery_calls.clear();

   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK(fixture->delivery_calls.empty());
   const auto replaced = fixture->only_submission();
   BOOST_CHECK(replaced.state == sysio::submission_state::pending);
   BOOST_CHECK(replaced.transaction.nonce == fc::uint256{0});
   BOOST_REQUIRE_EQUAL(replaced.attempts.size(), 2u);
   BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), 1u);
   BOOST_CHECK_EQUAL(replaced.attempts.back().tx_hash, fixture->rpc->sent_hashes.front());
} FC_LOG_AND_RETHROW();

/// A replacement the node took but whose response was lost still counts: the
/// next one is priced over its fees, not the original's. Here the original
/// pays 10/100 and the lost replacement 12/210; the base fee then rises past
/// 210 while the market tip stays 10, and a replacement priced over the
/// original's tip alone (12) would not raise the node's held 12 at all.
BOOST_AUTO_TEST_CASE(a_replacement_whose_response_was_lost_prices_the_next_one) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->unconfirmed_calls = {1};
   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   fixture->rpc->known_hashes.insert(fixture->only_submission().attempts.front().tx_hash);
   fixture->rpc->pending_nonce = 1;
   fixture->rpc->base_fee_hex  = pricing_out_base_fee_hex;
   fixture->rpc->send_outcomes = {scripted_send::response_lost};

   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)), fc::timeout_exception);
   const auto after_loss = fixture->only_submission();
   BOOST_REQUIRE_EQUAL(after_loss.attempts.size(), 2u);
   const auto& lost = after_loss.attempts.back().fees;
   BOOST_CHECK(lost.max_priority_fee_per_gas == fc::uint256{12});
   BOOST_CHECK(lost.max_fee_per_gas == fc::uint256{210});

   constexpr uint64_t risen_past_lost_cap = 250;
   fixture->rpc->base_fee_hex = format_rpc_quantity(fc::uint256{risen_past_lost_cap});
   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   const auto repriced = fixture->only_submission();
   BOOST_REQUIRE_EQUAL(repriced.attempts.size(), 3u);
   const auto& next = repriced.attempts.back().fees;
   // 12 raised by an eighth and a wei, and the market's `2 * 250 + 10` cap.
   BOOST_CHECK(next.max_priority_fee_per_gas == fc::uint256{14});
   BOOST_CHECK(next.max_fee_per_gas == fc::uint256{2 * risen_past_lost_cap + test_scripted_tip});
   BOOST_CHECK(fixture->delivery_calls.size() == 1u);
} FC_LOG_AND_RETHROW();

/// The journal belongs to the client entry, so a relay the batch operator
/// rebuilds on it (a `setoutpost` redeploy) still knows the call it left
/// pending, and sends nothing behind it.
BOOST_AUTO_TEST_CASE(a_rebuilt_relay_keeps_the_signers_journal) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->unconfirmed_calls = {1};
   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   fixture->rpc->known_hashes.insert(fixture->only_submission().attempts.front().tx_hash);
   fixture->rpc->pending_nonce = 1;

   fixture->rebuild_outpost();
   fixture->delivery_calls.clear();
   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK(fixture->delivery_calls.empty());
   BOOST_CHECK(fixture->rpc->sent_hashes.empty());
   BOOST_CHECK(fixture->only_submission().state == sysio::submission_state::pending);
} FC_LOG_AND_RETHROW();

/// After a restart the relay has no record of the call it left pending. It
/// sends nothing behind that nonce: it waits out the grace, then cancels the
/// nonce with a transfer to itself, and delivers at the next nonce once the
/// cancel lands.
BOOST_AUTO_TEST_CASE(after_a_restart_an_unaccounted_pending_nonce_is_cancelled_not_queued_behind) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->unconfirmed_calls = {1};
   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   fixture->rpc->known_hashes.insert(fixture->only_submission().attempts.front().tx_hash);
   fixture->rpc->pending_nonce = 1;

   fixture->restart_outpost();
   fixture->entry->submissions->unaccounted_nonce_grace = fc::microseconds(0);
   fixture->delivery_calls.clear();
   fixture->unconfirmed_calls.clear();

   // First sight: waited on, nothing sent.
   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK(fixture->delivery_calls.empty());
   BOOST_CHECK(fixture->rpc->sent_hashes.empty());
   BOOST_CHECK(fixture->outpost->submissions().empty());
   BOOST_REQUIRE(fixture->entry->submissions->unaccounted_nonce);
   BOOST_CHECK(fixture->entry->submissions->unaccounted_nonce->nonce == fc::uint256{0});

   // Past the grace: cancelled at its nonce, the tip and the fee cap both the
   // market's fee cap raised by an eighth and a wei.
   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK(fixture->delivery_calls.empty());
   BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), 1u);
   const auto cancel = fixture->only_submission();
   BOOST_CHECK(cancel.purpose == sysio::submission_purpose::cancel);
   BOOST_CHECK(cancel.transaction.nonce == fc::uint256{0});
   BOOST_CHECK(cancel.transaction.to == fixture->entry->client->get_signer_address());
   BOOST_CHECK(cancel.transaction.value == fc::uint256{0});
   BOOST_CHECK(cancel.transaction.data.empty());
   BOOST_REQUIRE_EQUAL(cancel.attempts.size(), 1u);
   BOOST_CHECK_EQUAL(cancel.attempts.front().tx_hash, fixture->rpc->sent_hashes.front());
   constexpr uint64_t outbid = test_scripted_max_fee + test_scripted_max_fee / 8 + 1;
   BOOST_CHECK(cancel.attempts.front().fees.max_priority_fee_per_gas == fc::uint256{outbid});
   BOOST_CHECK(cancel.attempts.front().fees.max_fee_per_gas == fc::uint256{outbid});

   // The cancel lands; the delivery goes out at the next nonce.
   fixture->rpc->land(cancel.attempts.front().tx_hash, 0, test_head_block + 1);
   fixture->settlement_reads = 0;
   BOOST_CHECK(!deliver(*fixture, envelope).empty());
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
   const auto submissions = fixture->outpost->submissions();
   BOOST_REQUIRE_EQUAL(submissions.size(), 2u);
   BOOST_CHECK(submissions.front().purpose == sysio::submission_purpose::cancel);
   BOOST_CHECK(submissions.back().transaction.nonce == fc::uint256{1});
} FC_LOG_AND_RETHROW();

/// Per-gas caps of 1,000 wei, and a total cost that leaves a 21,000-gas
/// transfer at most 200 wei a gas.
ethereum_transaction_policy total_cost_bounded_policy() {
   auto policy                     = relay_test_policy();
   policy.max_priority_fee_per_gas = 1'000;
   policy.max_fee_per_gas          = 1'000;
   policy.max_total_native_cost    = 4'200'000;
   return policy;
}

/// A cancel whose outbid fees pass the total-cost cap is sent at the cap
/// rather than not at all: the market's fee cap is 190, raised to 214, and
/// 200 a gas is the most a 21,000-gas transfer may pay.
BOOST_AUTO_TEST_CASE(a_cancel_pays_the_cap_when_the_market_asks_for_more) try {
   auto fixture  = create_whole_envelope_delivery_fixture(total_cost_bounded_policy());
   auto envelope = make_envelope(mid_envelope_bytes);
   constexpr uint64_t base_fee = 90;   // `2 * 90 + 10` = 190
   fixture->rpc->base_fee_hex  = format_rpc_quantity(fc::uint256{base_fee});
   fixture->rpc->pending_nonce = 1;    // something this relay did not sign holds nonce 0
   fixture->entry->submissions->unaccounted_nonce_grace = fc::microseconds(0);
   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);

   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.size(), 1u);
   const auto cancel = fixture->only_submission();
   BOOST_REQUIRE_EQUAL(cancel.attempts.size(), 1u);
   BOOST_CHECK(cancel.attempts.front().fees.max_priority_fee_per_gas == fc::uint256{200});
   BOOST_CHECK(cancel.attempts.front().fees.max_fee_per_gas == fc::uint256{200});
} FC_LOG_AND_RETHROW();

/// A cancel a node refuses is journaled all the same, since a node may hold
/// it, and the next tick outbids what holds the nonce with it again: at the
/// same fees it goes out as the bytes it was signed as, recorded once, even
/// from a signer that never signs the same way twice.
BOOST_AUTO_TEST_CASE(a_refused_cancel_is_kept_and_sent_again_next_tick) try {
   auto fixture  = create_whole_envelope_delivery_fixture(relay_test_policy(), test_signer::randomized);
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->rpc->pending_nonce = 1;   // something this relay did not sign holds nonce 0
   fixture->entry->submissions->unaccounted_nonce_grace = fc::microseconds(0);
   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);

   fixture->rpc->send_outcomes = {scripted_send::refused};
   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), 1u);
   const auto refused = fixture->only_submission();
   BOOST_CHECK(refused.purpose == sysio::submission_purpose::cancel);
   BOOST_REQUIRE_EQUAL(refused.attempts.size(), 1u);
   BOOST_CHECK_EQUAL(refused.attempts.front().tx_hash, fixture->rpc->sent_hashes.front());
   BOOST_CHECK(!fixture->entry->submissions->unaccounted_nonce);

   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), 2u);
   BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.back(), fixture->rpc->sent_hashes.front());
   const auto cancel = fixture->only_submission();
   BOOST_CHECK(cancel.purpose == sysio::submission_purpose::cancel);
   BOOST_CHECK_EQUAL(cancel.attempts.size(), 1u);
   BOOST_CHECK(fixture->delivery_calls.empty());
} FC_LOG_AND_RETHROW();

/// A first `epochIn` a backend refuses as already known keeps its signing,
/// although the backend the next lookup reaches does not show it yet. The call
/// is journaled, sent again at its own nonce as the same bytes while nothing
/// shows it, and waited for once the node does. Nothing is sent at a later
/// nonce, and nothing is cancelled.
BOOST_AUTO_TEST_CASE(a_first_epoch_in_refused_as_already_known_is_kept_across_lagging_backends) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->already_known_calls = {1};

   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   const auto first = fixture->only_submission();
   BOOST_REQUIRE_EQUAL(first.attempts.size(), 1u);
   const auto hash = first.attempts.front().tx_hash;

   // The backend asked next has not seen it: no such hash, nothing pending at its nonce.
   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.front(), hash);
   const auto resent = fixture->only_submission();
   BOOST_CHECK(resent.purpose == sysio::submission_purpose::epoch_in);
   BOOST_CHECK(resent.transaction.nonce == fc::uint256{0});
   BOOST_REQUIRE_EQUAL(resent.attempts.size(), 1u);
   BOOST_CHECK_EQUAL(resent.attempts.front().tx_hash, hash);

   // Now it shows the first signing pending: the call is waited for.
   fixture->rpc->known_hashes.insert(hash);
   fixture->rpc->pending_nonce = 1;
   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.size(), 1u);
   BOOST_CHECK(fixture->only_submission().state == sysio::submission_state::pending);
   BOOST_CHECK(!fixture->entry->submissions->unaccounted_nonce);
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 1u);
} FC_LOG_AND_RETHROW();

/// The market's fee cap of the replacement tests at their base fee, `2 * 95 + 10`.
constexpr uint64_t replacement_test_max_fee = 200;
/// The base fee there: the call's fee cap of 100 leaves a tip of only 5.
constexpr uint64_t replacement_test_base_fee = 95;
/// The replacement those tests sign over the call's 10/100: the tip raised by an eighth and a wei, and the
/// market's fee cap.
constexpr uint64_t replacement_test_tip = test_scripted_tip + test_scripted_tip / 8 + 1;

/// Deliver once with the receipt wait running out, so the call stays pending at nonce 0 at 10/100 and the
/// node shows it. Then raise the base fee to `replacement_test_base_fee` and run one tick, the node
/// answering its send with `outcome`: the relay replaces the call with a signing at 12/200.
///
/// @return The replacement.
sysio::submission_attempt replace_the_call_once(whole_envelope_delivery_fixture& fixture,
                                                const std::vector<char>& envelope, scripted_send outcome) {
   fixture.unconfirmed_calls = {1};
   BOOST_CHECK_THROW(deliver(fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   fixture.rpc->known_hashes.insert(fixture.only_submission().attempts.front().tx_hash);
   fixture.rpc->pending_nonce = 1;
   fixture.rpc->base_fee_hex  = format_rpc_quantity(fc::uint256{replacement_test_base_fee});
   fixture.rpc->send_outcomes = {outcome};

   BOOST_CHECK_THROW(deliver(fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   const auto replaced = fixture.only_submission();
   BOOST_REQUIRE_EQUAL(replaced.attempts.size(), 2u);
   const auto replacement = replaced.attempts.back();
   BOOST_CHECK(replacement.fees.max_priority_fee_per_gas == fc::uint256{replacement_test_tip});
   BOOST_CHECK(replacement.fees.max_fee_per_gas == fc::uint256{replacement_test_max_fee});
   return replacement;
}

/// When no replacement fits the caps, the highest signing is sent again as its
/// bytes. The call pays 10/100, and its replacement at 12/200 is refused (the
/// signer ran short of funds) and kept. Once the signer is funded the node
/// still shows only the call: replacing over the refused signing would need
/// 14/226, past the 200 cap, so the relay re-sends the 12/200 bytes, which
/// replace the call. The signer never signs the same way twice, so the sent
/// hash being the recorded one shows the bytes were not signed again.
BOOST_AUTO_TEST_CASE(a_replacement_past_the_caps_sends_the_highest_signing_again) try {
   auto policy                     = relay_test_policy();
   policy.max_priority_fee_per_gas = replacement_test_max_fee;
   policy.max_fee_per_gas          = replacement_test_max_fee;
   auto       fixture     = create_whole_envelope_delivery_fixture(policy, test_signer::randomized);
   const auto envelope    = make_envelope(mid_envelope_bytes);
   const auto replacement = replace_the_call_once(*fixture, envelope, scripted_send::refused);
   BOOST_CHECK(!fixture->rpc->known_hashes.contains(replacement.tx_hash));

   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), 2u);
   BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.back(), replacement.tx_hash);
   BOOST_CHECK(fixture->rpc->known_hashes.contains(replacement.tx_hash));
   BOOST_CHECK_EQUAL(fixture->only_submission().attempts.size(), 2u);
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 1u);
} FC_LOG_AND_RETHROW();

/// The market of the split-backend test: a base fee of 103 and a tip of 13, so
/// a fee cap of `2 * 103 + 13`.
constexpr uint64_t split_backend_base_fee = 103;
constexpr uint64_t split_backend_tip      = 13;

/// A replacement beats every signing on record, not only those the backend
/// asked shows. The write backend took the 12/200 replacement, while the read
/// backend still shows only the 10/100 call. At a base fee of 103 and a tip of
/// 13, priced over the call alone the next replacement would be 13/219, which
/// the write backend refuses as less than a tenth over the 12/200 it holds;
/// priced over both it is 14/226.
BOOST_AUTO_TEST_CASE(a_replacement_beats_a_signing_the_read_backend_does_not_show) try {
   auto       fixture     = create_whole_envelope_delivery_fixture();
   const auto envelope    = make_envelope(mid_envelope_bytes);
   const auto replacement = replace_the_call_once(*fixture, envelope, scripted_send::accepted);
   fixture->rpc->known_hashes.erase(replacement.tx_hash);
   fixture->rpc->base_fee_hex     = format_rpc_quantity(fc::uint256{split_backend_base_fee});
   fixture->rpc->priority_fee_hex = format_rpc_quantity(fc::uint256{split_backend_tip});

   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), 2u);
   const auto replaced = fixture->only_submission();
   BOOST_REQUIRE_EQUAL(replaced.attempts.size(), 3u);
   const auto& next = replaced.attempts.back();
   BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.back(), next.tx_hash);
   // 12 and 200 each raised by an eighth and a wei, above the market's 13/219.
   BOOST_CHECK(next.fees.max_priority_fee_per_gas == fc::uint256{replacement_test_tip + replacement_test_tip / 8 + 1});
   BOOST_CHECK(next.fees.max_fee_per_gas == fc::uint256{replacement_test_max_fee + replacement_test_max_fee / 8 + 1});
   // Both more than a tenth over what the write backend holds.
   BOOST_CHECK(next.fees.max_priority_fee_per_gas * 10 > fc::uint256{replacement_test_tip * 11});
   BOOST_CHECK(next.fees.max_fee_per_gas * 10 > fc::uint256{replacement_test_max_fee * 11});
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 1u);
} FC_LOG_AND_RETHROW();

/// The policy's fee cap in the rising-base-fee tests, far above what they sign.
constexpr uint64_t rising_base_fee_test_fee_cap = 500;
/// Their base fee once it has risen: one past the 12/200 replacement's fee cap.
constexpr uint64_t risen_past_replacement_base_fee = replacement_test_max_fee + 1;

/// A policy whose tip cap is the replacement tests' tip, so no replacement can
/// raise a 12 tip again, under a fee cap far above the market.
ethereum_transaction_policy tip_at_cap_policy() {
   auto policy                     = relay_test_policy();
   policy.max_priority_fee_per_gas = replacement_test_tip;
   policy.max_fee_per_gas          = rising_base_fee_test_fee_cap;
   return policy;
}

/// The base fees at which the 12/200 replacement no longer pays the market's
/// tip of 10: 195 leaves it a tip of 5, 200 leaves it none, and 201 is past its
/// fee cap.
constexpr std::array<uint64_t, 3> base_fees_the_replacement_falls_behind = {
   replacement_test_max_fee - test_scripted_tip / 2, replacement_test_max_fee, risen_past_replacement_base_fee};

/// The highest signing is not sent again once it no longer pays the market's
/// tip. The call pays 10/100 and its 12/200 replacement is refused and kept.
/// The base fee then rises to each of 195, 200 and 201, so the market asks for
/// 10 over a fee cap of `2 * base + 10`. Replacing over the refused signing
/// would need a tip of 14, past the cap of 12, and its own 12/200 bytes leave a
/// tip below 10. A signing priced over the call the node holds, 12 over the
/// market's fee cap, goes instead, and is waited for.
BOOST_AUTO_TEST_CASE(a_highest_signing_behind_the_market_tip_gives_way_to_one_over_what_the_node_holds) try {
   for (const auto base_fee : base_fees_the_replacement_falls_behind) {
      BOOST_TEST_CONTEXT("base fee " << base_fee) {
         auto       fixture     = create_whole_envelope_delivery_fixture(tip_at_cap_policy());
         const auto envelope    = make_envelope(mid_envelope_bytes);
         const auto replacement = replace_the_call_once(*fixture, envelope, scripted_send::refused);
         BOOST_CHECK(!fixture->rpc->known_hashes.contains(replacement.tx_hash));
         fixture->rpc->base_fee_hex = format_rpc_quantity(fc::uint256{base_fee});

         BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                           sysio::chain::outpost_delivery_incomplete_exception);
         BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), 2u);
         const auto replaced = fixture->only_submission();
         BOOST_REQUIRE_EQUAL(replaced.attempts.size(), 3u);
         BOOST_CHECK_EQUAL(replaced.attempts[1].tx_hash, replacement.tx_hash);
         const auto& next = replaced.attempts.back();
         BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.back(), next.tx_hash);
         BOOST_CHECK_NE(next.tx_hash, replacement.tx_hash);
         // The tip at its cap, and the market's `2 * base + 10` fee cap.
         BOOST_CHECK(next.fees.max_priority_fee_per_gas == fc::uint256{replacement_test_tip});
         BOOST_CHECK(next.fees.max_fee_per_gas == fc::uint256{2 * base_fee + test_scripted_tip});

         // The node holds it, and it pays the market's tip: nothing more is sent.
         BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                           sysio::chain::outpost_delivery_incomplete_exception);
         BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.size(), 2u);
         BOOST_CHECK_EQUAL(fixture->only_submission().attempts.size(), 3u);
         BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 1u);
      }
   }
} FC_LOG_AND_RETHROW();

/// A signing the node holds, past which the base fee has risen, is waited for
/// when no replacement fits the caps: nothing within a tip cap of 12 replaces
/// the 12/200 the node holds.
BOOST_AUTO_TEST_CASE(a_held_signing_the_base_fee_passed_is_waited_for_when_no_replacement_fits) try {
   auto       fixture     = create_whole_envelope_delivery_fixture(tip_at_cap_policy());
   const auto envelope    = make_envelope(mid_envelope_bytes);
   const auto replacement = replace_the_call_once(*fixture, envelope, scripted_send::accepted);
   // The node replaced the call with it.
   fixture->rpc->known_hashes.erase(fixture->only_submission().attempts.front().tx_hash);
   fixture->rpc->base_fee_hex = format_rpc_quantity(fc::uint256{risen_past_replacement_base_fee});

   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), 1u);
   BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.front(), replacement.tx_hash);
   BOOST_CHECK_EQUAL(fixture->only_submission().attempts.size(), 2u);
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 1u);
} FC_LOG_AND_RETHROW();

/// A journaled call whose nonce the node holds something else at, with none of
/// its hashes, is signed again at the outbid fees rather than priced off its
/// own: what it has to beat is unknown.
BOOST_AUTO_TEST_CASE(a_journaled_call_whose_nonce_something_else_holds_is_outbid) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->unconfirmed_calls = {1};
   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   fixture->rpc->pending_nonce = 1;   // held, but not by the call's hash

   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK_EQUAL(fixture->rpc->sent_hashes.size(), 1u);
   const auto outbid = fixture->only_submission();
   BOOST_CHECK(outbid.transaction.nonce == fc::uint256{0});
   BOOST_REQUIRE_EQUAL(outbid.attempts.size(), 2u);
   constexpr uint64_t outbid_fee = test_scripted_max_fee + test_scripted_max_fee / 8 + 1;
   BOOST_CHECK(outbid.attempts.back().fees.max_priority_fee_per_gas == fc::uint256{outbid_fee});
   BOOST_CHECK(outbid.attempts.back().fees.max_fee_per_gas == fc::uint256{outbid_fee});
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 1u);
} FC_LOG_AND_RETHROW();

/// The node's nonces are checked before every send, continuations included: a
/// transaction another sender left pending mid-tick stops the next call.
BOOST_AUTO_TEST_CASE(nothing_is_sent_behind_a_nonce_another_sender_took_mid_tick) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(sysio::OPP_MAX_ENVELOPE_BYTES);
   fixture->spill_responses = {
      encode_dispatch_spill_result(false, 0, false, false),   // before the delivery
      encode_dispatch_spill_result(true, 4, false, false),    // tipped, spilled after 4
      encode_dispatch_spill_result(true, 11, true, true),     // finalized
   };
   fixture->settle_on(envelope, /*recorded_from_read=*/1);
   fixture->on_confirm = [rpc = fixture->rpc](size_t call) {
      if (call == 1) rpc->pending_nonce = rpc->pending_nonce + 1;
   };

   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   check_delivery_calls(fixture->delivery_calls, envelope, test_wire_epoch, 1);
   BOOST_CHECK(fixture->only_submission().state == sysio::submission_state::landed);
   BOOST_REQUIRE(fixture->entry->submissions->unaccounted_nonce);
   BOOST_CHECK(fixture->entry->submissions->unaccounted_nonce->nonce == fc::uint256{1});
} FC_LOG_AND_RETHROW();

/// A nonce nothing fills below a journaled call is cancelled like one the node
/// holds an unknown transaction at. Another sender's transaction at nonce 0 was
/// at the head when the relay signed its call at nonce 1; a reorg then removed
/// it and the node dropped it. Nothing is pending at nonce 0, both of the
/// node's counts fall back to 0, and the call waits behind the gap. After the
/// grace a cancel fills nonce 0, and the call is not signed again.
BOOST_AUTO_TEST_CASE(a_nonce_nothing_fills_below_a_journaled_call_is_cancelled) try {
   auto fixture  = create_whole_envelope_delivery_fixture();
   auto envelope = make_envelope(mid_envelope_bytes);
   fixture->rpc->latest_nonce  = 1;   // another sender's transaction at nonce 0, at the head
   fixture->rpc->pending_nonce = 1;
   fixture->unconfirmed_calls  = {1};
   BOOST_CHECK_THROW(deliver(*fixture, envelope), sysio::chain::outpost_delivery_incomplete_exception);
   const auto call = fixture->only_submission();
   BOOST_REQUIRE(call.transaction.nonce == fc::uint256{1});

   // The reorg drops nonce 0, and the node keeps the call queued behind the gap.
   fixture->rpc->latest_nonce  = 0;
   fixture->rpc->pending_nonce = 0;
   fixture->rpc->known_hashes.insert(call.attempts.front().tx_hash);
   fixture->entry->submissions->unaccounted_nonce_grace = fc::microseconds(0);

   // First sight: waited on, nothing sent.
   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_CHECK(fixture->rpc->sent_hashes.empty());
   BOOST_REQUIRE(fixture->entry->submissions->unaccounted_nonce);
   BOOST_CHECK(fixture->entry->submissions->unaccounted_nonce->nonce == fc::uint256{0});

   // Past the grace: a cancel at nonce 0, journaled ahead of the call.
   BOOST_CHECK_THROW(deliver(*fixture, envelope, fc::milliseconds(in_flight_tick_ms)),
                     sysio::chain::outpost_delivery_incomplete_exception);
   BOOST_REQUIRE_EQUAL(fixture->rpc->sent_hashes.size(), 1u);
   const auto submissions = fixture->outpost->submissions();
   BOOST_REQUIRE_EQUAL(submissions.size(), 2u);
   const auto& cancel = submissions.front();
   BOOST_CHECK(cancel.purpose == sysio::submission_purpose::cancel);
   BOOST_CHECK(cancel.transaction.nonce == fc::uint256{0});
   BOOST_REQUIRE_EQUAL(cancel.attempts.size(), 1u);
   BOOST_CHECK_EQUAL(cancel.attempts.front().tx_hash, fixture->rpc->sent_hashes.front());
   BOOST_CHECK(submissions.back().purpose == sysio::submission_purpose::epoch_in);
   BOOST_CHECK_EQUAL(submissions.back().attempts.size(), 1u);
   BOOST_CHECK(!fixture->entry->submissions->unaccounted_nonce);
   BOOST_CHECK_EQUAL(fixture->delivery_calls.size(), 1u);
} FC_LOG_AND_RETHROW();

/// What a pending call needs: nothing while it pays the market tip, a
/// replacement once the base fee leaves it less or passes its fee cap, a
/// rebroadcast once the node no longer holds it; and the fees a resend pays,
/// within the policy's caps.
BOOST_AUTO_TEST_CASE(in_flight_decision_and_resend_fees) try {
   namespace detail = sysio::outpost_ethereum_client_detail;
   const sysio::ethereum_transaction_fees paid{.max_priority_fee_per_gas = 10, .max_fee_per_gas = 100};
   const ethereum_client::gas_config_t calm{.tip = 10, .base_fee = 45, .max_fee_per_gas = 100};
   const ethereum_client::gas_config_t risen{.tip = 10, .base_fee = 95, .max_fee_per_gas = 200};
   const ethereum_client::gas_config_t tip_war{.tip = 20, .base_fee = 45, .max_fee_per_gas = 110};

   BOOST_CHECK(detail::decide_in_flight(true, paid, calm) == detail::in_flight_step::wait);
   // At a base fee of 95 the 100 fee cap leaves only 5 of the 10 tip.
   BOOST_CHECK(detail::decide_in_flight(true, paid, risen) == detail::in_flight_step::replace);
   BOOST_CHECK(detail::decide_in_flight(true, paid, tip_war) == detail::in_flight_step::replace);
   BOOST_CHECK(detail::decide_in_flight(false, paid, calm) == detail::in_flight_step::rebroadcast);

   // A zero-tip market does not hide a fee cap the base fee has passed: the
   // call cannot be included at all.
   const sysio::ethereum_transaction_fees tipless{.max_priority_fee_per_gas = 0, .max_fee_per_gas = 100};
   const ethereum_client::gas_config_t tipless_risen{.tip = 0, .base_fee = 101, .max_fee_per_gas = 202};
   const ethereum_client::gas_config_t tipless_calm{.tip = 0, .base_fee = 45, .max_fee_per_gas = 90};
   BOOST_CHECK(detail::decide_in_flight(true, tipless, tipless_risen) == detail::in_flight_step::replace);
   BOOST_CHECK(detail::decide_in_flight(true, tipless, tipless_calm) == detail::in_flight_step::wait);

   const auto& unbounded = maximum_ethereum_transaction_policy_value();
   const detail::fee_caps policy{.max_priority_fee_per_gas = unbounded, .max_fee_per_gas = unbounded};
   BOOST_CHECK(!detail::resend_fees(detail::in_flight_step::wait, paid, calm, policy));

   auto fees = detail::resend_fees(detail::in_flight_step::replace, paid, risen, policy);
   BOOST_REQUIRE(fees);
   BOOST_CHECK(fees->max_priority_fee_per_gas == fc::uint256{12});   // 10 + 10/8 + 1
   BOOST_CHECK(fees->max_fee_per_gas == fc::uint256{200});           // the market, above 100 + 12 + 1
   // Both raised past 10% even when the market asks for less.
   fees = detail::resend_fees(detail::in_flight_step::replace, paid, calm, policy);
   BOOST_REQUIRE(fees);
   BOOST_CHECK(fees->max_priority_fee_per_gas == fc::uint256{12});
   BOOST_CHECK(fees->max_fee_per_gas == fc::uint256{113});

   fees = detail::resend_fees(detail::in_flight_step::rebroadcast, paid, tip_war, policy);
   BOOST_REQUIRE(fees);
   BOOST_CHECK(fees->max_priority_fee_per_gas == fc::uint256{20});
   BOOST_CHECK(fees->max_fee_per_gas == fc::uint256{110});

   // The caps bound a resend. The market's fees past a cap are lowered to it
   // while the bump a replacement needs still fits: 113 is needed, the market
   // asks 200, and 150 is the cap.
   auto capped            = policy;
   capped.max_fee_per_gas = 150;
   fees = detail::resend_fees(detail::in_flight_step::replace, paid, risen, capped);
   BOOST_REQUIRE(fees);
   BOOST_CHECK(fees->max_priority_fee_per_gas == fc::uint256{12});
   BOOST_CHECK(fees->max_fee_per_gas == fc::uint256{150});
   // A rebroadcast the same: 100 is needed, the market asks 110, 105 is the cap.
   capped.max_fee_per_gas = 105;
   fees = detail::resend_fees(detail::in_flight_step::rebroadcast, paid, tip_war, capped);
   BOOST_REQUIRE(fees);
   BOOST_CHECK(fees->max_priority_fee_per_gas == fc::uint256{20});
   BOOST_CHECK(fees->max_fee_per_gas == fc::uint256{105});
   // None at all when the bump itself does not fit.
   capped.max_fee_per_gas = 112;
   BOOST_CHECK(!detail::resend_fees(detail::in_flight_step::replace, paid, risen, capped));
   capped                          = policy;
   capped.max_priority_fee_per_gas = 11;
   BOOST_CHECK(!detail::resend_fees(detail::in_flight_step::replace, paid, calm, capped));

   // The total-cost term is a cap too: 21,000 gas within 4,200,000 wei is at
   // most 200 a gas, whatever the per-gas caps allow.
   auto total_bounded = total_cost_bounded_policy();
   const eip1559_tx transfer{.gas_limit = 21'000, .value = 0};
   const auto       caps = detail::transaction_fee_caps(total_bounded, transfer);
   BOOST_CHECK(caps.max_fee_per_gas == fc::uint256{200});
   BOOST_CHECK(caps.max_priority_fee_per_gas == fc::uint256{200});
   // The value comes out of the budget first; a value past it leaves nothing.
   BOOST_CHECK(detail::transaction_fee_caps(total_bounded, {.gas_limit = 21'000, .value = 2'100'000})
                  .max_fee_per_gas == fc::uint256{100});
   BOOST_CHECK(detail::transaction_fee_caps(total_bounded, {.gas_limit = 21'000, .value = 5'000'000})
                  .max_fee_per_gas == fc::uint256{0});
   // A tighter per-gas cap still binds, and no gas leaves only the per-gas caps.
   total_bounded.max_priority_fee_per_gas = 50;
   BOOST_CHECK(detail::transaction_fee_caps(total_bounded, transfer).max_priority_fee_per_gas == fc::uint256{50});
   BOOST_CHECK(detail::transaction_fee_caps(total_bounded, {.gas_limit = 0}).max_fee_per_gas == fc::uint256{1'000});
} FC_LOG_AND_RETHROW();

/// The journal's pricing and nonce arithmetic: the baseline across attempts,
/// the highest signing, the outbid fees, and the first nonce the journal does
/// not account for.
BOOST_AUTO_TEST_CASE(journal_fee_and_nonce_helpers) try {
   namespace detail = sysio::outpost_ethereum_client_detail;

   const std::vector<sysio::submission_attempt> attempts{
      {.tx_hash = "0x01", .fees = {.max_priority_fee_per_gas = 10, .max_fee_per_gas = 100}},
      {.tx_hash = "0x02", .fees = {.max_priority_fee_per_gas = 12, .max_fee_per_gas = 90}}};
   const auto highest = detail::highest_fees(attempts);
   BOOST_CHECK(highest.max_priority_fee_per_gas == fc::uint256{12});
   BOOST_CHECK(highest.max_fee_per_gas == fc::uint256{100});
   BOOST_CHECK(detail::highest_fees({}).max_fee_per_gas == fc::uint256{0});

   // The highest signing is a recorded one: the highest fee cap, the higher tip
   // breaking a tie.
   BOOST_CHECK_EQUAL(detail::highest_signing(attempts).tx_hash, "0x01");
   auto tied = attempts;
   tied.push_back({.tx_hash = "0x03", .fees = {.max_priority_fee_per_gas = 11, .max_fee_per_gas = 100}});
   BOOST_CHECK_EQUAL(detail::highest_signing(tied).tx_hash, "0x03");
   BOOST_CHECK_THROW(detail::highest_signing({}), fc::assert_exception);

   // Outbidding: tip and fee cap both the market's fee cap raised by an eighth
   // and a wei, lowered to the transaction's caps where that goes past them.
   const auto transfer_caps = detail::transaction_fee_caps(total_cost_bounded_policy(), {.gas_limit = 21'000});
   const ethereum_client::gas_config_t market{.tip = 10, .base_fee = 45, .max_fee_per_gas = 100};
   const auto outbid = detail::outbid_fees(market, transfer_caps);
   BOOST_CHECK(outbid.max_priority_fee_per_gas == fc::uint256{113});
   BOOST_CHECK(outbid.max_fee_per_gas == fc::uint256{113});
   const ethereum_client::gas_config_t dear{.tip = 10, .base_fee = 90, .max_fee_per_gas = 190};
   const auto capped_outbid = detail::outbid_fees(dear, transfer_caps);
   BOOST_CHECK(capped_outbid.max_priority_fee_per_gas == fc::uint256{200});
   BOOST_CHECK(capped_outbid.max_fee_per_gas == fc::uint256{200});

   const auto journaled = [](std::vector<uint64_t> nonces) {
      std::vector<sysio::ethereum_submission> submissions;
      for (const auto nonce : nonces) submissions.push_back({.transaction = {.nonce = nonce}});
      return submissions;
   };
   BOOST_CHECK(!detail::first_unaccounted_nonce(3, 3, journaled({})));
   BOOST_CHECK(detail::first_unaccounted_nonce(3, 5, journaled({3})) == fc::uint256{4});
   BOOST_CHECK(!detail::first_unaccounted_nonce(3, 5, journaled({3, 4})));
   BOOST_CHECK(detail::first_unaccounted_nonce(3, 4, journaled({1, 2})) == fc::uint256{3});
   BOOST_CHECK(detail::first_unaccounted_nonce(3, 6, journaled({3, 5})) == fc::uint256{4});
   // A nonce nothing fills below a journaled one, the node holding nothing past the head.
   BOOST_CHECK(detail::first_unaccounted_nonce(3, 3, journaled({4})) == fc::uint256{3});
   BOOST_CHECK(detail::first_unaccounted_nonce(3, 3, journaled({3, 5})) == fc::uint256{4});
   BOOST_CHECK(!detail::first_unaccounted_nonce(3, 3, journaled({1, 3, 4})));
} FC_LOG_AND_RETHROW();

/// The hash `sign_transaction` records before a send is the one the network
/// knows the transaction by: `keccak256` of the signed typed encoding. Both
/// vectors come from foundry (`cast mktx` with the same key, then `cast
/// keccak`), not from this client.
BOOST_AUTO_TEST_CASE(sign_transaction_hashes_the_signed_bytes_as_the_network_does) try {
   auto clean_app = gsl_lite::finally([] { appbase::application::reset_app_singleton(); });
   auto stack     = create_relay_test_stack();

   const auto set_number = stack.eth_client->sign_transaction(test_tx_01, "setNumber");
   // Prefixed, as `eth_sendRawTransaction` takes it: geth refuses the bare form.
   BOOST_CHECK_EQUAL(set_number.raw_hex,
                     "0x02f891827a690d8477359400847737208083018c80945fbdb2315678afecb367f032d93f642f64180aa380a4"
                     "3fb5c1cb000000000000000000000000000000000000000000000000000000000000003cc080a093166a3ed10a"
                     "4050dce7261c4ca8bcba16a1731117c453a326a1742c959b33f0a07c17a232cd69ce93f21a30579a2a94309b2d"
                     "71918043134b4c5df5788078a0e4");
   BOOST_CHECK_EQUAL(set_number.tx_hash, "0x16eea098d66447fccec476b189741d94a30e982a4be24c85c3fc6855dbd296ae");

   // The shape of a cancel: a zero-value transfer to the signer itself.
   const eip1559_tx cancel{
      .chain_id                 = test_evm_chain_id,
      .nonce                    = 13,
      .max_priority_fee_per_gas = 30,
      .max_fee_per_gas          = 300,
      .gas_limit                = 21'000,
      .to                       = stack.eth_client->get_signer_address(),
      .value                    = 0,
      .data                     = {},
      .access_list              = {},
   };
   BOOST_CHECK_EQUAL(stack.eth_client->sign_transaction(cancel, "cancel").tx_hash,
                     "0x1723d268db145173b604cdef1aeae3f0a3fd102a37b339fb0aa3f78d114c2f0b");
} FC_LOG_AND_RETHROW();

// ── `crank_outpost` ──────────────────────────────────────────────────────

/// The pool's three refusals are identified by selector AND shape, exactly as the `epochIn`
/// refusals are: a neighbouring error, a role error, a refusal with the wrong argument count,
/// and no bytes at all are none of them.
BOOST_AUTO_TEST_CASE(realize_yield_refusal_selectors_are_pinned) try {
   namespace crank = sysio::outpost_ethereum_client_detail;
   using refusal   = crank::realize_yield_refusal;

   BOOST_CHECK(crank::classify_realize_yield_revert(std::string(hex_prefix) + std::string(no_yield_selector)) ==
               refusal::no_yield);
   BOOST_CHECK(crank::classify_realize_yield_revert(encode_two_word_revert(
                  yield_below_deadband_selector, test_yield_delta, test_yield_deadband)) ==
               refusal::below_deadband);
   BOOST_CHECK(crank::classify_realize_yield_revert(encode_two_word_revert(
                  pool_underbacked_selector, test_yield_delta, test_yield_deadband)) ==
               refusal::underbacked);
   BOOST_CHECK(crank::classify_realize_yield_revert(std::string(hex_prefix) +
                                                    std::string(enforced_pause_selector)) == refusal::paused);
   // `EnforcedPause()` takes no arguments; one with a word attached is not it.
   BOOST_CHECK(!crank::classify_realize_yield_revert(
      std::string(hex_prefix) + std::string(enforced_pause_selector) + abi_word(1)));

   BOOST_CHECK(!crank::classify_realize_yield_revert(
      std::string(hex_prefix) + std::string(no_yield_selector) + abi_word(1)));
   BOOST_CHECK(!crank::classify_realize_yield_revert(
      std::string(hex_prefix) + std::string(pool_underbacked_selector) + abi_word(1)));
   BOOST_CHECK(!crank::classify_realize_yield_revert(
      encode_address_revert(access_managed_unauthorized_selector, test_other_operator_address)));
   BOOST_CHECK(!crank::classify_realize_yield_revert(
      encode_address_revert(unrelated_address_error_selector, test_other_operator_address)));
   BOOST_CHECK(!crank::classify_realize_yield_revert(""));
   BOOST_CHECK(!crank::classify_realize_yield_revert("0x"));
} FC_LOG_AND_RETHROW();

/// The handler word decodes to the registered address, and only a real one is routable:
/// `address(0)` and the blackhole are "no pool", and a malformed word is nothing at all.
BOOST_AUTO_TEST_CASE(handler_word_decoding_and_routability) try {
   namespace crank = sysio::outpost_ethereum_client_detail;
   const std::string pool{test_syndication_pool_address};

   const auto decoded = crank::address_from_word(encode_address_word(pool));
   BOOST_REQUIRE(decoded.has_value());
   BOOST_CHECK(crank::same_evm_address(*decoded, pool));
   BOOST_CHECK(crank::is_routable_handler(*decoded));

   const auto zero = crank::address_from_word(encode_address_word(zero_evm_address));
   BOOST_REQUIRE(zero.has_value());
   BOOST_CHECK(!crank::is_routable_handler(*zero));
   const auto blackhole = crank::address_from_word(encode_address_word(attestation_blackhole_address));
   BOOST_REQUIRE(blackhole.has_value());
   BOOST_CHECK(!crank::is_routable_handler(*blackhole));
   BOOST_CHECK(!crank::is_routable_handler(""));

   BOOST_CHECK(!crank::address_from_word(""));
   BOOST_CHECK(!crank::address_from_word("0x"));
   // A bare address is not a word.
   BOOST_CHECK(!crank::address_from_word(pool));
   auto dirty_pad = encode_address_word(pool);
   dirty_pad[hex_prefix.size()] = '1';
   BOOST_CHECK(!crank::address_from_word(dirty_pad));
   auto not_hex = encode_address_word(pool);
   not_hex.back() = 'g';
   BOOST_CHECK(!crank::address_from_word(not_hex));
} FC_LOG_AND_RETHROW();

/// An ABI set without `realizeYield` is an outpost deployment that predates the pool: the crank
/// asks the outpost nothing.
BOOST_AUTO_TEST_CASE(crank_outpost_is_idle_without_the_pool_abi) try {
   auto fixture = create_crank_fixture(/*with_pool_abi=*/false);
   fixture->handler_response = encode_address_word(test_syndication_pool_address);

   fixture->outpost->crank_outpost(test_wire_epoch, fc::seconds(test_rpc_deadline_seconds));

   BOOST_CHECK(fixture->handler_reads.empty());
   BOOST_CHECK(fixture->outpost->syndication_pool_address().empty());
} FC_LOG_AND_RETHROW();

/// Until the outpost routes `DESYNDICATE_LIQ` somewhere real there is no pool: `address(0)` and
/// the blackhole both leave the crank idle, with nothing bound and nothing sent.
BOOST_AUTO_TEST_CASE(crank_outpost_is_idle_until_the_outpost_registers_a_pool) try {
   const auto desyndicate_liq = static_cast<uint16_t>(
      magic_enum::enum_integer(sysio::opp::types::ATTESTATION_TYPE_DESYNDICATE_LIQ));
   for (const auto unregistered : {zero_evm_address, attestation_blackhole_address}) {
      BOOST_TEST_CONTEXT(unregistered) {
         auto fixture = create_crank_fixture();
         fixture->handler_response = encode_address_word(unregistered);

         fixture->outpost->crank_outpost(test_wire_epoch, fc::seconds(test_rpc_deadline_seconds));

         BOOST_REQUIRE_EQUAL(fixture->handler_reads.size(), 1u);
         BOOST_CHECK_EQUAL(fixture->handler_reads.front(), desyndicate_liq);
         BOOST_CHECK(fixture->outpost->syndication_pool_address().empty());
      }
   }
} FC_LOG_AND_RETHROW();

/// The pool the outpost names is the pool that is cranked, once per epoch, and it stays bound.
BOOST_AUTO_TEST_CASE(crank_outpost_realizes_yield_on_the_registered_pool) try {
   auto fixture = create_crank_fixture();
   fixture->handler_response = encode_address_word(test_syndication_pool_address);
   fixture->bind_stub_pool(test_syndication_pool_address);

   fixture->outpost->crank_outpost(test_wire_epoch, fc::seconds(test_rpc_deadline_seconds));
   fixture->outpost->crank_outpost(test_wire_epoch + 1, fc::seconds(test_rpc_deadline_seconds));

   BOOST_CHECK_EQUAL(fixture->handler_reads.size(), 2u);
   BOOST_CHECK_EQUAL(fixture->realize_calls, 2u);
   BOOST_CHECK(sysio::outpost_ethereum_client_detail::same_evm_address(
      fixture->outpost->syndication_pool_address(), test_syndication_pool_address));
} FC_LOG_AND_RETHROW();

/// When the outpost re-routes `DESYNDICATE_LIQ` (an upgrade to a new proxy) the crank follows:
/// it binds a wrapper to the new address before sending, and the stale stub is never called.
/// The fresh wrapper dials the fixture's dead endpoint, so the send fails -- the evidence that
/// the moved address, not the stub, was driven.
BOOST_AUTO_TEST_CASE(crank_outpost_rebinds_when_the_registered_pool_moves) try {
   auto fixture = create_crank_fixture();
   fixture->bind_stub_pool(test_syndication_pool_address);
   fixture->handler_response = encode_address_word(test_moved_syndication_pool_address);

   BOOST_CHECK_THROW(fixture->outpost->crank_outpost(test_wire_epoch, fc::seconds(test_rpc_deadline_seconds)),
                     std::exception);

   BOOST_CHECK_EQUAL(fixture->realize_calls, 0u);
   BOOST_CHECK(sysio::outpost_ethereum_client_detail::same_evm_address(
      fixture->outpost->syndication_pool_address(), test_moved_syndication_pool_address));
} FC_LOG_AND_RETHROW();

/// The pool's own refusals are outcomes of the crank, not failures: nothing to report is
/// debug-quiet, an underbacked pool is a warning, a paused (frozen) pool is info, and none of
/// them propagate.
BOOST_AUTO_TEST_CASE(crank_outpost_reads_the_pools_own_refusals_as_outcomes) try {
   const std::vector<std::pair<std::string, std::string>> refusals{
      {"WIRE_NoYield()", std::string(hex_prefix) + std::string(no_yield_selector)},
      {"WIRE_YieldBelowDeadband(uint64,uint64)",
       encode_two_word_revert(yield_below_deadband_selector, test_yield_delta, test_yield_deadband)},
      {"WIRE_PoolUnderbacked(uint64,uint64)",
       encode_two_word_revert(pool_underbacked_selector, test_yield_delta, test_yield_deadband)},
      {"EnforcedPause()", std::string(hex_prefix) + std::string(enforced_pause_selector)},
   };
   for (const auto& [description, revert_data] : refusals) {
      BOOST_TEST_CONTEXT(description) {
         auto fixture = create_crank_fixture();
         fixture->handler_response = encode_address_word(test_syndication_pool_address);
         fixture->bind_stub_pool(test_syndication_pool_address);
         fixture->realize_failure = fc::network::json_rpc::json_rpc_error(
            contract_revert_rpc_code, "execution reverted", fc::variant{revert_data});

         fixture->outpost->crank_outpost(test_wire_epoch, fc::seconds(test_rpc_deadline_seconds));

         BOOST_CHECK_EQUAL(fixture->realize_calls, 1u);
      }
   }
} FC_LOG_AND_RETHROW();

/// Everything else the send comes back with is the job's to log as a failed crank: a role error,
/// a refusal of the wrong shape, no revert bytes, and a protocol error that never ran the call.
BOOST_AUTO_TEST_CASE(crank_outpost_propagates_every_other_failure) try {
   const std::vector<std::pair<std::string, fc::network::json_rpc::json_rpc_error>> failures{
      {"a signer without the yield_operator role",
       fc::network::json_rpc::json_rpc_error(
          contract_revert_rpc_code, "execution reverted",
          fc::variant{encode_address_revert(access_managed_unauthorized_selector, test_other_operator_address)})},
      {"WIRE_NoYield() with a stray argument",
       fc::network::json_rpc::json_rpc_error(
          contract_revert_rpc_code, "execution reverted",
          fc::variant{std::string(hex_prefix) + std::string(no_yield_selector) + abi_word(1)})},
      {"no revert bytes at all",
       fc::network::json_rpc::json_rpc_error(contract_revert_rpc_code, "execution reverted",
                                             fc::variant{std::string{}})},
      {"a protocol error",
       fc::network::json_rpc::json_rpc_error(json_rpc_parse_error_code, "parse error", fc::variant{})},
   };
   for (const auto& [description, failure] : failures) {
      BOOST_TEST_CONTEXT(description) {
         auto fixture = create_crank_fixture();
         fixture->handler_response = encode_address_word(test_syndication_pool_address);
         fixture->bind_stub_pool(test_syndication_pool_address);
         fixture->realize_failure = failure;

         BOOST_CHECK_THROW(
            fixture->outpost->crank_outpost(test_wire_epoch, fc::seconds(test_rpc_deadline_seconds)),
            fc::exception);
         BOOST_CHECK_EQUAL(fixture->realize_calls, 1u);
      }
   }
} FC_LOG_AND_RETHROW();

/// A spent deadline abandons the crank before it asks the outpost anything.
BOOST_AUTO_TEST_CASE(crank_outpost_abandons_on_an_expired_deadline) try {
   auto fixture = create_crank_fixture();
   fixture->handler_response = encode_address_word(test_syndication_pool_address);
   fixture->bind_stub_pool(test_syndication_pool_address);

   BOOST_CHECK_THROW(fixture->outpost->crank_outpost(test_wire_epoch, fc::microseconds(0)), fc::exception);

   BOOST_CHECK(fixture->handler_reads.empty());
   BOOST_CHECK_EQUAL(fixture->realize_calls, 0u);
} FC_LOG_AND_RETHROW();

/// An EVM client policy must bound `max_gas_limit` at EIP-7825's per-transaction
/// cap. `derive_buffered_gas_limit` applies a x1.2 buffer to the node's
/// estimate, so an estimate that itself fits the cap can still produce a
/// cap-invalid transaction — the policy is what rejects it, and a policy-free
/// client would sign it.
BOOST_AUTO_TEST_CASE(gas_limit_policy_bounds_the_buffered_limit_at_the_eip_7825_cap) try {
   const ethereum_transaction_policy policy{
      .client_id = std::string(latest_slot_test_entry_id),
      .chain_id = test_evm_chain_id,
      .max_priority_fee_per_gas = maximum_ethereum_transaction_policy_value(),
      .max_fee_per_gas = maximum_ethereum_transaction_policy_value(),
      .max_gas_limit = fc::uint256{sysio::EIP_7825_TX_GAS_CAP},
      .max_total_native_cost = maximum_ethereum_transaction_policy_value(),
   };

   BOOST_CHECK_EQUAL(derive_buffered_gas_limit(policy, fc::uint256{under_cap_gas_estimate}),
                     fc::uint256{under_cap_buffered_gas_limit});

   try {
      derive_buffered_gas_limit(policy, fc::uint256{over_cap_gas_estimate});
      BOOST_FAIL("expected the buffered gas limit to breach the EIP-7825 cap");
   } catch (const ethereum_transaction_policy_exception& rejection) {
      BOOST_CHECK(rejection.reason() ==
                  ethereum_transaction_policy_reason::gas_limit_cap_exceeded);
   }
} FC_LOG_AND_RETHROW();

// ---------------------------------------------------------------------------
//  Original tests
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(can_encode_tx_01) try {
   using namespace fc::crypto;

   auto              empty_msg_hash = fc::crypto::ethereum::hash_message(ethereum::to_uint8_span(""));
   std::stringstream ss;
   for (auto byte : std::span(empty_msg_hash.data(), empty_msg_hash.data_size())) {
      ss << std::hex << std::setfill('0') << std::setw(2)
         << static_cast<unsigned>(byte);
   }
   // auto empty_msg_hash_hex = fc::to_hex(reinterpret_cast<const char*>(empty_msg_hash.data()), empty_msg_hash.size());
   auto empty_msg_hash_hex = ss.str();
   BOOST_CHECK("c5d2460186f7233c927e7db2dcc703c0e500b653ca82273b7bfad8045d85a470" == empty_msg_hash_hex);

   auto actual_unsigned = rlp::encode_eip1559_unsigned_typed(test_tx_01);

   BOOST_CHECK(std::memcmp(actual_unsigned.data(), test_tx_01_unsigned_result.data(), 81) == 0);
   auto actual_unsigned_hex = rlp::to_hex(actual_unsigned, false);
   BOOST_CHECK_EQUAL(actual_unsigned_hex, test_tx_01_result);

   auto clean_app = gsl_lite::finally([]() {
      appbase::application::reset_app_singleton();
   });
   // Load fixture
   auto private_key_spec = to_private_key_spec("0xac0974bec39a17e36ba4a6b4d238ff944bacb478cbed5efcae784d7bf4f2ff80");

   auto  tester           = create_app();
   auto& sig_provider_mgr = tester->plugin();

   auto sig_provider =
      sig_provider_mgr.create_provider(
         "eth-01",
         chain_kind_ethereum,
         chain_key_type_ethereum,
         "0x8318535b54105d4a7aae60c08fc45f9687181b4fdfc625bd1a753fa7397fed753547f11ca8696646f2f3acb08e31016afac23e630c5d11f59f61fef57b0d2aa5",
         private_key_spec);

   // Provider should be retrievable
   // Sign raw unsigned TX bytes — eth_client_signer hashes with keccak256 internally
   fc::crypto::eth_client_signer eth_signer(*sig_provider);
   auto sig = eth_signer.sign(std::span<const uint8_t>(actual_unsigned));
   BOOST_CHECK(sig.contains<fc::em::signature_shim>());
   auto&      sig_shim          = sig.get<fc::em::signature_shim>();
   auto&      sig_data          = sig_shim.serialize();
   eip1559_tx test_tx_01_signed = test_tx_01;
   std::copy_n(sig_data.begin(), 32, test_tx_01_signed.r.begin());
   std::copy_n(sig_data.begin() + 32, 32, test_tx_01_signed.s.begin());
   test_tx_01_signed.v = sig_data[64] - 27; // recovery id
   BOOST_CHECK(rlp::to_hex(test_tx_01_signed.r, false) == test_tx_01_r);
   BOOST_CHECK(rlp::to_hex(test_tx_01_signed.s, false) == test_tx_01_s);
   BOOST_CHECK(test_tx_01_signed.v == test_tx_01_v);

} FC_LOG_AND_RETHROW();

// ---------------------------------------------------------------------------
//  Regression: signed EIP-1559 RLP must strip leading zero bytes from r/s
//
//  Captured from a live dev cluster run where the batch operator's signed
//  envelope transaction was rejected by anvil/reth with:
//      -32602 Failed to decode transaction
//      (alloy reported: "leading zero")
//
//  The captured raw tx had signature s = 0x00 9b bd d7 ... — its most
//  significant byte was 0x00. The EIP-1559 RLP encoder emitted r/s as
//  fixed-width 32-byte strings (0xa0 || 32 bytes), which is a non-minimal
//  integer encoding per Ethereum Yellow Paper / EIP-2718 and is rejected by
//  strict decoders.
//
//  This test reconstructs the exact failing tx (same chain_id, nonce, fees,
//  to, data payload, access_list, v, r, s) and asserts the encoder produces
//  the minimally-encoded canonical wire form anvil accepts.
// ---------------------------------------------------------------------------
BOOST_AUTO_TEST_CASE(eip1559_signed_rlp_strips_leading_zero_in_s) try {
   // Exact envelope tx data from the cluster log — the 612-byte calldata
   // emitted by the batch operator plugin calling epochIn(bytes).
   const std::string failing_tx_data_hex =
      "cfae31180000000000000000000000000000000000000000000000000000000000000020"
      "000000000000000000000000000000000000000000000000000000000000020d120c0a04"
      "080010001204080010002894df84cf06300b3800c202f1030a1e0a0c0a04080010001204"
      "08001000220608001000180028003894df84cf0612ce0308011288030893dc0310fe021a"
      "fe020a5e0a0b0a0962617463686f702e6112250802122102ba5734d8f7091719471e7f7e"
      "d6b9df170dc70cc661ca05e688601ad984f068b0122408031220d1add206fd583eb3f410"
      "272cfdab07822e6a90ca104457b89d1a86df858a3f2b180220030a5e0a0b0a0962617463"
      "686f702e62122508021221039d9031e97dd78ff8c15aa86939de9b1e791066a0224e331b"
      "c962a2099a7b1f0412240803122087c4b5c0029c4e1f3085f57aa814f7042f212de28f26"
      "ca4932e7c948a1347f37180220030a5e0a0b0a0962617463686f702e6312250802122102"
      "20b871f3ced029e14472ec4ebc3c0448164942b123aa6af91a3386c1c403e0eb12240803"
      "1220e05be92e22b4f0dc862c98f909317b59e60d1ab17860bc9d8d25745976b97f0f1802"
      "20030a5c0a090a0775777269742e6112250802122103bf6ee64a8d2fdc551ec8bb9ef862"
      "ef6b4bcb1805cdc520c3aa5866c0575fd3b512240803122051639799f4dfc297a0b08405"
      "6e6b69349cf0b6c6800a108afc74fc37d2e49fde18032000123f088fdc0310371a370802"
      "100b1a0f0a0d0801120962617463686f702e611a0f0a0d0801120962617463686f702e63"
      "1a0f0a0d0801120962617463686f702e6200000000000000000000000000000000000000";
   auto failing_tx_data = fc::from_hex(failing_tx_data_hex);
   BOOST_REQUIRE_EQUAL(failing_tx_data.size(), 612u);

   eip1559_tx failing_tx{
      .chain_id = 31337, // anvil default
      .nonce = 3,
      .max_priority_fee_per_gas = 1000000000,
      .max_fee_per_gas = 1000000016,
      .gas_limit = 0xac2e4,
      .to = to_address("f953b3a269d80e3eb0f2947630da976b896a8c5b"),
      .value = 0,
      .data = failing_tx_data,
      .access_list = {},
      .v = 1, // y_parity
   };
   // Signature s starting with a 0x00 byte — the case that triggered the bug.
   auto r_bytes = fc::from_hex("bfb585dea94d9c84f7d43779800f87c21eae3f5288a1234ce079c3d44bfe5d8f");
   auto s_bytes = fc::from_hex("009bbdd7843fc8c472bb43782c0d06979a532783a02fe3aa5e6e1477530521f0");
   BOOST_REQUIRE_EQUAL(r_bytes.size(), 32u);
   BOOST_REQUIRE_EQUAL(s_bytes.size(), 32u);
   BOOST_REQUIRE_EQUAL(static_cast<uint8_t>(s_bytes[0]), 0x00u);
   std::copy_n(r_bytes.begin(), 32, failing_tx.r.begin());
   std::copy_n(s_bytes.begin(), 32, failing_tx.s.begin());

   auto encoded = rlp::encode_eip1559_signed_typed(failing_tx);
   auto encoded_hex = rlp::to_hex(encoded, false);

   // The canonical/minimal wire form: outer list length 0x2d2 (not 0x2d3 that
   // the buggy fixed-width encoding produces); s encoded as 31-byte integer
   // (prefix 0x9f), leading 0x00 byte stripped.
   const std::string expected_fixed_hex =
      "02f902d2827a6903843b9aca00843b9aca10830ac2e4"
      "94f953b3a269d80e3eb0f2947630da976b896a8c5b"
      "80"
      "b90264" + failing_tx_data_hex +
      "c001"
      "a0bfb585dea94d9c84f7d43779800f87c21eae3f5288a1234ce079c3d44bfe5d8f"
      "9f9bbdd7843fc8c472bb43782c0d06979a532783a02fe3aa5e6e1477530521f0";

   BOOST_CHECK_EQUAL(encoded_hex, expected_fixed_hex);
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_SUITE_END()
