#include "sysio.bios.hpp"

#include <sysio/instant_finality.hpp>

namespace sysiobios {

void bios::setabi( name account, const std::vector<char>& abi ) {
   sysiosystem::record_abi( get_self(), account, abi );
}

void bios::setfinalizer( const finalizer_policy& finalizer_policy ) {
   require_auth( get_self() );

   sysio::finalizer_policy fin_policy;
   fin_policy.threshold = finalizer_policy.threshold;
   fin_policy.finalizers.reserve(finalizer_policy.finalizers.size());

   const std::string pk_prefix = "PUB_BLS";
   const std::string sig_prefix = "SIG_BLS";

   for (const auto& f: finalizer_policy.finalizers) {
      // basic key format checks
      check(f.public_key.substr(0, pk_prefix.length()) == pk_prefix, "public key should start with PUB_BLS");
      check(f.pop.substr(0, sig_prefix.length()) == sig_prefix, "proof of possession signature should start with SIG_BLS");

      // decode_bls_public_key_to_g1 will fail ("check" function fails)
      // if the key is invalid
      const auto pk = sysio::decode_bls_public_key_to_g1(f.public_key);
      const auto signature = sysio::decode_bls_signature_to_g2(f.pop);

      // proof of possession of private key check
      check(sysio::bls_pop_verify(pk, signature), "proof of possession failed");

      std::vector<char> pk_vector(pk.begin(), pk.end());
      fin_policy.finalizers.emplace_back(sysio::finalizer_authority{f.description, f.weight, std::move(pk_vector)});
   }

   // The host checks the policy: finalizer count, description sizes, weights, duplicate keys and threshold.
   set_finalizers(std::move(fin_policy));
}

void bios::setpriv( name account, uint8_t is_priv ) {
   require_auth( get_self() );
   set_privileged( account, is_priv );
}

void bios::setalimits( name account, int64_t ram_bytes, int64_t net_weight, int64_t cpu_weight ) {
   require_auth( get_self() );
   set_resource_limits( account, ram_bytes, net_weight, cpu_weight );
}

void bios::setprods( const std::vector<sysio::producer_authority>& schedule ) {
   require_auth( get_self() );
   set_proposed_producers( schedule );
}

void bios::setprodkeys( const std::vector<sysio::producer_key>& schedule ) {
   require_auth( get_self() );
   set_proposed_producers( sysio::to_producer_authorities( schedule ) );
}

void bios::setparams( const sysio::blockchain_parameters& params ) {
   require_auth( get_self() );
   set_blockchain_parameters( params );
}

void bios::reqauth( name from ) {
   require_auth( from );
}

void bios::activate( const sysio::checksum256& feature_digest ) {
   require_auth( get_self() );
   preactivate_feature( feature_digest );
   print( "feature digest activated: ", feature_digest, "\n" );
}

void bios::reqactivated( const sysio::checksum256& feature_digest ) {
   check( is_feature_activated( feature_digest ), "protocol feature is not activated" );
}

}
