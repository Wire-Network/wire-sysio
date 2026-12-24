#pragma once

#include <stdlib.h>
#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include <fc-lite/crypto/chain_types.hpp>   // fc::crypto::key_type_em used by pubkey_to_string below
#include <sysio/name.hpp>
#include <sysio/kv_table.hpp>
#include <sysio/sysio.hpp>
#include <sysio/system.hpp>
#include <sysio/crypto.hpp>
#include <sysio/crypto_ext.hpp>
#include <sysio/hex.hpp>
#include <sysio/chain_conversions.hpp>
#include <sysio/datastream.hpp>
#include <sysio/serialize.hpp>

#include <magic_enum/magic_enum.hpp>
#include <sysio/opp/types/types.pb.hpp>
#include <sysio.opp.common/evm_address.hpp>

namespace sysio {

  /// Pack `(account, chain kind)` into the uint128 key used by the
  /// `links.bynamechain` secondary index, so an account holds one link per
  /// chain kind, shared by every chain of that kind. The kind is
  /// the proto-canonical `opp::types::ChainKind` (legacy host-side
  /// `fc::crypto::chain_kind_t` carries identical numeric values and
  /// is intentionally NOT used here — contract code stays on the
  /// proto-canonical type).
  constexpr uint128_t to_namechain_key(const name& name,
                                        const opp::types::ChainKind kind) {
    return (static_cast<uint128_t>(name.value) << 64)
         | static_cast<uint64_t>(magic_enum::enum_integer(kind));
  }

  /**
   * @brief Bitcoin Base58 alphabet — visually unambiguous (no '0', 'O', 'I', 'l').
   *
   * Header-scoped `inline constexpr` so multiple TUs can share a single definition
   * without ODR conflicts. Used by `base58_encode` below.
   */
  inline constexpr char base58_alphabet[] =
      "123456789ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz";

  /**
   * @brief Encode a byte array as a Base58 string using the Bitcoin alphabet.
   *
   * Base58 provides a compact, human-readable textual representation of binary
   * data. It avoids visually ambiguous characters, making it suitable for
   * financial identifiers, cryptocurrency addresses, and similar contexts.
   *
   * Defined `inline` in the header so cross-contract callers (e.g. sysio.synd
   * resolving an authex link by pubkey) can call it without linking against
   * sysio.authex.cpp's WASM.
   *
   * @param bytes    Pointer to the byte array to encode.
   * @param data_len Length of the byte array.
   * @return Base58 string.
   */
  inline std::string base58_encode(const unsigned char* bytes, uint32_t data_len) {
     uint32_t leading_zeros = 0;
     while (leading_zeros < data_len && bytes[leading_zeros] == 0)
        ++leading_zeros;

     uint32_t max_len = data_len * 138 / 100 + 2;
     std::vector<uint8_t> b58(max_len, 0);

     for (uint32_t i = leading_zeros; i < data_len; ++i) {
        uint32_t carry = bytes[i];
        for (int32_t j = static_cast<int32_t>(max_len) - 1; j >= 0; --j) {
           carry += 256u * b58[j];
           b58[j] = static_cast<uint8_t>(carry % 58);
           carry /= 58;
        }
     }

     uint32_t start = 0;
     while (start < max_len && b58[start] == 0)
        ++start;

     std::string result;
     result.reserve(leading_zeros + (max_len - start));
     result.append(leading_zeros, '1');
     for (uint32_t i = start; i < max_len; ++i)
        result += base58_alphabet[b58[i]];

     return result;
  }

  /**
   * @brief Render a public_key into its canonical "PUB_<curve>_<encoding>" string.
   *
   * Mirrors eosjs-ecc's spelling so that off-chain signers, the authex contract,
   * and any cross-contract caller (e.g. sysio.synd's bypubkey lookup) all hash
   * the same byte sequence into the secondary-index key.
   *
   * Supported variants:
   *   - EM (variant index 3, secp256k1 compressed, 33 bytes) → "PUB_EM_<hex>"
   *   - ED (variant index 4, Ed25519, 32 bytes)              → "PUB_ED_<base58>"
   *
   * Other variants (K1, R1, WebAuthn, BLS) are rejected with a check failure —
   * authex's links table only ever stores EM and ED keys; if a caller hands in
   * anything else, that's a bug the caller must fix.
   *
   * Defined `inline` in the header so sister contracts can compute the same
   * string without linking against sysio.authex.cpp's WASM.
   *
   * @param pk The public_key variant.
   * @return Canonical string spelling.
   */
  inline std::string pubkey_to_string(const sysio::public_key& pk) {
     switch (pk.index()) {
     case fc::crypto::key_type_em: { // PUB_EM_<hex(compressed_33)>
        auto raw = std::get<3>(pk);
        return "PUB_EM_" + sysio::to_hex(reinterpret_cast<const char*>(raw.data()),
                                         raw.size());
     }
     case 4: { // PUB_ED_<base58(raw_32)> — no checksum, matches fc
        auto raw = std::get<4>(pk);
        std::array<uint8_t, 32> key_bytes;
        for (size_t i = 0; i < 32; ++i)
           key_bytes[i] = static_cast<uint8_t>(raw[i]);
        return "PUB_ED_" + base58_encode(key_bytes.data(), key_bytes.size());
     }
     default:
        sysio::check(false, "pubkey_to_string only supports EM (3) and ED (4)");
        return {};
     }
  }

  /**
   * @brief SHA-256 of the canonical pubkey string — secondary-index key for
   * `sysio.authex::links`'s `bypubkey` index.
   *
   * Use this to map a raw chain pubkey (carried inbound from an outpost via
   * `OperatorAction.op_address`) back to a WIRE account name without paying
   * the cost of iterating the links table.
   *
   * @param pk The public_key variant.
   * @return SHA-256 of pubkey_to_string(pk).
   */
  inline checksum256 pubkey_to_checksum256(const sysio::public_key& pk) {
     std::string pk_str = pubkey_to_string(pk);
     return sha256(pk_str.c_str(), pk_str.size());
  }

  /**
   * @brief Extract the raw key bytes from a `sysio::public_key` variant.
   *
   * Mirrors what every consumer of the authex `bynamechain` / `bypubkey`
   * lookup wants to do post-`it->pub_key` — pull the chain-side address
   * bytes out of the variant so it can be packed into an
   * `opp::types::ChainAddress.address` field.
   *
   * `std::get<ecc_public_key>` is ambiguous (the same alias appears at
   * indices 0, 1, and 3 of the variant), so the dispatch goes by index.
   * Index layout:
   *   0 — K1 (secp256k1 compressed, 33 bytes)
   *   1 — R1 (NIST P-256 compressed, 33 bytes)
   *   3 — EM (Ethereum / Ethereum-style secp256k1 compressed, 33 bytes)
   *   4 — ED (Ed25519, 32 bytes; raw `std::array<uint8_t,32>`)
   *
   * @param pk The public_key variant.
   * @return  The key bytes as a `std::vector<char>` (33 for ECC, 32 for
   *          Ed25519). Empty vector on an unsupported variant index.
   */
  inline std::vector<char> pubkey_to_bytes(const sysio::public_key& pk) {
     switch (pk.index()) {
        case 0: {
           const auto& arr = std::get<0>(pk);
           return std::vector<char>(arr.begin(), arr.end());
        }
        case 1: {
           const auto& arr = std::get<1>(pk);
           return std::vector<char>(arr.begin(), arr.end());
        }
        case 3: {
           const auto& arr = std::get<3>(pk);
           return std::vector<char>(arr.begin(), arr.end());
        }
        case 4: {
           const auto& arr = std::get<4>(pk);
           return std::vector<char>(
              reinterpret_cast<const char*>(arr.data()),
              reinterpret_cast<const char*>(arr.data()) + arr.size());
        }
        default:
           return {};
     }
  }

  /// The key width each chain family carries in a `ChainAddress.address`.
  inline constexpr size_t EVM_PUBKEY_BYTES = 33;   // compressed secp256k1
  inline constexpr size_t SVM_PUBKEY_BYTES = 32;   // Ed25519

  /**
   * @brief Build the `sysio::public_key` variant a `links` row stores from a chain
   * family and the raw key bytes an outpost carries in a `ChainAddress.address`.
   * Inverse of `pubkey_to_bytes`, shared by every contract that resolves an inbound
   * pubkey through the `links` `bypubkey` index.
   *
   * Only the two families authex links carry are representable: EM (33 bytes) for
   * EVM and ED (32 bytes) for SVM. Anything else -- another chain kind, or bytes of
   * the wrong width -- yields nullopt, and the caller treats that as "no link".
   * That is the whole never-throw contract: `pubkey_to_checksum256` aborts on any
   * other variant, so a resolver must never hash a key this function did not build.
   *
   * @param chain The chain family the bytes belong to.
   * @param bytes The raw key: 33 bytes for EM, 32 for ED.
   * @return The variant, or nullopt when no link could hold these bytes.
   */
  inline std::optional<sysio::public_key> public_key_from_op_address(opp::types::ChainKind chain,
                                                                     const std::vector<char>& bytes) {
     sysio::public_key pk;
     switch (chain) {
        case opp::types::ChainKind::CHAIN_KIND_EVM: {    // EM — variant index 3
           if (bytes.size() != EVM_PUBKEY_BYTES) return std::nullopt;
           sysio::ecc_public_key arr;
           std::copy(bytes.begin(), bytes.end(), arr.begin());
           pk.emplace<3>(arr);
           return pk;
        }
        case opp::types::ChainKind::CHAIN_KIND_SVM: {    // ED — variant index 4
           if (bytes.size() != SVM_PUBKEY_BYTES) return std::nullopt;
           sysio::ed_public_key arr;
           std::copy(bytes.begin(), bytes.end(), reinterpret_cast<char*>(arr.data()));
           pk.emplace<4>(arr);
           return pk;
        }
        default:
           return std::nullopt;
     }
  }

  /// True iff `bytes` has the width of a key `chain` links can carry — the exact set
  /// `public_key_from_op_address` accepts.
  inline bool pubkey_fits(opp::types::ChainKind chain, const std::vector<char>& bytes) {
     return public_key_from_op_address(chain, bytes).has_value();
  }

  class [[sysio::contract("sysio.authex")]] authex : public contract {
    public:
    using contract::contract;
    using bytes = std::vector<char>;

    /**
     * @brief Verify and create a one-to-one link between a WIRE account and an external-chain key.
     *
     * A successful link derives its canonical native address and inline-sends
     * `sysio.dclaim::linkswept` to move matching pre-link rewards. The user link is atomic with that
     * sweep: if sysio.dclaim is missing, non-privileged, or rejects the inline action, the link is
     * rolled back so the user can submit a fresh retry after bootstrap.
     * EVM links require an EM key and EM signature; SVM links require an ED key. The key signs the
     * link message's digest as the WIRE message text of docs/key-formats.md. The signature is the
     * proof that the key can sign, so a key with no private key (an all-zero or other small-order
     * ED key, or EM bytes off the curve) fails proof verification and is never inserted.
     * Duplicate-key detection uses the verified recovered key.
     *
     * @param chain_kind The chain kind from `opp::types::ChainKind`
     *                   (CHAIN_KIND_EVM / CHAIN_KIND_SVM).
     *                   Wire-side legacy `fc::crypto::chain_kind_t` is host-only.
     *                   TODO @jglanz: SUI variant removed in the data-model refactor; revisit when
     *                   SUI outpost is added.
     * @param account   The WIRE account name of the user which the address is being linked to.
     * @param sig        A valid signature for the target chain converted to Wire's standard.
     * @param pub_key     The external chain's public key in Wire format.
     * @param nonce      A nonce, timestamp in ms. Will reject if the nonce is more than 10 minutes old.
     * @return [[sysio::action]] void
     */
    [[sysio::action]] void createlink(
        const opp::types::ChainKind chain_kind,
        const sysio::name &account,
        const sysio::signature &sig,
        const sysio::public_key &pub_key,
        const uint64_t nonce);

    /**
     * Record an EVM public-key link WITHOUT signature verification -- the trusted, depot-only
     * counterpart to createlink. The OPP NodeOwnerRegistration dispatch has already established (via
     * the deposit attestation, whose key the Ethereum outpost bound to the depositing sender) that
     * `pub_key` belongs to `account`, so this skips createlink's signature/nonce checks and inserts
     * the link.
     * `require_auth(get_self())`; idempotent and non-throwing so the trust-OPP depot dispatch is
     * never aborted. Only an EVM link with an EM key that is a secp256k1 curve point is recorded;
     * anything else -- every SVM link, a key of another curve, or EM bytes off the curve -- is
     * silently ignored before insertion or sweeping. SVM links exist only through createlink.
     * The trusted caller supplies the 20-byte address derived from the verified depositor key.
     * The first link becomes the permanent funding destination. Any DClaim sweep uses that
     * destination, including a retry or later node-owner link. A missing or non-privileged
     * sysio.dclaim deployment skips the inline sweep.
     *
     * Unlike createlink, this does NOT enforce a unique `pub_key`: one external wallet may hold
     * several WireNodes NFTs and back several Wire accounts, so one ETH key -> many accounts is
     * permitted here. Idempotency is per (account, chain kind) via the `bynamechain` index.
     *
     * @param account    The WIRE account to link.
     * @param chain_kind The external chain kind (opp::types::ChainKind).
     * @param pub_key        The external chain's public key, Wire format.
     * @param native_address Raw external-chain address used to find unmapped DClaim rewards.
     */
    [[sysio::action]] void recordlink(
        const name& account,
        const opp::types::ChainKind chain_kind,
        const sysio::public_key& pub_key,
        const bytes& native_address);

    // ----- Tables (public so sister contracts can read via cross-contract kv::table reads) -----

    struct links_key {
      uint64_t key;
      SYSLIB_SERIALIZE(links_key, (key))
    };

    /**
     * @brief The links table stores the mapping between the WIRE account name and their external chain identity. SCOPE: Default
     *
     * An account has at most one AuthX link per chain kind, and all outposts of that kind share the
     * linked identity. EVM batch rosters use the signer reserved for each outpost, which can differ
     * from the linked key.
     *
     * `sysio.epoch::advance` copies an operator's rows into the OPERATORS roster each outpost seats
     * signers from, except the EVM row on an EVM outpost, which takes that reserved signer instead. So
     * every stored key must be one that can sign: an SVM row exists only after createlink verified an
     * ed25519 signature by its key, and an EVM row holds either the key createlink recovered from a
     * signature or, through recordlink, a validated secp256k1 point from a node-owner deposit.
     */
    struct [[sysio::table("links")]] links_s {
      uint64_t key;
      name username;                          // Wire account name of the user
      opp::types::ChainKind chain_kind;       // The external chain kind (proto-canonical)
      public_key pub_key;                     // External chain's Public key in PUB_XX_ format.

      uint128_t by_namechain() const { return to_namechain_key(username, chain_kind); }
      uint64_t by_name() const { return username.value; }
      checksum256 by_pub_key() const {
        return pubkey_to_checksum256(pub_key);
      }
      uint64_t by_chain() const {
        return static_cast<uint64_t>(magic_enum::enum_integer(chain_kind));
      }

      SYSLIB_SERIALIZE(links_s, (key)(username)(chain_kind)(pub_key))
    };

    using links_t = kv::table<"links"_n, links_key, links_s,
        kv::index<"bynamechain"_n, const_mem_fun<links_s, uint128_t, &links_s::by_namechain>>,
        kv::index<"byname"_n, const_mem_fun<links_s, uint64_t, &links_s::by_name>>,
        kv::index<"bypubkey"_n, const_mem_fun<links_s, checksum256, &links_s::by_pub_key>>,
        kv::index<"bychain"_n, const_mem_fun<links_s, uint64_t, &links_s::by_chain>>
    >;

    struct funding_key {
      checksum256 pubkey_hash;
      SYSLIB_SERIALIZE(funding_key, (pubkey_hash))
    };

    /// The first WIRE account bound to this Ethereum key. A node-owner link
    /// can share the key, but wallet-addressed credits always use this row.
    struct [[sysio::table("funding")]] funding_row {
      checksum256 pubkey_hash;
      checksum256 address_hash;
      name account;

      checksum256 by_address() const { return address_hash; }

      SYSLIB_SERIALIZE(funding_row, (pubkey_hash)(address_hash)(account))
    };

    using funding_t = kv::table<"funding"_n, funding_key, funding_row,
        kv::index<"byaddress"_n, const_mem_fun<funding_row, checksum256, &funding_row::by_address>>>;

    static name funding_account_by_address(name contract, const bytes& address) {
      if (address.size() != opp::evm_address_size) return {};
      funding_t funding(contract);
      auto by_address = funding.get_index<"byaddress"_n>();
      auto it = by_address.find(sha256(address.data(), address.size()));
      return it == by_address.end() ? name{} : it->account;
    }

    static name funding_account_by_key(name contract, opp::types::ChainKind chain, const bytes& key) {
      const auto pk = public_key_from_op_address(chain, key);
      if (!pk) return {};
      const auto hash = pubkey_to_checksum256(*pk);
      if (chain == opp::types::ChainKind::CHAIN_KIND_EVM) {
        const auto primary = funding_t(contract).try_get(funding_key{hash});
        return primary ? primary->account : name{};
      }
      links_t links(contract);
      auto by_pubkey = links.get_index<"bypubkey"_n>();
      auto it = by_pubkey.find(hash);
      return it == by_pubkey.end() ? name{} : it->username;
    }

    private:
    // ----- Helper methods -----

    /**
     * @brief Given the compressed key and type of key, returns the checksum. Mimic's eosjs-ecc's ripemd160.
     *
     * @param data The compressed key.
     * @param extra The curve identifier, e.g. K1, R1, EM.
     * @return std::array<uint8_t, 4> The checksum of the given compressed key.
     */
    static std::array<uint8_t, 4> digestSuffixRipemd160(const std::array<char, 33> &data, const std::string &extra);
  };
}
