/**
 * @file deferred_qc_tests.cpp
 * @brief Tests of deferred QC signature verification during sync (deferred_qc_verifier and its use by the
 *        controller).
 *
 * deferred_qc_verifier_tests drive the verifier directly with QCs signed by generated finalizer keys: batching rules,
 * release order, failures and the waits. deferred_qc_sync_tests sync a second tester from a producing tester's
 * blocks with QC checks deferred, and check the irreversible point, failures, back-pressure, finalizer policy
 * changes, the switch back near the head and restart.
 */
#include <sysio/chain/controller.hpp>
#include <sysio/chain/deferred_qc_verifier.hpp>
#include <sysio/testing/tester.hpp>

#include <fc/thread_utils.hpp>

#include "test_utils.hpp"

#include <boost/test/unit_test.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

using namespace sysio::chain;
using namespace sysio::testing;
using sysio::test_utils::make_unique_block_id;

namespace {

/// Finalizers in each policy of the verifier tests.
constexpr size_t policy_finalizers = 4;
/// Vote weight threshold of those policies: three of the four, each of weight one.
constexpr uint64_t policy_threshold = 3;
/// Vote weight of each finalizer.
constexpr uint64_t finalizer_weight = 1;
/// Longest a test waits for something it expects to happen.
constexpr auto wait_limit = std::chrono::seconds(60);
/// How long a test watches a call it expects to stay blocked.
constexpr auto blocked_window = std::chrono::milliseconds(300);
/// Pause between polls of a condition a test waits for.
constexpr auto poll_interval = std::chrono::milliseconds(5);
/// Block number of the parent of the first block in the verifier tests.
constexpr block_num_type first_parent_num = 100;
/// A minimum block age that makes every block the tests produce, dated from the tester genesis, count as near the
/// head.
constexpr fc::microseconds near_head_age = fc::days(365 * 100);

/// Polls `done` until it holds or wait_limit passes. @return whether it held
template <typename Pred>
bool eventually(Pred&& done) {
   const auto deadline = std::chrono::steady_clock::now() + wait_limit;
   while (!done()) {
      if (std::chrono::steady_clock::now() > deadline)
         return false;
      std::this_thread::sleep_for(poll_interval);
   }
   return true;
}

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
const std::vector<size_t> strong_voters  = {0, 1, 2};
/// Another set of strong voters, with a different aggregated key.
const std::vector<size_t> other_voters   = {1, 2, 3};

/// A block state with an id and a parent, all the verifier reads of a block.
block_state_ptr make_block(block_num_type block_num, const block_id_type& parent) {
   auto bsp            = std::make_shared<block_state>();
   bsp->block_id       = make_unique_block_id(block_num);
   bsp->header.previous = parent;
   return bsp;
}

/// A chain of `count` blocks after a parent outside the verifier.
std::vector<block_state_ptr> make_chain(size_t count) {
   std::vector<block_state_ptr> chain;
   block_id_type parent = make_unique_block_id(first_parent_num);
   for (size_t i = 0; i < count; ++i) {
      chain.push_back(make_block(first_parent_num + 1 + i, parent));
      parent = chain.back()->id();
   }
   return chain;
}

/// A chain of `count` blocks after a genesis block numbered first_parent_num, each claiming a strong QC on its
/// parent, with the finality cores those claims give: block n has block n - 2 final.
std::vector<block_state_ptr> make_final_chain(size_t count) {
   block_state_ptr genesis = make_block(first_parent_num, make_unique_block_id(first_parent_num - 1));
   genesis->header.timestamp        = block_timestamp_type{first_parent_num};
   genesis->active_finalizer_policy = std::make_shared<finalizer_policy>(); // make_block_ref() reads its generation
   genesis->core = finality_core::create_core_for_genesis_block(genesis->id(), genesis->header.timestamp);
   std::vector<block_state_ptr> chain;
   block_state_ptr prev = genesis;
   for (size_t i = 0; i < count; ++i) {
      block_state_ptr bsp = make_block(prev->block_num() + 1, prev->id());
      bsp->header.timestamp.slot   = prev->header.timestamp.slot + 1;
      bsp->active_finalizer_policy = prev->active_finalizer_policy;
      bsp->core = prev->core.next(prev->make_block_ref(),
                                  qc_claim_t{.block_num = prev->block_num(), .is_strong_qc = true});
      chain.push_back(bsp);
      prev = bsp;
   }
   return chain;
}

/// A random finality digest.
digest_type random_digest() {
   return fc::sha256::hash(std::to_string(make_unique_block_id(0)._hash[1]));
}

/// The QC check of a strong QC by `voters` of `set` over a new digest.
deferred_qc_verifier::qc_check_t strong_check(const finalizer_set& set, const std::vector<size_t>& voters = strong_voters) {
   const digest_type digest = random_digest();
   return {.qc       = qc_t{.block_num = 1, .active_policy_sig = set.qc_sig(digest, voters), .pending_policy_sig = {}},
           .policies = finalizer_policies_t{.finality_digest = digest, .active_finalizer_policy = set.policy,
                                            .pending_finalizer_policy = {}}};
}

/// A strong QC check whose signature is valid for another digest than the one it claims.
deferred_qc_verifier::qc_check_t forged_check(const finalizer_set& set) {
   deferred_qc_verifier::qc_check_t check = strong_check(set);
   check.qc.active_policy_sig.sig = strong_check(set).qc.active_policy_sig.sig;
   return check;
}

/// A thread pool for verifiers to check QCs on, and a record of what their handlers are called with.
struct verifier_env {
   std::mutex                   mtx;
   std::vector<block_id_type>   released;
   std::vector<block_id_type>   failed;
   std::vector<block_id_type>   unverified_at_shutdown; ///< what the shutdown handlers were given
   uint32_t                     shutdown_calls = 0;
   struct pool_tag;
   fc::named_thread_pool<pool_tag> pool;

   explicit verifier_env(uint16_t threads = 1) {
      pool.start(threads, [](const fc::exception& e) { elog("deferred QC test pool: {}", e.to_detail_string()); });
   }

   /// A verifier on this pool, or on `executor` if given, running at most `workers` checks at once: one by default,
   /// so tests know how checks are grouped.
   deferred_qc_verifier make_verifier(const deferred_qc_config& config, uint16_t workers = 1,
                                      boost::asio::io_context* executor = nullptr) {
      return deferred_qc_verifier(
         config, executor ? *executor : pool.get_executor(), workers,
         [this](const block_state_ptr& bsp) {
            std::lock_guard g(mtx);
            released.push_back(bsp->id());
         },
         [this](const std::vector<block_state_ptr>& unverified) {
            std::lock_guard g(mtx);
            ++shutdown_calls;
            for (const auto& bsp : unverified)
               unverified_at_shutdown.push_back(bsp->id());
         },
         [this](const block_id_type& id) {
            std::lock_guard g(mtx);
            failed.push_back(id);
         });
   }

   std::vector<block_id_type> released_ids() {
      std::lock_guard g(mtx);
      return released;
   }
   std::vector<block_id_type> failed_ids() {
      std::lock_guard g(mtx);
      return failed;
   }
   /// What the shutdown handlers were given, sorted.
   std::vector<block_id_type> unverified_at_shutdown_ids() {
      std::lock_guard g(mtx);
      std::vector<block_id_type> ids = unverified_at_shutdown;
      std::sort(ids.begin(), ids.end());
      return ids;
   }
};

/// Settings of the verifier tests, under which every block defers.
deferred_qc_config verifier_config(uint32_t max_batch_size = deferred_qc_config::default_max_batch_size) {
   return deferred_qc_config{.max_unverified_blocks = deferred_qc_config::default_max_unverified_blocks,
                             .max_batch_size        = max_batch_size,
                             .min_block_age         = fc::microseconds(0)};
}

/// Tracks and submits a block with a QC check. The test requires it to be held.
void track_and_submit(deferred_qc_verifier& v, const block_state_ptr& bsp,
                      std::optional<deferred_qc_verifier::qc_check_t> check) {
   const bool has_check = check.has_value();
   BOOST_REQUIRE(v.track(bsp, std::move(check)) == deferred_qc_verifier::track_result_t::held);
   if (has_check)
      v.submit(bsp->id());
}

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(deferred_qc_verifier_tests)

/// A block's QC check is deferred once the block is at least the minimum age old: by default the age at which it is
/// too old to vote on.
BOOST_AUTO_TEST_CASE(should_defer_by_block_age) try {
   verifier_env env;
   const fc::time_point now = fc::time_point::now();
   const fc::microseconds slot = fc::milliseconds(sysio::chain::config::block_interval_ms);
   const block_timestamp_type too_old_to_vote{now - block_state::recent_block_max_age - slot};
   const block_timestamp_type recent{now - block_state::recent_block_max_age + slot};

   deferred_qc_verifier v = env.make_verifier(deferred_qc_config{});
   BOOST_CHECK(v.should_defer(too_old_to_vote, now));
   BOOST_CHECK(!v.should_defer(recent, now));
   BOOST_CHECK(!v.should_defer(block_timestamp_type{now + slot}, now)); // from the future
   v.set_min_block_age(near_head_age);
   BOOST_CHECK(!v.should_defer(too_old_to_vote, now));
} FC_LOG_AND_RETHROW()

/// Strong-only QCs whose voters aggregate to one key are checked together, at most max_batch_size at a time. QCs with
/// other voters, with weak votes or with a pending policy are never batched with them.
BOOST_AUTO_TEST_CASE(batching_rules) try {
   verifier_env env;
   constexpr uint32_t max_batch = 3;
   deferred_qc_verifier v = env.make_verifier(verifier_config(max_batch));
   const finalizer_set active(1);
   const finalizer_set pending(2);

   // queued in this order: 4 same-key QCs (a batch of 3, then 1 checked alone), one with other voters, one with weak
   // votes, one with a pending policy, then 2 same-key QCs (a batch of 2)
   std::vector<deferred_qc_verifier::qc_check_t> checks;
   for (int i = 0; i < 4; ++i)
      checks.push_back(strong_check(active));
   checks.push_back(strong_check(active, other_voters));
   {
      const digest_type digest = random_digest();
      checks.push_back({.qc       = qc_t{.block_num = 1, .active_policy_sig = active.qc_sig(digest, {0, 1}, {2}),
                                         .pending_policy_sig = {}},
                        .policies = {.finality_digest = digest, .active_finalizer_policy = active.policy,
                                     .pending_finalizer_policy = {}}});
      BOOST_REQUIRE(checks.back().qc.is_weak());
   }
   {
      const digest_type digest = random_digest();
      checks.push_back({.qc       = qc_t{.block_num = 1, .active_policy_sig = active.qc_sig(digest, strong_voters),
                                         .pending_policy_sig = pending.qc_sig(digest, strong_voters)},
                        .policies = {.finality_digest = digest, .active_finalizer_policy = active.policy,
                                     .pending_finalizer_policy = pending.policy}});
      BOOST_REQUIRE(checks.back().qc.is_strong());
   }
   checks.push_back(strong_check(active));
   checks.push_back(strong_check(active));

   v.testing_pause(true);
   const std::vector<block_state_ptr> chain = make_chain(checks.size());
   for (size_t i = 0; i < chain.size(); ++i)
      track_and_submit(v, chain[i], std::move(checks[i]));
   v.testing_pause(false);
   BOOST_REQUIRE(v.wait_until_drained({}));

   const deferred_qc_verifier::metrics_t m = v.metrics();
   BOOST_CHECK_EQUAL(m.qcs_verified, chain.size());
   BOOST_CHECK_EQUAL(m.qcs_failed, 0u);
   BOOST_CHECK_EQUAL(m.batches, 2u);
   BOOST_CHECK_EQUAL(m.batched_qcs, 5u);
   BOOST_CHECK_EQUAL(m.unbatched_qcs, 4u);
   BOOST_CHECK_EQUAL(m.batch_failures, 0u);
   BOOST_CHECK_EQUAL(m.unverified_blocks, 0u);
   BOOST_CHECK_EQUAL(env.released_ids().size(), chain.size());
} FC_LOG_AND_RETHROW()

/// With a batch size of 1 every QC is checked on its own.
BOOST_AUTO_TEST_CASE(unbatched_checks_one_at_a_time) try {
   verifier_env env;
   deferred_qc_verifier v = env.make_verifier(verifier_config(1));
   const finalizer_set active(1);
   v.testing_pause(true);
   const std::vector<block_state_ptr> chain = make_chain(5);
   for (const auto& bsp : chain)
      track_and_submit(v, bsp, strong_check(active));
   v.testing_pause(false);
   BOOST_REQUIRE(v.wait_until_drained({}));
   const deferred_qc_verifier::metrics_t m = v.metrics();
   BOOST_CHECK_EQUAL(m.qcs_verified, chain.size());
   BOOST_CHECK_EQUAL(m.batches, 0u);
   BOOST_CHECK_EQUAL(m.unbatched_qcs, chain.size());
} FC_LOG_AND_RETHROW()

/// A block is released only once its QC and every earlier one on its branch pass, parents before children, and a
/// block without a QC is released with its parent.
BOOST_AUTO_TEST_CASE(release_in_block_order) try {
   verifier_env env;
   deferred_qc_verifier v = env.make_verifier(verifier_config(1));
   const finalizer_set active(1);
   const std::vector<block_state_ptr> chain = make_chain(3);

   v.testing_pause(true);
   BOOST_REQUIRE(v.track(chain[0], strong_check(active)) == deferred_qc_verifier::track_result_t::held);
   BOOST_REQUIRE(v.track(chain[1], {}) == deferred_qc_verifier::track_result_t::held); // no QC, unverified parent
   BOOST_REQUIRE(v.track(chain[2], strong_check(active)) == deferred_qc_verifier::track_result_t::held);
   v.submit(chain[2]->id()); // checked first: passes, but waits for its parents
   v.submit(chain[0]->id());
   for (const auto& bsp : chain)
      BOOST_CHECK(v.is_unverified(bsp->id()));

   v.testing_pause(false);
   BOOST_REQUIRE(v.wait_until_drained({}));
   const std::vector<block_id_type> expected = {chain[0]->id(), chain[1]->id(), chain[2]->id()};
   BOOST_CHECK(env.released_ids() == expected);
   for (const auto& bsp : chain)
      BOOST_CHECK(!v.is_unverified(bsp->id()));

   // a block with no QC and no unverified parent needs no tracking
   const block_state_ptr next = make_block(chain.back()->block_num() + 1, chain.back()->id());
   BOOST_CHECK(v.track(next, {}) == deferred_qc_verifier::track_result_t::released);
   BOOST_CHECK(!v.is_unverified(next->id()));
} FC_LOG_AND_RETHROW()

/// A forged QC inside a batch fails the batch; checking one at a time passes the QCs before it, fails it, and rejects
/// its descendants, which stay unverified until its branch is forgotten.
BOOST_AUTO_TEST_CASE(bad_qc_inside_batch) try {
   verifier_env env;
   deferred_qc_verifier v = env.make_verifier(verifier_config());
   const finalizer_set active(1);
   const std::vector<block_state_ptr> chain = make_chain(6);
   constexpr size_t bad = 3;

   v.testing_pause(true);
   for (size_t i = 0; i < chain.size(); ++i)
      track_and_submit(v, chain[i], i == bad ? forged_check(active) : strong_check(active));
   v.testing_pause(false);
   BOOST_REQUIRE(v.wait_until_drained({}));

   const deferred_qc_verifier::metrics_t m = v.metrics();
   BOOST_CHECK_EQUAL(m.batches, 1u);
   BOOST_CHECK_EQUAL(m.batch_failures, 1u);
   BOOST_CHECK_EQUAL(m.qcs_verified, bad);
   BOOST_CHECK_EQUAL(m.qcs_failed, 1u);
   BOOST_CHECK_EQUAL(m.unverified_blocks, 0u); // the failed and rejected blocks do not count

   const std::vector<block_id_type> expected_released = {chain[0]->id(), chain[1]->id(), chain[2]->id()};
   BOOST_CHECK(env.released_ids() == expected_released);
   BOOST_CHECK(env.failed_ids() == std::vector<block_id_type>{chain[bad]->id()});
   BOOST_CHECK(v.has_failures());
   BOOST_REQUIRE_EQUAL(v.failed_blocks().size(), 1u);
   BOOST_CHECK(v.failed_blocks().front()->id() == chain[bad]->id());
   for (size_t i = bad; i < chain.size(); ++i) {
      BOOST_CHECK(v.is_unverified(chain[i]->id()));
      BOOST_CHECK(v.is_rejected(chain[i]->id()));
   }

   // a block building on the failed branch is refused, and so is another copy of the failed block
   const block_state_ptr child = make_block(chain.back()->block_num() + 1, chain.back()->id());
   BOOST_CHECK(v.track(child, strong_check(active)) == deferred_qc_verifier::track_result_t::rejected);
   BOOST_CHECK(v.track(chain[bad], strong_check(active)) == deferred_qc_verifier::track_result_t::rejected);

   v.forget_branch(chain[bad]->id());
   BOOST_CHECK(!v.has_failures());
   for (const auto& bsp : chain)
      BOOST_CHECK(!v.is_unverified(bsp->id()));
} FC_LOG_AND_RETHROW()

/// A forged QC checked alone fails, and only its branch: a sibling branch from the same parent is released.
BOOST_AUTO_TEST_CASE(bad_qc_alone_fails_only_its_branch) try {
   verifier_env env;
   deferred_qc_verifier v = env.make_verifier(verifier_config(1));
   const finalizer_set active(1);
   const block_id_type parent = make_unique_block_id(first_parent_num);
   const block_state_ptr bad_block = make_block(first_parent_num + 1, parent);
   const block_state_ptr sibling   = make_block(first_parent_num + 1, parent);

   track_and_submit(v, bad_block, forged_check(active));
   track_and_submit(v, sibling, strong_check(active));
   BOOST_REQUIRE(v.wait_until_drained({}));
   BOOST_CHECK(v.is_rejected(bad_block->id()));
   BOOST_CHECK(!v.is_unverified(sibling->id()));
   BOOST_CHECK(env.failed_ids() == std::vector<block_id_type>{bad_block->id()});
   BOOST_CHECK(env.released_ids() == std::vector<block_id_type>{sibling->id()});
} FC_LOG_AND_RETHROW()

/// Forgetting a block that is not tracked forgets its tracked children and their descendants, as when a block that
/// throws on apply leaves the fork database with its branch; their queued checks are dropped.
BOOST_AUTO_TEST_CASE(forget_branch_of_untracked_parent) try {
   verifier_env env;
   deferred_qc_verifier v = env.make_verifier(verifier_config(1));
   const finalizer_set active(1);
   const block_id_type untracked_parent = make_unique_block_id(first_parent_num);
   const block_state_ptr child      = make_block(first_parent_num + 1, untracked_parent);
   const block_state_ptr grandchild = make_block(first_parent_num + 2, child->id());
   const block_state_ptr other      = make_block(first_parent_num + 1, make_unique_block_id(first_parent_num));

   v.testing_pause(true);
   track_and_submit(v, child, strong_check(active));
   track_and_submit(v, grandchild, strong_check(active));
   track_and_submit(v, other, strong_check(active));

   BOOST_CHECK(v.forget_branch(untracked_parent));
   BOOST_CHECK(!v.is_unverified(child->id()));
   BOOST_CHECK(!v.is_unverified(grandchild->id()));
   BOOST_CHECK(v.is_unverified(other->id()));
   BOOST_CHECK_EQUAL(v.metrics().unverified_blocks, 1u);
   BOOST_CHECK(!v.forget_branch(untracked_parent));

   v.testing_pause(false);
   BOOST_CHECK(v.wait_until_drained({}));
   BOOST_CHECK(env.released_ids() == std::vector<block_id_type>{other->id()}); // the forgotten checks are dropped
} FC_LOG_AND_RETHROW()

/// The verified tip is the highest verified block, released or recorded, and resets.
BOOST_AUTO_TEST_CASE(verified_tip_follows_highest_verified_block) try {
   verifier_env env;
   deferred_qc_verifier v = env.make_verifier(verifier_config());
   const finalizer_set active(1);
   const std::vector<block_state_ptr> chain = make_chain(3);
   BOOST_CHECK(!v.verified_tip());
   v.record_verified(chain[1]);
   BOOST_CHECK(v.verified_tip() == chain[1]);
   v.record_verified(chain[0]); // lower: no change
   BOOST_CHECK(v.verified_tip() == chain[1]);
   track_and_submit(v, chain[2], strong_check(active));
   BOOST_REQUIRE(v.wait_until_drained({}));
   BOOST_CHECK(v.verified_tip() == chain[2]);
   v.reset_verified_tip();
   BOOST_CHECK(!v.verified_tip());
} FC_LOG_AND_RETHROW()

/// With nothing tracked LIB moves to the pending savanna LIB. While blocks are tracked it moves only to the last final
/// block of the verified tip, by lib_step blocks at least, and never past the pending savanna LIB.
BOOST_AUTO_TEST_CASE(lib_target_follows_verified_finality) try {
   constexpr block_num_type step = deferred_qc_verifier::lib_step;
   verifier_env env;
   deferred_qc_verifier v = env.make_verifier(verifier_config());
   const finalizer_set active(1);
   // chain[i] is block first_parent_num + 1 + i, with block first_parent_num + i - 1 final
   const std::vector<block_state_ptr> chain = make_final_chain(2 * step);
   const block_id_type pending_lib = chain.back()->id(); // where the QC claims of the tracked blocks moved it
   const block_num_type lib = first_parent_num;
   BOOST_REQUIRE_EQUAL(chain[step + 1]->core.last_final_block_num(), first_parent_num + step);

   BOOST_CHECK(v.lib_target(lib, pending_lib) == pending_lib);

   v.testing_pause(true);
   track_and_submit(v, make_block(chain.back()->block_num() + 1, chain.back()->id()), strong_check(active));
   BOOST_CHECK(!v.lib_target(lib, pending_lib)); // no verified block

   v.record_verified(chain[step - 1]); // makes block first_parent_num + step - 2 final: less than a step past LIB
   BOOST_CHECK(!v.lib_target(lib, pending_lib));

   v.record_verified(chain[step + 1]); // makes block first_parent_num + step, chain[step - 1], final
   BOOST_CHECK(v.lib_target(lib, pending_lib) == chain[step - 1]->id());
   BOOST_CHECK(!v.lib_target(first_parent_num + step, pending_lib)); // LIB is there already
   BOOST_CHECK(v.lib_target(lib, chain[2]->id()) == chain[2]->id()); // the pending savanna LIB is lower
   v.testing_pause(false);
} FC_LOG_AND_RETHROW()

/// Accepting waits at max_unverified_blocks unverified blocks and resumes when checks release one; a block that did
/// not enter the fork database is untracked.
BOOST_AUTO_TEST_CASE(capacity_and_drain_waits) try {
   verifier_env env;
   deferred_qc_config config = verifier_config(1);
   config.max_unverified_blocks = 2;
   deferred_qc_verifier v = env.make_verifier(config);
   const finalizer_set active(1);
   const std::vector<block_state_ptr> chain = make_chain(3);

   v.testing_pause(true);
   BOOST_CHECK(v.wait_for_capacity({}));
   track_and_submit(v, chain[0], strong_check(active));
   track_and_submit(v, chain[1], strong_check(active));
   BOOST_CHECK_EQUAL(v.metrics().unverified_blocks, 2u);

   // full: a wait ends only through its predicate
   size_t polls = 0;
   BOOST_CHECK(!v.wait_for_capacity([&]() { return ++polls > 2; }));
   BOOST_CHECK(!v.wait_until_drained([&]() { return ++polls > 4; }));

   // a block that did not make it into the fork database frees its room
   BOOST_REQUIRE(v.track(chain[2], strong_check(active)) == deferred_qc_verifier::track_result_t::held);
   v.untrack(chain[2]->id());
   BOOST_CHECK(!v.is_unverified(chain[2]->id()));

   auto waiter = std::async(std::launch::async, [&]() { return v.wait_for_capacity({}); });
   BOOST_CHECK(waiter.wait_for(blocked_window) == std::future_status::timeout);
   v.testing_pause(false);
   BOOST_REQUIRE(waiter.wait_for(wait_limit) == std::future_status::ready);
   BOOST_CHECK(waiter.get());
   BOOST_CHECK(v.wait_until_drained({}));

   // stop() ends every wait
   v.testing_pause(true);
   track_and_submit(v, make_block(first_parent_num + 10, make_unique_block_id(first_parent_num + 9)), strong_check(active));
   auto drain = std::async(std::launch::async, [&]() { return v.wait_until_drained({}); });
   BOOST_CHECK(drain.wait_for(blocked_window) == std::future_status::timeout);
   v.stop();
   BOOST_REQUIRE(drain.wait_for(wait_limit) == std::future_status::ready);
   BOOST_CHECK(!drain.get());
} FC_LOG_AND_RETHROW()

/// A second accept of a block id still tracked is a duplicate. When the copy tracked first does not enter the fork
/// database, a child tracked under it waits only for its own check.
BOOST_AUTO_TEST_CASE(duplicate_and_untrack_with_child) try {
   verifier_env env;
   deferred_qc_verifier v = env.make_verifier(verifier_config(1));
   const finalizer_set active(1);
   const block_state_ptr parent = make_block(first_parent_num + 1, make_unique_block_id(first_parent_num));
   const block_state_ptr child  = make_block(first_parent_num + 2, parent->id());

   v.testing_pause(true);
   BOOST_REQUIRE(v.track(parent, strong_check(active)) == deferred_qc_verifier::track_result_t::held);
   BOOST_CHECK(v.track(parent, strong_check(active)) == deferred_qc_verifier::track_result_t::already_tracked);
   BOOST_REQUIRE(v.track(child, {}) == deferred_qc_verifier::track_result_t::held); // no QC, waits for its parent

   v.untrack(parent->id());
   BOOST_CHECK(!v.is_unverified(parent->id()));
   BOOST_CHECK(!v.is_unverified(child->id()));
   BOOST_CHECK(env.released_ids() == std::vector<block_id_type>{child->id()});
   BOOST_CHECK_EQUAL(v.metrics().unverified_blocks, 0u);
} FC_LOG_AND_RETHROW()

/// The failure handler is replaced and cleared by set_failure_handler(): only the handler set when a check fails is
/// called.
BOOST_AUTO_TEST_CASE(failure_handler_replaced_and_cleared) try {
   verifier_env env;
   deferred_qc_verifier v = env.make_verifier(verifier_config(1));
   const finalizer_set active(1);
   const block_state_ptr first  = make_block(first_parent_num + 1, make_unique_block_id(first_parent_num));
   const block_state_ptr second = make_block(first_parent_num + 1, make_unique_block_id(first_parent_num));

   v.set_failure_handler({});
   track_and_submit(v, first, forged_check(active));
   BOOST_REQUIRE(v.wait_until_drained({}));
   BOOST_CHECK(v.is_rejected(first->id()));
   BOOST_CHECK(env.failed_ids().empty());

   std::vector<block_id_type> replaced_failures;
   v.set_failure_handler([&](const block_id_type& id) { replaced_failures.push_back(id); });
   track_and_submit(v, second, forged_check(active));
   BOOST_REQUIRE(v.wait_until_drained({}));
   BOOST_CHECK(replaced_failures == std::vector<block_id_type>{second->id()});
   BOOST_CHECK(env.failed_ids().empty());
} FC_LOG_AND_RETHROW()

/// The destructor finishes the outstanding checks on its own thread, the executor stopped, as the controller's chain
/// thread pool is by then, even with checks paused: it releases the blocks that pass, does not call the failure
/// handler, and gives the shutdown handler the failed branch.
BOOST_AUTO_TEST_CASE(destructor_finishes_checks) try {
   verifier_env env;
   const finalizer_set active(1);
   const std::vector<block_state_ptr> chain = make_chain(3); // the last one forged
   const block_state_ptr forged_child = make_block(first_parent_num + 4, chain.back()->id());
   {
      deferred_qc_verifier v = env.make_verifier(verifier_config());
      v.testing_pause(true);
      track_and_submit(v, chain[0], strong_check(active));
      track_and_submit(v, chain[1], strong_check(active));
      track_and_submit(v, chain[2], forged_check(active));
      track_and_submit(v, forged_child, strong_check(active));
      env.pool.stop();
   }
   BOOST_CHECK(env.released_ids() == (std::vector<block_id_type>{chain[0]->id(), chain[1]->id()}));
   BOOST_CHECK(env.failed_ids().empty()); // what it calls may be gone
   BOOST_CHECK_EQUAL(env.shutdown_calls, 1u);
   BOOST_CHECK(env.unverified_at_shutdown_ids() == std::vector<block_id_type>{chain[2]->id()});
} FC_LOG_AND_RETHROW()

/// A worker task posted to an executor that stopped before running it never runs: the destructor does not wait for
/// it, and checks the QCs itself.
BOOST_AUTO_TEST_CASE(destructor_with_worker_never_run) try {
   verifier_env env;
   boost::asio::io_context never_run;
   never_run.stop();
   const finalizer_set active(1);
   const std::vector<block_state_ptr> chain = make_chain(2);
   {
      deferred_qc_verifier v = env.make_verifier(verifier_config(), 1, &never_run);
      for (const auto& bsp : chain)
         track_and_submit(v, bsp, strong_check(active)); // posts a worker task to never_run
      BOOST_REQUIRE_EQUAL(v.metrics().unverified_blocks, chain.size());
   }
   BOOST_CHECK(env.released_ids() == (std::vector<block_id_type>{chain[0]->id(), chain[1]->id()}));
   BOOST_CHECK_EQUAL(env.shutdown_calls, 0u);
} FC_LOG_AND_RETHROW()

/// After stop() the destructor checks nothing: the shutdown handler gets the first block of each unchecked branch.
/// A verifier with nothing tracked does not call it.
BOOST_AUTO_TEST_CASE(destructor_after_stop_hands_over_unchecked) try {
   verifier_env env;
   const finalizer_set active(1);
   const std::vector<block_state_ptr> chain = make_chain(2);
   const block_state_ptr other = make_block(first_parent_num + 1, make_unique_block_id(first_parent_num));
   {
      deferred_qc_verifier v = env.make_verifier(verifier_config());
      v.testing_pause(true);
      track_and_submit(v, chain[0], strong_check(active));
      track_and_submit(v, chain[1], strong_check(active));
      track_and_submit(v, other, strong_check(active));
      v.stop();
   }
   BOOST_CHECK(env.released_ids().empty());
   BOOST_CHECK_EQUAL(env.shutdown_calls, 1u);
   std::vector<block_id_type> expected{chain[0]->id(), other->id()};
   std::sort(expected.begin(), expected.end());
   BOOST_CHECK(env.unverified_at_shutdown_ids() == expected);

   { deferred_qc_verifier idle = env.make_verifier(verifier_config()); }
   BOOST_CHECK_EQUAL(env.shutdown_calls, 1u);
} FC_LOG_AND_RETHROW()

/// Several threads check the QCs of a long chain; every block is released once, in block order.
BOOST_AUTO_TEST_CASE(parallel_threads_release_in_order) try {
   constexpr uint16_t threads = 4;
   constexpr size_t   blocks  = 300;
   verifier_env env(threads);
   deferred_qc_verifier v = env.make_verifier(
      deferred_qc_config{.max_unverified_blocks = blocks, .max_batch_size = 8, .min_block_age = fc::microseconds(0)},
      threads);
   const finalizer_set active(1);
   const std::vector<block_state_ptr> chain = make_chain(blocks);
   for (const auto& bsp : chain)
      track_and_submit(v, bsp, strong_check(active));
   BOOST_REQUIRE(v.wait_until_drained({}));
   std::vector<block_id_type> expected;
   for (const auto& bsp : chain)
      expected.push_back(bsp->id());
   BOOST_CHECK(env.released_ids() == expected);
   BOOST_CHECK_EQUAL(v.metrics().qcs_verified, blocks);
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
/// Most blocks LIB trails the head by on the producing chain, whose finalizers vote on every block.
constexpr uint32_t max_lib_lag = 3;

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

/// Deferred QC settings of the syncing nodes: the defaults nodes run, under which every block the tests produce,
/// dated from the tester genesis, is old enough to defer.
deferred_qc_config sync_config(uint32_t max_batch_size = deferred_qc_config::default_max_batch_size,
                               uint32_t max_unverified_blocks = deferred_qc_config::default_max_unverified_blocks) {
   return deferred_qc_config{.max_unverified_blocks = max_unverified_blocks,
                             .max_batch_size        = max_batch_size,
                             .min_block_age         = deferred_qc_config::default_min_block_age};
}

/// Settings of a node that checks every QC before accepting its block: no block is old enough to defer.
deferred_qc_config checked_before_accept() {
   deferred_qc_config config = sync_config();
   config.min_block_age = fc::microseconds::maximum();
   return config;
}

/// A node that syncs a producing chain from genesis, with the deferred QC settings given.
struct syncing_node {
   fc::temp_directory          dir;
   std::mutex                  mtx;
   std::vector<block_id_type>  failure_reports;    ///< ids given to the failure handler
   bool                        lib_passed_verified_point = false; ///< an irreversible block was past the verified point
   controller::config          config;
   genesis_state               genesis;
   /// Last, so it is destroyed first: a check finishing while the controller shuts down may call the handlers, which
   /// use the members above.
   std::unique_ptr<tester>     chain;

   /// @param deferred the deferred QC settings
   /// @param workers deferred QC checks run at once: the chain thread pool is sized to give that many
   /// @param read_mode the node's read mode
   syncing_node(const deferred_qc_config& deferred, uint16_t workers, db_read_mode read_mode = db_read_mode::HEAD) {
      std::tie(config, genesis) = base_tester::default_config(dir);
      config.deferred_qc            = deferred;
      config.chain_thread_pool_size = workers + deferred_qc_config::chain_threads_kept_free;
      config.read_mode              = read_mode;
      chain = std::make_unique<tester>(config, genesis);
      connect();
   }

   void connect() {
      chain->do_check_for_votes(false);
      chain->control->set_deferred_qc_failure_handler([this](const block_id_type& id) {
         std::lock_guard g(mtx);
         failure_reports.push_back(id);
      });
      chain->control->irreversible_block().connect([this](const block_signal_params& t) {
         const auto& [block, id] = t;
         if (chain->control->testing_deferred_qc().is_unverified(id))
            lib_passed_verified_point = true;
      });
   }

   /// Closes and reopens the node on its data, as a restart does.
   void restart() {
      chain->close();
      chain->open();
      connect();
   }

   controller& control() { return *chain->control; }

   deferred_qc_verifier& verifier() { return control().testing_deferred_qc(); }

   void push(const signed_block_ptr& b) { chain->push_block(b); }

   void push(const std::vector<signed_block_ptr>& blocks, size_t from, size_t to) {
      for (size_t i = from; i < to; ++i)
         push(blocks[i]);
   }

   /// Waits for outstanding deferred checks, then applies what is ready, which removes failed branches and moves LIB.
   void settle() {
      BOOST_REQUIRE(verifier().wait_until_drained({}));
      chain->apply_blocks();
   }

   uint32_t lib() { return control().fork_db_root().block_num(); }

   std::vector<block_id_type> failures() {
      std::lock_guard g(mtx);
      return failure_reports;
   }
};

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(deferred_qc_sync_tests)

/// A valid sync: LIB never passes the verified point, stays put while checks are held, and ends where a node checking
/// every QC before accepting ends, with the same state. Every QC is checked exactly once.
BOOST_AUTO_TEST_CASE(valid_sync_matches_checking_before_accept) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t first_qc = first_with_qc(blocks);

   syncing_node baseline(checked_before_accept(), 1);
   baseline.push(blocks, 0, blocks.size());

   syncing_node node(sync_config(), 2);
   node.verifier().testing_pause(true);
   node.push(blocks, 0, blocks.size());
   // every block from the first with a QC is unverified, so none of them is irreversible
   BOOST_CHECK(node.verifier().is_unverified(blocks[first_qc]->calculate_id()));
   BOOST_CHECK(node.verifier().is_unverified(blocks.back()->calculate_id()));
   BOOST_CHECK_LT(node.lib(), blocks[first_qc]->block_num());
   BOOST_CHECK_LT(node.lib(), baseline.lib());
   BOOST_CHECK_EQUAL(node.control().head().id(), baseline.control().head().id());

   node.verifier().testing_pause(false);
   node.settle();
   BOOST_CHECK(!node.lib_passed_verified_point);
   BOOST_CHECK(!node.verifier().is_unverified(blocks.back()->calculate_id()));
   BOOST_CHECK_EQUAL(node.lib(), baseline.lib());
   BOOST_CHECK_EQUAL(node.control().head().id(), baseline.control().head().id());
   BOOST_CHECK(node.control().calculate_integrity_hash() == baseline.control().calculate_integrity_hash());

   const deferred_qc_verifier::metrics_t m = node.verifier().metrics();
   BOOST_CHECK_EQUAL(m.qcs_verified, count_with_qc(blocks));
   BOOST_CHECK_EQUAL(m.qcs_failed, 0u);
   BOOST_CHECK_GT(m.batches, 0u);
   BOOST_CHECK_EQUAL(m.batched_qcs + m.unbatched_qcs, count_with_qc(blocks));
   BOOST_CHECK_EQUAL(m.unverified_blocks, 0u);
   BOOST_CHECK(node.failures().empty());
   BOOST_CHECK_EQUAL(baseline.verifier().metrics().qcs_verified, 0u);
} FC_LOG_AND_RETHROW()

/// LIB moves with the verified point while blocks keep arriving and checks run, and never passes it.
BOOST_AUTO_TEST_CASE(irreversible_never_passes_verified_point) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   syncing_node node(sync_config(8), 4);
   for (const auto& b : blocks) {
      node.push(b);
      BOOST_REQUIRE(!node.verifier().is_unverified(node.control().fork_db_root().id()));
   }
   node.settle();
   BOOST_CHECK(!node.lib_passed_verified_point);
   BOOST_CHECK_EQUAL(node.verifier().metrics().qcs_verified, count_with_qc(blocks));
} FC_LOG_AND_RETHROW()

/// LIB follows the finality the verified blocks establish, not the QC claims of the blocks past the verified point:
/// with every block up to `mid` verified and later blocks held, LIB stays at the last final block of `mid`, below
/// `mid`, though the pending savanna LIB has moved on with the held blocks' claims.
BOOST_AUTO_TEST_CASE(lib_follows_verified_finality) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t mid = first_with_qc(blocks, blocks.size() / 2);

   syncing_node node(sync_config(), 1);
   node.push(blocks, 0, mid + 1);
   node.settle();
   const uint32_t lib_at_mid = node.lib();
   BOOST_REQUIRE_LT(lib_at_mid, blocks[mid]->block_num());
   BOOST_REQUIRE(!node.verifier().is_unverified(blocks[mid]->calculate_id()));

   node.verifier().testing_pause(true);
   node.push(blocks, mid + 1, blocks.size());
   node.chain->apply_blocks();
   BOOST_REQUIRE(node.verifier().is_unverified(blocks[mid + 1]->calculate_id()));
   BOOST_CHECK_EQUAL(node.lib(), lib_at_mid);

   node.verifier().testing_pause(false);
   node.settle();
   BOOST_CHECK_GT(node.lib(), blocks[mid]->block_num());
   BOOST_CHECK(!node.lib_passed_verified_point);
} FC_LOG_AND_RETHROW()

/// A forged QC checked on its own, with blocks applied past it: the next apply pops back to the block before it and
/// removes its branch; LIB, the block log and state stay below it. The honest copy, with the same id, then syncs.
BOOST_AUTO_TEST_CASE(bad_qc_alone_pops_back) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t bad = first_with_qc(blocks, blocks.size() / 2);
   const signed_block_ptr forged = forge_qc(blocks[bad], blocks[first_with_qc(blocks, bad + 1)]);
   const block_id_type bad_id = forged->calculate_id();

   syncing_node node(sync_config(1), 1);
   node.verifier().testing_pause(true);
   node.push(blocks, 0, bad);
   node.push(forged);
   node.push(blocks, bad + 1, blocks.size());
   BOOST_CHECK_EQUAL(node.control().head().block_num(), blocks.back()->block_num()); // applied past the bad block

   node.verifier().testing_pause(false);
   node.settle();
   BOOST_CHECK(node.failures() == std::vector<block_id_type>{bad_id});
   BOOST_CHECK(!node.control().has_deferred_qc_failures());
   BOOST_CHECK(!node.control().block_exists(bad_id));
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks[bad]->previous);
   BOOST_CHECK_LT(node.lib(), blocks[bad]->block_num());
   BOOST_CHECK(!node.lib_passed_verified_point);
   BOOST_CHECK_EQUAL(node.verifier().metrics().qcs_failed, 1u);
   BOOST_CHECK_EQUAL(node.verifier().metrics().unverified_blocks, 0u);
   // the pending savanna LIB left the removed branch, so LIB moved up to what the remaining blocks make final
   BOOST_CHECK(node.control().is_head_descendant_of_pending_lib());
   BOOST_CHECK_GE(node.lib() + max_lib_lag, blocks[bad]->block_num());

   // the honest blocks from the bad one on sync to the end
   node.push(blocks, bad, blocks.size());
   node.settle();
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks.back()->calculate_id());
   BOOST_CHECK_GT(node.lib(), blocks[bad]->block_num());
   const signed_block_ptr logged = node.control().fetch_block_by_number(blocks[bad]->block_num());
   BOOST_REQUIRE(logged && logged->qc);
   BOOST_CHECK(logged->qc->active_policy_sig.sig.equal(blocks[bad]->qc->active_policy_sig.sig));
} FC_LOG_AND_RETHROW()

/// A forged QC inside a batch of QCs with the same signers: the batch fails, checking one at a time finds the forged
/// block, and the node pops back to the block before it.
BOOST_AUTO_TEST_CASE(bad_qc_inside_batch_pops_back) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t bad = first_with_qc(blocks, blocks.size() / 2);
   const signed_block_ptr forged = forge_qc(blocks[bad], blocks[first_with_qc(blocks, bad + 1)]);

   syncing_node node(sync_config(), 1);
   node.verifier().testing_pause(true);
   node.push(blocks, 0, bad);
   node.push(forged);
   node.push(blocks, bad + 1, blocks.size());
   node.verifier().testing_pause(false);
   node.settle();

   const deferred_qc_verifier::metrics_t m = node.verifier().metrics();
   BOOST_CHECK_GE(m.batch_failures, 1u);
   BOOST_CHECK_EQUAL(m.qcs_failed, 1u);
   BOOST_CHECK(node.failures() == std::vector<block_id_type>{forged->calculate_id()});
   BOOST_CHECK(!node.control().block_exists(forged->calculate_id()));
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks[bad]->previous);
   BOOST_CHECK_LT(node.lib(), blocks[bad]->block_num());
   // the blocks before the forged one were verified, so LIB reached as far as the chain allows below it
   BOOST_CHECK(!node.verifier().is_unverified(blocks[bad]->previous));
   BOOST_CHECK(!node.lib_passed_verified_point);
} FC_LOG_AND_RETHROW()

/// With checks stalled, accepting stops at sync-max-unverified-blocks blocks past the verified point, and resumes as
/// checks release blocks.
BOOST_AUTO_TEST_CASE(back_pressure_at_unverified_limit) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   constexpr uint32_t limit = 5;
   const size_t first_qc = first_with_qc(blocks);
   const size_t accept_count = first_qc + 2 * limit;
   BOOST_REQUIRE_LE(accept_count, blocks.size());

   syncing_node node(sync_config(deferred_qc_config::default_max_batch_size, limit), 1);
   node.push(blocks, 0, first_qc); // nothing unverified yet
   node.verifier().testing_pause(true);

   std::atomic<size_t> accepted{first_qc};
   auto acceptor = std::async(std::launch::async, [&]() {
      for (size_t i = first_qc; i < accept_count; ++i) {
         node.control().accept_block(blocks[i]->calculate_id(), blocks[i]);
         ++accepted;
      }
   });
   BOOST_REQUIRE(eventually([&]() { return node.verifier().metrics().unverified_blocks == limit; }));
   BOOST_CHECK(acceptor.wait_for(blocked_window) == std::future_status::timeout);
   BOOST_CHECK_EQUAL(accepted.load(), first_qc + limit);
   BOOST_CHECK_EQUAL(node.verifier().metrics().unverified_blocks, limit);

   node.verifier().testing_pause(false);
   BOOST_REQUIRE(acceptor.wait_for(wait_limit) == std::future_status::ready);
   acceptor.get();
   BOOST_CHECK_EQUAL(accepted.load(), accept_count);
   node.settle();
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks[accept_count - 1]->calculate_id());
   BOOST_CHECK(!node.lib_passed_verified_point);
} FC_LOG_AND_RETHROW()

/// Across a finalizer policy change each QC is checked under its own block's policies: QCs carrying votes on a
/// pending policy are checked on their own, and batches never mix the signers of the two policies.
BOOST_AUTO_TEST_CASE(batching_across_policy_change) try {
   producing_chain source;
   source.change_finalizer_policy();
   const std::vector<signed_block_ptr> blocks = source.blocks();

   // the groups the batching rules form, from the QCs as the blocks carry them: runs of consecutive strong-only QCs
   // without a pending policy and with the same voters, cut into batches of at most 64. The QCs of the two policies
   // are always apart: the QCs on blocks with the second policy pending, between them, carry pending-policy votes.
   uint64_t expected_batches = 0, expected_batched = 0, expected_unbatched = 0, with_pending = 0;
   std::optional<vote_bitset_t> run_key;
   uint64_t run_length = 0;
   auto close_run = [&]() {
      const uint64_t max_batch = deferred_qc_config::default_max_batch_size;
      const uint64_t full      = run_length / max_batch;
      const uint64_t rest      = run_length % max_batch;
      expected_batches += full + (rest > 1 ? 1 : 0);
      expected_batched += full * max_batch + (rest > 1 ? rest : 0);
      expected_unbatched += rest == 1 ? 1 : 0;
      run_length = 0;
      run_key.reset();
   };
   for (const auto& b : blocks) {
      if (!b->qc)
         continue;
      const qc_t& qc = *b->qc;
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
   BOOST_REQUIRE_GT(with_pending, 0u);   // the change put QCs with a pending policy on the chain
   BOOST_REQUIRE_GT(expected_batches, 1u);

   syncing_node node(sync_config(), 1);
   node.verifier().testing_pause(true);
   node.push(blocks, 0, blocks.size());
   node.verifier().testing_pause(false);
   node.settle();

   const deferred_qc_verifier::metrics_t m = node.verifier().metrics();
   BOOST_CHECK_EQUAL(m.qcs_failed, 0u);
   BOOST_CHECK_EQUAL(m.qcs_verified, count_with_qc(blocks));
   BOOST_CHECK_EQUAL(m.batches, expected_batches);
   BOOST_CHECK_EQUAL(m.batched_qcs, expected_batched);
   BOOST_CHECK_EQUAL(m.unbatched_qcs, expected_unbatched);
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks.back()->calculate_id());
   BOOST_CHECK(!node.lib_passed_verified_point);
   BOOST_REQUIRE(node.control().head_active_finalizer_policy());
   BOOST_CHECK(*node.control().head_active_finalizer_policy() == *source.producer.control->head_active_finalizer_policy());
} FC_LOG_AND_RETHROW()

/// Reaching the head: a block newer than the minimum age waits for the deferred checks still outstanding, then is
/// checked before it is accepted, as without deferral, and is never past the verified point.
BOOST_AUTO_TEST_CASE(reaching_head_checks_before_accept) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t half = blocks.size() / 2;

   syncing_node node(sync_config(), 2);
   node.verifier().testing_pause(true);
   node.push(blocks, 0, half);
   BOOST_REQUIRE_GT(node.verifier().metrics().unverified_blocks, 0u);

   node.verifier().set_min_block_age(near_head_age);
   auto near_head = std::async(std::launch::async, [&]() {
      return node.control().accept_block(blocks[half]->calculate_id(), blocks[half]);
   });
   BOOST_CHECK(near_head.wait_for(blocked_window) == std::future_status::timeout); // waits for the deferred checks
   node.verifier().testing_pause(false);
   BOOST_REQUIRE(near_head.wait_for(wait_limit) == std::future_status::ready);
   BOOST_CHECK(near_head.get().block.has_value());
   BOOST_CHECK_EQUAL(node.verifier().metrics().unverified_blocks, 0u);
   BOOST_CHECK(!node.verifier().is_unverified(blocks[half]->calculate_id()));
   node.chain->apply_blocks();

   const uint64_t deferred_checks = node.verifier().metrics().qcs_verified;
   for (size_t i = half + 1; i < blocks.size(); ++i) {
      node.push(blocks[i]);
      BOOST_CHECK(!node.verifier().is_unverified(blocks[i]->calculate_id()));
   }
   BOOST_CHECK_EQUAL(node.verifier().metrics().qcs_verified, deferred_checks); // none deferred near the head
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks.back()->calculate_id());

   // a forged QC near the head is rejected before acceptance, as without deferral
   syncing_node checker(sync_config(), 2);
   checker.verifier().set_min_block_age(near_head_age);
   const size_t bad = first_with_qc(blocks, half);
   checker.push(blocks, 0, bad);
   BOOST_CHECK_THROW(checker.push(forge_qc(blocks[bad], blocks[first_with_qc(blocks, bad + 1)])), invalid_qc_signature);
} FC_LOG_AND_RETHROW()

/// In irreversible read mode blocks are applied only as they become irreversible, so no block past the verified
/// point is applied: a forged QC leaves the head below it, its branch is removed, and the honest copy syncs.
BOOST_AUTO_TEST_CASE(irreversible_mode_bad_qc) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t bad = first_with_qc(blocks, blocks.size() / 2);
   const signed_block_ptr forged = forge_qc(blocks[bad], blocks[first_with_qc(blocks, bad + 1)]);

   syncing_node node(sync_config(), 2, db_read_mode::IRREVERSIBLE);
   node.verifier().testing_pause(true);
   node.push(blocks, 0, bad);
   node.push(forged);
   node.push(blocks, bad + 1, blocks.size());
   BOOST_CHECK_LT(node.control().head().block_num(), blocks[first_with_qc(blocks)]->block_num());

   node.verifier().testing_pause(false);
   node.settle();
   BOOST_CHECK(node.failures() == std::vector<block_id_type>{forged->calculate_id()});
   BOOST_CHECK(!node.control().block_exists(forged->calculate_id()));
   BOOST_CHECK_LT(node.control().head().block_num(), blocks[bad]->block_num());
   BOOST_CHECK(!node.lib_passed_verified_point);

   node.push(blocks, bad, blocks.size());
   node.settle();
   BOOST_CHECK_GT(node.control().head().block_num(), blocks[bad]->block_num());
   const signed_block_ptr logged = node.control().fetch_block_by_number(blocks[bad]->block_num());
   BOOST_REQUIRE(logged && logged->qc);
   BOOST_CHECK(logged->qc->active_policy_sig.sig.equal(blocks[bad]->qc->active_policy_sig.sig));
} FC_LOG_AND_RETHROW()

/// When the outstanding checks cannot finish at shutdown, the blocks past the verified point are removed before the
/// fork database is persisted: the restarted node resumes from the verified point.
BOOST_AUTO_TEST_CASE(restart_when_checks_cannot_finish) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t mid = first_with_qc(blocks, blocks.size() / 2);

   syncing_node node(sync_config(), 2);
   node.push(blocks, 0, mid);
   node.settle();
   node.verifier().testing_pause(true);
   node.push(blocks, mid, blocks.size());
   BOOST_REQUIRE(node.verifier().is_unverified(blocks[mid]->calculate_id()));
   node.verifier().stop();

   node.restart();
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks[mid]->previous);
   BOOST_CHECK(!node.control().block_exists(blocks[mid]->calculate_id()));
   BOOST_CHECK_EQUAL(node.verifier().metrics().unverified_blocks, 0u);

   node.push(blocks, mid, blocks.size());
   node.settle();
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks.back()->calculate_id());
   BOOST_CHECK(!node.lib_passed_verified_point);
} FC_LOG_AND_RETHROW()

/// Shutdown finishes the outstanding checks and removes a failed branch before the fork database is persisted, so a
/// restarted node never holds a block whose QC was not checked.
BOOST_AUTO_TEST_CASE(restart_after_unverified_blocks) try {
   producing_chain source;
   const std::vector<signed_block_ptr> blocks = source.blocks();
   const size_t bad = first_with_qc(blocks, blocks.size() / 2);
   const signed_block_ptr forged = forge_qc(blocks[bad], blocks[first_with_qc(blocks, bad + 1)]);

   syncing_node node(sync_config(), 2);
   node.verifier().testing_pause(true);
   node.push(blocks, 0, bad);
   node.push(forged);
   node.push(blocks, bad + 1, blocks.size());
   BOOST_CHECK_GT(node.verifier().metrics().unverified_blocks, 0u);

   node.restart();
   // the failure found while shutting down is not reported: what the handler calls may be gone by then
   BOOST_CHECK(node.failures().empty());
   BOOST_CHECK(!node.control().block_exists(forged->calculate_id()));
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks[bad]->previous);
   BOOST_CHECK_EQUAL(node.verifier().metrics().unverified_blocks, 0u);
   BOOST_CHECK_LT(node.lib(), blocks[bad]->block_num());

   node.push(blocks, bad, blocks.size());
   node.settle();
   BOOST_CHECK_EQUAL(node.control().head().id(), blocks.back()->calculate_id());
   BOOST_CHECK_GT(node.lib(), blocks[bad]->block_num());
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
