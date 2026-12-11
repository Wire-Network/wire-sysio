#include <sysio/outpost_ethereum_client_plugin/outpost_ethereum_client.hpp>

#include <algorithm>
#include <cctype>
#include <limits>
#include <mutex>
#include <optional>

#include <google/protobuf/io/coded_stream.h>
#include <google/protobuf/wire_format_lite.h>
#include <magic_enum/magic_enum.hpp>

#include <fc/crypto/keccak256.hpp>
#include <fc/crypto/sha256.hpp>
#include <fc/exception/exception.hpp>
#include <fc/io/json.hpp>
#include <fc/log/logger.hpp>
#include <fc/network/ethereum/ethereum_abi.hpp>
#include <fc/network/json_rpc/json_rpc_client.hpp>
#include <fc/string.hpp>
#include <fc/task/deadline.hpp>
#include <fc/task/retry.hpp>
#include <fc/time.hpp>

#include <sysio/chain/exceptions.hpp>
#include <sysio/opp/opp.hpp>
#include <sysio/opp/opp.pb.h>

namespace sysio {

namespace {

namespace eth = fc::network::ethereum;
namespace detail = outpost_ethereum_client_detail;

// ── Op labels used for deadline-exceeded error messages ──────────────────
constexpr std::string_view OP_DELIVER_OUTBOUND = "deliver_outbound_envelope";
constexpr std::string_view OP_READ_INBOUND     = "read_inbound_envelope";
constexpr std::string_view OP_FOLLOW_OUTPOST   = "follow_outpost";
constexpr std::string_view OP_PUBLISH_OUTBOUND = "publish_outbound";
constexpr std::string_view OP_READ_EMITTED_DIGEST = "read_emitted_envelope_digest";
constexpr std::string_view OP_READ_OUTBOUND_BACKLOG = "read_outbound_backlog";

constexpr std::string_view OP_REALIZE_YIELD    = "crank_outpost:realizeYield";

/// Retry label for the pinned progress read, see `PINNED_READ_RETRY`.
constexpr std::string_view OP_READ_PROGRESS    = "ethereum:read_progress";

/// Retry label for the wait on the signer's pending transactions, see `IN_FLIGHT_POLL_*`.
constexpr std::string_view OP_SETTLE_SUBMISSIONS = "ethereum:settle_submissions";

/// How the wait on pending transactions polls their hashes and the signer's
/// nonces. A block is ~12 s, so polling faster than a second only adds load.
constexpr fc::microseconds IN_FLIGHT_POLL_INITIAL_BACKOFF = fc::seconds(1);
constexpr fc::microseconds IN_FLIGHT_POLL_MAX_BACKOFF     = fc::seconds(4);

/// Nodes refuse a same-nonce replacement that raises either fee by less than
/// 10% (geth's default `txpool.pricebump`); a replacement raises each by more
/// than an eighth of what it was.
constexpr uint64_t REPLACEMENT_FEE_BUMP_DIVISOR = 8;

/// Execution APIs code for a call the node executed and that reverted, as distinct from a
/// protocol error such as a parse failure, where the node never ran the call at all. Not an
/// EIP-1474 code — that spec only defines the negative range; 3 is geth's convention, which
/// `ethereum/execution-apis` standardised.
constexpr int ethereum_execution_reverted_code = 3;

/// Solidity signatures of the `OPPInbound.epochIn` refusals the relay tells apart
/// (wire-ethereum `OPPErrors.sol`). Hashed rather than written out as selectors so a reader
/// can check them against the ABI directly; `epoch_in_revert_selectors_are_pinned` holds
/// each to the four bytes the contract actually emits. `OPP_HandlerGasExhausted` carries the
/// attestation type as the `uint16` the enum's ABI encoding is.
constexpr auto dispatch_underfunded_signature         = "OPP_DispatchUnderfunded(uint256,uint256)";
constexpr auto finalize_underfunded_signature         = "OPP_FinalizeUnderfunded(uint256,uint256)";
constexpr auto handler_gas_exhausted_signature        = "OPP_HandlerGasExhausted(address,uint16,uint256)";
constexpr auto non_sequential_epoch_signature         = "OPP_NonSequentialEpoch(uint32,uint32)";
constexpr auto operator_already_delivered_signature   = "OPP_OperatorAlreadyDelivered(uint32,address)";
constexpr auto not_active_operator_signature          = "OPP_NotActiveOperator(address)";
constexpr auto digest_mismatch_signature              = "OPP_DigestMismatch(bytes32,bytes32)";
constexpr auto outbound_epoch_not_published_signature = "OPP_OutboundEpochNotPublished(uint32)";

/// Solidity signatures of the `OPPInbound` events a delivery's receipt carries, hashed to
/// the topic the node reports; `delivery_event_topics_are_pinned` holds each to the bytes.
constexpr auto epoch_delivery_event_signature            = "EpochDelivery(uint32,address,bytes32)";
constexpr auto epoch_consensus_event_signature           = "EpochConsensus(uint32,bytes32,uint32)";
constexpr auto epoch_dispatch_progressed_event_signature = "EpochDispatchProgressed(uint32,uint16)";
constexpr auto epoch_complete_event_signature            = "EpochComplete(uint32)";

/// Solidity signatures of the `OPP` outbound events the relay reads out of a receipt, hashed the same way;
/// `delivery_publishes_the_envelope_its_call_finalized` holds each to the bytes, its receipt carrying the topics
/// written out.
constexpr auto outbound_message_event_signature         = "OutboundMessage(uint64,bytes32,bytes)";
constexpr auto outbound_epoch_finalized_event_signature = "OutboundEpochFinalized(uint32,uint64,uint64,bytes32,uint64)";

/// The three refusals `SyndicationPool.realizeYield()` raises for its own reasons
/// (Wire-Network/wire-ethereum#207), hashed the same way;
/// `realize_yield_refusal_selectors_are_pinned` holds each to the bytes the contract emits.
constexpr auto no_yield_signature             = "WIRE_NoYield()";
constexpr auto yield_below_deadband_signature = "WIRE_YieldBelowDeadband(uint64,uint64)";
constexpr auto pool_underbacked_signature     = "WIRE_PoolUnderbacked(uint64,uint64)";
/// OpenZeppelin `Pausable`'s refusal, raised by `realizeYield()`'s `whenNotPaused` while the
/// pool's panic role has frozen it (wire-ethereum `SyndicationPool.sol`).
constexpr auto enforced_pause_signature       = "EnforcedPause()";

/// `ATTESTATION_BLACKHOLE` in wire-ethereum's `OPPCommon.sol`: the handler governance
/// registers to drop an attestation type on purpose. A compiled-in mirror of the contract
/// constant, never configured.
constexpr auto attestation_blackhole_address = "0x000000000000000000000000000000000000dead";

/// ABI entry names and decoded-output field keys of the outpost contracts this
/// client drives. Grouped per contract so a Solidity rename is one edit here
/// rather than a scatter of string literals. The OPPInbound entry names live
/// with the wrapper (`opp_inbound_abi_name`); only its decoded field keys are
/// here.
namespace opp_abi {
namespace field {
/// `outboundEnvelopes(uint32)` record fields.
constexpr auto record_epoch_index = "epochIndex";
constexpr auto record_checksum    = "checksum";
/// `getFinalizedOutbound(uint32)` record fields.
constexpr auto end_hash            = "endHash";
constexpr auto message_end         = "messageEnd";
constexpr auto timestamp_ms        = "timestampMs";
constexpr auto first_message_block = "firstMessageBlock";
constexpr auto published_block     = "publishedBlock";
/// `publishedOutboundCursor()` fields.
constexpr auto chain_hash          = "chainHash";
/// `pendingOutbound()` outputs.
constexpr auto latest_finalized_outbound_epoch = "latestFinalizedOutboundEpoch_";
constexpr auto pending_message_count           = "pendingMessageCount_";
constexpr auto oldest_pending_timestamp_ms     = "oldestPendingTimestampMs";
constexpr auto oldest_pending_block            = "oldestPendingBlock";
/// `OutboundEpochFinalized` fields past its indexed epoch.
constexpr auto first_message       = "firstMessage";
/// The encoded message an `OutboundMessage` event carries.
constexpr auto message             = "message";
/// The envelope an `OPPEnvelope` event carries.
constexpr auto data                = "data";
}
} // namespace opp_abi

namespace syndication_pool_abi {
constexpr auto tx_realize_yield = "realizeYield";
} // namespace syndication_pool_abi

namespace opp_inbound_abi {
namespace field {
constexpr auto tipped                  = "tipped";
constexpr auto dispatched              = "dispatched";
constexpr auto complete                = "complete";
constexpr auto finalized               = "finalized";
constexpr auto next_epoch              = "nextEpoch";
constexpr auto agreeing                = "agreeing";
constexpr auto group_size              = "groupSize";
/// `authorizedGroupIndexFor(uint32)` outputs.
constexpr auto group_index             = "groupIndex";
constexpr auto group_mapped            = "ok";
/// `batchOpGroups(uint256,uint256)` seat field.
constexpr auto seat_operator           = "operator";
}
} // namespace opp_inbound_abi

/// `eth_getTransactionReceipt` log entry field names.
namespace receipt_log_field {
constexpr auto address = "address";
constexpr auto topics  = "topics";
constexpr auto data    = "data";
} // namespace receipt_log_field

/// `eth_getTransactionReceipt` result fields and values the in-flight settle reads.
namespace receipt_field {
constexpr auto status = "status";
/// The status of a transaction the EVM executed and reverted.
constexpr auto status_reverted = "0x0";
} // namespace receipt_field

/// Whether a receipt records a reverted transaction.
bool receipt_reverted(const fc::variant& receipt) {
   if (!receipt.is_object()) return false;
   const auto& object = receipt.get_object();
   return object.contains(receipt_field::status) && object[receipt_field::status].is_string() &&
          object[receipt_field::status].as_string() == receipt_field::status_reverted;
}

/// `fee` raised by more than an eighth, or `std::nullopt` where that leaves uint256.
std::optional<fc::uint256> bumped_fee(const fc::uint256& fee) {
   const fc::uint256 raise{fee / REPLACEMENT_FEE_BUMP_DIVISOR + 1};
   if (fee > fc::uint256{eth::maximum_ethereum_transaction_policy_value() - raise}) return std::nullopt;
   return fc::uint256{fee + raise};
}

/// The larger of two fees.
fc::uint256 larger_fee(const fc::uint256& lhs, const fc::uint256& rhs) { return lhs > rhs ? lhs : rhs; }

/// `fees` with the fee cap raised to the tip where it was below (EIP-1559 refuses a fee cap below the tip),
/// or `std::nullopt` when the result is past `caps`.
std::optional<ethereum_transaction_fees> within_caps(ethereum_transaction_fees fees, const detail::fee_caps& caps) {
   fees.max_fee_per_gas = larger_fee(fees.max_fee_per_gas, fees.max_priority_fee_per_gas);
   if (fees.max_priority_fee_per_gas > caps.max_priority_fee_per_gas || fees.max_fee_per_gas > caps.max_fee_per_gas) {
      return std::nullopt;
   }
   return fees;
}

/// What `wanted` asks for, lowered to `caps` where it goes past them but never below `required`, the least the
/// signing must pay (a replacement's bump, or what was signed before). `std::nullopt` when `required` itself
/// does not fit `caps`.
std::optional<ethereum_transaction_fees> priced_within(const ethereum_transaction_fees& required,
                                                        const ethereum_transaction_fees& wanted,
                                                        const detail::fee_caps&          caps) {
   const auto priced = [](const fc::uint256& least, const fc::uint256& want, const fc::uint256& cap) {
      const fc::uint256 fee = larger_fee(least, want);
      return fee < cap ? fee : cap;
   };
   const ethereum_transaction_fees fees{
      .max_priority_fee_per_gas = priced(required.max_priority_fee_per_gas, wanted.max_priority_fee_per_gas,
                                         caps.max_priority_fee_per_gas),
      .max_fee_per_gas = priced(required.max_fee_per_gas, wanted.max_fee_per_gas, caps.max_fee_per_gas),
   };
   if (fees.max_priority_fee_per_gas < required.max_priority_fee_per_gas ||
       fees.max_fee_per_gas < required.max_fee_per_gas) {
      return std::nullopt;
   }
   return within_caps(fees, caps);
}

/// Gas a zero-value transfer to an account without code uses, all a cancel needs.
constexpr uint64_t PLAIN_TRANSFER_GAS = 21'000;

/// Most `epochIn` calls one tick sends for one epoch before handing the rest
/// to the next tick. A bound, not a budget: a full-cap envelope spills a
/// handful of times at most, and a cursor still advancing past this many is
/// worth a log line and a fresh tick rather than an unbounded loop inside one.
constexpr uint32_t MAX_CONTINUATIONS_PER_TICK = 32;

/// Most times one tick re-reads the outpost after the node refused a call for
/// a reason that says the state moved under the read (`OPP_NonSequentialEpoch`
/// and its siblings). A refusal that survives this many fresh reads is not a
/// race, and the tick reports it instead of reading again.
constexpr uint32_t MAX_STALE_REFUSALS_PER_TICK = 2;

/// How the pinned progress read retries a backend that does not know the
/// block yet (a load-balanced endpoint behind the one that confirmed the
/// transaction). Allow thirty seconds for backend lag; the enclosing delivery
/// deadline can shorten this budget when earlier work has consumed the tick.
constexpr fc::task::retry_options PINNED_READ_RETRY{
   .initial_backoff = fc::milliseconds(250),
   .max_backoff     = fc::seconds(1),
   .total_timeout   = fc::seconds(30),
};

/// EIP-1474's "Resource not found": what reth and nethermind answer a read at a
/// block they do not have.
constexpr int rpc_resource_not_found_code = -32001;

/// Message fragments, matched case-insensitively, by which geth, erigon and besu
/// (all on the generic `-32000`) say a pinned block is not served: the header is
/// unknown, or its state has been pruned.
constexpr std::string_view block_unavailable_fragments[] = {
   "header not found", "block not found", "unknown block", "missing trie node",
   "state not available", "state unavailable", "historical state", "pruned",
};

constexpr size_t EVM_ABI_WORD_BYTES            = 32;
constexpr size_t EVM_ADDRESS_BYTES             = 20;
constexpr size_t EVM_SELECTOR_BYTES            = 4;
constexpr size_t HEX_PREFIX_CHARS              = 2;
constexpr size_t HEX_CHARS_PER_BYTE            = 2;
constexpr size_t EVM_ABI_WORD_HEX_CHARS        = EVM_ABI_WORD_BYTES * HEX_CHARS_PER_BYTE;
constexpr size_t EVM_SELECTOR_HEX_CHARS        = EVM_SELECTOR_BYTES * HEX_CHARS_PER_BYTE;
/// Hex digits a `uint64` occupies at the low end of a word; a word with a
/// non-zero digit above them does not fit a `uint64`.
constexpr size_t UINT64_HEX_CHARS              = sizeof(uint64_t) * HEX_CHARS_PER_BYTE;
constexpr int    HEX_RADIX                     = 16;
/// Words `getFinalizedOutbound(uint32)` returns: `(bytes32 endHash, uint64 messageEnd, uint64 timestampMs,
/// uint64 firstMessageBlock, uint64 publishedBlock)`, all static.
constexpr size_t FINALIZED_OUTBOUND_WORDS = 5;
/// Words `publishedOutboundCursor()` returns: `(bytes32 chainHash, uint64 messageEnd)`.
constexpr size_t OUTBOUND_CURSOR_WORDS    = 2;
/// Words `getOutboundCut(uint64)` returns: `(bytes32 endHash, uint64 messageEnd, uint64 firstMessageBlock)`.
constexpr size_t OUTBOUND_CUT_WORDS       = 3;
/// Words `pendingOutbound()` returns: `(uint32 latestFinalizedOutboundEpoch_, uint256 pendingMessageCount_,
/// uint64 oldestPendingTimestampMs, uint64 oldestPendingBlock)`, all static.
constexpr size_t PENDING_OUTBOUND_WORDS   = 4;
/// Words `outboundEnvelopes(uint32)` returns: `(uint32 epochIndex, uint64 emittedAt, bytes32 checksum)`.
constexpr size_t OUTBOUND_ENVELOPE_RECORD_WORDS = 3;

/// The most blocks one `eth_getLogs` of the outbound messages spans. Hosted RPCs cap the range of one log query
/// (commonly at a few thousand blocks); reading in ranges this size keeps a catch-up over a long idle stretch, or
/// after a restart, inside every such cap.
constexpr uint64_t MAX_LOG_SCAN_BLOCKS = 1'000;

/// Topic index of the first indexed argument in a receipt log (`topics[0]` is
/// the event signature).
constexpr size_t FIRST_INDEXED_TOPIC = 1;
constexpr size_t SECOND_INDEXED_TOPIC = 2;

/// Drop a leading `0x` / `0X` if present. Hex is not self-delimiting, so every
/// comparison below works on the prefix-free form.
std::string_view strip_hex_prefix(std::string_view value) {
   if (value.size() >= HEX_PREFIX_CHARS && value[0] == '0' &&
       (value[1] == 'x' || value[1] == 'X')) {
      value.remove_prefix(HEX_PREFIX_CHARS);
   }
   return value;
}

/// Equal-length hex comparison, insensitive to case (EIP-55 checksum casing).
bool same_hex(std::string_view lhs, std::string_view rhs) {
   return lhs.size() == rhs.size() && std::ranges::equal(lhs, rhs, [](char a, char b) {
      return std::tolower(static_cast<unsigned char>(a)) ==
             std::tolower(static_cast<unsigned char>(b));
   });
}

/// Interpret one decoded ABI output word as an unsigned integer.
///
/// The libfc ABI decoder normalises every numeric output to a decimal string;
/// the integral fallback keeps this working if a future decoder emits raw
/// numbers. Returns `std::nullopt` when the variant is neither, so callers can
/// log the offending field and fail closed instead of silently reading 0.
std::optional<uint64_t> abi_uint_output(const fc::variant& value) {
   if (value.is_string()) {
      try {
         return std::stoull(value.as_string());
      } catch (const std::exception&) {
         return std::nullopt;
      }
   }
   if (value.is_uint64() || value.is_int64()) {
      return value.as_uint64();
   }
   return std::nullopt;
}

/// The unsigned integer output `key` of a view's decoded result `object`, asserted present and numeric so a malformed
/// read fails closed instead of reading 0.
uint64_t uint_output(const fc::variant_object& object, std::string_view key, std::string_view client_label,
                     std::string_view view) {
   const fc::variant_object::iterator field = object.find(std::string{key});
   FC_ASSERT(field != object.end(), "outpost_ethereum_client[{}]: {} result missing '{}'", client_label, view, key);
   const std::optional<uint64_t> value = abi_uint_output(field->value());
   FC_ASSERT(value.has_value(), "outpost_ethereum_client[{}]: {} '{}' was not a uint64 output", client_label, view,
             key);
   return *value;
}

/// The boolean output `key` of a view's decoded result `object`, asserted present and boolean: the decoder hands a
/// Solidity `bool` back as a native bool, and anything else is a malformed read.
bool bool_output(const fc::variant_object& object, std::string_view key, std::string_view client_label,
                 std::string_view view) {
   const fc::variant_object::iterator field = object.find(std::string{key});
   FC_ASSERT(field != object.end(), "outpost_ethereum_client[{}]: {} result missing '{}'", client_label, view, key);
   FC_ASSERT(field->value().is_bool(), "outpost_ethereum_client[{}]: {} '{}' was not a boolean output", client_label,
             view, key);
   return field->value().as_bool();
}

/// The keccak256 of a Solidity signature as prefix-free lower-case hex: the
/// event topic, or (its first four bytes) the function / error selector.
std::string signature_hash_hex(const char* signature) {
   return fc::crypto::keccak256::hash(std::string(signature)).str();
}

/// The four-byte selector of a Solidity function or error `signature`, as hex.
std::string selector_hex(const char* signature) {
   return signature_hash_hex(signature).substr(0, EVM_SELECTOR_HEX_CHARS);
}

/// True when `abis` declares a function named `name`.
bool has_function_abi(const std::vector<eth::abi::contract>& abis, std::string_view name) {
   return std::ranges::any_of(abis, [&](const eth::abi::contract& contract) {
      return contract.type == eth::abi::invoke_target_type::function && contract.name == name;
   });
}

/// Hex normalised for comparison: lower-case with no `0x` prefix.
std::string normalized_hex(std::string_view value) {
   std::string hex{strip_hex_prefix(value)};
   std::ranges::transform(hex, hex.begin(), [](unsigned char c) { return std::tolower(c); });
   return hex;
}

/// A 32-byte word as the decoder renders it, normalised as by `normalized_hex`.
/// Empty when the value is not a string.
std::string normalized_word(const fc::variant& value) {
   if (!value.is_string()) return {};
   return normalized_hex(value.as_string());
}

/// Whether a normalised word is the zero word (or empty — nothing recorded).
bool is_zero_word(std::string_view word) {
   return std::ranges::all_of(word, [](char c) { return c == '0'; });
}

/// Whether `word` is exactly one ABI word of hex digits.
bool is_hex_word(std::string_view word) {
   return word.size() == EVM_ABI_WORD_HEX_CHARS && fc::all_hex_digits(word);
}

/// The unsigned integer one normalised ABI word holds, or `std::nullopt` when
/// the word is malformed or does not fit a `uint64`.
std::optional<uint64_t> word_to_uint(std::string_view word) {
   if (!is_hex_word(word)) return std::nullopt;
   const auto high = word.substr(0, EVM_ABI_WORD_HEX_CHARS - UINT64_HEX_CHARS);
   if (!is_zero_word(high)) return std::nullopt;
   try {
      return std::stoull(std::string(word.substr(high.size())), nullptr, HEX_RADIX);
   } catch (const std::exception&) {
      return std::nullopt;
   }
}

/// The `n`-th ABI word of a receipt log's normalised `data`, or `std::nullopt`
/// when the data is shorter than that.
std::optional<std::string_view> data_word(std::string_view data, size_t n) {
   const size_t offset = n * EVM_ABI_WORD_HEX_CHARS;
   if (data.size() < offset + EVM_ABI_WORD_HEX_CHARS) return std::nullopt;
   return data.substr(offset, EVM_ABI_WORD_HEX_CHARS);
}

/// The raw `eth_call` hex of one OPPInbound view, asserted to be a string.
std::string view_hex(const fc::variant& raw, std::string_view client_label, const char* view) {
   FC_ASSERT(raw.is_string(), "outpost_ethereum_client[{}]: {} returned a non-string variant", client_label, view);
   return raw.as_string();
}

/// One OPPInbound view's raw result decoded against its ABI entry into its named outputs, or an assertion.
fc::variant_object decoded_inbound_view(opp_inbound_contract_client& inbound, const fc::variant& raw, const char* view,
                                        std::string_view client_label) {
   const fc::variant decoded = eth::contract_decode_data(inbound.get_abi(view), view_hex(raw, client_label, view));
   FC_ASSERT(decoded.is_object(), "outpost_ethereum_client[{}]: {} result was not a variant object", client_label,
             view);
   return decoded.get_object();
}

/// `OPPInbound.nextEpochIndex()` at `block`.
uint32_t read_next_epoch_index(opp_inbound_contract_client& inbound, const eth::block_number_or_tag_t& block,
                               std::string_view client_label) {
   const auto raw = view_hex(inbound.next_epoch_index(block), client_label, opp_inbound_abi_name::next_epoch_index);
   // A single-output view decodes to the bare value.
   const auto value =
      abi_uint_output(eth::contract_decode_data(inbound.get_abi(opp_inbound_abi_name::next_epoch_index), raw));
   FC_ASSERT(value.has_value(), "outpost_ethereum_client[{}]: nextEpochIndex was not a parsable numeric output",
             client_label);
   return static_cast<uint32_t>(*value);
}

/// `OPPInbound.dispatchSpill(epoch_index)` at `block`, decoded.
///
/// Fails closed on every field: an unparsable one must not be silently read
/// as "not tipped", which would send a fresh delivery into an epoch that has
/// already settled and be refused as a non-deliverer.
detail::dispatch_spill read_dispatch_spill(opp_inbound_contract_client& inbound, uint32_t epoch_index,
                                           const eth::block_number_or_tag_t& block, std::string_view client_label) {
   // `ethereum_contract_call_fn` binds its arguments as non-const lvalue
   // references, so the epoch needs a named local.
   uint32_t                 epoch_arg = epoch_index;
   const fc::variant_object object    = decoded_inbound_view(inbound, inbound.dispatch_spill(block, epoch_arg),
                                                             opp_inbound_abi_name::dispatch_spill, client_label);
   dlog("outpost_ethereum_client[{}]: dispatchSpill({}) decoded={}", client_label, epoch_index,
        fc::json::to_string(object, fc::json::yield_function_t{}));
   const auto read_bool = [&](const char* key) {
      return bool_output(object, key, client_label, opp_inbound_abi_name::dispatch_spill);
   };

   detail::dispatch_spill spill;
   spill.tipped     = read_bool(opp_inbound_abi::field::tipped);
   spill.dispatched = static_cast<uint16_t>(
      uint_output(object, opp_inbound_abi::field::dispatched, client_label, opp_inbound_abi_name::dispatch_spill));
   spill.complete   = read_bool(opp_inbound_abi::field::complete);
   spill.finalized  = read_bool(opp_inbound_abi::field::finalized);
   return spill;
}

/// `OPPInbound.epochDeliveries(epoch_index, operator)` at `block`, normalised.
std::string read_own_digest(opp_inbound_contract_client& inbound, uint32_t epoch_index,
                            const std::string& operator_address, const eth::block_number_or_tag_t& block,
                            std::string_view client_label) {
   uint32_t    epoch_arg    = epoch_index;
   std::string operator_arg = operator_address;
   const auto  raw = view_hex(inbound.epoch_deliveries(block, epoch_arg, operator_arg), client_label,
                              opp_inbound_abi_name::epoch_deliveries);
   return normalized_word(eth::contract_decode_data(inbound.get_abi(opp_inbound_abi_name::epoch_deliveries), raw));
}

/// `OPPInbound.pendingEpochHash()` at `block`, normalised.
std::string read_settled_digest(opp_inbound_contract_client& inbound, const eth::block_number_or_tag_t& block,
                                std::string_view client_label) {
   const auto raw = view_hex(inbound.pending_epoch_hash(block), client_label, opp_inbound_abi_name::pending_epoch_hash);
   return normalized_word(eth::contract_decode_data(inbound.get_abi(opp_inbound_abi_name::pending_epoch_hash), raw));
}

/// The block parameter for a read pinned to `block`.
eth::block_number_or_tag_t pinned(const fc::uint256& block) {
   return eth::format_rpc_quantity(block);
}

/// `json_rpc_error::data` as the revert hex it carries, or empty when the
/// node attached none.
std::string revert_hex(const fc::network::json_rpc::json_rpc_error& refusal) {
   return refusal.data.is_string() ? refusal.data.as_string() : std::string{};
}

/// A journaled transaction as the logs name it.
std::string describe_submission(const ethereum_submission& submission) {
   switch (submission.purpose) {
   case submission_purpose::cancel:
      return "the cancel at nonce " + submission.transaction.nonce.str();
   case submission_purpose::publish:
      return "the publication of outbound epoch=" + std::to_string(submission.epoch_index) + " at nonce " +
             submission.transaction.nonce.str();
   case submission_purpose::epoch_in:
      break;
   }
   return "the epochIn for epoch=" + std::to_string(submission.epoch_index) + " at nonce " +
          submission.transaction.nonce.str();
}

/// Record `attempt` on `submission` unless its hash already is: signing the
/// same transaction at the same fees gives the same bytes.
/// Every signing of `submission` that may have reached a node: its own, then those of a transaction it replaced.
std::vector<submission_attempt> every_signing(const ethereum_submission& submission) {
   std::vector<submission_attempt> signings = submission.attempts;
   signings.insert(signings.end(), submission.replaced_attempts.begin(), submission.replaced_attempts.end());
   return signings;
}

void record_attempt(ethereum_submission& submission, submission_attempt attempt) {
   const auto recorded = std::ranges::any_of(submission.attempts, [&](const submission_attempt& existing) {
      return same_hex(existing.tx_hash, attempt.tx_hash);
   });
   if (!recorded) submission.attempts.push_back(std::move(attempt));
}

/// Add `submission` to `submissions`, keeping them ascending by nonce.
void journal_submission(std::vector<ethereum_submission>& submissions, ethereum_submission submission) {
   const auto position = std::ranges::upper_bound(submissions, submission.transaction.nonce, std::less{},
                                                  [](const ethereum_submission& s) { return s.transaction.nonce; });
   submissions.insert(position, std::move(submission));
}

} // namespace

namespace outpost_ethereum_client_detail {

bool same_evm_address(std::string_view lhs, std::string_view rhs) {
   const auto left = strip_hex_prefix(lhs);
   if (left.empty()) return false;
   return same_hex(left, strip_hex_prefix(rhs));
}

delivery_settlement classify_settlement(std::string_view own_digest, std::string_view settled_digest,
                                        bool tipped) {
   FC_ASSERT(is_hex_word(own_digest), "epochDeliveries did not return one 32-byte word: '{}'", own_digest);
   FC_ASSERT(is_hex_word(settled_digest), "pendingEpochHash did not return one 32-byte word: '{}'", settled_digest);
   if (is_zero_word(own_digest)) return delivery_settlement::never_delivered;
   // Until the tip, `pendingEpochHash` is an earlier epoch's digest (or the
   // zero word on a fresh outpost): nothing to compare this epoch's record to.
   if (!tipped) return delivery_settlement::recorded;
   return same_hex(own_digest, settled_digest) ? delivery_settlement::settled : delivery_settlement::divergent;
}

delivery_action decide_delivery(uint32_t              next_epoch_index,
                                uint32_t              epoch_index,
                                const dispatch_spill& spill,
                                delivery_settlement   settlement) {
   // The outpost is past this epoch, or has closed it: every transaction
   // would be a paid late no-op. `finalized` is checked as well as the epoch
   // cursor because the two are written in one call and reads that race a
   // just-mined block may see one before the other.
   if (next_epoch_index > epoch_index || spill.finalized) {
      return delivery_action::already_finalized;
   }
   // The outpost has not reached this epoch: `epochIn` refuses it as
   // non-sequential until the earlier one finalizes.
   if (next_epoch_index < epoch_index) {
      return delivery_action::outpost_behind;
   }
   // Tipped but unfinished. The contract admits a continuation from any
   // caller holding the agreed bytes, so this relay's record does not matter:
   // the continuation checks the bytes it holds against the settled digest.
   if (spill.tipped) return delivery_action::continue_dispatch;
   if (settlement == delivery_settlement::never_delivered) return delivery_action::deliver;
   // Recorded and untipped: the rest of the group has yet to deliver. The
   // outpost tips on the delivery that completes a strict majority, so only a
   // peer's delivery can settle it.
   return delivery_action::await_peers;
}

bool advanced(const delivery_progress& before, const delivery_progress& after) {
   if (after.next_epoch_index > before.next_epoch_index) return true;
   if (after.spill.finalized && !before.spill.finalized) return true;
   if (after.spill.complete && !before.spill.complete) return true;
   if (after.spill.tipped && !before.spill.tipped) return true;
   if (after.spill.dispatched > before.spill.dispatched) return true;
   return is_zero_word(before.own_digest) && !is_zero_word(after.own_digest);
}

std::optional<epoch_in_revert> classify_epoch_in_revert(int rpc_code, std::string_view revert_data) {
   if (rpc_code != ethereum_execution_reverted_code) return std::nullopt;
   const auto data = strip_hex_prefix(revert_data);
   if (data.size() < EVM_SELECTOR_HEX_CHARS) return std::nullopt;
   const auto selector       = data.substr(0, EVM_SELECTOR_HEX_CHARS);
   const auto argument_chars = data.size() - EVM_SELECTOR_HEX_CHARS;
   // Exact shape: an error with other arguments hashes differently, and a
   // payload that does not fit the error is not that error.
   const auto is = [&](const char* signature, size_t words) {
      return argument_chars == words * EVM_ABI_WORD_HEX_CHARS && same_hex(selector, selector_hex(signature));
   };
   if (is(dispatch_underfunded_signature, 2)) return epoch_in_revert::dispatch_underfunded;
   if (is(finalize_underfunded_signature, 2)) return epoch_in_revert::finalize_underfunded;
   if (is(handler_gas_exhausted_signature, 3)) return epoch_in_revert::handler_gas_exhausted;
   if (is(non_sequential_epoch_signature, 2)) return epoch_in_revert::non_sequential_epoch;
   if (is(operator_already_delivered_signature, 2)) return epoch_in_revert::operator_already_delivered;
   if (is(not_active_operator_signature, 1)) return epoch_in_revert::not_active_operator;
   if (is(digest_mismatch_signature, 2)) return epoch_in_revert::digest_mismatch;
   if (is(outbound_epoch_not_published_signature, 1)) return epoch_in_revert::outbound_epoch_not_published;
   return std::nullopt;
}

bool is_block_unavailable_refusal(int rpc_code, std::string_view message) {
   if (rpc_code == rpc_resource_not_found_code) return true;
   const auto lowered = fc::to_lower(std::string(message));
   return std::ranges::any_of(block_unavailable_fragments,
                              [&](std::string_view fragment) { return lowered.find(fragment) != std::string::npos; });
}

delivery_receipt_summary summarize_delivery_receipt(const fc::variants& logs, std::string_view inbound_address,
                                                    uint32_t epoch_index, std::string_view operator_address) {
   const auto delivery_topic   = signature_hash_hex(epoch_delivery_event_signature);
   const auto consensus_topic  = signature_hash_hex(epoch_consensus_event_signature);
   const auto progressed_topic = signature_hash_hex(epoch_dispatch_progressed_event_signature);
   const auto complete_topic   = signature_hash_hex(epoch_complete_event_signature);

   delivery_receipt_summary summary;
   for (const auto& entry : logs) {
      if (!entry.is_object()) continue;
      const auto& log = entry.get_object();
      if (!log.contains(receipt_log_field::address) || !log[receipt_log_field::address].is_string()) continue;
      if (!same_evm_address(log[receipt_log_field::address].as_string(), inbound_address)) continue;
      if (!log.contains(receipt_log_field::topics) || !log[receipt_log_field::topics].is_array()) continue;
      const auto& topics = log[receipt_log_field::topics].get_array();
      if (topics.empty() || !topics.front().is_string()) continue;
      const auto topic = normalized_word(topics.front());
      const auto data  = log.contains(receipt_log_field::data) ? normalized_word(log[receipt_log_field::data])
                                                               : std::string{};
      // The epoch of an event that indexes it; `EpochComplete` carries its
      // epoch in the data instead.
      const auto indexed_epoch = [&]() -> std::optional<uint64_t> {
         if (topics.size() <= FIRST_INDEXED_TOPIC) return std::nullopt;
         return word_to_uint(normalized_word(topics[FIRST_INDEXED_TOPIC]));
      };

      if (same_hex(topic, delivery_topic)) {
         if (topics.size() <= SECOND_INDEXED_TOPIC) continue;
         const auto operator_word = address_from_word(normalized_word(topics[SECOND_INDEXED_TOPIC]));
         if (indexed_epoch() == epoch_index && operator_word && same_evm_address(*operator_word, operator_address)) {
            summary.recorded = true;
         }
      } else if (same_hex(topic, consensus_topic)) {
         if (indexed_epoch() == epoch_index) summary.tipped = true;
      } else if (same_hex(topic, progressed_topic)) {
         const auto dispatched = data_word(data, 0).and_then(word_to_uint);
         if (indexed_epoch() == epoch_index && dispatched && *dispatched <= std::numeric_limits<uint16_t>::max()) {
            summary.dispatched = static_cast<uint16_t>(*dispatched);
         }
      } else if (same_hex(topic, complete_topic)) {
         if (data_word(data, 0).and_then(word_to_uint) == epoch_index) summary.finalized = true;
      }
   }
   return summary;
}

std::string envelope_digest_word(const std::vector<char>& envelope_bytes) {
   const std::span<const uint8_t> bytes{reinterpret_cast<const uint8_t*>(envelope_bytes.data()),
                                        envelope_bytes.size()};
   return normalized_hex(fc::crypto::keccak256::hash(bytes).str());
}

std::string outbound_chain_hash(std::string_view start, const std::vector<std::vector<char>>& messages) {
   std::string head = normalized_hex(start);
   FC_ASSERT(is_hex_word(head), "outbound chain start is not one 32-byte word: '{}'", start);
   for (const auto& message : messages) {
      // h_n = keccak256(h_{n-1} || keccak256(message_n)), as `OPP._chainOutbound` folds it.
      const auto preimage = fc::crypto::ethereum::hex_to_bytes(head + envelope_digest_word(message));
      head = normalized_hex(fc::crypto::keccak256::hash(std::span<const uint8_t>{preimage}).str());
   }
   return head;
}

void outbound_message_cache::reset(outbound_chain_point start) {
   _start = std::move(start);
   _messages.clear();
   _started = true;
   ++_generation;
}

void outbound_message_cache::clear() {
   _start = {};
   _messages.clear();
   _started = false;
   ++_generation;
}

follow_result outbound_message_cache::follow(outbound_message message) {
   if (!_started) return follow_result::discontinuous;
   if (message.index < _start.message_end) return follow_result::behind;
   if (message.index < end()) {
      const auto& held = _messages[message.index - _start.message_end];
      return held.message == message.message && held.chain_hash == message.chain_hash
                ? follow_result::duplicate
                : follow_result::discontinuous;
   }
   if (message.index > end()) return follow_result::discontinuous;
   const auto& previous = _messages.empty() ? _start.chain_hash : _messages.back().chain_hash;
   if (outbound_chain_hash(previous, std::vector<std::vector<char>>{message.message}) != message.chain_hash) {
      return follow_result::discontinuous;
   }
   _messages.push_back(std::move(message));
   return follow_result::appended;
}

std::optional<std::vector<std::vector<char>>> outbound_message_cache::between(const outbound_chain_point& start,
                                                                              const outbound_chain_point& end) const {
   if (!_started || start.message_end < _start.message_end || end.message_end < start.message_end ||
       end.message_end > this->end()) {
      return std::nullopt;
   }
   const uint64_t first = start.message_end - _start.message_end;
   const uint64_t last  = end.message_end - _start.message_end;
   const auto&    before = first == 0 ? _start.chain_hash : _messages[first - 1].chain_hash;
   if (before != start.chain_hash) return std::nullopt;
   const auto& after = last == 0 ? _start.chain_hash : _messages[last - 1].chain_hash;
   if (after != end.chain_hash) return std::nullopt;
   std::vector<std::vector<char>> messages;
   messages.reserve(last - first);
   for (uint64_t i = first; i < last; ++i) messages.push_back(_messages[i].message);
   return messages;
}

void outbound_message_cache::forget_before(uint64_t index) {
   if (!_started || index <= _start.message_end || index > end()) return;
   const uint64_t drop = index - _start.message_end;
   _start              = {.chain_hash = _messages[drop - 1].chain_hash, .message_end = index};
   _messages.erase(_messages.begin(), _messages.begin() + static_cast<std::ptrdiff_t>(drop));
}

bool envelope_matches_finalized(const std::vector<char>& envelope, uint32_t epoch_index,
                                const finalized_outbound& finalized, const outbound_chain_point& start,
                                const std::optional<fc::sha256>& previous_checksum) {
   using wire = google::protobuf::internal::WireFormatLite;
   if (envelope.size() > static_cast<size_t>(std::numeric_limits<int>::max())) return false;
   const auto size = static_cast<int>(envelope.size());

   sysio::opp::Envelope header;
   if (!header.ParseFromArray(envelope.data(), size)) return false;
   if (header.epoch_index() != epoch_index || header.epoch_timestamp() != finalized.timestamp_ms) return false;
   if (finalized.end.message_end < start.message_end) return false;
   // The previous envelope's digest, verbatim; the empty field before the outpost's first publication (its one
   // encoding of a zero previous hash).
   const std::string previous_hash =
      previous_checksum ? std::string(previous_checksum->data(), previous_checksum->data_size()) : std::string{};
   if (header.previous_envelope_hash() != previous_hash) return false;

   // The messages exactly as the envelope frames them: encoding a parsed
   // message again need not give back the bytes the outpost chained.
   std::vector<std::vector<char>>          messages;
   google::protobuf::io::CodedInputStream input(reinterpret_cast<const uint8_t*>(envelope.data()), size);
   while (const uint32_t tag = input.ReadTag()) {
      if (wire::GetTagFieldNumber(tag) != sysio::opp::Envelope::kMessagesFieldNumber ||
          wire::GetTagWireType(tag) != wire::WIRETYPE_LENGTH_DELIMITED) {
         if (!wire::SkipField(&input, tag)) return false;
         continue;
      }
      uint32_t    length = 0;
      std::string bytes;
      if (!input.ReadVarint32(&length) || !input.ReadString(&bytes, static_cast<int>(length))) return false;
      messages.emplace_back(bytes.begin(), bytes.end());
   }
   if (messages.size() != finalized.end.message_end - start.message_end) return false;
   return outbound_chain_hash(start.chain_hash, messages) == finalized.end.chain_hash;
}

bool same_finalization(const finalized_epoch_event& event, const finalized_outbound& record) {
   return record.end.chain_hash == event.end.chain_hash && record.end.message_end == event.end.message_end &&
          record.timestamp_ms == event.timestamp_ms;
}

bool publication_turn_due(uint64_t tip_block, uint32_t seat, uint32_t group_size, uint64_t head) {
   if (seat >= group_size) return false;
   if (head < tip_block || head - tip_block < PUBLICATION_FINALIZER_BLOCKS) return false;
   const uint64_t turn = (head - tip_block - PUBLICATION_FINALIZER_BLOCKS) / PUBLICATION_TURN_BLOCKS;
   return turn % group_size == seat;
}

std::optional<realize_yield_refusal> classify_realize_yield_revert(std::string_view revert_data) {
   const auto data = strip_hex_prefix(revert_data);
   if (data.size() < EVM_SELECTOR_HEX_CHARS) return std::nullopt;
   const auto selector       = data.substr(0, EVM_SELECTOR_HEX_CHARS);
   const auto argument_chars = data.size() - EVM_SELECTOR_HEX_CHARS;
   // Exact shape, as for the `epochIn` refusals.
   const auto is = [&](const char* signature, size_t words) {
      return argument_chars == words * EVM_ABI_WORD_HEX_CHARS && same_hex(selector, selector_hex(signature));
   };
   if (is(no_yield_signature, 0)) return realize_yield_refusal::no_yield;
   if (is(yield_below_deadband_signature, 2)) return realize_yield_refusal::below_deadband;
   if (is(pool_underbacked_signature, 2)) return realize_yield_refusal::underbacked;
   if (is(enforced_pause_signature, 0)) return realize_yield_refusal::paused;
   return std::nullopt;
}

std::optional<uint32_t> count_envelope_attestations(const std::vector<char>& envelope_bytes) {
   sysio::opp::Envelope envelope;
   if (!envelope.ParseFromArray(envelope_bytes.data(), static_cast<int>(envelope_bytes.size()))) {
      return std::nullopt;
   }
   uint64_t count = 0;
   for (const auto& message : envelope.messages()) count += message.payload().attestations_size();
   if (count > std::numeric_limits<uint32_t>::max()) return std::nullopt;
   return static_cast<uint32_t>(count);
}

std::optional<std::string> address_from_word(std::string_view raw_hex) {
   constexpr size_t address_chars = EVM_ADDRESS_BYTES * HEX_CHARS_PER_BYTE;

   const auto word = strip_hex_prefix(raw_hex);
   if (!is_hex_word(word)) return std::nullopt;
   // An address word is left-padded with zeros; anything else in the pad is not an address.
   if (word.find_first_not_of('0') < EVM_ABI_WORD_HEX_CHARS - address_chars) return std::nullopt;
   return "0x" + std::string(word.substr(EVM_ABI_WORD_HEX_CHARS - address_chars));
}

bool is_routable_handler(std::string_view handler_address) {
   const auto address = strip_hex_prefix(handler_address);
   if (address.empty() || address.find_first_not_of('0') == std::string_view::npos) return false;
   return !same_evm_address(handler_address, attestation_blackhole_address);
}

in_flight_step decide_in_flight(bool known_to_node, const ethereum_transaction_fees& paid,
                                const ethereum_client::gas_config_t& market) {
   if (!known_to_node) return in_flight_step::rebroadcast;
   // A fee cap below the base fee cannot be included at all (EIP-1559), whatever
   // tip the market asks for — zero included.
   if (paid.max_fee_per_gas < market.base_fee) return in_flight_step::replace;
   // What a block builder earns from it at today's base fee: the tip, up to
   // whatever the fee cap leaves above the base fee.
   const fc::uint256 headroom{paid.max_fee_per_gas - market.base_fee};
   const fc::uint256 effective_tip =
      paid.max_priority_fee_per_gas < headroom ? paid.max_priority_fee_per_gas : headroom;
   return effective_tip < market.tip ? in_flight_step::replace : in_flight_step::wait;
}

ethereum_transaction_fees highest_fees(const std::vector<submission_attempt>& attempts) {
   ethereum_transaction_fees highest{.max_priority_fee_per_gas = 0, .max_fee_per_gas = 0};
   for (const auto& attempt : attempts) {
      highest.max_priority_fee_per_gas =
         larger_fee(highest.max_priority_fee_per_gas, attempt.fees.max_priority_fee_per_gas);
      highest.max_fee_per_gas = larger_fee(highest.max_fee_per_gas, attempt.fees.max_fee_per_gas);
   }
   return highest;
}

const submission_attempt& highest_signing(const std::vector<submission_attempt>& attempts) {
   FC_ASSERT(!attempts.empty(), "a submission without a signing has no highest one");
   return *std::ranges::max_element(attempts, std::less{}, [](const submission_attempt& attempt) {
      return std::tie(attempt.fees.max_fee_per_gas, attempt.fees.max_priority_fee_per_gas);
   });
}

fee_caps transaction_fee_caps(const ethereum_transaction_policy& policy, const eip1559_tx& transaction) {
   fc::uint256 max_fee = policy.max_fee_per_gas;
   if (transaction.gas_limit > 0) {
      const fc::uint256 budget = transaction.value < policy.max_total_native_cost
                                    ? fc::uint256{policy.max_total_native_cost - transaction.value}
                                    : fc::uint256{0};
      const fc::uint256 affordable{budget / transaction.gas_limit};
      if (affordable < max_fee) max_fee = affordable;
   }
   const fc::uint256 tip = policy.max_priority_fee_per_gas < max_fee ? policy.max_priority_fee_per_gas : max_fee;
   return {.max_priority_fee_per_gas = tip, .max_fee_per_gas = max_fee};
}

std::optional<ethereum_transaction_fees> resend_fees(in_flight_step step, const ethereum_transaction_fees& paid,
                                                     const ethereum_client::gas_config_t& market,
                                                     const fee_caps&                      caps) {
   const ethereum_transaction_fees wanted{.max_priority_fee_per_gas = market.tip,
                                          .max_fee_per_gas          = market.max_fee_per_gas};
   switch (step) {
   case in_flight_step::wait:
      return std::nullopt;
   case in_flight_step::rebroadcast:
      return priced_within(paid, wanted, caps);
   case in_flight_step::replace: {
      const auto tip     = bumped_fee(paid.max_priority_fee_per_gas);
      const auto max_fee = bumped_fee(paid.max_fee_per_gas);
      if (!tip || !max_fee) return std::nullopt;
      return priced_within({.max_priority_fee_per_gas = *tip, .max_fee_per_gas = *max_fee}, wanted, caps);
   }
   }
   return std::nullopt;
}

ethereum_transaction_fees outbid_fees(const ethereum_client::gas_config_t& market, const fee_caps& caps) {
   const fc::uint256 fee = bumped_fee(market.max_fee_per_gas).value_or(market.max_fee_per_gas);
   // Nothing is required of it, since the fees of what holds the nonce are
   // unknown, so it always prices within `caps`.
   return priced_within({.max_priority_fee_per_gas = 0, .max_fee_per_gas = 0},
                        {.max_priority_fee_per_gas = fee, .max_fee_per_gas = fee}, caps)
      .value_or(ethereum_transaction_fees{.max_priority_fee_per_gas = 0, .max_fee_per_gas = 0});
}

std::optional<fc::uint256> first_unaccounted_nonce(const fc::uint256& latest, const fc::uint256& pending,
                                                   const std::vector<ethereum_submission>& submissions) {
   fc::uint256 nonce = latest;
   for (const auto& submission : submissions) {
      if (submission.transaction.nonce < nonce) continue;
      // A submission above `nonce` waits on it, whatever the node holds there.
      if (submission.transaction.nonce != nonce) return nonce;
      ++nonce;
   }
   if (nonce < pending) return nonce;
   return std::nullopt;
}

} // namespace outpost_ethereum_client_detail

namespace {

/// The `0x`-hex payload one decoded event field carries, or an assertion naming `event_name` and `field_name`.
std::vector<char> decoded_bytes_field(const fc::variant_object& decoded, const char* field_name,
                                      std::string_view client_label, const char* event_name) {
   FC_ASSERT(decoded.contains(field_name) && decoded[field_name].is_string(),
             "outpost_ethereum_client[{}]: an {} log carried no '{}'", client_label, event_name, field_name);
   const auto raw = fc::crypto::ethereum::hex_to_bytes(decoded[field_name].as_string());
   return {reinterpret_cast<const char*>(raw.data()), reinterpret_cast<const char*>(raw.data() + raw.size())};
}

/// The decoded non-indexed fields of `event`, or an assertion naming the decoder's reason.
fc::variant_object decoded_event(const eth::ethereum_event_data& event, std::string_view client_label) {
   const auto decoded = event.decode<fc::variant_object>();
   FC_ASSERT(decoded, "outpost_ethereum_client[{}]: an {} log did not decode: {}", client_label, event.event_name,
             decoded ? std::string{} : decoded.error().to_detail_string());
   return *decoded;
}

/// The indexed `uint` in `event`'s first indexed topic, or an assertion.
uint64_t indexed_uint(const eth::ethereum_event_data& event, std::string_view client_label) {
   FC_ASSERT(event.topics.size() > FIRST_INDEXED_TOPIC, "outpost_ethereum_client[{}]: an {} log carries no topic {}",
             client_label, event.event_name, FIRST_INDEXED_TOPIC);
   const auto value = word_to_uint(normalized_hex(event.topics[FIRST_INDEXED_TOPIC]));
   FC_ASSERT(value, "outpost_ethereum_client[{}]: an {} log carries a malformed indexed value '{}'", client_label,
             event.event_name, event.topics[FIRST_INDEXED_TOPIC]);
   return *value;
}

/// A normalised word field of a decoded event, or an assertion.
std::string decoded_word_field(const fc::variant_object& decoded, const char* field_name,
                               std::string_view client_label, std::string_view event_name) {
   auto word = decoded.contains(field_name) ? normalized_word(decoded[field_name]) : std::string{};
   FC_ASSERT(is_hex_word(word), "outpost_ethereum_client[{}]: an {} log carried a malformed '{}'", client_label,
             event_name, field_name);
   return word;
}

/// A `uint` field of a decoded event, or an assertion.
uint64_t decoded_uint_field(const fc::variant_object& decoded, const char* field_name,
                            std::string_view client_label, std::string_view event_name) {
   const auto value = decoded.contains(field_name) ? abi_uint_output(decoded[field_name]) : std::nullopt;
   FC_ASSERT(value, "outpost_ethereum_client[{}]: an {} log carried a malformed '{}'", client_label, event_name,
             field_name);
   return *value;
}

/// One `OutboundMessage` log as the message it carries.
detail::outbound_message outbound_message_from(const eth::ethereum_event_data& event, std::string_view client_label) {
   const auto decoded = decoded_event(event, client_label);
   return {
      .index      = indexed_uint(event, client_label),
      .chain_hash = decoded_word_field(decoded, opp_abi::field::chain_hash, client_label, event.event_name),
      .message    = decoded_bytes_field(decoded, opp_abi::field::message, client_label,
                                        opp_abi_name::event_outbound_message),
      .block      = event.block_number.convert_to<uint64_t>(),
   };
}

/// One `OutboundEpochFinalized` log as the epoch it finalized.
detail::finalized_epoch_event finalized_epoch_from(const eth::ethereum_event_data& event,
                                                   std::string_view                 client_label) {
   const auto decoded = decoded_event(event, client_label);
   const auto epoch   = indexed_uint(event, client_label);
   FC_ASSERT(epoch <= std::numeric_limits<uint32_t>::max(),
             "outpost_ethereum_client[{}]: an {} log names epoch {}, past uint32", client_label, event.event_name,
             epoch);
   return {
      .epoch_index   = static_cast<uint32_t>(epoch),
      .first_message = decoded_uint_field(decoded, opp_abi::field::first_message, client_label, event.event_name),
      .end           = {.chain_hash  = decoded_word_field(decoded, opp_abi::field::end_hash, client_label,
                                                          event.event_name),
                        .message_end = decoded_uint_field(decoded, opp_abi::field::message_end, client_label,
                                                          event.event_name)},
      .timestamp_ms  = decoded_uint_field(decoded, opp_abi::field::timestamp_ms, client_label, event.event_name),
   };
}

/// A receipt's log entry as the event data `get_events` would have returned for it.
eth::ethereum_event_data event_from_receipt_log(const fc::variant_object& log, const fc::uint256& block,
                                                const eth::abi::contract& abi) {
   eth::ethereum_event_data event;
   event.event_name   = abi.name;
   event.event_abi    = abi;
   event.block_number = block;
   for (const auto& topic : log[receipt_log_field::topics].get_array()) event.topics.push_back(topic.as_string());
   if (log.contains(receipt_log_field::data) && log[receipt_log_field::data].is_string()) {
      event.data = fc::crypto::ethereum::hex_to_bytes(log[receipt_log_field::data].as_string());
   }
   return event;
}

} // namespace

std::string send_submission_attempt(ethereum_client& client, const signed_transaction& signed_tx,
                                    ethereum_submission& submission) {
   const auto reported = client.send_raw_transaction(signed_tx.raw_hex);
   if (!same_hex(reported, signed_tx.tx_hash)) {
      elog("ethereum transaction at nonce {}: the node reported hash {} for the bytes hashing to {}; watching both",
           submission.transaction.nonce.str(), reported, signed_tx.tx_hash);
      const auto signed_attempt = std::ranges::find_if(submission.attempts, [&](const submission_attempt& attempt) {
         return same_hex(attempt.tx_hash, signed_tx.tx_hash);
      });
      FC_ASSERT(signed_attempt != submission.attempts.end(), "the signing {} was sent before it was recorded",
                signed_tx.tx_hash);
      const auto fees = signed_attempt->fees;
      record_attempt(submission, {.tx_hash = reported, .fees = fees, .raw_hex = signed_tx.raw_hex});
   }
   return reported;
}

outpost_ethereum_client::outpost_ethereum_client(
   ethereum_client_entry_ptr                         entry,
   std::string                                       opp_addr,
   std::string                                       opp_inbound_addr,
   std::vector<fc::network::ethereum::abi::contract> abis,
   uint64_t                                          chain_code,
   uint32_t                                          chain_id)
   : _entry(std::move(entry))
   , _opp_addr(std::move(opp_addr))
   , _opp_inbound_addr(std::move(opp_inbound_addr))
   , _abis(std::move(abis))
   , _outpost_id(chain_code)
   , _chain_id(chain_id) {
   FC_ASSERT(_entry && _entry->client, "ethereum_client_entry must carry a client");

   // Each contract wrapper is materialized only if its address was
   // supplied. A caller that only consumes one outpost capability can
   // pass empty strings for the addresses it doesn't use; the methods
   // covering an unprovisioned wrapper assert on entry with a clear
   // diagnostic. Per `outpost-client-spi.md`: address configuration is
   // a per-caller concern; the SPI shape stays uniform. The syndication
   // pool's wrapper is the exception: the outpost names the pool, so the
   // crank binds it when it discovers the address.
   if (!_opp_addr.empty()) {
      _opp_client = _entry->client->get_contract<opp_contract_client>(_opp_addr, _abis);
   }
   if (!_opp_inbound_addr.empty()) {
      _opp_inbound_client =
         _entry->client->get_contract<opp_inbound_contract_client>(_opp_inbound_addr, _abis);

      // A ceiling below what a full-cap envelope needs cannot deliver, so it
      // is refused here rather than discovered one stuck epoch at a time.
      // The total-cost term only warns: it binds at the fee a call is sent
      // at, and only the policy's maximum fee is known here.
      const auto&    policy  = _entry->client->transaction_policy();
      const uint64_t ceiling = delivery_gas_ceiling(policy);
      SYS_ASSERT(ceiling >= DELIVERY_MINIMUM_GAS_CEILING, chain::plugin_config_exception,
                 "outpost_ethereum_client[{}]: transaction policy max_gas_limit {} funds at most {} gas per "
                 "epochIn, below the {} a full-cap envelope needs to deliver, dispatch one attestation and "
                 "emit; raise max_gas_limit for client {}",
                 to_string(), policy.max_gas_limit.str(), ceiling, DELIVERY_MINIMUM_GAS_CEILING,
                 policy.client_id);
      const uint64_t affordable_at_max_fee = delivery_gas_ceiling(policy, policy.max_fee_per_gas);
      const bool     total_cost_bounded =
         policy.max_total_native_cost != eth::maximum_ethereum_transaction_policy_value();
      if (total_cost_bounded && affordable_at_max_fee < DELIVERY_MINIMUM_GAS_CEILING) {
         wlog("outpost_ethereum_client[{}]: transaction policy max_total_native_cost {} wei funds only {} gas "
              "per epochIn at max_fee_per_gas {} wei, below the {} a full-cap envelope needs; deliveries at "
              "fees near the policy maximum will spill into more continuations than the budget sizes for",
              to_string(), policy.max_total_native_cost.str(), affordable_at_max_fee, policy.max_fee_per_gas.str(),
              DELIVERY_MINIMUM_GAS_CEILING);
      }
   }

   // OPPInbound keys recorded deliveries by signer, and a continuation is
   // admitted only from a signer whose recorded digest is the settled one.
   // Derive the address once here rather than per tick.
   _signer_address_hex = fc::to_hex(_entry->client->get_signer_address(), /*add_prefix=*/true);
}

sysio::opp::types::ChainKind outpost_ethereum_client::chain_kind() const {
   return sysio::opp::types::CHAIN_KIND_EVM;
}

std::vector<uint8_t>
outpost_ethereum_client::authenticated_caller_address() const {
   const auto address = _entry->client->get_signer_address();
   return {address.begin(), address.end()};
}

detail::delivery_progress outpost_ethereum_client::read_progress(uint32_t                          epoch_index,
                                                                 const eth::block_number_or_tag_t& at) {
   const auto block = eth::to_block_tag(at);
   // A backend that has not seen `block` yet answers with a JSON-RPC error
   // rather than stale state; that is the one failure worth waiting out. A
   // refusal of the request itself (malformed parameters, an unknown method,
   // a revert) is the same on every retry and propagates at once, with the
   // node's reason, rather than surfacing later as a bare timeout.
   // Everything else (a malformed response, the deadline) propagates too.
   std::string last_refusal;
   try {
      return fc::task::retry_until<detail::delivery_progress>(
         OP_READ_PROGRESS, PINNED_READ_RETRY, [&]() -> std::optional<detail::delivery_progress> {
            try {
               detail::delivery_progress progress;
               progress.next_epoch_index = read_next_epoch_index(*_opp_inbound_client, at, to_string());
               progress.spill            = read_dispatch_spill(*_opp_inbound_client, epoch_index, at, to_string());
               progress.own_digest =
                  read_own_digest(*_opp_inbound_client, epoch_index, _signer_address_hex, at, to_string());
               progress.settled_digest = read_settled_digest(*_opp_inbound_client, at, to_string());
               dlog("outpost_ethereum_client[{}]: epoch={} at block {}: next_epoch={} spill(tipped={} dispatched={} "
                    "complete={} finalized={}) own={} settled={}",
                    to_string(), epoch_index, block, progress.next_epoch_index, progress.spill.tipped,
                    progress.spill.dispatched, progress.spill.complete, progress.spill.finalized,
                    progress.own_digest, progress.settled_digest);
               return progress;
            } catch (const fc::network::json_rpc::json_rpc_error& refusal) {
               if (!detail::is_block_unavailable_refusal(refusal.code, refusal.top_message())) {
                  throw;
               }
               last_refusal = refusal.to_string();
               dlog("outpost_ethereum_client[{}]: progress read at block {} refused ({}); retrying", to_string(),
                    block, last_refusal);
               return std::nullopt;
            }
         });
   } catch (fc::timeout_exception& timeout) {
      if (last_refusal.empty()) throw;
      FC_RETHROW_EXCEPTION(timeout, warn, "outpost_ethereum_client[{}]: progress read at block {} timed out; "
                           "last RPC refusal: {}",
                           to_string(), block, last_refusal);
   }
}

detail::pending_consensus outpost_ethereum_client::read_pending_consensus(const std::string& digest_word,
                                                                         const fc::uint256& block) {
   std::string              digest_arg = "0x" + digest_word;
   const fc::variant_object object     = decoded_inbound_view(
      *_opp_inbound_client, _opp_inbound_client->pending_consensus_for_digest(pinned(block), digest_arg),
      opp_inbound_abi_name::pending_consensus_for_digest, to_string());
   const auto                read   = [&](std::string_view key) {
      return uint_output(object, key, to_string(), opp_inbound_abi_name::pending_consensus_for_digest);
   };
   detail::pending_consensus consensus;
   consensus.next_epoch = static_cast<uint32_t>(read(opp_inbound_abi::field::next_epoch));
   consensus.agreeing   = static_cast<uint32_t>(read(opp_inbound_abi::field::agreeing));
   consensus.group_size = static_cast<uint32_t>(read(opp_inbound_abi::field::group_size));
   return consensus;
}

bool outpost_ethereum_client::settled_past_delivery(uint32_t epoch_index) {
   const auto progress = read_progress(epoch_index, read_settled_block());
   return progress.next_epoch_index > epoch_index || progress.spill.finalized || progress.spill.tipped ||
          !is_zero_word(progress.own_digest);
}

std::vector<ethereum_submission> outpost_ethereum_client::submissions() const {
   auto&                  journal = *_entry->submissions;
   const std::lock_guard lock(journal.mutex);
   return journal.submissions;
}

void outpost_ethereum_client::refresh_submission(ethereum_submission& submission, const fc::uint256& latest_count) {
   const auto&                client = _entry->client;
   std::optional<fc::uint256> landed_at;
   std::string                landed_hash;
   bool                       reverted = false;
   const std::vector<submission_attempt> signings = every_signing(submission);
   for (const submission_attempt& attempt : signings) {
      const fc::variant receipt = client->get_transaction_receipt(attempt.tx_hash);
      if (receipt.is_null()) continue;
      landed_at   = parse_epoch_in_receipt(attempt.tx_hash, receipt).block_number;
      landed_hash = attempt.tx_hash;
      reverted    = receipt_reverted(receipt);
      break;
   }

   const auto previous_state = submission.state;
   const auto previous_block = submission.landed_at;
   submission.landed_at      = landed_at;
   submission.state          = landed_at                                   ? submission_state::landed
                               : submission.transaction.nonce < latest_count ? submission_state::superseded
                                                                             : submission_state::pending;
   if (submission.state == previous_state && submission.landed_at == previous_block) return;

   switch (submission.state) {
   case submission_state::landed:
      if (reverted) {
         wlog("outpost_ethereum_client[{}]: {} reverted in block {} (tx={}); the outpost's state decides what to "
              "send next",
              to_string(), describe_submission(submission), landed_at->str(), landed_hash);
      } else {
         ilog("outpost_ethereum_client[{}]: {} landed in block {} (tx={})", to_string(),
              describe_submission(submission), landed_at->str(), landed_hash);
      }
      break;
   case submission_state::superseded:
      wlog("outpost_ethereum_client[{}]: the nonce of {} was used by a transaction none of its {} hashes match; "
           "the outpost's state decides what to send next",
           to_string(), describe_submission(submission), signings.size());
      break;
   case submission_state::pending:
      wlog("outpost_ethereum_client[{}]: {} is pending again after a reorg{}", to_string(),
           describe_submission(submission), previous_block ? " (it was in block " + previous_block->str() + ")" : "");
      break;
   }
}

void outpost_ethereum_client::resubmit(ethereum_submission& submission, const ethereum_transaction_fees& fees,
                                       std::string_view why) {
   const auto&        client = _entry->client;
   signed_transaction signed_tx;
   if (const auto recorded = std::ranges::find(submission.attempts, fees, &submission_attempt::fees);
       recorded != submission.attempts.end()) {
      signed_tx = {.raw_hex = recorded->raw_hex, .tx_hash = recorded->tx_hash};
   } else {
      auto transaction                     = submission.transaction;
      transaction.max_priority_fee_per_gas = fees.max_priority_fee_per_gas;
      transaction.max_fee_per_gas          = fees.max_fee_per_gas;
      signed_tx = client->sign_transaction(transaction, magic_enum::enum_name(submission.purpose));
      // Recorded before the send: a send whose response is lost may still have
      // reached the node, and the next replacement must be priced against it.
      record_attempt(submission, {.tx_hash = signed_tx.tx_hash, .fees = fees, .raw_hex = signed_tx.raw_hex});
   }
   try {
      send_submission_attempt(*client, signed_tx, submission);
      ilog("outpost_ethereum_client[{}]: {} {}: tx={} max_fee={} tip={}", to_string(), why,
           describe_submission(submission), signed_tx.tx_hash, fees.max_fee_per_gas.str(),
           fees.max_priority_fee_per_gas.str());
   } catch (const fc::network::json_rpc::json_rpc_error& refusal) {
      wlog("outpost_ethereum_client[{}]: {} {} was refused at max_fee={} tip={} ({}); the next tick decides again",
           to_string(), why, describe_submission(submission), fees.max_fee_per_gas.str(),
           fees.max_priority_fee_per_gas.str(), refusal.top_message());
   }
}

std::optional<fc::uint256> outpost_ethereum_client::settle_submissions(fc::time_point deadline_abs) {
   auto&       journal = *_entry->submissions;
   const auto& client  = _entry->client;
   const auto& policy  = client->transaction_policy();
   const auto  signer  = client->get_signer_address();

   // A submission whose nonce is used at the read confirmation is as settled as
   // anything the relay reads: no reorg the relay is configured to survive
   // undoes it.
   const auto settled_count = client->get_transaction_count(signer, read_settled_block());
   std::erase_if(journal.submissions, [&](const ethereum_submission& submission) {
      if (submission.transaction.nonce >= settled_count) return false;
      dlog("outpost_ethereum_client[{}]: {} is settled at the read confirmation", to_string(),
           describe_submission(submission));
      return true;
   });

   // Where the journal stands against the head, and the lowest nonce no
   // submission accounts for.
   fc::uint256                pending_count;
   std::optional<fc::uint256> unaccounted;
   const auto                 observe = [&]() -> bool {
      const auto latest_count = client->get_transaction_count(signer, eth::block_tag_t::latest);
      pending_count =
         std::max(latest_count, client->get_transaction_count(signer, eth::block_tag_t::pending));
      for (auto& submission : journal.submissions) refresh_submission(submission, latest_count);
      unaccounted = detail::first_unaccounted_nonce(latest_count, pending_count, journal.submissions);
      return !unaccounted && std::ranges::none_of(journal.submissions, [](const ethereum_submission& submission) {
         return submission.state == submission_state::pending;
      });
   };
   const auto highest_landed = [&]() {
      std::optional<fc::uint256> highest;
      for (const auto& submission : journal.submissions) {
         if (submission.landed_at && (!highest || *submission.landed_at > *highest)) highest = submission.landed_at;
      }
      return highest;
   };

   if (observe()) {
      journal.unaccounted_nonce.reset();
      return highest_landed();
   }

   try {
      const auto market = client->get_gas_config();
      for (auto& submission : journal.submissions) {
         if (submission.state != submission_state::pending) continue;
         // A publication is sent again only while it is still this relay's to send. Otherwise what goes out at its
         // nonce is the zero-value cancel, which carries none of its calldata; the publication's signings move to
         // `replaced_attempts`, watched and outbid but never sent again, so one that lands all the same is found.
         if (submission.purpose == submission_purpose::publish && !publication_still_due(submission.epoch_index)) {
            wlog("outpost_ethereum_client[{}]: {} is no longer this relay's to send; a cancel replaces it at its "
                 "nonce if anything is sent again",
                 to_string(), describe_submission(submission));
            submission.purpose     = submission_purpose::cancel;
            submission.transaction = cancel_transaction_at(submission.transaction.nonce);
            submission.replaced_attempts.insert(submission.replaced_attempts.end(), submission.attempts.begin(),
                                                submission.attempts.end());
            submission.attempts.clear();
         }
         const std::vector<submission_attempt> signings = every_signing(submission);
         std::vector<submission_attempt>       held;
         for (const submission_attempt& attempt : signings) {
            if (!client->get_transaction_by_hash(attempt.tx_hash).is_null()) held.push_back(attempt);
         }
         const auto caps = detail::transaction_fee_caps(policy, submission.transaction);
         // Something holds the nonce at the node, but none of these hashes: its
         // fees are unknown, so it is outbid.
         if (held.empty() && pending_count > submission.transaction.nonce) {
            resubmit(submission, detail::outbid_fees(market, caps), "outbidding what holds the nonce of");
            continue;
         }
         const auto step = detail::decide_in_flight(!held.empty(), detail::highest_fees(held), market);
         if (step == detail::in_flight_step::wait) continue;
         // Priced over every signing on record: one the node asked does not
         // show may still be held by another node behind the endpoint.
         if (const auto fees = detail::resend_fees(step, detail::highest_fees(signings), market, caps)) {
            resubmit(submission, *fees, magic_enum::enum_name(step));
            continue;
         }
         // Only its own signings can be sent again as they were; a cancel that replaced a publication has none yet.
         if (submission.attempts.empty()) {
            wlog("outpost_ethereum_client[{}]: {} needs a {} the fee caps leave no room for (market max_fee={} "
                 "tip={}); waiting for what holds its nonce",
                 to_string(), describe_submission(submission), magic_enum::enum_name(step),
                 market.max_fee_per_gas.str(), market.tip.str());
            continue;
         }
         // No replacement fits the caps. The highest signing, sent again as it
         // was, still replaces a lower one the node holds, as long as it pays
         // the market's tip at today's base fee (a fee cap at or below the base
         // fee pays none, and builders skip it). When it does not, a signing
         // priced over only what the node holds goes instead, and the highest
         // stays on record in case another node holds it.
         const auto highest = detail::highest_signing(submission.attempts);
         if (detail::decide_in_flight(/*known_to_node=*/true, highest.fees, market) !=
             detail::in_flight_step::wait) {
            if (const auto fees = detail::resend_fees(step, detail::highest_fees(held), market, caps)) {
               resubmit(submission, *fees, "replacing, over what the node holds,");
               continue;
            }
         }
         const auto held_already = std::ranges::any_of(held, [&](const submission_attempt& attempt) {
            return same_hex(attempt.tx_hash, highest.tx_hash);
         });
         if (!held_already) {
            resubmit(submission, highest.fees, "re-sending the highest signing of");
            continue;
         }
         wlog("outpost_ethereum_client[{}]: {} needs a {} the fee caps leave no room for (market max_fee={} "
              "tip={}); waiting for what holds its nonce",
              to_string(), describe_submission(submission), magic_enum::enum_name(step),
              market.max_fee_per_gas.str(), market.tip.str());
      }

      if (unaccounted) {
         const auto now = fc::time_point::now();
         if (!journal.unaccounted_nonce || journal.unaccounted_nonce->nonce != *unaccounted) {
            journal.unaccounted_nonce = unaccounted_nonce_record{.nonce = *unaccounted, .first_seen = now};
            const auto what = *unaccounted < pending_count
                                 ? "the node holds a pending transaction at nonce " + unaccounted->str()
                                 : "nothing fills nonce " + unaccounted->str() + ", below what this relay sent";
            wlog("outpost_ethereum_client[{}]: {}, and this relay has no record of it; nothing is sent behind it, "
                 "and it is cancelled if still unaccounted for after {} s",
                 to_string(), what, journal.unaccounted_nonce_grace.to_seconds());
         } else if (now - journal.unaccounted_nonce->first_seen >= journal.unaccounted_nonce_grace) {
            const eip1559_tx    cancel_transaction = cancel_transaction_at(*unaccounted);
            ethereum_submission cancel{
               .purpose     = submission_purpose::cancel,
               .epoch_index = 0,
               .transaction = cancel_transaction,
               .attempts    = {},
               .state       = submission_state::pending,
               .landed_at   = std::nullopt,
            };
            // Journaled once signed, refused or not: a node may hold it, and the
            // journal settles it from there.
            const auto journal_if_signed = [&] {
               if (cancel.attempts.empty()) return;
               journal_submission(journal.submissions, std::move(cancel));
               journal.unaccounted_nonce.reset();
            };
            const auto fees = detail::outbid_fees(market, detail::transaction_fee_caps(policy, cancel_transaction));
            try {
               resubmit(cancel, fees, "sending");
            } catch (...) {
               journal_if_signed();
               throw;
            }
            journal_if_signed();
         }
      }
   } catch (const eth::ethereum_transaction_policy_exception& rejection) {
      wlog("outpost_ethereum_client[{}]: re-sending a pending transaction is outside the transaction policy ({}); "
           "waiting for what was sent",
           to_string(), rejection.to_string());
   }

   const fc::task::retry_options poll{
      .initial_backoff = IN_FLIGHT_POLL_INITIAL_BACKOFF,
      .max_backoff     = IN_FLIGHT_POLL_MAX_BACKOFF,
      .total_timeout   = std::max(fc::microseconds(), deadline_abs - fc::time_point::now()),
   };
   try {
      fc::task::retry_until<bool>(OP_SETTLE_SUBMISSIONS, poll, [&]() -> std::optional<bool> {
         return observe() ? std::optional<bool>{true} : std::nullopt;
      });
   } catch (const fc::timeout_exception&) {
      const auto pending = std::ranges::count_if(journal.submissions, [](const ethereum_submission& submission) {
         return submission.state == submission_state::pending;
      });
      SYS_THROW(chain::outpost_delivery_incomplete_exception,
                "outpost_ethereum_client[{}]: {} journaled transaction(s) still pending{}; nothing more is sent until "
                "they land",
                to_string(), pending, unaccounted ? " behind unaccounted nonce " + unaccounted->str() : "");
   }
   journal.unaccounted_nonce.reset();
   return highest_landed();
}

epoch_in_receipt outpost_ethereum_client::send_epoch_in(uint32_t epoch_index, const std::string& envelope_hex,
                                                        uint64_t gas_budget, fc::time_point deadline_abs) {
   // Nothing is sent behind a nonce the relay cannot account for or reprice.
   settle_submissions(deadline_abs);

   // The ABI arguments are bound as non-const lvalue references, so each one
   // needs a named local.
   uint32_t            epoch_arg   = epoch_index;
   std::string         payload_hex = envelope_hex;
   ethereum_submission submission;
   std::string         unconfirmed;
   auto&               journal = _entry->submissions->submissions;
   try {
      auto receipt = _opp_inbound_client->epoch_in(epoch_arg, payload_hex, gas_budget, deadline_abs, submission);
      submission.state     = submission_state::landed;
      submission.landed_at = receipt.block_number;
      journal_submission(journal, std::move(submission));
      return receipt;
   } catch (const fc::network::json_rpc::json_rpc_error& refusal) {
      // A refusal of the pre-flight leaves no attempt. One of the send keeps
      // it: the node, or another behind the endpoint, may hold the call.
      if (submission.attempts.empty()) throw;
      unconfirmed = refusal.to_string();
   } catch (const fc::exception& failure) {
      // A policy refusal before signing leaves no attempt. A timeout, a
      // transport failure or a receipt the client refuses: once the call was
      // signed and sent, the node may hold it.
      if (submission.attempts.empty()) throw;
      unconfirmed = failure.to_string();
   }
   const auto nonce = submission.transaction.nonce;
   journal_submission(journal, std::move(submission));
   SYS_THROW(chain::outpost_delivery_incomplete_exception,
             "outpost_ethereum_client[{}]: epochIn for epoch={} at nonce {} was sent without a receipt ({}); the next "
             "tick settles it before sending again",
             to_string(), epoch_index, nonce.str(), unconfirmed);
}

std::string outpost_ethereum_client::deliver_outbound_envelope(
   uint32_t                 epoch_index,
   const std::vector<char>& envelope_bytes,
   fc::microseconds         deadline) {
   const auto deadline_abs = fc::time_point::now() + deadline;
   fc::task::deadline_scope rpc_deadline(deadline_abs);

   throw_if_past_deadline(deadline_abs, OP_DELIVER_OUTBOUND);
   FC_ASSERT(_opp_inbound_client,
             "outpost_ethereum_client[{}]: deliver_outbound_envelope requires an "
             "OPPInbound address — pass opp_inbound_addr to create_outpost_client",
             to_string());

   const size_t total = envelope_bytes.size();
   FC_ASSERT(total > 0,
             "outpost_ethereum_client[{}]: refusing to deliver an empty envelope",
             to_string());
   FC_ASSERT(total <= OPP_MAX_ENVELOPE_BYTES,
             "outpost_ethereum_client[{}]: envelope ({} bytes) exceeds the platform cap "
             "of {} bytes; OPPInbound will reject it",
             to_string(), total, OPP_MAX_ENVELOPE_BYTES);

   // ONE call carries the whole envelope. Ethereum bounds a transaction by
   // gas, not size, and a full-cap envelope is ~1.3 M gas of calldata against
   // EIP-7825's 16.7 M cap; what may not fit is DISPATCH, which the contract
   // spills across continuations of this same call. The envelope is
   // re-supplied on every continuation — the outpost never stores its bytes.
   const std::string envelope_hex  = fc::to_hex(envelope_bytes.data(), static_cast<uint32_t>(total));
   // The digest the outpost records for this delivery and settles consensus on.
   const std::string local_digest = detail::envelope_digest_word(envelope_bytes);

   // One sender at a time on the signer's nonces. A transaction an earlier tick
   // left pending, or a reorg put back in the mempool, holds the next nonce:
   // anything sent before it lands would queue behind it, or pay for the same
   // delivery twice. Settle the journal first; while anything in it is still
   // pending, nothing is sent.
   const std::unique_lock journal_lock(_entry->submissions->mutex);
   const auto             journal_landed_at = settle_submissions(deadline_abs);

   // Each call is funded to what it has left to carry (`delivery_gas_budget`),
   // never to a fixed figure: the attestations the outpost's cursor says are
   // still to dispatch, doubled for every call this tick that fell short. The
   // ceiling is what the policy allows AT THE CURRENT FEE, so a budget it
   // admits is a budget the policy's total-cost term will not refuse at signing.
   const auto     attestation_count = detail::count_envelope_attestations(envelope_bytes);
   const auto     gas_config        = _entry->client->get_gas_config();
   const uint64_t gas_ceiling =
      delivery_gas_ceiling(_entry->client->transaction_policy(), gas_config.max_fee_per_gas);
   if (!attestation_count) {
      wlog("outpost_ethereum_client[{}]: epoch={} envelope ({} bytes) does not decode as an OPP "
           "envelope; funding delivery to the ceiling ({} gas)",
           to_string(), epoch_index, total, gas_ceiling);
   }

   // Every decision is taken from the outpost's state at ONE block: the head
   // when the tick starts, then the block each confirmed call landed in. A
   // read at `latest` could be served by a backend behind the block that just
   // confirmed and report the state from before the call.
   fc::uint256 pinned_block = _entry->client->get_block_number();
   if (journal_landed_at && *journal_landed_at > pinned_block) pinned_block = *journal_landed_at;

   // A call that cannot be sent at its budget, or that was sent and moved
   // nothing, is a stalled epoch: logged at error once per stall position,
   // then at debug until the cursor moves. The throw makes the job retry.
   const auto report_stall = [&](const detail::dispatch_spill& spill, const std::string& reason) {
      const std::pair<uint32_t, uint16_t> where{epoch_index, spill.dispatched};
      if (_reported_stall != where) {
         _reported_stall = where;
         elog("outpost_ethereum_client[{}]: epoch={} cannot advance past attestation {} at the ceiling ({} gas): "
              "{}; the next tick retries, and the epoch stays open until the outpost accepts the call",
              to_string(), epoch_index, spill.dispatched, gas_ceiling, reason);
      } else {
         dlog("outpost_ethereum_client[{}]: epoch={} still stalled at attestation {}: {}", to_string(), epoch_index,
              spill.dispatched, reason);
      }
      SYS_THROW(chain::outpost_delivery_incomplete_exception,
                "outpost_ethereum_client[{}]: epoch={} stalled at attestation {} at the ceiling ({} gas): {}",
                to_string(), epoch_index, spill.dispatched, gas_ceiling, reason);
   };

   // Sequential, receipt-confirmed submission — one transaction in flight at a
   // time, so the signer's nonce advances in lock-step and a mid-sequence
   // failure simply abandons the tick. The next cron tick re-reads the
   // outpost's cursor and picks up wherever the chain actually is.
   std::string                              last_tx;
   uint32_t                                 sends          = 0;
   uint32_t                                 escalations    = 0;
   uint32_t                                 stale_refusals = 0;
   uint64_t                                 last_budget    = 0;
   std::optional<detail::delivery_progress> before_last_send;

   // An epoch is reported handled only once the outpost's state at the read
   // confirmation shows this relay's part done. Until then the next tick reads
   // the outpost again, so a delivery a reorg removed is delivered again.
   const auto handled = [&]() -> std::string {
      if (!settled_past_delivery(epoch_index)) {
         SYS_THROW(chain::outpost_delivery_incomplete_exception,
                   "outpost_ethereum_client[{}]: epoch={} is done at the head but not yet at the read "
                   "confirmation; checking again next tick",
                   to_string(), epoch_index);
      }
      return last_tx;
   };
   for (;;) {
      throw_if_past_deadline(deadline_abs, OP_DELIVER_OUTBOUND);

      const auto progress = read_progress(epoch_index, pinned(pinned_block));
      const auto settlement =
         detail::classify_settlement(progress.own_digest, progress.settled_digest, progress.spill.tipped);
      const detail::delivery_action action =
         detail::decide_delivery(progress.next_epoch_index, epoch_index, progress.spill, settlement);
      dlog("outpost_ethereum_client[{}]: epoch={} action={} next_epoch={} "
           "spill(tipped={} dispatched={} complete={} finalized={}) settlement={} sends={}",
           to_string(), epoch_index, magic_enum::enum_name(action), progress.next_epoch_index,
           progress.spill.tipped, progress.spill.dispatched, progress.spill.complete, progress.spill.finalized,
           magic_enum::enum_name(settlement), sends);

      switch (action) {
      case detail::delivery_action::already_finalized:
         if (last_tx.empty()) {
            // Nothing sent: the outpost was already past this epoch when the
            // tick began. An EMPTY tx id tells the job the epoch is handled.
            ilog("outpost_ethereum_client[{}]: skipping epoch={} delivery — the outpost has "
                 "already finalized it (nextEpochIndex={})",
                 to_string(), epoch_index, progress.next_epoch_index);
         }
         return handled();

      case detail::delivery_action::outpost_behind:
         // Not a handled epoch: the outpost will accept this delivery once it
         // finalizes the earlier one, and the next tick must try again.
         ilog("outpost_ethereum_client[{}]: epoch={} not delivered — the outpost is still on epoch {}; "
              "retrying next tick",
              to_string(), epoch_index, progress.next_epoch_index);
         SYS_THROW(chain::outpost_delivery_incomplete_exception,
                   "outpost_ethereum_client[{}]: epoch={} not delivered — the outpost is still on epoch {}",
                   to_string(), epoch_index, progress.next_epoch_index);

      case detail::delivery_action::await_peers:
         if (sends == 0) {
            // Found recorded when the tick began: the epoch waits on the rest
            // of the group. The outpost's tally is read for this line only, so
            // a failed read never fails the tick.
            std::optional<detail::pending_consensus> consensus;
            std::string                              unread_why;
            try {
               consensus = read_pending_consensus(progress.own_digest, pinned_block);
            } catch (const fc::exception& e) {
               unread_why = e.top_message();
            } catch (const std::exception& e) {
               unread_why = e.what();
            }
            if (consensus) {
               dlog("outpost_ethereum_client[{}]: epoch={} delivery already recorded; consensus not tipped "
                    "(agreeing={} group={}); nothing to send until more of the group delivers",
                    to_string(), epoch_index, consensus->agreeing, consensus->group_size);
            } else {
               dlog("outpost_ethereum_client[{}]: epoch={} delivery already recorded; consensus not tipped; "
                    "nothing to send until more of the group delivers (tally unread: {})",
                    to_string(), epoch_index, unread_why);
            }
         } else {
            dlog("outpost_ethereum_client[{}]: epoch={} delivery recorded; consensus not yet tipped", to_string(),
                 epoch_index);
         }
         return handled();

      case detail::delivery_action::continue_dispatch:
         // The contract resumes only from the bytes that hash to the settled
         // digest, whoever sends them. An envelope that does not is not this
         // epoch's (the depot handed this relay different bytes than the
         // majority's) — nothing to continue with, and no transaction to pay
         // for finding that out; the relays holding the agreed bytes carry it on.
         if (!same_hex(local_digest, progress.settled_digest)) {
            wlog("outpost_ethereum_client[{}]: epoch={} is tipped on digest {} but the envelope held hashes to "
                 "{} (this relay delivered {}); the relays holding the agreed envelope continue it "
                 "(dispatched={} complete={})",
                 to_string(), epoch_index, progress.settled_digest, local_digest, progress.own_digest,
                 progress.spill.dispatched, progress.spill.complete);
            return handled();
         }
         break;

      case detail::delivery_action::deliver:
         break;
      }

      // The outpost takes in no epoch while the envelope answering the one
      // before it waits for publication: publish that first, on this relay's
      // turn, from the block this decision was read at, and decide again from
      // the block it landed in.
      if (_opp_client) {
         if (const auto waiting = waiting_outbound_epoch(pinned(pinned_block))) {
            const std::optional<detail::finalized_outbound> record =
               read_finalized_outbound(*waiting, pinned(pinned_block));
            std::string_view                unsent_why;
            std::optional<epoch_in_receipt> publication;
            if (!record) {
               unsent_why = "its record does not read there";
            } else if (!publishes_on_turn(*waiting, *record, pinned_block)) {
               unsent_why = "it is not this relay's turn";
            } else {
               publication = publish_outbound_epoch(
                  *waiting, *record, pinned_block,
                  [&](const fc::uint256& head) { return publishes_on_turn(*waiting, *record, head); }, deadline_abs);
               unsent_why = "nothing was sent: its messages are not in hand, or it is no longer this relay's";
            }
            if (!publication) {
               SYS_THROW(chain::outpost_delivery_incomplete_exception,
                         "outpost_ethereum_client[{}]: epoch={} waits for outbound epoch {} to be published at block "
                         "{}; {}",
                         to_string(), epoch_index, *waiting, pinned_block.str(), unsent_why);
            }
            pinned_block = publication->block_number;
            before_last_send.reset();
            continue;
         }
      }

      // The call this tick last paid for must have moved the outpost's cursor;
      // one that did not was under-funded for the attestation at the cursor
      // (the contract records a spill only when it dispatched at least one),
      // and the next is funded higher. At the ceiling there is nothing higher.
      if (before_last_send) {
         if (!detail::advanced(*before_last_send, progress)) {
            if (last_budget >= gas_ceiling) {
               report_stall(progress.spill, "the last call advanced nothing");
            }
            ++escalations;
         } else if (action == detail::delivery_action::continue_dispatch) {
            // A continuation behind a call this tick already sent means that
            // call spilled: what it was funded with did not carry its work.
            ++escalations;
         }
      }
      if (sends >= MAX_CONTINUATIONS_PER_TICK) {
         wlog("outpost_ethereum_client[{}]: epoch={} still open after {} calls in one tick (dispatched={} "
              "complete={}); the next tick resumes from the outpost's cursor",
              to_string(), epoch_index, sends, progress.spill.dispatched, progress.spill.complete);
         SYS_THROW(chain::outpost_delivery_incomplete_exception,
                   "outpost_ethereum_client[{}]: epoch={} still open after {} calls in one tick", to_string(),
                   epoch_index, sends);
      }

      throw_if_past_deadline(deadline_abs, OP_DELIVER_OUTBOUND);
      // Before the tip nothing is dispatched, so every attestation is still
      // to carry; after it the outpost's cursor says how many remain, and a
      // complete dispatch leaves only the close.
      std::optional<uint32_t> remaining;
      if (attestation_count) {
         const uint32_t done = progress.spill.tipped ? progress.spill.dispatched : 0;
         remaining = progress.spill.complete ? 0 : (*attestation_count > done ? *attestation_count - done : 0);
      }
      uint64_t gas_budget = delivery_gas_budget(delivery_gas_request{
         .envelope_bytes         = total,
         .remaining_attestations = remaining,
         .escalations            = escalations,
         .ceiling                = gas_ceiling,
      });
      dlog("outpost_ethereum_client[{}]: epoch={} funding epochIn with {} gas (remaining={} "
           "escalations={} ceiling={})",
           to_string(), epoch_index, gas_budget,
           remaining ? std::to_string(*remaining) : "unknown", escalations, gas_ceiling);

      epoch_in_receipt receipt;
      try {
         receipt = send_epoch_in(epoch_index, envelope_hex, gas_budget, deadline_abs);
      } catch (const fc::network::json_rpc::json_rpc_error& refusal) {
         // The node refused the call before anything was signed: the
         // pre-flight estimate runs under the budget.
         const auto revert = detail::classify_epoch_in_revert(refusal.code, revert_hex(refusal));
         if (!revert) throw;
         switch (*revert) {
         case detail::epoch_in_revert::dispatch_underfunded:
         case detail::epoch_in_revert::finalize_underfunded:
         case detail::epoch_in_revert::handler_gas_exhausted:
            // The budget's fault below the ceiling: retry once with everything
            // the policy allows. At the ceiling it is the envelope's — an
            // attestation no funding carries — and the tick reports it rather
            // than spend the ceiling on finding out again.
            if (gas_budget >= gas_ceiling) report_stall(progress.spill, refusal.to_string());
            wlog("outpost_ethereum_client[{}]: epoch={} refused at {} gas ({}); retrying at the "
                 "ceiling ({} gas)",
                 to_string(), epoch_index, gas_budget, magic_enum::enum_name(*revert), gas_ceiling);
            gas_budget = gas_ceiling;
            receipt    = send_epoch_in(epoch_index, envelope_hex, gas_budget, deadline_abs);
            break;

         case detail::epoch_in_revert::non_sequential_epoch:
         case detail::epoch_in_revert::operator_already_delivered:
         case detail::epoch_in_revert::not_active_operator:
         case detail::epoch_in_revert::digest_mismatch:
         case detail::epoch_in_revert::outbound_epoch_not_published:
            // The outpost's state is not what the pinned read said — another
            // relay's call landed since, or a reorg dropped the previous
            // epoch's publication — or this relay has no standing for the
            // call. Read again at the head and decide from that rather than
            // guess (a waiting publication is then sent first); a refusal that
            // survives fresh reads is reported.
            if (++stale_refusals > MAX_STALE_REFUSALS_PER_TICK) throw;
            ilog("outpost_ethereum_client[{}]: epoch={} refused ({}); re-reading the outpost at the head",
                 to_string(), epoch_index, magic_enum::enum_name(*revert));
            pinned_block = _entry->client->get_block_number();
            before_last_send.reset();
            continue;
         }
      }

      ++sends;
      last_tx          = receipt.tx_hash;
      last_budget      = gas_budget;
      pinned_block     = receipt.block_number;
      before_last_send = progress;

      const auto summary =
         detail::summarize_delivery_receipt(receipt.logs, _opp_inbound_addr, epoch_index, _signer_address_hex);
      ilog("outpost_ethereum_client[{}]: epochIn {} epoch={} bytes={} gas={} block={} tx={} — recorded={} "
           "tipped={} dispatched={} finalized={}",
           to_string(), action == detail::delivery_action::continue_dispatch ? "continued" : "delivered",
           epoch_index, total, gas_budget, receipt.block_number.str(), receipt.tx_hash, summary.recorded,
           summary.tipped, summary.dispatched ? std::to_string(*summary.dispatched) : "-", summary.finalized);

      // The call that finalized the epoch closed its outbound envelope too,
      // and this relay publishes it now, ahead of the group's turns.
      if (summary.finalized && _opp_client) publish_finalized_epoch(epoch_index, receipt, deadline_abs);
   }
}

eip1559_tx outpost_ethereum_client::cancel_transaction_at(const fc::uint256& nonce) {
   const auto& client = _entry->client;
   return eip1559_tx{.chain_id                 = client->get_chain_id(),
                     .nonce                    = nonce,
                     .max_priority_fee_per_gas = 0,
                     .max_fee_per_gas          = 0,
                     .gas_limit                = fc::uint256{PLAIN_TRANSFER_GAS},
                     .to                       = client->get_signer_address(),
                     .value                    = 0,
                     .data                     = {},
                     .access_list              = {}};
}

eth::block_number_or_tag_t outpost_ethereum_client::read_settled_block() {
   const auto& confirmation = _entry->read_confirmation;
   const auto  resolved     = _entry->client->resolve_read_block(confirmation);
   if (_finality_fallback.exchange(resolved.finality_fallback) != resolved.finality_fallback) {
      if (resolved.finality_fallback) {
         wlog("outpost_ethereum_client[{}]: the finalized block trails the head by {} s, more than the {} s limit; "
              "reading at the finalized block {} instead of {} confirmations until finality catches up",
              to_string(), resolved.finality_lag.to_seconds(), confirmation.max_finality_lag.to_seconds(),
              eth::to_block_tag(resolved.block), confirmation.confirmations);
      } else {
         ilog("outpost_ethereum_client[{}]: finality caught up (the finalized block trails the head by {} s); "
              "reading {} confirmations deep again",
              to_string(), resolved.finality_lag.to_seconds(), confirmation.confirmations);
      }
   }
   return resolved.block;
}

std::optional<detail::finalized_outbound>
outpost_ethereum_client::read_finalized_outbound(uint32_t epoch_index, const eth::block_number_or_tag_t& block) {
   uint32_t   epoch = epoch_index;
   const auto raw = view_hex(_opp_client->finalized_outbound(block, epoch), to_string(), opp_abi_name::finalized_outbound);
   constexpr size_t record_hex_chars = HEX_PREFIX_CHARS + FINALIZED_OUTBOUND_WORDS * EVM_ABI_WORD_HEX_CHARS;
   FC_ASSERT(raw.size() == record_hex_chars, "outpost_ethereum_client[{}]: {}({}) did not return one record",
             to_string(), opp_abi_name::finalized_outbound, epoch_index);
   const auto decoded =
      eth::contract_decode_data(_opp_client->get_abi(opp_abi_name::finalized_outbound), raw);
   FC_ASSERT(decoded.is_object(), "outpost_ethereum_client[{}]: {}({}) did not decode", to_string(),
             opp_abi_name::finalized_outbound, epoch_index);
   const auto& record = decoded.get_object();
   const auto  read   = [&](const char* key) -> uint64_t {
      FC_ASSERT(record.contains(key), "outpost_ethereum_client[{}]: {}({}) carried no '{}'", to_string(),
                opp_abi_name::finalized_outbound, epoch_index, key);
      const auto value = abi_uint_output(record[key]);
      FC_ASSERT(value.has_value(), "outpost_ethereum_client[{}]: {}({}) '{}' was not a numeric output", to_string(),
                opp_abi_name::finalized_outbound, epoch_index, key);
      return *value;
   };
   detail::finalized_outbound finalized;
   finalized.timestamp_ms = read(opp_abi::field::timestamp_ms);
   // A finalized epoch always carries its timestamp; an all-zero record is an epoch never finalized, or pruned.
   if (finalized.timestamp_ms == 0) return std::nullopt;
   finalized.end.chain_hash        = normalized_word(record[opp_abi::field::end_hash]);
   finalized.end.message_end       = read(opp_abi::field::message_end);
   finalized.first_message_block   = read(opp_abi::field::first_message_block);
   finalized.published_block       = read(opp_abi::field::published_block);
   FC_ASSERT(is_hex_word(finalized.end.chain_hash), "outpost_ethereum_client[{}]: {}({}) carried a malformed end hash",
             to_string(), opp_abi_name::finalized_outbound, epoch_index);
   return finalized;
}

std::vector<char>
outpost_ethereum_client::read_published_envelope(uint32_t epoch_index, uint64_t published_block,
                                                 const std::function<bool(const std::vector<char>&)>& matches) {
   const auto block  = pinned(fc::uint256{published_block});
   const auto events = _entry->client->get_events(_opp_addr, {opp_abi_name::event_envelope},
                                                  {_opp_client->get_abi(opp_abi_name::event_envelope)}, block, block);
   // A block may hold more than one publication; the envelope's own epoch says which is this one's, and the
   // caller's check whether it is the envelope that is settled.
   for (const auto& event : events) {
      const auto decoded = event.decode<fc::variant_object>();
      if (!decoded) {
         wlog("outpost_ethereum_client[{}]: an {} log in block {} did not decode: {}", to_string(),
              opp_abi_name::event_envelope, published_block, decoded.error().to_detail_string());
         continue;
      }
      if (!decoded->contains(opp_abi::field::data) || !(*decoded)[opp_abi::field::data].is_string()) {
         wlog("outpost_ethereum_client[{}]: an {} log in block {} carried no '{}'", to_string(),
              opp_abi_name::event_envelope, published_block, opp_abi::field::data);
         continue;
      }
      const auto raw = fc::crypto::ethereum::hex_to_bytes((*decoded)[opp_abi::field::data].as_string());
      if (raw.empty() || raw.size() > OPP_MAX_ENVELOPE_BYTES) {
         wlog("outpost_ethereum_client[{}]: an {} log in block {} carries {} bytes, outside the envelope cap of {}",
              to_string(), opp_abi_name::event_envelope, published_block, raw.size(), OPP_MAX_ENVELOPE_BYTES);
         continue;
      }
      sysio::opp::Envelope envelope;
      if (!envelope.ParseFromArray(raw.data(), static_cast<int>(raw.size()))) {
         wlog("outpost_ethereum_client[{}]: an {} log in block {} did not decode as a protobuf Envelope ({} bytes)",
              to_string(), opp_abi_name::event_envelope, published_block, raw.size());
         continue;
      }
      if (static_cast<uint32_t>(envelope.epoch_index()) != epoch_index) continue;
      std::vector<char> out(reinterpret_cast<const char*>(raw.data()),
                            reinterpret_cast<const char*>(raw.data() + raw.size()));
      if (!matches(out)) {
         wlog("outpost_ethereum_client[{}]: an {} log of epoch {} in block {} ({} bytes, digest {}) is not the "
              "envelope that is settled; skipping it",
              to_string(), opp_abi_name::event_envelope, epoch_index, published_block, out.size(),
              detail::envelope_digest_word(out));
         continue;
      }
      ilog("outpost_ethereum_client[{}]: read inbound envelope epoch={} bytes={} published in block {}", to_string(),
           epoch_index, out.size(), published_block);
      return out;
   }
   wlog("outpost_ethereum_client[{}]: the outpost records epoch {} published in block {}, but no {} log there "
        "carries the envelope that is settled",
        to_string(), epoch_index, published_block, opp_abi_name::event_envelope);
   return {};
}

detail::outbound_chain_point outpost_ethereum_client::read_published_cursor(const eth::block_number_or_tag_t& block) {
   const auto raw = view_hex(_opp_client->published_outbound_cursor(block), to_string(),
                             opp_abi_name::published_outbound_cursor);
   FC_ASSERT(raw.size() == HEX_PREFIX_CHARS + OUTBOUND_CURSOR_WORDS * EVM_ABI_WORD_HEX_CHARS,
             "outpost_ethereum_client[{}]: {} did not return one chain point", to_string(),
             opp_abi_name::published_outbound_cursor);
   const auto decoded = eth::contract_decode_data(_opp_client->get_abi(opp_abi_name::published_outbound_cursor), raw);
   FC_ASSERT(decoded.is_object(), "outpost_ethereum_client[{}]: {} did not decode", to_string(),
             opp_abi_name::published_outbound_cursor);
   const auto& object = decoded.get_object();
   const auto  end    = abi_uint_output(object[opp_abi::field::message_end]);
   auto        hash   = normalized_word(object[opp_abi::field::chain_hash]);
   FC_ASSERT(end.has_value() && is_hex_word(hash), "outpost_ethereum_client[{}]: {} carried a malformed chain point",
             to_string(), opp_abi_name::published_outbound_cursor);
   return {.chain_hash = std::move(hash), .message_end = *end};
}

uint64_t outpost_ethereum_client::read_opp_uint(const ethereum_contract_call_fn<fc::variant>& view,
                                                const char* view_name, const eth::block_number_or_tag_t& block) {
   const auto raw   = view_hex(view(block), to_string(), view_name);
   const auto value = abi_uint_output(eth::contract_decode_data(_opp_client->get_abi(view_name), raw));
   FC_ASSERT(value.has_value(), "outpost_ethereum_client[{}]: {} was not a parsable numeric output", to_string(),
             view_name);
   return *value;
}

void outpost_ethereum_client::scan_outbound_message_logs(uint64_t from_block, uint64_t to_block,
                                                         const outbound_log_range_fn& take) {
   const auto& abi = _opp_client->get_abi(opp_abi_name::event_outbound_message);
   for (uint64_t first = from_block; first <= to_block;) {
      const uint64_t last   = to_block - first < MAX_LOG_SCAN_BLOCKS ? to_block : first + MAX_LOG_SCAN_BLOCKS - 1;
      const auto     events = _entry->client->get_events(_opp_addr, {opp_abi_name::event_outbound_message}, {abi},
                                                         pinned(fc::uint256{first}), pinned(fc::uint256{last}));
      std::vector<detail::outbound_message> messages;
      messages.reserve(events.size());
      for (const auto& event : events) messages.push_back(outbound_message_from(event, to_string()));
      if (take(std::move(messages), last) == log_scan_step::stop || last == to_block) return;
      first = last + 1;
   }
}

outpost_ethereum_client::follow_start outpost_ethereum_client::read_follow_start(uint64_t head) {
   const auto at     = pinned(fc::uint256{head});
   const auto cursor = read_published_cursor(at);

   // The first message after the published cursor opens the first envelope that
   // holds one: the finalized envelope waiting for publication, an early-closed
   // envelope waiting for an epoch, or the open envelope, in that order. Messages
   // are emitted in stream order, so none of the pending ones is in an earlier block.
   uint64_t first_block = 0;
   if (const auto waiting = waiting_outbound_epoch(at)) {
      if (const auto record = read_finalized_outbound(*waiting, at)) first_block = record->first_message_block;
   }
   if (first_block == 0) {
      const auto assigned = read_opp_uint(_opp_client->outbound_cuts_assigned, opp_abi_name::outbound_cuts_assigned, at);
      const auto count    = read_opp_uint(_opp_client->outbound_cut_count, opp_abi_name::outbound_cut_count, at);
      for (uint64_t cut = assigned + 1; cut <= count && first_block == 0; ++cut) {
         uint64_t   number = cut;
         const auto raw    = view_hex(_opp_client->outbound_cut(at, number), to_string(), opp_abi_name::outbound_cut);
         FC_ASSERT(raw.size() == HEX_PREFIX_CHARS + OUTBOUND_CUT_WORDS * EVM_ABI_WORD_HEX_CHARS,
                   "outpost_ethereum_client[{}]: {}({}) did not return one record", to_string(),
                   opp_abi_name::outbound_cut, cut);
         const auto decoded = eth::contract_decode_data(_opp_client->get_abi(opp_abi_name::outbound_cut), raw);
         FC_ASSERT(decoded.is_object(), "outpost_ethereum_client[{}]: {}({}) did not decode", to_string(),
                   opp_abi_name::outbound_cut, cut);
         first_block = abi_uint_output(decoded.get_object()[opp_abi::field::first_message_block]).value_or(0);
      }
   }
   if (first_block == 0) {
      first_block =
         read_opp_uint(_opp_client->open_envelope_first_block, opp_abi_name::open_envelope_first_block, at);
   }

   return {.cursor = cursor, .first_block = first_block != 0 ? first_block : head + 1};
}

bool outpost_ethereum_client::follow_messages(const std::vector<detail::outbound_message>& messages) {
   for (const auto& message : messages) {
      const auto index  = message.index;
      const auto block  = message.block;
      const auto result = _followed.follow(message);
      if (result != detail::follow_result::discontinuous) continue;
      wlog("outpost_ethereum_client[{}]: outbound message {} in block {} does not follow the messages held "
           "(through message {}); starting again from the outpost's state",
           to_string(), index, block, _followed.end());
      _followed.clear();
      return false;
   }
   return true;
}

void outpost_ethereum_client::follow_outpost(fc::microseconds deadline) {
   const auto               deadline_abs = fc::time_point::now() + deadline;
   fc::task::deadline_scope rpc_deadline(deadline_abs);
   throw_if_past_deadline(deadline_abs, OP_FOLLOW_OUTPOST);
   if (!_opp_client) return;

   // Every read of the node happens with the cache unlocked: the delivery path takes the same lock to read the
   // cache, under the signer journal's, and must not wait on this job's RPC. A range read while another path
   // started the cache again (its generation moved) is dropped rather than taken in.
   const auto head = _entry->client->get_block_number().convert_to<uint64_t>();
   uint64_t   next_block = 0;
   uint64_t   generation = 0;
   bool       started    = false;
   {
      const std::lock_guard lock(_follow_mutex);
      started    = _followed.started();
      next_block = _follow_next_block;
      generation = _followed.generation();
   }
   if (!started) {
      const auto start = read_follow_start(head);
      const std::lock_guard lock(_follow_mutex);
      if (_followed.generation() != generation) return;
      _followed.reset(start.cursor);
      _follow_next_block = start.first_block;
      next_block         = start.first_block;
      generation         = _followed.generation();
      ilog("outpost_ethereum_client[{}]: following outbound messages from message {}, reading from block {}",
           to_string(), start.cursor.message_end, start.first_block);
   }
   if (next_block > head) return;
   // One range at a time, the cursor moved past each before the next is read: a catch-up that runs past the
   // deadline resumes after the last range it finished.
   scan_outbound_message_logs(next_block, head, [&](std::vector<detail::outbound_message>&& messages,
                                                    uint64_t last_block) {
      const std::lock_guard lock(_follow_mutex);
      if (_followed.generation() != generation || _follow_next_block != next_block) return log_scan_step::stop;
      if (!follow_messages(messages)) return log_scan_step::stop;
      _follow_next_block = last_block + 1;
      next_block         = last_block + 1;
      return log_scan_step::next_range;
   });
   if (next_block <= head) return;
   // Messages published, by this relay or any other, are not needed again.
   {
      const std::lock_guard lock(_follow_mutex);
      if (_followed.generation() != generation || _followed.empty()) return;
   }
   const auto            published = read_published_cursor(pinned(fc::uint256{head})).message_end;
   const std::lock_guard lock(_follow_mutex);
   if (_followed.generation() == generation) _followed.forget_before(published);
}

std::optional<std::vector<std::vector<char>>>
outpost_ethereum_client::epoch_messages(const detail::outbound_chain_point& start,
                                        const detail::outbound_chain_point& end, uint64_t first_message_block,
                                        uint64_t to_block) {
   {
      const std::lock_guard lock(_follow_mutex);
      if (auto held = _followed.between(start, end)) return held;
      // What was followed covers this epoch but does not chain to its end: a
      // reorg the cache did not see changed what it holds.
      if (_followed.started() && _followed.begin() <= start.message_end && _followed.end() >= end.message_end) {
         wlog("outpost_ethereum_client[{}]: the followed outbound messages do not chain to message {} at {}; "
              "starting again from the outpost's state",
              to_string(), end.message_end, end.chain_hash);
         _followed.clear();
      }
   }
   if (end.message_end == start.message_end) {
      return end.chain_hash == start.chain_hash ? std::optional{std::vector<std::vector<char>>{}} : std::nullopt;
   }
   if (first_message_block == 0) return std::nullopt;
   // Read only as far as the epoch's last message: what lies past it (the next envelope's messages, and blocks
   // with none) is not needed, and a long stretch of it must not cost this publication its deadline.
   detail::outbound_message_cache read;
   read.reset(start);
   bool chained = true;
   scan_outbound_message_logs(first_message_block, to_block, [&](std::vector<detail::outbound_message>&& messages,
                                                                 uint64_t) {
      for (auto& message : messages) {
         if (message.index >= end.message_end) return log_scan_step::stop;
         if (read.follow(std::move(message)) == detail::follow_result::discontinuous) {
            chained = false;
            return log_scan_step::stop;
         }
      }
      return read.end() >= end.message_end ? log_scan_step::stop : log_scan_step::next_range;
   });
   if (!chained) return std::nullopt;
   return read.between(start, end);
}

std::pair<std::vector<detail::outbound_message>, std::optional<detail::finalized_epoch_event>>
outpost_ethereum_client::receipt_outbound_events(const epoch_in_receipt& receipt) {
   const auto  message_topic   = signature_hash_hex(outbound_message_event_signature);
   const auto  finalized_topic = signature_hash_hex(outbound_epoch_finalized_event_signature);
   const auto& message_abi     = _opp_client->get_abi(opp_abi_name::event_outbound_message);
   const auto& finalized_abi   = _opp_client->get_abi(opp_abi_name::event_epoch_finalized);

   std::vector<detail::outbound_message>        messages;
   std::optional<detail::finalized_epoch_event> finalized;
   for (const auto& entry : receipt.logs) {
      if (!entry.is_object()) continue;
      const auto& log = entry.get_object();
      if (!log.contains(receipt_log_field::address) || !log[receipt_log_field::address].is_string()) continue;
      if (!detail::same_evm_address(log[receipt_log_field::address].as_string(), _opp_addr)) continue;
      if (!log.contains(receipt_log_field::topics) || !log[receipt_log_field::topics].is_array()) continue;
      const auto& topics = log[receipt_log_field::topics].get_array();
      if (topics.empty() || !topics.front().is_string()) continue;
      const auto topic = normalized_word(topics.front());
      if (same_hex(topic, message_topic)) {
         messages.push_back(
            outbound_message_from(event_from_receipt_log(log, receipt.block_number, message_abi), to_string()));
      } else if (same_hex(topic, finalized_topic)) {
         finalized = finalized_epoch_from(event_from_receipt_log(log, receipt.block_number, finalized_abi), to_string());
      }
   }
   return {std::move(messages), std::move(finalized)};
}

std::optional<epoch_in_receipt>
outpost_ethereum_client::send_publication(uint32_t epoch_index, const std::vector<std::vector<char>>& messages,
                                          const fc::uint256& decided_at, const publication_due_fn& still_due,
                                          fc::time_point deadline_abs) {
   // Nothing is sent behind a nonce the relay cannot account for or reprice. Settling can wait out calls still in
   // flight, this relay's own earlier publication of the epoch perhaps among them, while the chain moves on: past
   // the block the publication was decided at, it is decided again where the chain now stands.
   const std::optional<fc::uint256> landed = settle_submissions(deadline_abs);
   const fc::uint256 now = std::max(_entry->client->get_block_number(), landed.value_or(fc::uint256{}));
   if (now > decided_at) {
      const std::optional<uint32_t> waiting = waiting_outbound_epoch(pinned(now));
      if (waiting != epoch_index || !still_due(now)) {
         ilog("outpost_ethereum_client[{}]: outbound epoch {} {} at block {}, past block {} its publication was "
              "decided at; not publishing it",
              to_string(), epoch_index,
              waiting != epoch_index ? "no longer waits for publication" : "is no longer this relay's to publish",
              now.str(), decided_at.str());
         return std::nullopt;
      }
   }

   uint32_t     epoch_arg = epoch_index;
   fc::variants message_args;
   message_args.reserve(messages.size());
   for (const auto& message : messages) {
      message_args.emplace_back(fc::to_hex(message.data(), static_cast<uint32_t>(message.size())));
   }
   ethereum_submission submission;
   std::string         unconfirmed;
   auto&               journal = _entry->submissions->submissions;
   try {
      auto receipt = _opp_client->publish_outbound_envelope(epoch_arg, message_args, deadline_abs, submission);
      submission.state     = submission_state::landed;
      submission.landed_at = receipt.block_number;
      journal_submission(journal, std::move(submission));
      return receipt;
   } catch (const fc::network::json_rpc::json_rpc_error& refusal) {
      if (submission.attempts.empty()) throw;
      unconfirmed = refusal.to_string();
   } catch (const fc::exception& failure) {
      if (submission.attempts.empty()) throw;
      unconfirmed = failure.to_string();
   }
   const auto nonce = submission.transaction.nonce;
   journal_submission(journal, std::move(submission));
   SYS_THROW(chain::outpost_delivery_incomplete_exception,
             "outpost_ethereum_client[{}]: the publication of outbound epoch={} at nonce {} was sent without a "
             "receipt ({}); the next send settles it first",
             to_string(), epoch_index, nonce.str(), unconfirmed);
}

std::optional<uint32_t> outpost_ethereum_client::waiting_outbound_epoch(const eth::block_number_or_tag_t& block) {
   const auto published = read_opp_uint(_opp_client->latest_outbound_epoch, opp_abi_name::latest_outbound_epoch, block);
   const auto finalized =
      read_opp_uint(_opp_client->latest_finalized_outbound_epoch, opp_abi_name::latest_finalized_outbound_epoch, block);
   if (finalized <= published) return std::nullopt;
   return static_cast<uint32_t>(published + 1);
}

std::optional<epoch_in_receipt>
outpost_ethereum_client::publish_outbound_epoch(uint32_t epoch_index, const detail::finalized_outbound& record,
                                                const fc::uint256& at_block, const publication_due_fn& still_due,
                                                fc::time_point deadline_abs) {
   throw_if_past_deadline(deadline_abs, OP_PUBLISH_OUTBOUND);
   const auto  at     = pinned(at_block);
   const auto  cursor = read_published_cursor(at);
   const auto& end    = record.end;
   FC_ASSERT(cursor.message_end <= end.message_end,
             "outpost_ethereum_client[{}]: outbound epoch {} ends at message {}, before the published cursor at {}",
             to_string(), epoch_index, end.message_end, cursor.message_end);

   const auto messages = epoch_messages(cursor, end, record.first_message_block, at_block.convert_to<uint64_t>());
   if (!messages) {
      // The outpost refuses any list but the finalized one: one that does not
      // chain here would cost a revert and publish nothing.
      wlog("outpost_ethereum_client[{}]: the messages of outbound epoch {} (through message {}) are not in hand "
           "or do not chain to its finalized end {}; not publishing",
           to_string(), epoch_index, end.message_end, end.chain_hash);
      return std::nullopt;
   }
   ilog("outpost_ethereum_client[{}]: publishing outbound epoch {} ({} messages)", to_string(), epoch_index,
        messages->size());
   std::optional<epoch_in_receipt> receipt =
      send_publication(epoch_index, *messages, at_block, still_due, deadline_abs);
   if (!receipt) return std::nullopt;
   ilog("outpost_ethereum_client[{}]: published outbound epoch {} in block {} (tx={})", to_string(), epoch_index,
        receipt->block_number.str(), receipt->tx_hash);
   const std::lock_guard lock(_follow_mutex);
   _followed.forget_before(end.message_end);
   return receipt;
}

void outpost_ethereum_client::publish_finalized_epoch(uint32_t epoch_index, const epoch_in_receipt& receipt,
                                                      fc::time_point deadline_abs) {
   const auto leave_to_turns = [&](std::string_view why) {
      wlog("outpost_ethereum_client[{}]: outbound epoch {}, which this relay's call finalized in block {}, was not "
           "published from there; the group publishes it in turn: {}",
           to_string(), epoch_index, receipt.block_number.str(), why);
   };
   try {
      auto [messages, finalized] = receipt_outbound_events(receipt);
      if (!finalized || finalized->epoch_index != epoch_index) {
         leave_to_turns(std::string("the call's receipt carries no ") + opp_abi_name::event_epoch_finalized +
                        " for it");
         return;
      }
      {
         // The messages the call itself emitted are in its receipt, possibly
         // before the follow job reaches its block. Ones past where the follow
         // job has read are left to it.
         const std::lock_guard lock(_follow_mutex);
         if (_followed.started() && !messages.empty() && messages.front().index <= _followed.end()) {
            follow_messages(messages);
         }
      }
      // Read at the call's own block, so the record is the finalization its receipt reports.
      const std::optional<detail::finalized_outbound> record =
         read_finalized_outbound(epoch_index, pinned(receipt.block_number));
      if (!record || !detail::same_finalization(*finalized, *record)) {
         leave_to_turns("the outpost's record at that block is not the finalization the receipt reports");
         return;
      }
      // An envelope with no messages was published by the call itself.
      if (record->published_block != 0) return;
      dlog("outpost_ethereum_client[{}]: finalized outbound epoch {} through message {} in block {}; publishing it",
           to_string(), epoch_index, record->end.message_end, receipt.block_number.str());
      // Its own until the members' turns start; after that, only on its turn like any member.
      const fc::uint256 turns_start = receipt.block_number + detail::PUBLICATION_FINALIZER_BLOCKS;
      publish_outbound_epoch(
         epoch_index, *record, receipt.block_number,
         [&](const fc::uint256& head) { return head < turns_start || publishes_on_turn(epoch_index, *record, head); },
         deadline_abs);
   } catch (const fc::exception& e) {
      leave_to_turns(e.to_detail_string());
   } catch (const std::exception& e) {
      leave_to_turns(e.what());
   }
}

std::vector<char> outpost_ethereum_client::read_inbound_envelope(
   uint32_t         epoch_index,
   fc::microseconds deadline) {
   const auto deadline_abs = fc::time_point::now() + deadline;
   fc::task::deadline_scope rpc_deadline(deadline_abs);

   throw_if_past_deadline(deadline_abs, OP_READ_INBOUND);
   FC_ASSERT(_opp_client,
             "outpost_ethereum_client[{}]: read_inbound_envelope requires an OPP "
             "address — pass opp_addr to create_outpost_client",
             to_string());

   // The record finalizing the epoch is read at the client's read
   // confirmation, never at the head: WIRE consensus on inbound is committed
   // forward against it, and an envelope a reorg could still change must never
   // reach the depot. See `read_settled_block` for what reading unlike the
   // group costs. Once it is settled the envelope is fixed. Publishing it is
   // decided at the head, settled or not.
   const auto settled   = read_settled_block();
   const auto finalized = read_finalized_outbound(epoch_index, settled);
   // Whichever block the publication is read from, its log comes from a different read than the record, possibly
   // from a node on another fork, so its bytes are checked against what is settled before they are delivered.
   if (finalized && finalized->published_block != 0) {
      // Published at the read confirmation: the log must be the envelope whose digest the outpost recorded there.
      // The publication writes that record and the publication block together.
      const auto checksum = read_outbound_envelope_checksum(epoch_index, settled);
      if (!checksum) {
         wlog("outpost_ethereum_client[{}]: outbound epoch {} is published in block {} at the read confirmation, "
              "but {} holds no checksum for it there; reading it again next poll",
              to_string(), epoch_index, finalized->published_block, opp_abi_name::outbound_envelopes);
         return {};
      }
      return read_published_envelope(epoch_index, finalized->published_block,
                                     [&checksum](const std::vector<char>& envelope) {
                                        return detail::envelope_digest_word(envelope) == checksum->str();
                                     });
   }

   const auto head           = _entry->client->get_block_number();
   const auto head_finalized = read_finalized_outbound(epoch_index, pinned(head));
   if (!head_finalized) {
      dlog("outpost_ethereum_client[{}]: outbound epoch {} is not finalized at the head (block {})", to_string(),
           epoch_index, head.str());
      return {};
   }
   if (head_finalized->published_block != 0) {
      if (!finalized) {
         dlog("outpost_ethereum_client[{}]: outbound epoch {} is published in block {}, but its finalization is not "
              "settled at the read confirmation yet; reading it again next poll",
              to_string(), epoch_index, head_finalized->published_block);
         return {};
      }
      // Published since the read confirmation. Its bytes are the envelope the settled records fix: the messages
      // from the previous epoch's settled end to this one's, under a header naming the previous epoch's settled
      // checksum; no messages and an empty previous hash before the first epoch the outpost finalized. The
      // outpost finalizes no epoch while the previous one waits for publication, so the previous epoch is
      // published wherever this one's finalization is settled. A previous record past the retention window
      // belongs to a published epoch, and this one is then published at the read confirmation, read above.
      const auto previous = epoch_index > 1 ? read_finalized_outbound(epoch_index - 1, settled) : std::nullopt;
      std::optional<fc::sha256> previous_checksum;
      if (previous) {
         previous_checksum = read_outbound_envelope_checksum(epoch_index - 1, settled);
         if (!previous_checksum) {
            wlog("outpost_ethereum_client[{}]: outbound epoch {} is finalized at the read confirmation, but {} "
                 "holds no checksum for epoch {} there; reading it again next poll",
                 to_string(), epoch_index, opp_abi_name::outbound_envelopes, epoch_index - 1);
            return {};
         }
      }
      const auto start = previous ? previous->end
                                  : detail::outbound_chain_point{.chain_hash = std::string(EVM_ABI_WORD_HEX_CHARS, '0'),
                                                                 .message_end = 0};
      auto envelope = read_published_envelope(
         epoch_index, head_finalized->published_block, [&](const std::vector<char>& candidate) {
            return detail::envelope_matches_finalized(candidate, epoch_index, *finalized, start, previous_checksum);
         });
      if (envelope.empty()) {
         dlog("outpost_ethereum_client[{}]: the settled record of outbound epoch {}: end {} at message {}, "
              "timestamp {}, previous envelope {}",
              to_string(), epoch_index, finalized->end.chain_hash, finalized->end.message_end,
              finalized->timestamp_ms, previous_checksum ? previous_checksum->str() : std::string("none"));
         return envelope;
      }
      ilog("outpost_ethereum_client[{}]: outbound epoch {} published in block {} matches its settled finalization; "
           "delivering it",
           to_string(), epoch_index, head_finalized->published_block);
      return envelope;
   }

   // Finalized and unpublished at the head, settled or not: each member of the group publishes it on its own turn
   // (`publishes_on_turn`), after the relay whose call finalized it has had its blocks. It is the one envelope that
   // can be waiting, since the outpost takes in no epoch while one is. A delivery holds the signer for its whole run,
   // and may itself publish the epoch it finalizes; publishing waits for the next poll rather than for it.
   std::unique_lock journal_lock(_entry->submissions->mutex, std::try_to_lock);
   if (!journal_lock.owns_lock()) {
      dlog("outpost_ethereum_client[{}]: a delivery holds the signer; publishing outbound epoch {} next poll",
           to_string(), epoch_index);
      return {};
   }
   const auto waiting = waiting_outbound_epoch(pinned(head));
   if (waiting != epoch_index) {
      dlog("outpost_ethereum_client[{}]: outbound epoch {} is not the one waiting for publication at block {} ({}); "
           "reading it again next poll",
           to_string(), epoch_index, head.str(), waiting ? std::to_string(*waiting) : "none");
      return {};
   }
   const auto on_turn = [&](const fc::uint256& at) { return publishes_on_turn(epoch_index, *head_finalized, at); };
   if (!on_turn(head)) return {};
   publish_outbound_epoch(epoch_index, *head_finalized, head, on_turn, deadline_abs);
   return {};
}

const detail::publication_turns* outpost_ethereum_client::publication_turns_for(uint32_t epoch_index,
                                                                             const detail::finalized_outbound& record,
                                                                             const fc::uint256& head) {
   if (!_opp_inbound_client) {
      dlog("outpost_ethereum_client[{}]: no OPPInbound to read a seat from; leaving outbound epoch {} to the group",
           to_string(), epoch_index);
      return nullptr;
   }
   if (_publication_turns && _publication_turns->finalization.epoch_index == epoch_index &&
       detail::same_finalization(_publication_turns->finalization, record)) {
      return &*_publication_turns;
   }
   const uint64_t head_block = head.convert_to<uint64_t>();
   const std::optional<std::pair<detail::finalized_epoch_event, uint64_t>> event =
      find_finalization_event(epoch_index, record, head_block);
   if (!event) {
      wlog("outpost_ethereum_client[{}]: outbound epoch {} waits for publication at block {}, but no {} for it is "
           "found back to block {}; looking again next poll",
           to_string(), epoch_index, head_block, opp_abi_name::event_epoch_finalized, record.first_message_block);
      return nullptr;
   }
   const auto [seat, group_size] = read_publication_seat(head);
   _publication_turns            = detail::publication_turns{
                 .finalization = event->first, .tip_block = event->second, .seat = seat, .group_size = group_size};
   ilog("outpost_ethereum_client[{}]: outbound epoch {} was finalized in block {}; this relay holds {} of a group "
        "of {} taking turns to publish it",
        to_string(), epoch_index, event->second, seat ? "seat " + std::to_string(*seat) : std::string("no seat"),
        group_size);
   return &*_publication_turns;
}

bool outpost_ethereum_client::publication_still_due(uint32_t epoch_index) {
   const fc::uint256 head = _entry->client->get_block_number();
   if (waiting_outbound_epoch(pinned(head)) != epoch_index) return false;
   const std::optional<detail::finalized_outbound> record = read_finalized_outbound(epoch_index, pinned(head));
   if (!record) return false;
   const detail::publication_turns* turns = publication_turns_for(epoch_index, *record, head);
   // Turns not read yet leave a publication in flight as it is: only a known turn retires one.
   if (!turns) return true;
   const uint64_t head_block = head.convert_to<uint64_t>();
   return head_block < turns->tip_block + detail::PUBLICATION_FINALIZER_BLOCKS ||
          (turns->seat && detail::publication_turn_due(turns->tip_block, *turns->seat, turns->group_size, head_block));
}

bool outpost_ethereum_client::publishes_on_turn(uint32_t epoch_index, const detail::finalized_outbound& record,
                                                const fc::uint256& head) {
   const detail::publication_turns* found = publication_turns_for(epoch_index, record, head);
   if (!found) return false;
   const uint64_t                   head_block = head.convert_to<uint64_t>();
   const detail::publication_turns& turns      = *found;
   if (!turns.seat ||
       !detail::publication_turn_due(turns.tip_block, *turns.seat, turns.group_size, head_block)) {
      dlog("outpost_ethereum_client[{}]: outbound epoch {}, finalized in block {}, waits for publication at block {}; "
           "not this relay's turn",
           to_string(), epoch_index, turns.tip_block, head_block);
      return false;
   }
   ilog("outpost_ethereum_client[{}]: outbound epoch {}, finalized in block {}, still waits for publication at block "
        "{}; publishing it on seat {}'s turn",
        to_string(), epoch_index, turns.tip_block, head_block, *turns.seat);
   return true;
}

std::optional<std::pair<detail::finalized_epoch_event, uint64_t>>
outpost_ethereum_client::find_finalization_event(uint32_t epoch_index, const detail::finalized_outbound& record,
                                                 uint64_t head) {
   const eth::abi::contract& abi = _opp_client->get_abi(opp_abi_name::event_epoch_finalized);
   // The call that finalized the epoch came at or after its first message, and normally a block or two before the
   // head, so the ranges are read from the head back.
   const uint64_t lowest = record.first_message_block != 0 ? std::min(record.first_message_block, head) : head;
   for (uint64_t last = head;;) {
      const uint64_t first = last - lowest < MAX_LOG_SCAN_BLOCKS ? lowest : last - MAX_LOG_SCAN_BLOCKS + 1;
      const std::vector<eth::ethereum_event_data> events =
         _entry->client->get_events(_opp_addr, {opp_abi_name::event_epoch_finalized}, {abi},
                                    pinned(fc::uint256{first}), pinned(fc::uint256{last}));
      for (const eth::ethereum_event_data& event : events) {
         const detail::finalized_epoch_event finalized = finalized_epoch_from(event, to_string());
         if (finalized.epoch_index == epoch_index && detail::same_finalization(finalized, record)) {
            return std::pair{finalized, event.block_number.convert_to<uint64_t>()};
         }
      }
      if (first == lowest) return std::nullopt;
      last = first - 1;
   }
}

std::pair<std::optional<uint32_t>, uint32_t> outpost_ethereum_client::read_publication_seat(const fc::uint256& head) {
   if (!_opp_inbound_client) return {std::nullopt, 0};
   opp_inbound_contract_client&     inbound = *_opp_inbound_client;
   const eth::block_number_or_tag_t at      = pinned(head);

   const fc::variant_object consensus = decoded_inbound_view(inbound, inbound.pending_consensus(at),
                                                             opp_inbound_abi_name::pending_consensus, to_string());
   const uint32_t next_epoch = static_cast<uint32_t>(uint_output(
      consensus, opp_inbound_abi::field::next_epoch, to_string(), opp_inbound_abi_name::pending_consensus));
   const uint32_t group_size = static_cast<uint32_t>(uint_output(
      consensus, opp_inbound_abi::field::group_size, to_string(), opp_inbound_abi_name::pending_consensus));

   uint32_t                 epoch_arg = next_epoch;
   const fc::variant_object mapping =
      decoded_inbound_view(inbound, inbound.authorized_group_index_for(at, epoch_arg),
                           opp_inbound_abi_name::authorized_group_index_for, to_string());
   if (!bool_output(mapping, opp_inbound_abi::field::group_mapped, to_string(),
                    opp_inbound_abi_name::authorized_group_index_for)) {
      return {std::nullopt, group_size};
   }
   const uint64_t group = uint_output(mapping, opp_inbound_abi::field::group_index, to_string(),
                                      opp_inbound_abi_name::authorized_group_index_for);

   for (uint32_t seat = 0; seat < group_size; ++seat) {
      uint64_t                 group_arg = group;
      uint64_t                 seat_arg  = seat;
      const fc::variant_object held      = decoded_inbound_view(
         inbound, inbound.batch_op_groups(at, group_arg, seat_arg), opp_inbound_abi_name::batch_op_groups, to_string());
      const auto               holder    = held.find(opp_inbound_abi::field::seat_operator);
      FC_ASSERT(holder != held.end() && holder->value().is_string(),
                "outpost_ethereum_client[{}]: {}({}, {}) result carries no '{}'", to_string(),
                opp_inbound_abi_name::batch_op_groups, group, seat, opp_inbound_abi::field::seat_operator);
      if (detail::same_evm_address(holder->value().as_string(), _signer_address_hex)) return {seat, group_size};
   }
   return {std::nullopt, group_size};
}

std::optional<fc::sha256> outpost_ethereum_client::read_emitted_envelope_digest(uint32_t         epoch_index,
                                                                                fc::microseconds deadline) {
   const fc::time_point deadline_abs = fc::time_point::now() + deadline;
   fc::task::deadline_scope rpc_deadline(deadline_abs);

   throw_if_past_deadline(deadline_abs, OP_READ_EMITTED_DIGEST);
   FC_ASSERT(_opp_client, "outpost_ethereum_client[{}]: read_emitted_envelope_digest requires an OPP address",
             to_string());

   // At the read confirmation, as `read_inbound_envelope` reads: a record from a block that can still reorg out
   // proves nothing.
   return read_outbound_envelope_checksum(epoch_index, read_settled_block());
}

std::optional<fc::sha256>
outpost_ethereum_client::read_outbound_envelope_checksum(uint32_t                          epoch_index,
                                                         const eth::block_number_or_tag_t& block) {
   uint32_t          epoch   = epoch_index;
   const fc::variant raw_var = _opp_client->outbound_envelopes(block, epoch);
   constexpr size_t record_hex_chars = HEX_PREFIX_CHARS + OUTBOUND_ENVELOPE_RECORD_WORDS * EVM_ABI_WORD_HEX_CHARS;
   FC_ASSERT(raw_var.is_string() && raw_var.as_string().size() == record_hex_chars,
             "outpost_ethereum_client[{}]: {}({}) did not return one record", to_string(),
             opp_abi_name::outbound_envelopes, epoch_index);
   const fc::variant decoded = eth::contract_decode_data(
      _opp_client->get_abi(opp_abi_name::outbound_envelopes), raw_var.as_string());
   FC_ASSERT(decoded.is_object(), "outpost_ethereum_client[{}]: {}({}) did not decode", to_string(),
             opp_abi_name::outbound_envelopes, epoch_index);
   const fc::variant_object& record = decoded.get_object();

   const std::optional<uint64_t> recorded_epoch = abi_uint_output(record[opp_abi::field::record_epoch_index]);
   FC_ASSERT(recorded_epoch, "outpost_ethereum_client[{}]: {}({}) carried an unparsable epoch", to_string(),
             opp_abi_name::outbound_envelopes, epoch_index);
   if (*recorded_epoch == 0) return std::nullopt;   // an absent mapping entry reads as all zeros
   FC_ASSERT(*recorded_epoch == epoch_index, "outpost_ethereum_client[{}]: {}({}) holds the record of epoch {}",
             to_string(), opp_abi_name::outbound_envelopes, epoch_index, *recorded_epoch);

   const std::string      checksum_hex = record[opp_abi::field::record_checksum].as_string();
   const std::string_view checksum     = strip_hex_prefix(checksum_hex);
   FC_ASSERT(checksum.size() == sizeof(fc::sha256) * HEX_CHARS_PER_BYTE,
             "outpost_ethereum_client[{}]: {}({}) carried a malformed checksum", to_string(),
             opp_abi_name::outbound_envelopes, epoch_index);
   return fc::sha256(checksum);
}

outbound_backlog outpost_ethereum_client::read_outbound_backlog(fc::microseconds deadline) {
   const fc::time_point     deadline_abs = fc::time_point::now() + deadline;
   fc::task::deadline_scope rpc_deadline(deadline_abs);

   throw_if_past_deadline(deadline_abs, OP_READ_OUTBOUND_BACKLOG);
   FC_ASSERT(_opp_client, "outpost_ethereum_client[{}]: read_outbound_backlog requires an OPP address", to_string());

   // At the read confirmation, as `read_inbound_envelope` reads: the epoch compared with the depot's is the one the
   // relay delivered from there, and a message a reorg can still remove is not yet traffic. One view, so the epoch,
   // the count and the date all come from that one block.
   const auto raw =
      view_hex(_opp_client->pending_outbound(read_settled_block()), to_string(), opp_abi_name::pending_outbound);
   FC_ASSERT(raw.size() == HEX_PREFIX_CHARS + PENDING_OUTBOUND_WORDS * EVM_ABI_WORD_HEX_CHARS,
             "outpost_ethereum_client[{}]: {} did not return {} words", to_string(), opp_abi_name::pending_outbound,
             PENDING_OUTBOUND_WORDS);
   const fc::variant decoded = eth::contract_decode_data(_opp_client->get_abi(opp_abi_name::pending_outbound), raw);
   FC_ASSERT(decoded.is_object(), "outpost_ethereum_client[{}]: {} did not decode", to_string(),
             opp_abi_name::pending_outbound);
   const fc::variant_object& result = decoded.get_object();
   const auto                read   = [&](std::string_view key) {
      return uint_output(result, key, to_string(), opp_abi_name::pending_outbound);
   };

   // The messages no epoch has finalized are what the next epochs' envelopes carry. The outpost dates the oldest of
   // them from its block: it cannot read that block's timestamp, so it counts the block's age at the slot time back
   // from the reading block's, and a missed slot only makes the backlog look younger than it is.
   const uint64_t   pending      = read(opp_abi::field::pending_message_count);
   const uint64_t   oldest_block = read(opp_abi::field::oldest_pending_block);
   outbound_backlog backlog{
      .outbound_epoch    = static_cast<uint32_t>(read(opp_abi::field::latest_finalized_outbound_epoch)),
      .pending_count     = static_cast<uint32_t>(std::min<uint64_t>(pending, std::numeric_limits<uint32_t>::max())),
      .oldest_pending_ms = read(opp_abi::field::oldest_pending_timestamp_ms),
   };
   dlog("outpost_ethereum_client[{}]: outbound backlog finalized_epoch={} pending={} oldest_block={} oldest_ms={}",
        to_string(), backlog.outbound_epoch, backlog.pending_count, oldest_block, backlog.oldest_pending_ms);
   return backlog;
}

void outpost_ethereum_client::bind_syndication_pool(
   std::string address, std::shared_ptr<syndication_pool_contract_client> client) {
   FC_ASSERT(client, "outpost_ethereum_client[{}]: bind_syndication_pool needs a wrapper", to_string());
   _syndication_pool_addr   = std::move(address);
   _syndication_pool_client = std::move(client);
}

std::optional<std::string> outpost_ethereum_client::discover_syndication_pool() {
   // The routing table is configuration, not delivered content, so `latest` is right: it is
   // not state this relay is mid-way through changing, and a stale read costs one idle crank.
   uint16_t attestation_type = static_cast<uint16_t>(
      magic_enum::enum_integer(sysio::opp::types::ATTESTATION_TYPE_DESYNDICATE_LIQ));
   const auto raw = _opp_inbound_client->attestation_handlers(eth::block_tag_t::latest, attestation_type);
   if (!raw.is_string()) {
      wlog("outpost_ethereum_client[{}]: attestationHandlers returned non-string variant", to_string());
      return std::nullopt;
   }
   const auto handler = detail::address_from_word(raw.as_string());
   if (!handler) {
      wlog("outpost_ethereum_client[{}]: attestationHandlers returned an unparsable word: {}",
           to_string(), raw.as_string());
      return std::nullopt;
   }
   if (!detail::is_routable_handler(*handler)) {
      dlog("outpost_ethereum_client[{}]: no DESYNDICATE_LIQ handler is registered -- no syndication "
           "pool to crank",
           to_string());
      return std::nullopt;
   }
   return handler;
}

void outpost_ethereum_client::crank_outpost(uint32_t epoch_index, fc::microseconds deadline) {
   // The pool's ABI ships with wire-ethereum #207; an ABI set without `realizeYield` is an
   // outpost deployment that predates the pool, and there is nothing to crank on it. Without
   // the OPPInbound wrapper there is no routing table to discover the pool from.
   if (!_opp_inbound_client || !has_function_abi(_abis, syndication_pool_abi::tx_realize_yield)) {
      dlog("outpost_ethereum_client[{}]: no syndication pool ABI -- nothing to crank", to_string());
      return;
   }

   const auto deadline_abs = fc::time_point::now() + deadline;
   fc::task::deadline_scope rpc_deadline(deadline_abs);
   throw_if_past_deadline(deadline_abs, OP_REALIZE_YIELD);

   const auto pool = discover_syndication_pool();
   if (!pool) return;
   if (!_syndication_pool_client || !detail::same_evm_address(_syndication_pool_addr, *pool)) {
      ilog("outpost_ethereum_client[{}]: syndication pool {} is the outpost's DESYNDICATE_LIQ handler",
           to_string(), *pool);
      bind_syndication_pool(*pool,
                            _entry->client->get_contract<syndication_pool_contract_client>(*pool, _abis));
   }

   throw_if_past_deadline(deadline_abs, OP_REALIZE_YIELD);
   try {
      const auto result = _syndication_pool_client->realize_yield();
      ilog("outpost_ethereum_client[{}]: realizeYield sent for epoch {} tx={}",
           to_string(), epoch_index, result.as_string());
   } catch (const fc::network::json_rpc::json_rpc_error& e) {
      // A revert at estimate time costs no gas. Only the pool's own refusals -- its three
      // yield outcomes and `EnforcedPause()`, which comes only from SyndicationPool's own pause
      // (the OPP endpoint has none) -- are outcomes of the crank rather than failures of it;
      // anything else -- a signer without the `yield_operator` role, a foreign implementation --
      // is the job's to log as a failed crank, exactly like a transport failure.
      const auto refusal =
         e.code == ethereum_execution_reverted_code
            ? detail::classify_realize_yield_revert(revert_hex(e))
            : std::nullopt;
      if (!refusal) throw;
      switch (*refusal) {
      case detail::realize_yield_refusal::no_yield:
      case detail::realize_yield_refusal::below_deadband:
         dlog("outpost_ethereum_client[{}]: realizeYield has nothing to report for epoch {} ({})",
              to_string(), epoch_index, magic_enum::enum_name(*refusal));
         return;
      case detail::realize_yield_refusal::underbacked:
         wlog("outpost_ethereum_client[{}]: syndication pool {} is below its principal; realizeYield "
              "refused for epoch {} (the loss path is not in that contract)",
              to_string(), _syndication_pool_addr, epoch_index);
         return;
      case detail::realize_yield_refusal::paused:
         // The emergency stop: an expected state the andon playbook clears, reported on every
         // crank at info so it stays visible without reading as a failed crank.
         ilog("outpost_ethereum_client[{}]: syndication pool {} is paused; realizeYield not reported "
              "for epoch {}",
              to_string(), _syndication_pool_addr, epoch_index);
         return;
      }
   }
}

} // namespace sysio
