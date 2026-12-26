#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#include <boost/test/unit_test.hpp>
#pragma GCC diagnostic pop

#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <sysio/testing/tester.hpp>

#include <fc/exception/exception.hpp>
#include <fc/variant_object.hpp>
#include <fc/io/raw.hpp>

#include <algorithm>
#include <map>
#include <optional>
#include <utility>

#include "sysio.system_tester.hpp"

using namespace sysio_system;

// Decoded mirror of sysio.system peer_keys::peerkeys_t -- the element type returned by the
// getpeerkeys action. Field order must match its SYSLIB_SERIALIZE (producer_name)(peer_key).
struct gpk_peerkeys_t {
   name                                   producer_name;
   std::optional<fc::crypto::public_key>  peer_key;
};
FC_REFLECT(gpk_peerkeys_t, (producer_name)(peer_key))

class getpeerkeys_tester : public sysio_system_tester {
public:
   action_result regpeerkey( const name& proposer, const fc::crypto::public_key& key  ) {
      return push_action(proposer, "regpeerkey"_n, mvo()("proposer_finalizer_name", proposer)("key", key));
   }

   /// Push regpeerkey with an empty BLS key. fc cannot build one, so the action data is written by hand: the account,
   /// the key's position in `public_key`, the presence flag.
   action_result regpeerkey_empty_bls( const name& proposer ) {
      action act;
      act.account = config::system_account_name;
      act.name    = "regpeerkey"_n;
      act.data    = fc::raw::pack(proposer);
      act.data.push_back( static_cast<char>(std::to_underlying(fc::crypto::public_key::key_type::bls)) );
      act.data.push_back( 0 );
      return base_tester::push_contract_paid_action( std::move(act), proposer.to_uint64_t() );
   }

   /// Register an active finalizer key for each name.
   ///
   /// Required to reach the RANK WALK at all: `producer_rank::compute` sinks a keyless producer
   /// into the demoted tier, which is the tier the walk breaks at. Keys come from `get_bls_key`,
   /// whose private half this tester holds -- update_ranked_producers proposes a policy from them
   /// and a policy the node cannot sign freezes LIB.
   void register_finalizer_keys( const std::vector<name>& names ) {
      std::vector<account_name> registered;
      for (const auto& p : names) {
         auto [privkey, pubkey, pop, sig_provider] = sysio::testing::get_bls_key(p);
         BOOST_REQUIRE_EQUAL( success(), push_action(p, "regfinkey"_n, mvo()
            ("finalizer_name", p)("finalizer_key", pubkey.to_string())
            ("proof_of_possession", pop.to_string())) );
         registered.push_back(p);
      }
      set_node_finalizers(registered);
      produce_block();
   }

   /// The producers the chain is currently scheduled to produce blocks from.
   std::vector<name> active_schedule_names() {
      std::vector<name> names;
      for (const auto& p : control->active_producers().producers) names.push_back(p.producer_name);
      return names;
   }

   // Push the getpeerkeys action and decode its action return value -- the value the
   // net_plugin auto-bp-peering path consumes. Exercising the decoded return here guards
   // against a dropped action return value (a CDT codegen hazard that otherwise surfaces only
   // in the auto_bp_gossip_peering integration test).
   std::vector<gpk_peerkeys_t> get_peer_keys() {
      auto trace = TESTER::push_action( config::system_account_name, "getpeerkeys"_n,
                                        config::system_account_name, mvo() );
      BOOST_REQUIRE( trace && !trace->action_traces.empty() );
      return fc::raw::unpack<std::vector<gpk_peerkeys_t>>( trace->action_traces[0].return_value );
   }
};

BOOST_AUTO_TEST_SUITE(getpeerkeys_tests)

BOOST_FIXTURE_TEST_CASE( getpeerkeys_test, getpeerkeys_tester ) { try {
   // getpeerkeys ranks by POSITION among ELIGIBLE producers -- an active producers row whose
   // owner is an ACTIVE PRODUCER operator in sysio.opreg -- so the roster needs operator rows,
   // not just regproducer. It deliberately needs NO finalizer key: peer discovery has to cover a
   // producer scheduled through setprods before it registers one, or BP gossip cannot reach it.
   std::vector<name> prod_names = activate_producers_with_operators();

   // Register peer keys for the even-indexed producers; the odd ones stay keyless.
   std::map<name, fc::crypto::public_key> registered;
   for (size_t i=0; i<prod_names.size(); ++i) {
      if (i % 2 == 0) {
         auto key = get_public_key(prod_names[i]);
         BOOST_REQUIRE_EQUAL(success(), regpeerkey(prod_names[i], key));
         registered.emplace(prod_names[i], key);
      }
   }

   // getpeerkeys returns every producer; a registered one carries its peer key, an unregistered
   // one an empty optional. All 21 are in the active schedule, so this covers the SEED. A dropped
   // return value decodes to an empty vector and fails the size check below.
   auto peerkeys = get_peer_keys();
   BOOST_REQUIRE_EQUAL( peerkeys.size(), prod_names.size() );

   size_t with_key = 0;
   for (const auto& pk : peerkeys) {
      auto it = registered.find(pk.producer_name);
      if (it != registered.end()) {
         BOOST_REQUIRE( !!pk.peer_key );
         BOOST_REQUIRE_EQUAL( it->second, *pk.peer_key );
         ++with_key;
      } else {
         BOOST_REQUIRE( !pk.peer_key );
      }
   }
   BOOST_REQUIRE_EQUAL( with_key, registered.size() );
} FC_LOG_AND_RETHROW() }

// Peer discovery answers "who is producing blocks", and the schedule -- not rank -- is the
// authority on that. `peer_keys_db_t::update_peer_keys` returns early only on an EMPTY response,
// so a non-empty one ERASES every producer it omits: omitting a live producer evicts it from the
// BP peer map and cuts it out of the gossip mesh.
//
// Rank alone cannot identify those producers. A demoted producer retained by the
// `min_schedule_size` floor still holds its slot and still produces -- its next block is what
// clears the demotion -- yet it sorts into the tier the rank walk stops at. This test builds the
// same situation the cheap way: terminating an operator makes the rank walk skip it immediately,
// while the schedule it is producing under is unchanged.
BOOST_FIXTURE_TEST_CASE( getpeerkeys_returns_every_scheduled_producer, getpeerkeys_tester ) { try {
   std::vector<name> prod_names = activate_producers_with_operators();

   const auto scheduled = active_schedule_names();
   BOOST_REQUIRE( !scheduled.empty() );
   const auto dropped = scheduled.front();

   // Baseline: it is returned before the termination. These producers hold no finalizer key, so
   // they are all demoted-tier and the rank walk breaks immediately -- the SEED is what covers
   // them here, which is exactly the property under test. The rank walk has its own case below.
   {
      auto peerkeys = get_peer_keys();
      BOOST_REQUIRE( std::any_of(peerkeys.begin(), peerkeys.end(),
         [&](const gpk_peerkeys_t& pk) { return pk.producer_name == dropped; }) );
   }

   terminate_operator( dropped );

   // Still scheduled -- the chain is producing its blocks from this very set.
   const auto after = active_schedule_names();
   BOOST_REQUIRE_MESSAGE(
      std::find(after.begin(), after.end(), dropped) != after.end(),
      dropped.to_string() << " should still be in the active schedule" );

   // ... so peer discovery must still return it, even though it is no longer an eligible operator
   // and the rank walk skips it.
   auto peerkeys = get_peer_keys();
   BOOST_REQUIRE_MESSAGE(
      std::any_of(peerkeys.begin(), peerkeys.end(),
         [&](const gpk_peerkeys_t& pk) { return pk.producer_name == dropped; }),
      "a scheduled producer was omitted from peer discovery and would be evicted from the peer map" );

   // Every scheduled producer, not just the one under test, and each exactly once.
   for (const auto& p : after) {
      const auto hits = std::count_if(peerkeys.begin(), peerkeys.end(),
         [&](const gpk_peerkeys_t& pk) { return pk.producer_name == p; });
      BOOST_REQUIRE_MESSAGE( hits == 1,
         p.to_string() << " appears " << hits << " times in peer discovery; expected exactly 1" );
   }
} FC_LOG_AND_RETHROW() }

// The RANK WALK half of getpeerkeys: producers past the active schedule.
//
// The other two cases register no finalizer key, so every row is demoted-tier and the walk breaks
// on its first iteration -- they cover the seed and nothing else. Here all 24 hold an active key,
// so the 3 that the 21-slot schedule left out are reachable ONLY by walking the rank index. That
// is also what the dedupe between the seed and the walk is exercised by: the 21 scheduled
// producers are added by the seed first and must not appear twice.
BOOST_FIXTURE_TEST_CASE( getpeerkeys_walks_past_the_active_schedule, getpeerkeys_tester ) { try {
   constexpr size_t total = 24;   // 21 scheduled + 3 that only the rank walk can reach
   std::vector<name> prod_names = activate_producers_with_operators( total );
   register_finalizer_keys( prod_names );

   const auto scheduled = active_schedule_names();
   BOOST_REQUIRE_EQUAL( scheduled.size(), 21u );

   auto peerkeys = get_peer_keys();

   // Precondition: without the walk this is 21. Asserted so a regression that breaks the walk
   // fails HERE rather than silently reducing this case to the seed.
   BOOST_REQUIRE_MESSAGE( peerkeys.size() == total,
      "peer discovery returned " << peerkeys.size() << " of " << total
      << "; the rank walk did not reach the unscheduled producers" );

   for (const auto& p : prod_names) {
      const auto hits = std::count_if(peerkeys.begin(), peerkeys.end(),
         [&](const gpk_peerkeys_t& pk) { return pk.producer_name == p; });
      BOOST_REQUIRE_MESSAGE( hits == 1,
         p.to_string() << " appears " << hits << " times in peer discovery; expected exactly 1" );
   }
} FC_LOG_AND_RETHROW() }

// regpeerkey accepts only a K1 key, the one type BP gossip signs with.
BOOST_FIXTURE_TEST_CASE( regpeerkey_accepts_only_k1_keys, getpeerkeys_tester ) { try {
   using private_key = fc::crypto::private_key;

   const std::vector<name> prod_names = activate_producers_with_operators();
   const name producer = prod_names[0];
   const name keyless  = prod_names[1];
   const auto k1_key   = get_public_key(producer);
   BOOST_REQUIRE_EQUAL( success(), regpeerkey(producer, k1_key) );

   std::vector<fc::crypto::public_key> other_keys{ get_public_key<mock::webauthn_private_key>(producer) };
   for (const auto type : { private_key::key_type::r1, private_key::key_type::em,
                            private_key::key_type::ed, private_key::key_type::bls })
      other_keys.push_back( private_key::generate(type).get_public_key() );

   // Refused both as a first key and as a replacement.
   const auto refused = wasm_assert_msg("only K1 keys are allowed in regpeerkey action");
   for (const name& account : { producer, keyless }) {
      for (const auto& key : other_keys)
         BOOST_REQUIRE_EQUAL( refused, regpeerkey(account, key) );
      BOOST_REQUIRE_EQUAL( refused, regpeerkey_empty_bls(account) );
   }

   // The K1 key is still there and nothing was stored for the other account.
   const auto peerkeys = get_peer_keys();
   BOOST_REQUIRE_EQUAL( peerkeys.size(), prod_names.size() );
   for (const auto& pk : peerkeys) {
      BOOST_REQUIRE_EQUAL( !!pk.peer_key, pk.producer_name == producer );
      if (pk.peer_key)
         BOOST_REQUIRE_EQUAL( k1_key, *pk.peer_key );
   }
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_SUITE_END()
