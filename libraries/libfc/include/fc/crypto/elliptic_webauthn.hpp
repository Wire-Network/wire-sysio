#pragma once
#include <fc/crypto/common.hpp>
#include <fc/crypto/sha256.hpp>
#include <fc/crypto/elliptic_r1.hpp>
#include <fc/exception/exception.hpp>
#include <fc/fwd.hpp>
#include <fc/io/raw_fwd.hpp>

#include <magic_enum/magic_enum.hpp>

namespace fc { namespace crypto { namespace webauthn {

class signature;

class public_key {
   public:
      using public_key_data_type = std::array<char, 33>;

      /// Most bytes a relying party ID may have. A DNS name has at most 253.
      static constexpr size_t max_rpid_size = 255;

      /// Bytes of the largest packed key: the point, the user presence, the length prefix (two bytes from 128 up) and
      /// the relying party ID.
      static constexpr size_t max_packed_size = std::tuple_size_v<public_key_data_type> + 1 + 2 + max_rpid_size;

      //Used for base58 de/serialization
      using data_type = public_key;
      public_key serialize() const { return *this; }

      enum class user_presence_t : uint8_t {
         USER_PRESENCE_NONE,
         USER_PRESENCE_PRESENT,
         USER_PRESENCE_VERIFIED
      };

      bool valid() const { return rpid.size(); }

      public_key() = default;
      public_key(const public_key&) = default;
      public_key(public_key&&) noexcept = default;
      public_key(const public_key_data_type& p, const user_presence_t& t, const std::string& s) :
         public_key_data(p), user_verification_type(t), rpid(s) {
            post_init();
         }

      public_key& operator=(const public_key&) = default;
      public_key& operator=(public_key&&) noexcept  = default;

      static public_key recover(const signature& c, const fc::sha256& digest);

      bool operator==(const public_key& o) const {
         return        public_key_data == o.public_key_data        &&
                user_verification_type == o.user_verification_type &&
                                  rpid == o.rpid;
      }
      bool operator<(const public_key& o) const {
         return std::tie(public_key_data, user_verification_type, rpid) < std::tie(o.public_key_data, o.user_verification_type, o.rpid);
      }

      template<typename Stream>
      friend Stream& operator<<(Stream& ds, const public_key& k) {
         fc::raw::pack(ds, k.public_key_data);
         fc::raw::pack(ds, static_cast<uint8_t>(k.user_verification_type));
         fc::raw::pack(ds, k.rpid);
         return ds;
      }

      template<typename Stream>
      friend Stream& operator>>(Stream& ds, public_key& k) {
         fc::raw::unpack(ds, k.public_key_data);
         uint8_t t;
         fc::raw::unpack(ds, t);
         const auto presence = magic_enum::enum_cast<user_presence_t>(t);
         FC_ASSERT(presence.has_value(), "webauthn pubkey has unknown user presence {}", uint32_t(t));
         k.user_verification_type = *presence;
         fc::raw::unpack(ds, k.rpid);
         k.post_init();
         return ds;
      }

   private:
      public_key_data_type public_key_data{};
      user_presence_t user_verification_type = user_presence_t::USER_PRESENCE_NONE;
      std::string rpid;

      /// Throws unless the relying party ID has 1 to max_rpid_size bytes.
      void post_init();
};

class signature {
   public:
      static constexpr bool is_recoverable = true;

      /// Most bytes variable_size() may return for a signature read from text.
      static constexpr size_t max_variable_size = 16'384;

      /// Bytes of the largest packed signature read from text: the compact signature, a length prefix of up to three
      /// bytes for each of the two variable-size parts, and those parts.
      static constexpr size_t max_packed_size = sizeof(fc::crypto::r1::compact_signature) + 2 * 3 + max_variable_size;

      //used for base58 de/serialization
      using data_type = signature;
      signature serialize()const { return *this; }

      signature() {}
      signature(const fc::crypto::r1::compact_signature& s, const std::vector<uint8_t>& a, const std::string& j) :
         compact_signature(s), auth_data(a), client_json(j) {}

      public_key recover(const sha256& digest) const {
         return public_key::recover(*this, digest);
      }

      size_t variable_size() const {
         return auth_data.size() + client_json.size();
      }

      bool operator==(const signature& o) const {
         return compact_signature == o.compact_signature &&
                        auth_data == o.auth_data         &&
                      client_json == o.client_json;
      }

      bool operator<(const signature& o) const {
         return std::tie(compact_signature, auth_data, client_json) < std::tie(o.compact_signature, o.auth_data, o.client_json);
      }

      //for container usage
      size_t get_hash() const {
         return *(size_t*)&compact_signature[32-sizeof(size_t)] + *(size_t*)&compact_signature[64-sizeof(size_t)];
      }

      friend struct fc::reflector<signature>;
      friend class public_key;
   private:
      fc::crypto::r1::compact_signature compact_signature{};
      std::vector<uint8_t>              auth_data;
      std::string                       client_json;
};

}

template<>
struct eq_comparator<webauthn::signature> {
   static bool apply(const webauthn::signature& a, const webauthn::signature& b) {
      return a == b;
   }
};

template<>
struct less_comparator<webauthn::signature> {
   static bool apply(const webauthn::signature& a, const webauthn::signature& b) {
      return a < b;
   }
};

template<>
struct eq_comparator<webauthn::public_key> {
   static bool apply(const webauthn::public_key& a, const webauthn::public_key& b) {
      return a == b;
   }
};

template<>
struct less_comparator<webauthn::public_key> {
   static bool apply(const webauthn::public_key& a, const webauthn::public_key& b) {
      return a < b;
   }
};

}}
#include <fc/reflect/reflect.hpp>

FC_REFLECT(fc::crypto::webauthn::signature, (compact_signature)(auth_data)(client_json))