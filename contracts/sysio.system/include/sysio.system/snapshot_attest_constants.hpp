#pragma once

#include <cstdint>

/// Snapshot-attestation constants shared by the sysio.system contract and the host code that reads its tables and
/// pushes its actions. Include only headers that both CDT and the host build provide.
namespace sysiosystem::snapshot_attestation {

/// Default distance between attested snapshot heights; small values are intended for tests.
inline constexpr uint32_t default_block_spacing = 25'000;

/** Return whether a snapshot-attestation cadence advances block height. */
constexpr bool is_valid_block_spacing(uint32_t block_spacing) {
   return block_spacing > 0;
}

/** Return whether a block height belongs to the supplied snapshot-attestation cadence. */
constexpr bool is_scheduled_block(uint32_t block_num, uint32_t block_spacing) {
   return is_valid_block_spacing(block_spacing) && block_num > 0
          && block_num % block_spacing == 0;
}

/** Bound verification grace independently of an unverified snapshot's configured cadence. */
constexpr uint32_t snapshot_attestation_grace_blocks(uint32_t block_spacing) {
   return (block_spacing < default_block_spacing ? block_spacing : default_block_spacing) / 2;
}

/// Most recent scheduled heights that may hold pending votes; older heights are closed and their rows purged.
/// Two periods keep a height votable for at least 4x the verification grace above, which already bounds how
/// late an honest attestation is expected.
inline constexpr uint32_t max_pending_vote_heights = 2;

/**
 * Return the lowest height still open for pending votes at `current_block`: the window holds the last
 * `max_pending_vote_heights` scheduled heights at or below it. 64-bit so a large cadence cannot wrap.
 */
constexpr uint64_t pending_vote_floor(uint32_t current_block, uint32_t block_spacing) {
   const uint64_t window_blocks = uint64_t{max_pending_vote_heights} * block_spacing;
   return current_block >= window_blocks ? current_block - window_blocks + 1 : 0;
}

/// Contract error code emitted when a provider's local tuple conflicts with a final record.
inline constexpr uint64_t disagreement_error_code = 9001;

/// Name of the provider vote action.
inline constexpr auto action_votesnaphash = "votesnaphash";

/// Producer permission a provider node signs `votesnaphash` with; the producer links it to that action.
inline constexpr auto permission_snapshot = "snapshot";

/// Name of the snapshot-attestation configuration action.
inline constexpr auto action_setsnapcfg = "setsnpcfg";

/// Name of the final snapshot-attestation record table.
inline constexpr auto table_snaprecords = "snaprecords";

/// Name of the governance-owned snapshot-attestation configuration table.
inline constexpr auto table_snapconfig = "snapconfig";

/// ABI struct stored by the final snapshot-attestation record table.
inline constexpr auto type_snap_record = "snap_record";

/// ABI result type of the provider vote action: the record it writes when it finalizes a tuple, else no value.
inline constexpr auto result_type_votesnaphash = "snap_record?";

/// ABI struct stored by the snapshot-attestation configuration table.
inline constexpr auto type_snap_config = "snap_config";

/// ABI primary-index kind required by the block-number keyed record table.
inline constexpr auto index_type_i64 = "i64";

/// ABI primitive type identifiers used by the final record schema.
namespace abi_type {

/// ABI spelling for an Antelope account or identifier name.
inline constexpr auto name = "name";

/// ABI spelling for a 32-byte checksum.
inline constexpr auto checksum256 = "checksum256";

/// ABI spelling for a 32-bit unsigned integer.
inline constexpr auto uint32 = "uint32";

/// ABI spelling for a 64-bit unsigned integer.
inline constexpr auto uint64 = "uint64";

} // namespace abi_type

/// ABI field identifiers used by host-side table readers.
namespace field {

/// Primary-key field used by a global configuration row.
inline constexpr auto name = "name";

/// Fixed number of distinct producer votes required to attest a tuple.
inline constexpr auto min_providers = "min_providers";

/// Governance-configurable distance between eligible snapshot-attestation heights.
inline constexpr auto block_spacing = "block_spacing";

/// Producer casting a snapshot vote.
inline constexpr auto producer = "producer";

/// Chain block that included the final attestation record.
inline constexpr auto attested_at_block = "attested_at_block";

/// Final tuple block identifier.
inline constexpr auto block_id = "block_id";

/// Final tuple block height.
inline constexpr auto block_num = "block_num";

/// Final snapshot root hash.
inline constexpr auto snapshot_hash = "snapshot_hash";

} // namespace field

} // namespace sysiosystem::snapshot_attestation
