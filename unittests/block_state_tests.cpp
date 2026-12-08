#include <finality_test_cluster.hpp>

#include <sysio/chain/block_state.hpp>
#include <sysio/testing/tester.hpp>

#include <fc/exception/exception.hpp>
#include <fc/crypto/bls_private_key.hpp>
#include <fc/crypto/bls_utils.hpp>

#include <boost/test/unit_test.hpp>

using namespace sysio::chain;
using namespace fc::crypto::bls;

// Accessor reaches into block_handle's private internal() for tests that need
// the underlying block_state_ptr. block_handle declares friend block_handle_accessor.
namespace sysio::chain {
   struct block_handle_accessor {
      static const block_state_ptr& get_bsp(const block_handle& h) { return h.internal(); }
   };
}

BOOST_AUTO_TEST_SUITE(block_state_tests)

BOOST_AUTO_TEST_CASE(aggregate_vote_test) try {
   digest_type block_id(fc::sha256("0000000000000000000000000000001"));
   digest_type strong_digest(fc::sha256("0000000000000000000000000000002"));
   weak_digest_t weak_digest(create_weak_digest(strong_digest));

   const size_t num_finalizers = 3;

   // initialize a set of private keys for active finalizers
   std::vector<bls_private_key> active_private_keys {
      bls_private_key("PVT_BLS_foNjZTu0k6qM5ftIrqC5G_sim1Rg7wq3cRUaJGvNtm2rM89K"),
      bls_private_key("PVT_BLS_FWK1sk_DJnoxNvUNhwvJAYJFcQAFtt_mCtdQCUPQ4jN1K7eT"),
      bls_private_key("PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW"),
   };

   std::vector<bls_private_key> pending_private_keys {
      bls_private_key("PVT_BLS_0d8dsux83r42Qg8CHgAqIuSsn9AV-QdCzx3tPj0K8yOJA_qb"),
      bls_private_key("PVT_BLS_74crPc__6BlpoQGvWjkHmUdzcDKh8QaiN_GtU4SD0QAi4BHY"),
      bls_private_key("PVT_BLS_foNjZTu0k6qM5ftIrqC5G_sim1Rg7wq3cRUaJGvNtm2rM89K"),
   };

   // construct active finalizers
   std::vector<bls_public_key> active_public_keys(num_finalizers);
   std::vector<finalizer_authority> active_finalizers(num_finalizers);
   for (size_t i = 0; i < num_finalizers; ++i) {
      active_public_keys[i] = active_private_keys[i].get_public_key();
      active_finalizers[i] = finalizer_authority{ "test", 1, active_public_keys[i] };
   }

   // construct pending finalizers
   std::vector<bls_public_key> pending_public_keys(num_finalizers);
   std::vector<finalizer_authority> pending_finalizers(num_finalizers);
   for (size_t i = 0; i < num_finalizers; ++i) {
      pending_public_keys[i] = pending_private_keys[i].get_public_key();
      pending_finalizers[i] = finalizer_authority{ "test", 1, pending_public_keys[i] };
   }

   {  // all finalizers can aggregate votes
      block_state_ptr bsp = std::make_shared<block_state>();
      bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( 10, 15, active_finalizers );
      bsp->strong_digest = strong_digest;
      bsp->weak_digest = weak_digest;
      bsp->aggregating_qc = aggregating_qc_t{ bsp->active_finalizer_policy, {} };

      for (size_t i = 0; i < num_finalizers; ++i) {
         bool strong = (i % 2 == 0); // alternate strong and weak
         auto sig = strong ? active_private_keys[i].sign_sha256(strong_digest) : active_private_keys[i].sign_raw(weak_digest);
         vote_message vote{ block_id, strong, active_public_keys[i], sig };
         BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == vote_result_t::success);
      }
   }

   {  // all finalizers can aggregate votes with pending
      block_state_ptr bsp = std::make_shared<block_state>();
      bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( 10, 15, active_finalizers );
      bsp->pending_finalizer_policy = { bsp->block_num(), std::make_shared<finalizer_policy>( 11, 15, pending_finalizers ) };
      bsp->strong_digest = strong_digest;
      bsp->weak_digest = weak_digest;
      bsp->aggregating_qc = aggregating_qc_t{ bsp->active_finalizer_policy, bsp->pending_finalizer_policy->second };

      for (size_t i = 0; i < num_finalizers; ++i) {
         bool strong = (i % 2 == 0); // alternate strong and weak
         auto sig = strong ? active_private_keys[i].sign_sha256(strong_digest) : active_private_keys[i].sign_raw(weak_digest);
         vote_message vote{ block_id, strong, active_public_keys[i], sig };
         BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == vote_result_t::success);
      }
      for (size_t i = 0; i < num_finalizers; ++i) {
         vote_result_t expected_vote_status = vote_result_t::success;
         if (std::ranges::find(active_public_keys, pending_public_keys[i]) != active_public_keys.end())
            expected_vote_status = vote_result_t::duplicate;
         bool strong = (i % 2 == 0); // alternate strong and weak
         auto sig = strong ? pending_private_keys[i].sign_sha256(strong_digest) : pending_private_keys[i].sign_raw(weak_digest);
         vote_message vote{ block_id, strong, pending_public_keys[i], sig };
         BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == expected_vote_status);
      }
   }

   {  // public and private keys mismatched
      block_state_ptr bsp = std::make_shared<block_state>();
      bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( 10, 15, active_finalizers );
      bsp->strong_digest = strong_digest;
      bsp->aggregating_qc = aggregating_qc_t{ bsp->active_finalizer_policy, {} };

      vote_message vote {block_id, true, active_public_keys[0], active_private_keys[1].sign_sha256(strong_digest) };
      BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result != vote_result_t::success);
   }

   {  // duplicate votes
      block_state_ptr bsp = std::make_shared<block_state>();
      bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( 10, 15, active_finalizers );
      bsp->strong_digest = strong_digest;
      bsp->aggregating_qc = aggregating_qc_t{ bsp->active_finalizer_policy, {} };

      vote_message vote {block_id, true, active_public_keys[0], active_private_keys[0].sign_sha256(strong_digest) };
      BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == vote_result_t::success);
      BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == vote_result_t::duplicate);
   }

   {  // public key does not exist in active finalizer set
      block_state_ptr bsp = std::make_shared<block_state>();
      bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( 10, 15, active_finalizers );
      bsp->strong_digest = strong_digest;
      bsp->aggregating_qc = aggregating_qc_t{ bsp->active_finalizer_policy, {} };

      bls_private_key new_private_key{ "PVT_BLS_Wfs3KzfTI2P5F85PnoHXLnmYgSbp-XpebIdS6BUCHXOKmKXK" };
      bls_public_key new_public_key{ new_private_key.get_public_key() };

      vote_message vote {block_id, true, new_public_key, active_private_keys[0].sign_sha256(strong_digest) };
      BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result != vote_result_t::success);
   }

   {  // public key does not exist in active & pending finalizer sets
      block_state_ptr bsp = std::make_shared<block_state>();
      bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( 10, 15, active_finalizers );
      bsp->pending_finalizer_policy = { bsp->block_num(), std::make_shared<finalizer_policy>( 11, 15, pending_finalizers ) };
      bsp->strong_digest = strong_digest;
      bsp->aggregating_qc = aggregating_qc_t{ bsp->active_finalizer_policy, bsp->pending_finalizer_policy->second };

      bls_private_key new_private_key{ "PVT_BLS_Wfs3KzfTI2P5F85PnoHXLnmYgSbp-XpebIdS6BUCHXOKmKXK" };
      bls_public_key new_public_key{ new_private_key.get_public_key() };

      vote_message vote {block_id, true, new_public_key, active_private_keys[0].sign_sha256(strong_digest) };
      BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == vote_result_t::unknown_public_key);
   }
} FC_LOG_AND_RETHROW();

// A block is recent while younger than recent_block_max_age and not from the future.
BOOST_AUTO_TEST_CASE(is_recent_test) try {
   const fc::time_point   now            = fc::time_point::from_iso_string("2026-01-01T00:00:00.000");
   const fc::microseconds block_interval = fc::milliseconds(config::block_interval_ms);

   block_state bs;
   auto timestamped = [&](fc::time_point t) -> const block_state& {
      bs.header.timestamp = block_timestamp_type{t};
      BOOST_REQUIRE_EQUAL(bs.timestamp().to_time_point(), t);
      return bs;
   };

   BOOST_CHECK(!timestamped(now - block_state::recent_block_max_age).is_recent(now));
   BOOST_CHECK(timestamped(now - block_state::recent_block_max_age + block_interval).is_recent(now));
   BOOST_CHECK(timestamped(now).is_recent(now));

   BOOST_CHECK(!timestamped(now + config::allowed_clock_skew).header.is_from_the_future(now));
   BOOST_CHECK(timestamped(now + config::allowed_clock_skew).is_recent(now));

   BOOST_CHECK(timestamped(now + config::allowed_clock_skew + block_interval).header.is_from_the_future(now));
   BOOST_CHECK(!timestamped(now + config::allowed_clock_skew + block_interval).is_recent(now));
   BOOST_CHECK(!timestamped(now + fc::hours(1)).is_recent(now));

   // A clock reading less than recent_block_max_age after the block timestamp epoch.
   const fc::time_point epoch = block_timestamp_type{}.to_time_point();
   BOOST_CHECK(timestamped(epoch + block_interval).is_recent(epoch + block_interval));
   BOOST_CHECK(timestamped(epoch).is_recent(epoch + block_interval));
} FC_LOG_AND_RETHROW();

// A block is too old once it is recent_block_max_age old. A block from the future is not recent, but not too old.
BOOST_AUTO_TEST_CASE(is_too_old_test) try {
   const fc::time_point   now            = fc::time_point::from_iso_string("2026-01-01T00:00:00.000");
   const fc::microseconds block_interval = fc::milliseconds(config::block_interval_ms);

   block_state bs;
   auto timestamped = [&](fc::time_point t) -> const block_state& {
      bs.header.timestamp = block_timestamp_type{t};
      return bs;
   };

   BOOST_CHECK(timestamped(now - block_state::recent_block_max_age).is_too_old(now));
   BOOST_CHECK(timestamped(now - fc::hours(1)).is_too_old(now));
   BOOST_CHECK(!timestamped(now - block_state::recent_block_max_age + block_interval).is_too_old(now));
   BOOST_CHECK(!timestamped(now).is_too_old(now));

   const fc::time_point future = now + config::allowed_clock_skew + block_interval;
   BOOST_CHECK(!timestamped(future).is_too_old(now));
   BOOST_CHECK(!timestamped(future).is_recent(now));

   // A clock reading less than recent_block_max_age after the block timestamp epoch.
   const fc::time_point epoch = block_timestamp_type{}.to_time_point();
   BOOST_CHECK(!timestamped(epoch).is_too_old(epoch + block_interval));
} FC_LOG_AND_RETHROW();

void do_quorum_test(const std::vector<uint64_t>& weights,
                    uint64_t threshold,
                    bool strong,
                    const std::vector<bool>& to_vote,
                    bool expected_quorum,
                    bool include_pending) {
   digest_type block_id(fc::sha256("0000000000000000000000000000001"));
   digest_type strong_digest(fc::sha256("0000000000000000000000000000002"));
   auto weak_digest(create_weak_digest(strong_digest));

   // initialize a set of private keys
   std::vector<bls_private_key> active_private_keys {
      bls_private_key("PVT_BLS_foNjZTu0k6qM5ftIrqC5G_sim1Rg7wq3cRUaJGvNtm2rM89K"),
      bls_private_key("PVT_BLS_FWK1sk_DJnoxNvUNhwvJAYJFcQAFtt_mCtdQCUPQ4jN1K7eT"),
      bls_private_key("PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW")
   };
   std::vector<bls_private_key> pending_private_keys {
      bls_private_key("PVT_BLS_0d8dsux83r42Qg8CHgAqIuSsn9AV-QdCzx3tPj0K8yOJA_qb"),
      bls_private_key("PVT_BLS_74crPc__6BlpoQGvWjkHmUdzcDKh8QaiN_GtU4SD0QAi4BHY"),
      bls_private_key("PVT_BLS_Wfs3KzfTI2P5F85PnoHXLnmYgSbp-XpebIdS6BUCHXOKmKXK")
   };

   const size_t num_finalizers = active_private_keys.size();

   // construct active finalizers
   std::vector<bls_public_key> active_public_keys(num_finalizers);
   std::vector<finalizer_authority> active_finalizers(num_finalizers);
   for (size_t i = 0; i < num_finalizers; ++i) {
      active_public_keys[i] = active_private_keys[i].get_public_key();
      active_finalizers[i] = finalizer_authority{ "active", weights[i], active_public_keys[i] };
   }

   // construct pending finalizers
   std::vector<bls_public_key> pending_public_keys(num_finalizers);
   std::vector<finalizer_authority> pending_finalizers(num_finalizers);
   for (size_t i = 0; include_pending && i < num_finalizers; ++i) {
      pending_public_keys[i] = pending_private_keys[i].get_public_key();
      pending_finalizers[i] = finalizer_authority{ "pending", weights[i], pending_public_keys[i] };
   }

   block_state_ptr bsp = std::make_shared<block_state>();
   constexpr uint32_t generation = 1;
   bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( generation, threshold, active_finalizers );
   if (include_pending) {
      bsp->pending_finalizer_policy = {bsp->block_num(), std::make_shared<finalizer_policy>( generation, threshold, pending_finalizers )};
   }
   bsp->strong_digest = strong_digest;
   bsp->weak_digest = weak_digest;
   bsp->aggregating_qc = aggregating_qc_t{ bsp->active_finalizer_policy, bsp->pending_finalizer_policy ? bsp->pending_finalizer_policy->second : finalizer_policy_ptr{} };

   for (size_t i = 0; i < num_finalizers; ++i) {
      if( to_vote.at(i) ) {
         auto sig = strong ? active_private_keys[i].sign_sha256(strong_digest) : active_private_keys[i].sign_raw(weak_digest);
         vote_message vote{ block_id, strong, active_public_keys[i], sig };
         BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == vote_result_t::success);
      }
   }
   for (size_t i = 0; i < num_finalizers; ++i) {
      auto vote_index = i + num_finalizers;
      if (vote_index >= to_vote.size())
         break;
      if( to_vote.at(vote_index) ) {
         auto sig = strong ? pending_private_keys[i].sign_sha256(strong_digest) : pending_private_keys[i].sign_raw(weak_digest);
         vote_message vote{ block_id, strong, pending_public_keys[i], sig };
         BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == vote_result_t::success);
      }
   }

   BOOST_REQUIRE_EQUAL(bsp->aggregating_qc.is_quorum_met(), expected_quorum);
}

BOOST_AUTO_TEST_CASE(quorum_test) try {
   std::vector<uint64_t> weights{1, 3, 5};
   constexpr uint64_t threshold = 4;

   { // 1 strong vote, quorum not met
      constexpr bool strong = true;
      std::vector<bool> to_vote{true, false, false}; // finalizer 0 voting
      constexpr bool expected_quorum_met = false;
      bool include_pending = false;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
      include_pending = true;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
   }

   { // 2 strong votes, quorum met
      constexpr bool strong = true;
      std::vector<bool> to_vote{true, true, false}; // finalizers 0 and 1 voting
      bool expected_quorum_met = true;
      bool include_pending = false;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
      // not met with pending
      include_pending = true;
      expected_quorum_met = false;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
      // vote for pending, quorum now met
      to_vote.push_back(true);
      to_vote.push_back(true);
      to_vote.push_back(false);
      expected_quorum_met = true;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
   }

   { // 1 strong vote, quorum met
      constexpr bool strong = true;
      std::vector<bool> to_vote{false, false, true}; // finalizer 2 voting
      bool expected_quorum_met = true;
      bool include_pending = false;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending);
      // not met with pending
      include_pending = true;
      expected_quorum_met = false;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
      // vote for pending, quorum now met
      to_vote.push_back(false);
      to_vote.push_back(false);
      to_vote.push_back(true);
      expected_quorum_met = true;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
   }

   { // 1 weak vote, quorum not met
      constexpr bool strong = false;
      std::vector<bool> to_vote{true, false, false}; // finalizer 0 voting
      constexpr bool expected_quorum_met = false;
      bool include_pending = false;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
      include_pending = true;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
   }

   { // 2 weak votes, quorum met
      constexpr bool strong = false;
      std::vector<bool> to_vote{true, true, false}; // finalizers 0 and 1 voting
      bool expected_quorum_met = true;
      bool include_pending = false;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
      // not met with pending
      include_pending = true;
      expected_quorum_met = false;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
      // vote for pending, quorum now met
      to_vote.push_back(true);
      to_vote.push_back(true);
      to_vote.push_back(false);
      expected_quorum_met = true;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
   }

   { // 1 weak vote, quorum met
      constexpr bool strong = false;
      std::vector<bool> to_vote{false, false, true}; // finalizer 2 voting
      bool expected_quorum_met = true;
      bool include_pending = false;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
      // not met with pending
      include_pending = true;
      expected_quorum_met = false;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
      // vote for pending, quorum now met
      to_vote.push_back(false);
      to_vote.push_back(false);
      to_vote.push_back(true);
      expected_quorum_met = true;
      do_quorum_test( weights, threshold, strong, to_vote, expected_quorum_met, include_pending );
   }
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(verify_qc_test) try {
   // prepare digests
   digest_type strong_digest(fc::sha256("0000000000000000000000000000002"));
   auto weak_digest(create_weak_digest(strong_digest));

   // initialize a set of private keys
   std::vector<bls_private_key> active_private_keys {
      bls_private_key("PVT_BLS_foNjZTu0k6qM5ftIrqC5G_sim1Rg7wq3cRUaJGvNtm2rM89K"),
      bls_private_key("PVT_BLS_FWK1sk_DJnoxNvUNhwvJAYJFcQAFtt_mCtdQCUPQ4jN1K7eT"),
      bls_private_key("PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW"),
   };
   auto num_finalizers = active_private_keys.size();

   // construct finalizers, with weight 1, 2, 3 respectively
   std::vector<bls_public_key> active_public_keys(num_finalizers);
   std::vector<finalizer_authority> active_finalizers(num_finalizers);
   for (size_t i = 0; i < num_finalizers; ++i) {
      active_public_keys[i] = active_private_keys[i].get_public_key();
      uint64_t weight = i + 1;
      active_finalizers[i] = finalizer_authority{ "test", weight, active_public_keys[i] };
   }

   // construct a test bsp
   block_state_ptr bsp = std::make_shared<block_state>();
   constexpr uint32_t generation = 1;
   constexpr uint64_t threshold = 4; // 2/3 of total weights of 6
   bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( generation, threshold, active_finalizers );
   bsp->strong_digest = strong_digest;
   bsp->weak_digest = weak_digest;

   {  // valid strong QC
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(0);  // finalizer 0 voted with weight 1
      strong_votes.set(2);  // finalizer 2 voted with weight 3

      bls_signature sig_0 = active_private_keys[0].sign_sha256(strong_digest);
      bls_signature sig_2 = active_private_keys[2].sign_sha256(strong_digest);
      bls_aggregate_signature agg_sig;
      agg_sig.aggregate(sig_0);
      agg_sig.aggregate(sig_2);

      // create a qc_sig_t
      qc_sig_t qc_sig{strong_votes, {}, agg_sig};
      qc_t qc{bsp->block_num(), qc_sig, {}};

      BOOST_REQUIRE_NO_THROW( bsp->verify_qc(qc) );
   }

   {  // valid weak QC
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(0);  // finalizer 0 voted with weight 1
      bls_signature strong_sig = active_private_keys[0].sign_sha256(strong_digest);

      vote_bitset_t weak_votes(num_finalizers);
      weak_votes.set(2);  // finalizer 2 voted with weight 3
      bls_signature weak_sig = active_private_keys[2].sign_raw(weak_digest);

      bls_aggregate_signature agg_sig;
      agg_sig.aggregate(strong_sig);
      agg_sig.aggregate(weak_sig);

      qc_sig_t qc_sig(strong_votes, weak_votes, agg_sig);
      qc_t qc{bsp->block_num(), qc_sig, {}};
      BOOST_REQUIRE_NO_THROW( bsp->verify_qc(qc) );
   }

   {  // valid strong QC signed by all finalizers
      vote_bitset_t strong_votes(num_finalizers);
      std::vector<bls_signature> sigs(num_finalizers);
      bls_aggregate_signature agg_sig;

      for (auto i = 0u; i < num_finalizers; ++i) {
         strong_votes.set(i);
         sigs[i] = active_private_keys[i].sign_sha256(strong_digest);
         agg_sig.aggregate(sigs[i]);
      }

      // create a qc_sig_t
      qc_sig_t qc_sig(strong_votes, {}, agg_sig);
      qc_t qc{bsp->block_num(), qc_sig, {}};

      BOOST_REQUIRE_NO_THROW( bsp->verify_qc(qc) );
   }

   {  // valid weak QC signed by all finalizers
      vote_bitset_t weak_votes(num_finalizers);
      std::vector<bls_signature> sigs(num_finalizers);
      bls_aggregate_signature agg_sig;

      for (auto i = 0u; i < num_finalizers; ++i) {
         weak_votes.set(i);
         sigs[i] = active_private_keys[i].sign_raw(weak_digest);
         agg_sig.aggregate(sigs[i]);
      }

      // create a qc_sig_t
      qc_sig_t qc_sig({}, weak_votes, agg_sig);
      qc_t qc{bsp->block_num(), qc_sig, {}};

      BOOST_REQUIRE_NO_THROW( bsp->verify_qc(qc) );
   }

   {  // strong QC quorum not met
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(2);  // finalizer 2 voted with weight 3 (threshold is 4)

      bls_aggregate_signature agg_sig;
      bls_signature sig_2 = active_private_keys[2].sign_sha256(strong_digest);
      agg_sig.aggregate(sig_2);

      // create a qc_sig_t
      qc_sig_t qc_sig(strong_votes, {}, agg_sig);
      qc_t qc{bsp->block_num(), qc_sig, {}};

      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc, sysio::testing::fc_exception_message_starts_with("strong quorum is not met") );
   }

   {  // weak QC quorum not met
      vote_bitset_t weak_votes(num_finalizers);
      weak_votes.set(2);  // finalizer 2 voted with weight 3 (threshold is 4)

      bls_aggregate_signature agg_sig;
      bls_signature sig_2 = active_private_keys[2].sign_raw(weak_digest);
      agg_sig.aggregate(sig_2);

      // create a qc_sig_t
      qc_sig_t qc_sig({}, weak_votes, agg_sig);
      qc_t qc{bsp->block_num(), qc_sig, {}};

      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc, sysio::testing::fc_exception_message_starts_with("weak quorum is not met") );
   }

   {  // strong QC bitset size does not match number of finalizers in the policy

      // construct vote bitset with a size greater than num_finalizers
      vote_bitset_t strong_votes(num_finalizers + 1);

      // vote by finalizer 0
      strong_votes.set(0);

      // aggregate votes
      bls_aggregate_signature agg_sig;
      bls_signature sig = active_private_keys[0].sign_sha256(strong_digest);
      agg_sig.aggregate(sig);

      // create a qc_sig_t
      qc_sig_t qc_sig(strong_votes, {}, agg_sig);
      qc_t qc{bsp->block_num(), qc_sig, {}};

      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc, sysio::testing::fc_exception_message_starts_with("vote bitset size is not the same as the number of finalizers") );
   }

   {  // weak QC bitset size does not match number of finalizers in the policy

      // construct vote bitset with a size less than num_finalizers
      vote_bitset_t weak_votes(num_finalizers - 1);

      // vote by finalizer 0
      weak_votes.set(0);

      // aggregate votes
      bls_aggregate_signature agg_sig;
      bls_signature sig = active_private_keys[0].sign_raw(weak_digest);
      agg_sig.aggregate(sig);

      // create a qc_sig_t
      qc_sig_t qc_sig({}, weak_votes, agg_sig);
      qc_t qc{bsp->block_num(), qc_sig, {}};

      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc, sysio::testing::fc_exception_message_starts_with("vote bitset size is not the same as the number of finalizers") );
   }

   {  // strong QC with a wrong signing private key
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(0);  // finalizer 0 voted with weight 1
      strong_votes.set(2);  // finalizer 2 voted with weight 3

      bls_signature sig_0 = active_private_keys[0].sign_sha256(strong_digest);
      bls_signature sig_2 = active_private_keys[1].sign_sha256(strong_digest); // signed by finalizer 1 which is not set in strong_votes
      bls_aggregate_signature sig;
      sig.aggregate(sig_0);
      sig.aggregate(sig_2);

      // create a qc_sig_t
      qc_sig_t qc_sig(strong_votes, {}, sig);
      qc_t qc{bsp->block_num(), qc_sig, {}};

      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc_signature, sysio::testing::fc_exception_message_is("qc signature validation failed") );
   }

   {  // strong QC with a wrong digest
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(0);  // finalizer 0 voted with weight 1
      strong_votes.set(2);  // finalizer 2 voted with weight 3

      bls_signature sig_0 = active_private_keys[0].sign_raw(weak_digest); // should have used strong digest
      bls_signature sig_2 = active_private_keys[2].sign_sha256(strong_digest);
      bls_aggregate_signature sig;
      sig.aggregate(sig_0);
      sig.aggregate(sig_2);

      // create a qc_sig_t
      qc_sig_t qc_sig(strong_votes, {}, sig);
      qc_t qc{bsp->block_num(), qc_sig, {}};

      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc_signature, sysio::testing::fc_exception_message_is("qc signature validation failed") );
   }

   {  // weak QC with a wrong signing private key
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(0);  // finalizer 0 voted with weight 1
      bls_signature strong_sig = active_private_keys[0].sign_sha256(strong_digest);

      vote_bitset_t weak_votes(num_finalizers);
      weak_votes.set(2);  // finalizer 2 voted with weight 3
      bls_signature weak_sig = active_private_keys[1].sign_raw(weak_digest); // wrong key

      bls_aggregate_signature sig;
      sig.aggregate(strong_sig);
      sig.aggregate(weak_sig);

      qc_sig_t qc_sig(strong_votes, weak_votes, sig);
      qc_t qc{bsp->block_num(), qc_sig, {}};
      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc_signature, sysio::testing::fc_exception_message_is("qc signature validation failed") );
   }

   {  // weak QC with a wrong digest
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(0);  // finalizer 0 voted with weight 1
      bls_signature strong_sig = active_private_keys[0].sign_raw(weak_digest); // wrong digest

      vote_bitset_t weak_votes(num_finalizers);
      weak_votes.set(2);  // finalizer 2 voted with weight 3
      bls_signature weak_sig = active_private_keys[2].sign_raw(weak_digest);

      bls_aggregate_signature sig;
      sig.aggregate(strong_sig);
      sig.aggregate(weak_sig);

      qc_sig_t qc_sig(strong_votes, weak_votes, sig);
      qc_t qc{bsp->block_num(), qc_sig, {}};
      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc_signature, sysio::testing::fc_exception_message_is("qc signature validation failed") );
   }
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(verify_qc_test_with_pending) try {
   // prepare digests
   digest_type strong_digest(fc::sha256("0000000000000000000000000000002"));
   auto weak_digest(create_weak_digest(strong_digest));

   // initialize a set of private keys
   std::vector<bls_private_key> active_private_keys {
      bls_private_key("PVT_BLS_foNjZTu0k6qM5ftIrqC5G_sim1Rg7wq3cRUaJGvNtm2rM89K"),
      bls_private_key("PVT_BLS_FWK1sk_DJnoxNvUNhwvJAYJFcQAFtt_mCtdQCUPQ4jN1K7eT"),
      bls_private_key("PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW"),
   };
   auto num_finalizers = active_private_keys.size();

   // construct active finalizers, with weight 1, 2, 3 respectively
   std::vector<bls_public_key> active_public_keys(num_finalizers);
   std::vector<finalizer_authority> active_finalizers(num_finalizers);
   for (size_t i = 0; i < num_finalizers; ++i) {
      active_public_keys[i] = active_private_keys[i].get_public_key();
      uint64_t weight = i + 1;
      active_finalizers[i] = finalizer_authority{ "test", weight, active_public_keys[i] };
   }

   std::vector<bls_private_key> pending_private_keys {
      bls_private_key("PVT_BLS_0d8dsux83r42Qg8CHgAqIuSsn9AV-QdCzx3tPj0K8yOJA_qb"),
      bls_private_key("PVT_BLS_74crPc__6BlpoQGvWjkHmUdzcDKh8QaiN_GtU4SD0QAi4BHY"),
      bls_private_key("PVT_BLS_Wfs3KzfTI2P5F85PnoHXLnmYgSbp-XpebIdS6BUCHXOKmKXK"),
   };

   // construct pending finalizers, with weight 1, 2, 3 respectively
   std::vector<bls_public_key> pending_public_keys(num_finalizers);
   std::vector<finalizer_authority> pending_finalizers(num_finalizers);
   for (size_t i = 0; i < num_finalizers; ++i) {
      pending_public_keys[i] = pending_private_keys[i].get_public_key();
      uint64_t weight = i + 1;
      pending_finalizers[i] = finalizer_authority{ "test", weight, pending_public_keys[i] };
   }

   // construct a test bsp
   block_state_ptr bsp = std::make_shared<block_state>();
   constexpr uint32_t generation = 1;
   constexpr uint64_t threshold = 4; // 2/3 of total weights of 6
   bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( generation, threshold, active_finalizers );
   bsp->pending_finalizer_policy = { bsp->block_num(), std::make_shared<finalizer_policy>( generation+1, threshold, pending_finalizers ) };
   bsp->strong_digest = strong_digest;
   bsp->weak_digest = weak_digest;

   {  // valid strong QC
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(0);  // finalizer 0 voted with weight 1
      strong_votes.set(2);  // finalizer 2 voted with weight 3

      bls_aggregate_signature active_agg_sig;
      active_agg_sig.aggregate(active_private_keys[0].sign_sha256(strong_digest));
      active_agg_sig.aggregate(active_private_keys[2].sign_sha256(strong_digest));

      bls_aggregate_signature pending_agg_sig;
      pending_agg_sig.aggregate(pending_private_keys[0].sign_sha256(strong_digest));
      pending_agg_sig.aggregate(pending_private_keys[2].sign_sha256(strong_digest));

      // create qc_sig_t
      qc_sig_t active_qc_sig{strong_votes, {}, active_agg_sig};
      qc_sig_t pending_qc_sig{strong_votes, {}, pending_agg_sig};
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};
      bsp->verify_qc(qc);
      BOOST_CHECK_NO_THROW( bsp->verify_qc(qc) );
   }

   {  // valid weak QC
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(0);  // finalizer 0 voted with weight 1
      bls_signature active_strong_sig = active_private_keys[0].sign_sha256(strong_digest);
      bls_signature pending_strong_sig = pending_private_keys[0].sign_sha256(strong_digest);

      vote_bitset_t weak_votes(num_finalizers);
      weak_votes.set(2);  // finalizer 2 voted with weight 3
      bls_signature active_weak_sig = active_private_keys[2].sign_raw(weak_digest);
      bls_signature pending_weak_sig = pending_private_keys[2].sign_raw(weak_digest);

      bls_aggregate_signature active_agg_sig;
      active_agg_sig.aggregate(active_strong_sig);
      active_agg_sig.aggregate(active_weak_sig);
      bls_aggregate_signature pending_agg_sig;
      pending_agg_sig.aggregate(pending_strong_sig);
      pending_agg_sig.aggregate(pending_weak_sig);

      qc_sig_t active_qc_sig(strong_votes, weak_votes, active_agg_sig);
      qc_sig_t pending_qc_sig(strong_votes, weak_votes, pending_agg_sig);
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};
      BOOST_CHECK_NO_THROW( bsp->verify_qc(qc) );
   }

   {  // valid strong QC signed by all finalizers
      vote_bitset_t strong_votes(num_finalizers);
      bls_aggregate_signature active_agg_sig;
      bls_aggregate_signature pending_agg_sig;

      for (auto i = 0u; i < num_finalizers; ++i) {
         strong_votes.set(i);
         active_agg_sig.aggregate(active_private_keys[i].sign_sha256(strong_digest));
         pending_agg_sig.aggregate(pending_private_keys[i].sign_sha256(strong_digest));
      }

      // create qc_sig_t
      qc_sig_t active_qc_sig(strong_votes, {}, active_agg_sig);
      qc_sig_t pending_qc_sig(strong_votes, {}, pending_agg_sig);
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};

      BOOST_CHECK_NO_THROW( bsp->verify_qc(qc) );
   }

   {  // valid weak QC signed by all finalizers
      vote_bitset_t weak_votes(num_finalizers);
      bls_aggregate_signature active_agg_sig;
      bls_aggregate_signature pending_agg_sig;

      for (auto i = 0u; i < num_finalizers; ++i) {
         weak_votes.set(i);
         active_agg_sig.aggregate(active_private_keys[i].sign_raw(weak_digest));
         pending_agg_sig.aggregate(pending_private_keys[i].sign_raw(weak_digest));
      }

      // create qc_sig_t
      qc_sig_t active_qc_sig({}, weak_votes, active_agg_sig);
      qc_sig_t pending_qc_sig({}, weak_votes, pending_agg_sig);
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};

      BOOST_CHECK_NO_THROW( bsp->verify_qc(qc) );
   }

   {  // strong QC quorum not met
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(2);  // finalizer 2 voted with weight 3 (threshold is 4)

      bls_aggregate_signature active_agg_sig;
      active_agg_sig.aggregate(active_private_keys[2].sign_sha256(strong_digest));
      bls_aggregate_signature pending_agg_sig;
      pending_agg_sig.aggregate(pending_private_keys[2].sign_sha256(strong_digest));

      // create qc_sig_t
      qc_sig_t active_qc_sig(strong_votes, {}, active_agg_sig);
      qc_sig_t pending_qc_sig(strong_votes, {}, pending_agg_sig);
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};

      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc, sysio::testing::fc_exception_message_starts_with("strong quorum is not met") );
   }

   {  // weak QC quorum not met
      vote_bitset_t weak_votes(num_finalizers);
      weak_votes.set(2);  // finalizer 2 voted with weight 3 (threshold is 4)

      bls_aggregate_signature active_agg_sig;
      active_agg_sig.aggregate(active_private_keys[2].sign_raw(weak_digest));
      bls_aggregate_signature pending_agg_sig;
      pending_agg_sig.aggregate(pending_private_keys[2].sign_raw(weak_digest));

      // create qc_sig_t
      qc_sig_t active_qc_sig({}, weak_votes, active_agg_sig);
      qc_sig_t pending_qc_sig({}, weak_votes, pending_agg_sig);
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};

      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc, sysio::testing::fc_exception_message_starts_with("weak quorum is not met") );
   }

   {  // strong QC bitset size does not match number of finalizers in the policy

      // construct vote bitset with a size greater than num_finalizers
      vote_bitset_t strong_votes(num_finalizers + 1);

      // vote by finalizer 0
      strong_votes.set(0);

      // aggregate votes
      bls_aggregate_signature active_agg_sig;
      active_agg_sig.aggregate(active_private_keys[0].sign_sha256(strong_digest));
      bls_aggregate_signature pending_agg_sig;
      pending_agg_sig.aggregate(pending_private_keys[0].sign_sha256(strong_digest));

      // create a qc_sig_t
      qc_sig_t active_qc_sig(strong_votes, {}, active_agg_sig);
      qc_sig_t pending_qc_sig(strong_votes, {}, pending_agg_sig);
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};

      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc, sysio::testing::fc_exception_message_starts_with("vote bitset size is not the same as the number of finalizers") );
   }

   {  // weak QC bitset size does not match number of finalizers in the policy

      // construct vote bitset with a size less than num_finalizers
      vote_bitset_t weak_votes(num_finalizers - 1);

      // vote by finalizer 0
      weak_votes.set(0);

      // aggregate votes
      bls_aggregate_signature active_agg_sig;
      active_agg_sig.aggregate(active_private_keys[0].sign_raw(weak_digest));
      bls_aggregate_signature pending_agg_sig;
      pending_agg_sig.aggregate(pending_private_keys[0].sign_raw(weak_digest));

      // create a qc_sig_t
      qc_sig_t active_qc_sig({}, weak_votes, active_agg_sig);
      qc_sig_t pending_qc_sig({}, weak_votes, pending_agg_sig);
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};

      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc, sysio::testing::fc_exception_message_starts_with("vote bitset size is not the same as the number of finalizers") );
   }

   {  // strong QC with a wrong signing private key
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(0);  // finalizer 0 voted with weight 1
      strong_votes.set(2);  // finalizer 2 voted with weight 3

      bls_aggregate_signature active_agg_sig;
      active_agg_sig.aggregate(active_private_keys[0].sign_sha256(strong_digest));
      active_agg_sig.aggregate(active_private_keys[1].sign_sha256(strong_digest)); // signed by finalizer 1 which is not set in strong_votes
      bls_aggregate_signature pending_agg_sig;
      pending_agg_sig.aggregate(pending_private_keys[0].sign_sha256(strong_digest));
      pending_agg_sig.aggregate(pending_private_keys[1].sign_sha256(strong_digest)); // signed by finalizer 1 which is not set in strong_votes

      // create qc_sig_t
      qc_sig_t active_qc_sig(strong_votes, {}, active_agg_sig);
      qc_sig_t pending_qc_sig(strong_votes, {}, pending_agg_sig);
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};

      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc_signature, sysio::testing::fc_exception_message_is("qc signature validation failed") );
   }

   {  // strong QC with a wrong digest
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(0);  // finalizer 0 voted with weight 1
      strong_votes.set(2);  // finalizer 2 voted with weight 3

      bls_aggregate_signature active_agg_sig;
      active_agg_sig.aggregate(active_private_keys[0].sign_raw(weak_digest)); // should have used strong digest
      active_agg_sig.aggregate(active_private_keys[2].sign_sha256(strong_digest));
      bls_aggregate_signature pending_agg_sig;
      pending_agg_sig.aggregate(pending_private_keys[0].sign_raw(weak_digest)); // should have used strong digest
      pending_agg_sig.aggregate(pending_private_keys[2].sign_sha256(strong_digest));

      // create qc_sig_t
      qc_sig_t active_qc_sig(strong_votes, {}, active_agg_sig);
      qc_sig_t pending_qc_sig(strong_votes, {}, pending_agg_sig);
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};

      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc_signature, sysio::testing::fc_exception_message_is("qc signature validation failed") );
   }

   {  // weak QC with a wrong signing private key
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(0);  // finalizer 0 voted with weight 1

      vote_bitset_t weak_votes(num_finalizers);
      weak_votes.set(2);  // finalizer 2 voted with weight 3

      bls_aggregate_signature active_agg_sig;
      active_agg_sig.aggregate(active_private_keys[0].sign_sha256(strong_digest));
      active_agg_sig.aggregate(active_private_keys[1].sign_raw(weak_digest)); // wrong key
      bls_aggregate_signature pending_agg_sig;
      pending_agg_sig.aggregate(pending_private_keys[0].sign_sha256(strong_digest));
      pending_agg_sig.aggregate(pending_private_keys[1].sign_raw(weak_digest)); // wrong key

      qc_sig_t active_qc_sig(strong_votes, weak_votes, active_agg_sig);
      qc_sig_t pending_qc_sig(strong_votes, weak_votes, pending_agg_sig);
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};
      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc_signature, sysio::testing::fc_exception_message_is("qc signature validation failed") );
   }

   {  // weak QC with a wrong digest
      vote_bitset_t strong_votes(num_finalizers);
      strong_votes.set(0);  // finalizer 0 voted with weight 1

      vote_bitset_t weak_votes(num_finalizers);
      weak_votes.set(2);  // finalizer 2 voted with weight 3

      bls_aggregate_signature active_agg_sig;
      active_agg_sig.aggregate(active_private_keys[0].sign_raw(weak_digest)); // wrong digest
      active_agg_sig.aggregate(active_private_keys[2].sign_raw(weak_digest));
      bls_aggregate_signature pending_agg_sig;
      pending_agg_sig.aggregate(pending_private_keys[0].sign_raw(weak_digest)); // wrong digest
      pending_agg_sig.aggregate(pending_private_keys[2].sign_raw(weak_digest));

      qc_sig_t active_qc_sig(strong_votes, weak_votes, active_agg_sig);
      qc_sig_t pending_qc_sig(strong_votes, weak_votes, active_agg_sig);
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};
      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc_signature, sysio::testing::fc_exception_message_is("qc signature validation failed") );
   }
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(verify_qc_dual_finalizers) try {
   // prepare digests
   digest_type strong_digest(fc::sha256("0000000000000000000000000000002"));
   auto weak_digest(create_weak_digest(strong_digest));

   // initialize a set of private keys
   std::vector<bls_private_key> active_private_keys {
      bls_private_key("PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW"),
      bls_private_key("PVT_BLS_FWK1sk_DJnoxNvUNhwvJAYJFcQAFtt_mCtdQCUPQ4jN1K7eT"),
      bls_private_key("PVT_BLS_foNjZTu0k6qM5ftIrqC5G_sim1Rg7wq3cRUaJGvNtm2rM89K"),
   };
   auto num_finalizers = active_private_keys.size();

   // construct active finalizers, with weight 1, 2, 3 respectively
   std::vector<bls_public_key> active_public_keys(num_finalizers);
   std::vector<finalizer_authority> active_finalizers(num_finalizers);
   for (size_t i = 0; i < num_finalizers; ++i) {
      active_public_keys[i] = active_private_keys[i].get_public_key();
      uint64_t weight = (i < num_finalizers - 1) ? i + 1 : 9; // intentionally make the last one big to meet quorum in tests
      active_finalizers[i] = finalizer_authority{ "test", weight, active_public_keys[i] };
   }

   // create a dual finalizer by using the same key PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW
   // This makes active finalizer 0 and pending finalizer 1 dual finalizers
   std::vector<bls_private_key> pending_private_keys {
      bls_private_key("PVT_BLS_0d8dsux83r42Qg8CHgAqIuSsn9AV-QdCzx3tPj0K8yOJA_qb"),
      bls_private_key("PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW"), // dual finalizer
      bls_private_key("PVT_BLS_Wfs3KzfTI2P5F85PnoHXLnmYgSbp-XpebIdS6BUCHXOKmKXK"),
   };

   // construct pending finalizers, with weight 1, 2, 3 respectively
   std::vector<bls_public_key> pending_public_keys(num_finalizers);
   std::vector<finalizer_authority> pending_finalizers(num_finalizers);
   for (size_t i = 0; i < num_finalizers; ++i) {
      pending_public_keys[i] = pending_private_keys[i].get_public_key();
      uint64_t weight = (i < num_finalizers - 1) ? i + 1 : 9; // intentionally make the last one big to meet quorum in tests
      pending_finalizers[i] = finalizer_authority{ "test", weight, pending_public_keys[i] };
   }

   // construct a test bsp
   block_state_ptr bsp = std::make_shared<block_state>();
   constexpr uint32_t generation = 1;
   constexpr uint64_t threshold = 8; // 2/3 of total weights of 12
   bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( generation, threshold, active_finalizers );
   bsp->pending_finalizer_policy = { bsp->block_num(), std::make_shared<finalizer_policy>( generation+1, threshold, pending_finalizers ) };
   bsp->strong_digest = strong_digest;
   bsp->weak_digest = weak_digest;

   auto vote_same_test = [&](bool expected_same,
                             std::optional<bool> vote_strong_on_active,
                             std::optional<bool> vote_weak_on_active,
                             std::optional<bool> vote_strong_on_pending,
                             std::optional<bool> vote_weak_on_pending)
   {
      // Active finalizer 0 and pending finalizer 1 are configured as
      // the dual finalizers.

      std::optional<vote_bitset_t> active_strong_votes;
      std::optional<vote_bitset_t> active_weak_votes;
      std::optional<vote_bitset_t> pending_strong_votes;
      std::optional<vote_bitset_t> pending_weak_votes;

      bls_aggregate_signature active_agg_sig;
      bls_aggregate_signature pending_agg_sig;

      vote_bitset_t init_votes(num_finalizers);
      init_votes.set(2); // for meeting quorum

      if (vote_strong_on_active) {
         active_strong_votes = init_votes;
         if (*vote_strong_on_active) {
            (*active_strong_votes).set(0);  // dual finalizer votes
            active_agg_sig.aggregate(active_private_keys[0].sign_sha256(strong_digest));
         }
         active_agg_sig.aggregate(active_private_keys[2].sign_sha256(strong_digest));
      }

      if (vote_weak_on_active) {
         active_weak_votes = init_votes;
         if (*vote_weak_on_active) {
            (*active_weak_votes).set(0);  // dual finalizer votes
            active_agg_sig.aggregate(active_private_keys[0].sign_raw(weak_digest));
         }
         active_agg_sig.aggregate(active_private_keys[2].sign_raw(weak_digest));
      }

      if (vote_strong_on_pending) {
         pending_strong_votes = init_votes;
         if (*vote_strong_on_pending) {
            (*pending_strong_votes).set(1);  // dual finalizer votes with weight 1
            pending_agg_sig.aggregate(pending_private_keys[1].sign_sha256(strong_digest));
         }
         pending_agg_sig.aggregate(pending_private_keys[2].sign_sha256(strong_digest));
      }

      if (vote_weak_on_pending) {
         pending_weak_votes = init_votes;
         if (*vote_weak_on_pending) {
            (*pending_weak_votes).set(1);  // dual finalizer votes with weight 1
            pending_agg_sig.aggregate(pending_private_keys[1].sign_raw(weak_digest));
         }
         pending_agg_sig.aggregate(pending_private_keys[2].sign_raw(weak_digest));
      }

      // create qc_sig_t
      qc_sig_t active_qc_sig{active_strong_votes, active_weak_votes, active_agg_sig};
      qc_sig_t pending_qc_sig{pending_strong_votes, pending_weak_votes, pending_agg_sig};
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};

      if (expected_same) {
         BOOST_CHECK_NO_THROW( bsp->verify_qc(qc) );
      } else {
         BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc, sysio::testing::fc_exception_message_contains("does not vote the same on active and pending policies") );
      }
   };

   // dual finalizers vote the same on strong
   vote_same_test(true /*expected same*/, true /*vote_strong_on_active*/, {}, true /*vote_strong_on_pending*/, {});
   vote_same_test(true /*expected same*/, false /*vote_strong_on_active*/, {}, false /*vote_strong_on_pending*/, {});

   // dual finalizers vote the same on weak
   vote_same_test(true /*expected same*/, {}, true /*vote_weak_on_active*/, {}, true /*vote_weak_on_pending*/);
   vote_same_test(true /*expected same*/, {}, false /*vote_weak_on_active*/, {}, false /*vote_weak_on_pending*/);

   // dual finalizers do not vote the same on strong
   vote_same_test(false /*expected same*/, true /*vote_strong_on_active*/, {}, false /*vote_strong_on_pending*/, {});
   vote_same_test(false /*expected same*/, false /*vote_strong_on_active*/, {}, true /*vote_strong_on_pending*/, {});

   // dual finalizers do not vote the same on weak
   vote_same_test(false /*expected same*/, {}, true /*vote_weak_on_active*/, {}, false /*vote_weak_on_pending*/);
   vote_same_test(false /*expected same*/, {}, false /*vote_weak_on_active*/, {}, true /*vote_weak_on_pending*/);

   // one dual finalizer votes on strong, the other votes on weak
   vote_same_test(false /*expected same*/, {}, true /*vote_weak_on_active*/, true /* vote_strong_on_pending*/, {});
   vote_same_test(false /*expected same*/, true /*vote_strong_on_active*/, {}, {}, true /*vote_weak_on_pending*/);

} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_CASE(verify_qc_dual_finalizers_pending_bitset_size) try {
   // prepare digests
   digest_type strong_digest(fc::sha256("0000000000000000000000000000002"));
   auto weak_digest(create_weak_digest(strong_digest));

   // initialize a set of private keys
   std::vector<bls_private_key> active_private_keys {
      bls_private_key("PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW"),
      bls_private_key("PVT_BLS_FWK1sk_DJnoxNvUNhwvJAYJFcQAFtt_mCtdQCUPQ4jN1K7eT"),
      bls_private_key("PVT_BLS_foNjZTu0k6qM5ftIrqC5G_sim1Rg7wq3cRUaJGvNtm2rM89K"),
   };
   auto num_active_finalizers = active_private_keys.size();

   // construct active finalizers, with weight 1, 2, 9 respectively
   std::vector<bls_public_key> active_public_keys(num_active_finalizers);
   std::vector<finalizer_authority> active_finalizers(num_active_finalizers);
   for (size_t i = 0; i < num_active_finalizers; ++i) {
      active_public_keys[i] = active_private_keys[i].get_public_key();
      uint64_t weight = (i < num_active_finalizers - 1) ? i + 1 : 9; // last one meets quorum on its own
      active_finalizers[i] = finalizer_authority{ "test", weight, active_public_keys[i] };
   }

   // The pending policy holds one more finalizer than the active policy, so a bitset sized for the
   // active policy is not a valid size for the pending one. create a dual finalizer by using the same
   // key PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW. This makes active finalizer 0 and
   // pending finalizer 1 dual finalizers
   std::vector<bls_private_key> pending_private_keys {
      bls_private_key("PVT_BLS_0d8dsux83r42Qg8CHgAqIuSsn9AV-QdCzx3tPj0K8yOJA_qb"),
      bls_private_key("PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW"), // dual finalizer
      bls_private_key("PVT_BLS_Wfs3KzfTI2P5F85PnoHXLnmYgSbp-XpebIdS6BUCHXOKmKXK"),
      bls_private_key("PVT_BLS_74crPc__6BlpoQGvWjkHmUdzcDKh8QaiN_GtU4SD0QAi4BHY"),
   };
   auto num_pending_finalizers = pending_private_keys.size();
   BOOST_REQUIRE_NE( num_active_finalizers, num_pending_finalizers );

   // construct pending finalizers, with weight 1, 2, 3, 9 respectively
   std::vector<bls_public_key> pending_public_keys(num_pending_finalizers);
   std::vector<finalizer_authority> pending_finalizers(num_pending_finalizers);
   for (size_t i = 0; i < num_pending_finalizers; ++i) {
      pending_public_keys[i] = pending_private_keys[i].get_public_key();
      uint64_t weight = (i < num_pending_finalizers - 1) ? i + 1 : 9; // last one meets quorum on its own
      pending_finalizers[i] = finalizer_authority{ "test", weight, pending_public_keys[i] };
   }

   // construct a test bsp
   block_state_ptr bsp = std::make_shared<block_state>();
   constexpr uint32_t generation = 1;
   constexpr uint64_t active_threshold = 8;   // 2/3 of total active weights of 12
   constexpr uint64_t pending_threshold = 10; // 2/3 of total pending weights of 15
   bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( generation, active_threshold, active_finalizers );
   bsp->pending_finalizer_policy = { bsp->block_num(), std::make_shared<finalizer_policy>( generation+1, pending_threshold, pending_finalizers ) };
   bsp->strong_digest = strong_digest;
   bsp->weak_digest = weak_digest;

   // verify_qc_test_with_pending gives the active and pending signatures the same malformed bitset,
   // so the active policy check rejects it and the pending bitset size is never reached. Here the
   // active signature is well formed and meets quorum, leaving the pending bitset size as the only
   // thing under test, and the shared key makes the dual finalizer comparison applicable to this
   // policy pair.
   auto pending_bitset_size_test = [&](std::optional<size_t> pending_strong_size,
                                       std::optional<size_t> pending_weak_size)
   {
      vote_bitset_t active_strong_votes(num_active_finalizers);
      active_strong_votes.set(2); // active finalizer 2 votes with weight 9, meeting the active threshold

      bls_aggregate_signature active_agg_sig;
      active_agg_sig.aggregate(active_private_keys[2].sign_sha256(strong_digest));

      std::optional<vote_bitset_t> pending_strong_votes;
      std::optional<vote_bitset_t> pending_weak_votes;
      if (pending_strong_size)
         pending_strong_votes = vote_bitset_t(*pending_strong_size);
      if (pending_weak_size)
         pending_weak_votes = vote_bitset_t(*pending_weak_size);

      // verify_basic rejects the pending vote format before any signature is verified, so the
      // pending aggregate signature is left empty.
      qc_sig_t active_qc_sig{active_strong_votes, {}, active_agg_sig};
      qc_sig_t pending_qc_sig{pending_strong_votes, pending_weak_votes, bls_aggregate_signature{}};
      qc_t qc{bsp->block_num(), active_qc_sig, pending_qc_sig};

      BOOST_CHECK_EXCEPTION( bsp->verify_qc(qc), invalid_qc, sysio::testing::fc_exception_message_starts_with("vote bitset size is not the same as the number of finalizers") );
   };

   // empty pending vote bitsets
   pending_bitset_size_test(0, {});
   pending_bitset_size_test({}, 0);

   // pending vote bitsets sized for the active policy rather than the pending one, which are accepted
   // only if the pending signature is checked against the active policy
   pending_bitset_size_test(num_active_finalizers, {});
   pending_bitset_size_test({}, num_active_finalizers);

   // pending vote bitsets larger than the pending policy's finalizer count
   pending_bitset_size_test(num_pending_finalizers + 1, {});
   pending_bitset_size_test({}, num_pending_finalizers + 1);

   // well formed pending strong bitset paired with a mis-sized pending weak bitset
   pending_bitset_size_test(num_pending_finalizers, 0);
   pending_bitset_size_test(num_pending_finalizers, num_active_finalizers);

} FC_LOG_AND_RETHROW();

// Verify that aggregate_vote adds dual finalizer votes to both
// active and pending policies, and get_best_qc returns consistent state.
BOOST_AUTO_TEST_CASE(get_best_qc_dual_finalizer_consistency) try {
   digest_type block_id(fc::sha256("0000000000000000000000000000001"));
   digest_type strong_digest(fc::sha256("0000000000000000000000000000002"));
   auto weak_digest(create_weak_digest(strong_digest));

   const size_t num_finalizers = 3;

   // Active finalizer keys: key[0] is the dual finalizer
   std::vector<bls_private_key> active_private_keys {
      bls_private_key("PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW"), // dual finalizer
      bls_private_key("PVT_BLS_FWK1sk_DJnoxNvUNhwvJAYJFcQAFtt_mCtdQCUPQ4jN1K7eT"),
      bls_private_key("PVT_BLS_foNjZTu0k6qM5ftIrqC5G_sim1Rg7wq3cRUaJGvNtm2rM89K"),
   };

   // Pending finalizer keys: key[1] is the same as active key[0] (dual finalizer)
   std::vector<bls_private_key> pending_private_keys {
      bls_private_key("PVT_BLS_0d8dsux83r42Qg8CHgAqIuSsn9AV-QdCzx3tPj0K8yOJA_qb"),
      bls_private_key("PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW"), // dual finalizer
      bls_private_key("PVT_BLS_Wfs3KzfTI2P5F85PnoHXLnmYgSbp-XpebIdS6BUCHXOKmKXK"),
   };

   // Construct active finalizers with weights: 1, 2, 9
   std::vector<bls_public_key> active_public_keys(num_finalizers);
   std::vector<finalizer_authority> active_finalizers(num_finalizers);
   for (size_t i = 0; i < num_finalizers; ++i) {
      active_public_keys[i] = active_private_keys[i].get_public_key();
      uint64_t weight = (i < num_finalizers - 1) ? i + 1 : 9;
      active_finalizers[i] = finalizer_authority{ "test", weight, active_public_keys[i] };
   }

   // Construct pending finalizers with same weights
   std::vector<bls_public_key> pending_public_keys(num_finalizers);
   std::vector<finalizer_authority> pending_finalizers(num_finalizers);
   for (size_t i = 0; i < num_finalizers; ++i) {
      pending_public_keys[i] = pending_private_keys[i].get_public_key();
      uint64_t weight = (i < num_finalizers - 1) ? i + 1 : 9;
      pending_finalizers[i] = finalizer_authority{ "test", weight, pending_public_keys[i] };
   }

   constexpr uint32_t generation = 1;
   constexpr uint64_t threshold = 8; // 2/3 of total weights of 12

   {  // Dual finalizer vote appears in both policies atomically via get_best_qc
      block_state_ptr bsp = std::make_shared<block_state>();
      bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( generation, threshold, active_finalizers );
      bsp->pending_finalizer_policy = { bsp->block_num(), std::make_shared<finalizer_policy>( generation+1, threshold, pending_finalizers ) };
      bsp->strong_digest = strong_digest;
      bsp->weak_digest = weak_digest;
      bsp->aggregating_qc = aggregating_qc_t{ bsp->active_finalizer_policy, bsp->pending_finalizer_policy->second };

      // Vote with the dual finalizer key (active index 0, pending index 1)
      auto dual_key = active_public_keys[0];
      auto sig = active_private_keys[0].sign_sha256(strong_digest);
      vote_message vote{ block_id, true, dual_key, sig };
      auto result = bsp->aggregate_vote(0, vote);
      BOOST_REQUIRE(result.result == vote_result_t::success);

      // After a single aggregate_vote call, get_best_qc must not produce
      // an inconsistent QC where the dual finalizer voted in one policy but not the other.
      // With the atomicity fix, we won't have that issue.
      // Add the heavy finalizer (index 2, weight 9) to both policies to reach quorum.
      auto active_sig_2 = active_private_keys[2].sign_sha256(strong_digest);
      vote_message active_vote_2{ block_id, true, active_public_keys[2], active_sig_2 };
      BOOST_REQUIRE(bsp->aggregate_vote(0, active_vote_2).result == vote_result_t::success);

      auto pending_sig_2 = pending_private_keys[2].sign_sha256(strong_digest);
      vote_message pending_vote_2{ block_id, true, pending_public_keys[2], pending_sig_2 };
      BOOST_REQUIRE(bsp->aggregate_vote(0, pending_vote_2).result == vote_result_t::success);

      // Now get_best_qc should return a valid QC where the dual finalizer
      // votes identically on both active and pending policies.
      auto best_qc = bsp->get_best_qc();
      BOOST_REQUIRE(best_qc.has_value());
      BOOST_REQUIRE(best_qc->pending_policy_sig.has_value());

      // Verify the QC passes dual-finalizer consistency checks
      BOOST_CHECK_NO_THROW( bsp->verify_qc(*best_qc) );
   }

   {  // Duplicate detection: dual finalizer vote returns duplicate only after both policies have it
      block_state_ptr bsp = std::make_shared<block_state>();
      bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( generation, threshold, active_finalizers );
      bsp->pending_finalizer_policy = { bsp->block_num(), std::make_shared<finalizer_policy>( generation+1, threshold, pending_finalizers ) };
      bsp->strong_digest = strong_digest;
      bsp->weak_digest = weak_digest;
      bsp->aggregating_qc = aggregating_qc_t{ bsp->active_finalizer_policy, bsp->pending_finalizer_policy->second };

      // First vote from dual finalizer should succeed (adds to both policies)
      auto dual_key = active_public_keys[0];
      auto sig = active_private_keys[0].sign_sha256(strong_digest);
      vote_message vote{ block_id, true, dual_key, sig };
      BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == vote_result_t::success);

      // Second identical vote should be detected as duplicate
      BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == vote_result_t::duplicate);
   }

   {  // Non-dual finalizer in pending-only returns success, not unknown_public_key
      block_state_ptr bsp = std::make_shared<block_state>();
      bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( generation, threshold, active_finalizers );
      bsp->pending_finalizer_policy = { bsp->block_num(), std::make_shared<finalizer_policy>( generation+1, threshold, pending_finalizers ) };
      bsp->strong_digest = strong_digest;
      bsp->weak_digest = weak_digest;
      bsp->aggregating_qc = aggregating_qc_t{ bsp->active_finalizer_policy, bsp->pending_finalizer_policy->second };

      // pending_private_keys[0] is only in the pending policy, not active
      auto pending_only_key = pending_public_keys[0];
      auto sig = pending_private_keys[0].sign_sha256(strong_digest);
      vote_message vote{ block_id, true, pending_only_key, sig };
      BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == vote_result_t::success);

      // Second identical vote from pending-only finalizer should be detected as
      // duplicate before BLS signature verification.
      BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == vote_result_t::duplicate);
   }

} FC_LOG_AND_RETHROW();

namespace {

// Shared fixture state for the get_best_qc tests below.
// Active policy: { dual(w1), A1(w2), A2(w9) }, pending policy: { P0(w1), dual(w2), P2(w9) },
// threshold 8 on both. The dual finalizer is active index 0 and pending index 1.
struct dual_policy_fixture {
   digest_type block_id{fc::sha256("0000000000000000000000000000001")};
   digest_type strong_digest{fc::sha256("0000000000000000000000000000002")};
   weak_digest_t weak_digest{create_weak_digest(strong_digest)};

   static constexpr size_t num_finalizers = 3;
   static constexpr uint32_t generation = 1;
   static constexpr uint64_t threshold = 8; // 2/3 of total weights of 12

   static constexpr size_t active_dual_index  = 0; ///< dual finalizer in the active policy
   static constexpr size_t pending_dual_index = 1; ///< dual finalizer in the pending policy
   static constexpr size_t pending_only_index = 0; ///< P0, pending policy only, weight 1
   static constexpr size_t heavy_index        = 2; ///< A2 / P2, single-policy finalizers with weight 9

   /// Strength of a vote aggregated by vote().
   enum class strength_t { strong, weak };

   std::vector<bls_private_key> active_private_keys {
      bls_private_key("PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW"), // dual finalizer
      bls_private_key("PVT_BLS_FWK1sk_DJnoxNvUNhwvJAYJFcQAFtt_mCtdQCUPQ4jN1K7eT"),
      bls_private_key("PVT_BLS_foNjZTu0k6qM5ftIrqC5G_sim1Rg7wq3cRUaJGvNtm2rM89K"),
   };
   std::vector<bls_private_key> pending_private_keys {
      bls_private_key("PVT_BLS_0d8dsux83r42Qg8CHgAqIuSsn9AV-QdCzx3tPj0K8yOJA_qb"),
      bls_private_key("PVT_BLS_tNAkC5MnI-fjHWSX7la1CPC2GIYgzW5TBfuKFPagmwVVsOeW"), // dual finalizer
      bls_private_key("PVT_BLS_Wfs3KzfTI2P5F85PnoHXLnmYgSbp-XpebIdS6BUCHXOKmKXK"),
   };
   std::vector<bls_public_key> active_public_keys;
   std::vector<bls_public_key> pending_public_keys;

   block_state_ptr bsp;

   dual_policy_fixture() {
      std::vector<finalizer_authority> active_finalizers(num_finalizers);
      std::vector<finalizer_authority> pending_finalizers(num_finalizers);
      active_public_keys.resize(num_finalizers);
      pending_public_keys.resize(num_finalizers);
      for (size_t i = 0; i < num_finalizers; ++i) {
         const uint64_t weight = (i < num_finalizers - 1) ? i + 1 : 9;
         active_public_keys[i] = active_private_keys[i].get_public_key();
         active_finalizers[i] = finalizer_authority{ "test", weight, active_public_keys[i] };
         pending_public_keys[i] = pending_private_keys[i].get_public_key();
         pending_finalizers[i] = finalizer_authority{ "test", weight, pending_public_keys[i] };
      }

      bsp = std::make_shared<block_state>();
      bsp->active_finalizer_policy = std::make_shared<finalizer_policy>( generation, threshold, active_finalizers );
      bsp->pending_finalizer_policy = { bsp->block_num(), std::make_shared<finalizer_policy>( generation+1, threshold, pending_finalizers ) };
      bsp->strong_digest = strong_digest;
      bsp->weak_digest = weak_digest;
      bsp->aggregating_qc = aggregating_qc_t{ bsp->active_finalizer_policy, bsp->pending_finalizer_policy->second };
   }

   /// Signs and aggregates a vote from `key` into bsp, which applies it to every policy holding the key.
   void vote(const bls_private_key& key, strength_t strength) {
      const bool strong = strength == strength_t::strong;
      const bls_signature sig = strong ? key.sign_sha256(strong_digest) : key.sign_raw(weak_digest);
      const vote_message msg{ block_id, strong, key.get_public_key(), sig };
      BOOST_REQUIRE(bsp->aggregate_vote(0, msg).result == vote_result_t::success);
   }

   // Builds a receiver-valid weak-unit qc_t: both parts meet quorum with one
   // strong voter plus weak votes, and the dual finalizer votes weak in BOTH
   // parts (verify_dual_finalizers_votes requires identical dual votes).
   //   active part:  strong { A1(w2) },  weak { dual(w1), A2(w9) }  -> sum 12
   //   pending part: strong { P0(w1) },  weak { dual(w2), P2(w9) }  -> sum 12
   qc_t make_weak_received_qc() {
      vote_bitset_t active_strong(num_finalizers);
      active_strong.set(1);
      vote_bitset_t active_weak(num_finalizers);
      active_weak.set(0);
      active_weak.set(2);
      bls_aggregate_signature active_sig;
      active_sig.aggregate(active_private_keys[1].sign_sha256(strong_digest));
      active_sig.aggregate(active_private_keys[0].sign_raw(weak_digest));
      active_sig.aggregate(active_private_keys[2].sign_raw(weak_digest));

      vote_bitset_t pending_strong(num_finalizers);
      pending_strong.set(0);
      vote_bitset_t pending_weak(num_finalizers);
      pending_weak.set(1);
      pending_weak.set(2);
      bls_aggregate_signature pending_sig;
      pending_sig.aggregate(pending_private_keys[0].sign_sha256(strong_digest));
      pending_sig.aggregate(pending_private_keys[1].sign_raw(weak_digest));
      pending_sig.aggregate(pending_private_keys[2].sign_raw(weak_digest));

      return qc_t{bsp->block_num(),
                  qc_sig_t{active_strong, active_weak, active_sig},
                  qc_sig_t{pending_strong, pending_weak, pending_sig}};
   }

   // Builds a receiver-valid qc_t whose active part is STRONG while its pending
   // part is weak (unit-weak overall). The dual finalizer votes strong in both.
   //   active part:  strong { dual(w1), A2(w9) }                  -> sum 10
   //   pending part: strong { dual(w2) }, weak { P2(w9) }         -> sum 11
   qc_t make_strong_active_weak_pending_qc() {
      vote_bitset_t active_strong(num_finalizers);
      active_strong.set(0);
      active_strong.set(2);
      bls_aggregate_signature active_sig;
      active_sig.aggregate(active_private_keys[0].sign_sha256(strong_digest));
      active_sig.aggregate(active_private_keys[2].sign_sha256(strong_digest));

      vote_bitset_t pending_strong(num_finalizers);
      pending_strong.set(1);
      vote_bitset_t pending_weak(num_finalizers);
      pending_weak.set(2);
      bls_aggregate_signature pending_sig;
      pending_sig.aggregate(pending_private_keys[1].sign_sha256(strong_digest));
      pending_sig.aggregate(pending_private_keys[2].sign_raw(weak_digest));

      return qc_t{bsp->block_num(),
                  qc_sig_t{active_strong, {}, active_sig},
                  qc_sig_t{pending_strong, pending_weak, pending_sig}};
   }

   // Builds a receiver-valid strong-unit qc_t (both parts strong, dual strong in both).
   //   active part:  strong { dual(w1), A2(w9) }   -> sum 10
   //   pending part: strong { dual(w2), P2(w9) }   -> sum 11
   qc_t make_strong_received_qc() {
      vote_bitset_t active_strong(num_finalizers);
      active_strong.set(0);
      active_strong.set(2);
      bls_aggregate_signature active_sig;
      active_sig.aggregate(active_private_keys[0].sign_sha256(strong_digest));
      active_sig.aggregate(active_private_keys[2].sign_sha256(strong_digest));

      vote_bitset_t pending_strong(num_finalizers);
      pending_strong.set(1);
      pending_strong.set(2);
      bls_aggregate_signature pending_sig;
      pending_sig.aggregate(pending_private_keys[1].sign_sha256(strong_digest));
      pending_sig.aggregate(pending_private_keys[2].sign_sha256(strong_digest));

      return qc_t{bsp->block_num(),
                  qc_sig_t{active_strong, {}, active_sig},
                  qc_sig_t{pending_strong, {}, pending_sig}};
   }
};

} // namespace

// get_best_qc must never combine the locally-aggregated signature of one policy
// with the received signature of the other. Here local aggregation reaches a
// STRONG quorum on the active policy only (the dual finalizer votes strong, so
// its strong vote is in the local active aggregate), while a receiver-valid
// all-parts-weak qc arrives from the network (the dual finalizer voted weak in
// both of its parts). Selecting active=aggregated(strong) with
// pending=received(weak) — the per-policy "best" — yields a qc in which the
// dual finalizer votes strong in the active part and weak in the pending part;
// every receiving node rejects such a qc via verify_dual_finalizers_votes.
BOOST_FIXTURE_TEST_CASE(get_best_qc_no_cross_source_mixing, dual_policy_fixture) try {
   // Local strong votes: dual (active idx 0 / pending idx 1) and the active-only
   // heavy finalizer A2 (idx 2, w9). Active reaches strong quorum (1+9 >= 8);
   // pending only accumulates the dual's weight 2 and has NO quorum.
   {
      vote_message vote{ block_id, true, active_public_keys[0], active_private_keys[0].sign_sha256(strong_digest) };
      BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == vote_result_t::success);
   }
   {
      vote_message vote{ block_id, true, active_public_keys[2], active_private_keys[2].sign_sha256(strong_digest) };
      BOOST_REQUIRE(bsp->aggregate_vote(0, vote).result == vote_result_t::success);
   }

   qc_t received = make_weak_received_qc();
   BOOST_CHECK_NO_THROW(bsp->verify_qc(received)); // sanity: the received qc is receiver-valid
   BOOST_REQUIRE(bsp->set_received_qc(received));

   auto best = bsp->get_best_qc();
   BOOST_REQUIRE(best.has_value());
   BOOST_REQUIRE(best->pending_policy_sig.has_value());
   // The emitted qc must be valid on every receiving node. With cross-source
   // mixing this throws: the dual finalizer is strong in the (aggregated)
   // active part but weak in the (received) pending part.
   BOOST_CHECK_NO_THROW(bsp->verify_qc(*best));
   // No aggregated unit exists (pending has no local quorum), so the coherent
   // received unit must be selected — and it is weak.
   BOOST_CHECK(best->is_weak());
} FC_LOG_AND_RETHROW();

// set_received_qc must store/replace the received qc as a unit. Replacing the
// per-policy parts independently can interleave two received QCs into a pair
// that no peer ever produced: a first all-weak qc followed by a second qc with
// a strong active part (dual finalizer strong) would keep the first qc's weak
// pending part (dual finalizer weak) while upgrading the active part.
BOOST_FIXTURE_TEST_CASE(set_received_qc_replaces_as_unit, dual_policy_fixture) try {
   qc_t weak_unit = make_weak_received_qc();
   qc_t mixed_unit = make_strong_active_weak_pending_qc();
   BOOST_CHECK_NO_THROW(bsp->verify_qc(weak_unit));  // both inputs are receiver-valid
   BOOST_CHECK_NO_THROW(bsp->verify_qc(mixed_unit));

   BOOST_REQUIRE(bsp->set_received_qc(weak_unit));
   // Not better as a unit (its pending part is weak), so it must not replace
   // anything — and in particular must not replace only the active part.
   BOOST_CHECK(!bsp->set_received_qc(mixed_unit));

   auto best = bsp->get_best_qc();
   BOOST_REQUIRE(best.has_value());
   BOOST_REQUIRE(best->pending_policy_sig.has_value());
   BOOST_CHECK_NO_THROW(bsp->verify_qc(*best));
   BOOST_CHECK(best->is_weak());
} FC_LOG_AND_RETHROW();

// A received strong unit must replace a stored weak unit.
BOOST_FIXTURE_TEST_CASE(set_received_qc_strong_unit_replaces_weak_unit, dual_policy_fixture) try {
   qc_t weak_unit = make_weak_received_qc();
   qc_t strong_unit = make_strong_received_qc();
   BOOST_CHECK_NO_THROW(bsp->verify_qc(weak_unit));
   BOOST_CHECK_NO_THROW(bsp->verify_qc(strong_unit));

   BOOST_REQUIRE(bsp->set_received_qc(weak_unit));
   BOOST_CHECK(bsp->set_received_qc(strong_unit));

   auto best = bsp->get_best_qc();
   BOOST_REQUIRE(best.has_value());
   BOOST_CHECK_NO_THROW(bsp->verify_qc(*best));
   BOOST_CHECK(best->is_strong());
} FC_LOG_AND_RETHROW();

// A dual finalizer votes weak, the active part reaches strong and the pending part stays weak. The aggregated
// qc carries the weak vote in both parts, so the strong active part is emitted with its weak votes.
BOOST_FIXTURE_TEST_CASE(get_best_qc_dual_weak_vote_active_strong_pending_weak, dual_policy_fixture) try {
   vote(active_private_keys[active_dual_index], strength_t::weak); // active weak 1, pending weak 2
   vote(active_private_keys[heavy_index], strength_t::strong);     // active strong 9: strong
   vote(pending_private_keys[heavy_index], strength_t::weak);      // pending weak 11: weak_final

   std::optional<qc_t> best = bsp->get_best_qc();
   BOOST_REQUIRE(best.has_value());
   BOOST_REQUIRE(best->pending_policy_sig.has_value());
   BOOST_CHECK_NO_THROW(bsp->verify_qc(*best));
   BOOST_CHECK(best->is_weak());

   const std::optional<vote_bitset_t>& active_weak  = best->active_policy_sig.weak_votes;
   const std::optional<vote_bitset_t>& pending_weak = best->pending_policy_sig->weak_votes;
   BOOST_CHECK(active_weak && (*active_weak)[active_dual_index]);
   BOOST_CHECK(pending_weak && (*pending_weak)[pending_dual_index]);
} FC_LOG_AND_RETHROW();

// Mirror of the case above: the pending part reaches strong and the active part stays weak.
BOOST_FIXTURE_TEST_CASE(get_best_qc_dual_weak_vote_pending_strong_active_weak, dual_policy_fixture) try {
   vote(active_private_keys[active_dual_index], strength_t::weak); // active weak 1, pending weak 2
   vote(active_private_keys[heavy_index], strength_t::weak);       // active weak 10: weak_final
   vote(pending_private_keys[heavy_index], strength_t::strong);    // pending strong 9: strong

   std::optional<qc_t> best = bsp->get_best_qc();
   BOOST_REQUIRE(best.has_value());
   BOOST_REQUIRE(best->pending_policy_sig.has_value());
   BOOST_CHECK_NO_THROW(bsp->verify_qc(*best));
   BOOST_CHECK(best->is_weak());

   const std::optional<vote_bitset_t>& active_weak  = best->active_policy_sig.weak_votes;
   const std::optional<vote_bitset_t>& pending_weak = best->pending_policy_sig->weak_votes;
   BOOST_CHECK(active_weak && (*active_weak)[active_dual_index]);
   BOOST_CHECK(pending_weak && (*pending_weak)[pending_dual_index]);
} FC_LOG_AND_RETHROW();

// Both parts reach strong while a dual finalizer voted weak. Both parts are emitted strong-only, which drops the
// weak vote from both, and the qc is strong.
BOOST_FIXTURE_TEST_CASE(get_best_qc_dual_weak_vote_both_strong, dual_policy_fixture) try {
   vote(active_private_keys[active_dual_index], strength_t::weak); // active weak 1, pending weak 2
   vote(active_private_keys[heavy_index], strength_t::strong);     // active strong 9: strong
   vote(pending_private_keys[heavy_index], strength_t::strong);    // pending strong 9: strong

   std::optional<qc_t> best = bsp->get_best_qc();
   BOOST_REQUIRE(best.has_value());
   BOOST_REQUIRE(best->pending_policy_sig.has_value());
   BOOST_CHECK_NO_THROW(bsp->verify_qc(*best));
   BOOST_CHECK(best->is_strong());
   BOOST_CHECK(!best->active_policy_sig.weak_votes);
   BOOST_CHECK(!best->pending_policy_sig->weak_votes);
} FC_LOG_AND_RETHROW();

// A strong part with no weak votes stays strong-only when the other part is weak, and the qc verifies.
BOOST_FIXTURE_TEST_CASE(get_best_qc_strong_part_without_weak_votes, dual_policy_fixture) try {
   vote(active_private_keys[heavy_index], strength_t::strong);        // active strong 9: strong
   vote(pending_private_keys[pending_only_index], strength_t::weak);  // pending weak 1
   vote(pending_private_keys[heavy_index], strength_t::weak);         // pending weak 10: weak_final

   std::optional<qc_t> best = bsp->get_best_qc();
   BOOST_REQUIRE(best.has_value());
   BOOST_REQUIRE(best->pending_policy_sig.has_value());
   BOOST_CHECK_NO_THROW(bsp->verify_qc(*best));
   BOOST_CHECK(best->is_weak());
   BOOST_CHECK(best->active_policy_sig.is_strong());
   BOOST_CHECK(!best->active_policy_sig.weak_votes);
   BOOST_CHECK(best->pending_policy_sig->weak_votes.has_value());
} FC_LOG_AND_RETHROW();

// Concurrency test: verify that get_best_qc never observes a dual finalizer
// vote in one policy without the other. One thread adds votes while another
// repeatedly snapshots via get_best_qc and checks consistency.
BOOST_AUTO_TEST_CASE(get_best_qc_dual_finalizer_concurrency) try {
   digest_type block_id(fc::sha256("0000000000000000000000000000001"));
   digest_type strong_digest(fc::sha256("0000000000000000000000000000002"));
   auto weak_digest(create_weak_digest(strong_digest));

   // Use enough finalizers so that each dual-finalizer vote individually does not
   // reach quorum, requiring multiple votes before get_best_qc returns a QC.
   const size_t num_finalizers = 21;

   // Generate keys. Active and pending share the same keys (all are dual finalizers).
   std::vector<bls_private_key> private_keys;
   private_keys.reserve(num_finalizers);
   for (size_t i = 0; i < num_finalizers; ++i) {
      private_keys.emplace_back(bls_private_key::generate());
   }

   std::vector<finalizer_authority> finalizers(num_finalizers);
   for (size_t i = 0; i < num_finalizers; ++i) {
      finalizers[i] = finalizer_authority{ "test", 1, private_keys[i].get_public_key() };
   }

   constexpr uint32_t generation = 1;
   // quorum = 15 out of 21 (> 2/3)
   constexpr uint64_t threshold = 15;

   constexpr int num_iterations = 100;
   std::atomic<bool> saw_inconsistency{false};

   for (int iter = 0; iter < num_iterations && !saw_inconsistency; ++iter) {
      auto active_policy  = std::make_shared<finalizer_policy>(generation, threshold, finalizers);
      auto pending_policy = std::make_shared<finalizer_policy>(generation + 1, threshold, finalizers);

      block_state_ptr bsp = std::make_shared<block_state>();
      bsp->active_finalizer_policy  = active_policy;
      bsp->pending_finalizer_policy = { bsp->block_num(), pending_policy };
      bsp->strong_digest = strong_digest;
      bsp->weak_digest   = weak_digest;
      bsp->aggregating_qc = aggregating_qc_t{ active_policy, pending_policy };

      // Pre-sign all votes
      std::vector<vote_message> votes(num_finalizers);
      for (size_t i = 0; i < num_finalizers; ++i) {
         votes[i] = { block_id, true, private_keys[i].get_public_key(),
                       private_keys[i].sign_sha256(strong_digest) };
      }

      std::atomic<bool> stop_reader{false};
      std::atomic<int>  qc_checked{0};

      // Reader thread: repeatedly call get_best_qc and verify dual-finalizer consistency.
      std::thread reader([&] {
         while (!stop_reader.load(std::memory_order_relaxed)) {
            auto qc = bsp->get_best_qc();
            if (!qc || !qc->pending_policy_sig)
               continue;

            ++qc_checked;

            // Every dual finalizer must have voted identically in both policies.
            for (size_t i = 0; i < num_finalizers; ++i) {
               bool active_strong  = qc->active_policy_sig.strong_votes  && (*qc->active_policy_sig.strong_votes)[i];
               bool active_weak    = qc->active_policy_sig.weak_votes    && (*qc->active_policy_sig.weak_votes)[i];
               bool pending_strong = qc->pending_policy_sig->strong_votes && (*qc->pending_policy_sig->strong_votes)[i];
               bool pending_weak   = qc->pending_policy_sig->weak_votes  && (*qc->pending_policy_sig->weak_votes)[i];

               if (active_strong != pending_strong || active_weak != pending_weak) {
                  saw_inconsistency.store(true, std::memory_order_relaxed);
                  break;
               }
            }
         }
      });

      // Voter thread (this thread): add votes one at a time, giving the reader
      // a window to snapshot between each aggregate_vote call.
      for (size_t i = 0; i < num_finalizers; ++i) {
         bsp->aggregate_vote(0, votes[i]);
      }

      stop_reader.store(true, std::memory_order_relaxed);
      reader.join();
   }

   BOOST_CHECK_MESSAGE(!saw_inconsistency, "get_best_qc returned a QC with inconsistent dual-finalizer votes");

} FC_LOG_AND_RETHROW();

BOOST_FIXTURE_TEST_CASE(get_finality_data_test, finality_test_cluster<4>) try {
   // The test cluster consists of only 4 node -- node0 is both a producer and a finalizer.
   // It has transitioned to Savanna after startup.

   // fin_policy_0 is the active finalizer policy
   BOOST_REQUIRE(fin_policy_0);

   // fin_policy_indices_0 is the set of indices used in active finalizer policy
   // to indicate which key of a node is used in the policy
   auto key_indices = fin_policy_indices_0;
   BOOST_REQUIRE(key_indices[0] == 0u);  // index 0 for node0 was used in active policy

   // Propose a finalizer policy by changing the index of the key used by node0 to 1
   key_indices[0] = 1;
   node0.finkeys.set_finalizer_policy(key_indices);

   finality_data_t finality_data;

   // It takes one 2-chain for LIB to advance and 1 LIB proposed finalizer to be promoted to pending.
   for (size_t i=0; i<sysio::testing::num_chains_to_final; ++i) {
      produce_and_push_block();
      process_votes(1, num_nodes - 1); // all non-producing nodes (starting from node1) vote

      // We should not see pending_finalizer_policy in finality_data
      finality_data = node0.control->head_finality_data();
      BOOST_REQUIRE(!finality_data.pending_finalizer_policy.has_value());
   }

   // Produce one more block. The proposed finalizer policy is promoted to pending in this block.
   // We should see pending_finalizer_policy in finality_data
   produce_and_push_block();
   process_votes(1, num_nodes - 1); // all non-producing nodes (starting from node1) vote
   finality_data = node0.control->head_finality_data();
   BOOST_REQUIRE(finality_data.pending_finalizer_policy.has_value());

   // Produce another block. We should not see pending_finalizer_policy as
   // no proposed finalizer policy is promoted to pending in this block
   produce_and_push_block();
   process_votes(1, num_nodes - 1); // all non-producing nodes (starting from node1) vote
   finality_data = node0.control->head_finality_data();
   BOOST_REQUIRE(!finality_data.pending_finalizer_policy.has_value());
} FC_LOG_AND_RETHROW();

// The producer includes a qc only if it passes the structural checks receiving nodes apply. The qc stored for
// the head block below has dual finalizers voting strong in the active part and weak in the pending part, so
// the next block carries no qc and repeats its parent's qc claim.
BOOST_FIXTURE_TEST_CASE(produce_block_omits_qc_failing_basic_verification, finality_test_cluster<4>) try {
   // node0 moves to another key; node1..node3 keep theirs and are dual finalizers while the new policy is pending.
   std::array<size_t, num_nodes> key_indices = fin_policy_indices_0;
   key_indices[0] = 1;
   node0.finkeys.set_finalizer_policy(key_indices);

   for (size_t i = 0; i < sysio::testing::num_chains_to_final; ++i) {
      produce_and_push_block();
      process_votes(1, num_nodes - 1);
   }
   produce_and_push_block(); // the proposed policy becomes pending in this block, no votes processed for it

   const block_handle head = node0.control->head();
   const block_state_ptr& head_bsp = block_handle_accessor::get_bsp(head);
   BOOST_REQUIRE(head_bsp->pending_finalizer_policy);

   const size_t num_active  = head_bsp->active_finalizer_policy->finalizers.size();
   const size_t num_pending = head_bsp->pending_finalizer_policy->second->finalizers.size();
   vote_bitset_t all_active(num_active);
   all_active.flip();
   vote_bitset_t all_pending(num_pending);
   all_pending.flip();

   // Every finalizer votes strong in the active part and weak in the pending part. The signatures are never
   // checked: the structural checks reject the qc first.
   const qc_t inconsistent_qc{head_bsp->block_num(),
                              qc_sig_t{all_active, {}, bls_aggregate_signature{}},
                              qc_sig_t{vote_bitset_t(num_pending), all_pending, bls_aggregate_signature{}}};
   BOOST_CHECK_EXCEPTION(
      head_bsp->verify_qc_basic(inconsistent_qc), invalid_qc,
      sysio::testing::fc_exception_message_contains("does not vote the same on active and pending policies"));

   BOOST_REQUIRE(head_bsp->set_received_qc(inconsistent_qc));
   const std::optional<qc_t> best = head_bsp->get_best_qc();
   BOOST_REQUIRE(best.has_value());
   BOOST_REQUIRE(best->to_qc_claim() > head_bsp->core.latest_qc_claim()); // the qc would advance the claim

   const qc_claim_t parent_claim = head_bsp->core.latest_qc_claim();
   const signed_block_ptr b = produce_and_push_block(); // node1..node3 reject a block carrying the qc
   BOOST_CHECK(!b->qc);
   BOOST_CHECK_EQUAL(b->qc_claim, parent_claim);

   // Votes on the new head form a valid qc, which the following block includes.
   process_votes(1, num_nodes - 1);
   const signed_block_ptr next = produce_and_push_block();
   BOOST_REQUIRE(next->qc);
   BOOST_CHECK_EQUAL(next->qc->block_num, b->block_num());
   BOOST_CHECK(next->qc->is_strong());
} FC_LOG_AND_RETHROW();

BOOST_AUTO_TEST_SUITE_END()
