#pragma once

#include <sysio/chain/types.hpp>
#include <sysio/chain/config.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/finalizer_authority.hpp>
#include <fc/container/ordered_diff.hpp>
#include <boost/container/flat_set.hpp>

namespace sysio::chain {

   using finalizers_differ = fc::ordered_diff<finalizer_authority, uint16_t, std::vector, config::max_finalizers>;
   // Verify finalizers_differ::size_type can represent all index values in the
   // diff between two policies that could each hold up to max_finalizers entries.
   static_assert(std::numeric_limits<finalizers_differ::size_type>::max() >= config::max_finalizers - 1);

   /// The diff of a block header. Its keys are unchecked until finalizer_policy::apply_diff(), so that unpacking a header
   /// does not check them.
   using finalizers_diff_t = fc::ordered_diff<finalizer_authority_with_unchecked_key, uint16_t, std::vector,
                                              config::max_finalizers>::diff_result;

   struct finalizer_policy_diff {
      uint32_t                         generation = 0; ///< sequentially incrementing version number
      uint64_t                         threshold = 0;  ///< vote weight threshold to finalize blocks
      finalizers_diff_t                finalizers_diff;
   };

   struct finalizer_policy {
      uint32_t                         generation = 0; ///< sequentially incrementing version number
      uint64_t                         threshold = 0;  ///< vote weight threshold to finalize blocks
      std::vector<finalizer_authority> finalizers;     ///< Instant Finality voter set

      finalizer_policy_diff create_diff(const finalizer_policy& target) const {
         finalizers_differ::diff_result diff = finalizers_differ::diff(finalizers, target.finalizers);
         finalizer_policy_diff result{.generation = target.generation,
                                      .threshold = target.threshold,
                                      .finalizers_diff = {.remove_indexes = std::move(diff.remove_indexes)}};
         result.finalizers_diff.insert_indexes.reserve(diff.insert_indexes.size());
         for (const auto& [index, finalizer] : diff.insert_indexes)
            result.finalizers_diff.insert_indexes.emplace_back(index, finalizer);
         return result;
      }

      /// @throws fc::exception if an inserted key is not a valid BLS public key, or an index is out of order or range
      [[nodiscard]] finalizer_policy apply_diff(const finalizer_policy_diff& diff) const {
         finalizers_differ::diff_result checked{.remove_indexes = diff.finalizers_diff.remove_indexes};
         checked.insert_indexes.reserve(diff.finalizers_diff.insert_indexes.size());
         for (const auto& [index, finalizer] : diff.finalizers_diff.insert_indexes)
            checked.insert_indexes.emplace_back(index, finalizer.check_key());

         finalizer_policy result;
         result.generation = diff.generation;
         result.threshold = diff.threshold;
         std::vector<finalizer_authority> copy = finalizers;
         result.finalizers = finalizers_differ::apply_diff(std::move(copy), std::move(checked));
         return result;
      }

      // Validates structural well-formedness of the policy. Single source of truth
      // reused by the set_finalizers host function and snapshot loading; each caller
      // wraps the thrown invalid_finalizer_policy_exception with its own context.
      // Throws invalid_finalizer_policy_exception on violation.
      void validate() const {
         SYS_ASSERT(!finalizers.empty(), invalid_finalizer_policy_exception,
                    "finalizer_policy generation {}: finalizers must not be empty", generation);
         SYS_ASSERT(finalizers.size() <= config::max_finalizers, invalid_finalizer_policy_exception,
                    "finalizer_policy generation {}: finalizer count ({}) exceeds max ({})",
                    generation, finalizers.size(), config::max_finalizers);
         boost::container::flat_set<fc::crypto::bls::public_key> unique_keys;
         unique_keys.reserve(finalizers.size());
         uint64_t sum = 0;
         for (const auto& f : finalizers) {
            SYS_ASSERT(f.description.size() <= config::max_finalizer_description_size, invalid_finalizer_policy_exception,
                       "finalizer_policy generation {}: description size ({}) exceeds max ({})",
                       generation, f.description.size(), config::max_finalizer_description_size);
            SYS_ASSERT(f.weight > 0, invalid_finalizer_policy_exception,
                       "finalizer_policy generation {}: finalizer weight must be positive", generation);
            // The all-zero encoding is the BLS identity (point at infinity); the g1
            // deserialization accepts it without a curve check and signature
            // verification degenerates for it, so it must never be a finalizer key.
            SYS_ASSERT(f.public_key.valid(), invalid_finalizer_policy_exception,
                       "finalizer_policy generation {}: public_key must not be the identity point", generation);
            SYS_ASSERT(sum <= std::numeric_limits<uint64_t>::max() - f.weight, invalid_finalizer_policy_exception,
                       "finalizer_policy generation {}: sum of weights overflows uint64_t", generation);
            sum += f.weight;
            SYS_ASSERT(unique_keys.insert(f.public_key).second, invalid_finalizer_policy_exception,
                       "finalizer_policy generation {}: duplicate public_key", generation);
         }
         // BFT safety bound: threshold strictly greater than half the sum of weights.
         // Expressed as threshold > sum/2 (rather than 2*threshold > sum) to avoid overflow.
         SYS_ASSERT(threshold > sum / 2 && threshold <= sum, invalid_finalizer_policy_exception,
                    "finalizer_policy generation {}: threshold ({}) must be > sum/2 ({}) and <= sum ({})",
                    generation, threshold, sum / 2, sum);
      }

      // max accumulated weak weight before becoming weak_final
      uint64_t max_weak_sum_before_weak_final() const {
         uint64_t sum = std::accumulate( finalizers.begin(), finalizers.end(), uint64_t{0},
            [](uint64_t acc, const finalizer_authority& f) {
               return acc + f.weight;
            }
         );

         return (sum - threshold);
      }

      auto operator<=>(const finalizer_policy&) const = default;
   };

   // This is used by SHiP and Deepmind which require public keys in string format.
   struct finalizer_policy_with_string_key {
      uint32_t                                         generation = 0;
      uint64_t                                         threshold = 0;
      std::vector<finalizer_authority_with_string_key> finalizers;

      finalizer_policy_with_string_key() = default;
      explicit finalizer_policy_with_string_key(const finalizer_policy& input)
         : generation(input.generation)
         , threshold(input.threshold)
      {
         finalizers.resize(input.finalizers.size());
         std::transform(
            input.finalizers.begin(),
            input.finalizers.end(),
            finalizers.begin(),
            [](const finalizer_authority& fin_authority) {
               return finalizer_authority_with_string_key(fin_authority); });
      }
   };

   using finalizer_policy_ptr = std::shared_ptr<finalizer_policy>;
   using finalizer_policy_diff_ptr = std::shared_ptr<finalizer_policy_diff>;

} /// sysio::chain

FC_REFLECT( sysio::chain::finalizer_policy, (generation)(threshold)(finalizers) )
FC_REFLECT( sysio::chain::finalizers_diff_t, (remove_indexes)(insert_indexes) )
FC_REFLECT( sysio::chain::finalizer_policy_diff, (generation)(threshold)(finalizers_diff) )
FC_REFLECT( sysio::chain::finalizer_policy_with_string_key, (generation)(threshold)(finalizers) )
