#include <boost/test/unit_test.hpp>

#include <sysio.system/snapshot_attest_constants.hpp>
#include <sysio/chain/config.hpp>
#include <sysio/chain_plugin/snapshot_attestation_tracker.hpp>

#include <fc/bitutil.hpp>
#include <fc/exception/exception.hpp>
#include <fc/io/raw.hpp>

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

using namespace sysio;
using namespace sysio::chain;
namespace snapshot_attest = sysiosystem::snapshot_attestation;

/// Tracked snapshot height.
constexpr uint32_t snapshot_height = 250;
/// Block that carries the finalizing vote in most cases.
constexpr uint32_t vote_block_num = snapshot_height + 1;
/// A different scheduled height.
constexpr uint32_t other_height = snapshot_height * 2;
/// Distinguishes two blocks at one height.
constexpr uint32_t main_fork = 0;
constexpr uint32_t other_fork = 1;

/** Block id that names `block_num`, distinct per fork. */
block_id_type make_block_id(uint32_t block_num, uint32_t fork = main_fork) {
   block_id_type id = fc::sha256::hash(std::to_string(block_num) + "/" + std::to_string(fork));
   id._hash[0] &= 0xffffffff00000000;
   id._hash[0] |= fc::endian_reverse_u32(block_num);
   return id;
}

/** Block `block_num` whose header claims a strong QC on `qc_claim_block_num`. */
signed_block make_block(uint32_t block_num, uint32_t qc_claim_block_num) {
   signed_block block;
   block.previous = make_block_id(block_num - 1);
   block.qc_claim = qc_claim_t{.block_num = qc_claim_block_num, .is_strong_qc = true};
   return block;
}

/** The tuple the system contract returns when it finalizes `block_num`. */
snapshot_attestation_record make_record(uint32_t block_num) {
   return snapshot_attestation_record{
      .block_num         = block_num,
      .block_id          = make_block_id(block_num),
      .snapshot_hash     = fc::sha256::hash(std::to_string(block_num)),
      .attested_at_block = vote_block_num,
   };
}

/** A successful transaction whose one action is `sysio::votesnaphash` returning `return_value`. */
transaction_trace make_vote_trace(std::vector<char> return_value) {
   transaction_trace trace;
   trace.receipt.emplace();
   action_trace& action = trace.action_traces.emplace_back();
   action.receipt.emplace();
   action.receiver     = config::system_account_name;
   action.act.account  = config::system_account_name;
   action.act.name     = action_name{snapshot_attest::action_votesnaphash};
   action.return_value = std::move(return_value);
   return trace;
}

/** A successful transaction whose vote finalizes `record`. */
transaction_trace make_finalizing_vote_trace(const snapshot_attestation_record& record) {
   return make_vote_trace(fc::raw::pack(std::optional<snapshot_attestation_record>{record}));
}

/** Apply block `block_num` on `fork`, with `traces`, as the controller signals it. */
void apply_block(snapshot_attestation_tracker& tracker, uint32_t block_num, uint32_t fork,
                 const std::vector<transaction_trace>& traces) {
   tracker.on_block_start(block_num);
   for (const auto& trace : traces) {
      tracker.on_applied_transaction(trace);
   }
   tracker.on_accepted_block(make_block(block_num, block_num - 1), make_block_id(block_num, fork));
}

/** Make block `block_num` on `fork` irreversible, with a QC claim on `qc_claim_block_num`. */
void make_irreversible(snapshot_attestation_tracker& tracker, uint32_t block_num, uint32_t fork,
                       uint32_t qc_claim_block_num) {
   tracker.on_irreversible_block(make_block(block_num, qc_claim_block_num), make_block_id(block_num, fork));
}

/** Require that `actual` holds exactly `expected`. */
void require_record(const std::optional<snapshot_attestation_record>& actual,
                    const snapshot_attestation_record& expected) {
   BOOST_REQUIRE(actual);
   BOOST_CHECK_EQUAL(actual->block_num, expected.block_num);
   BOOST_CHECK_EQUAL(actual->block_id, expected.block_id);
   BOOST_CHECK_EQUAL(actual->snapshot_hash, expected.snapshot_hash);
   BOOST_CHECK_EQUAL(actual->attested_at_block, expected.attested_at_block);
}

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(snapshot_attestation_tracker_tests)

/** The return value decodes to the record only for a finalizing vote with the full layout. */
BOOST_AUTO_TEST_CASE(decodes_only_a_finalizing_vote) {
   const auto record = make_record(snapshot_height);
   const auto packed = fc::raw::pack(std::optional<snapshot_attestation_record>{record});
   require_record(decode_snapshot_attestation_return_value(packed), record);

   auto extended = packed;
   extended.push_back(1);
   require_record(decode_snapshot_attestation_return_value(extended), record);

   BOOST_CHECK(!decode_snapshot_attestation_return_value(
      fc::raw::pack(std::optional<snapshot_attestation_record>{})));
   BOOST_CHECK(!decode_snapshot_attestation_return_value({}));
   const std::vector<char> truncated(packed.begin(), packed.end() - 1);
   BOOST_CHECK(!decode_snapshot_attestation_return_value(truncated));
}

/** A tuple counts once its block is irreversible and a later irreversible block's QC claim reaches it. */
BOOST_AUTO_TEST_CASE(tuple_counts_once_irreversible_and_covered) {
   snapshot_attestation_tracker tracker(snapshot_height);
   const auto record = make_record(snapshot_height);
   apply_block(tracker, vote_block_num, main_fork, {make_finalizing_vote_trace(record)});
   apply_block(tracker, vote_block_num + 1, main_fork, {});
   apply_block(tracker, vote_block_num + 2, main_fork, {});
   BOOST_CHECK(!tracker.attested());
   BOOST_CHECK(!tracker.awaiting_coverage());

   make_irreversible(tracker, vote_block_num - 1, main_fork, vote_block_num - 2);
   BOOST_CHECK(!tracker.attested());
   BOOST_CHECK(!tracker.awaiting_coverage());

   make_irreversible(tracker, vote_block_num, main_fork, vote_block_num - 1);
   BOOST_CHECK(!tracker.attested());
   BOOST_CHECK(tracker.awaiting_coverage());

   // A QC claim below the tuple's block does not cover it.
   make_irreversible(tracker, vote_block_num + 1, main_fork, vote_block_num - 1);
   BOOST_CHECK(!tracker.attested());
   BOOST_CHECK(tracker.awaiting_coverage());

   make_irreversible(tracker, vote_block_num + 2, main_fork, vote_block_num);
   require_record(tracker.attested(), record);
   BOOST_CHECK(!tracker.awaiting_coverage());
}

/** A tuple from a block that lost a fork never counts, however far irreversibility advances. */
BOOST_AUTO_TEST_CASE(forked_out_tuple_never_counts) {
   snapshot_attestation_tracker tracker(snapshot_height);
   apply_block(tracker, vote_block_num, other_fork, {make_finalizing_vote_trace(make_record(snapshot_height))});
   apply_block(tracker, vote_block_num, main_fork, {});

   make_irreversible(tracker, vote_block_num, main_fork, vote_block_num - 1);
   BOOST_CHECK(!tracker.awaiting_coverage());
   make_irreversible(tracker, vote_block_num + 1, main_fork, vote_block_num);
   BOOST_CHECK(!tracker.attested());
   BOOST_CHECK(!tracker.awaiting_coverage());
}

/** Of two forks that both finalize the height, only the irreversible one supplies the tuple. */
BOOST_AUTO_TEST_CASE(irreversible_fork_supplies_the_tuple) {
   snapshot_attestation_tracker tracker(snapshot_height);
   auto       losing_record  = make_record(snapshot_height);
   losing_record.snapshot_hash = fc::sha256::hash(std::string{"losing fork"});
   const auto winning_record = make_record(snapshot_height);
   apply_block(tracker, vote_block_num, other_fork, {make_finalizing_vote_trace(losing_record)});
   apply_block(tracker, vote_block_num, main_fork, {make_finalizing_vote_trace(winning_record)});

   make_irreversible(tracker, vote_block_num, main_fork, vote_block_num - 1);
   make_irreversible(tracker, vote_block_num + 1, main_fork, vote_block_num);
   require_record(tracker.attested(), winning_record);
}

/** A block re-applied after a fork switch keeps its tuple. */
BOOST_AUTO_TEST_CASE(reapplied_block_keeps_its_tuple) {
   snapshot_attestation_tracker tracker(snapshot_height);
   const auto record = make_record(snapshot_height);
   apply_block(tracker, vote_block_num, main_fork, {make_finalizing_vote_trace(record)});
   apply_block(tracker, vote_block_num, other_fork, {});
   apply_block(tracker, vote_block_num, main_fork, {make_finalizing_vote_trace(record)});

   make_irreversible(tracker, vote_block_num, main_fork, vote_block_num - 1);
   make_irreversible(tracker, vote_block_num + 1, main_fork, vote_block_num);
   require_record(tracker.attested(), record);
}

/** A tuple taken while applying a block that is never accepted is discarded at the next block start. */
BOOST_AUTO_TEST_CASE(abandoned_block_tuple_is_discarded) {
   snapshot_attestation_tracker tracker(snapshot_height);
   tracker.on_block_start(vote_block_num);
   tracker.on_applied_transaction(make_finalizing_vote_trace(make_record(snapshot_height)));
   apply_block(tracker, vote_block_num, main_fork, {});

   make_irreversible(tracker, vote_block_num, main_fork, vote_block_num - 1);
   make_irreversible(tracker, vote_block_num + 1, main_fork, vote_block_num);
   BOOST_CHECK(!tracker.attested());
   BOOST_CHECK(!tracker.awaiting_coverage());
}

/** Only a successful `sysio::votesnaphash` that finalizes the tracked height supplies a tuple. */
BOOST_AUTO_TEST_CASE(ignores_every_other_trace) {
   const auto record = make_record(snapshot_height);
   std::vector<transaction_trace> ignored;

   auto failed = make_finalizing_vote_trace(record);
   failed.except = std::make_shared<fc::exception>();
   ignored.push_back(std::move(failed));

   auto unreceipted = make_finalizing_vote_trace(record);
   unreceipted.receipt.reset();
   ignored.push_back(std::move(unreceipted));

   auto notification = make_finalizing_vote_trace(record);
   notification.action_traces.front().receiver = "alice"_n;
   ignored.push_back(std::move(notification));

   auto other_contract = make_finalizing_vote_trace(record);
   other_contract.action_traces.front().act.account = "alice"_n;
   ignored.push_back(std::move(other_contract));

   auto other_action = make_finalizing_vote_trace(record);
   other_action.action_traces.front().act.name = action_name{snapshot_attest::action_setsnapcfg};
   ignored.push_back(std::move(other_action));

   ignored.push_back(make_vote_trace(fc::raw::pack(std::optional<snapshot_attestation_record>{})));
   ignored.push_back(make_finalizing_vote_trace(make_record(other_height)));
   ignored.push_back(make_vote_trace({}));

   for (const auto& trace : ignored) {
      snapshot_attestation_tracker tracker(snapshot_height);
      apply_block(tracker, vote_block_num, main_fork, {trace});
      make_irreversible(tracker, vote_block_num, main_fork, vote_block_num - 1);
      make_irreversible(tracker, vote_block_num + 1, main_fork, vote_block_num);
      BOOST_CHECK(!tracker.attested());
      BOOST_CHECK(!tracker.awaiting_coverage());
   }

   // The same block with the finalizing vote after the ignored traces supplies the tuple.
   snapshot_attestation_tracker tracker(snapshot_height);
   ignored.push_back(make_finalizing_vote_trace(record));
   apply_block(tracker, vote_block_num, main_fork, ignored);
   make_irreversible(tracker, vote_block_num, main_fork, vote_block_num - 1);
   make_irreversible(tracker, vote_block_num + 1, main_fork, vote_block_num);
   require_record(tracker.attested(), record);
}

/** A vote that finalizes the height as an inline action supplies the tuple like a top-level one. */
BOOST_AUTO_TEST_CASE(inline_vote_supplies_the_tuple) {
   snapshot_attestation_tracker tracker(snapshot_height);
   const auto record = make_record(snapshot_height);
   auto       trace  = make_finalizing_vote_trace(record);
   action_trace outer;
   outer.receipt.emplace();
   outer.receiver    = "alice"_n;
   outer.act.account = "alice"_n;
   outer.act.name    = "relay"_n;
   trace.action_traces.insert(trace.action_traces.begin(), std::move(outer));

   apply_block(tracker, vote_block_num, main_fork, {trace});
   make_irreversible(tracker, vote_block_num, main_fork, vote_block_num - 1);
   make_irreversible(tracker, vote_block_num + 1, main_fork, vote_block_num);
   require_record(tracker.attested(), record);
}

BOOST_AUTO_TEST_SUITE_END()
