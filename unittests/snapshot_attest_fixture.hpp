#pragma once

#include <sysio/chain/name.hpp>
#include <sysio/chain/snapshot.hpp>
#include <sysio.system/snapshot_attest_constants.hpp>

#include <sysio_system_tester.hpp>

#include <boost/test/unit_test.hpp>

#include <cstring>
#include <vector>

namespace snapshot_attest_test_support {

using namespace sysio;
using namespace sysio::chain;
using namespace sysio::testing;
using mvo = fc::mutable_variant_object;
namespace snapshot_attestation = sysiosystem::snapshot_attestation;

/// Producer voting as the snapshot provider in the shared snapshot-attestation tests.
inline constexpr auto producer_account = "producer1"_n;

/// One-provider fixed K used by tests that finalize with one vote.
inline constexpr uint32_t single_provider_minimum = 1;

/// Small configured cadence used by native tests that need real scheduled heights.
inline constexpr uint32_t test_block_spacing = 250;

/// Distance from a scheduled height to the immediately preceding block.
inline constexpr uint32_t preceding_block_offset = 1;

/** Convert a BLAKE3 snapshot root to the checksum representation stored by the contract. */
inline fc::sha256 to_contract_snapshot_hash(const fc::crypto::blake3& snapshot_root) {
   static_assert(fc::sha256::byte_size == fc::crypto::blake3::byte_size);
   fc::sha256 contract_hash;
   std::memcpy(contract_hash.data(), snapshot_root.data(), contract_hash.data_size());
   return contract_hash;
}

/**
 * Real-contract fixture for scheduled snapshot-attestation and bootstrap tests.
 *
 * The fixture deploys the current token and system contracts, makes one producer schedulable so it
 * can vote, and stops immediately before the first configured test-cadence height.
 */
class snapshot_attest_fixture : public sysio_system::sysio_system_tester {
public:
   /** Deploy and initialize the contracts and the voting producer used by each test. */
   snapshot_attest_fixture() {
      create_accounts({producer_account});
      produce_blocks();

      // Snapshot-provider eligibility is POSITION in the score-ordered producer index, not a rank
      // governance assigns. A producer holds a position only as an ACTIVE PRODUCER operator in
      // sysio.opreg carrying an active finalizer key. The ACTIVE operator row must exist before
      // regproducer is admitted, so install the bootstrapped fixture operator first.
      deploy_opreg_once();
      register_producer_operators({producer_account});
      regproducer(producer_account);
      push_action(config::system_account_name, "setacctram"_n,
                  mvo()("account", producer_account)("ram_bytes", int64_t(1'000'000)));
      produce_blocks();
      {
         auto [privkey, pubkey, pop, sig_provider] = sysio::testing::get_bls_key(producer_account);
         BOOST_REQUIRE_EQUAL(
            success(),
            push_action(producer_account, "regfinkey"_n,
               mvo()("finalizer_name", producer_account)
                    ("finalizer_key", pubkey.to_string())
                    ("proof_of_possession", pop.to_string())));
      }
      set_node_finalizers(std::vector<name>{producer_account});
      produce_blocks();

      BOOST_REQUIRE_LT(control->head().block_num(), test_block_spacing);
      const uint32_t block_before_first_snapshot = test_block_spacing - preceding_block_offset;
      if (control->head().block_num() < block_before_first_snapshot) {
         produce_blocks(block_before_first_snapshot - control->head().block_num(), true);
      }
   }

   /** Submit one producer's snapshot-hash vote. */
   void vote_snapshot(const account_name& producer, const block_id_type& block_id,
                      const fc::sha256& snapshot_hash) {
      const auto result = push_action(
         producer, action_name{snapshot_attestation::action_votesnaphash},
         mvo()(snapshot_attestation::field::producer, producer)
            (snapshot_attestation::field::block_id, block_id)
            (snapshot_attestation::field::snapshot_hash, snapshot_hash));
      BOOST_REQUIRE_EQUAL(success(), result);
   }

   /** Submit one producer's snapshot-hash vote and return its return value, decoded with the system ABI. */
   fc::variant vote_snapshot_return_value(const account_name& producer, const block_id_type& block_id,
                                          const fc::sha256& snapshot_hash) {
      const action_name vote_action{snapshot_attestation::action_votesnaphash};
      const auto trace = base_tester::push_action(
         config::system_account_name, vote_action, producer,
         mvo()(snapshot_attestation::field::producer, producer)
            (snapshot_attestation::field::block_id, block_id)
            (snapshot_attestation::field::snapshot_hash, snapshot_hash));
      BOOST_REQUIRE(trace && !trace->except && !trace->action_traces.empty());
      return abi_ser.binary_to_variant(abi_ser.get_action_result_type(vote_action),
                                       trace->action_traces.front().return_value,
                                       abi_serializer::create_yield_function(abi_serializer_max_time));
   }

   /** Configure quorum and cadence, using the small test cadence by default. */
   void set_snap_config(uint32_t min_providers, uint32_t block_spacing = test_block_spacing) {
      const auto result = push_action(
         config::system_account_name, action_name{snapshot_attestation::action_setsnapcfg},
         mvo()(snapshot_attestation::field::min_providers, min_providers)
            (snapshot_attestation::field::block_spacing, block_spacing));
      BOOST_REQUIRE_EQUAL(success(), result);
   }

   /** Read and ABI-decode one final snapshot record, returning whether it exists. */
   bool read_snap_record(const base_tester& tester, uint32_t block_num,
                         fc::sha256& on_chain_hash) {
      const vector<char> data = tester.get_row_by_id(
         config::system_account_name, config::system_account_name,
         name{snapshot_attestation::table_snaprecords},
         static_cast<uint64_t>(block_num));
      if (data.empty()) {
         return false;
      }

      const auto row = abi_ser.binary_to_variant(
         snapshot_attestation::type_snap_record, data,
         abi_serializer::create_yield_function(abi_serializer_max_time));
      const auto hash_bytes = row[snapshot_attestation::field::snapshot_hash].as<bytes>();
      if (hash_bytes.size() != on_chain_hash.data_size()) {
         return false;
      }
      std::memcpy(on_chain_hash.data(), hash_bytes.data(), hash_bytes.size());
      return true;
   }

   /** Validate producer/validator parity once, then close safely for block-log replay. */
   void validate_and_close() {
      BOOST_REQUIRE(validate());
      skip_validate = true;
      close();
   }
};

} // namespace snapshot_attest_test_support
