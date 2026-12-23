#pragma once

#include <sysio/chain/block.hpp>
#include <sysio/chain/trace.hpp>
#include <sysio/chain/types.hpp>

#include <fc/crypto/sha256.hpp>
#include <fc/reflect/reflect.hpp>

#include <map>
#include <optional>
#include <vector>

namespace sysio {

/** Final snapshot-attestation tuple, laid out as the `snap_record` that `sysio::votesnaphash` returns. */
struct snapshot_attestation_record {
   /// Attested snapshot height.
   uint32_t             block_num = 0;
   /// Attested block identifier.
   chain::block_id_type block_id;
   /// Attested snapshot root hash.
   fc::sha256           snapshot_hash;
   /// Block whose vote finalized the tuple.
   uint32_t             attested_at_block = 0;
};

/**
 * Decode a `sysio::votesnaphash` return value, a packed `std::optional<snap_record>`.
 *
 * Returns the record from a vote that finalized a tuple, and nullopt for any other vote or for bytes too short for the
 * layout. Bytes past the record's fields are ignored, as the record may gain trailing fields. The layout is fixed here
 * rather than read from the system ABI, which comes from loaded state.
 */
std::optional<snapshot_attestation_record>
decode_snapshot_attestation_return_value(const std::vector<char>& return_value);

/**
 * Finds the attested tuple for one snapshot height in the action traces of the blocks this node applies.
 *
 * The tuple is the return value of the `sysio::votesnaphash` action that finalized the height. A return value is part
 * of its action receipt digest, so it is consensus data, unlike rows the action writes. It counts only once both hold:
 *   - the block that carries it is irreversible, so a forked-out block never counts;
 *   - an irreversible block's QC claim reaches that block. Applying a block checks its finality_mroot, which covers the
 *     action receipts of every block up to its QC claim, against the receipts this node computed.
 *
 * Feed it the controller's block_start, applied_transaction, accepted_block and irreversible_block signals, replay
 * included. Not thread safe: call it from the thread that emits those signals.
 */
class snapshot_attestation_tracker {
public:
   /** Track the attestation of `snapshot_block_num`. */
   explicit snapshot_attestation_tracker(uint32_t snapshot_block_num);

   /** Discard the tuple of a block that was started but never accepted. */
   void on_block_start(uint32_t block_num);

   /** Take the tuple for the tracked height from a successful transaction of the block being applied. */
   void on_applied_transaction(const chain::transaction_trace& trace);

   /** Assign the tuple taken while applying `block` to that block. */
   void on_accepted_block(const chain::signed_block& block, const chain::block_id_type& id);

   /** Settle tuples of blocks at or below the irreversible block, and note its QC claim. */
   void on_irreversible_block(const chain::signed_block& block, const chain::block_id_type& id);

   /** The tuple, once its block is irreversible and an irreversible block's QC claim reaches that block. */
   std::optional<snapshot_attestation_record> attested() const;

   /** Whether a tuple's block is irreversible but no irreversible block's QC claim reaches it yet. */
   bool awaiting_coverage() const noexcept { return _irreversible && !_covered; }

private:
   /// A tuple taken from an accepted block.
   struct candidate {
      /// Number of the block that carries the tuple.
      uint32_t                    block_num = 0;
      /// The tuple.
      snapshot_attestation_record record;
   };

   /// Height whose attestation is tracked.
   uint32_t                                     _snapshot_block_num = 0;
   /// Tuple taken from the block being applied, until it is accepted or abandoned.
   std::optional<snapshot_attestation_record>   _pending;
   /// Tuples of accepted blocks that are not yet irreversible, keyed by block id; a fork switch can add several.
   std::map<chain::block_id_type, candidate>    _candidates;
   /// Tuple whose block became irreversible.
   std::optional<candidate>                     _irreversible;
   /// Whether an irreversible block's QC claim reaches the block of `_irreversible`.
   bool                                         _covered = false;
};

} // namespace sysio

FC_REFLECT(sysio::snapshot_attestation_record, (block_num)(block_id)(snapshot_hash)(attested_at_block))
