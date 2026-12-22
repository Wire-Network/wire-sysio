#include <sysio/chain_plugin/snapshot_attestation_tracker.hpp>

#include <sysio.system/snapshot_attest_constants.hpp>
#include <sysio/chain/config.hpp>

#include <fc/exception/exception.hpp>
#include <fc/io/datastream.hpp>
#include <fc/io/raw.hpp>

namespace sysio {

std::optional<snapshot_attestation_record>
decode_snapshot_attestation_return_value(const std::vector<char>& return_value) {
   try {
      fc::datastream<const char*>                ds(return_value.data(), return_value.size());
      std::optional<snapshot_attestation_record> record;
      fc::raw::unpack(ds, record);
      return record;
   } catch (const fc::exception&) {
      return std::nullopt;
   }
}

snapshot_attestation_tracker::snapshot_attestation_tracker(uint32_t snapshot_block_num)
   : _snapshot_block_num(snapshot_block_num) {}

void snapshot_attestation_tracker::on_block_start(uint32_t) {
   _pending.reset();
}

void snapshot_attestation_tracker::on_applied_transaction(const chain::transaction_trace& trace) {
   if (_pending || !trace.receipt || trace.except) {
      return;
   }
   const chain::action_name vote_action{sysiosystem::snapshot_attestation::action_votesnaphash};
   for (const chain::action_trace& action : trace.action_traces) {
      if (!action.receipt || action.receiver != chain::config::system_account_name
          || action.act.account != chain::config::system_account_name || action.act.name != vote_action) {
         continue;
      }
      std::optional<snapshot_attestation_record> record =
         decode_snapshot_attestation_return_value(action.return_value);
      if (record && record->block_num == _snapshot_block_num) {
         _pending = std::move(record);
         return;
      }
   }
}

void snapshot_attestation_tracker::on_accepted_block(const chain::signed_block& block, const chain::block_id_type& id) {
   if (!_pending) {
      return;
   }
   // A height finalizes once per branch; a block re-applied after a fork switch carries the same tuple.
   _candidates.insert_or_assign(id, candidate{.block_num = block.block_num(), .record = std::move(*_pending)});
   _pending.reset();
}

void snapshot_attestation_tracker::on_irreversible_block(const chain::signed_block& block,
                                                         const chain::block_id_type& id) {
   const uint32_t block_num = block.block_num();
   if (!_irreversible) {
      if (const auto it = _candidates.find(id); it != _candidates.end()) {
         _irreversible = it->second;
      }
   }
   // Every other candidate at or below an irreversible height was on a fork that lost.
   std::erase_if(_candidates, [block_num](const auto& entry) { return entry.second.block_num <= block_num; });
   if (_irreversible && block.qc_claim.block_num >= _irreversible->block_num) {
      _covered = true;
   }
}

std::optional<snapshot_attestation_record> snapshot_attestation_tracker::attested() const {
   if (!_irreversible || !_covered) {
      return std::nullopt;
   }
   return _irreversible->record;
}

} // namespace sysio
