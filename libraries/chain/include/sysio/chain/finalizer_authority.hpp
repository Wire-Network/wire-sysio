#pragma once

#include <fc/crypto/bls_public_key.hpp>
#include <fc/io/raw.hpp>
#include <string>

namespace sysio::chain {

   struct finalizer_authority {

      std::string  description;
      uint64_t     weight = 0; // weight that this finalizer's vote has for meeting fthreshold
      fc::crypto::bls::public_key  public_key;

      auto operator<=>(const finalizer_authority&) const = default;
   };

   using finalizer_authority_ptr = std::shared_ptr<const finalizer_authority>;

   /// The bytes of a BLS public key, not checked to be a valid key: construct a bls::public_key from `data` for that.
   /// Packs and converts to variant as bls::public_key does.
   struct unchecked_bls_public_key {
      fc::crypto::bls::public_key_data data{};

      bool operator==(const unchecked_bls_public_key&) const = default;

      template <typename Stream>
      friend Stream& operator<<(Stream& ds, const unchecked_bls_public_key& key) {
         fc::raw::pack(ds, fc::unsigned_int(key.data.size()));
         fc::raw::pack(ds, key.data);
         return ds;
      }

      template <typename Stream>
      friend Stream& operator>>(Stream& ds, unchecked_bls_public_key& key) {
         fc::unsigned_int size;
         fc::raw::unpack(ds, size);
         FC_ASSERT(size.value == key.data.size(), "invalid BLS public key size {}", size.value);
         fc::raw::unpack(ds, key.data);
         return ds;
      }
   };

   /// A finalizer_authority with its key unchecked, as a block header's policy diff holds it. Packs and converts to
   /// variant as finalizer_authority does.
   struct finalizer_authority_with_unchecked_key {
      std::string              description;
      uint64_t                 weight = 0;
      unchecked_bls_public_key public_key;

      finalizer_authority_with_unchecked_key() = default;
      explicit finalizer_authority_with_unchecked_key(const finalizer_authority& input)
         : description(input.description)
         , weight(input.weight)
         , public_key{input.public_key.serialize()} {}

      /// @throws fc::exception if the key is not a valid BLS public key
      finalizer_authority check_key() const {
         return {.description = description,
                 .weight = weight,
                 .public_key = fc::crypto::bls::public_key(public_key.data)};
      }

      bool operator==(const finalizer_authority_with_unchecked_key&) const = default;
   };

   // This is used by SHiP and Deepmind which require public keys in string format.
   struct finalizer_authority_with_string_key {
      std::string  description;
      uint64_t     weight = 0;
      std::string  public_key;

      finalizer_authority_with_string_key() = default;
      explicit finalizer_authority_with_string_key(const finalizer_authority& input)
         : description(input.description)
         , weight(input.weight)
         , public_key(input.public_key.to_string()) {}
   };
} /// sysio::chain

namespace fc {
   inline void to_variant(const sysio::chain::unchecked_bls_public_key& key, variant& v) {
      v = crypto::bls::public_key::to_string(key.data);
   }
   inline void from_variant(const variant& v, sysio::chain::unchecked_bls_public_key& key) {
      key.data = crypto::bls::public_key(v.as_string()).serialize();
   }
} // namespace fc

FC_REFLECT_TYPENAME( sysio::chain::unchecked_bls_public_key )
FC_REFLECT( sysio::chain::finalizer_authority, (description)(weight)(public_key) )
FC_REFLECT( sysio::chain::finalizer_authority_with_unchecked_key, (description)(weight)(public_key) )
FC_REFLECT( sysio::chain::finalizer_authority_with_string_key, (description)(weight)(public_key) )
