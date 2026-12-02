#include <sysio/action.hpp>
#include <sysio/crypto.hpp>
#include <sysio/permission.hpp>

#include "sysio.msig.hpp"

#include <sysio.system/canonical_transaction.hpp>

#include <algorithm>

namespace sysio {

namespace {
/// Marks its actor as the payer of an action's CPU and NET when it is the action's first
/// authorization (see `action::payer()` on the host).
constexpr name payer_permission = "sysio.payer"_n;

/// Returns true if `levels` names some permission level more than once. Sorts its own copy, so the check is
/// O(n log n) and the caller's order is unchanged.
bool has_repeated_level( std::vector<permission_level> levels ) {
   std::sort( levels.begin(), levels.end() );
   return std::adjacent_find( levels.begin(), levels.end() ) != levels.end();
}

/// True once the pending block time is past `expiration`, as the chain's own transaction expiration check decides.
/// The expiration is promoted to a microsecond `time_point`: `expiration < current_time_point()` would instead
/// convert the current time to whole seconds.
bool has_expired(time_point_sec expiration) {
   return time_point(expiration) < current_time_point();
}
}

transaction_header get_trx_header(const char* ptr, size_t sz);
bool trx_is_authorized(const std::vector<permission_level>& approvals, const std::vector<char>& packed_trx);

/// Returns true if `prop` was stored as a chunked proposal (its `packed_transaction` lives
/// in the `propchunks` table). Treats absent / zero `chunk_count` as not chunked.
static bool is_chunked(const multisig::proposal& prop) {
   return prop.chunk_count.has_value() && *prop.chunk_count > 0;
}

/// Reads every row of the `propchunks` table for a chunked proposal and concatenates
/// the chunks in `chunk_index` order. Caller must already know the proposal is chunked
/// (`is_chunked(prop) == true`). Asserts on missing chunks or size mismatch — both
/// indicate corrupted state.
static std::vector<char> read_proposal_chunks(const multisig::proposal& prop, name self, name proposer) {
   const uint32_t n     = *prop.chunk_count;
   const uint32_t total = prop.total_size.has_value() ? *prop.total_size : 0;
   std::vector<char> out;
   out.reserve(total);
   multisig::propchunks chunktable(self, proposer.value);
   for (uint32_t i = 0; i < n; ++i) {
      const auto c = chunktable.get(multisig::propchunk_key{prop.proposal_name.value, i}, "missing proposal chunk");
      out.insert(out.end(), c.data.begin(), c.data.end());
   }
   check(out.size() == total, "chunk reassembly size mismatch");
   return out;
}

/// Returns the fully assembled inner trx for `prop`. **Consumes** `prop` — the caller
/// passes `std::move(prop)` and must not touch `prop.packed_transaction` afterward.
///
/// - Inline proposals: moves the existing blob out of `prop.packed_transaction`, so no
///   copy of the (potentially ~200 KiB) vector is performed.
/// - Chunked proposals: delegates to `read_proposal_chunks` to assemble the blob from
///   the `propchunks` table.
///
/// Used by approve / unapprove / exec, where the proposal is consumed and chunked
/// metadata fields the caller still needs (e.g. chunk_count) should be snapshotted
/// into locals before the std::move at the call site. `getproposal` uses
/// `read_proposal_chunks` directly because it preserves `prop` for return.
static std::vector<char> assemble_packed_trx(multisig::proposal&& prop, name self, name proposer) {
   if (!is_chunked(prop)) {
      return std::move(prop.packed_transaction);
   }
   return read_proposal_chunks(prop, self, proposer);
}

/// Returns the transaction_header for `prop` without reassembling the entire blob: pulls it
/// from `prop.packed_transaction` for non-chunked proposals, or from chunk 0 alone (the header
/// always lives within the first ~80 bytes, well under `proposal_chunk_size`) for chunked
/// proposals. Avoids the cost of reading every chunk just to check expiration / delay_sec.
static transaction_header read_trx_header(const multisig::proposal& prop, name self, name proposer) {
   if (!is_chunked(prop)) {
      return get_trx_header(prop.packed_transaction.data(), prop.packed_transaction.size());
   }
   multisig::propchunks chunktable(self, proposer.value);
   const auto c = chunktable.get(multisig::propchunk_key{prop.proposal_name.value, 0}, "missing proposal chunk 0");
   return get_trx_header(c.data.data(), c.data.size());
}

/// Erases all `propchunks` rows for a chunked proposal. No-op when `chunk_count == 0`.
/// Takes primitives instead of a `proposal&` so the caller can call this AFTER the
/// proposal has been moved into `assemble_packed_trx` — both `exec` and `cancel`
/// only need a small `chunk_count` saved out before the move.
static void erase_proposal_chunks(uint32_t chunk_count, name proposal_name, name self, name proposer) {
   if (chunk_count == 0) return;
   multisig::propchunks chunktable(self, proposer.value);
   for (uint32_t i = 0; i < chunk_count; ++i) {
      chunktable.erase(multisig::propchunk_key{proposal_name.value, i});
   }
}

template<typename Function>
std::vector<permission_level> get_approvals_and_adjust_table(name self, name proposer, name proposal_name, Function&& table_op) {
   multisig::approvals approval_table( self, proposer.value );
   auto ak = multisig::approval_key{proposal_name.value};
   std::vector<permission_level> approvals_vector;
   multisig::invalidations invalidations_table( self );

   if ( approval_table.contains(ak) ) {
      auto app = approval_table.get(ak);
      approvals_vector.reserve( app.provided_approvals.size() );
      for ( const auto& permission : app.provided_approvals ) {
         auto ik = multisig::inval_key{permission.level.actor.value};
         if ( !invalidations_table.contains(ik) ) {
            approvals_vector.push_back(permission.level);
         } else {
            auto inv = invalidations_table.get(ik);
            if ( inv.last_invalidation_time < permission.time ) {
               approvals_vector.push_back(permission.level);
            }
         }
      }
      table_op( approval_table, ak );
   } else {
      multisig::old_approvals old_approval_table( self, proposer.value );
      auto oak = multisig::old_approval_key{proposal_name.value};
      const auto old_approvals_obj = old_approval_table.get( oak, "proposal not found" );
      for ( const auto& permission : old_approvals_obj.provided_approvals ) {
         auto ik = multisig::inval_key{permission.actor.value};
         if ( !invalidations_table.contains(ik) ) {
            approvals_vector.push_back( permission );
         }
      }
      table_op( old_approval_table, oak );
   }
   return approvals_vector;
}

void multisig::propose( name proposer,
                        name proposal_name,
                        std::vector<permission_level> requested,
                        ignore<transaction> trx )
{
   require_auth( proposer );
   // The proposer, not msig, pays the CPU and NET of propose, whose data is the proposed transaction.
   require_auth( permission_level{ proposer, payer_permission } );
   auto& ds = get_datastream();

   const char* trx_pos = ds.pos();
   const transaction proposed_trx = sysiosystem::unpack_canonical_transaction( ds );
   check_action_data_consumed( ds );
   const size_t size = static_cast<size_t>( ds.pos() - trx_pos );

   check( !has_expired(proposed_trx.expiration), "transaction expired" );
   check( proposed_trx.context_free_actions.empty(), "not allowed to `propose` a transaction with context-free actions" );
   check( proposed_trx.transaction_extensions.empty(),
          "not allowed to `propose` a transaction with transaction extensions" );

   proposals proptable( get_self(), proposer.value );
   auto pk = proposal_key{proposal_name.value};
   check( !proptable.contains(pk), "proposal with the same name exists" );

   // `approve` and `unapprove` move one entry at a time, so a level listed once here is never held twice.
   check( !has_repeated_level(requested), "requested approvals must not repeat a permission level" );

   auto packed_requested = pack(requested);
   auto res =  check_transaction_authorization(
         trx_pos, size,
         (const char*)0, 0,
         packed_requested.data(), packed_requested.size()
   );

   check( res > 0, "transaction authorization failed" );

   // Hash the inner trx once at propose time so `approve --proposal-hash` does not need to
   // reassemble chunks on every call. Same value regardless of chunked vs inline storage.
   const sysio::checksum256 trx_hash = sysio::sha256(trx_pos, static_cast<uint32_t>(size));

   if (size <= proposal_chunk_size) {
      // Inline path: small proposal stored as a single `proposal` row exactly as before.
      // External tooling that reads `packed_transaction` directly via `get_table_rows`
      // continues to work for this case.
      std::vector<char> pkd_trans;
      pkd_trans.resize(size);
      memcpy(pkd_trans.data(), trx_pos, size);

      proptable.emplace( proposer, pk, proposal{
         .proposal_name      = proposal_name,
         .packed_transaction = std::move(pkd_trans),
         // Present outer extension holding an empty inner optional, matching upstream's
         // `earliest_exec_time.emplace()`. Nothing reads the distinction: `approve` and
         // `exec` key off the proposed transaction's `delay_sec`, not the extension's
         // shape. It states the row's intent honestly -- a proposal with no deadline yet,
         // rather than one written before deadlines existed -- and the stored bytes are
         // identical either way, since the CDT writes `value_or()` for an absent extension
         // and every read emplaces it back.
         .earliest_exec_time = binary_extension< std::optional<time_point> >{ std::optional<time_point>{} },
         .chunk_count        = uint32_t{0},
         .total_size         = static_cast<uint32_t>(size),
         .trx_hash           = trx_hash,
      });
   } else {
      // Chunked path: split the inner trx across N rows of `propchunks`. The parent
      // `proposal` row carries an empty `packed_transaction` plus the chunk metadata
      // and the precomputed hash; clients use `getproposal` to retrieve the full blob.
      const uint32_t n_chunks = static_cast<uint32_t>((size + proposal_chunk_size - 1) / proposal_chunk_size);

      propchunks chunktable( get_self(), proposer.value );
      for (uint32_t i = 0; i < n_chunks; ++i) {
         const size_t off = static_cast<size_t>(i) * proposal_chunk_size;
         const size_t len = std::min(size - off, proposal_chunk_size);
         std::vector<char> chunk_data;
         chunk_data.resize(len);
         memcpy(chunk_data.data(), trx_pos + off, len);
         chunktable.emplace( proposer, propchunk_key{proposal_name.value, i}, propchunk{
            .proposal_name = proposal_name,
            .chunk_index   = i,
            .data          = std::move(chunk_data),
         });
      }

      proptable.emplace( proposer, pk, proposal{
         .proposal_name      = proposal_name,
         .packed_transaction = {},                       // empty: signals chunked storage
         // Present-with-empty, for the reason given on the inline path above.
         .earliest_exec_time = binary_extension< std::optional<time_point> >{ std::optional<time_point>{} },
         .chunk_count        = n_chunks,
         .total_size         = static_cast<uint32_t>(size),
         .trx_hash           = trx_hash,
      });
   }

   approvals apptable( get_self(), proposer.value );
   std::vector<multisig::approval> req_approvals;
   req_approvals.reserve( requested.size() );
   for ( auto& level : requested ) {
      req_approvals.push_back( multisig::approval{ level, time_point{ microseconds{0} } } );
   }
   apptable.emplace( proposer, approval_key{proposal_name.value}, approvals_info{
      .version = 1,
      .proposal_name = proposal_name,
      .requested_approvals = std::move(req_approvals),
      .provided_approvals = {},
   });
}

void multisig::approve( name proposer, name proposal_name, permission_level level,
                        const sysio::binary_extension<sysio::checksum256>& proposal_hash )
{
   require_auth( level );

   proposals proptable( get_self(), proposer.value );
   auto pk = proposal_key{proposal_name.value};
   // Non-const so we can std::move into `assemble_packed_trx` below.
   auto prop = proptable.get( pk, "proposal not found" );

   if( proposal_hash ) {
      if (is_chunked(prop)) {
         // Chunked proposals have an empty `packed_transaction` field — can't re-hash from
         // it, so use the precomputed `trx_hash` stored at propose time. This avoids the
         // cost of reassembling the chunks on every approve call.
         check( prop.trx_hash.has_value() && *prop.trx_hash == *proposal_hash,
                "hash provided does not match stored proposal trx_hash" );
      } else {
         // Inline proposals: hash the inline blob directly. Same path the contract took
         // before chunked storage was introduced; `assert_sha256` is the chain intrinsic
         // and is the historical hash semantic external tooling depends on.
         assert_sha256( prop.packed_transaction.data(), prop.packed_transaction.size(), *proposal_hash );
      }
   }

   approvals apptable( get_self(), proposer.value );
   auto ak = approval_key{proposal_name.value};
   if ( apptable.contains(ak) ) {
      auto apps = apptable.get(ak);
      auto itr = std::find_if( apps.requested_approvals.begin(), apps.requested_approvals.end(), [&](const multisig::approval& a) { return a.level == level; } );
      check( itr != apps.requested_approvals.end(), "approval is not on the list of requested approvals" );

      apptable.modify( proposer, ak, [&]( auto& a ) {
         a.provided_approvals.push_back( multisig::approval{ level, current_time_point() } );
         a.requested_approvals.erase( std::find_if( a.requested_approvals.begin(), a.requested_approvals.end(), [&](const multisig::approval& ap) { return ap.level == level; } ) );
      });
   } else {
      old_approvals old_apptable( get_self(), proposer.value );
      auto oak = old_approval_key{proposal_name.value};
      auto apps = old_apptable.get( oak, "proposal not found" );

      auto itr = std::find( apps.requested_approvals.begin(), apps.requested_approvals.end(), level );
      check( itr != apps.requested_approvals.end(), "approval is not on the list of requested approvals" );

      old_apptable.modify( proposer, oak, [&]( auto& a ) {
         a.provided_approvals.push_back( level );
         a.requested_approvals.erase( std::find( a.requested_approvals.begin(), a.requested_approvals.end(), level ) );
      });
   }

   // Header parse only needs ~80 bytes — read from the inline blob or chunk 0 to avoid
   // reassembling the entire packed_transaction just to inspect delay_sec/expiration.
   transaction_header trx_header = read_trx_header(prop, get_self(), proposer);

   // Undelayed proposals have no deadline to maintain: `exec` gates them on authorization
   // alone, so the blob reassembly below would be pure cost. This is the common case.
   if( trx_header.delay_sec.value == 0 ) return;

   // The deadline is (re)computed exactly when THIS approval is the one that carries the
   // proposal from unauthorized to authorized -- not merely when no deadline is stored.
   //
   // Recomputing only on an empty deadline is not sufficient, because a stored deadline can
   // outlive the approval set that earned it: `invalidate` voids an approver's approvals
   // wholesale and is O(1) by design, so it never visits proposals and cannot clear their
   // deadlines. An approver could therefore approve to the threshold, invalidate, wait out
   // the delay, and re-approve -- executing immediately against a deadline the current
   // approval set never earned, with no delay window at all.
   //
   // Recomputing on the transition rather than on every approve is what keeps an extra
   // approval from restarting the clock: a blanket recompute would let any requested
   // approver push execution back indefinitely on a proposal that is already authorized.
   auto table_op = [](auto&&, auto&&){};
   const auto approvals_after =
      get_approvals_and_adjust_table(get_self(), proposer, proposal_name, table_op);
   std::vector<permission_level> approvals_before;
   approvals_before.reserve( approvals_after.size() );
   bool this_level_dropped = false;
   for( const auto& approved : approvals_after ) {
      // Drop exactly one instance -- the approval recorded above -- to reconstruct the set
      // as it stood before this action.
      if( !this_level_dropped && approved == level ) {
         this_level_dropped = true;
         continue;
      }
      approvals_before.push_back( approved );
   }

   // The auth recheck needs the full blob. For inline proposals `assemble_packed_trx`
   // moves the existing buffer out of `prop` (no copy); for chunked it reassembles from
   // the propchunks table. `prop` must not be read after this point.
   const auto packed = assemble_packed_trx(std::move(prop), get_self(), proposer);
   if( trx_is_authorized(approvals_after, packed) && !trx_is_authorized(approvals_before, packed) ) {
      proptable.modify( proposer, pk, [&]( auto& p ) {
         p.earliest_exec_time.emplace(time_point{ current_time_point() + sysio::seconds(trx_header.delay_sec.value)});
      });
   }
}

void multisig::unapprove( name proposer, name proposal_name, permission_level level ) {
   require_auth( level );

   approvals apptable( get_self(), proposer.value );
   auto ak = approval_key{proposal_name.value};
   if ( apptable.contains(ak) ) {
      auto apps = apptable.get(ak);
      auto itr = std::find_if( apps.provided_approvals.begin(), apps.provided_approvals.end(), [&](const multisig::approval& a) { return a.level == level; } );
      check( itr != apps.provided_approvals.end(), "no approval previously granted" );
      apptable.modify( proposer, ak, [&]( auto& a ) {
         a.requested_approvals.push_back( multisig::approval{ level, current_time_point() } );
         a.provided_approvals.erase( std::find_if( a.provided_approvals.begin(), a.provided_approvals.end(), [&](const multisig::approval& ap) { return ap.level == level; } ) );
      });
   } else {
      old_approvals old_apptable( get_self(), proposer.value );
      auto oak = old_approval_key{proposal_name.value};
      auto apps = old_apptable.get( oak, "proposal not found" );
      auto itr = std::find( apps.provided_approvals.begin(), apps.provided_approvals.end(), level );
      check( itr != apps.provided_approvals.end(), "no approval previously granted" );
      old_apptable.modify( proposer, oak, [&]( auto& a ) {
         a.requested_approvals.push_back( level );
         a.provided_approvals.erase( std::find( a.provided_approvals.begin(), a.provided_approvals.end(), level ) );
      });
   }

   proposals proptable( get_self(), proposer.value );
   auto pk = proposal_key{proposal_name.value};
   // Non-const so we can std::move into `assemble_packed_trx` below.
   auto prop = proptable.get( pk, "proposal not found" );

   // Same scoping as `approve`: an undelayed proposal carries no deadline to drop.
   if( read_trx_header(prop, get_self(), proposer).delay_sec.value == 0 ) return;

   if( prop.earliest_exec_time.has_value() && prop.earliest_exec_time->has_value() ) {
      auto table_op = [](auto&&, auto&&){};
      // Reassemble for chunked proposals — same cost pattern as approve. For inline
      // proposals this moves the existing buffer out of `prop` rather than copying it.
      // `prop` must not be read after this point.
      const auto packed = assemble_packed_trx(std::move(prop), get_self(), proposer);
      if( !trx_is_authorized(get_approvals_and_adjust_table(get_self(), proposer, proposal_name, table_op), packed) ) {
         // Dropping below the threshold discards the deadline, so the delay is served
         // afresh if the proposal is authorized again. Correctness does not rest on this
         // -- `approve` recomputes on the unauthorized-to-authorized transition either way
         // -- but it keeps the stored row honest for anyone reading it.
         proptable.modify( proposer, pk, [&]( auto& p ) {
            p.earliest_exec_time.emplace();
         });
      }
   }
}

void multisig::cancel( name proposer, name proposal_name, name canceler ) {
   require_auth( canceler );

   proposals proptable( get_self(), proposer.value );
   auto pk = proposal_key{proposal_name.value};
   const auto prop = proptable.get( pk, "proposal not found" );

   if( canceler != proposer ) {
      // Header parse is chunk-aware: pulls from the inline blob if present, otherwise
      // from chunk 0.
      check( has_expired(read_trx_header(prop, get_self(), proposer).expiration), "cannot cancel until expiration" );
   }

   // Snapshot chunk_count before erasing the parent row so chunk cleanup below has the
   // metadata it needs without re-reading the proposal.
   const uint32_t chunk_count = prop.chunk_count.has_value() ? *prop.chunk_count : 0;
   proptable.erase(pk);

   // Free chunk rows so they never outlive the parent proposal. No-op for inline proposals.
   erase_proposal_chunks(chunk_count, proposal_name, get_self(), proposer);

   //remove from new table
   approvals apptable( get_self(), proposer.value );
   auto ak = approval_key{proposal_name.value};
   if ( apptable.contains(ak) ) {
      apptable.erase(ak);
   } else {
      old_approvals old_apptable( get_self(), proposer.value );
      auto oak = old_approval_key{proposal_name.value};
      check( old_apptable.contains(oak), "proposal not found" );
      old_apptable.erase(oak);
   }
}

void multisig::exec( name proposer, name proposal_name, name executer ) {
   require_auth( executer );

   proposals proptable( get_self(), proposer.value );
   auto pk = proposal_key{proposal_name.value};
   // Non-const so we can std::move into `assemble_packed_trx` below.
   auto prop = proptable.get( pk, "proposal not found" );

   // Snapshot the small fields we still need after `prop` is consumed by
   // `assemble_packed_trx`. After the std::move below, `prop` must not be read.
   const auto earliest_exec_time = prop.earliest_exec_time;
   const uint32_t chunk_count    = prop.chunk_count.has_value() ? *prop.chunk_count : 0;

   // Reassemble the inner trx from chunks, or move the inline blob out of `prop`,
   // so we have one contiguous buffer to feed into the deserializer. This is the
   // only place in `exec` that touches the chunked storage layout — everything
   // below operates on `packed`.
   const auto packed = assemble_packed_trx(std::move(prop), get_self(), proposer);

   // Validated here, not only at propose, so rows stored by an earlier contract version are covered.
   const transaction trx = sysiosystem::unpack_canonical_transaction( packed.data(), packed.size() );
   check( !has_expired(trx.expiration), "transaction expired" );
   check( trx.context_free_actions.empty(), "not allowed to `exec` a transaction with context-free actions" );
   check( trx.transaction_extensions.empty(), "not allowed to `exec` a transaction with transaction extensions" );

   auto table_op = [](auto&& table, auto&& key) { table.erase(key); };
   bool ok = trx_is_authorized(get_approvals_and_adjust_table(get_self(), proposer, proposal_name, table_op), packed);
   check( ok, "transaction authorization failed" );

   if ( trx.delay_sec.value > 0 ) {
      // The authorization recheck above establishes that the proposal is authorized NOW,
      // not that it has been authorized for the whole delay. Only `approve` can record the
      // deadline, and only on the approval that made the proposal authorized, so a missing
      // deadline here means the current approval set never crossed the threshold -- the
      // state left behind when `invalidate` voided the approvals that did.
      check( earliest_exec_time.has_value() && earliest_exec_time->has_value(),
             "proposal has not been authorized long enough; approve again to start the delay" );
      check( **earliest_exec_time <= current_time_point(), "too early to execute" );
   }

   for (const auto& act : trx.actions) {
      act.send();
   }

   proptable.erase(pk);
   // Free chunk rows after successful exec — same RAM-cleanup contract as cancel.
   erase_proposal_chunks(chunk_count, proposal_name, get_self(), proposer);
}

void multisig::invalidate( name account ) {
   require_auth( account );
   invalidations inv_table( get_self() );
   auto ik = inval_key{account.value};
   inv_table.upsert( account, ik,
      invalidation{ .account = account, .last_invalidation_time = current_time_point() },
      [&](auto& i) { i.last_invalidation_time = current_time_point(); } );
}

multisig::proposal multisig::getproposal( name proposer, name proposal_name ) {
   // Read-only action: invoked via /v1/chain/send_read_only_transaction. The chain skips
   // `max_action_return_value_size` in read-only context, so we can return arbitrarily
   // large reassembled blobs without bumping any chain limit.
   proposals proptable( get_self(), proposer.value );
   auto prop = proptable.get( proposal_key{proposal_name.value}, "proposal not found" );

   if (is_chunked(prop)) {
      // For chunked proposals the parent row's `packed_transaction` is empty; reassemble
      // the chunks and slot the result in. We use `read_proposal_chunks` directly here
      // (rather than the consume-prop `assemble_packed_trx`) so we can return `prop` by
      // value via NRVO without the moved-from-then-write subtlety that would require.
      prop.packed_transaction = read_proposal_chunks(prop, get_self(), proposer);
   }
   // chunk_count / total_size / trx_hash stay populated so callers can verify what they got.
   return prop;
}

transaction_header get_trx_header(const char* ptr, size_t sz) {
   datastream<const char*> ds = {ptr, sz};
   transaction_header trx_header;
   ds >> trx_header;
   return trx_header;
}

bool trx_is_authorized(const std::vector<permission_level>& approvals, const std::vector<char>& packed_trx) {
   auto packed_approvals = pack(approvals);
   return check_transaction_authorization(
         packed_trx.data(), packed_trx.size(),
         (const char*)0, 0,
         packed_approvals.data(), packed_approvals.size()
   );
}

} /// namespace sysio
