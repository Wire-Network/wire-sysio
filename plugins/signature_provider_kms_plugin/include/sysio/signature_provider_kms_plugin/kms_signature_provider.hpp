#pragma once

/**
 * AWS KMS-backed signature provider -- provider machinery of `signature_provider_kms_plugin`, installed at
 * `sysio/signature_provider_kms_plugin/kms_signature_provider.hpp`.
 *
 * This implements the `KMS:<key-ref>` spec grammar -- a third form alongside the built-in `KEY:` and `KIOD:` -- where
 * the signing key never leaves AWS. The manager plugin never links this code, so it carries no compile-time dependency
 * on the AWS SDK; `KMS:` support is enabled per binary+config with `plugin = sysio::signature_provider_kms_plugin`
 * (nodeop links the plugin; enablement is the operator's choice). A host application that does not use the plugin can
 * instead link this code and call
 *   plugin.register_spec_handler("KMS", &sysio::sigprov::kms::create_kms_provider);
 * from `main()` before `app().initialize(...)`.
 *
 * A secp256k1 KMS key (`ECC_SECG_P256K1`) backs an Ethereum key (`chain_key_type_ethereum`) or a WIRE K1 key
 * (`chain_key_type_wire` with a `PUB_K1_` public key). An Ed25519 KMS key (`ECC_NIST_EDWARDS25519`) backs a Solana key
 * (`chain_key_type_solana`).
 *
 * The lower-level helpers (`parse_kms_spec`, `der_to_compact`, `recover_v`, `der_to_eth_signature`,
 * `der_to_wire_k1_signature`, `spki_der_to_public_key`, `spki_der_to_ed25519_public_key`, `throw_kms_error`,
 * `make_kms_signature_provider`) are exposed both because they are well-defined operations on
 * KMS-shaped data and so the test suite can exercise them directly without going through the plugin.
 */

#include <sysio/signature_provider_manager_plugin/signature_provider_manager_plugin.hpp>

#include <fc/crypto/chain_types_reflect.hpp>
#include <fc/crypto/elliptic.hpp>
#include <fc/crypto/elliptic_ed.hpp>
#include <fc/crypto/elliptic_em.hpp>
#include <fc/crypto/keccak256.hpp>
#include <fc/crypto/public_key.hpp>
#include <fc/crypto/signature_provider.hpp>

#include <array>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

/**
 * Forward declarations for the AWS SDK types named in this header's function
 * signatures. The full `<aws/kms/...>` headers pull in a large dependency
 * tree; declaring these types opaquely keeps that tree out of every
 * translation unit that includes this header only for `parse_kms_spec` /
 * `make_kms_signature_provider` -- notably `signature_provider_manager_plugin.cpp`,
 * which uses no AWS type at all. The full AWS headers are included only where
 * the complete types are actually needed: `kms_signature_provider.cpp` and the
 * plugin's test translation unit.
 *
 * `KMSClient` is named only as `std::shared_ptr<KMSClient>` and `AWSError`
 * only behind a reference, so an incomplete type suffices for the declarations
 * below. This couples the header to the AWS SDK's (very stable) declaration of
 * these names; the SDK ships no forward-declaration header of its own.
 */
namespace Aws {
namespace KMS {
   class KMSClient;
   enum class KMSErrors;
} // namespace KMS
namespace Client {
   template<typename ERROR_TYPE> class AWSError;
} // namespace Client
} // namespace Aws

namespace sysio::sigprov::kms {

/**
 * @brief Parsed KMS key reference.
 *
 * `region` selects the regional `KMSClient`; empty means the spec omitted it, and the client region resolves
 * from the environment (env vars -> shared config -> IMDS on AWS compute; see
 * `sigprov::aws::resolve_default_region`). `key_id` is handed verbatim to the `KeyId` field of KMS `Sign` /
 * `GetPublicKey`.
 *
 * AWS KMS accepts four `KeyId` forms -- a bare key id, a key ARN, an alias
 * name (`alias/<name>`), or an alias ARN -- but NOT the bare `key/<uuid>`
 * tail of an ARN. Accordingly:
 *   - For an ARN spec, `key_id` is the full ARN, unmodified. Keeping the ARN
 *     intact preserves the account id; stripping an alias ARN down to the
 *     bare `alias/<name>` would resolve the alias in the *caller's* account
 *     and could silently bind a same-named alias for a different key.
 *   - For the shorthand `<region>:<key-id-or-alias>` and region-less
 *     `<key-id-or-alias>` specs, `key_id` is the bare key id or
 *     `alias/<name>` the operator supplied; those forms deliberately resolve
 *     within the caller's own account.
 */
struct kms_key_ref {
   std::string region;
   std::string key_id;
};

/**
 * @brief Parse the body of a `KMS:` provider spec (everything after `KMS:`).
 *
 * Accepted forms:
 *   - Full ARN: `arn:aws:kms:<region>:<account>:(key|alias)/<id>`
 *     Region is taken from the ARN's region segment; `key_id` is the full ARN
 *     itself, passed to KMS verbatim so the account id is preserved.
 *   - Shorthand: `<region>:<key-id-or-alias>`
 *     Region is the leading token; everything after the first `:` is `key_id`.
 *   - Region-less: `<key-id-or-alias>` (no `:` anywhere)
 *     `region` parses as empty, and the client region resolves from the
 *     environment when the provider is created: `AWS_DEFAULT_REGION` /
 *     `AWS_REGION`, then the shared-config profile, then IMDS on AWS compute
 *     (see `sigprov::aws::resolve_default_region`). Resolution never falls
 *     back silently -- when nothing resolves, provider creation throws at
 *     boot rather than signing against a region the operator didn't choose.
 *
 * Because a KMS key id or alias name can never contain `:`, a colon always
 * marks an explicit region: a colon-bearing spec whose leading token is not
 * shaped like an AWS region is rejected as malformed, and a bare token that
 * IS shaped like a region is rejected as the likely "region without key id"
 * typo.
 *
 * @param spec_data the spec body, e.g. `us-east-1:alias/wire-cranker-eth-01`
 *                  or `alias/wire-cranker-eth-01`
 * @throws sysio::chain::plugin_config_exception if the form is empty or
 *         malformed
 * @return parsed `kms_key_ref` ready to hand to the AWS SDK
 */
kms_key_ref parse_kms_spec(std::string_view spec_data);

/**
 * @brief Decode a DER-encoded ECDSA signature into 64-byte compact `r || s`.
 *
 * AWS KMS returns ECDSA signatures in ASN.1 DER (`30 ll 02 lr <r> 02 ls <s>`),
 * with `r` and `s` zero-padded by one byte when their MSB is set. This helper
 * normalises any such variation to a fixed-width 32-byte big-endian r/s pair.
 *
 * @param der DER-encoded signature bytes (typically 70-72 bytes)
 * @throws sysio::chain::plugin_config_exception on malformed DER
 * @return 64 bytes `[ r[32] | s[32] ]`
 */
std::array<unsigned char, 64> der_to_compact(std::span<const unsigned char> der);

/**
 * @brief Force `s` into the low half of the secp256k1 curve order (EIP-2).
 *
 * Ethereum (EIP-2) and Bitcoin (BIP-62) reject signatures with `s` in the upper
 * half of the curve order to remove malleability. KMS does not enforce low-S,
 * so we normalise on the way out.
 *
 * @param compact 64-byte `[ r | s ]` to be normalised in place
 * @return true if `s` was high and got flipped, false if it was already low
 */
bool normalise_low_s(std::array<unsigned char, 64>& compact);

/**
 * @brief Find the `recovery_id in {0, 1}` that recovers `expected` from `compact`.
 *
 * KMS does not return a recovery byte. We derive it locally by trying both
 * parities, recovering the candidate public key, and comparing to the pubkey
 * pinned in the spec.
 *
 * The digest is whatever 32 bytes were actually signed by the underlying
 * ECDSA primitive. For Ethereum that is `keccak-256(rlp(tx))`; for any
 * other secp256k1 path it is whatever the caller hashed. The recovery
 * routine treats the bytes as opaque, so the helper takes a generic
 * fixed-size span rather than a typed digest wrapper.
 *
 * @param compact 64-byte `[ r | s ]` (must already be low-S)
 * @param digest the 32-byte digest the signature was produced over
 * @param expected the public key the signer is supposed to control
 * @throws sysio::chain::plugin_config_exception if neither parity recovers `expected`
 * @return `recovery_id` in {0, 1} (Ethereum's `v` byte is `27 + recovery_id`)
 */
unsigned char recover_v(const std::array<unsigned char, 64>& compact,
                        std::span<const std::uint8_t, 32>    digest,
                        const fc::em::public_key&            expected);

/**
 * @brief End-to-end: DER -> low-S compact + recovered v -> 65-byte Ethereum sig.
 *
 * Wraps `der_to_compact` + `normalise_low_s` + `recover_v` and packs the
 * result as `[ r | s | (27 + recovery_id) ]`, the format consumed by
 * `fc::em::compact_signature` and ethereum-style transaction signing paths.
 *
 * @param der DER-encoded ECDSA signature returned from KMS::Sign
 * @param digest 32-byte digest that was passed to KMS as `MessageType=DIGEST`
 * @param expected_pubkey pubkey from the provider spec, validated against `KMSClient::GetPublicKey`
 * @return ready-to-use 65-byte recoverable signature
 */
fc::em::compact_signature der_to_eth_signature(
   std::span<const unsigned char>      der,
   std::span<const std::uint8_t, 32>   digest,
   const fc::em::public_key&           expected_pubkey);

/**
 * @brief End-to-end: DER -> low-S compact + recovered id -> 65-byte WIRE K1 sig.
 *
 * The WIRE K1 counterpart of `der_to_eth_signature`: same decode, low-S normalisation and recovery, packed as
 * `[ (fc::ecc::compact_signature_compressed_header + recovery_id) | r | s ]`, the `fc::ecc::compact_signature`
 * layout `fc::ecc::private_key::sign_compact` produces.
 *
 * @param der DER-encoded ECDSA signature returned from KMS::Sign
 * @param digest 32-byte digest that was passed to KMS as `MessageType=DIGEST`
 * @param expected_pubkey the K1 key's secp256k1 point, validated against `KMSClient::GetPublicKey`
 * @throws sysio::chain::plugin_config_exception on malformed DER or if neither parity recovers `expected_pubkey`
 * @return 65-byte recoverable signature for an `fc::ecc::signature_shim`
 */
fc::ecc::compact_signature der_to_wire_k1_signature(
   std::span<const unsigned char>      der,
   std::span<const std::uint8_t, 32>   digest,
   const fc::em::public_key&           expected_pubkey);

/**
 * @brief Decode an X.509 SubjectPublicKeyInfo (DER) into a secp256k1 public key.
 *
 * AWS KMS `GetPublicKey` returns the public key as a DER-encoded
 * SubjectPublicKeyInfo (RFC 5280 section 4.1): an outer `SEQUENCE` wrapping an
 * `AlgorithmIdentifier` and a `BIT STRING`. This helper walks that structure,
 * verifies the algorithm is `id-ecPublicKey` over the `secp256k1` named curve,
 * and lifts the trailing uncompressed `0x04 || X || Y` point into an
 * `fc::em::public_key`. It backs the KMS public-key pinning check.
 *
 * Because DER is a canonical encoding, the walk is an exact parse rather than a
 * heuristic: anything that is not a well-formed secp256k1 SPKI is rejected.
 *
 * @param spki_der DER bytes of the SubjectPublicKeyInfo (88 bytes for a
 *        well-formed uncompressed secp256k1 key)
 * @throws sysio::chain::plugin_config_exception if the DER is malformed, the
 *         algorithm or curve is not secp256k1, or the EC point is not a valid
 *         uncompressed secp256k1 public key
 * @return the decoded public key
 */
fc::em::public_key spki_der_to_public_key(std::span<const unsigned char> spki_der);

/**
 * @brief Decode an X.509 SubjectPublicKeyInfo (DER) into an Ed25519 public key.
 *
 * The Ed25519 counterpart of `spki_der_to_public_key`, for an `ECC_NIST_EDWARDS25519` KMS key: the algorithm must be
 * id-Ed25519 (`1.3.101.112`) with no parameters, and the key exactly 32 bytes (RFC 8410).
 *
 * @param spki_der DER bytes of the SubjectPublicKeyInfo (44 bytes for an Ed25519 key)
 * @throws sysio::chain::plugin_config_exception if the DER is malformed or the key is not Ed25519
 * @return the decoded public key
 */
fc::crypto::ed::public_key_shim spki_der_to_ed25519_public_key(std::span<const unsigned char> spki_der);

/**
 * @brief Get (or lazily create) a process-wide `KMSClient` for `region`.
 *
 * The first call from the process triggers `Aws::InitAPI`; the SDK is shut
 * down at static destruction (last-on-construct, first-off-destruct relative
 * to this cache, so any `KMSClient` shared from here is destroyed before
 * shutdown). Threadsafe; closures may keep the returned `shared_ptr` for
 * their lifetime, and multiple specs in the same region share a single
 * client (KMS API requests are stateless and the SDK's HTTP pool is
 * thread-safe).
 *
 * Construction is offline: no credential resolution, no network. Credentials
 * are looked up via the standard AWS provider chain on the first KMS API
 * call, not here. The one exception is an empty `region` (a region-less
 * spec): the effective region then resolves via
 * `sigprov::aws::resolve_default_region`, whose IMDS step may touch the
 * instance-metadata endpoint, and which throws when nothing resolves.
 *
 * @param region AWS region (e.g. `us-east-1`), or empty to use the
 *               environment-resolved default region
 * @return shared `KMSClient` configured for the effective region
 */
std::shared_ptr<Aws::KMS::KMSClient> get_kms_client(const std::string& region);

/**
 * @brief Translate a failed AWS KMS API outcome into an fc exception, split by
 *        whether the failure is transient.
 *
 * The AWS SDK classifies every deserialised error as retryable or not -- the
 * same classification its own retry strategy uses. `throw_kms_error` maps that
 * split onto two distinct exception types so a caller can react correctly:
 *
 *   - Transient (throttling, `KMSInternal`, dependency / network timeouts,
 *     service-unavailable) -> `sysio::chain::signing_transient_exception`. The
 *     operation may be retried with backoff; the credentials and key are fine.
 *   - Permanent (access denied, key not found, disabled key, invalid state,
 *     bad parameters) -> `sysio::chain::plugin_config_exception`. Retrying will
 *     not help -- the operator must fix credentials, IAM, region, or the spec.
 *
 * The two types are siblings, not parent and child, so a handler that catches
 * only `plugin_config_exception` will not silently swallow a retryable error.
 *
 * @param op short label for the failed operation (e.g. "Sign", "GetPublicKey")
 * @param key_id the KMS key id / alias / ARN tail the call targeted
 * @param err the failed outcome's AWS error
 * @throws sysio::chain::signing_transient_exception if `err` is retryable
 * @throws sysio::chain::plugin_config_exception otherwise
 */
[[noreturn]] void throw_kms_error(std::string_view op, std::string_view key_id,
                                  const Aws::Client::AWSError<Aws::KMS::KMSErrors>& err);

/**
 * @brief A KMS-backed signer: its signing closures plus its startup probe.
 *
 * `make_kms_signature_provider` returns this pair so a caller can choose to
 * validate the KMS key eagerly at startup instead of lazily on the first sign.
 * Both members share the same underlying state, so the public-key pinning
 * check runs until its first success -- cached from then on -- regardless of
 * which member triggers it.
 */
struct kms_signer {
   /// Signing closure, usable wherever `fc::crypto::sign_fn` is expected. Until
   /// the pinning check has succeeded once (whether here or via `warm_up`), a
   /// call runs that check first, and a failed check throws before any
   /// `KMS::Sign` is built; a call that passes pinning issues one `KMS::Sign`. A
   /// transient KMS failure throws
   /// `sysio::chain::signing_transient_exception` (safe to retry
   /// with backoff); a permanent one throws
   /// `sysio::chain::plugin_config_exception` (fatal -- fix the configuration).
   /// It signs what a local key of the same type signs (`fc::crypto::private_key::sign`): the digest for a
   /// WIRE K1 key, its `fc::crypto::signing_text` for an Ethereum or Ed25519 key.
   fc::crypto::sign_fn sign;

   /// Keccak-digest signing closure, set only for an Ethereum key: signs the 32 bytes as given, for Ethereum
   /// transactions. Same pinning and error classification as `sign`.
   fc::crypto::sign_keccak_fn sign_keccak;

   /// Raw-message signing closure, set only for an Ed25519 (Solana) key: one
   /// `ED25519_SHA_512` / `MessageType=RAW` Sign per message, verified against
   /// the pinned key before it is returned. Same pinning and error
   /// classification as `sign`, plus `fc::invalid_arg_exception`, before any
   /// KMS request, for a message that is empty or over 4096 bytes.
   fc::crypto::sign_raw_fn sign_raw;

   /// Eagerly run the startup probe: a single `KMS::GetPublicKey`
   /// that resolves AWS credentials, warms the client, and verifies the KMS
   /// key matches the pinned public key -- without signing. Optional; if never
   /// called, the same check happens lazily on the first `sign` or `sign_raw`. Idempotent
   /// after success -- it shares the closure's pinning guard, so once the
   /// check has succeeded no later call runs it again. A permanent
   /// misconfiguration (missing credential, bad
   /// region, absent IAM grant, mismatched key) throws
   /// `sysio::chain::plugin_config_exception`; a transient failure (throttle,
   /// timeout, `KMSInternal`) throws `sysio::chain::signing_transient_exception`
   /// and the check is left to run again on the first `sign`.
   std::function<void()> warm_up;
};

/**
 * @brief Build a KMS-backed signer (signing closures + startup probe) for a key.
 *
 * Validates `key_type` and the public-key variant, resolves the shared
 * `KMSClient` for `ref.region` via `get_kms_client`, and captures the client,
 * key id, and expected public key into the returned closure. No KMS request
 * happens here (a region-less `ref` may query IMDS to resolve its region); the
 * first KMS request occurs only when the closure -- or the returned `warm_up`
 * probe -- is invoked.
 *
 * Until a pin has succeeded, the closure performs public-key pinning before
 * signing: it calls `KMSClient::GetPublicKey`, decodes the returned X.509
 * SubjectPublicKeyInfo via `spki_der_to_public_key` (`spki_der_to_ed25519_public_key`
 * for an Ed25519 key), and asserts the KMS key's public key matches
 * `expected_pubkey`. A mismatch
 * throws `chain::plugin_config_exception` immediately -- before any billable
 * `Sign` -- so a spec that pins the wrong `<public-key>` fails fast with a
 * direct error. The first successful check is cached for the provider's
 * lifetime; a failed attempt (e.g. a transient `GetPublicKey` error) is
 * retried on the next `Sign`.
 *
 * For a secp256k1 key, each invocation that passes pinning sends an `ECDSA_SHA_256` `Sign` request
 * with `MessageType=DIGEST` so KMS signs the 32-byte digest as-is rather than
 * re-hashing it. (Why `ECDSA_SHA_256` does not imply a second hash is the
 * subtle part; the signing-closure implementation in the `.cpp` carries that
 * full wire-format rationale as the single source of truth, so it is not
 * restated here.) It then decodes KMS's DER signature, normalises it to low-S,
 * recovers the recovery id by trying both parities and matching against
 * `expected_pubkey`, and returns a 65-byte compact signature: an Ethereum
 * signature (`der_to_eth_signature`) for `chain_key_type_ethereum`, a WIRE K1
 * signature (`der_to_wire_k1_signature`) for `chain_key_type_wire`. If neither
 * parity recovers to the expected key the call throws
 * `chain::plugin_config_exception`; once pinning has passed this is a
 * defence-in-depth check that should never fire.
 *
 * A failed `Sign` or `GetPublicKey` call is classified by retryability: a
 * transient failure (throttle, `KMSInternal`, timeout) throws
 * `chain::signing_transient_exception` and may be retried with backoff; a
 * permanent one throws `chain::plugin_config_exception`. See `throw_kms_error`.
 *
 * For an Ed25519 key, `kms_signer::sign_raw` signs whole messages with `ED25519_SHA_512` and verifies each
 * signature against `expected_pubkey`, and `sign` signs a digest's `fc::crypto::signing_text`
 * through it; see those members. A message that is empty or over 4096 bytes throws `fc::invalid_arg_exception`
 * before any KMS request.
 *
 * Supported pairs are `chain_key_type_ethereum` with an `fc::em::public_key_shim`, `chain_key_type_wire` with an
 * `fc::ecc::public_key_shim` (K1), and `chain_key_type_solana` with an `fc::crypto::ed::public_key_shim`. An Ethereum
 * or Solana key type with any other variant raises `chain::plugin_config_exception`; any other key type, or a WIRE
 * key that is not K1, raises `chain::pending_impl_exception`. Both are raised before the client is resolved.
 *
 * @param ref parsed `(region, key_id)` pair
 * @param key_type chain key type: `chain_key_type_ethereum`, `chain_key_type_wire` or `chain_key_type_solana`
 * @param expected_pubkey public key the operator pinned in the spec; checked
 *        against `GetPublicKey` until pinning first passes, then checked against
 *        each signature KMS produces (secp256k1 recovery, or an Ed25519 verify)
 * @return a `kms_signer` bundling the signing closure and the startup probe
 */
kms_signer make_kms_signature_provider(
   const kms_key_ref&            ref,
   fc::crypto::chain_key_type_t  key_type,
   const fc::crypto::public_key& expected_pubkey);

/**
 * @brief Build a KMS-backed signer that signs through `client`.
 *
 * Identical to the `kms_key_ref` overload, except that it uses the given client instead of the per-region cache.
 * A host can supply its own configured client this way, and tests can substitute a `KMSClient` double.
 *
 * @param client client every `GetPublicKey` / `Sign` call goes through; must not be null
 * @param key_id `KeyId` handed to KMS, in any form `kms_key_ref::key_id` documents
 * @param key_type chain key type: `chain_key_type_ethereum`, `chain_key_type_wire` or `chain_key_type_solana`
 * @param expected_pubkey public key the operator pinned in the spec
 * @throws sysio::chain::plugin_config_exception if `client` is null, or as the `kms_key_ref` overload
 * @throws sysio::chain::pending_impl_exception as the `kms_key_ref` overload
 * @return a `kms_signer` bundling the signing closure and the startup probe
 */
kms_signer make_kms_signature_provider(
   std::shared_ptr<Aws::KMS::KMSClient> client,
   std::string                          key_id,
   fc::crypto::chain_key_type_t         key_type,
   const fc::crypto::public_key&        expected_pubkey);

/**
 * @brief Adapter that fits `signature_provider_manager_plugin`'s
 *        `sysio::spec_handler` signature.
 *
 * Parses `spec_data` with `parse_kms_spec`, builds a `kms_signer` with
 * `make_kms_signature_provider`, and packages the closures into a
 * `sysio::provider_spec_result` whose `startup_probe` is the `warm_up`
 * callback. Suitable for direct registration:
 *
 *   plugin.register_spec_handler("KMS", &sysio::sigprov::kms::create_kms_provider);
 *
 * @param key_type     chain key type from the surrounding spec
 * @param expected_pub public key from the surrounding spec
 * @param spec_data    the spec body after `KMS:`
 * @throws sysio::chain::plugin_config_exception on malformed spec or
 *         key-type / pubkey mismatch
 * @throws sysio::chain::pending_impl_exception if the chain key type is not `chain_key_type_ethereum`,
 *         `chain_key_type_wire` or `chain_key_type_solana`, or a WIRE key is not K1
 * @return packaged result ready to install in the plugin's registry
 */
sysio::provider_spec_result create_kms_provider(
   fc::crypto::chain_key_type_t  key_type,
   const fc::crypto::public_key& expected_pub,
   std::string_view              spec_data);

} // namespace sysio::sigprov::kms
