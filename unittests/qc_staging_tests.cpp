/**
 * @file qc_staging_tests.cpp
 * @brief Tests of staged QC signature verification during sync (qc_batch_verifier and the controller staging blocks in
 *        accept_block), and of the producer signature checks staged blocks defer to their chunk.
 *
 * qc_batch_verifier_tests drive the verifier directly with QCs signed by generated finalizer keys: batching rules and
 * the first failing QC. qc_staging_tests sync a second tester from a producing tester's blocks, staging them, and check
 * the chunks, failures (forged QCs and forged producer signatures), finalizer policy changes, flushes and restart.
 */
#include <sysio/chain/controller.hpp>
#include <sysio/chain/fork_database.hpp>
#include <sysio/chain/qc_batch_verifier.hpp>
#include <sysio/testing/tester.hpp>

#include <fc/thread_utils.hpp>
#include <fc-test/log_capture.hpp>

#include <fmt/format.h>

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <atomic>
#include <list>
#include <optional>
#include <string>
#include <vector>

using namespace sysio::chain;
using namespace sysio::testing;

namespace {

/// Finalizers in each policy of the verifier tests.
constexpr size_t policy_finalizers = 4;
/// Vote weight threshold of those policies: three of the four, each of weight one.
constexpr uint64_t policy_threshold = 3;
/// Vote weight of each finalizer.
constexpr uint64_t finalizer_weight = 1;
/// Block number the QCs of the verifier tests claim.
constexpr block_num_type claimed_block_num = 1;

/// Finalizer keys and the policy they form.
struct finalizer_set {
   std::vector<bls_private_key> keys;
   finalizer_policy_ptr         policy;

   explicit finalizer_set(uint32_t generation) {
      std::vector<finalizer_authority> finalizers;
      for (size_t i = 0; i < policy_finalizers; ++i) {
         keys.push_back(bls_private_key::generate());
         finalizers.push_back(finalizer_authority{
            .description = "finalizer" + std::to_string(i), .weight = finalizer_weight,
            .public_key = keys.back().get_public_key()});
      }
      policy = std::make_shared<finalizer_policy>(
         finalizer_policy{.generation = generation, .threshold = policy_threshold, .finalizers = finalizers});
   }

   /// The aggregated signature of `voters` over `message`, with their bits set in a vote bitset.
   std::pair<vote_bitset_t, bls_aggregate_signature> sign(const std::vector<size_t>& voters,
                                                          std::span<const uint8_t> message) const {
      vote_bitset_t votes(policy_finalizers);
      std::optional<bls_aggregate_signature> sig;
      for (size_t v : voters) {
         votes.set(v);
         const bls_signature s = keys.at(v).sign_raw(message);
         if (sig)
            sig->aggregate(s);
         else
            sig.emplace(s);
      }
      return {votes, *sig};
   }

   /// A qc_sig_t of `strong` voters over the strong digest and `weak` voters over the weak digest of `digest`.
   qc_sig_t qc_sig(const digest_type& digest, const std::vector<size_t>& strong,
                   const std::vector<size_t>& weak = {}) const {
      qc_sig_t result;
      std::optional<bls_aggregate_signature> sig;
      if (!strong.empty()) {
         auto [votes, s] = sign(strong, digest.to_uint8_span());
         result.strong_votes = votes;
         sig.emplace(s);
      }
      if (!weak.empty()) {
         const weak_digest_t weak_digest = create_weak_digest(digest);
         auto [votes, s] = sign(weak, weak_digest);
         result.weak_votes = votes;
         if (sig)
            sig->aggregate(s);
         else
            sig.emplace(s);
      }
      result.sig = *sig;
      return result;
   }
};

/// The voters of a strong QC: three of the four finalizers.
const std::vector<size_t> strong_voters = {0, 1, 2};
/// Another set of strong voters, with a different aggregated key.
const std::vector<size_t> other_voters  = {1, 2, 3};

using qc_check_t = qc_batch_verifier::qc_check_t;
using fc::crypto::signing_purpose;

/// A finality digest unlike any other the tests make.
digest_type random_digest() {
   static std::atomic<uint64_t> n{0};
   return fc::sha256::hash(std::to_string(++n));
}

/// The QC check of a strong QC by `voters` of `set` over a new digest.
qc_check_t strong_check(const finalizer_set& set, const std::vector<size_t>& voters = strong_voters) {
   const digest_type digest = random_digest();
   return {.qc       = qc_t{.block_num = claimed_block_num, .active_policy_sig = set.qc_sig(digest, voters),
                            .pending_policy_sig = {}},
           .policies = finalizer_policies_t{.finality_digest = digest, .active_finalizer_policy = set.policy,
                                            .pending_finalizer_policy = {}}};
}

/// A strong QC check whose signature is valid for another digest than the one it claims.
qc_check_t forged_check(const finalizer_set& set) {
   qc_check_t check = strong_check(set);
   check.qc.active_policy_sig.sig = strong_check(set).qc.active_policy_sig.sig;
   return check;
}

/// A QC check with weak votes.
qc_check_t weak_check(const finalizer_set& set) {
   const digest_type digest = random_digest();
   qc_check_t check{.qc       = qc_t{.block_num = claimed_block_num, .active_policy_sig = set.qc_sig(digest, {0, 1}, {2}),
                                     .pending_policy_sig = {}},
                    .policies = {.finality_digest = digest, .active_finalizer_policy = set.policy,
                                 .pending_finalizer_policy = {}}};
   BOOST_REQUIRE(check.qc.is_weak());
   return check;
}

/// A strong QC check carrying votes on a pending policy too.
qc_check_t pending_policy_check(const finalizer_set& active, const finalizer_set& pending) {
   const digest_type digest = random_digest();
   qc_check_t check{.qc       = qc_t{.block_num = claimed_block_num, .active_policy_sig = active.qc_sig(digest, strong_voters),
                                     .pending_policy_sig = pending.qc_sig(digest, strong_voters)},
                    .policies = {.finality_digest = digest, .active_finalizer_policy = active.policy,
                                 .pending_finalizer_policy = pending.policy}};
   BOOST_REQUIRE(check.qc.is_strong());
   return check;
}

/// A thread pool for verifiers to check QCs on, and the verifiers, which it stops before they are destroyed.
struct verifier_env {
   struct pool_tag;
   fc::named_thread_pool<pool_tag> pool;
   std::list<qc_batch_verifier>    verifiers;

   explicit verifier_env(uint16_t threads = 2) {
      pool.start(threads, [](const fc::exception& e) { elog("QC batch test pool: {}", e.to_detail_string()); });
   }
   ~verifier_env() { pool.stop(); }

   qc_batch_verifier& make_verifier(uint32_t max_batch_size, uint16_t workers = 1) {
      return verifiers.emplace_back(max_batch_size, pool.get_executor(), workers);
   }
};

/// The first QC of `checks` that fails, waiting for the checks.
std::optional<size_t> verify(qc_batch_verifier& v, std::vector<qc_check_t> checks) {
   return v.start(std::move(checks)).get();
}

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(qc_batch_verifier_tests)

/// Consecutive strong-only QCs whose voters aggregate to one key are checked together, at most max_batch_size at a
/// time. QCs with other voters, with weak votes or with a pending policy are checked on their own.
BOOST_AUTO_TEST_CASE(batching_rules) try {
   verifier_env env;
   constexpr uint32_t max_batch = 3;
   qc_batch_verifier& v = env.make_verifier(max_batch);
   const finalizer_set active(1);
   const finalizer_set pending(2);

   // 4 same-key QCs (a batch of 3, then 1 alone), one with other voters, one weak, one with a pending policy, then 2
   // same-key QCs (a batch of 2)
   std::vector<qc_check_t> checks;
   for (int i = 0; i < 4; ++i)
      checks.push_back(strong_check(active));
   checks.push_back(strong_check(active, other_voters));
   checks.push_back(weak_check(active));
   checks.push_back(pending_policy_check(active, pending));
   checks.push_back(strong_check(active));
   checks.push_back(strong_check(active));

   BOOST_CHECK(!verify(v, checks));
   const qc_batch_metrics m = v.metrics();
   BOOST_CHECK_EQUAL(m.qcs_verified, checks.size());
   BOOST_CHECK_EQUAL(m.qcs_failed, 0u);
   BOOST_CHECK_EQUAL(m.batches, 2u);
   BOOST_CHECK_EQUAL(m.batched_qcs, 5u);
   BOOST_CHECK_EQUAL(m.unbatched_qcs, 4u);
   BOOST_CHECK_EQUAL(m.batch_failures, 0u);
} FC_LOG_AND_RETHROW()

/// A forged QC inside a batch fails the batch; checking its QCs one at a time finds it. verify() returns the first
/// failing QC, however many fail.
BOOST_AUTO_TEST_CASE(first_failing_qc) try {
   verifier_env env;
   qc_batch_verifier& v = env.make_verifier(qc_batch_config::default_max_batch_size, 2);
   const finalizer_set active(1);

   std::vector<qc_check_t> checks;
   for (int i = 0; i < 8; ++i)
      checks.push_back(strong_check(active));
   checks[5] = forged_check(active);
   BOOST_CHECK(verify(v, checks) == std::optional<size_t>{5});
   qc_batch_metrics m = v.metrics();
   BOOST_CHECK_EQUAL(m.batches, 1u);
   BOOST_CHECK_EQUAL(m.batch_failures, 1u);
   BOOST_CHECK_EQUAL(m.qcs_failed, 1u);
   BOOST_CHECK_EQUAL(m.qcs_verified, 7u);

   checks[2] = forged_check(active);
   BOOST_CHECK(verify(v, checks) == std::optional<size_t>{2});

   // alone, and first
   const std::vector<qc_check_t> alone{forged_check(active)};
   BOOST_CHECK(verify(v, alone) == std::optional<size_t>{0});
   BOOST_CHECK(!verify(v, {}));
} FC_LOG_AND_RETHROW()

/// Many QCs on several workers: every batch is checked once, and all pass.
BOOST_AUTO_TEST_CASE(parallel_workers) try {
   constexpr uint16_t threads    = 4;
   constexpr size_t   qc_count   = 300;
   constexpr uint32_t max_batch  = 8;
   verifier_env env(threads);
   qc_batch_verifier& v = env.make_verifier(max_batch, threads);
   const finalizer_set active(1);
   std::vector<qc_check_t> checks;
   for (size_t i = 0; i < qc_count; ++i)
      checks.push_back(strong_check(active));

   BOOST_CHECK(!verify(v, checks));
   const qc_batch_metrics m = v.metrics();
   BOOST_CHECK_EQUAL(m.qcs_verified, qc_count);
   BOOST_CHECK_EQUAL(m.batches, (qc_count + max_batch - 1) / max_batch);
   BOOST_CHECK_EQUAL(m.batched_qcs, qc_count);
} FC_LOG_AND_RETHROW()

/// Checks started together run at once and each reports its own first failure.
BOOST_AUTO_TEST_CASE(concurrent_starts) try {
   verifier_env env(2);
   qc_batch_verifier& v = env.make_verifier(qc_batch_config::default_max_batch_size, 2);
   const finalizer_set active(1);
   std::vector<qc_check_t> good, bad;
   for (int i = 0; i < 10; ++i) {
      good.push_back(strong_check(active));
      bad.push_back(strong_check(active));
   }
   bad[7] = forged_check(active);
   auto good_verdict = v.start(good);
   auto bad_verdict  = v.start(bad);
   BOOST_CHECK(!good_verdict.get());
   BOOST_CHECK(bad_verdict.get() == std::optional<size_t>{7});
   BOOST_CHECK_EQUAL(v.metrics().qcs_verified, good.size() + bad.size() - 1);
} FC_LOG_AND_RETHROW()

/// A batch size of one checks every QC on its own; invalid settings are refused.
BOOST_AUTO_TEST_CASE(batch_size_one_and_settings) try {
   verifier_env env;
   qc_batch_verifier& v = env.make_verifier(1);
   const finalizer_set active(1);
   const std::vector<qc_check_t> checks{strong_check(active), strong_check(active)};
   BOOST_CHECK(!verify(v, checks));
   BOOST_CHECK_EQUAL(v.metrics().batches, 0u);
   BOOST_CHECK_EQUAL(v.metrics().unbatched_qcs, 2u);

   BOOST_CHECK_THROW(env.make_verifier(0), misc_exception);
   BOOST_CHECK_THROW(env.make_verifier(qc_batch_config::max_batch_size_limit + 1), misc_exception);
   BOOST_CHECK_THROW(env.make_verifier(1, 0), misc_exception);
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()

namespace {

/// Finalizer keys of the producing chain: two policies of four.
constexpr size_t chain_finalizer_keys = 8;
/// Finalizers in each policy of the producing chain.
constexpr size_t chain_policy_size = 4;
/// Index of the first key of the second policy of the producing chain.
constexpr size_t second_policy_first_key = 4;
/// Blocks the producing chain adds after activating Savanna, enough for many QCs and a few full batches.
constexpr uint32_t chain_extra_blocks = 150;
/// Blocks produced after a finalizer policy change, enough for it to become pending and then active.
constexpr uint32_t policy_change_blocks = 60;
/// QC workers of the syncing nodes.
constexpr uint16_t sync_workers = 1;
/// Batch size of the tests that fill small chunks.
constexpr uint32_t small_batch = 4;
/// Blocks produced after a producer schedule change: enough for it to become active and its producers to take turns.
constexpr uint32_t rotation_blocks = 6 * config::producer_repetitions;

/// A producing chain whose own finalizers vote, so its blocks carry QCs.
struct producing_chain {
   tester                 producer;
   finalizer_keys<tester> fin_keys{producer, chain_finalizer_keys, chain_policy_size};

   producing_chain() {
      fin_keys.activate_savanna(0);
      produce_voted_blocks(chain_extra_blocks);
   }

   /// Produces `count` blocks, each voted on, so each claims a new QC.
   void produce_voted_blocks(uint32_t count) {
      for (uint32_t i = 0; i < count; ++i)
         producer.produce_block();
   }

   /// Switches to the second finalizer policy and produces until it is active.
   void change_finalizer_policy() {
      fin_keys.set_finalizer_policy(second_policy_first_key);
      produce_voted_blocks(policy_change_blocks);
   }

   /// The blocks after genesis, in order.
   std::vector<signed_block_ptr> blocks() const {
      std::vector<signed_block_ptr> result;
      for (uint32_t n = 2; n <= producer.control->head().block_num(); ++n)
         result.push_back(producer.control->fetch_block_by_number(n));
      return result;
   }
};

/// Index in `blocks` of the first block carrying a QC at or after `from`.
size_t first_with_qc(const std::vector<signed_block_ptr>& blocks, size_t from = 0) {
   for (size_t i = from; i < blocks.size(); ++i) {
      if (blocks[i]->qc)
         return i;
   }
   BOOST_FAIL("no block carries a QC");
   return blocks.size();
}

/// Number of blocks in `blocks` carrying a QC.
size_t count_with_qc(const std::vector<signed_block_ptr>& blocks) {
   return std::count_if(blocks.begin(), blocks.end(), [](const auto& b) { return b->qc.has_value(); });
}

/// `b` with the aggregated signature of its active-policy QC replaced by that of `donor`'s QC: a well-formed QC whose
/// signature is valid, but for another block. The block id and producer signature do not cover the QC, so they stay
/// valid.
signed_block_ptr forge_qc(const signed_block_ptr& b, const signed_block_ptr& donor) {
   BOOST_REQUIRE(b->qc && donor->qc);
   auto m = b->clone();
   m->qc->active_policy_sig.sig = donor->qc->active_policy_sig.sig;
   signed_block_ptr forged = signed_block::create_signed_block(std::move(m));
   BOOST_REQUIRE(forged->calculate_id() == b->calculate_id());
   return forged;
}

/// `b` with its producer signatures replaced by `signatures`. The block id does not cover the producer signatures, so
/// it stays valid.
signed_block_ptr with_producer_signatures(const signed_block_ptr& b, std::vector<signature_type> signatures) {
   auto m = b->clone();
   m->producer_signatures = std::move(signatures);
   signed_block_ptr resigned = signed_block::create_signed_block(std::move(m));
   BOOST_REQUIRE(resigned->calculate_id() == b->calculate_id());
   return resigned;
}

/// `b` with its producer signature replaced by one over its id from a new key, which no producer holds: a well-formed
/// signature that recovers to the wrong key.
signed_block_ptr forge_producer_signature(const signed_block_ptr& b) {
   return with_producer_signatures(b, {private_key_type::generate().sign(b->calculate_id(), signing_purpose::message)});
}

/// Index in `blocks` of the first block carrying no QC at or after `from`.
size_t first_without_qc(const std::vector<signed_block_ptr>& blocks, size_t from) {
   for (size_t i = from; i < blocks.size(); ++i) {
      if (!blocks[i]->qc)
         return i;
   }
   BOOST_FAIL("every block carries a QC");
   return blocks.size();
}

/// A node that syncs a producing chain from genesis. Every block the tests produce, dated from the tester genesis, is
/// old enough to stage under the default settings.
struct syncing_node {
   fc::temp_directory      dir;
   controller::config      config;
   genesis_state           genesis;
   std::unique_ptr<tester> chain;

   /// @param batch the staged QC verification settings
   /// @param workers QC checks run at once: the chain thread pool is sized to give that many
   explicit syncing_node(const qc_batch_config& batch = {}, uint16_t workers = sync_workers) {
      std::tie(config, genesis) = base_tester::default_config(dir);
      config.qc_batch               = batch;
      config.chain_thread_pool_size = workers + qc_batch_config::chain_threads_kept_free;
      chain = std::make_unique<tester>(config, genesis);
      chain->do_check_for_votes(false);
   }

   controller& control() { return *chain->control; }

   /// Accepts `b` with more sync blocks due after it, so it is staged if old enough.
   fork_db_add_t stage(const signed_block_ptr& b) {
      return control().accept_block(b->calculate_id(), b, fc::time_point(), true).add_result;
   }

   void stage(const std::vector<signed_block_ptr>& blocks, size_t from, size_t to) {
      for (size_t i = from; i < to; ++i)
         stage(blocks[i]);
   }

   /// Accepts and applies `b` as without staging, which first adds whatever is staged; applies until nothing is left,
   /// as one apply may stop early (e.g. while sys-vm-oc compiles).
   void push(const signed_block_ptr& b) {
      chain->push_block(b);
      chain->apply_blocks();
   }

   void push(const std::vector<signed_block_ptr>& blocks, size_t from, size_t to) {
      for (size_t i = from; i < to; ++i)
         push(blocks[i]);
   }

   bool in_fork_db(const signed_block_ptr& b) { return control().block_exists(b->calculate_id()); }

   uint32_t lib() { return control().fork_db_root().block_num(); }
};

/// Settings with the default minimum age and `max_batch_size`.
qc_batch_config batch_of(uint32_t max_batch_size) {
   return qc_batch_config{.max_batch_size = max_batch_size, .min_block_age = qc_batch_config::default_min_block_age};
}

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(qc_staging_tests)

/// Staged blocks stay out of the fork database until their chunk's QCs are checked, while later chunks are staged and
/// checked; chunks are added in order, and at most qc_batch_config::chunks_checking_per_worker per QC worker wait to be.
/// A staged sync ends
/// where a node checking every QC as it accepts its block ends, with the same state, and every QC is checked exactly
/// once.
BOOST_AUTO_TEST_CASE(staged_sync_matches_checking_on_accept) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t chunk = qc_batch_config::default_max_batch_size;
   const size_t past_limit = (qc_batch_config::chunks_checking_per_worker * sync_workers + 1) * chunk;
   BOOST_REQUIRE_GT(blocks.size(), past_limit + 1);

   syncing_node baseline;
   baseline.push(blocks, 0, blocks.size());

   syncing_node node;
   size_t added = 0; // blocks[0, added) are in the fork database
   for (size_t i = 0; i < blocks.size(); ++i) {
      const fork_db_add_t r = node.stage(blocks[i]);
      BOOST_REQUIRE(r == fork_db_add_t::staged);
      while (added <= i && node.in_fork_db(blocks[added]))
         ++added;
      BOOST_REQUIRE(added > i || !node.in_fork_db(blocks[i])); // added in order: none past a block still staged
      if (i + 1 == past_limit) // the chunk past the limit waited for the first chunk
         BOOST_CHECK_GE(added, chunk);
   }
   BOOST_CHECK(!node.in_fork_db(blocks.back())); // its chunk is not full yet, or not checked
   BOOST_CHECK(node.control().commit_staged_blocks().add_result == fork_db_add_t::appended_to_head);
   BOOST_CHECK(node.in_fork_db(blocks.back()));
   BOOST_CHECK(node.control().commit_staged_blocks().add_result == fork_db_add_t::duplicate); // nothing staged
   node.chain->apply_blocks();

   BOOST_CHECK_EQUAL(node.control().head().id(), baseline.control().head().id());
   BOOST_CHECK_EQUAL(node.lib(), baseline.lib());
   BOOST_CHECK(node.control().calculate_integrity_hash() == baseline.control().calculate_integrity_hash());
   const qc_batch_metrics m = node.control().qc_batch_metrics();
   BOOST_CHECK_EQUAL(m.qcs_verified, count_with_qc(blocks));
   BOOST_CHECK_EQUAL(m.qcs_failed, 0u);
   BOOST_CHECK_GT(m.batches, 0u);
   BOOST_CHECK_EQUAL(m.batched_qcs + m.unbatched_qcs, count_with_qc(blocks));
   BOOST_CHECK_EQUAL(baseline.control().qc_batch_metrics().qcs_verified, 0u);
} FC_LOG_AND_RETHROW()

/// An accept without staging adds the staged blocks first; so does staging a block that does not extend them, which
/// here does not link.
BOOST_AUTO_TEST_CASE(flushes_before_other_blocks) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   constexpr size_t staged_count = 5;

   syncing_node node;
   node.stage(blocks, 0, staged_count);
   BOOST_REQUIRE(!node.in_fork_db(blocks[0]));
   node.push(blocks[staged_count]);
   BOOST_CHECK(node.in_fork_db(blocks[0]));
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks[staged_count]->calculate_id());

   node.stage(blocks, staged_count + 1, staged_count + 3);
   BOOST_CHECK(node.stage(blocks[staged_count + 1]) == fork_db_add_t::staged); // staged already, not added
   const block_id_type fork_db_head_before = node.control().fork_db_head().id();
   BOOST_CHECK(node.stage(blocks[staged_count + 4]) == fork_db_add_t::failure);   // skips a block: unlinkable
   BOOST_CHECK(node.in_fork_db(blocks[staged_count + 2]));                         // added before it
   // the fork database head moves though the block itself failed, which net_plugin checks to have them applied
   BOOST_CHECK(node.control().fork_db_head().id() != fork_db_head_before);
   BOOST_CHECK_EQUAL(node.control().fork_db_head().id(), blocks[staged_count + 2]->calculate_id());
} FC_LOG_AND_RETHROW()

/// A block too young to stage is accepted as without staging, its QC checked as it is accepted.
BOOST_AUTO_TEST_CASE(young_blocks_are_not_staged) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   syncing_node node(qc_batch_config{.max_batch_size = qc_batch_config::default_max_batch_size,
                                     .min_block_age  = fc::microseconds::maximum()});
   const size_t first_qc = first_with_qc(blocks);
   for (size_t i = 0; i <= first_qc; ++i)
      BOOST_CHECK(node.stage(blocks[i]) != fork_db_add_t::staged);
   BOOST_CHECK(node.in_fork_db(blocks[first_qc]));
   BOOST_CHECK_EQUAL(node.control().qc_batch_metrics().qcs_verified, 0u);
} FC_LOG_AND_RETHROW()

/// A forged QC among staged blocks: the blocks before its block are added, its block and the rest are dropped and the
/// commit throws. Its block never enters the fork database, and its honest copy, with the same id, syncs after.
BOOST_AUTO_TEST_CASE(forged_qc_drops_its_block_and_the_rest) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t bad = first_with_qc(blocks, blocks.size() / 2);
   const signed_block_ptr forged = forge_qc(blocks[bad], blocks[first_with_qc(blocks, bad + 1)]);
   constexpr size_t after = 3;

   syncing_node node(batch_of(qc_batch_config::max_batch_size_limit)); // one chunk holds them all
   node.stage(blocks, 0, bad);
   BOOST_REQUIRE(node.stage(forged) == fork_db_add_t::staged);
   node.stage(blocks, bad + 1, bad + 1 + after);
   BOOST_CHECK_THROW(node.control().commit_staged_blocks(), invalid_qc_signature);
   BOOST_CHECK(node.in_fork_db(blocks[bad - 1]));
   BOOST_CHECK(!node.in_fork_db(blocks[bad]));
   BOOST_CHECK(!node.in_fork_db(blocks[bad + after]));
   BOOST_CHECK(!node.control().commit_staged_blocks().block); // the rest were dropped
   BOOST_CHECK_EQUAL(node.control().qc_batch_metrics().qcs_failed, 1u);

   node.chain->apply_blocks();
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks[bad]->previous);
   node.push(blocks, bad, blocks.size());
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks.back()->calculate_id());
   BOOST_CHECK_GT(node.lib(), blocks[bad]->block_num());
   const signed_block_ptr logged = node.control().fetch_block_by_number(blocks[bad]->block_num());
   BOOST_REQUIRE(logged && logged->qc);
   BOOST_CHECK(logged->qc->active_policy_sig.sig.equal(blocks[bad]->qc->active_policy_sig.sig));
} FC_LOG_AND_RETHROW()

/// A forged QC fails the accept that adds its chunk, once its checks finish or, at the latest, when the chunks after it
/// fill the queue: the accept throws, the blocks before the forged one are added, and the blocks after it are dropped,
/// the chunks being checked after its own included.
BOOST_AUTO_TEST_CASE(forged_qc_fails_the_accept_that_adds_its_chunk) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t bad = first_with_qc(blocks, blocks.size() / 2);
   const signed_block_ptr forged = forge_qc(blocks[bad], blocks[first_with_qc(blocks, bad + 1)]);
   const size_t chunk = small_batch;
   auto block_at = [&](size_t i) { return i == bad ? forged : blocks[i]; };

   syncing_node node(batch_of(small_batch));
   // the forged block's chunk, then enough chunks to force its checks to be awaited, at most
   const size_t last = bad - bad % chunk + (qc_batch_config::chunks_checking_per_worker * sync_workers + 1) * chunk;
   BOOST_REQUIRE_LT(last, blocks.size());
   size_t threw_at = blocks.size();
   for (size_t i = 0; i < last && threw_at == blocks.size(); ++i) {
      try {
         node.stage(block_at(i));
      } catch (const invalid_qc_signature&) {
         threw_at = i;
      }
   }
   BOOST_REQUIRE_LT(threw_at, last);
   BOOST_CHECK_GE(threw_at, bad - bad % chunk + chunk - 1); // not before the forged block's chunk was full
   BOOST_CHECK(node.in_fork_db(blocks[bad - 1]));          // in an earlier chunk, or before it in its chunk
   BOOST_CHECK(!node.in_fork_db(blocks[bad]));
   BOOST_CHECK(!node.in_fork_db(blocks[threw_at]));
   BOOST_CHECK(!node.control().commit_staged_blocks().block); // the rest were dropped
} FC_LOG_AND_RETHROW()

/// A staged block's producer signature is not checked as the block is staged but with its chunk, on the thread pool.
/// A forged one: the block stages, then the commit adds the blocks before it, drops it and the rest, and throws
/// wrong_signing_key. It never enters the fork database, and its honest copy, with the same id, syncs after.
BOOST_AUTO_TEST_CASE(forged_producer_signature_drops_its_block_and_the_rest) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t bad = first_with_qc(blocks, blocks.size() / 2);
   constexpr size_t after = 3;
   BOOST_REQUIRE_LT(bad + after, blocks.size());

   syncing_node node(batch_of(qc_batch_config::max_batch_size_limit)); // one chunk holds them all
   node.stage(blocks, 0, bad);
   BOOST_REQUIRE(node.stage(forge_producer_signature(blocks[bad])) == fork_db_add_t::staged); // not checked yet
   node.stage(blocks, bad + 1, bad + 1 + after);
   {
      // what is thrown shows only the check's message, so the failed block is named in the log
      fc::test::log_capture logs;
      BOOST_CHECK_THROW(node.control().commit_staged_blocks(), wrong_signing_key);
      const std::string named = fmt::format("producer signatures of staged block {} {} failed their check",
                                            blocks[bad]->block_num(), blocks[bad]->calculate_id());
      BOOST_CHECK_MESSAGE(logs.text().find(named) != std::string::npos, logs.text());
   }
   BOOST_CHECK(node.in_fork_db(blocks[bad - 1]));
   BOOST_CHECK(!node.in_fork_db(blocks[bad]));
   BOOST_CHECK(!node.in_fork_db(blocks[bad + after]));
   BOOST_CHECK(!node.control().commit_staged_blocks().block); // the rest were dropped
   BOOST_CHECK_EQUAL(node.control().qc_batch_metrics().qcs_failed, 0u); // its QC is sound

   node.chain->apply_blocks();
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks[bad]->previous);
   node.push(blocks, bad, blocks.size());
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks.back()->calculate_id());
   BOOST_CHECK_GT(node.lib(), blocks[bad]->block_num());
   const signed_block_ptr logged = node.control().fetch_block_by_number(blocks[bad]->block_num());
   BOOST_REQUIRE(logged);
   BOOST_CHECK(logged->producer_signatures == blocks[bad]->producer_signatures);
} FC_LOG_AND_RETHROW()

/// The producer signatures of every staged block are checked, not only of the blocks carrying a QC.
BOOST_AUTO_TEST_CASE(forged_producer_signature_of_a_block_without_qc) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t bad = first_without_qc(blocks, 1);
   BOOST_REQUIRE_LT(bad + 1, blocks.size());

   syncing_node node(batch_of(qc_batch_config::max_batch_size_limit));
   node.stage(blocks, 0, bad);
   BOOST_REQUIRE(node.stage(forge_producer_signature(blocks[bad])) == fork_db_add_t::staged);
   node.stage(blocks[bad + 1]);
   BOOST_CHECK_THROW(node.control().commit_staged_blocks(), wrong_signing_key);
   BOOST_CHECK(node.in_fork_db(blocks[bad - 1]));
   BOOST_CHECK(!node.in_fork_db(blocks[bad]));
   BOOST_CHECK(!node.in_fork_db(blocks[bad + 1]));
} FC_LOG_AND_RETHROW()

/// With a forged producer signature and a forged QC in one chunk, the earlier block decides what is thrown and where
/// adding stops; a block with both forged is laid to its signature.
BOOST_AUTO_TEST_CASE(earliest_failed_check_decides) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t first  = first_with_qc(blocks, blocks.size() / 2);
   const size_t second = first_with_qc(blocks, first + 1);
   const signed_block_ptr& donor = blocks[first_with_qc(blocks, second + 1)];

   // stages blocks[0, second] in one chunk, `at_first` and `at_second` in place of blocks[first] and blocks[second],
   // and commits them: blocks[first - 1] must be added and blocks[first] not
   auto commit_with = [&](const signed_block_ptr& at_first, const signed_block_ptr& at_second, auto expect_throw) {
      syncing_node node(batch_of(qc_batch_config::max_batch_size_limit));
      node.stage(blocks, 0, first);
      node.stage(at_first);
      node.stage(blocks, first + 1, second);
      node.stage(at_second);
      expect_throw(node.control());
      BOOST_CHECK(node.in_fork_db(blocks[first - 1]));
      BOOST_CHECK(!node.in_fork_db(blocks[first]));
      BOOST_CHECK(!node.in_fork_db(blocks[second]));
      BOOST_CHECK(!node.control().commit_staged_blocks().block); // the rest were dropped
   };
   commit_with(forge_producer_signature(blocks[first]), forge_qc(blocks[second], donor),
               [](controller& c) { BOOST_CHECK_THROW(c.commit_staged_blocks(), wrong_signing_key); });
   commit_with(forge_qc(blocks[first], donor), forge_producer_signature(blocks[second]),
               [](controller& c) { BOOST_CHECK_THROW(c.commit_staged_blocks(), invalid_qc_signature); });
   commit_with(forge_producer_signature(forge_qc(blocks[first], donor)), blocks[second],
               [](controller& c) { BOOST_CHECK_THROW(c.commit_staged_blocks(), wrong_signing_key); });
} FC_LOG_AND_RETHROW()

/// A forged producer signature fails the accept that adds its chunk, as a forged QC does: once its chunk's checks
/// finish or, at the latest, when the chunks after it fill the queue.
BOOST_AUTO_TEST_CASE(forged_producer_signature_fails_the_accept_that_adds_its_chunk) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t bad = blocks.size() / 2;
   const signed_block_ptr forged = forge_producer_signature(blocks[bad]);
   const size_t chunk = small_batch;
   auto block_at = [&](size_t i) { return i == bad ? forged : blocks[i]; };

   syncing_node node(batch_of(small_batch));
   const size_t last = bad - bad % chunk + (qc_batch_config::chunks_checking_per_worker * sync_workers + 1) * chunk;
   BOOST_REQUIRE_LT(last, blocks.size());
   size_t threw_at = blocks.size();
   for (size_t i = 0; i < last && threw_at == blocks.size(); ++i) {
      try {
         node.stage(block_at(i));
      } catch (const wrong_signing_key&) {
         threw_at = i;
      }
   }
   BOOST_REQUIRE_LT(threw_at, last);
   BOOST_CHECK_GE(threw_at, bad - bad % chunk + chunk - 1); // not before the forged block's chunk was full
   BOOST_CHECK(node.in_fork_db(blocks[bad - 1]));
   BOOST_CHECK(!node.in_fork_db(blocks[bad]));
   BOOST_CHECK(!node.in_fork_db(blocks[threw_at]));
   BOOST_CHECK(!node.control().commit_staged_blocks().block); // the rest were dropped
} FC_LOG_AND_RETHROW()

/// With producers taking turns in the synced range, each staged block's signatures are checked against the producer
/// scheduled for it: the sync ends where the source did, and a block of one producer signed instead by another active
/// producer, which a check against the wrong producer's authority would accept, fails with wrong_signing_key.
BOOST_AUTO_TEST_CASE(staged_producer_signatures_across_producer_rotation) try {
   producing_chain source;
   const std::vector<account_name> producers{"proda"_n, "prodb"_n, "prodc"_n};
   source.producer.create_accounts(producers);
   source.producer.set_producers(producers);
   source.produce_voted_blocks(rotation_blocks);
   const std::vector<signed_block_ptr> blocks = source.blocks();

   // the first block of the second of the new producers to produce; the first one re-signs it
   size_t bad = blocks.size();
   std::optional<account_name> first_new;
   for (size_t i = 0; i < blocks.size() && bad == blocks.size(); ++i) {
      if (std::ranges::find(producers, blocks[i]->producer) == producers.end())
         continue;
      if (!first_new)
         first_new = blocks[i]->producer;
      else if (blocks[i]->producer != *first_new)
         bad = i;
   }
   BOOST_REQUIRE_LT(bad, blocks.size()); // two of the new producers took turns

   syncing_node node;
   node.stage(blocks, 0, blocks.size());
   node.control().commit_staged_blocks();
   node.chain->apply_blocks();
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks.back()->calculate_id());

   const signed_block_ptr resigned =
      with_producer_signatures(blocks[bad], {source.producer.get_private_key(*first_new, "active")
                                                .sign(blocks[bad]->calculate_id(), signing_purpose::message)});
   syncing_node forged_node(batch_of(qc_batch_config::max_batch_size_limit));
   forged_node.stage(blocks, 0, bad);
   BOOST_REQUIRE(forged_node.stage(resigned) == fork_db_add_t::staged);
   BOOST_CHECK_THROW(forged_node.control().commit_staged_blocks(), wrong_signing_key);
   BOOST_CHECK(forged_node.in_fork_db(blocks[bad - 1]));
   BOOST_CHECK(!forged_node.in_fork_db(blocks[bad]));
} FC_LOG_AND_RETHROW()

/// A deferred producer signature check fails with what the check threw: wrong_signing_key for more signatures than the
/// producer has keys, unactivated_key_type for a key of a type blocks may not be signed with.
BOOST_AUTO_TEST_CASE(deferred_producer_signature_failures_keep_their_type) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t bad = blocks.size() / 2;
   const block_id_type id = blocks[bad]->calculate_id();
   const signature_type honest = blocks[bad]->producer_signatures.at(0);

   auto commit_with = [&](const signed_block_ptr& forged, auto expect_throw) {
      syncing_node node(batch_of(qc_batch_config::max_batch_size_limit));
      node.stage(blocks, 0, bad);
      BOOST_REQUIRE(node.stage(forged) == fork_db_add_t::staged);
      expect_throw(node.control());
      BOOST_CHECK(node.in_fork_db(blocks[bad - 1]));
      BOOST_CHECK(!node.in_fork_db(blocks[bad]));
   };
   commit_with(with_producer_signatures(blocks[bad], {honest, honest}),
               [](controller& c) { BOOST_CHECK_THROW(c.commit_staged_blocks(), wrong_signing_key); });
   const private_key_type em_key = private_key_type::generate(private_key_type::key_type::em);
   commit_with(with_producer_signatures(blocks[bad], {em_key.sign(id, signing_purpose::message)}),
               [](controller& c) { BOOST_CHECK_THROW(c.commit_staged_blocks(), unactivated_key_type); });
} FC_LOG_AND_RETHROW()

/// Across a finalizer policy change each QC is checked under its own block's policies: QCs carrying votes on a
/// pending policy are checked on their own, and batches never mix the signers of the two policies, nor span chunks.
BOOST_AUTO_TEST_CASE(batching_across_policy_change) try {
   producing_chain source;
   source.change_finalizer_policy();
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t chunk = qc_batch_config::default_max_batch_size;

   // the groups the batching rules form, chunk by chunk: runs of consecutive strong-only QCs without a pending policy
   // and with the same voters, cut into batches of at most the batch size
   uint64_t expected_batches = 0, expected_batched = 0, expected_unbatched = 0, with_pending = 0;
   std::optional<vote_bitset_t> run_key;
   uint64_t run_length = 0;
   auto close_run = [&]() {
      const uint64_t max_batch = qc_batch_config::default_max_batch_size;
      const uint64_t full      = run_length / max_batch;
      const uint64_t rest      = run_length % max_batch;
      expected_batches += full + (rest > 1 ? 1 : 0);
      expected_batched += full * max_batch + (rest > 1 ? rest : 0);
      expected_unbatched += rest == 1 ? 1 : 0;
      run_length = 0;
      run_key.reset();
   };
   for (size_t i = 0; i < blocks.size(); ++i) {
      if (i % chunk == 0)
         close_run();
      if (!blocks[i]->qc)
         continue;
      const qc_t& qc = *blocks[i]->qc;
      if (qc.pending_policy_sig || !qc.is_strong()) {
         with_pending += qc.pending_policy_sig ? 1 : 0;
         close_run();
         ++expected_unbatched;
         continue;
      }
      const vote_bitset_t& key = *qc.active_policy_sig.strong_votes;
      if (run_key && *run_key != key)
         close_run();
      run_key = key;
      ++run_length;
   }
   close_run();
   BOOST_REQUIRE_GT(with_pending, 0u); // the change put QCs with a pending policy on the chain
   BOOST_REQUIRE_GT(expected_batches, 1u);

   syncing_node node;
   node.stage(blocks, 0, blocks.size());
   node.control().commit_staged_blocks();
   node.chain->apply_blocks();

   const qc_batch_metrics m = node.control().qc_batch_metrics();
   BOOST_CHECK_EQUAL(m.qcs_failed, 0u);
   BOOST_CHECK_EQUAL(m.qcs_verified, count_with_qc(blocks));
   BOOST_CHECK_EQUAL(m.batches, expected_batches);
   BOOST_CHECK_EQUAL(m.batched_qcs, expected_batched);
   BOOST_CHECK_EQUAL(m.unbatched_qcs, expected_unbatched);
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks.back()->calculate_id());
   BOOST_REQUIRE(node.control().head_active_finalizer_policy());
   BOOST_CHECK(*node.control().head_active_finalizer_policy() == *source.producer.control->head_active_finalizer_policy());
} FC_LOG_AND_RETHROW()

/// Staged blocks not added yet never reach the fork database a restart loads, chunks being checked included: the
/// restarted node resumes from the blocks added.
BOOST_AUTO_TEST_CASE(restart_drops_staged_blocks) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   constexpr size_t added_count  = 10;
   constexpr size_t staged_count = small_batch + 2; // a chunk checked or being checked, and two more

   syncing_node node(batch_of(small_batch));
   node.push(blocks, 0, added_count);
   node.stage(blocks, added_count, added_count + staged_count);
   size_t not_added = added_count; // the first staged block not added yet
   while (node.in_fork_db(blocks[not_added]))
      ++not_added;
   BOOST_REQUIRE_LT(not_added, added_count + staged_count);
   node.chain->close();
   node.chain->open();
   BOOST_CHECK(!node.in_fork_db(blocks[not_added]));
   BOOST_CHECK_LT(node.control().fork_db_head().block_num(), blocks[not_added]->block_num());

   node.push(blocks, added_count, blocks.size());
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks.back()->calculate_id());
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
