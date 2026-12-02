#pragma once

#include <sysio/sysio.hpp>
#include <sysio/crypto.hpp>
#include <sysio/opp/attestations/attestations.pb.hpp>
#include <sysio.opp.common/safe_ops.hpp>
#include <zpp_bits.h>
#include <magic_enum/magic_enum.hpp>

#include <algorithm>
#include <span>

namespace sysio::opp::spl_custody {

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

/// Solana wire keys and digests both have a fixed width.
inline constexpr size_t address_size = 32;
inline constexpr size_t digest_size = 32;
/// Upper bound on retained event bytes including protobuf field framing.
inline constexpr size_t maximum_event_bytes = 512;
inline constexpr uint32_t max_decimals = 9;
inline constexpr auto svm_kind = ChainKind::CHAIN_KIND_SVM;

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

/// Check for a nonzero Solana address of the correct width.
inline bool valid_key(std::span<const char> bytes) {
   return bytes.size() == address_size && std::any_of(bytes.begin(), bytes.end(), [](char byte) { return byte != 0; });
}

/// Whether the typed recipient/depositor carries a Solana key.
inline bool svm_address(const types::ChainAddress& address) {
   return address.kind == svm_kind && valid_key(address.address);
}

/// The typed mint address a custody message carries for a pinned Solana mint.
inline types::ChainAddress svm_mint(const std::vector<char>& mint) {
   return types::ChainAddress{.kind = svm_kind, .address = mint};
}

/// Whether a message's typed mint is the pinned Solana mint: the kind and the bytes both match.
inline bool same_mint(const types::ChainAddress& mint, const std::vector<char>& pinned) {
   return mint.kind == svm_kind && mint.address == pinned;
}

/// Deposit and desyndication snapshots have no optional observation fields.
template<typename Message>
bool valid_snapshot(const Message&) { return true; }

/// A config result with no vault has no balance to report.
inline bool valid_snapshot(const TokenConfigResult& result) {
   return result.vault.empty() ? result.vault_balance == 0 : valid_key(result.vault);
}

/// An absent observation has zero balance. SHORTFALL requires an observed shortage.
inline bool valid_snapshot(const TokenCustodyIncident& report) {
   using enum TokenCustodyIncidentKind;
   return (report.vault_balance_observed || report.vault_balance == 0) &&
          (report.kind != TOKEN_CUSTODY_INCIDENT_KIND_SHORTFALL ||
           (report.vault_balance_observed && report.vault_balance < report.liability));
}

/// Check the recognized config result shapes after pair attribution.
inline bool valid(const TokenConfigResult& result) {
   using enum TokenConfigRefusal;
   using enum TokenConfigStatus;
   if (result.revision == 0 || result.config_digest.size() != digest_size) return false;
   if (result.status == TOKEN_CONFIG_STATUS_APPLIED)
      return result.refusal == TOKEN_CONFIG_REFUSAL_NONE && !result.vault.empty();
   return result.status == TOKEN_CONFIG_STATUS_REFUSED &&
          magic_enum::enum_contains(result.refusal) && result.refusal != TOKEN_CONFIG_REFUSAL_NONE;
}

/// Check a deposit's source key, precision and positive asset amount.
inline bool valid(const SyndicateToken& deposit) {
   return deposit.decimals <= max_decimals && deposit.revision != 0 && svm_address(deposit.depositor) &&
          safe::to_depot_amount(static_cast<int64_t>(deposit.gross.amount)).has_value();
}

/// Check that the result carries a known terminal status and the corresponding paid amount.
inline bool valid(const DesyndicateTokenResult& result) {
   using enum DesyndicateTokenStatus;
   return result.desyndication_id != 0 && result.desyndication_digest.size() == digest_size &&
          ((result.status == DESYNDICATE_TOKEN_STATUS_PAID && result.paid > 0 &&
            result.paid <= safe::depot_amount_max) ||
           (result.status == DESYNDICATE_TOKEN_STATUS_CANCELLED && result.paid == 0));
}

/// Check the typed report and its vault and desyndication identifiers.
inline bool valid(const TokenCustodyIncident& report) {
   using enum TokenCustodyIncidentKind;
   return valid_key(report.vault) && magic_enum::enum_contains(report.kind) &&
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

} // namespace sysio::opp::spl_custody
