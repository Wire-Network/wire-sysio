#include <fc-lite/crypto/chain_types.hpp>
#include <fc/crypto/base58.hpp>
#include <fc/crypto/public_key.hpp>
#include <fc/crypto/common.hpp>
#include <fc/crypto/key_serdes.hpp>
#include <fc/exception/exception.hpp>

#include <variant>

namespace fc::crypto {

   namespace {
      /// Bytes behind the base58 text of the largest public key, a WebAuthn key with the longest relying party ID: the
      /// point, the user presence, the length prefix (two bytes from 128 up), the ID and the checksum.
      constexpr size_t max_base58_key_bytes =
         std::tuple_size_v<webauthn::public_key::public_key_data_type> + sizeof(webauthn::public_key::user_presence_t) +
         2 + webauthn::public_key::max_rpid_size + sizeof(uint32_t);

      /// Longest text from_string reads. Every other key type is shorter than a WebAuthn key.
      constexpr size_t max_public_key_string_size =
         std::string_view{"PUB_WA_"}.size() + fc::max_base58_size(max_base58_key_bytes);
   }

   public_key public_key::recover( const signature& c, const sha256& digest, signing_purpose purpose ) {
      return public_key(std::visit([&](const auto& s) {
         if constexpr (requires { s.recover(digest, purpose); })
            return public_key::storage_type(s.recover(digest, purpose));
         else
            return public_key::storage_type(s.recover(digest));
      }, c._storage));
   }

   public_key public_key::from_string(const std::string& str, key_type type) {
      FC_ASSERT(str.size() <= max_public_key_string_size, "Public key text has {} characters, the maximum is {}",
                str.size(), max_public_key_string_size);
      switch (type) {
      case key_type::k1:
      case key_type::r1:
      case key_type::wa:
      case key_type::bls: {
         public_key k(parse_unknown_wire_public_key_str(str));
         FC_ASSERT( k.type() == type, "Parsed type {} does not match specified type {} for {}", k.type(), type, str);
         return k;
      }
      case key_type::em: {
         auto [base_prefix, type_prefix, data_str] = parse_base_prefixes(str);
         const auto& key = base_prefix.empty() ? str : data_str;
         FC_ASSERT(type_prefix.empty() || type_prefix == key_prefix(key_type::em), "Invalid public key prefixes: {}", str);
         return from_native_string_to_public_key<chain_key_type_ethereum>(key);
      }
      case key_type::ed: {
         auto [base_prefix, type_prefix, data_str] = parse_base_prefixes(str);
         const auto& key = base_prefix.empty() ? str : data_str;
         FC_ASSERT(type_prefix.empty() || type_prefix == key_prefix(key_type::ed), "Invalid public key prefixes: {}", str);
         return from_native_string_to_public_key<chain_key_type_solana>(key);
      }
      case key_type::unknown: {
         if (is_legacy_public_key_str(str))
            return public_key(parse_unknown_wire_public_key_str(str));

         auto [base_prefix, type_prefix, data_str] = parse_base_prefixes(str);
         FC_ASSERT(base_prefix == constants::public_key_base_prefix, "Invalid prefix to parse key type: {}", str);
         if (type_prefix == key_prefix(key_type::em)) {
            return from_native_string_to_public_key<chain_key_type_ethereum>(data_str);
         } else if (type_prefix == key_prefix(key_type::ed)) {
            return from_native_string_to_public_key<chain_key_type_solana>(data_str);
         }
         return public_key(parse_unknown_wire_public_key_str(str));
      }

      default:
         FC_ASSERT(false, "Unknown key type: {}", type);
      };
   }

   bool public_key::valid()const {
      return std::visit([](const auto& key) { return key.valid(); }, _storage);
   }

   std::string public_key::to_string(const fc::yield_function_t& yield, bool include_pub_prefix) const {
      switch (type()) {
      case key_type::k1:
      case key_type::r1:
      case key_type::wa: {
         auto visit = [&](int default_pos) -> std::string {
            if (default_pos == 0)
               return std::visit(base58str_visitor<storage_type, fc::crypto::constants::public_key_prefix, 0>(yield), _storage);
            return std::visit(base58str_visitor<storage_type, fc::crypto::constants::public_key_prefix, -1>(yield), _storage);
         };
         if (type() == key_type::k1 && !include_pub_prefix) {
            return std::string(fc::crypto::constants::public_key_legacy_prefix) + visit(0);
         }
         return std::string(fc::crypto::constants::public_key_base_prefix) + "_" + visit(-1);
      }
      case key_type::em: {
         std::string prefix = include_pub_prefix
                                 ? std::format(
                                    "{}_{}_",
                                    constants::public_key_base_prefix,
                                    key_prefix(key_type::em))
                                 : "";


         return prefix + get<em::public_key_shim>().to_string(include_pub_prefix);
      }
      case key_type::ed: {
         std::string prefix = include_pub_prefix
                                 ? std::format(
                                    "{}_{}_",
                                    constants::public_key_base_prefix,
                                    key_prefix(key_type::ed))
                                 : "";
         return prefix + get<ed::public_key_shim>().to_string(yield);
      }
      case key_type::bls: {
         // bls to string includes prefix
         return get<bls::public_key_shim>().to_string();
      }
      case key_type::unknown:
         break;
      }

      FC_ASSERT(false, "public_key unknown key type {}", type());
   }

   std::ostream& operator<<(std::ostream& s, const public_key& k) {
      s << "public_key(" << k.to_string({}, true) << ')';
      return s;
   }

   bool operator==( const public_key& p1, const public_key& p2) {
      return eq_comparator<public_key::storage_type>::apply(p1._storage, p2._storage);
   }

   bool operator<( const public_key& p1, const public_key& p2)
   {
      return less_comparator<public_key::storage_type>::apply(p1._storage, p2._storage);
   }
} // fc::crypto

namespace fc
{
   using namespace std;
   void to_variant(const fc::crypto::public_key& var, fc::variant& vo, const fc::yield_function_t& yield)
   {
      vo = var.to_string(yield, true);
   }

   void from_variant(const fc::variant& var, fc::crypto::public_key& vo)
   {
      vo = fc::crypto::public_key::from_string(var.as_string());
   }
} // fc
