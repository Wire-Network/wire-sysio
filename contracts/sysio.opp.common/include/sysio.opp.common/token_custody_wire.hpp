#pragma once

#include <sysio/sysio.hpp>
#include <sysio/crypto.hpp>
#include <sysio/opp/attestations/attestations.pb.hpp>
#include <sysio.opp.common/evm_address.hpp>
#include <sysio.opp.common/safe_ops.hpp>
#include <sysio.opp.common/secp256k1_point.hpp>
#include <zpp_bits.h>
#include <magic_enum/magic_enum.hpp>

#include <algorithm>
#include <span>

namespace sysio::opp::token_custody {

using namespace attestations;
using types::AttestationType;
using types::ChainKind;

/// Contract account and both sides of the restricted dispatch link.
inline constexpr name account = "sysio.cust"_n;
inline constexpr name msgch_account = "sysio.msgch"_n;
inline constexpr name event_action = "onevent"_n;
inline constexpr name sent_action = "retsent"_n;
inline constexpr name queue_action = "queueout"_n;
inline constexpr name active_permission = "active"_n;

/// Desyndication identity stamped in a batch after the exact bytes have been packed.
struct shipment {
   uint64_t token_code;
   uint64_t desyndication_id;
   checksum256 digest;
   SYSLIB_SERIALIZE(shipment, (token_code)(desyndication_id)(digest))
};

/// A Solana mint, vault or wallet is one public key of this width.
inline constexpr size_t svm_address_size = 32;
/// An Ethereum wallet is identified by its compressed secp256k1 key, the form `sysio.authex` links.
inline constexpr size_t evm_wallet_size = secp256k1::compressed_key_size;
inline constexpr size_t digest_size = 32;
/// Upper bound on retained event bytes including protobuf field framing.
inline constexpr size_t maximum_event_bytes = 512;
inline constexpr uint32_t max_decimals = 9;
inline constexpr auto svm_kind = ChainKind::CHAIN_KIND_SVM;
inline constexpr auto evm_kind = ChainKind::CHAIN_KIND_EVM;

/// Whether an outpost of this chain family can hold custody.
inline bool supported_chain(ChainKind kind) { return kind == svm_kind || kind == evm_kind; }

/// True for the three depot-originating custody messages.
inline bool outbound(AttestationType type) {
   using enum AttestationType;
   return type == ATTESTATION_TYPE_TOKEN_CONFIG || type == ATTESTATION_TYPE_DESYNDICATE_TOKEN ||
          type == ATTESTATION_TYPE_DESYNDICATE_TOKEN_CANCEL;
}

/// Decode an attestation without throwing on malformed bytes.
template<typename Message>
bool decode(std::span<const char> data, Message& message) {
   auto input = zpp::bits::in{data, zpp::bits::no_size{},
                              zpp::bits::alloc_limit<maximum_event_bytes>{}};
   return input(message) == zpp::bits::errc{};
}

/// Width of a mint, vault or screened address on a supported chain.
inline constexpr size_t address_size(ChainKind kind) { return kind == svm_kind ? svm_address_size : evm_address_size; }

/// Width of a depositor or recipient on a supported chain.
inline constexpr size_t wallet_size(ChainKind kind) { return kind == svm_kind ? svm_address_size : evm_wallet_size; }

/// Check for a nonzero mint, vault or screened address of the chain's width.
inline bool valid_address(ChainKind kind, std::span<const char> bytes) {
   return supported_chain(kind) && bytes.size() == address_size(kind) &&
          std::any_of(bytes.begin(), bytes.end(), [](char byte) { return byte != 0; });
}

/// Check for a depositor or recipient: a nonzero Solana address, or a compressed Ethereum key on the curve.
inline bool valid_wallet(ChainKind kind, std::span<const char> bytes) {
   if (kind != evm_kind) return valid_address(kind, bytes);
   ecc_public_key key;
   if (bytes.size() != key.size()) return false;
   std::copy(bytes.begin(), bytes.end(), key.begin());
   return secp256k1::is_compressed_key(key);
}

/// The typed address a custody message carries for bytes on the pair's chain.
inline types::ChainAddress typed_address(ChainKind kind, const std::vector<char>& bytes) {
   return types::ChainAddress{.kind = kind, .address = bytes};
}

/// Whether a message's typed mint is the pinned mint: the kind and the bytes both match.
inline bool same_mint(const types::ChainAddress& mint, ChainKind kind, const std::vector<char>& pinned) {
   return mint.kind == kind && mint.address == pinned;
}

/// Deposit and desyndication snapshots have no optional observation fields.
template<typename Message>
bool valid_snapshot(ChainKind, const Message&) { return true; }

/// A config result with no vault has no balance to report.
inline bool valid_snapshot(ChainKind kind, const TokenConfigResult& result) {
   return result.vault.empty() ? result.vault_balance == 0 : valid_address(kind, result.vault);
}

/// An absent observation has zero balance. SHORTFALL requires an observed shortage.
inline bool valid_snapshot(ChainKind, const TokenCustodyIncident& report) {
   using enum TokenCustodyIncidentKind;
   return (report.vault_balance_observed || report.vault_balance == 0) &&
          (report.kind != TOKEN_CUSTODY_INCIDENT_KIND_SHORTFALL ||
           (report.vault_balance_observed && report.vault_balance < report.liability));
}

/// Check the recognized config result shapes after pair attribution.
inline bool valid(ChainKind, const TokenConfigResult& result) {
   using enum TokenConfigRefusal;
   using enum TokenConfigStatus;
   if (result.revision == 0 || result.config_digest.size() != digest_size) return false;
   if (result.status == TOKEN_CONFIG_STATUS_APPLIED)
      return result.refusal == TOKEN_CONFIG_REFUSAL_NONE && !result.vault.empty();
   return result.status == TOKEN_CONFIG_STATUS_REFUSED &&
          magic_enum::enum_contains(result.refusal) && result.refusal != TOKEN_CONFIG_REFUSAL_NONE;
}

/// Check a deposit's precision and positive asset amount. The ledger resolves its wallet, which costs a point
/// decompression on Ethereum, once for this check, screening and the stored row.
inline bool valid(ChainKind, const SyndicateToken& deposit) {
   return deposit.decimals <= max_decimals && deposit.revision != 0 &&
          safe::to_depot_amount(static_cast<int64_t>(deposit.gross.amount)).has_value();
}

/// Check that the result carries a known terminal status and the corresponding paid amount.
inline bool valid(ChainKind, const DesyndicateTokenResult& result) {
   using enum DesyndicateTokenStatus;
   return result.desyndication_id != 0 && result.desyndication_digest.size() == digest_size &&
          ((result.status == DESYNDICATE_TOKEN_STATUS_PAID && result.paid > 0 &&
            result.paid <= safe::depot_amount_max) ||
           (result.status == DESYNDICATE_TOKEN_STATUS_CANCELLED && result.paid == 0));
}

/// Check the typed report and its vault and desyndication identifiers.
inline bool valid(ChainKind kind, const TokenCustodyIncident& report) {
   using enum TokenCustodyIncidentKind;
   return valid_address(kind, report.vault) && magic_enum::enum_contains(report.kind) &&
          report.kind != TOKEN_CUSTODY_INCIDENT_KIND_UNSPECIFIED &&
          (report.kind == TOKEN_CUSTODY_INCIDENT_KIND_CONTRADICTION || report.desyndication_id == 0);
}

/// Select the pair token from the deposit's TokenAmount or a result's explicit token.
template<typename Message>
uint64_t token_of(const Message& message) {
   if constexpr (std::is_same_v<Message, SyndicateToken>) return message.gross.token_code;
   else return message.token_code;
}

/// Use the generated codec as the sole authority for an inbound payload and its pair identity.
template<typename Visitor>
bool visit_inbound(AttestationType type, std::span<const char> data, Visitor&& visit) {
   if (data.empty() || data.size() > maximum_event_bytes) return false;
   const auto read = [&](auto message) {
      if (!decode(data, message)) return false;
      visit(message);
      return true;
   };
   using enum AttestationType;
   switch (type) {
      case ATTESTATION_TYPE_TOKEN_CONFIG_RESULT: return read(TokenConfigResult{});
      case ATTESTATION_TYPE_SYNDICATE_TOKEN: return read(SyndicateToken{});
      case ATTESTATION_TYPE_DESYNDICATE_TOKEN_RESULT: return read(DesyndicateTokenResult{});
      case ATTESTATION_TYPE_TOKEN_CUSTODY_INCIDENT: return read(TokenCustodyIncident{});
      default: return false;
   }
}

} // namespace sysio::opp::token_custody
