#pragma once
#include <fc/crypto/bigint.hpp>
#include <fc/crypto/common.hpp>
#include <fc/crypto/sha256.hpp>
#include <fc/crypto/sha512.hpp>
#include <fc/crypto/openssl.hpp>
#include <fc/exception/exception.hpp>
#include <fc/fwd.hpp>
#include <fc/io/raw_fwd.hpp>

namespace fc {

  namespace crypto { namespace r1 {
    namespace detail
    {
      class public_key_impl;
      class private_key_impl;
    }

    typedef std::array<char,33>          public_key_data;
    typedef std::array<uint64_t, 4>      private_key_secret;
    typedef std::array<char,65>          public_key_point_data; ///< the full non-compressed version of the ECC point
    typedef std::array<char,72>          signature;
    typedef std::array<unsigned char,65> compact_signature;

    /**
     * ECDSA key recovery (SEC1 4.1.6) into @p eckey, for R1 and WebAuthn signatures.
     * @return 1 when a key is recovered, 0 or less when none is
     * @throws fc::exception when r or s of @p ecsig is outside [1, n-1]
     */
    int ECDSA_SIG_recover_key_GFp(EC_KEY *eckey, ECDSA_SIG *ecsig, const unsigned char *msg, int msglen, int recid, int check);

    /**
     *  @class public_key
     *  @brief contains only the public point of an elliptic curve key.
     */
    class public_key
    {
        public:
           public_key();
           public_key(const public_key& k);
           public_key(public_key&& k) noexcept;
           ~public_key();

           public_key_data serialize()const;

           public_key( const public_key_data& v );
           public_key( const public_key_point_data& v );

           /// Recovers the key that signed @p digest, from either s of a signature.
           /// @throws fc::exception when no key is recovered, or r or s is outside [1, n-1]
           static public_key recover( const compact_signature& c, const fc::sha256& digest );

           bool valid()const;

           public_key& operator=( public_key&& pk ) noexcept;
           public_key& operator=( const public_key& pk );

           inline friend bool operator==( const public_key& a, const public_key& b )
           {
            return a.serialize() == b.serialize();
           }
           inline friend bool operator!=( const public_key& a, const public_key& b )
           {
            return a.serialize() != b.serialize();
           }

        private:
          friend class private_key;
          friend compact_signature signature_from_ecdsa(const EC_KEY* key, const public_key_data& pub_data, fc::ecdsa_sig& sig, const fc::sha256& d);
          fc::fwd<detail::public_key_impl,8> my;
    };

    /**
     *  @class private_key
     *  @brief an elliptic curve private key.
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

           private_key_secret get_secret()const; // get the private key secret

           compact_signature sign_sha256( const fc::sha256& digest )const;
           bool              verify( const fc::sha256& digest, const signature& sig );

           public_key get_public_key()const;

           inline friend bool operator==( const private_key& a, const private_key& b )
           {
            return a.get_secret() == b.get_secret();
           }
           inline friend std::strong_ordering operator<=>( const private_key& a, const private_key& b ) {
              return a.get_secret() <=> b.get_secret();
           }

        private:
           fc::fwd<detail::private_key_impl,8> my;
    };

     /**
       * Shims
       */
     struct public_key_shim : public crypto::shim<public_key_data> {
        using crypto::shim<public_key_data>::shim;

        /// Whether the stored bytes decode to a point on the curve.
        ///
        /// Never throws: the r1::public_key constructor raises when o2i_ECPublicKey rejects the
        /// point, and every caller of this uses it as a predicate. Note the asymmetry with the K1
        /// shim of the same name, whose underlying constructor only copies -- there valid() is an
        /// all-zero test and says nothing about the point.
        bool valid()const {
           try {
              return public_key(_data).valid();
           } catch (const fc::exception&) {
              return false;
           }
        }
     };

     struct signature_shim : public crypto::shim<compact_signature> {
        static constexpr bool is_recoverable = true;
        using public_key_type = public_key_shim;
        using crypto::shim<compact_signature>::shim;

        public_key_type recover(const sha256& digest) const {
           return public_key_type(public_key::recover(_data, digest).serialize());
        }
     };

     struct private_key_shim : public crypto::shim<private_key_secret> {
        using crypto::shim<private_key_secret>::shim;
        using signature_type = signature_shim;
        using public_key_type = public_key_shim;

        signature_type sign_sha256( const sha256& digest ) const
        {
           return signature_type(private_key::regenerate(_data).sign_sha256(digest));
        }

        public_key_type get_public_key() const
        {
           return public_key_type(private_key::regenerate(_data).get_public_key().serialize());
        }

        static private_key_shim generate()
        {
           return private_key_shim(private_key::generate().get_secret());
        }
     };

     //key here is just an optimization for getting the curve's parameters from an already constructed curve
     compact_signature signature_from_ecdsa(const EC_KEY* key, const public_key_data& pub, fc::ecdsa_sig& sig, const fc::sha256& d);

  } // namespace r1
  } // namespace crypto

} // namespace fc
#include <fc/reflect/reflect.hpp>

FC_REFLECT_TYPENAME( fc::crypto::r1::private_key )
FC_REFLECT_TYPENAME( fc::crypto::r1::public_key )
FC_REFLECT_DERIVED( fc::crypto::r1::public_key_shim, (fc::crypto::shim<fc::crypto::r1::public_key_data>), BOOST_PP_SEQ_NIL )
FC_REFLECT_DERIVED( fc::crypto::r1::signature_shim, (fc::crypto::shim<fc::crypto::r1::compact_signature>), BOOST_PP_SEQ_NIL )
FC_REFLECT_DERIVED( fc::crypto::r1::private_key_shim, (fc::crypto::shim<fc::crypto::r1::private_key_secret>), BOOST_PP_SEQ_NIL )
