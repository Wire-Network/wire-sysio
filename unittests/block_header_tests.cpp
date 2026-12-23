#include <sysio/chain/block_header.hpp>
#include <sysio/testing/tester.hpp>
#include <sysio/testing/bls_utils.hpp>
#include <fc/io/json.hpp>
#include <boost/test/unit_test.hpp>
#include <fmt/format.h>

using namespace sysio::chain;
using fc::crypto::bls::public_key_data;
using sysio::testing::fc_exception_message_contains;

namespace {

/// A finalizer with the key bytes `key`.
finalizer_authority_with_unchecked_key finalizer_with_key(const public_key_data& key) {
   finalizer_authority_with_unchecked_key finalizer;
   finalizer.description     = "finalizer";
   finalizer.weight          = 1;
   finalizer.public_key.data = key;
   return finalizer;
}

/// Unpacks a header from the bytes `header` packs to, or from the first `size` of them.
block_header repack(const block_header& header, std::optional<size_t> size = {}) {
   std::vector<char> packed = fc::raw::pack(header);
   packed.resize(size.value_or(packed.size()));
   return fc::raw::unpack<block_header>(packed);
}

/// The error for a vector of one more than `max` elements.
fc_exception_message_contains too_long(uint32_t max) {
   return fc_exception_message_contains(fmt::format("sequence size {} exceeds the maximum {}", max + 1, max));
}

} // anonymous namespace

BOOST_AUTO_TEST_SUITE(block_header_tests)

// test for block header default values
BOOST_AUTO_TEST_CASE(block_header_default_values_test)
{
   block_header header;
   BOOST_REQUIRE_EQUAL( header.qc_claim.block_num, 0u );
   BOOST_REQUIRE_EQUAL( header.qc_claim.is_strong_qc, false );
   BOOST_REQUIRE( !header.new_finalizer_policy_diff );
   BOOST_REQUIRE( !header.new_proposer_policy_diff );
   BOOST_REQUIRE( header.finality_mroot == digest_type{} );
}

// test for block header with qc_claim values
BOOST_AUTO_TEST_CASE(block_header_qc_claim_test)
{
   block_header       header;
   constexpr uint32_t last_qc_block_num {10};
   constexpr bool     is_strong_qc {true};

   header.qc_claim = qc_claim_t{last_qc_block_num, is_strong_qc};

   BOOST_REQUIRE_EQUAL( header.qc_claim.block_num, last_qc_block_num );
   BOOST_REQUIRE_EQUAL( header.qc_claim.is_strong_qc, is_strong_qc );
}

// test for block header with finality fields
BOOST_AUTO_TEST_CASE(block_header_finality_fields_test)
{
   block_header       header;
   constexpr uint32_t last_qc_block_num {10};
   constexpr bool     is_strong_qc {true};

   std::vector<finalizer_authority> finalizers { {"test description", 50, fc::crypto::bls::public_key{"PUB_BLS_qVbh4IjYZpRGo8U_0spBUM-u-r_G0fMo4MzLZRsKWmm5uyeQTp74YFaMN9IDWPoVVT5rj_Tw1gvps6K9_OZ6sabkJJzug3uGfjA6qiaLbLh5Fnafwv-nVgzzzBlU2kwRrcHc8Q" }} };
   auto fin_policy = std::make_shared<finalizer_policy>();
   finalizer_policy_diff new_fin_policy_diff = fin_policy->create_diff(finalizer_policy{.generation = 1, .threshold = 100, .finalizers = finalizers});

   constexpr uint32_t block_timestamp = 200;
   proposer_policy_diff new_prop_policy_diff = proposer_policy_diff{.version = 1, .proposal_time = block_timestamp_type{block_timestamp}, .producer_auth_diff = {}};

   header.qc_claim = qc_claim_t{last_qc_block_num, is_strong_qc};
   header.new_finalizer_policy_diff = new_fin_policy_diff;
   header.new_proposer_policy_diff = new_prop_policy_diff;

   BOOST_REQUIRE_EQUAL( header.qc_claim.block_num, last_qc_block_num );
   BOOST_REQUIRE_EQUAL( header.qc_claim.is_strong_qc, is_strong_qc );

   BOOST_REQUIRE( !!header.new_finalizer_policy_diff );
   BOOST_REQUIRE_EQUAL(header.new_finalizer_policy_diff->generation, 1u);
   BOOST_REQUIRE_EQUAL(header.new_finalizer_policy_diff->threshold, 100u);
   BOOST_REQUIRE_EQUAL(header.new_finalizer_policy_diff->finalizers_diff.insert_indexes[0].second.description, "test description");
   BOOST_REQUIRE_EQUAL(header.new_finalizer_policy_diff->finalizers_diff.insert_indexes[0].second.weight, 50u);
   BOOST_REQUIRE_EQUAL(header.new_finalizer_policy_diff->finalizers_diff.insert_indexes[0].second.check_key().public_key.to_string(), "PUB_BLS_qVbh4IjYZpRGo8U_0spBUM-u-r_G0fMo4MzLZRsKWmm5uyeQTp74YFaMN9IDWPoVVT5rj_Tw1gvps6K9_OZ6sabkJJzug3uGfjA6qiaLbLh5Fnafwv-nVgzzzBlU2kwRrcHc8Q");

   BOOST_REQUIRE( !!header.new_proposer_policy_diff );
   fc::time_point t = (fc::time_point)(header.new_proposer_policy_diff->proposal_time);
   BOOST_REQUIRE_EQUAL(t.time_since_epoch().to_seconds(), config::block_timestamp_epoch/1000+(block_timestamp/(1000/config::block_interval_ms)));
}

// A header unpacks with a finalizer policy diff that removes or inserts up to max_finalizers entries. A longer one is
// rejected before its entries are decoded: the packed header here ends within them, which decoding would report instead.
BOOST_AUTO_TEST_CASE(finalizer_policy_diff_size_test)
{
   block_header       header;
   finalizers_diff_t& diff = header.new_finalizer_policy_diff.emplace().finalizers_diff;
   for (uint32_t i = 0; i < config::max_finalizers; ++i) {
      diff.remove_indexes.push_back(i);
      diff.insert_indexes.emplace_back(i, finalizer_with_key({}));
   }
   BOOST_TEST(repack(header).calculate_id() == header.calculate_id());

   block_header long_insert;
   long_insert.new_finalizer_policy_diff.emplace().finalizers_diff.insert_indexes = diff.insert_indexes;
   long_insert.new_finalizer_policy_diff->finalizers_diff.insert_indexes.push_back(diff.insert_indexes.back());
   BOOST_CHECK_EXCEPTION(repack(long_insert, fc::raw::pack_size(long_insert) / 2), fc::exception,
                         too_long(config::max_finalizers));

   block_header long_remove;
   long_remove.new_finalizer_policy_diff.emplace().finalizers_diff.remove_indexes = diff.remove_indexes;
   long_remove.new_finalizer_policy_diff->finalizers_diff.remove_indexes.push_back(config::max_finalizers);
   BOOST_CHECK_EXCEPTION(repack(long_remove, fc::raw::pack_size(long_remove) / 2), fc::exception,
                         too_long(config::max_finalizers));
}

// The longest diff between two valid policies replaces every finalizer of a full policy: it removes max_finalizers entries
// and inserts as many. It unpacks and applies.
BOOST_AUTO_TEST_CASE(finalizer_policy_diff_replaces_full_policy_test)
{
   const auto full_policy = [](uint32_t generation, uint32_t first_key) {
      finalizer_policy policy{.generation = generation, .threshold = config::max_finalizers, .finalizers = {}};
      for (uint32_t i = 0; i < config::max_finalizers; ++i)
         policy.finalizers.push_back({"finalizer", 1, std::get<1>(sysio::testing::get_bls_key(name{first_key + i}))});
      policy.validate();
      return policy;
   };
   const finalizer_policy before = full_policy(1, 1);
   const finalizer_policy after  = full_policy(2, 1 + config::max_finalizers);

   block_header header;
   header.new_finalizer_policy_diff = before.create_diff(after);
   const block_header       unpacked = repack(header);
   const finalizers_diff_t& diff     = unpacked.new_finalizer_policy_diff->finalizers_diff;
   BOOST_TEST(diff.remove_indexes.size() == config::max_finalizers);
   BOOST_TEST(diff.insert_indexes.size() == config::max_finalizers);
   BOOST_CHECK(before.apply_diff(*unpacked.new_finalizer_policy_diff) == after);
}

// A header unpacks with a proposer policy diff that removes or inserts up to max_producers entries; a longer one is
// rejected.
BOOST_AUTO_TEST_CASE(proposer_policy_diff_size_test)
{
   block_header          header;
   producer_auth_diff_t& diff = header.new_proposer_policy_diff.emplace().producer_auth_diff;
   for (uint16_t i = 0; i < config::max_producers; ++i) {
      diff.remove_indexes.push_back(i);
      diff.insert_indexes.emplace_back(i, producer_authority{name{i + 1u}, block_signing_authority_v0{1, {}}});
   }
   BOOST_TEST(repack(header).calculate_id() == header.calculate_id());

   block_header long_insert = header;
   long_insert.new_proposer_policy_diff->producer_auth_diff.insert_indexes.push_back(diff.insert_indexes.back());
   BOOST_CHECK_EXCEPTION(repack(long_insert), fc::exception, too_long(config::max_producers));

   block_header long_remove = header;
   long_remove.new_proposer_policy_diff->producer_auth_diff.remove_indexes.push_back(config::max_producers);
   BOOST_CHECK_EXCEPTION(repack(long_remove), fc::exception, too_long(config::max_producers));
}

// A finalizer policy diff keeps the bytes of its keys. Unpacking a header does not check them; applying the diff does.
BOOST_AUTO_TEST_CASE(finalizer_policy_diff_checks_keys_when_applied_test)
{
   const auto diff_with_key = [](const public_key_data& key) {
      finalizer_policy_diff diff{.generation = 1, .threshold = 1};
      diff.finalizers_diff.insert_indexes.emplace_back(0, finalizer_with_key(key));
      return diff;
   };
   const auto check_rejected = [&](const public_key_data& key, const std::string& error) {
      BOOST_TEST_CONTEXT(error) {
         block_header header;
         header.new_finalizer_policy_diff = diff_with_key(key);
         const block_header unpacked = repack(header);
         BOOST_TEST(unpacked.calculate_id() == header.calculate_id());
         BOOST_TEST_REQUIRE(!!unpacked.new_finalizer_policy_diff);
         BOOST_CHECK_EXCEPTION((void)finalizer_policy{}.apply_diff(*unpacked.new_finalizer_policy_diff), fc::exception,
                               fc_exception_message_contains(error));
      }
   };

   public_key_data not_on_curve;
   not_on_curve.fill(0x42);
   check_rejected(not_on_curve, "not a canonical point on the curve");

   // (0, 2) is on the curve and has order 3.
   public_key_data small_order{};
   small_order[small_order.size() / 2] = 2;
   check_rejected(small_order, "not in the r-order subgroup");

   const fc::crypto::bls::public_key key = std::get<1>(sysio::testing::get_bls_key("alice"_n));
   const finalizer_policy policy = finalizer_policy{}.apply_diff(diff_with_key(key.serialize()));
   BOOST_TEST_REQUIRE(policy.finalizers.size() == 1u);
   BOOST_CHECK(policy.finalizers[0].public_key == key);
   BOOST_CHECK(policy.finalizers[0].public_key.equal(key));
}

// A finalizer with an unchecked key has the packed and variant forms of a finalizer_authority.
BOOST_AUTO_TEST_CASE(finalizer_authority_with_unchecked_key_format_test)
{
   const finalizer_authority checked{"finalizer", 5, std::get<1>(sysio::testing::get_bls_key("alice"_n))};
   const finalizer_authority_with_unchecked_key unchecked{checked};

   const std::vector<char> packed = fc::raw::pack(checked);
   BOOST_CHECK(fc::raw::pack(unchecked) == packed);
   BOOST_CHECK(fc::raw::unpack<finalizer_authority_with_unchecked_key>(packed) == unchecked);
   BOOST_CHECK(unchecked.check_key() == checked);

   const fc::variant variant{unchecked};
   BOOST_TEST(fc::json::to_string(variant, fc::time_point::maximum()) ==
              fc::json::to_string(fc::variant{checked}, fc::time_point::maximum()));
   BOOST_CHECK(variant.as<finalizer_authority_with_unchecked_key>() == unchecked);

   // The packed key starts with its size.
   const std::vector<char> short_key = fc::raw::pack(std::vector<char>(unchecked.public_key.data.size() - 1));
   BOOST_CHECK_EXCEPTION(fc::raw::unpack<unchecked_bls_public_key>(short_key), fc::exception,
                         fc_exception_message_contains("invalid BLS public key size 95"));
}

BOOST_AUTO_TEST_SUITE_END()
