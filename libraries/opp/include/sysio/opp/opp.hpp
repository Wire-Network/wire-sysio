#pragma once
#pragma GCC diagnostic ignored "-Wswitch"

/**
 * @file opp.hpp
 * @brief OPP library header — FC reflection for host-side protobuf enums.
 *
 * Provides FC_REFLECT_ENUM for all OPP protobuf enum types so they work with
 * fc::variant serialization, ABI serializer, and the testing framework.
 *
 * Used by: contract unit tests, batch_operator_plugin,
 * and any host-side code that needs to serialize OPP enum values.
 */

#include <sysio/opp/debugging/debugging.pb.h>
#include <sysio/opp/types/types.pb.h>
#include <sysio/opp/attestations/attestations.pb.h>
#include <fc/reflect/reflect.hpp>

// ---------------------------------------------------------------------------
//  Chain identity enums
// ---------------------------------------------------------------------------

FC_REFLECT_ENUM(sysio::opp::types::ChainKind,
   (CHAIN_KIND_UNKNOWN)
   (CHAIN_KIND_WIRE)
   (CHAIN_KIND_EVM)
   (CHAIN_KIND_SVM))

// ---------------------------------------------------------------------------
//  Operator enums
// ---------------------------------------------------------------------------

FC_REFLECT_ENUM(sysio::opp::types::OperatorType,
   (OPERATOR_TYPE_UNKNOWN)
   (OPERATOR_TYPE_PRODUCER)
   (OPERATOR_TYPE_BATCH)
   (OPERATOR_TYPE_UNDERWRITER)
   (OPERATOR_TYPE_CHALLENGER))

FC_REFLECT_ENUM(sysio::opp::types::OperatorStatus,
   (OPERATOR_STATUS_UNKNOWN)
   (OPERATOR_STATUS_WARMUP)
   (OPERATOR_STATUS_COOLDOWN)
   (OPERATOR_STATUS_ACTIVE)
   (OPERATOR_STATUS_TERMINATED)
   (OPERATOR_STATUS_SLASHED))

// ---------------------------------------------------------------------------
//  Token enums
// ---------------------------------------------------------------------------

FC_REFLECT_ENUM(sysio::opp::types::TokenKind,
   (TOKEN_KIND_UNKNOWN)
   (TOKEN_KIND_NATIVE)
   (TOKEN_KIND_ERC20)
   (TOKEN_KIND_ERC721)
   (TOKEN_KIND_ERC1155)
   (TOKEN_KIND_SPL)
   (TOKEN_KIND_SPL_NFT)
   (TOKEN_KIND_LIQ))

// ---------------------------------------------------------------------------
//  Attestation enums
// ---------------------------------------------------------------------------

FC_REFLECT_ENUM(sysio::opp::types::AttestationType,
   (ATTESTATION_TYPE_UNSPECIFIED)
   (ATTESTATION_TYPE_OPERATOR_ACTION)
   (ATTESTATION_TYPE_OPERATORS)
   (ATTESTATION_TYPE_BATCH_OPERATOR_GROUPS)
   (ATTESTATION_TYPE_NODE_OWNER_REG)
   (ATTESTATION_TYPE_SYNDICATE_LIQ)
   (ATTESTATION_TYPE_LIQ_YIELD)
   (ATTESTATION_TYPE_DESYNDICATE_LIQ)
   (ATTESTATION_TYPE_TOKEN_CONFIG)
   (ATTESTATION_TYPE_TOKEN_CONFIG_RESULT)
   (ATTESTATION_TYPE_SYNDICATE_TOKEN)
   (ATTESTATION_TYPE_DESYNDICATE_TOKEN)
   (ATTESTATION_TYPE_DESYNDICATE_TOKEN_CANCEL)
   (ATTESTATION_TYPE_DESYNDICATE_TOKEN_RESULT)
   (ATTESTATION_TYPE_TOKEN_CUSTODY_INCIDENT))

/// Custody enums retain their protobuf spelling at the host ABI boundary.
FC_REFLECT_ENUM(sysio::opp::attestations::TokenAdmission,
   (TOKEN_ADMISSION_UNSPECIFIED)
   (TOKEN_ADMISSION_ENABLED)
   (TOKEN_ADMISSION_DRAIN))

FC_REFLECT_ENUM(sysio::opp::attestations::TokenRiskTier,
   (TOKEN_RISK_TIER_UNSPECIFIED)
   (TOKEN_RISK_TIER_STRICT)
   (TOKEN_RISK_TIER_ISSUER_RISK))

FC_REFLECT_ENUM(sysio::opp::attestations::TokenConfigStatus,
   (TOKEN_CONFIG_STATUS_UNSPECIFIED)
   (TOKEN_CONFIG_STATUS_APPLIED)
   (TOKEN_CONFIG_STATUS_REFUSED))

FC_REFLECT_ENUM(sysio::opp::attestations::TokenConfigRefusal,
   (TOKEN_CONFIG_REFUSAL_NONE)
   (TOKEN_CONFIG_REFUSAL_REVISION_NOT_NEXT)
   (TOKEN_CONFIG_REFUSAL_UNSUPPORTED_TOKEN_PROGRAM)
   (TOKEN_CONFIG_REFUSAL_INVALID_MINT)
   (TOKEN_CONFIG_REFUSAL_MINT_AUTHORITY_PRESENT)
   (TOKEN_CONFIG_REFUSAL_FREEZE_AUTHORITY_PRESENT)
   (TOKEN_CONFIG_REFUSAL_DECIMALS_MISMATCH)
   (TOKEN_CONFIG_REFUSAL_EXCLUDED_MINT)
   (TOKEN_CONFIG_REFUSAL_IDENTITY_CHANGED)
   (TOKEN_CONFIG_REFUSAL_INVALID_VAULT)
   (TOKEN_CONFIG_REFUSAL_INVALID_LIMITS)
   (TOKEN_CONFIG_REFUSAL_INCIDENT_NOT_CLEARABLE)
   (TOKEN_CONFIG_REFUSAL_OUTPOST_NOT_LAUNCHED)
   (TOKEN_CONFIG_REFUSAL_INVALID_RISK_TIER))

FC_REFLECT_ENUM(sysio::opp::attestations::TokenCustodyIncidentKind,
   (TOKEN_CUSTODY_INCIDENT_KIND_UNSPECIFIED)
   (TOKEN_CUSTODY_INCIDENT_KIND_VAULT_FROZEN)
   (TOKEN_CUSTODY_INCIDENT_KIND_SHORTFALL)
   (TOKEN_CUSTODY_INCIDENT_KIND_CONTRADICTION))

FC_REFLECT_ENUM(sysio::opp::attestations::DesyndicateTokenPurpose,
   (DESYNDICATE_TOKEN_PURPOSE_UNSPECIFIED)
   (DESYNDICATE_TOKEN_PURPOSE_WITHDRAWAL)
   (DESYNDICATE_TOKEN_PURPOSE_REFUND))

FC_REFLECT_ENUM(sysio::opp::attestations::DesyndicateTokenStatus,
   (DESYNDICATE_TOKEN_STATUS_UNSPECIFIED)
   (DESYNDICATE_TOKEN_STATUS_PAID)
   (DESYNDICATE_TOKEN_STATUS_CANCELLED))

// ---------------------------------------------------------------------------
//  Nested enums on attestation messages
//
//  protoc-cpp prefixes nested-enum values with the enum type name (e.g.
//  `OperatorAction_ActionType_ACTION_TYPE_UNKNOWN`), so the reflection uses
//  the full prefixed identifier. The string form on `to_string` will carry
//  the prefix too — JSON consumers that want the bare proto value name
//  (e.g. "ACTION_TYPE_SLASH") should strip the `OperatorAction_ActionType_`
//  prefix at their boundary.
// ---------------------------------------------------------------------------

FC_REFLECT_ENUM(sysio::opp::attestations::OperatorAction_ActionType,
   (OperatorAction_ActionType_ACTION_TYPE_UNKNOWN)
   (OperatorAction_ActionType_ACTION_TYPE_DEPOSIT_REQUEST)
   (OperatorAction_ActionType_ACTION_TYPE_WITHDRAW_REQUEST)
   (OperatorAction_ActionType_ACTION_TYPE_WITHDRAW_REMIT)
   (OperatorAction_ActionType_ACTION_TYPE_SLASH))

FC_REFLECT_ENUM(sysio::opp::types::AttestationStatus,
   (ATTESTATION_STATUS_PENDING)
   (ATTESTATION_STATUS_READY)
   (ATTESTATION_STATUS_PROCESSED))

// ---------------------------------------------------------------------------
//  Message channel / depot enums
// ---------------------------------------------------------------------------

FC_REFLECT_ENUM(sysio::opp::types::MessageDirection,
   (MESSAGE_DIRECTION_INBOUND)
   (MESSAGE_DIRECTION_OUTBOUND))

FC_REFLECT_ENUM(sysio::opp::types::MessageStatus,
   (MESSAGE_STATUS_PENDING)
   (MESSAGE_STATUS_READY)
   (MESSAGE_STATUS_PROCESSED)
   (MESSAGE_STATUS_CANCELLED))

FC_REFLECT_ENUM(sysio::opp::types::EnvelopeStatus,
   (ENVELOPE_STATUS_PENDING_DELIVERY)
   (ENVELOPE_STATUS_DELIVERED)
   (ENVELOPE_STATUS_CONFIRMED))

// ---------------------------------------------------------------------------
//  Challenge and dispute enums
// ---------------------------------------------------------------------------

FC_REFLECT_ENUM(sysio::opp::types::DisputeStatus,
   (DISPUTE_STATUS_UNKNOWN)
   (DISPUTE_STATUS_OPEN)
   (DISPUTE_STATUS_RESOLVED))

FC_REFLECT_ENUM(sysio::opp::types::NodeOwnerTier,
   (NODE_OWNER_TIER_UNKNOWN)
   (NODE_OWNER_TIER_T1)
   (NODE_OWNER_TIER_T2)
   (NODE_OWNER_TIER_T3))

FC_REFLECT_ENUM(sysio::opp::debugging::DebugOutpostEndpointsType,
   (DEBUG_OUTPOST_ENDPOINTS_TYPE_UNKNOWN)
   (DEBUG_OUTPOST_ENDPOINTS_TYPE_OUTPOST_ETHEREUM_DEPOT)
   (DEBUG_OUTPOST_ENDPOINTS_TYPE_OUTPOST_SOLANA_DEPOT)
   (DEBUG_OUTPOST_ENDPOINTS_TYPE_DEPOT_OUTPOST_ETHEREUM)
   (DEBUG_OUTPOST_ENDPOINTS_TYPE_DEPOT_OUTPOST_SOLANA));

namespace sysio::opp {
   struct opp {};
}
