#pragma once

#include <sysio/hex.hpp>
#include <sysio/slug_name.hpp>
#include <sysio/sysio.hpp>
#include <sysio/system.hpp>
#include <sysio.opp.common/evm_address.hpp>
#include <sysio.opp.common/secp256k1_point.hpp>
#include <sysio.opp.common/wire_chain_id.hpp>

namespace sysio::opp {

/// Lowercase hex of the immutable WIRE chain ID used by transaction signing.
inline std::string wallet_proof_wire_chain_id() {
   const auto identity = depot_identity_t(chains_account).try_get(depot_identity_key{});
   check(identity.has_value(), "WIRE chain ID is not initialized");
   return identity->chain_id;
}

/// Bind a proof to one WIRE deployment, account, outpost and purpose. The wallet signs the keccak256
/// of the proof message as the WIRE message text of docs/key-formats.md. The surrounding WIRE
/// action separately authenticates the account and enforces nonce monotonicity.
inline ecc_public_key verify_evm_wallet(const name contract, const name purpose,
                                       const name account, const slug_name chain,
                                       const std::vector<char>& address,
                                       const signature& proof, uint64_t nonce) {
   constexpr uint64_t proof_lifetime_ms = 10 * 60 * 1000;
   constexpr auto domain = "WIRE Ethereum wallet proof v2";
   const auto now = static_cast<uint64_t>(current_time_point().time_since_epoch().count() / 1000);
   check(nonce <= now && now - nonce <= proof_lifetime_ms, "expired Ethereum wallet proof");
   check(address.size() == evm_address_size, "expected a 20-byte Ethereum address");
   check(proof.index() == fc::crypto::key_type_em, "expected an Ethereum wallet signature");

   const auto message = std::string(domain) + "|" + wallet_proof_wire_chain_id() + "|" + contract.to_string() + "|" + purpose.to_string()
      + "|" + account.to_string() + "|" + chain.to_string() + "|" + to_hex(address.data(), address.size())
      + "|" + std::to_string(nonce);
   const auto uncompressed = k1_recover_uncompressed(proof, keccak(message.data(), message.size()));
   const auto recovered_address = evm_address_from_uncompressed_key(uncompressed.data(), uncompressed.size());
   check(recovered_address && *recovered_address == address, "Ethereum wallet proof does not match the address");

   ecc_public_key compressed{};
   compressed.front() = (static_cast<uint8_t>(uncompressed.back()) & 1)
      ? secp256k1::compressed_odd_y_prefix : secp256k1::compressed_even_y_prefix;
   std::copy_n(uncompressed.begin() + 1, secp256k1::coordinate_size, compressed.begin() + 1);
   return compressed;
}

} // namespace sysio::opp
