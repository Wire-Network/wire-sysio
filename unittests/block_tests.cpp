#include <boost/test/unit_test.hpp>
#include <sysio/testing/tester.hpp>
#include <sysio/chain/snapshot_detail.hpp>
#include <sysio/chain/block_handle.hpp>
#include <sysio/chain/genesis_state.hpp>
#include <test_contracts.hpp>

using namespace sysio;
using namespace testing;
using namespace chain;

// Accessor reaches into block_handle's private internal() for tests that need
// the underlying block_state_ptr. block_handle declares friend block_handle_accessor.
namespace sysio::chain {
   struct block_handle_accessor {
      static const block_state_ptr& get_bsp(const block_handle& h) { return h.internal(); }
   };
}

BOOST_AUTO_TEST_SUITE(block_tests)

BOOST_AUTO_TEST_CASE( block_with_invalid_tx_test )
{
   savanna_tester main;

   // First we create a valid block with valid transaction
   main.create_account("newacc"_n, config::system_account_name, false, true, false);
   auto b = main.produce_block();

   // Make a copy of the valid block and corrupt the transaction
   auto copy_b = b->clone();
   auto signed_tx = copy_b->transactions.back().trx.get_signed_transaction();
   auto it = std::ranges::find_if(signed_tx.actions, [](const action& a) { return a.name == "newaccount"_n; });
   BOOST_REQUIRE(it != signed_tx.actions.end());
   auto& act = *it;
   auto act_data = act.template data_as<newaccount>();
   // Make the transaction invalid by having the new account name the same as the creator name
   act_data.name = act_data.creator;
   act.data = fc::raw::pack(act_data);
   // Re-sign the transaction
   signed_tx.signatures.clear();
   signed_tx.sign(main.get_private_key(config::system_account_name, "active"), main.get_chain_id());
   // Replace the valid transaction with the invalid transaction
   auto invalid_packed_tx = packed_transaction(signed_tx);
   copy_b->transactions.back().trx = std::move(invalid_packed_tx);

   // Re-calculate the transaction merkle
   deque<digest_type> trx_digests;
   const auto& trxs = copy_b->transactions;
   for( const auto& a : trxs )
      trx_digests.emplace_back( a.digest() );
   copy_b->transaction_mroot = calculate_merkle( std::move(trx_digests) );

   // Re-sign the block
   copy_b->producer_signatures = {main.get_private_key(config::system_account_name, "active").sign(copy_b->calculate_id())};

   // Push block with invalid transaction to other chain
   savanna_tester validator;
   auto signed_copy_b = signed_block::create_signed_block(std::move(copy_b));
   auto [best_head, obh] = validator.control->accept_block( signed_copy_b->calculate_id(), signed_copy_b );
   BOOST_REQUIRE(obh);
   validator.control->abort_block();
   BOOST_REQUIRE_THROW(validator.control->apply_blocks( {}, trx_meta_cache_lookup{} ), account_name_exists_exception);

}

BOOST_AUTO_TEST_CASE( block_with_invalid_tx_mroot_test )
{
   savanna_tester main;

   // First we create a valid block with valid transaction
   main.create_account("newacc"_n, config::system_account_name, false, true, false);
   auto b = main.produce_block();

   // Make a copy of the valid block and corrupt the transaction
   auto copy_b = b->clone();
   const auto& packed_trx = copy_b->transactions.back().trx;
   auto signed_tx = packed_trx.get_signed_transaction();

   // Change the transaction that will be run
   signed_tx.actions[0].name = "something"_n;
   // Re-sign the transaction
   signed_tx.signatures.clear();
   signed_tx.sign(main.get_private_key(config::system_account_name, "active"), main.get_chain_id());
   // Replace the valid transaction with the invalid transaction
   auto invalid_packed_tx = packed_transaction(std::move(signed_tx), packed_trx.get_compression());
   copy_b->transactions.back().trx = std::move(invalid_packed_tx);

   // Re-sign the block
   copy_b->producer_signatures = {main.get_private_key(config::system_account_name, "active").sign(copy_b->calculate_id())};

   // Push block with invalid transaction to other chain
   savanna_tester validator;
   auto signed_copy_b = signed_block::create_signed_block(std::move(copy_b));
   BOOST_REQUIRE_EXCEPTION(validator.control->accept_block( signed_copy_b->calculate_id(), signed_copy_b ), block_validate_exception,
                           [] (const fc::exception& e)->bool {
                              return e.to_detail_string().find("invalid block transaction merkle root") != std::string::npos;
                           }) ;
}

template <typename T = savanna_validating_tester>
std::pair<signed_block_ptr, signed_block_ptr> corrupt_trx_in_block(T& main, account_name act_name) {
   // First we create a valid block with valid transaction
   main.create_account(act_name, config::system_account_name, false, true, false);
   signed_block_ptr b = main.produce_block_no_validation();

   // Make a copy of the valid block and corrupt the transaction
   auto copy_b = b->clone();
   const auto& packed_trx = copy_b->transactions.back().trx;
   auto signed_tx = packed_trx.get_signed_transaction();
   // Corrupt one signature
   signed_tx.signatures.clear();
   signed_tx.sign(main.get_private_key(act_name, "active"), main.get_chain_id());

   // Replace the valid transaction with the invalid transaction
   auto invalid_packed_tx = packed_transaction(signed_tx, packed_trx.get_compression());
   copy_b->transactions.back().trx = std::move(invalid_packed_tx);

   // Re-calculate the transaction merkle
   deque<digest_type> trx_digests;
   const auto& trxs = copy_b->transactions;
   for( const auto& a : trxs )
      trx_digests.emplace_back( a.digest() );
   copy_b->transaction_mroot = calculate_merkle( std::move(trx_digests) );

   // Re-sign the block
   copy_b->producer_signatures = {main.get_private_key(b->producer, "active").sign(copy_b->calculate_id())};

   return std::pair<signed_block_ptr, signed_block_ptr>(b, signed_block::create_signed_block(std::move(copy_b)));
}

// verify that a block with a transaction with an incorrect signature, is blindly accepted from a trusted producer
BOOST_AUTO_TEST_CASE( trusted_producer_test )
{
   flat_set<account_name> trusted_producers = { "defproducera"_n, "defproducerc"_n };
   savanna_validating_tester main(trusted_producers);
   // only using validating_tester to keep the 2 chains in sync, not to validate that the validating_node matches the main node,
   // since it won't be
   main.skip_validate = true;

   // First we create a valid block with valid transaction
   std::set<account_name> producers = { "defproducera"_n, "defproducerb"_n, "defproducerc"_n, "defproducerd"_n };
   for (auto prod : producers)
       main.create_account(prod, config::system_account_name, false, true, false);
   auto b = main.produce_block();

   std::vector<account_name> schedule(producers.cbegin(), producers.cend());
   auto trace = main.set_producers(schedule);

   while (b->producer != "defproducera"_n) {
      b = main.produce_block();
   }

   auto blocks = corrupt_trx_in_block(main, "tstproducera"_n);
   main.validate_push_block( blocks.second );
}

// like trusted_producer_test, except verify that any entry in the trusted_producer list is accepted
BOOST_AUTO_TEST_CASE( trusted_producer_verify_2nd_test )
{
   flat_set<account_name> trusted_producers = { "defproducera"_n, "defproducerc"_n };
   savanna_validating_tester main(trusted_producers);
   // only using validating_tester to keep the 2 chains in sync, not to validate that the validating_node matches the main node,
   // since it won't be
   main.skip_validate = true;

   // First we create a valid block with valid transaction
   std::set<account_name> producers = { "defproducera"_n, "defproducerb"_n, "defproducerc"_n, "defproducerd"_n };
   for (auto prod : producers)
       main.create_account(prod, config::system_account_name, false, true, false);
   auto b = main.produce_block();

   std::vector<account_name> schedule(producers.cbegin(), producers.cend());
   auto trace = main.set_producers(schedule);

   while (b->producer != "defproducerc"_n) {
      b = main.produce_block();
   }

   auto blocks = corrupt_trx_in_block(main, "tstproducera"_n);
   main.validate_push_block( blocks.second );
}

// verify that a block with a transaction with an incorrect signature, is rejected if it is not from a trusted producer
BOOST_AUTO_TEST_CASE_TEMPLATE( untrusted_producer_test, T, validating_testers )
{
   flat_set<account_name> trusted_producers = { "defproducera"_n, "defproducerc"_n };
   T main(trusted_producers);
   // only using validating_tester to keep the 2 chains in sync, not to validate that the validating_node matches the main node,
   // since it won't be
   main.skip_validate = true;

   // First we create a valid block with valid transaction
   std::set<account_name> producers = { "defproducera"_n, "defproducerb"_n, "defproducerc"_n, "defproducerd"_n };
   for (auto prod : producers)
       main.create_account(prod, config::system_account_name, false, true, false);
   auto b = main.produce_block();

   std::vector<account_name> schedule(producers.cbegin(), producers.cend());
   auto trace = main.set_producers(schedule);

   while (b->producer != "defproducerb"_n) {
      b = main.produce_block();
   }

   auto blocks = corrupt_trx_in_block<T>(main, "tstproducera"_n);
   BOOST_REQUIRE_THROW(main.validate_push_block( blocks.second ), unsatisfied_authorization);
}

/**
 * Ensure that the block broadcasted by producing node and receiving node is identical
 */
BOOST_AUTO_TEST_CASE_TEMPLATE( broadcasted_block_test, T, testers )
{

  T producer_node;
  T receiving_node;

  signed_block_ptr bcasted_blk_by_prod_node;
  signed_block_ptr bcasted_blk_by_recv_node;

  producer_node.control->accepted_block().connect( [&](block_signal_params t) {
    const auto& [ block, id ] = t;
    bcasted_blk_by_prod_node = block;
  });
  receiving_node.control->accepted_block().connect( [&](block_signal_params t) {
    const auto& [ block, id ] = t;
    bcasted_blk_by_recv_node = block;
  });

  auto b = producer_node.produce_block();
  receiving_node.push_block(b);

  bytes bcasted_blk_by_prod_node_packed = fc::raw::pack(*bcasted_blk_by_prod_node);
  bytes bcasted_blk_by_recv_node_packed = fc::raw::pack(*bcasted_blk_by_recv_node);
  BOOST_CHECK(std::equal(bcasted_blk_by_prod_node_packed.begin(), bcasted_blk_by_prod_node_packed.end(), bcasted_blk_by_recv_node_packed.begin()));
}

/**
 * Verify abort block returns applied transactions in block
 */
BOOST_FIXTURE_TEST_CASE( abort_block_transactions, validating_tester) { try {

      produce_block();
      signed_transaction trx;

      account_name a = "newco"_n;
      account_name creator = config::system_account_name;

      // account does not exist before test
      BOOST_REQUIRE_EXCEPTION(control->get_account( a ), fc::exception,
                              [a] (const fc::exception& e)->bool {
                                 return std::string( e.what() ).find( a.to_string() ) != std::string::npos;
                              }) ;

      auto owner_auth = authority( get_public_key( a, "owner" ) );
      trx.actions.emplace_back( vector<permission_level>{{creator,config::active_name}},
                                newaccount{
                                      .creator  = creator,
                                      .name     = a,
                                      .owner    = owner_auth,
                                      .active   = authority( get_public_key( a, "active" ) )
                                });
      set_transaction_headers(trx);
      trx.sign( get_private_key( creator, "active" ), get_chain_id()  );
      auto trace = push_transaction( trx );

      get_account( a ); // throws if it does not exist

      deque<transaction_metadata_ptr> unapplied_trxs = control->abort_block();

      // verify transaction returned from abort_block()
      BOOST_REQUIRE_EQUAL( 1u,  unapplied_trxs.size() );
      BOOST_REQUIRE_EQUAL( trx.id(), unapplied_trxs.at(0)->id() );

      // account does not exist block was aborted which had transaction
      BOOST_REQUIRE_EXCEPTION(get_account( a ), fc::exception,
                              [a] (const fc::exception& e)->bool {
                                 return std::string( e.what() ).find( a.to_string() ) != std::string::npos;
                              }) ;

      produce_block();

   } FC_LOG_AND_RETHROW() }

/**
 * Verify abort block returns applied transactions in block
 */
BOOST_FIXTURE_TEST_CASE( abort_block_transactions_tester, validating_tester) { try {

      produce_block();
      signed_transaction trx;

      account_name a = "newco"_n;
      account_name creator = config::system_account_name;

      // account does not exist before test
      BOOST_REQUIRE_EXCEPTION(get_account( a ), fc::exception,
                              [a] (const fc::exception& e)->bool {
                                 return std::string( e.what() ).find( a.to_string() ) != std::string::npos;
                              }) ;

      auto owner_auth = authority( get_public_key( a, "owner" ) );
      trx.actions.emplace_back( vector<permission_level>{{creator,config::active_name}},
                                newaccount{
                                      .creator  = creator,
                                      .name     = a,
                                      .owner    = owner_auth,
                                      .active   = authority( get_public_key( a, "active" ) )
                                });
      set_transaction_headers(trx);
      trx.sign( get_private_key( creator, "active" ), get_chain_id()  );
      auto trace = push_transaction( trx );

      get_account( a ); // throws if it does not exist

      produce_block( fc::milliseconds(config::block_interval_ms*2) ); // aborts block, tester should reapply trx

      get_account( a ); // throws if it does not exist

      deque<transaction_metadata_ptr> unapplied_trxs = control->abort_block(); // should be empty now

      BOOST_REQUIRE_EQUAL( 0u,  unapplied_trxs.size() );

   } FC_LOG_AND_RETHROW() }

// Verify blocks are produced when onblock fails
BOOST_AUTO_TEST_CASE(no_onblock_test) { try {
   savanna_tester c;

   c.produce_block_ex();
   auto r = c.produce_block_ex();
   BOOST_TEST_REQUIRE(!!r.onblock_trace);
   BOOST_TEST(!!r.onblock_trace->receipt);
   BOOST_TEST(!r.onblock_trace->except);
   BOOST_TEST(!r.onblock_trace->except_ptr);
   BOOST_TEST(!r.block->finality_mroot.empty());

   // Deploy contract that rejects all actions dispatched to it with the following exceptions:
   //   * sysio::setcode to set code on the sysio is allowed (unless the rejectall account exists)
   //   * sysio::newaccount is allowed only if it creates the rejectall account.
   c.set_code( config::system_account_name, test_contracts::reject_all_wasm() );
   c.produce_block();
   r = c.produce_block_ex(); // empty block, no valid onblock since it is rejected
   BOOST_TEST_REQUIRE(!!r.onblock_trace);
   BOOST_TEST(!r.onblock_trace->receipt);
   BOOST_TEST(!!r.onblock_trace->except);
   BOOST_TEST(!!r.onblock_trace->except_ptr);

   // finality_mroot is the root of the Finality Tree
   // associated with the block, i.e. the root of
   // validation_tree(core.latest_qc_claim().block_num).
   BOOST_TEST(!r.block->finality_mroot.empty());
   c.produce_empty_block();

} FC_LOG_AND_RETHROW() }

// Verify a block with invalid QC block number is rejected.
BOOST_FIXTURE_TEST_CASE( invalid_qc_claim_block_num_test, validating_tester ) {
   skip_validate = true;

   // First we create a valid block
   create_account("newacc"_n);
   auto b = produce_block_no_validation();

   // Make a copy of the valid block
   auto copy_b = b->clone();

   // Set QC claim block number to an invalid number (QC claim block number cannot be greater than previous block number)
   copy_b->qc_claim.block_num = copy_b->block_num(); // copy_b->block_num() is 1 greater than previous block number

   // Re-sign the block
   copy_b->producer_signatures = {get_private_key(config::system_account_name, "active").sign(copy_b->calculate_id())};

   // Push the corrupted block. It must be rejected.
   BOOST_REQUIRE_EXCEPTION(validate_push_block(signed_block::create_signed_block(std::move(copy_b))), invalid_qc_claim,
                           [] (const fc::exception& e)->bool {
                              return e.to_detail_string().find("that is greater than the previous block number") != std::string::npos;
                           }) ;
}

// Verify that a block with an invalid finality mroot is rejected
BOOST_FIXTURE_TEST_CASE( invalid_finality_mroot_test, tester )
{
   produce_blocks(5);

   // Create a block with transaction
   create_account("newacc"_n);
   auto b = produce_block();

   // Make a copy of the block and corrupt its finality mroot
   auto copy_b = b->clone();
   copy_b->finality_mroot = digest_type::hash("corrupted");

   // Re-sign the block
   copy_b->producer_signatures = {get_private_key(config::system_account_name, "active").sign(copy_b->calculate_id())};

   // Push the block containing corrupted finality mroot. It should fail
   BOOST_REQUIRE_EXCEPTION(push_block(signed_block::create_signed_block(std::move(copy_b))),
                           block_validate_exception,
                           [] (const fc::exception& e)->bool {
                              return e.to_detail_string().find("computed finality mroot") != std::string::npos &&
                                     e.to_detail_string().find("does not match supplied finality mroot") != std::string::npos;
                           });
}

// Verify that a block with block_extensions is rejected
BOOST_FIXTURE_TEST_CASE( no_block_extensions_allowed_test, validating_tester ) {
   skip_validate = true;

   // First we create a valid block
   create_account("newacc"_n);
   auto b = produce_block_no_validation();

   // Make a copy and inject a dummy block extension
   auto copy_b = b->clone();
   copy_b->block_extensions.emplace_back(0xFFFF, std::vector<char>{0x00});

   // Re-sign the block
   copy_b->producer_signatures = {get_private_key(config::system_account_name, "active").sign(copy_b->calculate_id())};

   // Push the block with extensions. It must be rejected.
   BOOST_REQUIRE_EXCEPTION(validate_push_block(signed_block::create_signed_block(std::move(copy_b))), invalid_block_extension,
                           [] (const fc::exception& e)->bool {
                              return e.to_detail_string().find("No block extensions currently supported") != std::string::npos;
                           });
}

namespace {

/// A copy of `b` changed by `tamper` and re-signed by its producer.
template <typename Tamper>
signed_block_ptr resigned_copy(const signed_block_ptr& b, Tamper&& tamper) {
   mutable_block_ptr copy_b = b->clone();
   std::forward<Tamper>(tamper)(*copy_b);
   const private_key_type key = base_tester::get_private_key(copy_b->producer, "active");
   copy_b->producer_signatures = {key.sign(copy_b->calculate_id())};
   return signed_block::create_signed_block(std::move(copy_b));
}

} // anonymous namespace

// Header validation accepts a proposer policy diff only with its own block's timestamp and the version after that of
// the last proposed schedule, whether that schedule is active, proposed or pending. The block as produced is accepted,
// and its schedule becomes active on the validating node.
BOOST_FIXTURE_TEST_CASE( proposer_policy_diff_header_validation_test, validating_tester ) try {
   create_accounts( {"alice"_n, "bob"_n, "carol"_n} );
   produce_block();

   const auto head_state = [&]() -> block_state_ptr { return block_handle_accessor::get_bsp(head()); };

   // Proposes `producers` in a block that is not pushed to the validating node, checks that header validation rejects
   // the block re-signed with its diff version one lower or one higher, then pushes the block as produced.
   const auto propose_and_check_version = [&](const std::vector<account_name>& producers) -> signed_block_ptr {
      set_producers(producers);
      const signed_block_ptr blk = produce_block_no_validation();
      BOOST_TEST_REQUIRE( !!blk->new_proposer_policy_diff );
      const uint32_t version = blk->new_proposer_policy_diff->version;
      for (const uint32_t bad_version : {version - 1, version + 1}) {
         BOOST_TEST_CONTEXT("version " << bad_version) {
            const signed_block_ptr bad = resigned_copy(blk, [&](signed_block& sb) {
               sb.new_proposer_policy_diff->version = bad_version;
            });
            BOOST_CHECK_EXCEPTION( validating_node->accept_block(bad->calculate_id(), bad),
                                   invalid_block_header_extension,
                                   fc_exception_message_starts_with("new proposer policy version") );
         }
      }
      validate_push_block(blk);
      BOOST_TEST( validating_node->head().id() == blk->calculate_id() );
      return blk;
   };

   // No schedule in flight: the version follows the active one.
   const uint32_t active_version = control->active_producers().version;
   const signed_block_ptr b = propose_and_check_version({"alice"_n});
   const proposer_policy_diff& diff = *b->new_proposer_policy_diff;
   BOOST_TEST( diff.version == active_version + 1 );
   BOOST_TEST( diff.proposal_time == b->timestamp );
   for (const uint32_t slot : {b->timestamp.slot - 1, b->timestamp.slot + 1}) {
      BOOST_TEST_CONTEXT("proposal_time slot " << slot) {
         const signed_block_ptr bad = resigned_copy(b, [&](signed_block& sb) {
            sb.new_proposer_policy_diff->proposal_time = block_timestamp_type{slot};
         });
         BOOST_CHECK_EXCEPTION( validating_node->accept_block(bad->calculate_id(), bad), invalid_block_header_extension,
                                fc_exception_message_starts_with("new proposer policy proposal_time") );
      }
   }

   // A schedule proposed in one round is active no later than the start of the round after next.
   for (uint32_t i = 0; i < 3 * config::producer_repetitions; ++i) {
      if (validating_node->active_producers().version == diff.version)
         break;
      produce_block();
   }
   BOOST_TEST( validating_node->active_producers().version == diff.version );
   BOOST_TEST_REQUIRE( validating_node->active_producers().producers.size() == 1u );
   BOOST_TEST( validating_node->active_producers().producers.front().producer_name == "alice"_n );
   BOOST_TEST( head().producer() == "alice"_n );

   // A schedule already proposed: the version follows the proposed one, not the active one.
   set_producers( {"bob"_n} );
   BOOST_TEST_REQUIRE( !!produce_block()->new_proposer_policy_diff );
   BOOST_TEST_REQUIRE( !!head_state()->latest_proposed_proposer_policy );
   const uint32_t proposed_version = head_state()->latest_proposed_proposer_policy->proposer_schedule.version;
   BOOST_TEST( proposed_version == diff.version + 1 );
   BOOST_TEST( propose_and_check_version({"alice"_n, "bob"_n})->new_proposer_policy_diff->version ==
               proposed_version + 1 );

   // Only a pending schedule: the version follows the pending one, not the active one.
   for (uint32_t i = 0; i < 2 * config::producer_repetitions; ++i) {
      if (head_state()->latest_pending_proposer_policy && !head_state()->latest_proposed_proposer_policy)
         break;
      produce_block();
   }
   BOOST_TEST_REQUIRE( !!head_state()->latest_pending_proposer_policy );
   BOOST_TEST_REQUIRE( !head_state()->latest_proposed_proposer_policy );
   const uint32_t pending_version = head_state()->latest_pending_proposer_policy->proposer_schedule.version;
   BOOST_TEST( pending_version > validating_node->active_producers().version );
   BOOST_TEST( propose_and_check_version({"carol"_n})->new_proposer_policy_diff->version == pending_version + 1 );
} FC_LOG_AND_RETHROW()

// Header validation accepts a finalizer policy diff only with the generation that follows its parent's.
BOOST_FIXTURE_TEST_CASE( finalizer_policy_diff_generation_header_validation_test, validating_tester ) try {
   create_accounts( {"alice"_n, "bob"_n} );
   produce_block();

   set_finalizers( {"alice"_n, "bob"_n} );
   const signed_block_ptr b = produce_block_no_validation();
   BOOST_TEST_REQUIRE( !!b->new_finalizer_policy_diff );
   const uint32_t generation = b->new_finalizer_policy_diff->generation;

   for (const uint32_t bad_generation : {generation - 1, generation + 1}) {
      BOOST_TEST_CONTEXT("generation " << bad_generation) {
         const signed_block_ptr bad = resigned_copy(b, [&](signed_block& sb) {
            sb.new_finalizer_policy_diff->generation = bad_generation;
         });
         BOOST_CHECK_EXCEPTION( validating_node->accept_block(bad->calculate_id(), bad), invalid_block_header_extension,
                                fc_exception_message_starts_with("new finalizer policy generation") );
      }
   }

   validate_push_block(b);
   BOOST_TEST( validating_node->head().id() == b->calculate_id() );
   produce_block();
} FC_LOG_AND_RETHROW()

// Header validation rejects a proposer policy diff that does not apply to the last proposed schedule, or whose result is
// not a valid schedule. The block as produced is accepted, with no schedule in flight and with one.
BOOST_FIXTURE_TEST_CASE( proposer_policy_diff_result_header_validation_test, validating_tester ) try {
   create_accounts( {"alice"_n, "bob"_n, "carol"_n, "dave"_n} );
   produce_block();

   struct invalid_diff {
      std::string                                error;
      std::function<void(producer_auth_diff_t&)> tamper;
   };
   const std::vector<invalid_diff> invalid_diffs = {
      {"producer schedule must not be empty", [](producer_auth_diff_t& diff) { diff.insert_indexes.clear(); }},
      {"duplicate producer name", [](producer_auth_diff_t& diff) {
         diff.insert_indexes[1].second = diff.insert_indexes[0].second;
      }},
      {"authority threshold must be positive", [](producer_auth_diff_t& diff) {
         std::visit([](auto& authority) { authority.threshold = 0; }, diff.insert_indexes[0].second.authority);
      }},
      {"exceeds max", [](producer_auth_diff_t& diff) {
         diff.remove_indexes.clear();
         diff.insert_indexes.resize(config::max_producers, diff.insert_indexes[0]);
         for (uint16_t i = 0; i < config::max_producers; ++i)
            diff.insert_indexes[i].first = i;
      }},
      {"not in range", [](producer_auth_diff_t& diff) { diff.insert_indexes.back().first = config::max_producers; }}
   };

   for (const std::vector<account_name>& producers : {std::vector{"alice"_n, "bob"_n}, std::vector{"carol"_n, "dave"_n}}) {
      set_producers(producers);
      const signed_block_ptr blk = produce_block_no_validation();
      BOOST_TEST_REQUIRE( !!blk->new_proposer_policy_diff );
      BOOST_TEST_REQUIRE( blk->new_proposer_policy_diff->producer_auth_diff.insert_indexes.size() == 2u );
      for (const auto& [error, tamper] : invalid_diffs) {
         BOOST_TEST_CONTEXT(error) {
            const signed_block_ptr bad = resigned_copy(blk, [&](signed_block& sb) {
               tamper(sb.new_proposer_policy_diff->producer_auth_diff);
            });
            BOOST_CHECK_EXCEPTION( validating_node->accept_block(bad->calculate_id(), bad),
                                   invalid_block_header_extension,
                                   [&](const fc::exception& e) {
                                      return e.top_message().starts_with("new proposer policy is invalid") &&
                                             e.top_message().find(error) != std::string::npos;
                                   } );
         }
      }
      validate_push_block(blk);
      BOOST_TEST( validating_node->head().id() == blk->calculate_id() );
   }
   BOOST_TEST( !!block_handle_accessor::get_bsp(validating_node->head())->latest_proposed_proposer_policy );
   produce_block();
} FC_LOG_AND_RETHROW()

// Header validation rejects a finalizer policy diff that does not apply to the last proposed policy, or whose result is
// not a valid policy. The block as produced is accepted, with no policy in flight and with one.
BOOST_FIXTURE_TEST_CASE( finalizer_policy_diff_result_header_validation_test, validating_tester ) try {
   create_accounts( {"alice"_n, "bob"_n, "carol"_n, "dave"_n} );
   produce_block();

   struct invalid_diff {
      std::string                                 error;
      std::function<void(finalizer_policy_diff&)> tamper;
   };
   const std::vector<invalid_diff> invalid_diffs = {
      {"finalizers must not be empty", [](finalizer_policy_diff& diff) { diff.finalizers_diff.insert_indexes.clear(); }},
      {"duplicate public_key", [](finalizer_policy_diff& diff) {
         diff.finalizers_diff.insert_indexes[1].second = diff.finalizers_diff.insert_indexes[0].second;
      }},
      {"not a canonical point on the curve", [](finalizer_policy_diff& diff) {
         diff.finalizers_diff.insert_indexes[1].second.public_key.data.fill(0x42);
      }},
      {"must not be the identity point", [](finalizer_policy_diff& diff) {
         diff.finalizers_diff.insert_indexes[1].second.public_key.data = {};
      }},
      {"weight must be positive", [](finalizer_policy_diff& diff) {
         diff.finalizers_diff.insert_indexes[0].second.weight = 0;
      }},
      {"threshold (0) must be", [](finalizer_policy_diff& diff) { diff.threshold = 0; }},
      {"threshold (3) must be", [](finalizer_policy_diff& diff) { ++diff.threshold; }},
      {"exceeds max", [](finalizer_policy_diff& diff) {
         auto& [remove_indexes, insert_indexes] = diff.finalizers_diff;
         remove_indexes.clear();
         insert_indexes.resize(config::max_finalizers, insert_indexes[0]);
         for (uint32_t i = 0; i < config::max_finalizers; ++i)
            insert_indexes[i].first = i;
      }},
      {"not in range", [](finalizer_policy_diff& diff) {
         diff.finalizers_diff.insert_indexes.back().first = config::max_finalizers;
      }}
   };

   for (const std::vector<account_name>& finalizers : {std::vector{"alice"_n, "bob"_n}, std::vector{"carol"_n, "dave"_n}}) {
      set_finalizers({.finalizers = {{finalizers[0], 1}, {finalizers[1], 1}}, .threshold = 2, .local_finalizers = {}});
      const signed_block_ptr blk = produce_block_no_validation();
      BOOST_TEST_REQUIRE( !!blk->new_finalizer_policy_diff );
      BOOST_TEST_REQUIRE( blk->new_finalizer_policy_diff->finalizers_diff.insert_indexes.size() == 2u );
      for (const auto& [error, tamper] : invalid_diffs) {
         BOOST_TEST_CONTEXT(error) {
            const signed_block_ptr bad = resigned_copy(blk, [&](signed_block& sb) {
               tamper(*sb.new_finalizer_policy_diff);
            });
            BOOST_CHECK_EXCEPTION( validating_node->accept_block(bad->calculate_id(), bad),
                                   invalid_block_header_extension,
                                   [&](const fc::exception& e) {
                                      return e.top_message().starts_with("new finalizer policy is invalid") &&
                                             e.top_message().find(error) != std::string::npos;
                                   } );
         }
      }
      validate_push_block(blk);
      BOOST_TEST( validating_node->head().id() == blk->calculate_id() );
   }
   BOOST_TEST( block_handle_accessor::get_bsp(validating_node->head())->proposed_finalizer_policies.size() == 2u );
   produce_block();
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE( transaction_receipt_digest_format_test )
{
   // Golden-value test locking in the transaction_receipt digest format:
   //   digest = sha256( pack(cpu_usage_us) || pack(trx.digest()) )
   // A reorder, added field, or removed field in transaction_receipt::digest() will
   // change the hash and fail this test.

   transaction_receipt r;
   r.cpu_usage_us = { fc::unsigned_int(100), fc::unsigned_int(200) };

   // Reconstruct the expected digest from first principles.
   auto expected = [&]() {
      digest_type::encoder enc;
      fc::raw::pack( enc, r.cpu_usage_us );
      fc::raw::pack( enc, r.trx.digest() );
      return enc.result();
   };

   BOOST_CHECK_EQUAL( r.digest(), expected() );

   // Stability across calls.
   BOOST_CHECK_EQUAL( r.digest(), r.digest() );

   // Changing any CPU value changes the digest.
   auto orig = r.digest();
   r.cpu_usage_us[0] = fc::unsigned_int(101);
   BOOST_CHECK_NE( r.digest(), orig );
   BOOST_CHECK_EQUAL( r.digest(), expected() );

   // Appending a CPU value changes the digest.
   auto after_mod = r.digest();
   r.cpu_usage_us.push_back( fc::unsigned_int(50) );
   BOOST_CHECK_NE( r.digest(), after_mod );
   BOOST_CHECK_EQUAL( r.digest(), expected() );

   // Empty cpu_usage_us is also valid and stable.
   r.cpu_usage_us.clear();
   BOOST_CHECK_EQUAL( r.digest(), expected() );
}

BOOST_AUTO_TEST_CASE( explicit_cpu_usage_uint32_overflow_test )
{
   // A malicious/buggy block with explicit per-action cpu_usage_us values whose
   // sum exceeds uint32_t must be rejected. Without the overflow guard, the sum
   // would silently narrow when assigned to transaction_trace::total_cpu_usage_us
   // (fc::unsigned_int = uint32_t), potentially defeating the subsequent
   // validate_trx_billed_cpu check and under-billing the accounts.

   tester chain( setup_policy::full );
   account_name acc = "acc"_n;
   chain.create_accounts( {acc} );
   chain.produce_block();

   // Build a 2-action trx. nonce + nonce so that total_actions() == 2 and
   // signatures are trivially satisfied at the system-account level.
   signed_transaction trx;
   trx.actions.emplace_back(
      vector<permission_level>{{config::system_account_name, config::active_name}},
      config::system_account_name, "nonce"_n, fc::raw::pack(std::string("a")) );
   trx.actions.emplace_back(
      vector<permission_level>{{config::system_account_name, config::active_name}},
      config::system_account_name, "nonce"_n, fc::raw::pack(std::string("b")) );
   chain.set_transaction_headers( trx, 10 );
   trx.sign( tester::get_private_key( config::system_account_name, "active" ), chain.control->get_chain_id() );

   auto ptrx = std::make_shared<packed_transaction>(trx);
   auto fut = transaction_metadata::start_recover_keys( ptrx, chain.control->get_thread_pool(),
                                                       chain.control->get_chain_id(), fc::microseconds::maximum(),
                                                       transaction_metadata::trx_type::input );
   auto mtrx = fut.get();

   // Two values each just over 2^31 so their sum exceeds uint32_t max.
   cpu_usage_t overflow_cpu{ fc::unsigned_int(0x80000000u), fc::unsigned_int(0x80000001u) };

   BOOST_CHECK_EXCEPTION(
      chain.control->test_push_transaction( mtrx, fc::time_point::maximum(),
                                            fc::microseconds::maximum(), overflow_cpu,
                                            true /*explicit_billed_cpu_time*/ ),
      transaction_exception,
      fc_exception_message_contains("overflows uint32") );
}

// A non-transient trx that is rejected during apply (here, by failing the auth
// check after net_usage was already populated by init_for_input_trx) must NOT
// contribute its net/cpu/elapsed to the producer's _block_report.  The block
// itself contains zero such trxs; receivers replaying it see net=0, and the
// producer's log_applied / produced_block_metrics must agree.
BOOST_AUTO_TEST_CASE( failed_trx_excluded_from_block_report )
{
   // log_applied skips the metrics callback when the block timestamp is more than
   // 5 minutes from wall-clock now (sync-mode throttle), so build a chain whose
   // genesis is current time and the produced blocks land within the window.
   fc::temp_directory tempdir;
   auto def_conf = base_tester::default_config(tempdir);
   auto genesis = def_conf.second;
   genesis.initial_timestamp = fc::time_point::now() - fc::seconds(1);
   savanna_tester chain( def_conf.first, genesis );
   chain.execute_setup_policy( setup_policy::full );
   chain.create_account( "alice"_n );
   chain.produce_block(); // commit create_account before installing the callback

   std::optional<produced_block_metrics> captured;
   chain.control->register_update_produced_block_metrics(
      [&]( produced_block_metrics m ) { captured = m; } );

   // Baseline: produce a block with no user trxs (just onblock).
   chain.produce_block();
   BOOST_REQUIRE( captured );
   const auto baseline = *captured;
   BOOST_TEST( baseline.trxs_produced_total == 0u );
   BOOST_TEST( baseline.net_usage_bytes == 0u ); // onblock is implicit; no wire bytes
   captured.reset();

   // Action authorized by alice@active, but signed with sysio's key -- the
   // auth check throws unsatisfied_authorization AFTER init_for_input_trx
   // has populated trace->net_usage from the action's billable size.
   signed_transaction stx;
   stx.actions.emplace_back(
      vector<permission_level>{{"alice"_n, config::active_name}},
      config::system_account_name, "nonce"_n, fc::raw::pack(std::string("x")) );
   chain.set_transaction_headers( stx, 10 );
   stx.sign( chain.get_private_key( config::system_account_name, "active" ),
             chain.control->get_chain_id() );

   auto trace = chain.push_transaction( stx, fc::time_point::maximum(),
                                        base_tester::DEFAULT_BILLED_CPU_TIME_US,
                                        true /*no_throw*/ );
   BOOST_REQUIRE( trace->except );
   BOOST_REQUIRE_EQUAL( trace->except->code(), unsatisfied_authorization::code_value );
   BOOST_REQUIRE_GT( trace->net_usage, 0u ); // populated before the throw

   // Failed-trx block: same shape as baseline (just onblock makes it into the block).
   chain.produce_block();
   BOOST_REQUIRE( captured );

   // Block content matches baseline: zero user trxs.
   BOOST_TEST( captured->trxs_produced_total == 0u );
   // Net is the cleanest signal. onblock contributes zero, so any non-zero net_usage_bytes would mean the rejected
   // trx leaked its net into the report. Pre-fix: == trace->net_usage (>0).
   BOOST_TEST( captured->net_usage_bytes == 0u );
   // Cpu must match the onblock-only baseline. Pre-fix it would be baseline + trace->total_cpu_usage_us.
   // net/cpu/elapsed all aggregate at the same controller site under one condition, so they leak together or
   // not at all. net + cpu are sufficient signal. A wall-clock assertion on total_elapsed_time would only
   // add CI jitter noise without strengthening the test.
   BOOST_TEST( captured->cpu_usage.count() == baseline.cpu_usage.count() );
}

// The produced and incoming block reports carry the block's net usage in bytes, the net billed to its transaction, and
// its cpu usage in microseconds, onblock's included.
BOOST_AUTO_TEST_CASE( block_metrics_report_net_bytes ) try {
   // log_applied reports only blocks within 5 minutes of wall-clock now, so start the chain at the current time.
   fc::temp_directory producer_dir;
   fc::temp_directory receiver_dir;
   auto [producer_cfg, genesis] = base_tester::default_config( producer_dir );
   genesis.initial_timestamp = fc::time_point::now() - fc::seconds(1);
   savanna_tester producer( producer_cfg, genesis );
   savanna_tester receiver( base_tester::default_config( receiver_dir ).first, genesis );
   producer.execute_setup_policy( setup_policy::full );
   for( uint32_t n = receiver.head().block_num() + 1; n <= producer.head().block_num(); ++n )
      receiver.push_block( producer.control->fetch_block_by_number( n ) );

   std::optional<produced_block_metrics> produced;
   std::optional<incoming_block_metrics> incoming;
   producer.control->register_update_produced_block_metrics( [&]( produced_block_metrics m ) { produced = m; } );
   receiver.control->register_update_incoming_block_metrics( [&]( incoming_block_metrics m ) { incoming = m; } );

   // a block of only onblock, whose cpu every block carries
   receiver.push_block( producer.produce_block() );
   BOOST_REQUIRE( produced );
   BOOST_TEST( produced->net_usage_bytes == 0u );
   const int64_t onblock_cpu_us = produced->cpu_usage.count();
   produced.reset();
   incoming.reset();

   const transaction_trace_ptr trace = producer.create_account( "alice"_n );
   BOOST_REQUIRE_GT( trace->net_usage, 0u );
   const signed_block_ptr b = producer.produce_block();
   receiver.push_block( b );

   BOOST_REQUIRE( produced );
   BOOST_TEST( produced->head_block_num == b->block_num() );
   BOOST_TEST( produced->trxs_produced_total == 1u );
   BOOST_TEST( produced->net_usage_bytes == trace->net_usage );
   BOOST_TEST( produced->cpu_usage.count() == onblock_cpu_us + trace->total_cpu_usage_us.value );

   BOOST_REQUIRE( incoming );
   BOOST_TEST( incoming->head_block_num == b->block_num() );
   BOOST_TEST( incoming->trxs_incoming_total == 1u );
   BOOST_TEST( incoming->net_usage_bytes == trace->net_usage );
   BOOST_TEST( incoming->cpu_usage.count() == produced->cpu_usage.count() );
} FC_LOG_AND_RETHROW()

// Regression test for the snapshot hardening invariant added in block_state(snapshot).
// For any non-genesis block_state, core.latest_qc_claim() must equal header.qc_claim
// (finality_core::next sets latest_qc_claim from the header's claim). A snapshot with
// the two disagreeing would break verify_basic_proper_block_invariants' assumption
// that the core is the authoritative QC-claim reference. Snapshot loading must reject.
BOOST_AUTO_TEST_CASE(snapshot_core_header_qc_claim_mismatch_rejected) try {
   savanna_tester chain;
   chain.produce_blocks(4); // past genesis

   // controller::head() returns block_handle by value; bind to a named local so its
   // embedded shared_ptr outlives live_bsp (a reference into it). Without this the
   // temporary dies at the end of the full-expression and the get_bsp() reference
   // dangles; clang and the sanitizer builds reuse the stack and read garbage.
   const auto head_handle = chain.control->head();
   const auto& live_bsp = block_handle_accessor::get_bsp(head_handle);
   BOOST_REQUIRE(!live_bsp->core.is_genesis_core());
   BOOST_REQUIRE(live_bsp->core.latest_qc_claim() == live_bsp->header.qc_claim); // sanity

   // Build a snapshot_block_state_v1 from the live one, then tamper header.qc_claim
   // to something provably different (block_num far in the past, weak). Must NOT
   // match core.latest_qc_claim(), which for a running chain reflects a recent block.
   // Re-sync block_id to the tampered header so the prior block_id == calculate_id()
   // consistency check (also added by this PR) does not fire first; we want this case
   // to exercise the qc_claim invariant specifically.
   snapshot_detail::snapshot_block_state_v1 sbs{*live_bsp};
   sbs.header.qc_claim = qc_claim_t{0, false};
   sbs.block_id        = sbs.header.calculate_id();
   BOOST_REQUIRE(sbs.core.latest_qc_claim() != sbs.header.qc_claim); // confirm setup

   BOOST_CHECK_EXCEPTION(block_state{std::move(sbs)}, snapshot_exception,
      fc_exception_message_contains("core.latest_qc_claim"));
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_CASE(binary_snapshot_rejects_invalid_header_finalizer_key) try {
   savanna_tester chain;
   chain.create_account("alice"_n);
   chain.produce_block();
   chain.set_finalizers({.finalizers = {{"alice"_n, 1}}, .threshold = 1, .local_finalizers = {}});
   chain.produce_block();

   const auto head = chain.control->head();
   snapshot_detail::snapshot_block_state_data_v1 row{*block_handle_accessor::get_bsp(head)};
   BOOST_REQUIRE(row.bs.header.new_finalizer_policy_diff);
   auto& insertions = row.bs.header.new_finalizer_policy_diff->finalizers_diff.insert_indexes;
   BOOST_REQUIRE_EQUAL(insertions.size(), 1u);

   fc::temp_directory tmp_dir;
   const auto round_trip = [&](const char* filename) {
      const auto path = tmp_dir.path() / filename;
      {
         threaded_snapshot_writer writer(path);
         writer.write_section("sysio::chain::block_state", [&](auto& section) { section.add_row(row); });
         writer.finalize();
      }
      threaded_snapshot_reader reader(path);
      reader.validate();
      snapshot_detail::snapshot_block_state_data_v1 restored;
      reader.read_section("sysio::chain::block_state", [&](auto& section) { section.read_row(restored); });
      return restored;
   };

   auto restored = round_trip("valid.bin");
   BOOST_CHECK_NO_THROW(block_state{std::move(restored.bs)});

   // Keep the stored policies intact and the block ID consistent with the modified header.
   const auto reject_key = [&](const fc::crypto::bls::public_key_data& key, const char* error) {
      insertions.front().second.public_key.data = key;
      row.bs.block_id = row.bs.header.calculate_id();
      auto invalid = round_trip("invalid.bin");
      BOOST_CHECK_EXCEPTION(block_state{std::move(invalid.bs)}, snapshot_exception,
                            fc_exception_message_contains(error));
   };
   fc::crypto::bls::public_key_data not_on_curve;
   not_on_curve.fill(0x42);
   reject_key(not_on_curve, "not a canonical point on the curve");

   // (0, 2) is on the curve but outside the required subgroup.
   fc::crypto::bls::public_key_data small_order{};
   small_order[small_order.size() / 2] = 2;
   reject_key(small_order, "not in the r-order subgroup");
   reject_key({}, "public_key must not be the identity point");
} FC_LOG_AND_RETHROW()

// Genesis state is reconstructed from genesis_state via initialize_blockchain_state;
// the snapshot-load path is reserved for resuming from a running chain head and must
// reject block_num() == 1. This also closes a class of bypass attacks against the
// qc_claim consistency check (see snapshot_synthetic_genesis_core_rejected below).
BOOST_AUTO_TEST_CASE(snapshot_of_genesis_rejected) try {
   genesis_state gs;
   auto genesis_bsp = block_state::create_genesis_block(gs);
   BOOST_REQUIRE_EQUAL(genesis_bsp->block_num(), 1u);

   snapshot_detail::snapshot_block_state_v1 sbs{*genesis_bsp};
   BOOST_CHECK_EXCEPTION(block_state{std::move(sbs)}, snapshot_exception,
      fc_exception_message_contains("snapshots of the genesis block are not supported"));
} FC_LOG_AND_RETHROW()

// A tampered non-genesis snapshot can install a synthetic "genesis-shaped" core
// (refs={}, single src==tgt link) on the head block to make the core look like the
// chain's IF genesis. validate_snapshot still passes (invariant 3 only requires a
// single src==tgt link), and the malformed core would be silently accepted if the
// qc_claim check is exempted on refs.empty(). The block_num() != 1 guard above
// ensures the exemption only ever applied to the literal genesis block.
BOOST_AUTO_TEST_CASE(snapshot_synthetic_genesis_core_rejected) try {
   savanna_tester chain;
   chain.produce_blocks(4);
   const auto head_handle = chain.control->head();
   const auto& live_bsp = block_handle_accessor::get_bsp(head_handle);
   BOOST_REQUIRE(!live_bsp->core.is_genesis_core());
   BOOST_REQUIRE_GT(live_bsp->block_num(), 1u);

   snapshot_detail::snapshot_block_state_v1 sbs{*live_bsp};

   // Replace core with a synthetic genesis-shape for this block_num. Satisfies
   // validate_snapshot's invariant 3 (single link, src==tgt) but its latest_qc_claim
   // becomes {block_num, false}, which can never match the real header.qc_claim.
   const auto bn = live_bsp->block_num();
   sbs.core = finality_core{
      .links = { qc_link{ .source_block_num = bn, .target_block_num = bn, .is_link_strong = false } },
      .refs  = {},
      .genesis_timestamp = live_bsp->core.last_final_block_timestamp()
   };

   BOOST_CHECK_EXCEPTION(block_state{std::move(sbs)}, snapshot_exception,
      fc_exception_message_contains("core.latest_qc_claim"));
} FC_LOG_AND_RETHROW()

// The snapshot constructor used to copy sbs.block_id verbatim into the new state.
// fork_db indexing and id() consumers then trust that stored id as authoritative.
// Tampering only the upper hash bytes (preserving the low-32 block_num portion) keeps
// block_num() consistent so the genesis guard does not fire; the dedicated block_id ==
// header.calculate_id() check is what must reject this.
BOOST_AUTO_TEST_CASE(snapshot_block_id_header_mismatch_rejected) try {
   savanna_tester chain;
   chain.produce_blocks(4);
   const auto head_handle = chain.control->head();
   const auto& live_bsp = block_handle_accessor::get_bsp(head_handle);

   snapshot_detail::snapshot_block_state_v1 sbs{*live_bsp};
   // Corrupt block_id without touching header. _hash[2] is in the digest portion;
   // _hash[0]'s low 32 bits hold block_num and are deliberately left alone here.
   sbs.block_id._hash[2] ^= 0xdeadbeefdeadbeefULL;

   BOOST_CHECK_EXCEPTION(block_state{std::move(sbs)}, snapshot_exception,
      fc_exception_message_contains("does not match header.calculate_id"));
} FC_LOG_AND_RETHROW()

// A tampered snapshot can carry a null activated_protocol_features. The snapshot
// block_state ctor reaches it transitively via compute_finality_digest -> compute_base_digest,
// which asserts then dereferences the pointer. The ctor must reject with snapshot_exception
// before the digest path runs.
BOOST_AUTO_TEST_CASE(snapshot_null_activated_protocol_features_rejected) try {
   savanna_tester chain;
   chain.produce_blocks(4);

   const auto head_handle = chain.control->head();
   const auto& live_bsp = block_handle_accessor::get_bsp(head_handle);

   snapshot_detail::snapshot_block_state_v1 sbs{*live_bsp};
   sbs.activated_protocol_features.reset(); // null out before construction

   BOOST_CHECK_EXCEPTION(block_state{std::move(sbs)}, snapshot_exception,
      fc_exception_message_contains("activated_protocol_features"));
} FC_LOG_AND_RETHROW()

// A tampered snapshot can carry an empty / malformed finality_core. Without validating
// the core first, compute_finality_digest's call to core.latest_qc_claim() would assert
// on the empty links vector. The ctor must reject with snapshot_exception instead.
BOOST_AUTO_TEST_CASE(snapshot_empty_core_rejected) try {
   savanna_tester chain;
   chain.produce_blocks(4);

   const auto head_handle = chain.control->head();
   const auto& live_bsp = block_handle_accessor::get_bsp(head_handle);

   snapshot_detail::snapshot_block_state_v1 sbs{*live_bsp};
   sbs.core = finality_core{}; // default-initialized: links and refs both empty

   BOOST_CHECK_EXCEPTION(block_state{std::move(sbs)}, snapshot_exception,
      fc_exception_message_contains("links must not be empty"));
} FC_LOG_AND_RETHROW()

// A snapshot is never taken at genesis, so every snapshot block_state must carry a
// valid_t (finality-tree) structure. A tampered snapshot that nulls it out must be
// rejected at construction: get_validation_mroot() would otherwise return an empty
// digest (after a debug-only assert) and the corruption would surface only later as
// a finality_mroot mismatch in apply_block.
BOOST_AUTO_TEST_CASE(snapshot_null_valid_rejected) try {
   savanna_tester chain;
   chain.produce_blocks(4);

   const auto head_handle = chain.control->head();
   const auto& live_bsp = block_handle_accessor::get_bsp(head_handle);
   BOOST_REQUIRE(!live_bsp->core.is_genesis_core());

   snapshot_detail::snapshot_block_state_v1 sbs{*live_bsp};
   BOOST_REQUIRE(sbs.valid); // a validated head block carries a valid_t structure
   sbs.valid.reset();        // tamper: null it out before construction

   BOOST_CHECK_EXCEPTION(block_state{std::move(sbs)}, snapshot_exception,
      fc_exception_message_contains("valid_t finality structure"));
} FC_LOG_AND_RETHROW()

// A tampered snapshot can pair a block-N header/id with a structurally valid finality_core
// whose current_block_num() is some other M. validate_snapshot only enforces the core's
// internal invariants, and the valid_t size check uses core.current_block_num() (not
// block_num()), so a matching-sized validation_mroots vector silently agrees with the
// tampered core. block_state(snapshot) must reject the block_num disagreement explicitly.
BOOST_AUTO_TEST_CASE(snapshot_core_block_num_mismatch_rejected) try {
   savanna_tester chain;
   chain.produce_blocks(4);

   const auto head_handle = chain.control->head();
   const auto& live_bsp = block_handle_accessor::get_bsp(head_handle);
   BOOST_REQUIRE(!live_bsp->core.is_genesis_core());
   BOOST_REQUIRE_GT(live_bsp->block_num(), 1u);

   snapshot_detail::snapshot_block_state_v1 sbs{*live_bsp};
   const auto wrong_bn = live_bsp->block_num() + 100;

   // Replace core with a synthetic single-link core whose current_block_num is wrong_bn,
   // not the header's block_num. The single src==tgt link satisfies validate_snapshot's
   // invariant 3 (refs.empty() with one self-link), so the failure must come from the
   // explicit core/header block_num check rather than core.validate_snapshot().
   sbs.core = finality_core{
      .links = { qc_link{ .source_block_num = wrong_bn, .target_block_num = wrong_bn, .is_link_strong = false } },
      .refs  = {},
      .genesis_timestamp = live_bsp->core.last_final_block_timestamp()
   };

   BOOST_CHECK_EXCEPTION(block_state{std::move(sbs)}, snapshot_exception,
      fc_exception_message_contains("core.current_block_num"));
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
