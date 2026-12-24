#include <sysio/chain/webassembly/interface.hpp>
#include <sysio/chain/protocol_state_object.hpp>
#include <sysio/chain/transaction.hpp>
#include <sysio/chain/transaction_context.hpp>
#include <sysio/chain/apply_context.hpp>
#include <fc/io/datastream.hpp>
#include <fc/crypto/modular_arithmetic.hpp>
#include <fc/crypto/blake2.hpp>
#include <fc/crypto/sha3.hpp>
#include <fc/crypto/k1_recover.hpp>
#include <fc/crypto/elliptic_ed.hpp>
#include <bn256/bn256.h>
#include <bls12-381/bls12-381.hpp>
#include <openssl/blake2.h>

#include <algorithm>
#include <limits>
#include <new>
#include <span>
#include <tuple>

namespace {
   using sysio::chain::span;
   using sysio::chain::webassembly::return_code;
   using bls12_381::from_mont;

   // Fixed sizes of the crypto intrinsics' buffers. A wrong size throws; only invalid data returns failure.
   constexpr size_t digest_size            = 32;   ///< sha256 digest a signature covers
   constexpr size_t ed25519_signature_size = 64;
   constexpr size_t ed25519_key_size       = 32;
   constexpr size_t k1_signature_size      = 65;   ///< r, s and the recovery id
   constexpr size_t k1_uncompressed_size   = 65;   ///< 0x04 prefix, x, y
   constexpr size_t bn128_point_size       = 64;
   constexpr size_t bn128_scalar_size      = 32;
   constexpr size_t bn128_pair_size        = 192;  ///< one G1 and one G2 point
   constexpr size_t blake2f_state_size     = 64;
   constexpr size_t blake2f_message_size   = 128;
   constexpr size_t blake2f_offset_size    = 8;
   constexpr size_t blake2f_result_size    = 64;
   constexpr size_t bls_g1_size            = 96;
   constexpr size_t bls_g2_size            = 192;
   constexpr size_t bls_fp_size            = 48;
   constexpr size_t bls_fp2_size           = 96;
   constexpr size_t bls_scalar_size        = 32;
   constexpr size_t bls_wide_scalar_size   = 64;
   constexpr size_t bls_gt_size            = 576;

   /// Copies a digest the caller passed as bytes into an fc digest type, after checking its size.
   template <typename Digest>
   Digest to_digest(span<const char> bytes, const char* intrinsic, const char* what) {
      sysio::chain::assert_buffer_size(bytes.size(), sizeof(Digest), intrinsic, what);
      Digest digest;
      std::memcpy(digest.data(), bytes.data(), sizeof(Digest));
      return digest;
   }

   /// Hashes data and writes the digest to the caller's buffer, whose size is checked before any hashing.
   template <typename Digest>
   void hash_into(const sysio::chain::transaction_context& trx_context, span<const char> data, span<char> out,
                  const char* intrinsic) {
      sysio::chain::assert_buffer_size(out.size(), sizeof(Digest), intrinsic, "digest");
      const Digest digest = trx_context.hash_with_checktime<Digest>(data.data(), data.size());
      std::memcpy(out.data(), digest.data(), sizeof(Digest));
   }

   /// Divides a packed list into elements of element_size bytes. A size that is not a whole, nonzero number of
   /// elements throws.
   size_t element_count(span<const char> list, size_t element_size, const char* intrinsic, const char* what) {
      SYS_ASSERT(!list.empty() && list.size() % element_size == 0, sysio::chain::wasm_execution_error,
                 "{}: {} must be a nonzero multiple of {} bytes, got {}", intrinsic, what, element_size, list.size());
      return list.size() / element_size;
   }

   /// Most bytes fc::raw reads for one unsigned_int: seven bits of the 32-bit value per byte.
   constexpr size_t varint_bits_per_byte = 7;
   constexpr size_t max_varint_size =
      (std::numeric_limits<uint32_t>::digits + varint_bits_per_byte - 1) / varint_bits_per_byte;

   /// Largest packed signature whose variable-size component is within config::max_signature_variable_size: a
   /// WebAuthn signature, whose authenticator data and client data make up that component, each behind a length
   /// prefix, after the variant index and the compact signature. Every other signature type is smaller.
   constexpr size_t max_packed_signature_size = max_varint_size + sizeof(fc::crypto::r1::compact_signature) +
                                               2 * max_varint_size +
                                               sysio::chain::config::max_signature_variable_size;

   /// Largest packed public key that can equal one recovered from such a signature: a WebAuthn key, whose relying
   /// party ID is part of the client data, behind a length prefix. Every other key type is smaller.
   constexpr size_t max_packed_public_key_size =
      max_varint_size + std::tuple_size_v<fc::crypto::webauthn::public_key::public_key_data_type> +
      sizeof(fc::crypto::webauthn::public_key::user_presence_t) + max_varint_size +
      sysio::chain::config::max_signature_variable_size;
}

namespace sysio::chain::webassembly {

   int32_t interface::ed25519_verify(span<const char> msg, span<const char> sig, span<const char> pub) const {
      SYS_ASSERT(msg.size() <= config::max_ed25519_message_size, wasm_execution_error,
                 "ed25519_verify: message must be at most {} bytes, got {}", config::max_ed25519_message_size,
                 msg.size());
      assert_buffer_size(sig.size(), ed25519_signature_size, "ed25519_verify", "signature");
      assert_buffer_size(pub.size(), ed25519_key_size, "ed25519_verify", "public key");

      // One bounded verification; the WASM runtime enforces the deadline when execution resumes.
      return fc::crypto::ed::verify_detached(std::as_bytes(sig), std::as_bytes(msg), std::as_bytes(pub))
                ? return_code::success : return_code::failure;
   }

   void interface::assert_recover_key( span<const char> digest_bytes,
                                       span<const char> sig,
                                       span<const char> pub ) const {
      const auto digest = to_digest<fc::sha256>( digest_bytes, "assert_recover_key", "digest" );
      SYS_ASSERT( sig.size() <= max_packed_signature_size, sig_variable_size_limit_exception,
                  "packed signature size ({}) greater than maximum ({})", sig.size(), max_packed_signature_size );
      SYS_ASSERT( pub.size() <= max_packed_public_key_size, sig_variable_size_limit_exception,
                  "packed public key size ({}) greater than maximum ({})", pub.size(), max_packed_public_key_size );

      fc::crypto::signature s;
      fc::crypto::public_key p;
      fc::datastream<const char*> ds( sig.data(), sig.size() );
      fc::datastream<const char*> pubds ( pub.data(), pub.size() );

      fc::raw::unpack( ds, s );
      fc::raw::unpack( pubds, p );
      assert_all_unpacked( ds, "assert_recover_key signature" );
      assert_all_unpacked( pubds, "assert_recover_key public key" );

      using sig_type = fc::crypto::signature::sig_type;
      using key_type = fc::crypto::public_key::key_type;

      SYS_ASSERT(s.contains_type(sig_type::k1, sig_type::r1, sig_type::wa, sig_type::em, sig_type::ed), unactivated_signature_type,
                 "Unactivated signature type used during assert_recover_key");
      SYS_ASSERT(p.contains_type(key_type::k1, key_type::r1, key_type::wa, key_type::em, key_type::ed), unactivated_key_type,
                 "Unactivated key type used when creating assert_recover_key");
      SYS_ASSERT(p.which() == s.which(), crypto_api_exception,
                 "Public key type does not match signature type");
      assert_signature_variable_size(s);

      // Every signature type, including ed25519, takes the same recover-then-compare path that recover_key and
      // transaction authorization use. ed25519 signatures embed the signer's public key, and
      // ed::signature_shim::recover verifies the signature before returning that embedded key, so the comparison below
      // still proves possession.
      auto check = fc::crypto::public_key::recover( s, digest, fc::crypto::signing_purpose::message );
      SYS_ASSERT( check == p,
                  crypto_api_exception,
                  "Error expected key different than recovered key" );
   }

   int32_t interface::recover_key( span<const char> digest_bytes,
                                   span<const char> sig,
                                   span<char> pub ) const {
      // Contract-observable failures of the signature itself (bad structure, unknown variant, a variable-size component
      // over config::max_signature_variable_size, recovery math) return -1, so callers can accept untrusted signatures
      // without aborting the transaction. Contracts that want an abort use assert_recover_key.
      const auto digest = to_digest<fc::sha256>( digest_bytes, "recover_key", "digest" );
      if ( sig.size() > max_packed_signature_size )
         return return_code::failure;  // larger than any signature within config::max_signature_variable_size

      fc::crypto::signature s;
      try {
         fc::datastream<const char*> ds( sig.data(), sig.size() );
         fc::raw::unpack( ds, s );
         if ( ds.remaining() != 0 )
            return return_code::failure;  // trailing bytes
      } catch ( const std::bad_alloc& ) {
         throw;
      } catch ( const std::exception& ) {
         return return_code::failure;  // empty / truncated / bad-variant-tag sig
      }

      using sig_type = fc::crypto::signature::sig_type;
      if ( !s.contains_type(sig_type::k1, sig_type::r1, sig_type::wa, sig_type::em, sig_type::ed) )
         return return_code::failure;  // unknown or not-yet-activated sig variant

      try {
         assert_signature_variable_size( s );
      } catch ( const sig_variable_size_limit_exception& ) {
         return return_code::failure;  // variable-size component over config::max_signature_variable_size
      }

      fc::crypto::public_key recovered;
      try {
         recovered = fc::crypto::public_key::recover( s, digest, fc::crypto::signing_purpose::message );
      } catch ( const std::bad_alloc& ) {
         throw;
      } catch ( const std::exception& ) {
         return return_code::failure;  // bad recovery byte / off-curve r,s / ed25519 verify failure / bad client data
      }

      return static_cast<int32_t>( copy_to_buffer( fc::raw::pack( recovered ), pub ) );
   }

   void interface::assert_sha256(span<const char> data, span<const char> hash_val) const {
      const auto expected = to_digest<fc::sha256>( hash_val, "assert_sha256", "digest" );
      auto result = context.trx_context.hash_with_checktime<fc::sha256>( data.data(), data.size() );
      SYS_ASSERT( result == expected, crypto_api_exception, "hash mismatch" );
   }

   void interface::assert_sha1(span<const char> data, span<const char> hash_val) const {
      const auto expected = to_digest<fc::sha1>( hash_val, "assert_sha1", "digest" );
      auto result = context.trx_context.hash_with_checktime<fc::sha1>( data.data(), data.size() );
      SYS_ASSERT( result == expected, crypto_api_exception, "hash mismatch" );
   }

   void interface::assert_sha512(span<const char> data, span<const char> hash_val) const {
      const auto expected = to_digest<fc::sha512>( hash_val, "assert_sha512", "digest" );
      auto result = context.trx_context.hash_with_checktime<fc::sha512>( data.data(), data.size() );
      SYS_ASSERT( result == expected, crypto_api_exception, "hash mismatch" );
   }

   void interface::assert_ripemd160(span<const char> data, span<const char> hash_val) const {
      const auto expected = to_digest<fc::ripemd160>( hash_val, "assert_ripemd160", "digest" );
      auto result = context.trx_context.hash_with_checktime<fc::ripemd160>( data.data(), data.size() );
      SYS_ASSERT( result == expected, crypto_api_exception, "hash mismatch" );
   }

   void interface::sha1(span<const char> data, span<char> hash_val) const {
      hash_into<fc::sha1>( context.trx_context, data, hash_val, "sha1" );
   }

   void interface::sha256(span<const char> data, span<char> hash_val) const {
      hash_into<fc::sha256>( context.trx_context, data, hash_val, "sha256" );
   }

   void interface::sha512(span<const char> data, span<char> hash_val) const {
      hash_into<fc::sha512>( context.trx_context, data, hash_val, "sha512" );
   }

   void interface::ripemd160(span<const char> data, span<char> hash_val) const {
      hash_into<fc::ripemd160>( context.trx_context, data, hash_val, "ripemd160" );
   }

   int32_t interface::alt_bn128_add(span<const char> op1, span<const char> op2, span<char> result ) const {
      assert_buffer_size( op1.size(), bn128_point_size, "alt_bn128_add", "first operand" );
      assert_buffer_size( op2.size(), bn128_point_size, "alt_bn128_add", "second operand" );
      assert_buffer_size( result.size(), bn128_point_size, "alt_bn128_add", "result" );
      if (bn256::g1_add(std::span<const uint8_t, bn128_point_size>{(const uint8_t*)op1.data(), bn128_point_size},
                        std::span<const uint8_t, bn128_point_size>{(const uint8_t*)op2.data(), bn128_point_size},
                        std::span<uint8_t, bn128_point_size>{(uint8_t*)result.data(), bn128_point_size}) == -1)
         return return_code::failure;
      return return_code::success;
   }

   int32_t interface::alt_bn128_mul(span<const char> g1_point, span<const char> scalar, span<char> result) const {
      assert_buffer_size( g1_point.size(), bn128_point_size, "alt_bn128_mul", "point" );
      assert_buffer_size( scalar.size(), bn128_scalar_size, "alt_bn128_mul", "scalar" );
      assert_buffer_size( result.size(), bn128_point_size, "alt_bn128_mul", "result" );
      if (bn256::g1_scalar_mul(std::span<const uint8_t, bn128_point_size>{(const uint8_t*)g1_point.data(), bn128_point_size},
                               std::span<const uint8_t, bn128_scalar_size>{(const uint8_t*)scalar.data(), bn128_scalar_size},
                               std::span<uint8_t, bn128_point_size>{(uint8_t*)result.data(), bn128_point_size}) == -1)
         return return_code::failure;
      return return_code::success;
   }

   int32_t interface::alt_bn128_pair(span<const char> g1_g2_pairs) const {
      SYS_ASSERT(g1_g2_pairs.size() % bn128_pair_size == 0, wasm_execution_error,
                 "alt_bn128_pair: input must be a multiple of {} bytes, got {}", bn128_pair_size, g1_g2_pairs.size());
      auto checktime = [this]() { context.trx_context.checktime(); };
      auto res = bn256::pairing_check({(const uint8_t*)g1_g2_pairs.data(), g1_g2_pairs.size()} , checktime);
      if (res == -1)
         return return_code::failure;
      constexpr int32_t pairing_holds = 0;
      constexpr int32_t pairing_fails = 1;
      return res ? pairing_holds : pairing_fails;
   }

   int32_t interface::mod_exp(span<const char> base,
                              span<const char> exp,
                              span<const char> modulus,
                              span<char> out) const {
      SYS_ASSERT(base.size() <= config::max_mod_exp_operand_size, wasm_execution_error,
                 "mod_exp: base must be at most {} bytes, got {}", config::max_mod_exp_operand_size, base.size());
      SYS_ASSERT(modulus.size() <= config::max_mod_exp_operand_size, wasm_execution_error,
                 "mod_exp: modulus must be at most {} bytes, got {}", config::max_mod_exp_operand_size, modulus.size());
      assert_buffer_size( out.size(), modulus.size(), "mod_exp", "result" );

      auto checktime = [this]() { context.trx_context.checktime(); };

      auto maybe_err = fc::modexp(base, exp, modulus, checktime);
      if(std::holds_alternative<fc::modular_arithmetic_error>(maybe_err)) {
         return return_code::failure;  // zero-length modulus
      }

      const auto& res = std::get<bytes>(maybe_err);
      std::memcpy( out.data(), res.data(), res.size() );
      return return_code::success;
   }

   void interface::blake2_f( uint32_t rounds,
                             span<const char> state,
                             span<const char> message,
                             span<const char> t0_offset,
                             span<const char> t1_offset,
                             bool final,
                             span<char> out) const {
      assert_buffer_size( state.size(), blake2f_state_size, "blake2_f", "state" );
      assert_buffer_size( message.size(), blake2f_message_size, "blake2_f", "message" );
      assert_buffer_size( t0_offset.size(), blake2f_offset_size, "blake2_f", "t0 offset" );
      assert_buffer_size( t1_offset.size(), blake2f_offset_size, "blake2_f", "t1 offset" );
      assert_buffer_size( out.size(), blake2f_result_size, "blake2_f", "result" );

      bytes bstate(state.data(), state.data() + state.size());
      bytes bmessage(message.data(), message.data() + message.size());
      bytes bt0_offset(t0_offset.data(), t0_offset.data() + t0_offset.size());
      bytes bt1_offset(t1_offset.data(), t1_offset.data() + t1_offset.size());

      auto checktime = [this]() { context.trx_context.checktime(); };

      auto maybe_err = fc::blake2b(rounds, bstate, bmessage, bt0_offset, bt1_offset, final, checktime);
      // fc::blake2b fails only on input sizes, which are checked above.
      SYS_ASSERT( std::holds_alternative<bytes>(maybe_err), wasm_execution_error, "blake2_f: unexpected input error" );

      const auto& res = std::get<bytes>(maybe_err);
      std::memcpy( out.data(), res.data(), res.size() );
   }

   void interface::blake2b_256( span<const char> data, span<char> result ) const {
      assert_buffer_size( result.size(), BLAKE2B256_DIGEST_LENGTH, "blake2b_256", "digest" );
      const size_t bs = config::hashing_checktime_block_size;
      BLAKE2B_CTX ctx;
      BLAKE2B256_Init( &ctx );
      const char* next = data.data();
      size_t remaining = data.size();
      while ( remaining > bs ) {
         BLAKE2B256_Update( &ctx, next, bs );
         next      += bs;
         remaining -= bs;
         context.trx_context.checktime();
      }
      BLAKE2B256_Update( &ctx, next, remaining );
      BLAKE2B256_Final( reinterpret_cast<uint8_t*>( result.data() ), &ctx );
   }

   void interface::sha3( span<const char> input, span<char> output, bool keccak ) const {
      constexpr size_t sha3_digest_size = 32;
      assert_buffer_size( output.size(), sha3_digest_size, "sha3", "digest" );
      const size_t bs = config::hashing_checktime_block_size;
      const char* data = input.data();
      size_t datalen = input.size();
      fc::sha3::encoder enc;
      while ( datalen > bs ) {
         enc.write( data, bs);
         data    += bs;
         datalen -= bs;
         context.trx_context.checktime();
      }
      enc.write( data, datalen);
      auto res = enc.result(!keccak);
      std::memcpy( output.data(), res.data(), res.data_size() );
   }

   int32_t interface::k1_recover( span<const char> digest, span<const char> signature, span<char> pub) const {
      assert_buffer_size( digest.size(), digest_size, "k1_recover", "digest" );
      assert_buffer_size( signature.size(), k1_signature_size, "k1_recover", "signature" );
      assert_buffer_size( pub.size(), k1_uncompressed_size, "k1_recover", "public key" );

      bytes bsignature(signature.data(), signature.data() + signature.size());
      bytes bdigest(digest.data(), digest.data() + digest.size());

      auto maybe_err = fc::k1_recover(bsignature, bdigest);
      if( std::holds_alternative<fc::k1_recover_error>(maybe_err)) {
         return return_code::failure;
      }

      const auto& res = std::get<bytes>(maybe_err);
      SYS_ASSERT( res.size() == pub.size(), wasm_execution_error, "k1_recover: unexpected key size {}", res.size() );
      std::memcpy( pub.data(), res.data(), res.size() );
      return return_code::success;
   }

   int32_t interface::bls_g1_add(span<const char> op1, span<const char> op2, span<char> result) const {
      assert_buffer_size(op1.size(), bls_g1_size, "bls_g1_add", "first operand");
      assert_buffer_size(op2.size(), bls_g1_size, "bls_g1_add", "second operand");
      assert_buffer_size(result.size(), bls_g1_size, "bls_g1_add", "result");
      std::optional<bls12_381::g1> a = bls12_381::g1::fromAffineBytesLE(std::span<const uint8_t, bls_g1_size>((const uint8_t*)op1.data(), bls_g1_size), {.check_valid = true, .to_mont = true});
      std::optional<bls12_381::g1> b = bls12_381::g1::fromAffineBytesLE(std::span<const uint8_t, bls_g1_size>((const uint8_t*)op2.data(), bls_g1_size), {.check_valid = true, .to_mont = true});
      if(!a || !b)
         return return_code::failure;
      bls12_381::g1 c = a->add(*b);
      c.toAffineBytesLE(std::span<uint8_t, bls_g1_size>((uint8_t*)result.data(), bls_g1_size), from_mont::yes);
      return return_code::success;
   }

   int32_t interface::bls_g2_add(span<const char> op1, span<const char> op2, span<char> result) const {
      assert_buffer_size(op1.size(), bls_g2_size, "bls_g2_add", "first operand");
      assert_buffer_size(op2.size(), bls_g2_size, "bls_g2_add", "second operand");
      assert_buffer_size(result.size(), bls_g2_size, "bls_g2_add", "result");
      std::optional<bls12_381::g2> a = bls12_381::g2::fromAffineBytesLE(std::span<const uint8_t, bls_g2_size>((const uint8_t*)op1.data(), bls_g2_size), {.check_valid = true, .to_mont = true});
      std::optional<bls12_381::g2> b = bls12_381::g2::fromAffineBytesLE(std::span<const uint8_t, bls_g2_size>((const uint8_t*)op2.data(), bls_g2_size), {.check_valid = true, .to_mont = true});
      if(!a || !b)
         return return_code::failure;
      bls12_381::g2 c = a->add(*b);
      c.toAffineBytesLE(std::span<uint8_t, bls_g2_size>((uint8_t*)result.data(), bls_g2_size), from_mont::yes);
      return return_code::success;
   }

   int32_t interface::bls_g1_weighted_sum(span<const char> points, span<const char> scalars, span<char> result) const {
      const size_t n = element_count(points, bls_g1_size, "bls_g1_weighted_sum", "points");
      assert_buffer_size(scalars.size(), n * bls_scalar_size, "bls_g1_weighted_sum", "scalars");
      assert_buffer_size(result.size(), bls_g1_size, "bls_g1_weighted_sum", "result");

      // Use much efficient scale for the special case of n == 1.
      if (1 == n) {
         std::optional<bls12_381::g1> a = bls12_381::g1::fromAffineBytesLE(std::span<const uint8_t, bls_g1_size>((const uint8_t*)points.data(), bls_g1_size), {.check_valid = true, .to_mont = true});
         if(!a)
            return return_code::failure;
         std::array<uint64_t, 4> b = bls12_381::scalar::fromBytesLE<4>(std::span<const uint8_t, bls_scalar_size>((const uint8_t*)scalars.data(), bls_scalar_size));
         bls12_381::g1 c = a->scale(b);
         c.toAffineBytesLE(std::span<uint8_t, bls_g1_size>((uint8_t*)result.data(), bls_g1_size), from_mont::yes);
         return return_code::success;
      }

      std::vector<bls12_381::g1> pv;
      std::vector<std::array<uint64_t, 4>> sv;
      pv.reserve(n);
      sv.reserve(n);
      for(size_t i = 0; i < n; i++)
      {
         std::optional<bls12_381::g1> p = bls12_381::g1::fromAffineBytesLE(std::span<const uint8_t, bls_g1_size>((const uint8_t*)points.data() + i*bls_g1_size, bls_g1_size), {.check_valid = true, .to_mont = true});
         if(!p.has_value())
            return return_code::failure;
         std::array<uint64_t, 4> s = bls12_381::scalar::fromBytesLE<4>(std::span<const uint8_t, bls_scalar_size>((const uint8_t*)scalars.data() + i*bls_scalar_size, bls_scalar_size));
         pv.push_back(p.value());
         sv.push_back(s);
         if(i%10 == 0)
            context.trx_context.checktime();
      }
      bls12_381::g1 r = bls12_381::g1::weightedSum(pv, sv, [this](){ context.trx_context.checktime();}); // accessing value is safe
      r.toAffineBytesLE(std::span<uint8_t, bls_g1_size>((uint8_t*)result.data(), bls_g1_size), from_mont::yes);
      return return_code::success;
   }

   int32_t interface::bls_g2_weighted_sum(span<const char> points, span<const char> scalars, span<char> result) const {
      const size_t n = element_count(points, bls_g2_size, "bls_g2_weighted_sum", "points");
      assert_buffer_size(scalars.size(), n * bls_scalar_size, "bls_g2_weighted_sum", "scalars");
      assert_buffer_size(result.size(), bls_g2_size, "bls_g2_weighted_sum", "result");

      // Use much efficient scale for the special case of n == 1.
      if (1 == n) {
         std::optional<bls12_381::g2> a = bls12_381::g2::fromAffineBytesLE(std::span<const uint8_t, bls_g2_size>((const uint8_t*)points.data(), bls_g2_size), {.check_valid = true, .to_mont = true});
         if(!a)
            return return_code::failure;
         std::array<uint64_t, 4> b = bls12_381::scalar::fromBytesLE<4>(std::span<const uint8_t, bls_scalar_size>((const uint8_t*)scalars.data(), bls_scalar_size));
         bls12_381::g2 c = a->scale(b);
         c.toAffineBytesLE(std::span<uint8_t, bls_g2_size>((uint8_t*)result.data(), bls_g2_size), from_mont::yes);
         return return_code::success;
      }

      std::vector<bls12_381::g2> pv;
      std::vector<std::array<uint64_t, 4>> sv;
      pv.reserve(n);
      sv.reserve(n);
      for(size_t i = 0; i < n; i++)
      {
         std::optional<bls12_381::g2> p = bls12_381::g2::fromAffineBytesLE(std::span<const uint8_t, bls_g2_size>((const uint8_t*)points.data() + i*bls_g2_size, bls_g2_size), {.check_valid = true, .to_mont = true});
         if(!p)
            return return_code::failure;
         std::array<uint64_t, 4> s = bls12_381::scalar::fromBytesLE<4>(std::span<const uint8_t, bls_scalar_size>((const uint8_t*)scalars.data() + i*bls_scalar_size, bls_scalar_size));
         pv.push_back(*p);
         sv.push_back(s);
         if(i%6 == 0)
            context.trx_context.checktime();
      }
      bls12_381::g2 r = bls12_381::g2::weightedSum(pv, sv, [this](){ context.trx_context.checktime();}); // accessing value is safe
      r.toAffineBytesLE(std::span<uint8_t, bls_g2_size>((uint8_t*)result.data(), bls_g2_size), from_mont::yes);
      return return_code::success;
   }

   int32_t interface::bls_pairing(span<const char> g1_points, span<const char> g2_points, span<char> result) const {
      const size_t n = element_count(g1_points, bls_g1_size, "bls_pairing", "G1 points");
      assert_buffer_size(g2_points.size(), n * bls_g2_size, "bls_pairing", "G2 points");
      assert_buffer_size(result.size(), bls_gt_size, "bls_pairing", "result");
      std::vector<std::tuple<bls12_381::g1, bls12_381::g2>> v;
      v.reserve(n);
      for(size_t i = 0; i < n; i++)
      {
         std::optional<bls12_381::g1> p_g1 = bls12_381::g1::fromAffineBytesLE(std::span<const uint8_t, bls_g1_size>((const uint8_t*)g1_points.data() + i*bls_g1_size, bls_g1_size), {.check_valid = true, .to_mont = true});
         std::optional<bls12_381::g2> p_g2 = bls12_381::g2::fromAffineBytesLE(std::span<const uint8_t, bls_g2_size>((const uint8_t*)g2_points.data() + i*bls_g2_size, bls_g2_size), {.check_valid = true, .to_mont = true});
         // The pairing is bilinear only on the prime-order subgroups, and decoding checks only that a point is on its
         // curve.
         if(!p_g1 || !p_g2 || !p_g1->inCorrectSubgroup() || !p_g2->inCorrectSubgroup())
            return return_code::failure;
         bls12_381::pairing::add_pair(v, *p_g1, *p_g2);
         context.trx_context.checktime();
      }
      const auto yield = [this]() { context.trx_context.checktime(); };
      const std::span<const std::tuple<bls12_381::g1, bls12_381::g2>> pairs(v);
      // The Miller loops of consecutive batches multiply to the Miller loop of all the pairs.
      bls12_381::fp12 r = bls12_381::fp12::one();
      for(size_t first = 0; first < pairs.size(); first += config::bls_pairing_batch_size) {
         const size_t count = std::min<size_t>(config::bls_pairing_batch_size, pairs.size() - first);
         r.multiplyAssign(bls12_381::pairing::miller_loop(pairs.subspan(first, count), yield));
      }
      if(!pairs.empty())
         bls12_381::pairing::final_exponentiation(r);
      r.toBytesLE(std::span<uint8_t, bls_gt_size>((uint8_t*)result.data(), bls_gt_size), from_mont::yes);
      return return_code::success;
   }

   int32_t interface::bls_g1_map(span<const char> e, span<char> result) const {
      assert_buffer_size(e.size(), bls_fp_size, "bls_g1_map", "field element");
      assert_buffer_size(result.size(), bls_g1_size, "bls_g1_map", "result");
      std::optional<bls12_381::fp> a = bls12_381::fp::fromBytesLE(std::span<const uint8_t, bls_fp_size>((const uint8_t*)e.data(), bls_fp_size), {.check_valid = true, .to_mont = true});
      if(!a)
         return return_code::failure;
      bls12_381::g1 c = bls12_381::g1::mapToCurve(*a);
      c.toAffineBytesLE(std::span<uint8_t, bls_g1_size>((uint8_t*)result.data(), bls_g1_size), from_mont::yes);
      return return_code::success;
   }

   int32_t interface::bls_g2_map(span<const char> e, span<char> result) const {
      assert_buffer_size(e.size(), bls_fp2_size, "bls_g2_map", "field element");
      assert_buffer_size(result.size(), bls_g2_size, "bls_g2_map", "result");
      std::optional<bls12_381::fp2> a = bls12_381::fp2::fromBytesLE(std::span<const uint8_t, bls_fp2_size>((const uint8_t*)e.data(), bls_fp2_size), {.check_valid = true, .to_mont = true});
      if(!a)
         return return_code::failure;
      bls12_381::g2 c = bls12_381::g2::mapToCurve(*a);
      c.toAffineBytesLE(std::span<uint8_t, bls_g2_size>((uint8_t*)result.data(), bls_g2_size), from_mont::yes);
      return return_code::success;
   }

   void interface::bls_fp_mod(span<const char> s, span<char> result) const {
      assert_buffer_size(s.size(), bls_wide_scalar_size, "bls_fp_mod", "scalar");
      assert_buffer_size(result.size(), bls_fp_size, "bls_fp_mod", "result");
      std::array<uint64_t, 8> k = bls12_381::scalar::fromBytesLE<8>(std::span<const uint8_t, bls_wide_scalar_size>((const uint8_t*)s.data(), bls_wide_scalar_size));
      bls12_381::fp e = bls12_381::fp::modPrime<8>(k);
      e.toBytesLE(std::span<uint8_t, bls_fp_size>((uint8_t*)result.data(), bls_fp_size), from_mont::yes);
   }

   int32_t interface::bls_fp_mul(span<const char> op1, span<const char> op2, span<char> result) const {
      assert_buffer_size(op1.size(), bls_fp_size, "bls_fp_mul", "first operand");
      assert_buffer_size(op2.size(), bls_fp_size, "bls_fp_mul", "second operand");
      assert_buffer_size(result.size(), bls_fp_size, "bls_fp_mul", "result");
      std::optional<bls12_381::fp> a = bls12_381::fp::fromBytesLE(std::span<const uint8_t, bls_fp_size>((const uint8_t*)op1.data(), bls_fp_size), {.check_valid = true, .to_mont = true});
      std::optional<bls12_381::fp> b = bls12_381::fp::fromBytesLE(std::span<const uint8_t, bls_fp_size>((const uint8_t*)op2.data(), bls_fp_size), {.check_valid = true, .to_mont = true});
      if(!a || !b)
         return return_code::failure;
      bls12_381::fp c = a->multiply(*b);
      c.toBytesLE(std::span<uint8_t, bls_fp_size>((uint8_t*)result.data(), bls_fp_size), from_mont::yes);
      return return_code::success;
   }

   int32_t interface::bls_fp_exp(span<const char> base, span<const char> exp, span<char> result) const {
      assert_buffer_size(base.size(), bls_fp_size, "bls_fp_exp", "base");
      assert_buffer_size(exp.size(), bls_wide_scalar_size, "bls_fp_exp", "exponent");
      assert_buffer_size(result.size(), bls_fp_size, "bls_fp_exp", "result");
      std::optional<bls12_381::fp> a = bls12_381::fp::fromBytesLE(std::span<const uint8_t, bls_fp_size>((const uint8_t*)base.data(), bls_fp_size), {.check_valid = true, .to_mont = true});
      if(!a)
         return return_code::failure;
      std::array<uint64_t, 8> b = bls12_381::scalar::fromBytesLE<8>(std::span<const uint8_t, bls_wide_scalar_size>((const uint8_t*)exp.data(), bls_wide_scalar_size));
      bls12_381::fp c = a->exp<8>(b);
      c.toBytesLE(std::span<uint8_t, bls_fp_size>((uint8_t*)result.data(), bls_fp_size), from_mont::yes);
      return return_code::success;
   }

} // ns sysio::chain::webassembly
