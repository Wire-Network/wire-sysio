#pragma once
#include <fc/crypto/common.hpp>
#include <fc/crypto/sha256.hpp>
#include <fc/crypto/keccak256.hpp>
#include <fc/crypto/signing_text.hpp>
#include <fc/crypto/hex.hpp>
#include <fc/fwd.hpp>
#include <fc/io/raw_fwd.hpp>

#include <array>
#include <string>
#include <variant>
#include <vector>

namespace fc {

  namespace em {
    namespace detail
    {
      class public_key_impl;
      class private_key_impl;
    }

    constexpr uint8_t public_key_prefix_uncompressed = 0x04;
    constexpr uint8_t public_key_prefix_compressed = 0x02;

    using message_body_type = std::variant<std::string, fc::sha256, std::vector<uint8_t>, fc::crypto::keccak256>;

    using public_key_data = std::array<char,33>;
    using public_key_data_uncompressed = std::array<char,65>;
    using private_key_secret = std::array<uint64_t, 4>;

    using compact_signature = std::array<unsigned char,65>;

    /**
     *  @class public_key
     *  @brief ethereum public key
     */
    class public_key
    {
        public:
           public_key();
           public_key(const public_key& k);
           ~public_key();
           public_key_data serialize()const;
           public_key_data_uncompressed serialize_uncompressed()const;
           static public_key_data_uncompressed serialize_uncompressed(const public_key_data& key);

           explicit public_key( const public_key_data& v );
           explicit public_key( const public_key_data_uncompressed& v );

           static public_key recover( const compact_signature& c, const fc::sha256& digest, bool check_canonical );
           static public_key recover( const compact_signature& c, const unsigned char* digest, bool check_canonical );

           bool valid()const;

           public_key( public_key&& pk ) noexcept;
           public_key& operator=( public_key&& pk ) noexcept;
           public_key& operator=( const public_key& pk );

           friend bool operator==( const public_key& a, const public_key& b );

           /**
            * @brief
            * @param pub_key_str Public key in ethereum format 0x<128 hex chars>
            * @return public key
            */
           static public_key from_string( const std::string& pub_key_str );

           static bool is_canonical( const compact_signature& c );

        private:
          friend class private_key;
          static public_key from_key_data( const public_key_data& v );
          fc::fwd<detail::public_key_impl,33> my;
    };

    /**
     *  @class private_key
     *  @brief an ethereum private key.
     */
    class private_key
    {
        public:
           private_key();
           private_key( private_key&& pk ) noexcept;
           private_key( const private_key& pk );
           ~private_key();

           private_key& operator=( private_key&& pk ) noexcept;
           private_key& operator=( const private_key& pk );

           static private_key generate();
           static private_key regenerate( const private_key_secret& secret );

           /**
            * @brief Parse an Ethereum-native private key (the raw secret a wallet exports).
            * @param priv_key_str 32-byte secret as hex, with or without a 0x prefix.
            * @return the corresponding em private key
            */
           static private_key from_native_string( const std::string& priv_key_str );

           const private_key_secret& get_secret()const; // get the private key secret

           compact_signature sign_compact(const crypto::keccak256& digest) const;

           public_key get_public_key()const;

           inline friend bool operator==(const private_key& a, const private_key& b) {
              return a.get_secret() == b.get_secret();
           }

           inline friend bool operator<(const private_key& a, const private_key& b) {
              return a.get_secret() < b.get_secret();
           }

        private:
           fc::fwd<detail::private_key_impl,32> my;
    };

      /**
       * Shims
       */
      struct public_key_shim : public crypto::shim<public_key_data> {
         using crypto::shim<public_key_data>::shim;

         bool valid()const {
            return public_key(_data).valid();
         }

         public_key unwrapped()const { return public_key(_data); }

         public_key_data_uncompressed serialize_uncompressed()const {
            return public_key::serialize_uncompressed(_data);
         }

         std::string to_string(bool no_prefix = false) const {
            return fc::to_hex(serialize_uncompressed(), !no_prefix);
         }
      };

      struct signature_shim : public crypto::shim<compact_signature> {
         static constexpr bool is_recoverable = true;
         using public_key_type = public_key_shim;
         using crypto::shim<compact_signature>::shim;

         /// Recover the public key from the digest's `signing_text`, signed as an EIP-191 personal_sign message
         public_key_type recover(const sha256& digest, crypto::signing_purpose purpose) const;

         /// Recover public key from raw Ethereum keccak256 digest (no prefix)
         public_key_type recover_eth(const fc::crypto::keccak256& digest) const;

         std::string to_string()const {
            return to_hex(std::as_bytes(std::span(_data)), true);
         }
      };

      struct private_key_shim : public crypto::shim<private_key_secret> {
         using crypto::shim<private_key_secret>::shim;
         using signature_type = signature_shim;
         using public_key_type = public_key_shim;

         /// Sign the digest's `signing_text` as an EIP-191 message, as MetaMask's personal_sign does
         signature_type sign_sha256( const sha256& digest, crypto::signing_purpose purpose ) const;

         /// Sign raw Ethereum keccak256 digest (no prefix, for Ethereum transaction signing)
         signature_type sign_keccak256( const fc::crypto::keccak256& digest ) const
         {
            return signature_type(private_key::regenerate(_data).sign_compact(digest));
         }

         /// Sign raw bytes by hashing with keccak256 first (internal, used by ethereum_client)
         signature_type sign_raw( const uint8_t* data, size_t len ) const
         {
            auto digest = fc::crypto::keccak256::hash(std::span(data, len));
            return signature_type(private_key::regenerate(_data).sign_compact(digest));
         }

         public_key_type get_public_key( ) const
         {
           return public_key_type(private_key::regenerate(_data).get_public_key().serialize());
         }

         static private_key_shim generate()
         {
            return private_key_shim(private_key::generate().get_secret());
         }

         std::string to_string()const {
            return to_hex(std::as_bytes(std::span(_data)), true);
         }
      };

  } // namespace em
  void to_variant( const em::private_key& var,  variant& vo );
  void from_variant( const variant& var,  em::private_key& vo );
  void to_variant( const em::public_key& var,  variant& vo );
  void from_variant( const variant& var,  em::public_key& vo );

  namespace raw
  {
      template<typename Stream>
      void unpack( Stream& s, em::public_key& pk)
      {
          em::public_key_data ser{};
          fc::raw::unpack(s,ser);
          pk = em::public_key( ser );
      }

      template<typename Stream>
      void pack( Stream& s, const em::public_key& pk)
      {
          fc::raw::pack( s, pk.serialize() );
      }

      template<typename Stream>
      void unpack( Stream& s, em::private_key& pk)
      {
          fc::em::private_key_secret sec{};
          unpack( s, sec );
          pk = em::private_key::regenerate(sec);
      }

      template<typename Stream>
      void pack( Stream& s, const em::private_key& pk)
      {
          fc::raw::pack( s, pk.get_secret() );
      }

  } // namespace raw

} // namespace fc
#include <fc/reflect/reflect.hpp>

FC_REFLECT_TYPENAME( fc::em::private_key )
FC_REFLECT_TYPENAME( fc::em::public_key )
FC_REFLECT_DERIVED( fc::em::public_key_shim, (fc::crypto::shim<fc::em::public_key_data>), BOOST_PP_SEQ_NIL )
FC_REFLECT_DERIVED( fc::em::signature_shim, (fc::crypto::shim<fc::em::compact_signature>), BOOST_PP_SEQ_NIL )
FC_REFLECT_DERIVED( fc::em::private_key_shim, (fc::crypto::shim<fc::em::private_key_secret>), BOOST_PP_SEQ_NIL )
