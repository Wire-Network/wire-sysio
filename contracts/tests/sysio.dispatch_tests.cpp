/// Cross-contract dispatch tests for accepted OPP envelopes: LIQ intake,
/// node-owner registration, source binding, and inert retired payloads.

#include <boost/test/unit_test.hpp>
#include <sysio/testing/tester.hpp>
#include <sysio/chain/abi_serializer.hpp>
#include <sysio/chain/authority.hpp>
#include <sysio/chain/authorization_manager.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <sysio/chain/permission_object.hpp>
#include <sysio/chain/wast_to_wasm.hpp>
#include <sysio/opp/opp.hpp>
#include <sysio/opp/opp.pb.h>
#include <sysio/opp/attestations/attestations.pb.h>
#include <sysio/opp/types/types.pb.h>

#include <fc/variant_object.hpp>
#include <fc/slug_name.hpp>
#include <fc/crypto/hex.hpp>
#include <fc/crypto/keccak256.hpp>
#include <fc/crypto/elliptic_em.hpp>
#include <fc/crypto/elliptic_ed.hpp>
#include <fc/crypto/private_key.hpp>
#include <fc/crypto/public_key.hpp>
#include <fc/crypto/signature.hpp>
#include <fc/crypto/ethereum/ethereum_types.hpp>
#include <magic_enum/magic_enum.hpp>

#include <boost/endian/conversion.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <iterator>
#include <limits>
#include <map>
#include <sstream>

#include "contracts.hpp"
#include "external_chain_simulator.hpp"
#include "contract_test_support.hpp"
#include "test_symbol.hpp"
// Canonical-encoding + header-derivation oracle: inbound envelopes must carry
// spec-derived semantic headers or apply_consensus drops them before dispatch.
#include "opp_envelope_oracle.hpp"

using namespace sysio::testing;
using namespace sysio;
using namespace sysio::chain;
using namespace sysio::opp::types;

using mvo = fc::mutable_variant_object;
using sysio_system::test_support::codename_mvo;
using sysio_system::test_support::sign_createlink;

namespace {


/// The outpost custody a SyndicateLIQ or LIQYield fixture carries by default: the whole asset range, at
/// or above any outstanding shadow a dispatch test can reach.
constexpr uint64_t CUSTODY_COVERING_ANY_SUPPLY = static_cast<uint64_t>(sysio::chain::asset::max_amount);

/// One attestation of an envelope under construction: its type and its encoded payload.
using typed_attestation = std::pair<sysio::opp::types::AttestationType, std::string>;

/// Epoch and message timestamp, in milliseconds, of every envelope these encoders build.
constexpr uint64_t ENVELOPE_TIMESTAMP_MS = 1'775'612'516'983ULL;

/// Message payload format of every active OPP emitter.
constexpr uint32_t MESSAGE_PAYLOAD_VERSION = 1;

/// Serialize `env` to the bytes `deliver` takes.
std::vector<char> serialize_envelope(const sysio::opp::Envelope& env) {
   std::vector<char> out(env.ByteSizeLong());
   env.SerializeToArray(out.data(), static_cast<int>(out.size()));
   return out;
}

/// Encode an Envelope wrapping `attestations` in order, each with its own type — the
/// general form the single-type encoders below delegate to. Used to fit several
/// attestations into a single delivery, since the depot deduplicates
/// per-(batch_op, outpost, epoch) — a second `deliver` from the same batch op in the
/// same epoch reverts as a duplicate.
/// Later epochs supply the accepted envelope digest and message ID to continue both inbound chains.
std::vector<char> encode_envelope_with_mixed_attestations(
   uint32_t epoch_index,
   const std::vector<typed_attestation>& attestations,
   const std::string& previous_envelope_hash = {},
   const std::string& previous_message_id = {},
   const std::vector<int32_t>& unknown_types = {})
{
   sysio::opp::Envelope env;
   env.set_epoch_index(epoch_index);
   env.set_epoch_envelope_index(1);
   env.set_epoch_timestamp(ENVELOPE_TIMESTAMP_MS);
   env.set_previous_envelope_hash(previous_envelope_hash);

   auto* msg     = env.add_messages();
   auto* payload = msg->mutable_payload();
   payload->set_version(MESSAGE_PAYLOAD_VERSION);
   // Open protobuf enums retain raw wire discriminants, including undeclared values.
   constexpr auto type_field = "type";
   for (const auto raw_type : unknown_types) {
      auto* att = payload->add_attestations();
      att->GetReflection()->SetEnumValue(att, att->GetDescriptor()->FindFieldByName(type_field), raw_type);
      att->set_data(std::string(1, '\x0a'));
      att->set_data_size(1);
   }
   for (const auto& [att_type, att_data] : attestations) {
      auto* att = payload->add_attestations();
      att->set_type(att_type);
      att->set_data(att_data);
      att->set_data_size(static_cast<uint32_t>(att_data.size()));
   }

   oracle::finalize_header(*env.mutable_messages(0), previous_message_id, ENVELOPE_TIMESTAMP_MS);

   return serialize_envelope(env);
}

/// Encode an Envelope carrying each of `att_datas` as its own message of one `att_type` attestation, the
/// messages chained in order from `previous_message_id`. This is the shape the Ethereum outpost sends:
/// each `syndicate()` and each `commitNode()` is one message, and the envelope is a run of them.
std::vector<char> encode_envelope_with_message_per_attestation(
   uint32_t epoch_index,
   sysio::opp::types::AttestationType att_type,
   const std::vector<std::string>& att_datas,
   const std::string& previous_envelope_hash = {},
   const std::string& previous_message_id = {})
{
   sysio::opp::Envelope env;
   env.set_epoch_index(epoch_index);
   env.set_epoch_envelope_index(1);
   env.set_epoch_timestamp(ENVELOPE_TIMESTAMP_MS);
   env.set_previous_envelope_hash(previous_envelope_hash);

   std::string previous = previous_message_id;
   for (const auto& att_data : att_datas) {
      auto* msg = env.add_messages();
      auto* payload = msg->mutable_payload();
      payload->set_version(MESSAGE_PAYLOAD_VERSION);
      auto* att = payload->add_attestations();
      att->set_type(att_type);
      att->set_data(att_data);
      att->set_data_size(static_cast<uint32_t>(att_data.size()));
      oracle::finalize_header(*msg, previous, ENVELOPE_TIMESTAMP_MS);
      previous = msg->header().message_id();
   }
   return serialize_envelope(env);
}

/// Encode an Envelope wrapping N attestations of the same type.
std::vector<char> encode_envelope_with_attestations(
   uint32_t epoch_index,
   sysio::opp::types::AttestationType att_type,
   const std::vector<std::string>& att_datas,
   const std::string& previous_envelope_hash = {},
   const std::string& previous_message_id = {})
{
   std::vector<typed_attestation> attestations;
   attestations.reserve(att_datas.size());
   for (const auto& d : att_datas) attestations.emplace_back(att_type, d);
   return encode_envelope_with_mixed_attestations(
      epoch_index, attestations, previous_envelope_hash, previous_message_id);
}

/// Encode an Envelope wrapping a single attestation.
std::vector<char> encode_envelope_with_one_attestation(
   uint32_t epoch_index,
   sysio::opp::types::AttestationType att_type,
   const std::string& att_data)
{
   return encode_envelope_with_attestations(epoch_index, att_type, {att_data});
}

using sysio_system::test_support::envelope_limits::MAX_ENVELOPE_ATTESTATIONS;
using sysio_system::test_support::envelope_limits::MAX_ENVELOPE_BYTES;

/// Letters a generated account name may use: `a` to `z`.
constexpr size_t NAME_LETTERS = 26;

/// The `index`-th of a run of distinct twelve-character account names, the longest a node-owner claim of
/// tier 2 or 3 takes and BAR sends: a ten-character stem and two letters, so the run holds 26 x 26 names.
name twelve_character_name(size_t index) {
   constexpr std::string_view stem = "registrant";
   BOOST_REQUIRE_LT(index, NAME_LETTERS * NAME_LETTERS);
   std::string text{stem};
   text += static_cast<char>('a' + index / NAME_LETTERS);
   text += static_cast<char>('a' + index % NAME_LETTERS);
   return name{text};
}

/// Encode a decodable envelope whose serialised size is EXACTLY `target_bytes`, padded with a
/// single OPERATORS attestation (an outbound-only roster echo that dispatch drops with no
/// value-bearing effect). Probe once with `target_bytes` of padding to measure the fixed protobuf
/// overhead, then rebuild with the pad shrunk by that overhead: at sizes near the 32 KiB envelope cap every nested length
/// prefix and the `data_size` varint sit in the same 3-byte width band (16 KiB .. 2 MiB), so the
/// second pass lands exactly on target — the final REQUIRE pins it.
std::vector<char> encode_envelope_padded_to(uint32_t epoch_index, size_t target_bytes) {
   auto probe = encode_envelope_with_one_attestation(
      epoch_index, sysio::opp::types::ATTESTATION_TYPE_OPERATORS, std::string(target_bytes, 'x'));
   BOOST_REQUIRE_GT(probe.size(), target_bytes);
   const size_t overhead = probe.size() - target_bytes;
   auto padded = encode_envelope_with_one_attestation(
      epoch_index, sysio::opp::types::ATTESTATION_TYPE_OPERATORS,
      std::string(target_bytes - overhead, 'x'));
   BOOST_REQUIRE_EQUAL(target_bytes, padded.size());
   return padded;
}

/// Extract the raw 33-byte compressed pubkey from an EM `public_key`.
std::vector<char> em_pubkey_bytes(const fc::crypto::public_key& pk) {
   const auto& shim = pk.get<fc::em::public_key_shim>();
   auto compressed = shim.serialize();  // std::array<char, 33>
   return std::vector<char>(compressed.begin(), compressed.end());
}

/// Extract the 65-byte uncompressed EVM key emitted by BAR for NodeOwnerRegistration.
std::vector<char> em_uncompressed_pubkey_bytes(const fc::crypto::public_key& pk) {
   const auto& shim = pk.get<fc::em::public_key_shim>();
   auto uncompressed = shim.unwrapped().serialize_uncompressed();
   return std::vector<char>(uncompressed.begin(), uncompressed.end());
}

/// Encode an OperatorAction attestation payload (schema).
/// `chain_code` and `amount.token_code` are slug_name-packed uint64 values.
std::string encode_operator_action(
   sysio::opp::attestations::OperatorAction_ActionType action_type,
   sysio::opp::types::ChainKind op_address_chain,
   const std::vector<char>& op_pubkey_bytes,
   uint64_t chain_code_v,
   uint64_t token_code_v,
   int64_t amount)
{
   sysio::opp::attestations::OperatorAction oa;
   oa.set_action_type(action_type);

   auto* op_address = oa.mutable_op_address();
   op_address->set_kind(op_address_chain);
   op_address->set_address(op_pubkey_bytes.data(), op_pubkey_bytes.size());

   oa.set_chain_code(chain_code_v);

   auto* amt = oa.mutable_amount();
   amt->set_token_code(token_code_v);
   amt->set_amount(amount);

   std::string out;
   oa.SerializeToString(&out);
   return out;
}

/// Extract the raw 33-byte compressed point from a K1 `public_key` (no variant-index prefix) --
/// the form `WireKey.key` carries for a `WIRE_KEY_TYPE_K1` key. fc packs a K1 public_key as
/// [1-byte variant index 0][33-byte point]; strip the index byte.
std::vector<char> k1_pubkey_bytes(const fc::crypto::public_key& pk) {
   auto packed = fc::raw::pack(pk);
   BOOST_REQUIRE_EQUAL(packed.size(), 34u);   // index(1) + compressed point(33)
   return std::vector<char>(packed.begin() + 1, packed.end());
}

/// Encode a NodeOwnerRegistration attestation payload: the Wire account name + tier, the new
/// account's owner/active key as a `WireKey` (key_type + raw bytes), and the depositor's ETH key.
/// Leaves `actor.kind` unset because the exact source-outpost binding proves the chain and actor is
/// metadata only; `actor.address` remains populated so tests can prove it is not trusted as identity.
std::string encode_node_owner_registration(
   const std::string& account,
   uint32_t tier,
   sysio::opp::types::WireKeyType wire_key_type,
   const std::vector<char>& wire_key_bytes,
   const std::vector<char>& eth_pubkey_bytes,
   const std::vector<uint8_t>& eth_address)
{
   sysio::opp::attestations::NodeOwnerRegistration reg;
   reg.mutable_account()->set_name(account);
   reg.set_tier(tier);
   reg.set_actor_pub_key(eth_pubkey_bytes.data(), eth_pubkey_bytes.size());
   auto* actor = reg.mutable_actor();
   actor->set_address(eth_address.data(), eth_address.size());
   auto* wk = reg.mutable_wire_pub_key();
   wk->set_key_type(wire_key_type);
   wk->set_key(wire_key_bytes.data(), wire_key_bytes.size());

   std::string out;
   reg.SerializeToString(&out);
   return out;
}

/// Encode a SyndicateLIQ attestation payload: the emitting outpost, the syndicating user's
/// native pubkey (kind + bytes), the liq TokenAmount, the per-outpost sequence and the outpost's
/// live custody total.
std::string encode_syndicate_liq(uint64_t chain_code_v,
                                 sysio::opp::types::ChainKind user_kind,
                                 const std::vector<char>& user_pubkey,
                                 uint64_t token_code_v, int64_t amount, uint64_t sequence,
                                 uint64_t total_syndicated = CUSTODY_COVERING_ANY_SUPPLY)
{
   sysio::opp::attestations::SyndicateLIQ synd;
   synd.set_chain_code(chain_code_v);
   auto* user = synd.mutable_user();
   user->set_kind(user_kind);
   user->set_address(user_pubkey.data(), user_pubkey.size());
   auto* amt = synd.mutable_amount();
   amt->set_token_code(token_code_v);
   amt->set_amount(amount);
   synd.set_sequence(sequence);
   synd.set_total_syndicated(total_syndicated);

   std::string out;
   synd.SerializeToString(&out);
   return out;
}

/// Encode a LIQYield attestation payload: the outpost's claimed yield in its liq token,
/// the per-outpost sequence it shares with SyndicateLIQ, the outpost epoch of the report and the
/// outpost's live custody total.
std::string encode_liq_yield(uint64_t chain_code_v, uint64_t token_code_v, int64_t amount,
                             uint64_t sequence, uint64_t epoch,
                             uint64_t total_syndicated = CUSTODY_COVERING_ANY_SUPPLY)
{
   sysio::opp::attestations::LIQYield report;
   report.set_chain_code(chain_code_v);
   auto* amt = report.mutable_amount();
   amt->set_token_code(token_code_v);
   amt->set_amount(amount);
   report.set_sequence(sequence);
   report.set_epoch(epoch);
   report.set_total_syndicated(total_syndicated);

   std::string out;
   report.SerializeToString(&out);
   return out;
}

/// Encode a DesyndicateLIQ attestation payload — a depot -> outpost type; the tests echo one
/// inbound to prove the depot drops it.
std::string encode_desyndicate_liq(uint64_t chain_code_v,
                                   sysio::opp::types::ChainKind user_kind,
                                   const std::vector<char>& user_pubkey,
                                   uint64_t token_code_v, int64_t amount, uint64_t request_id)
{
   sysio::opp::attestations::DesyndicateLIQ desynd;
   desynd.set_chain_code(chain_code_v);
   auto* user = desynd.mutable_user();
   user->set_kind(user_kind);
   user->set_address(user_pubkey.data(), user_pubkey.size());
   auto* amt = desynd.mutable_amount();
   amt->set_token_code(token_code_v);
   amt->set_amount(amount);
   desynd.set_request_id(request_id);

   std::string out;
   desynd.SerializeToString(&out);
   return out;
}

} // anonymous namespace

/// Wire layout of an `auth.msg::onlinkauth` action, the payload sysio.system once acted on.
struct onlinkauth_notification {
   name            user;
   name            permission;
   public_key_type pub_key;
};
FC_REFLECT(onlinkauth_notification, (user)(permission)(pub_key))

class sysio_dispatch_tester : public tester {
public:
   static constexpr auto MSGCH_ACCOUNT  = "sysio.msgch"_n;
   static constexpr auto OPREG_ACCOUNT  = "sysio.opreg"_n;
   static constexpr auto EPOCH_ACCOUNT  = "sysio.epoch"_n;
   static constexpr auto CHALG_ACCOUNT  = "sysio.chalg"_n;

   static constexpr auto TOKEN_ACCOUNT  = "sysio.token"_n;
   static constexpr auto AUTHEX_ACCOUNT = "sysio.authex"_n;
   static constexpr auto DCLAIM_ACCOUNT = "sysio.dclaim"_n;
   static constexpr auto CHAINS_ACCOUNT = "sysio.chains"_n;
   static constexpr auto ROA_ACCOUNT    = "sysio.roa"_n;
   static constexpr auto BATCHOP        = "batchop.a"_n;
   /// A bootstrapped batch operator serving the outpost but not seated: a spare after BATCHOP's one-operator group.
   static constexpr auto BATCHOP_NEXT   = "batchop.next"_n;
   /// Groups in the outpost's schedule: `sysio.epoch` runs one.
   static constexpr uint32_t SCHEDULE_GROUPS = 1;
   static constexpr auto UWRIT_OP       = "uwrit.alice"_n;
   /// Node-owner claim target, deliberately absent until depot dispatch.
   static constexpr auto CLAIM_ACCOUNT  = "claimacct"_n;
   static constexpr uint64_t ROA_NETWORK_GEN = 0;
   /// Termination prune delay for the suite's opreg config: ten minutes, far beyond any test's wall clock.
   static constexpr uint64_t TERMINATE_PRUNE_DELAY_MS = 10ULL * 60 * 1000;

   sysio_dispatch_tester() {
      produce_blocks(2);

      create_accounts({
         MSGCH_ACCOUNT, OPREG_ACCOUNT, EPOCH_ACCOUNT,
         CHALG_ACCOUNT, TOKEN_ACCOUNT, CHAINS_ACCOUNT,
         DCLAIM_ACCOUNT, BATCHOP, BATCHOP_NEXT, UWRIT_OP
      });
      deploy(MSGCH_ACCOUNT,  contracts::msgch_wasm(),   contracts::msgch_abi(),   msgch_abi);
      deploy(OPREG_ACCOUNT,  contracts::opreg_wasm(),   contracts::opreg_abi(),   opreg_abi);
      deploy(EPOCH_ACCOUNT,  contracts::epoch_wasm(),   contracts::epoch_abi(),   epoch_abi);
      deploy(AUTHEX_ACCOUNT, contracts::authex_wasm(),  contracts::authex_abi(),  authex_abi);
      deploy(DCLAIM_ACCOUNT, contracts::dclaim_wasm(),  contracts::dclaim_abi(),  dclaim_abi);
      deploy(CHAINS_ACCOUNT, contracts::chains_wasm(),  contracts::chains_abi(),  chains_abi);
      // sysio.roa is a genesis system account already running this build's code (active, with the
      // sysio.acct policy), so re-deploying it would fail set_exact_code. Just load its on-chain abi
      // for the kv table reads below.
      {
         const auto* roa_acct = control->find_account_metadata(ROA_ACCOUNT);
         BOOST_REQUIRE(roa_acct != nullptr);
         abi_def roa_parsed;
         BOOST_REQUIRE_EQUAL(abi_serializer::to_abi(roa_acct->abi, roa_parsed), true);
         roa_abi.set_abi(std::move(roa_parsed),
                         fixture_abi_yield_function());
      }

      // Production uses privileged system contracts and installs no cross-contract active grants.
      // deploy() already marked msgch privileged; explicitly preserve the genesis ROA privilege so
      // both msgch -> roa and roa -> authex exercise that exact authorization path.
      set_privileged(ROA_ACCOUNT);

      produce_blocks();
   }

   void deploy(name account, std::vector<uint8_t> wasm, std::vector<char> abi,
               abi_serializer& out_ser) {
      set_code(account, wasm);
      set_abi(account, abi.data());
      set_privileged(account);
      const auto* accnt = control->find_account_metadata(account);
      BOOST_REQUIRE(accnt != nullptr);
      abi_def parsed_abi;
      BOOST_REQUIRE_EQUAL(abi_serializer::to_abi(accnt->abi, parsed_abi), true);
      out_ser.set_abi(std::move(parsed_abi),
                      fixture_abi_yield_function());
   }

   action_result push(name contract, abi_serializer& ser, name signer,
                      name action_name, const fc::variant_object& data) {
      return sysio_system::test_support::push_contract_action(
         *this, contract, ser, signer, action_name, data);
   }

   /** Push one ABI-encoded action and retain its trace/console output. */
   transaction_trace_ptr push_trace(name contract, abi_serializer& ser, name signer,
                                    name action_name, const fc::variant_object& data) {
      return sysio_system::test_support::push_contract_action_trace(
         *this, contract, ser, signer, action_name, data);
   }

   std::vector<char> create_eth_authex_link(name account) {
      return create_eth_authex_link(account, fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em));
   }

   /// Link a wallet through its actual AuthEx signature and the fixture chain's current time.
   void link_wallet(name account, const fc::crypto::private_key& signer, ChainKind family) {
      constexpr uint64_t microseconds_per_millisecond = 1000;
      const uint64_t nonce = control->head().block_time().time_since_epoch().count() / microseconds_per_millisecond;
      const auto signature = sign_createlink(signer, account.to_string(), family, nonce);
      BOOST_REQUIRE_EQUAL(success(), push(AUTHEX_ACCOUNT, authex_abi, account, "createlink"_n, mvo()
         ("chain_kind", family)("account", account)("sig", signature)("pub_key", signer.get_public_key())
         ("nonce", nonce)));
   }

   /// Link `account` to the EM key behind `priv` through a user-created `createlink`.
   std::vector<char> create_eth_authex_link(name account, const fc::crypto::private_key& priv) {
      link_wallet(account, priv, ChainKind::CHAIN_KIND_EVM);
      return em_pubkey_bytes(priv.get_public_key());
   }

   void create_uwrit_op_eth_authex_link() {
      uwrit_op_eth_pubkey = create_eth_authex_link(UWRIT_OP);
   }

   /// Push `sysio.opreg::setconfig` with the dispatch-suite defaults. No role carries a collateral
   /// minimum: the batch operator is bootstrapped, and UWRIT_OP is registered only as the linked
   /// wallet whose balances the dispatch cases assert stay untouched.
   action_result opreg_setconfig() {
      return push(OPREG_ACCOUNT, opreg_abi, OPREG_ACCOUNT, "setconfig"_n, mvo()
         ("terminate_prune_delay_ms",         TERMINATE_PRUNE_DELAY_MS)
         ("terminate_max_consecutive_misses", 5)
         ("terminate_max_pct_misses_24h",     5)
         ("terminate_min_pct_samples",        20)
         ("terminate_window_ms",              uint64_t{24ULL * 60 * 60 * 1000})
         ("req_prod_collat",                  fc::variants{})
         ("req_batchop_collat",               fc::variants{})
         ("req_uw_collat",                    fc::variants{}));
   }

   // `outpost_code` / `outpost_kind` name the single bootstrapped outpost. They default to the EVM
   // "ETH" chain used by the LIQ syndication cases. The node-owner happy path passes
   // "ETHEREUM" so the source it binds against (msgch's NODE_OWNER_SRC_CHAIN) is the scheduled outpost
   // and reaches consensus; the non-EVM drop case passes an SVM "SOLANA" so its delivery also reaches
   // consensus and the drop is exercised at the source binding, not merely the consensus gate. The
   // outpost is registered before `schbatchgps`, so the batch ops are scheduled for it. The chain is
   // left at epoch 0, inside the bootstrap window: `start_dispatch_chain` runs its genesis once the
   // test's own bootstrap-window registrations are done.
   void bootstrap_for_dispatch(const std::string& outpost_code = "ETH",
                               ChainKind outpost_kind = ChainKind::CHAIN_KIND_EVM,
                               bool with_economy = true) {
      dispatch_chain = fc::slug_name{outpost_code}.value;
      BOOST_REQUIRE_EQUAL(success(), push(EPOCH_ACCOUNT, epoch_abi, EPOCH_ACCOUNT,
         "setconfig"_n, mvo()
            ("chain_code",                          outpost_code)
            ("epoch_duration_sec",                  60)
            ("traffic_wait_sec",                    0)
            ("late_window_sec",                     0)
            ("operators_per_epoch",                 1)
            ("batch_operator_minimum_active",       SCHEDULE_GROUPS)
            ("batch_op_groups",                     SCHEDULE_GROUPS)
            ("epoch_retention_envelope_log_count",  200)));
      if (with_economy) {
         BOOST_REQUIRE_EQUAL(success(), push(EPOCH_ACCOUNT, epoch_abi, EPOCH_ACCOUNT, "seteconomy"_n, mvo()
            ("epoch_duration_sec", 60)("start_time", fc::time_point_sec(control->head().block_time()))));
      }

      BOOST_REQUIRE_EQUAL(success(), opreg_setconfig());

      for (const name op : {BATCHOP, BATCHOP_NEXT}) {
         BOOST_REQUIRE_EQUAL(success(), push(OPREG_ACCOUNT, opreg_abi, OPREG_ACCOUNT,
            "regoperator"_n, mvo()
               ("account",          op.to_string())
               ("type",             OperatorType::OPERATOR_TYPE_BATCH)
               ("is_bootstrapped",  true)));
      }

      BOOST_REQUIRE_EQUAL(success(), push(OPREG_ACCOUNT, opreg_abi, OPREG_ACCOUNT,
         "regoperator"_n, mvo()
            ("account",          UWRIT_OP.to_string())
            ("type",             OperatorType::OPERATOR_TYPE_UNDERWRITER)
            ("is_bootstrapped",  false)));

      create_uwrit_op_eth_authex_link();

      // Chains are first-class registry rows.
      BOOST_REQUIRE_EQUAL(success(), push(CHAINS_ACCOUNT, chains_abi, CHAINS_ACCOUNT,
         "regchain"_n, mvo()
            ("kind",              outpost_kind)
            ("code",              outpost_code)
            ("external_chain_id", 31337)
            ("name",              std::string("outpost-test"))
            ("description",       std::string{})
            ("outpost", sysio_system::test_support::no_outpost_mvo())));

      sysio_system::test_support::served_chains::serve(*this, {BATCHOP, BATCHOP_NEXT}, {{outpost_code, outpost_kind}});
      BOOST_REQUIRE_EQUAL(success(), push(EPOCH_ACCOUNT, epoch_abi, EPOCH_ACCOUNT,
         "schbatchgps"_n, mvo()("chain_code", outpost_code)));

      produce_blocks();
   }

   /// The outpost `bootstrap_for_dispatch` registered and scheduled: the chain whose epoch the
   /// fixture reads and cranks.
   uint64_t dispatch_chain = 0;

   /// Run the dispatch outpost's genesis advance, the network genesis, under sysio.epoch's authority
   /// (standing in for `sysio.msgch::bootstrap`): it opens epoch 1, the first that accepts deliveries,
   /// and closes the bootstrap window.
   void start_dispatch_chain() {
      BOOST_REQUIRE_EQUAL(success(), push(EPOCH_ACCOUNT, epoch_abi, EPOCH_ACCOUNT, "advance"_n,
                                          mvo()("chain_code", fc::slug_name{dispatch_chain}.to_string())));
      produce_blocks();
      BOOST_REQUIRE_EQUAL(1u, current_epoch());
   }

   /// Outpost `chain_code`'s on-duty batch operator: the one member of its window's current group (BATCHOP at
   /// epochs 1, 3, 5, ..., BATCHOP_NEXT at epochs 2, 4, 6, ...).
   name duty_operator(uint64_t chain_code) {
      const auto data = get_row_by_id(EPOCH_ACCOUNT, EPOCH_ACCOUNT, "epochstate"_n, chain_code);
      BOOST_REQUIRE(!data.empty());
      const fc::variant   state = epoch_abi.binary_to_variant("epoch_state", data, fixture_abi_yield_function());
      const fc::variants& group =
         state["batch_op_groups"].get_array().at(state["current_batch_op_group"].as<uint32_t>()).get_array();
      BOOST_REQUIRE_EQUAL(1u, group.size());
      return group.front().as<name>();
   }

   /// Deliver `data` to outpost `chain_code` as its on-duty batch operator.
   action_result deliver(uint64_t chain_code, const std::vector<char>& data) {
      const name op = duty_operator(chain_code);
      return push(MSGCH_ACCOUNT, msgch_abi, op, "deliver"_n, mvo()
         ("batch_op_name", op.to_string())
         ("chain_code",    chain_code)
         ("data",          data));
   }

   /// `deliver`, returning the trace.
   transaction_trace_ptr deliver_trace(uint64_t chain_code,
                                       const std::vector<char>& data) {
      const name op = duty_operator(chain_code);
      return push_trace(MSGCH_ACCOUNT, msgch_abi, op, "deliver"_n, mvo()
         ("batch_op_name", op.to_string())
         ("chain_code",    chain_code)
         ("data",          data));
   }

   /// The scheduled outpost's current consensus epoch index (0 before its genesis advance).
   uint32_t current_epoch() {
      auto data = get_row_by_id(EPOCH_ACCOUNT, EPOCH_ACCOUNT, "epochstate"_n, dispatch_chain);
      if (data.empty()) return 0;
      auto v = epoch_abi.binary_to_variant("epoch_state", data,
         fixture_abi_yield_function());
      return v["current_epoch_index"].as<uint32_t>();
   }

   /// Record traffic on the scheduled outpost since its epoch start (`epoch_state::mark_traffic`), then push the
   /// permissionless `chkcons` crank, which advances its decided epoch once that traffic makes it due.
   action_result chkcons() {
      sysio_system::test_support::epoch_state::mark_traffic(*this, epoch_abi,
                                                            fc::slug_name{dispatch_chain}.to_string());
      return push(MSGCH_ACCOUNT, msgch_abi, BATCHOP, "chkcons"_n, mvo()("chain_code", dispatch_chain));
   }

   fc::variant get_operator(name account) {
      auto data = get_row_by_account(OPREG_ACCOUNT, OPREG_ACCOUNT,
                                     "operators"_n, account);
      return data.empty() ? fc::variant() : opreg_abi.binary_to_variant(
         "operator_entry", data,
         fixture_abi_yield_function());
   }

   fc::variant get_wtdw(uint64_t request_id) {
      auto data = get_row_by_id(OPREG_ACCOUNT, OPREG_ACCOUNT,
                                "wtdwqueue"_n, request_id);
      return data.empty() ? fc::variant() : opreg_abi.binary_to_variant(
         "withdraw_request", data,
         fixture_abi_yield_function());
   }

   /// Read a `sysio.msgch` inbound `envelopes` row (empty variant when absent).
   fc::variant get_envelope(uint64_t id) {
      auto data = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "envelopes"_n, id);
      return data.empty() ? fc::variant() : msgch_abi.binary_to_variant(
         "envelope_entry", data,
         fixture_abi_yield_function());
   }

   /// The first queued outbound attestation of `attest_type`, or a null variant.
   /// `queueout` mints sequential ids, so a bounded forward scan finds any a test
   /// queued.
   fc::variant find_queued_attestation(const char* type_name, uint32_t type_value,
                                       uint64_t scan_until = 32) {
      for (uint64_t id = 0; id <= scan_until; ++id) {
         auto data = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "attestations"_n, id);
         if (data.empty()) continue;
         auto row = msgch_abi.binary_to_variant(
            "attestation_entry", data,
            fixture_abi_yield_function());
         // `type` is an AttestationType; accept either rendering so the helper
         // survives a change in how the enum reflects.
         const auto& t = row["type"];
         if ((t.is_string()  && t.as_string() == type_name) ||
             (t.is_integer() && t.as_uint64() == type_value)) return row;
      }
      return fc::variant();
   }

   // Read sysio.roa's kv tables (scoped by network_gen). `nodeowners` proves registration;
   // `nodeownerreg` is the audit row (status / reject_reason).
   fc::variant get_nodeowner(name acc) {
      auto key = chain::make_kv_scoped_key(ROA_NETWORK_GEN, acc.to_uint64_t());
      const auto row = control->kv().find_row(ROA_ACCOUNT, chain::compute_table_id(name("nodeowners").to_uint64_t()),
                                              key.to_string_view());
      if (row && !row->value.empty()) {
         std::vector<char> data(row->value.begin(), row->value.end());
         return roa_abi.binary_to_variant("nodeowners", data,
            fixture_abi_yield_function());
      }
      return fc::variant();
   }

   fc::variant get_nodeownerreg(name acc) {
      auto key = chain::make_kv_scoped_key(ROA_NETWORK_GEN, acc.to_uint64_t());
      const auto row = control->kv().find_row(ROA_ACCOUNT, chain::compute_table_id(name("nodeownerreg").to_uint64_t()),
                                              key.to_string_view());
      if (row && !row->value.empty()) {
         std::vector<char> data(row->value.begin(), row->value.end());
         return roa_abi.binary_to_variant("nodeownerreg", data,
            fixture_abi_yield_function());
      }
      return fc::variant();
   }

   fc::variant get_dclaim_row(name table, const char* type, uint64_t id) {
      auto data = get_row_by_id(DCLAIM_ACCOUNT, DCLAIM_ACCOUNT, table, id);
      return data.empty() ? fc::variant()
         : dclaim_abi.binary_to_variant(
              type, data, fixture_abi_yield_function());
   }

   // ── SEC-129 / WSA-223: real epoch-aging helpers ──────────────────────────
   //
   // A dispatch test runs no sysio.system by default, so its epoch closes record
   // no duty and pay nothing. Tests that need paying advances configure
   // emissions the way emissions_tests.cpp does.

   /// Push a sysio.system action (ABI resolved from chain state — the system
   /// account runs this build's genesis code, like sysio.roa above).
   action_result push_system(name signer, name action_name, const fc::variant_object& data) {
      try {
         base_tester::push_action(config::system_account_name, action_name, signer, data);
         return success();
      } catch (const fc::exception& ex) {
         return error(ex.top_message());
      }
   }

   /// Deploy the full sysio.system contract (the genesis `sysio` account runs
   /// only the boot contract), create the T5 holding accounts payepoch
   /// transfers WIRE to, and set the emission config — i.e. everything
   /// `enable_epoch_advancement` does EXCEPT `initt5`. Split out so the
   /// emissions gate's "emitcfg present, t5state missing"
   /// (EMISSIONS_BLOCK_REASON_STATE_UNINITIALIZED) state is reachable on its
   /// own; every test that wants a genuinely-advancing epoch calls
   /// `enable_epoch_advancement` instead. Values mirror emissions_tests.cpp's
   /// defaults.
   void deploy_system_with_emitcfg() {
      set_code(config::system_account_name, contracts::system_wasm());
      set_abi(config::system_account_name, contracts::system_abi().data());
      BOOST_REQUIRE_EQUAL(success(), push_system(config::system_account_name, "init"_n,
         mvo()("version", 0)("core", "4,SYS")));
      produce_blocks();
      for (auto a : {"sysio.dclaim"_n, "sysio.gov"_n, "sysio.batch"_n, "sysio.ops"_n}) {
         if (!control->db().find<account_object, by_name>(a)) {
            create_accounts({a}, /*multisig=*/false, /*include_code=*/false,
                            /*include_roa_policy=*/false, /*include_ram_gift=*/true);
         }
      }
      produce_blocks();
      constexpr uint32_t seconds_per_month = 30u * 24u * 60u * 60u;
      BOOST_REQUIRE_EQUAL(success(), push_system(config::system_account_name, "setemitcfg"_n,
         mvo()("cfg", mvo()
            ("t1_allocation",             int64_t{7'500'000'000'000'000LL})
            ("t2_allocation",             int64_t{1'000'000'000'000'000LL})
            ("t3_allocation",             int64_t{100'000'000'000'000LL})
            ("t1_duration",               12u * seconds_per_month)
            ("t2_duration",               24u * seconds_per_month)
            ("t3_duration",               36u * seconds_per_month)
            ("min_claimable",             int64_t{10'000'000'000LL})
            ("t5_distributable",          int64_t{375'000'000'000'000'000LL})
            ("t5_floor",                  int64_t{125'000'000'000'000'000LL})
            ("target_annual_decay_bps",   uint16_t(6940))
            ("annual_initial_emission",   int64_t{563'150'000'000'000LL} * 365)
            ("annual_max_emission",       int64_t{3'000'000'000'000'000LL} * 365)
            ("annual_min_emission",       int64_t{100'000'000'000'000LL} * 365)
            ("compute_bps",               uint16_t(4000))
            ("capex_bps",                 uint16_t(2000))
            ("governance_bps",            uint16_t(1000))
            ("producer_bps",              uint16_t(7000))
            ("batch_op_bps",              uint16_t(3000))
            ("standby_end_rank",          uint32_t(28))("standby_bps", uint16_t(800))
            ("epoch_log_retention_count", uint32_t(8640))
            ("pay_cadence_epochs",        uint16_t(1)))));
      produce_blocks();
   }

   /// Make `sysio.epoch::advance` genuinely advance: everything
   /// `deploy_system_with_emitcfg` sets up, plus the t5 state the gate needs
   /// past its STATE_UNINITIALIZED check. Requires
   /// setup_wire_token() first (payepoch pays WIRE out of sysio's
   /// token balance).
   void enable_epoch_advancement() {
      deploy_system_with_emitcfg();
      BOOST_REQUIRE_EQUAL(success(), push_system(config::system_account_name, "initt5"_n,
         mvo()));
      produce_blocks();
   }

   // ── sysio.synd inbound routing (SYNDICATE_LIQ / LIQ_YIELD) ────────────────

   static constexpr auto TOKENS_ACCOUNT = "sysio.tokens"_n;
   static constexpr auto LIQ_ACCOUNT    = "sysio.liq"_n;
   static constexpr auto SYND_ACCOUNT   = "sysio.synd"_n;
   static inline const symbol LIQETH_SYM = symbol::from_string("9,LIQETH");
   /// One whole liq token in the depot's 9-decimal frame.
   static constexpr int64_t LIQ_UNIT = 1'000'000'000;

   /// Register `code` on sysio.tokens as `kind` at the depot's 9-decimal precision and bind
   /// it to `chain_code` (EVM address bytes; the registries only check the length).
   action_result regtoken(TokenKind kind, std::string_view code, std::string_view chain_code,
                          ChainKind family = ChainKind::CHAIN_KIND_EVM) {
      const std::vector<char> addr(family == ChainKind::CHAIN_KIND_SVM ? 32 : 20, '\x5a');
      auto r = push(TOKENS_ACCOUNT, tokens_abi, TOKENS_ACCOUNT, "regtoken"_n, mvo()
         ("kind", kind)("code", codename_mvo(code))("symbol_name", std::string(code))
         ("description", std::string{})("precision", 9)
         ("address", mvo()("kind", family)("address", addr)));
      if (r != success()) return r;
      return push(TOKENS_ACCOUNT, tokens_abi, TOKENS_ACCOUNT, "regctok"_n, mvo()
         ("chain_code", codename_mvo(chain_code))("token_code", codename_mvo(code))
         ("contract_addr", addr)("is_native", false));
   }

   /// Deploy sysio.tokens, sysio.liq and sysio.synd and register the bootstrapped outpost's liq
   /// token ("LIQETH" on ETH) with its shadow, plus two tokens the syndication intake must refuse: a
   /// plain ERC20 ("USDCETH") and a liq token nobody opened a shadow for ("LIQTWO").
   /// `bootstrap_for_dispatch` must have run first — registrations before the network genesis
   /// (the bootstrap window) land ACTIVE.
   void setup_liq_for_dispatch(std::string_view chain = "ETH", std::string_view token = "LIQETH",
                               ChainKind family = ChainKind::CHAIN_KIND_EVM) {
      create_accounts({TOKENS_ACCOUNT, LIQ_ACCOUNT, SYND_ACCOUNT});
      produce_blocks();
      deploy(TOKENS_ACCOUNT, contracts::tokens_wasm(), contracts::tokens_abi(), tokens_abi);
      deploy(LIQ_ACCOUNT,    contracts::liq_wasm(),    contracts::liq_abi(),    liq_abi);
      deploy(SYND_ACCOUNT,   contracts::synd_wasm(),   contracts::synd_abi(),   synd_abi);
      BOOST_REQUIRE_EQUAL(success(), regtoken(TokenKind::TOKEN_KIND_LIQ,   token, chain, family));
      BOOST_REQUIRE_EQUAL(success(), regtoken(TokenKind::TOKEN_KIND_LIQ,   "LIQTWO", chain, family));
      BOOST_REQUIRE_EQUAL(success(), regtoken(TokenKind::TOKEN_KIND_ERC20, "USDCETH", chain, family));
      BOOST_REQUIRE_EQUAL(success(), push(LIQ_ACCOUNT, liq_abi, LIQ_ACCOUNT, "create"_n, mvo()
         ("sym", symbol::from_string("9," + std::string(token)))("chain_code", codename_mvo(chain))
         ("token_code", codename_mvo(token))));
      produce_blocks();
   }

   fc::variant liq_row(name table, const char* type, name scope, uint64_t id) {
      auto data = get_row_by_id(LIQ_ACCOUNT, scope, table, id);
      return data.empty() ? fc::variant() : liq_abi.binary_to_variant(
         type, data, fixture_abi_yield_function());
   }

   /// `holder`'s LIQETH shadow balance; 0 without a row.
   int64_t liq_balance(name holder, symbol token = LIQETH_SYM) {
      const auto row = liq_row("accounts"_n, "account", holder, token.to_symbol_code().value);
      return row.is_null() ? 0 : row["balance"].as<asset>().get_amount();
   }

   /// The LIQETH shadow supply; 0 without a stat row.
   int64_t liq_supply(symbol token = LIQETH_SYM) {
      const auto row = liq_row("stat"_n, "currency_stats", LIQ_ACCOUNT, token.to_symbol_code().value);
      return row.is_null() ? 0 : row["supply"].as<asset>().get_amount();
   }

   /// LIQETH yield reported by the outpost and not yet queued to the swap; 0 without a row.
   int64_t liq_pending(symbol token = LIQETH_SYM) {
      const auto row = liq_row("liqpending"_n, "pending_yield", LIQ_ACCOUNT, token.to_symbol_code().value);
      return row.is_null() ? 0 : row["quantity"].as<asset>().get_amount();
   }

   /// Mint `amount` LIQETH shadow to `holder`, signed as sysio.synd, the ledger's only minter.
   action_result mint_shadow(name holder, uint64_t amount) {
      return push(LIQ_ACCOUNT, liq_abi, SYND_ACCOUNT, "mint"_n, mvo()
         ("to", holder)("token_code", codename_mvo("LIQETH"))("amount", amount));
   }

   fc::variant synd_decode(const char* type, const std::vector<char>& data) {
      return data.empty() ? fc::variant() : synd_abi.binary_to_variant(
         type, data, fixture_abi_yield_function());
   }

   /// sysio.synd's kv rows of `table`, in key order, as raw values.
   std::vector<std::vector<char>> synd_rows(name table) {
      const auto table_id = compute_table_id(table.to_uint64_t());
      std::vector<std::vector<char>> rows;
      auto cursor = control->kv().open_row_cursor();
      chain::kv_row row;
      for (bool more = cursor->seek_lower({SYND_ACCOUNT, table_id}, row);
           more && row.code == SYND_ACCOUNT && row.table_id == table_id; more = cursor->next(row))
         rows.emplace_back(row.value.begin(), row.value.end());
      return rows;
   }

   /// Every held item, in arrival order.
   std::vector<fc::variant> synd_items() {
      std::vector<fc::variant> items;
      for (const auto& value : synd_rows("items"_n)) items.push_back(synd_decode("item_row", value));
      return items;
   }

   /// The sysio.synd envelope row of `(chain_code, token_code, epoch)`; null when there is none.
   fc::variant synd_envelope(std::string_view chain_code, std::string_view token_code, uint32_t epoch) {
      for (const auto& value : synd_rows("envelopes"_n)) {
         const auto row = synd_decode("envelope_row", value);
         if (row["chain_code"].as_string() == chain_code && row["token_code"].as_string() == token_code &&
             row["epoch_index"].as<uint32_t>() == epoch)
            return row;
      }
      return fc::variant();
   }

   /// The per-outpost inbound cursor (`last_sequence`, `last_epoch`); null before any message is held.
   fc::variant synd_cursor(std::string_view chain_code) {
      return synd_decode("synd_cursor", get_row_by_id(SYND_ACCOUNT, SYND_ACCOUNT, "syndcursors"_n,
                                                      fc::slug_name{chain_code}.value));
   }

   /// The canonical digest of the last envelope sysio.msgch accepted from `chain_code`.
   fc::sha256 accepted_envelope_digest(uint64_t chain_code) {
      const auto data = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outpcons"_n, chain_code);
      BOOST_REQUIRE(!data.empty());
      return msgch_abi.binary_to_variant("outpost_consensus_entry", data,
         fixture_abi_yield_function())["envelope_digest"].as<fc::sha256>();
   }

   /// The data of every sysio.synd `action_name` action `trace` executed, decoded, in execution order.
   std::vector<fc::variant> synd_action_data(const transaction_trace_ptr& trace, name action_name) {
      std::vector<fc::variant> decoded;
      for (const auto& at : trace->action_traces)
         if (at.receiver == SYND_ACCOUNT && at.act.account == SYND_ACCOUNT && at.act.name == action_name)
            decoded.push_back(synd_decode(action_name.to_string().c_str(), at.act.data));
      return decoded;
   }

   /// The sysio.synd actions in flat trace order, not the depth-first execution timeline.
   static std::vector<name> synd_actions(const transaction_trace_ptr& trace) {
      std::vector<name> actions;
      for (const auto& at : trace->action_traces)
         if (at.receiver == SYND_ACCOUNT && at.act.account == SYND_ACCOUNT) actions.push_back(at.act.name);
      return actions;
   }

   /// Every action's console in `trace`, inline actions included: msgch's own drops print on
   /// `deliver`, a downstream contract's on the inline action msgch sent it.
   static std::string all_console(const transaction_trace_ptr& trace) {
      std::string console;
      for (const auto& action_trace : trace->action_traces) {
         console += action_trace.console;
      }
      return console;
   }

   void setup_wire_token() {
      deploy(TOKEN_ACCOUNT, contracts::token_wasm(), contracts::token_abi(), token_abi);
      BOOST_REQUIRE_EQUAL(success(), push(TOKEN_ACCOUNT, token_abi, TOKEN_ACCOUNT, "create"_n, mvo()
         ("issuer", "sysio")("maximum_supply", "1000000000.000000000 WIRE")));
      BOOST_REQUIRE_EQUAL(success(), push(TOKEN_ACCOUNT, token_abi, config::system_account_name,
         "issue"_n, mvo()("to", "sysio")("quantity", "1000000000.000000000 WIRE")("memo", "seed")));
   }

   abi_serializer msgch_abi, opreg_abi, epoch_abi, authex_abi, dclaim_abi,
                  chains_abi, roa_abi, token_abi, tokens_abi, liq_abi, synd_abi;

   std::vector<char> uwrit_op_eth_pubkey;
};

// ---- Tests ----

BOOST_AUTO_TEST_SUITE(sysio_dispatch_tests)

BOOST_FIXTURE_TEST_CASE(dispatch_silently_drops_out_of_scope_types, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();

   const auto eth_code = fc::slug_name{"ETH"}.value;
   start_dispatch_chain();
   auto envelope = encode_envelope_with_one_attestation(
      current_epoch(),
      sysio::opp::types::ATTESTATION_TYPE_OPERATORS,
      std::string{});

   BOOST_REQUIRE_EQUAL(success(), deliver(/*chain_code=*/eth_code, envelope));

   auto op = get_operator(UWRIT_OP);
   BOOST_REQUIRE(!op.is_null());
   const auto& balances = op["balances"].get_array();
   BOOST_REQUIRE_EQUAL(0u, balances.size());
} FC_LOG_AND_RETHROW() }

// A second `deliver` from the SAME operator for the same outpost+epoch must REVERT, not land as a
// recorded no-op: a reverted transaction is never included in a block and bills no CPU/NET, whereas
// the previous soft print-and-return shape charged the operator and consumed block space for zero
// state change. Matching deliveries from DISTINCT operators are not duplicates -- they are the
// consensus tally itself (covered by the dispute/consensus suites).
BOOST_FIXTURE_TEST_CASE(deliver_duplicate_from_same_operator_reverts, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();

   const auto eth_code = fc::slug_name{"ETH"}.value;
   start_dispatch_chain();
   auto envelope = encode_envelope_with_one_attestation(
      current_epoch(),
      sysio::opp::types::ATTESTATION_TYPE_OPERATORS,
      std::string{});

   BOOST_REQUIRE_EQUAL(success(), deliver(/*chain_code=*/eth_code, envelope));
   // Cross a block boundary so the re-submission is a distinct transaction —
   // an identical push in the same block is rejected as tx_duplicate before
   // the contract runs, which would mask the guard under test.
   produce_blocks();
   BOOST_REQUIRE_EQUAL(
      wasm_assert_msg("operator already delivered for this outpost+epoch"),
      deliver(/*chain_code=*/eth_code, envelope));
} FC_LOG_AND_RETHROW() }

// The inbound `deliver` boundary enforces the same 32 KiB protocol envelope cap the outbound
// `buildenv` packer obeys (and that the Ethereum/Solana outposts enforce on their side): a
// decodable current-epoch envelope one byte over the cap must revert before anything is hashed
// or stored. Without the contract-level cap, the generic chain ceilings (~512 KiB inline-action,
// 256 KiB KV value) would admit inbound envelopes WIRE's own packer could never emit.
BOOST_FIXTURE_TEST_CASE(deliver_oversized_envelope_reverts, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();

   const auto eth_code = fc::slug_name{"ETH"}.value;
   auto oversized = encode_envelope_padded_to(current_epoch(), MAX_ENVELOPE_BYTES + 1);

   BOOST_REQUIRE_EQUAL(
      wasm_assert_msg("inbound envelope exceeds MAX_ENVELOPE_BYTES"),
      deliver(/*chain_code=*/eth_code, oversized));
   // Reverted before the emplace: no envelope row landed.
   BOOST_REQUIRE(get_envelope(1).is_null());
} FC_LOG_AND_RETHROW() }

// Boundary companion: an envelope exactly AT the cap is accepted and stored (and, with this
// suite's single-operator group, immediately reaches consensus and dispatches). Guards against
// an off-by-one regression turning the cap check exclusive.
BOOST_FIXTURE_TEST_CASE(deliver_envelope_at_size_cap_succeeds, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();

   const auto eth_code = fc::slug_name{"ETH"}.value;
   start_dispatch_chain();
   auto boundary = encode_envelope_padded_to(current_epoch(), MAX_ENVELOPE_BYTES);

   BOOST_REQUIRE_EQUAL(success(), deliver(/*chain_code=*/eth_code, boundary));
   auto row = get_envelope(1);
   BOOST_REQUIRE(!row.is_null());
   BOOST_REQUIRE_EQUAL(BATCHOP.to_string(), row["batch_op_name"].as_string());
   BOOST_REQUIRE_EQUAL(current_epoch(), row["epoch_index"].as<uint32_t>());
} FC_LOG_AND_RETHROW() }

// The Ethereum outpost sends at most MAX_ENVELOPE_ATTESTATIONS attestations an envelope, one message each.
// An envelope of that many syndications is delivered, reaches consensus and dispatches in one transaction:
// every syndication is held and minted, each against the custody it reports, and sysio.msgch closes the
// envelope once. The node-owner case below repeats it with the widest message an outpost sends.
BOOST_FIXTURE_TEST_CASE(dispatches_the_most_syndications_an_envelope_holds_in_one_delivery,
                        sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   setup_liq_for_dispatch();

   const auto eth    = fc::slug_name{"ETH"}.value;
   const auto liqeth = fc::slug_name{"LIQETH"}.value;
   start_dispatch_chain();
   const uint32_t epoch = current_epoch();

   std::vector<std::string> syndications;
   for (uint64_t sequence = 1; sequence <= MAX_ENVELOPE_ATTESTATIONS; ++sequence) {
      const auto user = em_pubkey_bytes(
         fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em).get_public_key());
      // Each reports the outpost's custody after its own deposit, as SyndicationPool does.
      syndications.push_back(encode_syndicate_liq(eth, ChainKind::CHAIN_KIND_EVM, user, liqeth, LIQ_UNIT,
                                                  sequence, sequence * static_cast<uint64_t>(LIQ_UNIT)));
   }
   const auto envelope_bytes =
      encode_envelope_with_message_per_attestation(epoch, ATTESTATION_TYPE_SYNDICATE_LIQ, syndications);
   BOOST_REQUIRE_LE(envelope_bytes.size(), MAX_ENVELOPE_BYTES);

   const auto trace = deliver_trace(/*proven=*/ eth, envelope_bytes);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);
   BOOST_TEST_MESSAGE("deliver of " << MAX_ENVELOPE_ATTESTATIONS << " syndications (" << envelope_bytes.size()
                      << " bytes) ran " << trace->elapsed.count() << " us; max_transaction_cpu_usage "
                      << control->get_global_properties().configuration.max_transaction_cpu_usage << " us");

   const auto total = static_cast<int64_t>(MAX_ENVELOPE_ATTESTATIONS) * LIQ_UNIT;
   BOOST_CHECK_EQUAL(MAX_ENVELOPE_ATTESTATIONS, synd_items().size());
   BOOST_CHECK_EQUAL(MAX_ENVELOPE_ATTESTATIONS, synd_action_data(trace, "logintake"_n).size());
   BOOST_CHECK_EQUAL(total, liq_balance(SYND_ACCOUNT));
   BOOST_CHECK_EQUAL(total, liq_supply());
   BOOST_CHECK(synd_rows("mismatch"_n).empty());
   const auto cursor = synd_cursor("ETH");
   BOOST_REQUIRE(!cursor.is_null());
   BOOST_CHECK_EQUAL(MAX_ENVELOPE_ATTESTATIONS, cursor["last_sequence"].as<uint64_t>());
   const auto envelope = synd_envelope("ETH", "LIQETH", epoch);
   BOOST_REQUIRE(!envelope.is_null());
   BOOST_CHECK_EQUAL(MAX_ENVELOPE_ATTESTATIONS, envelope["item_count"].as<uint32_t>());
   BOOST_CHECK_EQUAL(total, envelope["synd_total"].as<int64_t>());
} FC_LOG_AND_RETHROW() }

// The same ceiling with BAR's registration, the widest message an outpost contract sends: an envelope of
// MAX_ENVELOPE_ATTESTATIONS node-owner claims under twelve-character names is delivered, reaches consensus and
// dispatches in one transaction, and every claim creates its account and registers it.
BOOST_FIXTURE_TEST_CASE(dispatches_the_most_node_owner_registrations_an_envelope_holds_in_one_delivery,
                        sysio_dispatch_tester) { try {
   namespace owners = sysio_system::test_support::nodeowners;
   namespace audit = sysio_system::test_support::nodeownerreg;
   // Tier 2 holds T2_MAX_NODE_OWNERS (84) owners, room for the whole envelope, and takes twelve-character names.
   constexpr uint8_t CLAIM_TIER = 2;
   bootstrap_for_dispatch("ETHEREUM");

   const auto eth_code = fc::slug_name{"ETHEREUM"}.value;
   start_dispatch_chain();

   std::vector<name> owners_claimed;
   std::vector<std::string> registrations;
   for (size_t i = 0; i < MAX_ENVELOPE_ATTESTATIONS; ++i) {
      const name owner = twelve_character_name(i);
      const auto eth_pub = fc::crypto::private_key::generate(
         fc::crypto::private_key::key_type::em).get_public_key();
      registrations.push_back(encode_node_owner_registration(
         owner.to_string(), CLAIM_TIER, sysio::opp::types::WIRE_KEY_TYPE_K1,
         k1_pubkey_bytes(get_public_key(owner, "active")), em_uncompressed_pubkey_bytes(eth_pub),
         fc::crypto::ethereum::address_to_bytes(eth_pub)));
      owners_claimed.push_back(owner);
   }
   const auto envelope_bytes = encode_envelope_with_message_per_attestation(
      current_epoch(), sysio::opp::types::ATTESTATION_TYPE_NODE_OWNER_REG, registrations);
   BOOST_REQUIRE_LE(envelope_bytes.size(), MAX_ENVELOPE_BYTES);

   const auto trace = deliver_trace(eth_code, envelope_bytes);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);
   BOOST_TEST_MESSAGE("deliver of " << MAX_ENVELOPE_ATTESTATIONS << " node-owner registrations ("
                      << envelope_bytes.size() << " bytes) ran " << trace->elapsed.count()
                      << " us; max_transaction_cpu_usage "
                      << control->get_global_properties().configuration.max_transaction_cpu_usage << " us");

   for (const auto owner : owners_claimed) {
      const auto registered = get_nodeowner(owner);
      BOOST_REQUIRE(!registered.is_null());
      BOOST_CHECK_EQUAL(registered["tier"].as<uint32_t>(), uint32_t{CLAIM_TIER});
      BOOST_CHECK_EQUAL(get_nodeownerreg(owner)["status"].as<uint64_t>(), audit::status_confirmed);
      BOOST_CHECK((control->db().find<account_object, by_name>(owner) != nullptr));
   }
   BOOST_CHECK_EQUAL(owners::count(*this, roa_abi, CLAIM_TIER), MAX_ENVELOPE_ATTESTATIONS);
} FC_LOG_AND_RETHROW() }

/// Full depot dispatch creates the account, registers it and sweeps pre-link DClaim rewards.
BOOST_FIXTURE_TEST_CASE(dispatch_routes_node_owner_reg_to_roa, sysio_dispatch_tester) { try {
   // Node-owner NFT deposits originate on the Ethereum outpost (code "ETHEREUM", matching the launch
   // bootstrap config and msgch's NODE_OWNER_SRC_CHAIN). Bootstrap it as the scheduled source outpost
   // so the delivery below reaches consensus and dispatches.
   bootstrap_for_dispatch("ETHEREUM");

   const auto eth_code = fc::slug_name{"ETHEREUM"}.value;
   // The supplied key becomes the new account's owner and active authority.
   auto wire_key = k1_pubkey_bytes(get_public_key(CLAIM_ACCOUNT, "active"));
   // BAR supplies the depositor's ETH key as an uncompressed 65-byte point.
   auto eth_pub = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em).get_public_key();
   auto eth_bytes = em_uncompressed_pubkey_bytes(eth_pub);
   auto eth_address = fc::crypto::ethereum::address_to_bytes(eth_pub);

   // Seed a pre-link import at the key-derived address, then deliberately put a conflicting address
   // in the redundant actor field. Dispatch must derive from actor_pub_key and sweep the real row.
   const std::vector<char> native_address(eth_address.begin(), eth_address.end());
   BOOST_REQUIRE_EQUAL(success(), push(DCLAIM_ACCOUNT, dclaim_abi, DCLAIM_ACCOUNT, "importseed"_n, mvo()
      ("chain", ChainKind::CHAIN_KIND_EVM)("credits", fc::variants{
         mvo()("native_address", native_address)("wire_atomic", int64_t{4321})})));
   BOOST_REQUIRE(!get_dclaim_row("unmapped"_n, "unmapped_token", 1).is_null());
   std::fill(eth_address.begin(), eth_address.end(), uint8_t{0xA5});

   auto payload = encode_node_owner_registration(
      CLAIM_ACCOUNT.to_string(), /*tier=*/2,
      sysio::opp::types::WIRE_KEY_TYPE_K1, wire_key, eth_bytes, eth_address);
   start_dispatch_chain();
   auto envelope = encode_envelope_with_one_attestation(
      current_epoch(), sysio::opp::types::ATTESTATION_TYPE_NODE_OWNER_REG, payload);

   const auto trace = deliver_trace(eth_code, envelope);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);
   const auto allocation = std::find_if(trace->action_traces.begin(), trace->action_traces.end(),
      [](const auto& at) { return at.receiver == ROA_ACCOUNT && at.act.name == "nodeownfin"_n; });
   BOOST_REQUIRE(allocation != trace->action_traces.end());
   BOOST_CHECK(std::none_of(trace->action_traces.begin(), trace->action_traces.end(),
      [](const auto& at) {
         return at.receiver == ROA_ACCOUNT && (at.act.name == "forcereg"_n || at.act.name == "newnameduser"_n);
      }));

   // Registered at the claimed tier, audited CONFIRMED.
   auto reg = get_nodeowner(CLAIM_ACCOUNT);
   BOOST_REQUIRE(!reg.is_null());
   BOOST_REQUIRE_EQUAL(reg["tier"].as<uint32_t>(), 2u);
   auto audit = get_nodeownerreg(CLAIM_ACCOUNT);
   BOOST_REQUIRE(!audit.is_null());
   BOOST_REQUIRE_EQUAL(audit["status"].as<uint64_t>(),
                       sysio_system::test_support::nodeownerreg::status_confirmed);
   BOOST_REQUIRE(get_dclaim_row("unmapped"_n, "unmapped_token", 1).is_null());
   auto pending = get_dclaim_row("pclaims"_n, "pending_claim", CLAIM_ACCOUNT.to_uint64_t());
   BOOST_REQUIRE(!pending.is_null());
   BOOST_REQUIRE_EQUAL(pending["balance"].as<asset>().get_amount(), 4321);
} FC_LOG_AND_RETHROW() }

/// A copied public key cannot authorize an existing name, and rejection must not block a fresh claim.
BOOST_FIXTURE_TEST_CASE(dispatch_existing_node_owner_name_rejects_without_blocking_fresh_claim, sysio_dispatch_tester) { try {
   namespace audit = sysio_system::test_support::nodeownerreg;
   bootstrap_for_dispatch("ETHEREUM");
   create_accounts({CLAIM_ACCOUNT});
   constexpr auto fresh = "freshclaim"_n;
   const auto victim_key = get_public_key(CLAIM_ACCOUNT, "active");
   // Bootstrap linked the underwriter (row 0) and the two batch operators it schedules (rows 1 and 2).
   const auto operator_link   = get_row_by_id(AUTHEX_ACCOUNT, AUTHEX_ACCOUNT, "links"_n, 0);
   const auto batch_link      = get_row_by_id(AUTHEX_ACCOUNT, AUTHEX_ACCOUNT, "links"_n, 1);
   const auto next_batch_link = get_row_by_id(AUTHEX_ACCOUNT, AUTHEX_ACCOUNT, "links"_n, 2);
   BOOST_REQUIRE(!operator_link.empty());
   BOOST_REQUIRE(!batch_link.empty());
   BOOST_REQUIRE(!next_batch_link.empty());
   BOOST_REQUIRE(get_row_by_id(AUTHEX_ACCOUNT, AUTHEX_ACCOUNT, "links"_n, 3).empty());
   const auto eth_pub = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em).get_public_key();
   const auto eth_address = fc::crypto::ethereum::address_to_bytes(eth_pub);
   const std::vector<char> native_address(eth_address.begin(), eth_address.end());
   BOOST_REQUIRE_EQUAL(success(), push(DCLAIM_ACCOUNT, dclaim_abi, DCLAIM_ACCOUNT, "importseed"_n, mvo()
      ("chain", ChainKind::CHAIN_KIND_EVM)("credits", fc::variants{
         mvo()("native_address", native_address)("wire_atomic", int64_t{4321})})));
   std::vector<std::string> claims;
   for (const auto owner : {CLAIM_ACCOUNT, fresh}) {
      claims.push_back(encode_node_owner_registration(
         owner.to_string(), 2, sysio::opp::types::WIRE_KEY_TYPE_K1,
         k1_pubkey_bytes(get_public_key(owner, "active")), em_uncompressed_pubkey_bytes(eth_pub), eth_address));
   }
   start_dispatch_chain();
   BOOST_REQUIRE_EQUAL(success(), deliver(fc::slug_name{"ETHEREUM"}.value,
      encode_envelope_with_attestations(current_epoch(), sysio::opp::types::ATTESTATION_TYPE_NODE_OWNER_REG, claims)));
   const auto rejected = get_nodeownerreg(CLAIM_ACCOUNT);
   BOOST_REQUIRE(!rejected.is_null());
   BOOST_CHECK_EQUAL(rejected["status"].as<uint64_t>(), audit::status_rejected);
   BOOST_CHECK_EQUAL(rejected["reason"].as<uint64_t>(), audit::reason_account_exists);
   BOOST_CHECK(get_nodeowner(CLAIM_ACCOUNT).is_null());
   BOOST_CHECK(get_dclaim_row("pclaims"_n, "pending_claim", CLAIM_ACCOUNT.to_uint64_t()).is_null());
   // Only the fresh account's link may consume the depositor's imported credit.
   // Preserve the bootstrap links and add only the fresh owner's link.
   BOOST_CHECK(get_row_by_id(AUTHEX_ACCOUNT, AUTHEX_ACCOUNT, "links"_n, 0) == operator_link);
   BOOST_CHECK(get_row_by_id(AUTHEX_ACCOUNT, AUTHEX_ACCOUNT, "links"_n, 1) == batch_link);
   BOOST_CHECK(get_row_by_id(AUTHEX_ACCOUNT, AUTHEX_ACCOUNT, "links"_n, 2) == next_batch_link);
   const auto linked = get_row_by_id(AUTHEX_ACCOUNT, AUTHEX_ACCOUNT, "links"_n, 3);
   BOOST_REQUIRE(!linked.empty());
   BOOST_CHECK_EQUAL(authex_abi.binary_to_variant("links_s", linked, fixture_abi_yield_function())["username"].as<name>(), fresh);
   BOOST_CHECK(get_row_by_id(AUTHEX_ACCOUNT, AUTHEX_ACCOUNT, "links"_n, 4).empty());
   BOOST_REQUIRE(!get_nodeowner(fresh).is_null());
   BOOST_CHECK_EQUAL(get_nodeownerreg(fresh)["status"].as<uint64_t>(), audit::status_confirmed);
   BOOST_CHECK_EQUAL(get_dclaim_row("pclaims"_n, "pending_claim", fresh.to_uint64_t())["balance"].as<asset>().get_amount(), 4321);
   const auto& active = control->get_authorization_manager().get_permission({CLAIM_ACCOUNT, config::active_name});
   BOOST_REQUIRE_EQUAL(active.auth.keys.size(), 1u);
   BOOST_CHECK(active.auth.keys[0].key == victim_key);
} FC_LOG_AND_RETHROW() }

// Only ATTESTATION_TYPE_NODE_OWNER_REG reaches the node-owner handler. The outbound-only types
// (OPERATORS, BATCH_OPERATOR_GROUPS) are dropped on receipt even when
// the payload is a well-formed NodeOwnerRegistration from the node-owner source outpost: a payload
// that would register CLAIM_ACCOUNT under the real type must leave no owner row and no audit row.
BOOST_FIXTURE_TEST_CASE(outbound_only_types_never_reach_node_owner_dispatch, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch("ETHEREUM");

   const auto eth_code = fc::slug_name{"ETHEREUM"}.value;
   auto wire_key = k1_pubkey_bytes(get_public_key(CLAIM_ACCOUNT, "active"));
   auto eth_pub = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em).get_public_key();
   auto eth_bytes = em_uncompressed_pubkey_bytes(eth_pub);
   auto eth_address = fc::crypto::ethereum::address_to_bytes(eth_pub);
   const auto payload = encode_node_owner_registration(
      CLAIM_ACCOUNT.to_string(), /*tier=*/2,
      sysio::opp::types::WIRE_KEY_TYPE_K1, wire_key, eth_bytes, eth_address);

   std::vector<typed_attestation> entries;
   for (auto type : {ATTESTATION_TYPE_OPERATORS, ATTESTATION_TYPE_BATCH_OPERATOR_GROUPS}) {
      entries.emplace_back(type, payload);
   }
   start_dispatch_chain();
   const auto trace = deliver_trace(eth_code,
      encode_envelope_with_mixed_attestations(current_epoch(), entries));
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);

   BOOST_CHECK(get_nodeowner(CLAIM_ACCOUNT).is_null());
   BOOST_CHECK(get_nodeownerreg(CLAIM_ACCOUNT).is_null());
} FC_LOG_AND_RETHROW() }

/// One slot and two fresh-name claims must commit the first, reject the second, and keep epochs moving.
BOOST_FIXTURE_TEST_CASE(dispatch_node_owner_tier_cap_preserves_epoch_progress, sysio_dispatch_tester) { try {
   namespace owners = sysio_system::test_support::nodeowners;
   namespace audit = sysio_system::test_support::nodeownerreg;
   bootstrap_for_dispatch("ETHEREUM");
   setup_wire_token();
   enable_epoch_advancement();
   owners::fill_tier1(*this, roa_abi, owners::tier1_cap - 1);

   constexpr auto first = "claimb"_n;
   constexpr auto second = "claimc"_n;
   const auto eth_code = fc::slug_name{"ETHEREUM"}.value;
   start_dispatch_chain();
   const auto epoch = current_epoch();
   std::vector<std::string> claims;
   for (const auto owner : {first, second}) {
      const auto eth_pub = fc::crypto::private_key::generate(
         fc::crypto::private_key::key_type::em).get_public_key();
      claims.push_back(encode_node_owner_registration(
         owner.to_string(), owners::tier1, sysio::opp::types::WIRE_KEY_TYPE_K1,
         k1_pubkey_bytes(get_public_key(owner, "active")), em_uncompressed_pubkey_bytes(eth_pub),
         fc::crypto::ethereum::address_to_bytes(eth_pub)));
   }
   const auto envelope = encode_envelope_with_attestations(
      epoch, sysio::opp::types::ATTESTATION_TYPE_NODE_OWNER_REG, claims);
   BOOST_REQUIRE_EQUAL(success(), deliver(eth_code, envelope));
   produce_block();

   BOOST_REQUIRE(!get_nodeowner(first).is_null());
   BOOST_CHECK_EQUAL(get_nodeownerreg(first)["status"].as<uint64_t>(), audit::status_confirmed);
   BOOST_REQUIRE(get_nodeowner(second).is_null());
   const auto rejected = get_nodeownerreg(second);
   BOOST_REQUIRE(!rejected.is_null());
   BOOST_CHECK_EQUAL(rejected["status"].as<uint64_t>(), audit::status_rejected);
   BOOST_CHECK_EQUAL(rejected["reason"].as<uint64_t>(), audit::reason_tier_cap_reached);
   BOOST_CHECK((control->db().find<account_object, by_name>(second) == nullptr));
   BOOST_CHECK_EQUAL(owners::count(*this, roa_abi, owners::tier1), owners::tier1_cap);
   BOOST_REQUIRE(!get_envelope(1).is_null());

   // Use the consensus crank, so a rolled-back consensus row cannot be hidden by a privileged advance.
   produce_block(fc::seconds(120));
   produce_block();
   BOOST_REQUIRE_EQUAL(success(), chkcons());
   produce_block();
   BOOST_REQUIRE_EQUAL(current_epoch(), epoch + 1);

   // A later epoch must also accept an envelope and reach consensus while the tier remains full.
   sysio::opp::Envelope accepted;
   BOOST_REQUIRE(accepted.ParseFromArray(envelope.data(), static_cast<int>(envelope.size())));
   const auto next = encode_envelope_with_attestations(
      current_epoch(), sysio::opp::types::ATTESTATION_TYPE_NODE_OWNER_REG, {claims.back()},
      oracle::digest_bytes(oracle::epoch_digest(accepted)), accepted.messages(0).header().message_id());
   BOOST_REQUIRE_EQUAL(success(), deliver(eth_code, next));
   produce_block();
   BOOST_REQUIRE(!get_envelope(2).is_null());
   BOOST_CHECK_EQUAL(get_nodeownerreg(second)["reason"].as<uint64_t>(), audit::reason_tier_cap_reached);
   BOOST_CHECK((control->db().find<account_object, by_name>(second) == nullptr));
   produce_block(fc::seconds(120));
   produce_block();
   BOOST_REQUIRE_EQUAL(success(), chkcons());
   produce_block();
   BOOST_CHECK_EQUAL(current_epoch(), epoch + 2);
} FC_LOG_AND_RETHROW() }

// BAR's NodeOwnerRegistration contract emits a 65-byte uncompressed SEC1 key. A compressed EM key
// is well-formed protobuf but unusable identity input: dispatch must soft-drop it while committing
// the consensus envelope, with no sysio.roa registration or audit side effect.
BOOST_FIXTURE_TEST_CASE(node_owner_reg_with_compressed_actor_key_is_dropped, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch("ETHEREUM");
   const auto eth_code = fc::slug_name{"ETHEREUM"}.value;
   auto wire_key = k1_pubkey_bytes(get_public_key(CLAIM_ACCOUNT, "active"));
   auto eth_pub = fc::crypto::private_key::generate(
      fc::crypto::private_key::key_type::em).get_public_key();
   auto compressed_eth_key = em_pubkey_bytes(eth_pub);
   auto eth_address = fc::crypto::ethereum::address_to_bytes(eth_pub);
   auto payload = encode_node_owner_registration(
      CLAIM_ACCOUNT.to_string(), /*tier=*/2,
      sysio::opp::types::WIRE_KEY_TYPE_K1, wire_key, compressed_eth_key, eth_address);
   start_dispatch_chain();
   auto envelope = encode_envelope_with_one_attestation(
      current_epoch(), sysio::opp::types::ATTESTATION_TYPE_NODE_OWNER_REG, payload);

   BOOST_REQUIRE_EQUAL(success(), deliver(/*chain_code=*/eth_code, envelope));
   BOOST_REQUIRE(!get_envelope(1).is_null());
   BOOST_REQUIRE(get_nodeowner(CLAIM_ACCOUNT).is_null());
   BOOST_REQUIRE(get_nodeownerreg(CLAIM_ACCOUNT).is_null());
} FC_LOG_AND_RETHROW() }

// An uncompressed actor key with the right width and prefix but not on secp256k1 has no private key,
// so its link could never sign yet would be published in the OPERATORS roster. Dispatch soft-drops
// it like any unusable key: a valid point's y nudged off the curve; x = p; a real point whose x is
// spelled x + p (which reduces onto the curve, so only the canonical-range check refuses it); and
// the all-zero coordinates. The envelope still commits with no registration or audit row.
BOOST_FIXTURE_TEST_CASE(node_owner_reg_with_off_curve_actor_key_is_dropped, sysio_dispatch_tester) { try {
   namespace secp256k1 = sysio_system::test_support::secp256k1;
   bootstrap_for_dispatch("ETHEREUM");
   const auto eth_code = fc::slug_name{"ETHEREUM"}.value;
   const auto wire_key = k1_pubkey_bytes(get_public_key(CLAIM_ACCOUNT, "active"));
   const auto valid = em_uncompressed_pubkey_bytes(fc::crypto::private_key::generate(
      fc::crypto::private_key::key_type::em).get_public_key());
   constexpr size_t x_offset = 1;

   /// The uncompressed key with its x-coordinate replaced.
   const auto with_x = [](std::vector<char> key, const secp256k1::coordinate& x) {
      std::copy(x.begin(), x.end(), key.begin() + x_offset);
      return key;
   };

   auto nudged_y = valid;
   nudged_y.back() ^= char{0x01};   // y + 1 or y - 1: neither y nor p - y, so off the curve
   const auto prime_x = with_x(valid, secp256k1::field_prime());
   const auto small_x = secp256k1::smallest_x(true);
   const auto small_point = fc::em::public_key::serialize_uncompressed(secp256k1::compressed_key(0x02, small_x));
   const auto non_canonical_x =
      with_x(std::vector<char>(small_point.begin(), small_point.end()), secp256k1::plus_field_prime(small_x));
   auto zero_point = valid;
   std::fill(zero_point.begin() + x_offset, zero_point.end(), char{0});

   std::vector<std::string> claims;
   for (const auto& actor_key : {nudged_y, prime_x, non_canonical_x, zero_point}) {
      claims.push_back(encode_node_owner_registration(
         CLAIM_ACCOUNT.to_string(), /*tier=*/2, sysio::opp::types::WIRE_KEY_TYPE_K1, wire_key, actor_key,
         std::vector<uint8_t>(20, uint8_t{0x01})));
   }
   start_dispatch_chain();
   BOOST_REQUIRE_EQUAL(success(), deliver(/*chain_code=*/eth_code, encode_envelope_with_attestations(
      current_epoch(), sysio::opp::types::ATTESTATION_TYPE_NODE_OWNER_REG, claims)));
   BOOST_REQUIRE(get_nodeowner(CLAIM_ACCOUNT).is_null());
   // nodeownreg writes an audit row on every path that does not abort, so none means it never ran.
   BOOST_REQUIRE(get_nodeownerreg(CLAIM_ACCOUNT).is_null());
} FC_LOG_AND_RETHROW() }

// WSA-005: node-owner registration is bound to the EXACT Ethereum source outpost (NODE_OWNER_SRC_CHAIN
// = "ETHEREUM"), not merely to the EVM family. A claim proven-delivered from a DIFFERENT active EVM
// outpost — here the fixture's "ETH" chain — is dropped, with no Wire account / node-owner state
// created. This is the precise hole a CHAIN_KIND_EVM family gate would leave open: a second, unrelated
// EVM operator quorum (Polygon / Base / Arbitrum / …) forging an NFT deposit the Ethereum outpost
// never saw. deliver() still reaches consensus, so the drop is the source binding, not a missing
// delivery. The matched-chain control is `dispatch_routes_node_owner_reg_to_roa` above.
BOOST_FIXTURE_TEST_CASE(node_owner_reg_from_other_evm_outpost_is_dropped, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();   // registers "ETH" — an EVM outpost, but NOT the node-owner source
   // Register the real node-owner source too, so the ONLY thing wrong below is the delivering outpost.
   BOOST_REQUIRE_EQUAL(success(), push(CHAINS_ACCOUNT, chains_abi, CHAINS_ACCOUNT, "regchain"_n, mvo()
      ("kind", ChainKind::CHAIN_KIND_EVM)("code", "ETHEREUM")
      ("external_chain_id", 1)("name", std::string("ethereum-mainnet"))("description", std::string{})
      ("outpost", sysio_system::test_support::no_outpost_mvo())));
   const auto other_evm = fc::slug_name{"ETH"}.value;   // active EVM outpost, but not "ETHEREUM"

   auto wire_key  = k1_pubkey_bytes(get_public_key(CLAIM_ACCOUNT, "active"));
   auto eth_pub   = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em).get_public_key();
   auto eth_bytes = em_uncompressed_pubkey_bytes(eth_pub);
   auto eth_address = fc::crypto::ethereum::address_to_bytes(eth_pub);
   auto payload   = encode_node_owner_registration(
      CLAIM_ACCOUNT.to_string(), /*tier=*/2,
      sysio::opp::types::WIRE_KEY_TYPE_K1, wire_key, eth_bytes, eth_address);
   start_dispatch_chain();
   auto envelope  = encode_envelope_with_one_attestation(
      current_epoch(), sysio::opp::types::ATTESTATION_TYPE_NODE_OWNER_REG, payload);

   // Proven outpost = "ETH" (EVM, but not "ETHEREUM"); the exact-chain binding drops it. deliver()
   // still succeeds (no throw) and reaches consensus.
   BOOST_REQUIRE_EQUAL(success(), deliver(/*chain_code=*/other_evm, envelope));

   // Nothing was sent to sysio.roa: no node-owner registration and no audit row.
   BOOST_REQUIRE(get_nodeowner(CLAIM_ACCOUNT).is_null());
   BOOST_REQUIRE(get_nodeownerreg(CLAIM_ACCOUNT).is_null());
} FC_LOG_AND_RETHROW() }

// WSA-005 (cross-VM-family case): NodeOwnerRegistration carries no chain code, so msgch binds it to the
// exact Ethereum source outpost. A registration proven-delivered from a NON-EVM outpost (SOLANA) is
// dropped too — complementing `node_owner_reg_from_other_evm_outpost_is_dropped` (wrong EVM chain).
BOOST_FIXTURE_TEST_CASE(node_owner_reg_from_non_evm_outpost_is_dropped, sysio_dispatch_tester) { try {
   // Bootstrap SOLANA (SVM) as the scheduled outpost so its delivery reaches consensus and the drop is
   // exercised at the source binding, not the consensus gate.
   bootstrap_for_dispatch("SOLANA", ChainKind::CHAIN_KIND_SVM);
   const auto sol_code = fc::slug_name{"SOLANA"}.value;

   auto wire_key  = k1_pubkey_bytes(get_public_key(CLAIM_ACCOUNT, "active"));
   auto eth_pub   = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em).get_public_key();
   auto eth_bytes = em_uncompressed_pubkey_bytes(eth_pub);
   auto eth_address = fc::crypto::ethereum::address_to_bytes(eth_pub);
   auto payload   = encode_node_owner_registration(
      CLAIM_ACCOUNT.to_string(), /*tier=*/2,
      sysio::opp::types::WIRE_KEY_TYPE_K1, wire_key, eth_bytes, eth_address);
   start_dispatch_chain();
   auto envelope  = encode_envelope_with_one_attestation(
      current_epoch(), sysio::opp::types::ATTESTATION_TYPE_NODE_OWNER_REG, payload);

   // Proven outpost = SOLANA (SVM), not "ETHEREUM"; the exact-chain binding drops it. deliver() still
   // succeeds (no throw) and reaches consensus.
   BOOST_REQUIRE_EQUAL(success(), deliver(/*chain_code=*/sol_code, envelope));

   // Nothing was sent to sysio.roa: no node-owner registration and no audit row.
   BOOST_REQUIRE(get_nodeowner(CLAIM_ACCOUNT).is_null());
   BOOST_REQUIRE(get_nodeownerreg(CLAIM_ACCOUNT).is_null());
} FC_LOG_AND_RETHROW() }

/// Node-owner claims on a chain running sysio.system. A tier-2/3 claim lets the NFT holder pick any dot-free 1-12 char
/// name and control the account created for it; these cases pin what that control must not reach.
class node_owner_claim_tester : public sysio_dispatch_tester {
public:
   static constexpr auto     NODE_OWNER_SOURCE_CHAIN = "ETHEREUM";
   static constexpr uint32_t CLAIM_TIER              = 2;
   static constexpr auto     AUTH_MSG_ACCOUNT        = "auth.msg"_n;
   static constexpr auto     ONLINKAUTH_ACTION       = "onlinkauth"_n;
   static constexpr auto     AUTH_EXT_PERMISSION     = "auth.ext"_n;
   static constexpr auto     OTHER_PERMISSION        = "session"_n;
   static constexpr auto     RESERVED_SYSTEM_NAME    = "sysio.pwn"_n;
   /// Never created; only names the key a notification offers.
   static constexpr auto     REPLACEMENT_KEY_NAME    = "replacement"_n;
   static constexpr auto     SYSTEM_INIT_ACTION      = "init"_n;

   /// Parent and authority of each of an account's permissions, keyed by permission name.
   using permission_set = std::map<name, std::pair<name, authority>>;

   /// Deploy and initialize sysio.system; the base dispatch fixture runs without it.
   void deploy_system_contract() {
      set_code(config::system_account_name, contracts::system_wasm());
      set_abi(config::system_account_name, contracts::system_abi().data());
      produce_block();
      base_tester::push_action(config::system_account_name, SYSTEM_INIT_ACTION, config::system_account_name,
                               mvo()("version", 0)("core", CORE_SYM_STR));
      produce_block();
   }

   /// Deliver a NodeOwnerRegistration for `account` through the Ethereum outpost, as BAR.commitNode emits it.
   void claim_node_owner(name account, const public_key_type& wire_key) {
      const auto eth_key = fc::crypto::private_key::generate(
         fc::crypto::private_key::key_type::em).get_public_key();
      const auto eth_address = fc::crypto::ethereum::address_to_bytes(eth_key);
      const auto payload = encode_node_owner_registration(
         account.to_string(), CLAIM_TIER, sysio::opp::types::WIRE_KEY_TYPE_K1,
         k1_pubkey_bytes(wire_key), em_uncompressed_pubkey_bytes(eth_key), eth_address);
      const auto envelope = encode_envelope_with_one_attestation(
         current_epoch(), sysio::opp::types::ATTESTATION_TYPE_NODE_OWNER_REG, payload);
      BOOST_REQUIRE_EQUAL(success(), deliver(fc::slug_name{NODE_OWNER_SOURCE_CHAIN}.value, envelope));
      produce_blocks(2);
   }

   /// Claim `account` through the depot and assert the rejection every invalid name gets: a REJECTED / NAME_INVALID
   /// audit row, no registration and no account.
   void assert_claim_rejected_as_name_invalid(name account) {
      namespace audit_values = sysio_system::test_support::nodeownerreg;
      claim_node_owner(account, get_public_key(account, "active"));

      const auto audit = get_nodeownerreg(account);
      BOOST_REQUIRE(!audit.is_null());
      BOOST_CHECK_EQUAL(audit["status"].as<uint64_t>(), audit_values::status_rejected);
      BOOST_CHECK_EQUAL(audit["reason"].as<uint64_t>(), audit_values::reason_name_invalid);
      BOOST_CHECK(get_nodeowner(account).is_null());
      BOOST_CHECK(!account_exists(account));
   }

   /// Code an account can deploy on itself: it forwards every action it receives to sysio as a notification.
   static std::vector<uint8_t> notify_system_account_wasm() {
      std::ostringstream wast;
      wast << R"((module
         (import "env" "require_recipient" (func $require_recipient (param i64)))
         (func (export "apply") (param i64 i64 i64)
            (call $require_recipient (i64.const 0x)"
           << std::hex << config::system_account_name.to_uint64_t() << R"())
         )
      ))";
      return wast_to_wasm(wast.str());
   }

   /// Push auth.msg::onlinkauth as auth.msg; true when the transaction committed and the notification reached sysio.
   bool notify_onlinkauth(name user, name permission, const public_key_type& key) {
      signed_transaction trx;
      trx.actions.emplace_back(vector<permission_level>{{AUTH_MSG_ACCOUNT, config::active_name}}, AUTH_MSG_ACCOUNT,
                               ONLINKAUTH_ACTION, fc::raw::pack(onlinkauth_notification{user, permission, key}));
      set_transaction_headers(trx);
      trx.sign(get_private_key(AUTH_MSG_ACCOUNT, "active"), control->get_chain_id());
      bool delivered = false;
      try {
         const auto trace = push_transaction(trx);
         delivered = std::ranges::any_of(trace->action_traces, [](const action_trace& at) {
            return at.receiver == config::system_account_name && at.act.name == ONLINKAUTH_ACTION;
         });
      } catch (const fc::exception&) {
         delivered = false;
      }
      produce_block();
      return delivered;
   }

   /// Native newaccount creates only the account_object; metadata appears once code, abi or privilege is set.
   bool account_exists(name account) const {
      return control->db().find<account_object, by_name>(account) != nullptr;
   }

   /// Every permission of `account`, for before/after comparison.
   permission_set permissions_of(name account) const {
      permission_set out;
      const auto& db  = control->db();
      const auto& idx = db.get_index<permission_index, by_owner>();
      for (auto it = idx.lower_bound(boost::make_tuple(account)); it != idx.end() && it->owner == account; ++it) {
         const name parent = it->parent._id == 0 ? name{} : db.get<permission_object, by_id>(it->parent).name;
         out.emplace(it->name, std::make_pair(parent, it->auth.to_authority()));
      }
      return out;
   }
};

// auth.msg is not a system account, so whoever holds it controls its onlinkauth notification. That must reach sysio
// as an ordinary notification and change nothing: not sysio's owner, active, auth.ext or any other permission, and
// not a user's. A node-owner claim can no longer take the dotted name, so the fixture creates the account itself.
BOOST_FIXTURE_TEST_CASE(auth_msg_notification_changes_no_permission, node_owner_claim_tester) { try {
   create_account(CLAIM_ACCOUNT);
   bootstrap_for_dispatch(NODE_OWNER_SOURCE_CHAIN);
   create_account(AUTH_MSG_ACCOUNT);
   deploy_system_contract();

   set_code(AUTH_MSG_ACCOUNT, notify_system_account_wasm());
   produce_block();

   const auto replacement_key = get_public_key(REPLACEMENT_KEY_NAME, "active");
   const auto sysio_before    = permissions_of(config::system_account_name);
   const auto user_before     = permissions_of(CLAIM_ACCOUNT);
   BOOST_REQUIRE(!user_before.empty());
   for (const auto target : {config::system_account_name, CLAIM_ACCOUNT}) {
      for (const auto permission : {config::owner_name, config::active_name, AUTH_EXT_PERMISSION, OTHER_PERMISSION}) {
         BOOST_CHECK_MESSAGE(notify_onlinkauth(target, permission, replacement_key),
                             "onlinkauth for " << target.to_string() << "@" << permission.to_string()
                                               << " did not commit as a plain notification");
      }
   }
   BOOST_CHECK_MESSAGE(permissions_of(config::system_account_name) == sysio_before, "sysio permissions changed");
   BOOST_CHECK_MESSAGE(permissions_of(CLAIM_ACCOUNT) == user_before, "claimacct permissions changed");
} FC_LOG_AND_RETHROW() }

// No node owner may claim a name under the reserved sysio. prefix: the depot's claim is rejected as NAME_INVALID and
// no account is created.
BOOST_FIXTURE_TEST_CASE(node_owner_claim_rejects_reserved_system_name, node_owner_claim_tester) { try {
   bootstrap_for_dispatch(NODE_OWNER_SOURCE_CHAIN);
   deploy_system_contract();

   start_dispatch_chain();
   assert_claim_rejected_as_name_invalid(RESERVED_SYSTEM_NAME);
} FC_LOG_AND_RETHROW() }

// No node owner may claim a dotted name, which would sit under another account's prefix: auth.msg is rejected like
// any other invalid name.
BOOST_FIXTURE_TEST_CASE(node_owner_claim_rejects_dotted_name, node_owner_claim_tester) { try {
   bootstrap_for_dispatch(NODE_OWNER_SOURCE_CHAIN);
   deploy_system_contract();

   start_dispatch_chain();
   assert_claim_rejected_as_name_invalid(AUTH_MSG_ACCOUNT);
} FC_LOG_AND_RETHROW() }

/// Consensus never waits on the treasury: emissions run on the economic clock, so once every active
/// outpost has reached consensus and the wall clock has passed, chkcons advances the consensus epoch
/// even with no sysio.system deployed at all. Epoch 1 -> 2 retires a scheduled group, the advance
/// that records batch duty.
BOOST_FIXTURE_TEST_CASE(chkcons_advances_without_a_treasury, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   const auto eth_code = fc::slug_name{"ETH"}.value;

   // The genesis advance opens epoch 1 with BATCHOP's group scheduled.
   start_dispatch_chain();
   const uint32_t epoch0 = current_epoch();

   // operators_per_epoch == 1, so a single delivery is a strict majority of the group; apply_consensus
   // records the outpcons row for ETH at epoch0.
   auto operator_payload = encode_operator_action(
      sysio::opp::attestations::OperatorAction::ACTION_TYPE_DEPOSIT_REQUEST,
      sysio::opp::types::CHAIN_KIND_EVM,
      uwrit_op_eth_pubkey,
      /*chain_code_v=*/ eth_code,
      /*token_code_v=*/ eth_code,
      /*amount=*/ 1'000'000);
   auto envelope = encode_envelope_with_one_attestation(
      epoch0,
      sysio::opp::types::ATTESTATION_TYPE_OPERATOR_ACTION,
      operator_payload);
   BOOST_REQUIRE_EQUAL(success(), deliver(/*chain_code=*/eth_code, envelope));
   produce_blocks();   // land the deliver in its own block (this fixture's push does not)

   // Pass the wall clock (epoch_duration_sec == 60) so chkcons will fire advance, then refresh the head
   // so the subsequent push is stamped against the post-skip time and does not expire.
   produce_block(fc::seconds(120));
   produce_blocks();

   BOOST_REQUIRE_EQUAL(success(), chkcons());
   produce_blocks();
   BOOST_REQUIRE_EQUAL(current_epoch(), epoch0 + 1);
} FC_LOG_AND_RETHROW() }

// ═════════════════════════════════════════════════════════════════════════
// msgch::bootstrap economy guards. A missing economic clock or emissions config is a bootstrap
// DEFECT, not an operational state: without these guards the economic clock would tick with its
// emissions gate blocked (the gate never throws, by design) and the misconfiguration would surface
// only as empty payouts. The cases below cover each guard independently plus the fully-configured
// pass-through. The gate's own soft hold for the ECONOMIC reasons is covered in emissions_tests.
// ═════════════════════════════════════════════════════════════════════════

// Guard 0 — the economic clock is not configured (sysio.epoch::seteconomy never ran).
BOOST_FIXTURE_TEST_CASE(bootstrap_requires_economic_config, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch("ETH", ChainKind::CHAIN_KIND_EVM, /*with_economy=*/false);
   BOOST_REQUIRE_EQUAL(
      wasm_assert_msg("msgch::bootstrap: economic clock not configured -- sysio.epoch::seteconomy must run before bootstrap"),
      push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "bootstrap"_n, mvo()));
} FC_LOG_AND_RETHROW() }

// Guard 1 — emitcfg missing. This fixture deploys no sysio.system at all (setemitcfg / initt5
// never ran), which is exactly the never-configured deployment shape.
BOOST_FIXTURE_TEST_CASE(bootstrap_requires_emissions_config, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   BOOST_REQUIRE_EQUAL(
      wasm_assert_msg("msgch::bootstrap: emissions config missing -- sysio.system::setemitcfg must run before bootstrap"),
      push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "bootstrap"_n, mvo()));
} FC_LOG_AND_RETHROW() }

// Guard 2 — emitcfg present, t5state missing (the half-configured deployment: setemitcfg ran,
// initt5 was forgotten). Proves the SECOND check is independently reachable and reads t5state,
// not emitcfg again: guard 1 passes here, so a wrong table/account lookup or a shadowed copy of
// the first check would surface as the WRONG diagnostic (or no throw at all).
BOOST_FIXTURE_TEST_CASE(bootstrap_requires_emissions_state, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   deploy_system_with_emitcfg();   // setemitcfg only -- initt5 deliberately not run
   BOOST_REQUIRE_EQUAL(
      wasm_assert_msg("msgch::bootstrap: emissions state uninitialized -- sysio.system::initt5 must run before bootstrap"),
      push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "bootstrap"_n, mvo()));
} FC_LOG_AND_RETHROW() }

// Every guard passes — the genesis 0 -> 1 advance actually happens. Guards that always threw would
// look identical to the guards above, so this is the case that pins them as guards rather than a
// permanent bootstrap block.
BOOST_FIXTURE_TEST_CASE(bootstrap_advances_genesis_epoch_when_emissions_configured,
                        sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   setup_wire_token();   // payepoch pays WIRE out of sysio's token balance
   enable_epoch_advancement();        // setemitcfg + initt5

   BOOST_REQUIRE_EQUAL(current_epoch(), 0u);
   BOOST_REQUIRE_EQUAL(success(),
      push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "bootstrap"_n, mvo()));
   produce_blocks();
   BOOST_REQUIRE_EQUAL(current_epoch(), 1u);
} FC_LOG_AND_RETHROW() }

// The genesis advance needs every active outpost's schedule window, so `bootstrap` refuses while one
// active outpost has none and starts nothing: the network stays in its bootstrap window. Once that
// outpost's window is seated, the bootstrap starts every chain.
BOOST_FIXTURE_TEST_CASE(bootstrap_requires_every_active_outpost_scheduled, sysio_dispatch_tester) { try {
   constexpr std::string_view base_chain = "BASE";
   bootstrap_for_dispatch();
   setup_wire_token();
   enable_epoch_advancement();
   BOOST_REQUIRE_EQUAL(success(), push(EPOCH_ACCOUNT, epoch_abi, EPOCH_ACCOUNT, "setconfig"_n, mvo()
      ("chain_code", base_chain)("epoch_duration_sec", 60)("traffic_wait_sec", 0)("late_window_sec", 0)
      ("operators_per_epoch", 1)
      ("batch_operator_minimum_active", SCHEDULE_GROUPS)("batch_op_groups", SCHEDULE_GROUPS)
      ("epoch_retention_envelope_log_count", 200)));
   BOOST_REQUIRE_EQUAL(success(), push(CHAINS_ACCOUNT, chains_abi, CHAINS_ACCOUNT, "regchain"_n, mvo()
      ("kind", ChainKind::CHAIN_KIND_EVM)("code", base_chain)("external_chain_id", 8453)
      ("name", std::string("base-test"))("description", std::string{})
      ("outpost", sysio_system::test_support::no_outpost_mvo())));

   BOOST_REQUIRE_EQUAL(wasm_assert_msg("a chain's genesis advance requires its schedule window: run schbatchgps for "
                                       "the chain first"),
                       push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "bootstrap"_n, mvo()));
   BOOST_REQUIRE(get_row_by_account(EPOCH_ACCOUNT, EPOCH_ACCOUNT, "netgenesis"_n, "netgenesis"_n).empty());
   BOOST_REQUIRE_EQUAL(0u, current_epoch());

   // Both operators already hold the EVM link ETH needed.
   for (const name op : {BATCHOP, BATCHOP_NEXT}) {
      BOOST_REQUIRE_EQUAL(success(), sysio_system::test_support::served_chains::join(*this, op, base_chain));
   }
   BOOST_REQUIRE_EQUAL(success(), push(EPOCH_ACCOUNT, epoch_abi, EPOCH_ACCOUNT, "schbatchgps"_n,
                                       mvo()("chain_code", base_chain)));
   BOOST_REQUIRE_EQUAL(success(), push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "bootstrap"_n, mvo()));
   produce_blocks();
   BOOST_REQUIRE_EQUAL(1u, current_epoch());
   const auto base_state = get_row_by_id(EPOCH_ACCOUNT, EPOCH_ACCOUNT, "epochstate"_n, fc::slug_name{base_chain}.value);
   BOOST_REQUIRE_EQUAL(1u, epoch_abi.binary_to_variant("epoch_state", base_state, fixture_abi_yield_function())
                              ["current_epoch_index"].as<uint32_t>());
} FC_LOG_AND_RETHROW() }

// A scheduled chain accepts deliveries from its epoch 1: before its genesis advance a delivery is
// refused, and neither `chkcons` nor `evalcons` reaches consensus on or advances the chain.
BOOST_FIXTURE_TEST_CASE(deliveries_wait_for_the_chains_genesis, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   const auto eth_code = fc::slug_name{"ETH"}.value;
   const auto outpcons = [&] { return get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outpcons"_n, eth_code); };
   const auto envelope_for = [&](uint32_t epoch) {
      return encode_envelope_with_one_attestation(epoch, sysio::opp::types::ATTESTATION_TYPE_OPERATORS,
                                                  std::string{});
   };
   BOOST_REQUIRE_EQUAL(0u, current_epoch());
   BOOST_REQUIRE_EQUAL(wasm_assert_msg("deliver: the chain's epoch has not started; envelopes are accepted from its "
                                       "epoch 1"),
                       deliver(eth_code, envelope_for(0)));

   const auto crank = push_trace(MSGCH_ACCOUNT, msgch_abi, BATCHOP, "chkcons"_n, mvo()("chain_code", eth_code));
   BOOST_REQUIRE(crank && !crank->except);
   BOOST_REQUIRE_EQUAL(1u, crank->action_traces.size());   // no inline evalcons, no advance
   BOOST_REQUIRE_EQUAL(success(), push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "evalcons"_n,
                                       mvo()("chain_code", eth_code)("epoch_index", 0)));
   produce_blocks();
   BOOST_REQUIRE(outpcons().empty());
   BOOST_REQUIRE_EQUAL(0u, current_epoch());

   start_dispatch_chain();
   BOOST_REQUIRE_EQUAL(success(), deliver(eth_code, envelope_for(current_epoch())));
   produce_blocks();
   BOOST_REQUIRE(!outpcons().empty());
} FC_LOG_AND_RETHROW() }

// The network genesis is one-shot: `bootchain` waits for it, its first genesis advance writes the
// `netgenesis` marker, and `bootstrap` refuses to run again once it has happened.
BOOST_FIXTURE_TEST_CASE(bootstrap_is_the_one_network_genesis, sysio_dispatch_tester) { try {
   const auto network_genesis_row = [&] {
      return get_row_by_account(EPOCH_ACCOUNT, EPOCH_ACCOUNT, "netgenesis"_n, "netgenesis"_n);
   };
   bootstrap_for_dispatch();
   setup_wire_token();
   enable_epoch_advancement();

   BOOST_REQUIRE_EQUAL(wasm_assert_msg("bootchain: the network has not started; run bootstrap"),
      push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "bootchain"_n, mvo()("chain_code", dispatch_chain)));
   BOOST_REQUIRE(network_genesis_row().empty());
   BOOST_REQUIRE_EQUAL(success(), push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "bootstrap"_n, mvo()));
   produce_blocks();
   BOOST_REQUIRE(!network_genesis_row().empty());
   BOOST_REQUIRE_EQUAL(current_epoch(), 1u);
   BOOST_REQUIRE_EQUAL(wasm_assert_msg("bootstrap can only run before the network genesis"),
      push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "bootstrap"_n, mvo()));
} FC_LOG_AND_RETHROW() }

// A forged/invalid delivery cannot strand the epoch. SEC-102's semantic-header check runs at
// INGRESS (msgch::deliver's inbound_envelope_valid gate), so a forged envelope reverts on delivery
// and records no envelope row -- it can never reach the consensus tally and leave a phantom
// consensus_reached with no outpcons row. A subsequent VALID delivery reaches consensus normally and
// chkcons advances rather than waiting forever for a consensus row that an accepted-then-soft-dropped
// invalid winner would have left missing. Drives the production chkcons gate, not a direct
// epoch::advance.
BOOST_FIXTURE_TEST_CASE(forged_delivery_does_not_strand_chkcons, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   const auto eth_code = fc::slug_name{"ETH"}.value;
   start_dispatch_chain();
   const uint32_t epoch0 = current_epoch();

   auto operator_payload = encode_operator_action(
      sysio::opp::attestations::OperatorAction::ACTION_TYPE_DEPOSIT_REQUEST,
      sysio::opp::types::CHAIN_KIND_EVM,
      uwrit_op_eth_pubkey,
      /*chain_code_v=*/ eth_code,
      /*token_code_v=*/ eth_code,
      /*amount=*/ 1'000'000);
   const auto valid = encode_envelope_with_one_attestation(
      epoch0,
      sysio::opp::types::ATTESTATION_TYPE_OPERATOR_ACTION,
      operator_payload);

   // A forged copy: corrupt payload_checksum so the semantic header no longer recomputes.
   std::vector<char> forged;
   {
      sysio::opp::Envelope env;
      BOOST_REQUIRE(env.ParseFromArray(valid.data(), static_cast<int>(valid.size())));
      auto* h = env.mutable_messages(0)->mutable_header();
      std::string c = h->payload_checksum();
      c[0] ^= 0x01;
      h->set_payload_checksum(c);
      forged.resize(env.ByteSizeLong());
      env.SerializeToArray(forged.data(), static_cast<int>(forged.size()));
   }

   // Forged delivery is rejected at ingress -- nothing recorded, no phantom consensus.
   BOOST_REQUIRE_EQUAL(
      error("assertion failure with message: delivered envelope failed inbound-chain or "
            "semantic-header validation"),
      deliver(eth_code, forged));
   produce_blocks();

   // The valid delivery (operators_per_epoch == 1 => a strict majority) reaches consensus normally.
   BOOST_REQUIRE_EQUAL(success(), deliver(eth_code, valid));
   produce_blocks();

   // Pass the wall clock so chkcons fires advance; the epoch moves, so chkcons was NOT stranded
   // waiting on a missing consensus row.
   produce_block(fc::seconds(120));
   produce_blocks();
   BOOST_REQUIRE_EQUAL(success(), chkcons());
   produce_blocks();
   BOOST_REQUIRE_EQUAL(current_epoch(), epoch0 + 1);
} FC_LOG_AND_RETHROW() }

;

// ── SYNDICATE_LIQ / LIQ_YIELD -> sysio.synd ─────────────────────────────────

// SYNDICATE_LIQ routes to sysio.synd::onsynd with the envelope's identity, whether the user's key is
// AuthX-linked or not: sysio.synd holds every syndication as an item of the accepted envelope,
// minted into its own sysio.liq row, and no account is credited at intake. The per-outpost sequence
// is consumed only by a message that is held -- a replay is dropped, a gap is admitted. A malformed
// payload and an echoed DESYNDICATE_LIQ are dropped too, nothing aborts the envelope, and after the
// last attestation sysio.msgch closes the envelope with one `closeenv`.
BOOST_FIXTURE_TEST_CASE(msgch_routes_syndicate_liq_to_synd,
                        sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   setup_liq_for_dispatch();

   const auto eth    = fc::slug_name{"ETH"}.value;
   const auto liqeth = fc::slug_name{"LIQETH"}.value;
   // An EVM key nobody has linked yet.
   const auto stranger_key = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em);
   const auto stranger     = em_pubkey_bytes(stranger_key.get_public_key());
   constexpr auto EVM = ChainKind::CHAIN_KIND_EVM;
   start_dispatch_chain();
   const uint32_t epoch = current_epoch();

   const auto env = encode_envelope_with_mixed_attestations(epoch, {
      {ATTESTATION_TYPE_SYNDICATE_LIQ,   encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 5 * LIQ_UNIT, 1)},
      {ATTESTATION_TYPE_SYNDICATE_LIQ,   encode_syndicate_liq(eth, EVM, stranger,            liqeth, 3 * LIQ_UNIT, 2)},
      // sequence 2 again: a replay, dropped by sysio.synd
      {ATTESTATION_TYPE_SYNDICATE_LIQ,   encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 4 * LIQ_UNIT, 2)},
      // not a SyndicateLIQ at all
      {ATTESTATION_TYPE_SYNDICATE_LIQ,   std::string(1, '\x0a')},
      // a depot -> outpost type echoed back inbound
      {ATTESTATION_TYPE_DESYNDICATE_LIQ, encode_desyndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 1 * LIQ_UNIT, 77)},
      // a gap after the last admitted sequence is fine
      {ATTESTATION_TYPE_SYNDICATE_LIQ,   encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 1 * LIQ_UNIT, 9)},
   });
   const auto trace = deliver_trace(/*proven=*/ eth, env);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);
   const auto console = all_console(trace);

   // Parent actions precede their inline receipt entries in the flat trace, not execution order.
   // Only the three accepted intakes emit a receipt; the replay does not.
   const auto actions = synd_actions(trace);
   const std::vector<name> expected_actions{"onsynd"_n,   "onsynd"_n,    "onsynd"_n,    "onsynd"_n,
                                            "closeenv"_n, "logintake"_n, "logintake"_n, "logintake"_n};
   BOOST_REQUIRE_EQUAL_COLLECTIONS(actions.begin(), actions.end(), expected_actions.begin(), expected_actions.end());
   BOOST_CHECK_NE(std::string::npos, console.find("sysio.synd::onsynd: DROP -- replayed sequence"));

   // The linked and the unlinked key are held alike; nobody is credited.
   const auto items = synd_items();
   BOOST_REQUIRE_EQUAL(3u, items.size());
   BOOST_CHECK(uwrit_op_eth_pubkey == items[0]["pubkey"].as<std::vector<char>>());
   BOOST_CHECK(stranger == items[1]["pubkey"].as<std::vector<char>>());
   BOOST_CHECK(uwrit_op_eth_pubkey == items[2]["pubkey"].as<std::vector<char>>());
   BOOST_CHECK_EQUAL(5 * LIQ_UNIT, items[0]["amount"].as<int64_t>());
   BOOST_CHECK_EQUAL(3 * LIQ_UNIT, items[1]["amount"].as<int64_t>());
   BOOST_CHECK_EQUAL(1 * LIQ_UNIT, items[2]["amount"].as<int64_t>());
   for (const auto& item : items) {
      BOOST_CHECK_EQUAL("SYNDICATION", item["kind"].as_string());
      BOOST_CHECK_EQUAL("CHAIN_KIND_EVM", item["chain_kind"].as_string());
      BOOST_CHECK_EQUAL(epoch, item["epoch_index"].as<uint32_t>());
   }
   BOOST_CHECK_EQUAL(9 * LIQ_UNIT, liq_balance(SYND_ACCOUNT));
   BOOST_CHECK_EQUAL(0, liq_balance(UWRIT_OP));
   BOOST_CHECK_EQUAL(9 * LIQ_UNIT, liq_supply());
   BOOST_CHECK_EQUAL(0, liq_pending());
   const auto cursor = synd_cursor("ETH");
   BOOST_REQUIRE(!cursor.is_null());
   BOOST_CHECK_EQUAL(9u, cursor["last_sequence"].as<uint64_t>());
   BOOST_CHECK_EQUAL(0u, cursor["last_epoch"].as<uint64_t>());

   // The envelope carries the digest msgch accepted, and closeenv left it WAITING.
   const auto envelope = synd_envelope("ETH", "LIQETH", epoch);
   BOOST_REQUIRE(!envelope.is_null());
   BOOST_CHECK_EQUAL("WAITING", envelope["state"].as_string());
   BOOST_CHECK_EQUAL(9 * LIQ_UNIT, envelope["synd_total"].as<int64_t>());
   BOOST_CHECK_EQUAL(3u, envelope["item_count"].as<uint32_t>());
   BOOST_CHECK_EQUAL(accepted_envelope_digest(eth), envelope["digest"].as<fc::sha256>());

   const auto receipts = synd_action_data(trace, "logintake"_n);
   const std::array<uint64_t, 3> sequences{1, 2, 9};
   BOOST_REQUIRE_EQUAL(receipts.size(), items.size());
   for (size_t i = 0; i < receipts.size(); ++i) {
      const auto& receipt = receipts[i]["receipt"];
      BOOST_CHECK_EQUAL(receipt["item_id"].as_uint64(), items[i]["id"].as_uint64());
      BOOST_CHECK_EQUAL(receipt["sequence"].as_uint64(), sequences[i]);
      BOOST_CHECK_EQUAL(receipt["epoch_index"].as_uint64(), epoch);
      BOOST_CHECK_EQUAL(receipt["digest"].as<fc::sha256>(), accepted_envelope_digest(eth));
      BOOST_CHECK_EQUAL(receipt["amount"].as_uint64(), items[i]["amount"].as_uint64());
      BOOST_CHECK(receipt["pubkey"].as<std::vector<char>>() == items[i]["pubkey"].as<std::vector<char>>());
   }

   // Linking the stranger's key later credits nothing at intake: the item stays held.
   create_accounts({"stranger"_n});
   produce_blocks();
   create_eth_authex_link("stranger"_n, stranger_key);
   BOOST_CHECK_EQUAL(0, liq_balance("stranger"_n));
   BOOST_CHECK_EQUAL(3u, synd_items().size());
   BOOST_CHECK_EQUAL(9 * LIQ_UNIT, liq_balance(SYND_ACCOUNT));
} FC_LOG_AND_RETHROW() }

// Retired payloads must be inert and must not prevent current LIQ traffic in
// the same envelope from reaching the syndication contract.
BOOST_FIXTURE_TEST_CASE(retired_attestations_do_not_mutate_collateral_or_block_liq,
                        sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   setup_liq_for_dispatch();
   const auto eth = fc::slug_name{"ETH"}.value;
   const auto liqeth = fc::slug_name{"LIQETH"}.value;
   std::vector<typed_attestation> entries;
   for (auto type : {ATTESTATION_TYPE_OPERATOR_ACTION}) {
      entries.emplace_back(type, std::string(1, '\x0a'));
   }
   entries.emplace_back(ATTESTATION_TYPE_SYNDICATE_LIQ,
      encode_syndicate_liq(eth, ChainKind::CHAIN_KIND_EVM, uwrit_op_eth_pubkey,
                          liqeth, LIQ_UNIT, 1));
   constexpr int32_t removed_reward_type = 60950;
   constexpr int32_t removed_reserve_create_type = 60958;
   constexpr int32_t removed_pretoken_purchase_type = 3004;
   constexpr int32_t removed_pretoken_yield_type = 3006;
   constexpr int32_t removed_wire_purchase_type = 60930;
   constexpr int32_t removed_reserve_cancel_type = 60959;
   constexpr int32_t removed_reserve_cancelled_type = 60960;
   constexpr int32_t removed_reserve_ready_type = 60961;
   constexpr int32_t removed_reserve_snapshot_type = 43520;
   constexpr int32_t removed_emissions_blocked_type = 60962;
   constexpr int32_t removed_swap_request_type = 60934;
   constexpr int32_t removed_swap_remit_type = 60944;
   constexpr int32_t removed_underwrite_commit_type = 60953;
   constexpr int32_t removed_swap_revert_type = 60955;
   constexpr int32_t removed_deposit_revert_type = 60956;
   constexpr int32_t removed_stake_type = 3001;
   constexpr int32_t removed_unstake_type = 3002;
   constexpr int32_t removed_stake_update_type = 60928;
   constexpr int32_t removed_stake_result_type = 60951;
   constexpr int32_t removed_processing_error_type = 60952;
   constexpr int32_t removed_challenge_response_type = 60932;
   constexpr int32_t removed_challenge_request_type = 60945;
   constexpr int32_t undeclared_type = 65000;
   start_dispatch_chain();
   const auto trace = deliver_trace(eth,
      encode_envelope_with_mixed_attestations(current_epoch(), entries, {}, {},
                                             {removed_reward_type, removed_reserve_create_type,
                                              removed_pretoken_purchase_type, removed_pretoken_yield_type,
                                              removed_wire_purchase_type,
                                              removed_reserve_cancel_type, removed_reserve_cancelled_type,
                                              removed_reserve_ready_type, removed_reserve_snapshot_type,
                                              removed_emissions_blocked_type, removed_swap_request_type,
                                              removed_swap_remit_type, removed_underwrite_commit_type,
                                              removed_swap_revert_type, removed_deposit_revert_type,
                                              removed_stake_type, removed_unstake_type,
                                              removed_stake_update_type, removed_stake_result_type,
                                              removed_processing_error_type,
                                              removed_challenge_response_type,
                                              removed_challenge_request_type, undeclared_type}));
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);
   BOOST_CHECK(get_operator(UWRIT_OP)["balances"].get_array().empty());
   BOOST_CHECK(get_wtdw(0).is_null());
   BOOST_CHECK(get_dclaim_row("unmapped"_n, "unmapped_token", 1).is_null());
   BOOST_CHECK(get_dclaim_row("pclaims"_n, "pending_claim", UWRIT_OP.to_uint64_t()).is_null());
   BOOST_REQUIRE_EQUAL(1u, synd_items().size());
   BOOST_CHECK_EQUAL(LIQ_UNIT, liq_supply());
   BOOST_CHECK_EQUAL(LIQ_UNIT, liq_balance(SYND_ACCOUNT));
} FC_LOG_AND_RETHROW() }

// sysio.msgch forwards each message's outpost custody total verbatim as the last argument of
// `onsynd` and `onyield`: every syndication and yield report of one envelope carries its own reading.
BOOST_FIXTURE_TEST_CASE(msgch_forwards_the_custody_total_to_synd,
                        sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   setup_liq_for_dispatch();

   const auto eth    = fc::slug_name{"ETH"}.value;
   const auto liqeth = fc::slug_name{"LIQETH"}.value;
   constexpr auto EVM = ChainKind::CHAIN_KIND_EVM;
   // The custody the outpost read after each lock and after the claim, 1 base unit apart from any
   // amount so a forwarded amount cannot pass for the total.
   const uint64_t first_total  = 5 * LIQ_UNIT + 1;
   const uint64_t second_total = 8 * LIQ_UNIT + 1;
   const uint64_t yield_total  = 10 * LIQ_UNIT + 1;

   start_dispatch_chain();
   const auto env = encode_envelope_with_mixed_attestations(current_epoch(), {
      {ATTESTATION_TYPE_SYNDICATE_LIQ,
       encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 5 * LIQ_UNIT, 1, first_total)},
      {ATTESTATION_TYPE_SYNDICATE_LIQ,
       encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 3 * LIQ_UNIT, 2, second_total)},
      {ATTESTATION_TYPE_LIQ_YIELD, encode_liq_yield(eth, liqeth, 2 * LIQ_UNIT, 3, 42, yield_total)},
   });
   const auto trace = deliver_trace(/*proven=*/ eth, env);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);

   const auto syndications = synd_action_data(trace, "onsynd"_n);
   BOOST_REQUIRE_EQUAL(2u, syndications.size());
   BOOST_CHECK_EQUAL(5 * LIQ_UNIT, syndications[0]["amount"].as<int64_t>());
   BOOST_CHECK_EQUAL(first_total, syndications[0]["total_syndicated"].as_uint64());
   BOOST_CHECK_EQUAL(3 * LIQ_UNIT, syndications[1]["amount"].as<int64_t>());
   BOOST_CHECK_EQUAL(second_total, syndications[1]["total_syndicated"].as_uint64());
   const auto reports = synd_action_data(trace, "onyield"_n);
   BOOST_REQUIRE_EQUAL(1u, reports.size());
   BOOST_CHECK_EQUAL(2 * LIQ_UNIT, reports[0]["amount"].as<int64_t>());
   BOOST_CHECK_EQUAL(yield_total, reports[0]["total_syndicated"].as_uint64());
   // Forwarding changes nothing about intake: both syndications and the report are held.
   BOOST_CHECK_EQUAL(3u, synd_items().size());
   BOOST_CHECK_EQUAL(8 * LIQ_UNIT, liq_supply());
} FC_LOG_AND_RETHROW() }

// The user's key family must be the proven outpost's own. A Solana-family key inside an
// Ethereum envelope is dropped by msgch before it reaches sysio.synd, whether an account has linked
// it or not; the EVM syndication beside them is still held and is the only sequence consumed.
BOOST_FIXTURE_TEST_CASE(syndicate_liq_refuses_a_key_of_another_chain_family,
                        sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   setup_liq_for_dispatch();

   const auto eth    = fc::slug_name{"ETH"}.value;
   const auto liqeth = fc::slug_name{"LIQETH"}.value;
   constexpr auto EVM = ChainKind::CHAIN_KIND_EVM;
   constexpr auto SVM = ChainKind::CHAIN_KIND_SVM;
   // A Solana key the underwriter has linked, and one nobody has.
   // SVM links exist only through a signed createlink.
   const auto linked_sol_priv = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::ed);
   const auto linked_sol_key = linked_sol_priv.get_public_key();
   const auto linked_sol_raw = linked_sol_key.get<fc::crypto::ed::public_key_shim>().serialize();
   const std::vector<char> linked_sol(linked_sol_raw.begin(), linked_sol_raw.end());
   const uint64_t link_nonce = control->head().block_time().time_since_epoch().count() / 1000;
   BOOST_REQUIRE_EQUAL(success(), push(
      AUTHEX_ACCOUNT, authex_abi, UWRIT_OP, "createlink"_n, mvo()
         ("chain_kind", SVM)("account", UWRIT_OP.to_string())
         ("sig", sign_createlink(linked_sol_priv, UWRIT_OP.to_string(), SVM, link_nonce))
         ("pub_key", linked_sol_key)("nonce", link_nonce)));
   produce_block();
   const auto stranger_sol_raw = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::ed)
                                    .get_public_key().get<fc::crypto::ed::public_key_shim>().serialize();
   const std::vector<char> stranger_sol(stranger_sol_raw.begin(), stranger_sol_raw.end());

   start_dispatch_chain();
   const auto env = encode_envelope_with_mixed_attestations(current_epoch(), {
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, SVM, linked_sol,          liqeth, 5 * LIQ_UNIT, 1)},
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, SVM, stranger_sol,        liqeth, 3 * LIQ_UNIT, 2)},
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 2 * LIQ_UNIT, 3)},
   });
   const auto trace = deliver_trace(/*proven=*/ eth, env);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);
   const auto console = all_console(trace);

   const auto actions = synd_actions(trace);
   BOOST_REQUIRE_EQUAL(3u, actions.size());
   BOOST_CHECK_EQUAL("onsynd"_n, actions[0]);
   BOOST_CHECK_EQUAL("closeenv"_n, actions[1]);
   BOOST_CHECK_EQUAL("logintake"_n, actions[2]);
   const auto receipts = synd_action_data(trace, "logintake"_n);
   BOOST_REQUIRE_EQUAL(receipts.size(), 1u);
   BOOST_CHECK_EQUAL(receipts[0]["receipt"]["sequence"].as_uint64(), 3u);
   const auto items = synd_items();
   BOOST_REQUIRE_EQUAL(1u, items.size());
   BOOST_CHECK(uwrit_op_eth_pubkey == items[0]["pubkey"].as<std::vector<char>>());
   BOOST_CHECK_EQUAL(2 * LIQ_UNIT, liq_balance(SYND_ACCOUNT));
   BOOST_CHECK_EQUAL(0, liq_balance(UWRIT_OP));
   BOOST_CHECK_EQUAL(2 * LIQ_UNIT, liq_supply());
   const auto cursor = synd_cursor("ETH");
   BOOST_REQUIRE(!cursor.is_null());
   BOOST_CHECK_EQUAL(3u, cursor["last_sequence"].as<uint64_t>());
   const std::string dropped = "msgch::dispatch_syndicate_liq: DROP attestation -- user kind CHAIN_KIND_SVM";
   const auto first = console.find(dropped);
   BOOST_REQUIRE_NE(std::string::npos, first);
   BOOST_CHECK_NE(std::string::npos, console.find(dropped, first + dropped.size()));
} FC_LOG_AND_RETHROW() }

// LIQ_YIELD routes to sysio.synd::onyield, which holds the amount as a number: nothing is minted and
// nothing pends, and the report's outpost epoch is stamped on the cursor. Every refusal is dropped
// without aborting the envelope: by msgch, a payload claiming another chain, a token that is not an
// active liq token (a plain ERC20, an unregistered code), a non-positive or oversized amount and a
// malformed payload; by sysio.synd, a liq token with no shadow, an unlinked pubkey of the wrong
// shape and a replayed sequence.
BOOST_FIXTURE_TEST_CASE(liq_yield_is_held_by_synd_and_refusals_are_dropped,
                        sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   setup_liq_for_dispatch();

   const auto eth     = fc::slug_name{"ETH"}.value;
   const auto solana  = fc::slug_name{"SOLANA"}.value;
   const auto liqeth  = fc::slug_name{"LIQETH"}.value;
   const auto liqtwo  = fc::slug_name{"LIQTWO"}.value;
   const auto usdceth = fc::slug_name{"USDCETH"}.value;
   const auto liqnone = fc::slug_name{"LIQNONE"}.value;
   constexpr auto EVM = ChainKind::CHAIN_KIND_EVM;
   constexpr int64_t oversized = std::numeric_limits<int64_t>::max();
   const std::vector<char> evm_address(20, '\x0c');   // an address, not the 33-byte pubkey a link holds
   start_dispatch_chain();
   const uint32_t epoch = current_epoch();

   const auto env = encode_envelope_with_mixed_attestations(epoch, {
      {ATTESTATION_TYPE_LIQ_YIELD,     encode_liq_yield(eth, liqeth, 7 * LIQ_UNIT, 1, 42)},
      // claims another chain than the proven outpost
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(solana, EVM, uwrit_op_eth_pubkey, liqeth, 1 * LIQ_UNIT, 2)},
      // an ERC20, an unregistered code, a liq token without a shadow
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, usdceth, 1 * LIQ_UNIT, 3)},
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqnone, 1 * LIQ_UNIT, 4)},
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqtwo,  1 * LIQ_UNIT, 5)},
      // amounts the fail-closed gate refuses
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, -1,        6)},
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, oversized, 7)},
      // not a pubkey the chain family could ever link
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, EVM, evm_address, liqeth, 1 * LIQ_UNIT, 8)},
      // yield refusals: another chain, not a liq token, a replayed sequence, malformed
      {ATTESTATION_TYPE_LIQ_YIELD,     encode_liq_yield(solana, liqeth,  1 * LIQ_UNIT, 9,  43)},
      {ATTESTATION_TYPE_LIQ_YIELD,     encode_liq_yield(eth,    usdceth, 1 * LIQ_UNIT, 10, 43)},
      {ATTESTATION_TYPE_LIQ_YIELD,     encode_liq_yield(eth,    liqeth,  1 * LIQ_UNIT, 1,  44)},
      {ATTESTATION_TYPE_LIQ_YIELD,     std::string(1, '\x0a')},
   });
   const auto trace = deliver_trace(/*proven=*/ eth, env);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);
   const auto console = all_console(trace);

   const auto items = synd_items();
   BOOST_REQUIRE_EQUAL(1u, items.size());
   BOOST_CHECK_EQUAL("YIELD", items[0]["kind"].as_string());
   BOOST_CHECK_EQUAL(7 * LIQ_UNIT, items[0]["amount"].as<int64_t>());
   BOOST_CHECK_EQUAL(0, liq_pending());
   BOOST_CHECK_EQUAL(0, liq_supply());
   BOOST_CHECK_EQUAL(0, liq_balance(SYND_ACCOUNT));
   BOOST_CHECK_EQUAL(0, liq_balance(UWRIT_OP));
   const auto cursor = synd_cursor("ETH");
   BOOST_REQUIRE(!cursor.is_null());
   BOOST_CHECK_EQUAL(1u,  cursor["last_sequence"].as<uint64_t>());
   BOOST_CHECK_EQUAL(42u, cursor["last_epoch"].as<uint64_t>());
   const auto envelope = synd_envelope("ETH", "LIQETH", epoch);
   BOOST_REQUIRE(!envelope.is_null());
   BOOST_CHECK_EQUAL("WAITING", envelope["state"].as_string());
   BOOST_CHECK_EQUAL(7 * LIQ_UNIT, envelope["yield_total"].as<int64_t>());
   BOOST_CHECK_EQUAL(0u, envelope["synd_total"].as<uint64_t>());

   BOOST_CHECK_NE(std::string::npos, console.find(
      "msgch::dispatch_syndicate_liq: DROP attestation -- payload chain_code="));
   BOOST_CHECK_NE(std::string::npos, console.find(
      "msgch::dispatch_syndicate_liq: DROP attestation -- token is not an active liq token"));
   BOOST_CHECK_NE(std::string::npos, console.find("sysio.synd::onsynd: DROP -- token_code has no shadow symbol"));
   BOOST_CHECK_NE(std::string::npos, console.find("sysio.synd::onsynd: DROP -- pubkey does not fit the chain family"));
   BOOST_CHECK_NE(std::string::npos, console.find(
      "msgch::dispatch_liq_yield: DROP attestation -- payload chain_code="));
   BOOST_CHECK_NE(std::string::npos, console.find(
      "msgch::dispatch_liq_yield: DROP attestation -- token is not an active liq token"));
   BOOST_CHECK_NE(std::string::npos, console.find("sysio.synd::onyield: DROP -- replayed sequence"));
} FC_LOG_AND_RETHROW() }

// Review Focus 3: an envelope whose attestations carry no syndication value -- here an echoed
// DESYNDICATE_LIQ and syndication messages msgch itself drops -- sends sysio.synd nothing, not even
// a `closeenv`, and leaves no row there.
BOOST_FIXTURE_TEST_CASE(an_envelope_without_syndication_value_touches_synd_not_at_all,
                        sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   setup_liq_for_dispatch();

   const auto eth     = fc::slug_name{"ETH"}.value;
   const auto solana  = fc::slug_name{"SOLANA"}.value;
   const auto liqeth  = fc::slug_name{"LIQETH"}.value;
   const auto usdceth = fc::slug_name{"USDCETH"}.value;
   constexpr auto EVM = ChainKind::CHAIN_KIND_EVM;
   start_dispatch_chain();
   const auto env = encode_envelope_with_mixed_attestations(current_epoch(), {
      {ATTESTATION_TYPE_DESYNDICATE_LIQ,
       encode_desyndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 1 * LIQ_UNIT, 77)},
      {ATTESTATION_TYPE_SYNDICATE_LIQ,   encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, usdceth, 1 * LIQ_UNIT, 1)},
      {ATTESTATION_TYPE_LIQ_YIELD,       encode_liq_yield(solana, liqeth, 1 * LIQ_UNIT, 2, 1)},
   });
   const auto trace = deliver_trace(/*proven=*/ eth, env);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);

   BOOST_CHECK(synd_actions(trace).empty());
   for (auto table : { "envelopes"_n, "items"_n, "ledger"_n, "syndcursors"_n })
      BOOST_CHECK(synd_rows(table).empty());
   BOOST_CHECK(get_row_by_account(SYND_ACCOUNT, SYND_ACCOUNT, "syndcounters"_n, "syndcounters"_n).empty());
} FC_LOG_AND_RETHROW() }

// Without a token registry there is no active liq token, so the envelope is delivered and the
// attestations dropped before msgch would send anything to a sysio.liq that does not exist.
BOOST_FIXTURE_TEST_CASE(liq_attestations_are_dropped_without_a_token_registry,
                        sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();

   const auto eth    = fc::slug_name{"ETH"}.value;
   const auto liqeth = fc::slug_name{"LIQETH"}.value;
   start_dispatch_chain();
   const auto env = encode_envelope_with_mixed_attestations(current_epoch(), {
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, ChainKind::CHAIN_KIND_EVM, uwrit_op_eth_pubkey,
                                                            liqeth, 1 * LIQ_UNIT, 1)},
      {ATTESTATION_TYPE_LIQ_YIELD,     encode_liq_yield(eth, liqeth, 1 * LIQ_UNIT, 2, 1)},
   });
   const auto trace = deliver_trace(/*proven=*/ eth, env);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);
   const auto console = all_console(trace);
   BOOST_CHECK_NE(std::string::npos, console.find(
      "msgch::dispatch_syndicate_liq: DROP attestation -- token is not an active liq token"));
   BOOST_CHECK_NE(std::string::npos, console.find(
      "msgch::dispatch_liq_yield: DROP attestation -- token is not an active liq token"));
} FC_LOG_AND_RETHROW() }

// ── The emergency stop (sysio.andon) ─────────────────────────────────────────

// A pulled sysio.andon cord freezes nothing on the envelope path: sysio.msgch accepts the envelope, routes
// every syndication to sysio.synd, which holds it exactly as it does unfrozen, and closes the envelope with
// `closeenv`, whose queue step prints that it waits and aborts nothing.
BOOST_FIXTURE_TEST_CASE(a_pulled_andon_cord_leaves_deliveries_running, sysio_dispatch_tester) { try {
   namespace andon = sysio_system::test_support::andon;
   bootstrap_for_dispatch();
   setup_liq_for_dispatch();
   abi_serializer andon_abi;
   andon::deploy(*this, andon_abi, contracts::andon_wasm(), contracts::andon_abi());
   BOOST_REQUIRE_EQUAL(success(), andon::pull(*this, andon_abi));

   const auto eth    = fc::slug_name{"ETH"}.value;
   const auto liqeth = fc::slug_name{"LIQETH"}.value;
   constexpr auto EVM = ChainKind::CHAIN_KIND_EVM;
   start_dispatch_chain();
   const uint32_t epoch = current_epoch();
   const auto env = encode_envelope_with_mixed_attestations(epoch, {
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 5 * LIQ_UNIT, 1)},
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 3 * LIQ_UNIT, 2)},
   });
   const auto trace = deliver_trace(/*proven=*/ eth, env);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);
   const auto actions = synd_actions(trace);
   const std::vector<name> expected_actions{"onsynd"_n, "onsynd"_n, "closeenv"_n, "logintake"_n, "logintake"_n};
   BOOST_REQUIRE_EQUAL_COLLECTIONS(actions.begin(), actions.end(), expected_actions.begin(), expected_actions.end());
   BOOST_REQUIRE(synd_action_data(trace, "logrelease"_n).empty());
   BOOST_CHECK_NE(std::string::npos,
                  all_console(trace).find("sysio.synd::queue: the andon cord is pulled; releases, deliveries and "
                                          "burns wait for the clear"));
   BOOST_REQUIRE_EQUAL(2u, synd_items().size());
   BOOST_CHECK_EQUAL(8 * LIQ_UNIT, liq_balance(SYND_ACCOUNT));
   BOOST_CHECK_EQUAL(8 * LIQ_UNIT, liq_supply());
   BOOST_CHECK_EQUAL("WAITING", synd_envelope("ETH", "LIQETH", epoch)["state"].as_string());
} FC_LOG_AND_RETHROW() }

// A pulled sysio.andon cord leaves `sysio.epoch::advance` running: the genesis advance inline from
// `sysio.msgch::bootstrap` moves the epoch from 0 to 1 exactly as it does unfrozen.
BOOST_FIXTURE_TEST_CASE(a_pulled_andon_cord_leaves_advance_running, sysio_dispatch_tester) { try {
   namespace andon = sysio_system::test_support::andon;
   bootstrap_for_dispatch();
   // Deployed before sysio.system is set up, while a new account's code needs no RAM grant.
   abi_serializer andon_abi;
   andon::deploy(*this, andon_abi, contracts::andon_wasm(), contracts::andon_abi());
   BOOST_REQUIRE_EQUAL(success(), andon::pull(*this, andon_abi));
   setup_wire_token();
   enable_epoch_advancement();

   BOOST_REQUIRE_EQUAL(current_epoch(), 0u);
   BOOST_REQUIRE_EQUAL(success(), push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "bootstrap"_n, mvo()));
   produce_blocks();
   BOOST_REQUIRE_EQUAL(current_epoch(), 1u);
} FC_LOG_AND_RETHROW() }

// ── The solvency check (sysio.synd) through a delivered envelope ─────────────

// Review focus 3: sysio.msgch sends an envelope's messages to sysio.synd as inline actions, and each
// `onsynd`'s inline mint runs before the next message (depth-first), so each syndication is compared with
// the outstanding after its own mint. Two syndications carrying the custody read after each lock are both
// exact; the yield report after them carries the custody after its claim and reads as an excess of the
// claimed yield. Nothing is recorded and the cord stays clear.
BOOST_FIXTURE_TEST_CASE(each_syndication_of_an_envelope_is_compared_after_its_own_mint,
                        sysio_dispatch_tester) { try {
   namespace andon = sysio_system::test_support::andon;
   bootstrap_for_dispatch();
   abi_serializer andon_abi;
   andon::deploy(*this, andon_abi, contracts::andon_wasm(), contracts::andon_abi());
   setup_liq_for_dispatch();

   const auto eth    = fc::slug_name{"ETH"}.value;
   const auto liqeth = fc::slug_name{"LIQETH"}.value;
   constexpr auto EVM = ChainKind::CHAIN_KIND_EVM;
   start_dispatch_chain();
   const auto env = encode_envelope_with_mixed_attestations(current_epoch(), {
      {ATTESTATION_TYPE_SYNDICATE_LIQ,
       encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 5 * LIQ_UNIT, 1, 5 * LIQ_UNIT)},
      {ATTESTATION_TYPE_SYNDICATE_LIQ,
       encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 3 * LIQ_UNIT, 2, 8 * LIQ_UNIT)},
      {ATTESTATION_TYPE_LIQ_YIELD, encode_liq_yield(eth, liqeth, 2 * LIQ_UNIT, 3, 42, 10 * LIQ_UNIT)},
   });
   const auto trace = deliver_trace(/*proven=*/ eth, env);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);
   const auto console = all_console(trace);
   BOOST_CHECK_EQUAL(std::string::npos, console.find("sysio.synd::onsynd: EXCESS"));
   BOOST_CHECK_EQUAL(std::string::npos, console.find("SHORTFALL"));
   BOOST_CHECK_NE(std::string::npos, console.find("sysio.synd::onyield: EXCESS -- reported " +
                                                  std::to_string(10 * LIQ_UNIT) + " outstanding " +
                                                  std::to_string(8 * LIQ_UNIT)));
   BOOST_CHECK(synd_rows("mismatch"_n).empty());
   BOOST_CHECK(get_row_by_account(andon::account, andon::account, "cord"_n, "cord"_n).empty());
   BOOST_CHECK_EQUAL(3u, synd_items().size());
   BOOST_CHECK_EQUAL(8 * LIQ_UNIT, liq_supply());
} FC_LOG_AND_RETHROW() }

// Review focus 4: a custody shortfall in a delivered envelope writes its `mismatch` row and pulls the depot
// cord from inside the consensus transaction; the envelope is accepted, both syndications are held, and
// the epoch still advances through the consensus crank.
BOOST_FIXTURE_TEST_CASE(a_custody_shortfall_pulls_the_cord_and_the_epoch_advances, sysio_dispatch_tester) { try {
   namespace andon = sysio_system::test_support::andon;
   bootstrap_for_dispatch();
   // Deployed before sysio.system is set up, while a new account's code needs no RAM grant.
   abi_serializer andon_abi;
   andon::deploy(*this, andon_abi, contracts::andon_wasm(), contracts::andon_abi());
   setup_liq_for_dispatch();
   setup_wire_token();
   enable_epoch_advancement();

   const auto eth    = fc::slug_name{"ETH"}.value;
   const auto liqeth = fc::slug_name{"LIQETH"}.value;
   constexpr auto EVM = ChainKind::CHAIN_KIND_EVM;
   start_dispatch_chain();
   const uint32_t epoch = current_epoch();
   // The second syndication carries 7 against 8 outstanding after its mint.
   const auto env = encode_envelope_with_mixed_attestations(epoch, {
      {ATTESTATION_TYPE_SYNDICATE_LIQ,
       encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 5 * LIQ_UNIT, 1, 5 * LIQ_UNIT)},
      {ATTESTATION_TYPE_SYNDICATE_LIQ,
       encode_syndicate_liq(eth, EVM, uwrit_op_eth_pubkey, liqeth, 3 * LIQ_UNIT, 2, 7 * LIQ_UNIT)},
   });
   const auto trace = deliver_trace(/*proven=*/ eth, env);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);
   produce_block();   // land the delivery before the clock is moved past its expiration
   const auto console = all_console(trace);
   BOOST_CHECK_NE(std::string::npos, console.find("sysio.synd::onsynd: SHORTFALL -- reported " +
                                                  std::to_string(7 * LIQ_UNIT) + " outstanding " +
                                                  std::to_string(8 * LIQ_UNIT)));
   BOOST_CHECK_NE(std::string::npos,
                  console.find("sysio.synd::onsynd: CORD PULLED -- custody shortfall ETH LIQETH seq 2"));

   const auto rows = synd_rows("mismatch"_n);
   BOOST_REQUIRE_EQUAL(1u, rows.size());
   const auto row = synd_decode("mismatch_row", rows[0]);
   BOOST_CHECK_EQUAL("ETH", row["chain_code"].as_string());
   BOOST_CHECK_EQUAL("LIQETH", row["token_code"].as_string());
   BOOST_CHECK_EQUAL(epoch, row["epoch_index"].as<uint32_t>());
   BOOST_CHECK_EQUAL(2u, row["sequence"].as_uint64());
   BOOST_CHECK_EQUAL("SYNDICATION", row["kind"].as_string());
   BOOST_CHECK_EQUAL(7 * LIQ_UNIT, row["reported"].as<int64_t>());
   BOOST_CHECK_EQUAL(8 * LIQ_UNIT, row["expected"].as<int64_t>());

   const auto cord = andon_abi.binary_to_variant("cord_state",
      get_row_by_account(andon::account, andon::account, "cord"_n, "cord"_n),
      fixture_abi_yield_function());
   BOOST_REQUIRE(cord["pulled"].as_bool());
   BOOST_CHECK_EQUAL("custody shortfall ETH LIQETH seq 2", cord["reason"].as_string());

   BOOST_CHECK_EQUAL(2u, synd_items().size());
   BOOST_CHECK_EQUAL(8 * LIQ_UNIT, liq_supply());
   BOOST_CHECK_EQUAL(8 * LIQ_UNIT, liq_balance(SYND_ACCOUNT));
   BOOST_CHECK_EQUAL("WAITING", synd_envelope("ETH", "LIQETH", epoch)["state"].as_string());
   BOOST_REQUIRE(!get_envelope(1).is_null());

   // The frozen depot still reaches consensus and advances.
   produce_block(fc::seconds(120));
   produce_block();
   BOOST_REQUIRE_EQUAL(success(), chkcons());
   produce_block();
   BOOST_CHECK_EQUAL(current_epoch(), epoch + 1);
} FC_LOG_AND_RETHROW() }

// A desyndication's `returns` row lives until the outpost has consumed the envelope that carried it, through
// the real consensus path. `advance` builds the depot's envelope for the new epoch; the row survives a later
// desyndication until sysio.msgch accepts the outpost's envelope for that epoch, which the outpost emits only
// after accepting the depot's.
BOOST_FIXTURE_TEST_CASE(a_desyndication_return_expires_after_the_outposts_next_accepted_envelope,
                        sysio_dispatch_tester) { try {
   constexpr auto USER = "synd.user"_n;
   bootstrap_for_dispatch();
   setup_liq_for_dispatch();
   create_accounts({USER});
   produce_blocks();
   create_eth_authex_link(USER, fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em));
   BOOST_REQUIRE_EQUAL(success(), push(SYND_ACCOUNT, synd_abi, config::system_account_name, "setconfig"_n, mvo()
      ("chain_code", codename_mvo("ETH"))("token_code", codename_mvo("LIQETH"))("synd_fee_bps", 0)
      ("desynd_fee_bps", 0)("synd_burst", 0)("synd_refill", 0)("desynd_burst", 1'000'000 * LIQ_UNIT)
      ("desynd_refill", 1'000'000 * LIQ_UNIT)("window_sec", 10800)("bounty", 0)("challenge_extra", 0)
      ("min_desyndicate", 1)("desynd_fee_flat", 0)("custody_shortfall_bps", 0)));
   setup_wire_token();
   enable_epoch_advancement();
   BOOST_REQUIRE_EQUAL(success(), mint_shadow(USER, 10 * LIQ_UNIT));

   const auto eth = fc::slug_name{"ETH"}.value;
   const auto desyndicate = [&] {
      return push(SYND_ACCOUNT, synd_abi, USER, "desyndicate"_n, mvo()
         ("holder", USER)("quantity", asset(LIQ_UNIT, LIQETH_SYM))("max_fee", 0));
   };
   // The request id and `sent_epoch` of every `returns` row, in id order.
   using return_rows = std::vector<std::pair<uint64_t, uint32_t>>;
   const auto returns = [&] {
      return_rows rows;
      for (const auto& value : synd_rows("returns"_n)) {
         const auto row = synd_decode("return_row", value);
         rows.emplace_back(row["request_id"].as_uint64(), row["sent_epoch"].as<uint32_t>());
      }
      return rows;
   };
   // An attestation the depot drops: the outpost's envelopes only have to reach consensus here.
   const std::vector<typed_attestation> filler{
      {ATTESTATION_TYPE_OPERATOR_ACTION,
       encode_operator_action(sysio::opp::attestations::OperatorAction::ACTION_TYPE_DEPOSIT_REQUEST,
                              ChainKind::CHAIN_KIND_EVM, uwrit_op_eth_pubkey, eth, eth, 1'000'000)}};

   start_dispatch_chain();
   const uint32_t first_epoch = current_epoch();
   BOOST_REQUIRE_EQUAL(success(), desyndicate());
   BOOST_REQUIRE((returns() == return_rows{{1, 0}}));

   // The outpost's envelope for the first epoch reaches consensus, and `advance` builds the depot's envelope
   // for the next epoch with request 1 in it.
   const auto first = encode_envelope_with_mixed_attestations(first_epoch, filler);
   BOOST_REQUIRE_EQUAL(success(), deliver(eth, first));
   produce_block();   // land the delivery before the clock is moved past its expiration
   produce_block(fc::seconds(120));
   produce_block();
   BOOST_REQUIRE_EQUAL(success(), chkcons());
   produce_block();
   const uint32_t second_epoch = current_epoch();
   BOOST_REQUIRE_EQUAL(first_epoch + 1, second_epoch);
   BOOST_REQUIRE((returns() == return_rows{{1, second_epoch}}));

   // Built, not consumed: the last envelope accepted from the outpost is still the first epoch's.
   BOOST_REQUIRE_EQUAL(success(), desyndicate());
   produce_block();
   BOOST_REQUIRE((returns() == return_rows{{1, second_epoch}, {2, 0}}));

   // The outpost's envelope for the second epoch is accepted: the next desyndication erases request 1.
   sysio::opp::Envelope accepted;
   BOOST_REQUIRE(accepted.ParseFromArray(first.data(), static_cast<int>(first.size())));
   const auto second = encode_envelope_with_mixed_attestations(
      second_epoch, filler, oracle::digest_bytes(oracle::epoch_digest(accepted)),
      accepted.messages(0).header().message_id());
   BOOST_REQUIRE_EQUAL(success(), deliver(eth, second));
   produce_block();
   BOOST_REQUIRE_EQUAL(success(), desyndicate());
   BOOST_REQUIRE((returns() == return_rows{{2, 0}, {3, 0}}));
} FC_LOG_AND_RETHROW() }

// Review focus 4 with work pending: the cord a shortfall pulls inline from `onsynd` freezes the very
// queue step `closeenv` runs later in the same delivered envelope. The earlier envelope of the pair was
// bonded, challenged and ruled VALID, so the next step would record the ruling and release the syndication
// to its linked account. Frozen, that step releases nothing and only records VALID; the epoch still
// advances. After the clear, one crank releases the syndication; the challenger gets nothing back.
BOOST_FIXTURE_TEST_CASE(a_shortfall_freezes_the_same_envelopes_queue_step, sysio_dispatch_tester) { try {
   namespace andon = sysio_system::test_support::andon;
   constexpr auto BOND_ACCOUNT = "sysio.bond"_n;
   constexpr auto USER         = "synd.user"_n;
   constexpr auto UNDERWRITER  = "synd.bonder"_n;
   constexpr auto CHALLENGER   = "synd.chal"_n;
   bootstrap_for_dispatch();
   // Deployed before sysio.system is set up, while a new account's code needs no RAM grant.
   abi_serializer andon_abi, bond_abi;
   andon::deploy(*this, andon_abi, contracts::andon_wasm(), contracts::andon_abi());
   setup_liq_for_dispatch();
   create_accounts({BOND_ACCOUNT, USER, UNDERWRITER, CHALLENGER});
   produce_blocks();
   deploy(BOND_ACCOUNT, contracts::bond_wasm(), contracts::bond_abi(), bond_abi);
   const auto user_key = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em);
   create_eth_authex_link(USER, user_key);
   const auto user_pubkey = em_pubkey_bytes(user_key.get_public_key());
   // Buckets wide open, so only the cord stops a release.
   BOOST_REQUIRE_EQUAL(success(), push(SYND_ACCOUNT, synd_abi, config::system_account_name, "setconfig"_n, mvo()
      ("chain_code", codename_mvo("ETH"))("token_code", codename_mvo("LIQETH"))("synd_fee_bps", 0)
      ("desynd_fee_bps", 0)("synd_burst", 1'000'000 * LIQ_UNIT)("synd_refill", 1'000'000 * LIQ_UNIT)
      ("desynd_burst", 0)("desynd_refill", 0)("window_sec", 10800)("bounty", 0)("challenge_extra", 0)
      ("min_desyndicate", 1)("desynd_fee_flat", 0)("custody_shortfall_bps", 0)));
   setup_wire_token();
   enable_epoch_advancement();

   const auto eth    = fc::slug_name{"ETH"}.value;
   const auto liqeth = fc::slug_name{"LIQETH"}.value;
   constexpr auto EVM = ChainKind::CHAIN_KIND_EVM;
   const auto executed = [](const transaction_trace_ptr& trace, name code, name action_name) {
      return std::any_of(trace->action_traces.begin(), trace->action_traces.end(), [&](const auto& at) {
         return at.receiver == code && at.act.account == code && at.act.name == action_name;
      });
   };

   start_dispatch_chain();
   // Envelope A: 10 for the linked user, exact custody. Its closeenv step requests the underwriting.
   const uint32_t first_epoch = current_epoch();
   const auto first = encode_envelope_with_mixed_attestations(first_epoch, {
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, EVM, user_pubkey, liqeth, 10 * LIQ_UNIT, 1,
                                                            10 * LIQ_UNIT)},
   });
   BOOST_REQUIRE_EQUAL(success(), deliver(eth, first));
   produce_block();
   const uint64_t id = synd_envelope("ETH", "LIQETH", first_epoch)["request_id"].as_uint64();
   BOOST_REQUIRE_GT(id, 0u);
   BOOST_REQUIRE_EQUAL("REQUESTED", synd_envelope("ETH", "LIQETH", first_epoch)["state"].as_string());

   // All 10 bonded, then a challenge and a VALID ruling: the hold bond goes to the underwriter.
   BOOST_REQUIRE_EQUAL(success(), mint_shadow(UNDERWRITER, 10 * LIQ_UNIT));
   BOOST_REQUIRE_EQUAL(success(), push(BOND_ACCOUNT, bond_abi, UNDERWRITER, "accept"_n, mvo()
      ("underwriter", UNDERWRITER)("request_id", id)("amount", 10 * LIQ_UNIT)));
   BOOST_REQUIRE_EQUAL(success(), mint_shadow(CHALLENGER, 5 * LIQ_UNIT));
   BOOST_REQUIRE_EQUAL(success(), push(SYND_ACCOUNT, synd_abi, CHALLENGER, "challenge"_n, mvo()
      ("challenger", CHALLENGER)("chain_code", codename_mvo("ETH"))("token_code", codename_mvo("LIQETH"))
      ("epoch_index", first_epoch)));
   const int64_t hold_bond = 10 * LIQ_UNIT / 10;           // 1000 bps of the 10 covered
   const int64_t challenger_before = liq_balance(CHALLENGER);
   BOOST_REQUIRE_EQUAL(5 * LIQ_UNIT - hold_bond, challenger_before);
   BOOST_REQUIRE_EQUAL(success(), push(BOND_ACCOUNT, bond_abi, BOND_ACCOUNT, "rslvvalid"_n,
                                       mvo()("request_id", id)));
   produce_block();   // land the pushes above before the clock is moved past their expiration
   BOOST_REQUIRE_EQUAL("HELD", synd_envelope("ETH", "LIQETH", first_epoch)["state"].as_string());

   produce_block(fc::seconds(120));
   produce_block();
   BOOST_REQUIRE_EQUAL(success(), chkcons());
   produce_block();
   const uint32_t second_epoch = current_epoch();
   BOOST_REQUIRE_EQUAL(first_epoch + 1, second_epoch);

   // Envelope B: 1 more, carrying 15 against 10 + 10 + 5 + 1 = 26 outstanding.
   sysio::opp::Envelope accepted;
   BOOST_REQUIRE(accepted.ParseFromArray(first.data(), static_cast<int>(first.size())));
   const auto second = encode_envelope_with_mixed_attestations(second_epoch, {
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, EVM, user_pubkey, liqeth, 1 * LIQ_UNIT, 2,
                                                            15 * LIQ_UNIT)},
   }, oracle::digest_bytes(oracle::epoch_digest(accepted)), accepted.messages(0).header().message_id());
   const auto trace = deliver_trace(eth, second);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);
   produce_block();   // land the delivery before the clock is moved past its expiration
   const auto console = all_console(trace);
   BOOST_CHECK_NE(std::string::npos, console.find("sysio.synd::onsynd: SHORTFALL -- reported " +
                                                  std::to_string(15 * LIQ_UNIT) + " outstanding " +
                                                  std::to_string(26 * LIQ_UNIT)));
   BOOST_CHECK(executed(trace, andon::account, "pull"_n));
   BOOST_CHECK(executed(trace, SYND_ACCOUNT, "closeenv"_n));
   BOOST_CHECK_NE(std::string::npos,
                  console.find("sysio.synd::queue: the andon cord is pulled; releases, deliveries and burns wait "
                               "for the clear"));
   // Nothing left custody: no release, no claim.
   BOOST_CHECK(!executed(trace, BOND_ACCOUNT, "claim"_n));
   BOOST_CHECK(!executed(trace, LIQ_ACCOUNT, "transfer"_n));
   BOOST_CHECK_EQUAL(0, liq_balance(USER));
   BOOST_CHECK_EQUAL(challenger_before, liq_balance(CHALLENGER));
   auto envelope = synd_envelope("ETH", "LIQETH", first_epoch);
   BOOST_CHECK_EQUAL("VALID", envelope["outcome"].as_string());
   BOOST_CHECK_EQUAL(0u, envelope["released"].as_uint64());
   BOOST_CHECK_EQUAL(1u, synd_rows("mismatch"_n).size());
   const auto cord_of = [&] {
      return andon_abi.binary_to_variant("cord_state",
         get_row_by_account(andon::account, andon::account, "cord"_n, "cord"_n),
         fixture_abi_yield_function());
   };
   BOOST_REQUIRE(cord_of()["pulled"].as_bool());

   // The frozen depot still reaches consensus and advances.
   produce_block(fc::seconds(120));
   produce_block();
   BOOST_REQUIRE_EQUAL(success(), chkcons());
   produce_block();
   BOOST_CHECK_EQUAL(second_epoch + 1, current_epoch());

   // Cleared: one crank records nothing new, claims nothing and releases the 10.
   BOOST_REQUIRE_EQUAL(success(), andon::clear(*this, andon_abi));
   BOOST_REQUIRE(!cord_of()["pulled"].as_bool());
   const auto crank = push_trace(SYND_ACCOUNT, synd_abi, CHALLENGER, "crank"_n, mvo()("limit", 100));
   BOOST_REQUIRE(crank != nullptr);
   BOOST_REQUIRE(!crank->except);
   produce_block();
   BOOST_CHECK(!executed(crank, BOND_ACCOUNT, "claim"_n));
   BOOST_CHECK_EQUAL(10 * LIQ_UNIT, liq_balance(USER));
   BOOST_CHECK_EQUAL(challenger_before, liq_balance(CHALLENGER));
   envelope = synd_envelope("ETH", "LIQETH", first_epoch);
   BOOST_CHECK_EQUAL("DONE", envelope["state"].as_string());
} FC_LOG_AND_RETHROW() }

// The flow the batch_operator_plugin underwriter drives, with zero fees and bounty and one account bonding every
// request in full. The request a delivery opens carries the statement the underwriter verifies (the outpost, the
// epoch and the digest `sysio.msgch` accepted); bonding releases the syndication on the next queue step; once the
// challenge window passes anyone approves, and the underwriter's claim returns the whole bond.
BOOST_FIXTURE_TEST_CASE(a_bond_releases_the_envelope_and_comes_back_after_the_window, sysio_dispatch_tester) {
try {
   namespace andon = sysio_system::test_support::andon;
   constexpr auto     BOND_ACCOUNT = "sysio.bond"_n;
   constexpr auto     USER         = "synd.user"_n;
   constexpr auto     UNDERWRITER  = "synd.bonder"_n;
   constexpr uint32_t window_sec   = 10800;
   bootstrap_for_dispatch();
   abi_serializer andon_abi, bond_abi;
   andon::deploy(*this, andon_abi, contracts::andon_wasm(), contracts::andon_abi());
   setup_liq_for_dispatch();
   create_accounts({BOND_ACCOUNT, USER, UNDERWRITER});
   produce_blocks();
   deploy(BOND_ACCOUNT, contracts::bond_wasm(), contracts::bond_abi(), bond_abi);
   const auto user_key = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em);
   create_eth_authex_link(USER, user_key);
   const auto user_pubkey = em_pubkey_bytes(user_key.get_public_key());
   BOOST_REQUIRE_EQUAL(success(), push(SYND_ACCOUNT, synd_abi, config::system_account_name, "setconfig"_n, mvo()
      ("chain_code", codename_mvo("ETH"))("token_code", codename_mvo("LIQETH"))("synd_fee_bps", 0)
      ("desynd_fee_bps", 0)("synd_burst", 1'000'000 * LIQ_UNIT)("synd_refill", 1'000'000 * LIQ_UNIT)
      ("desynd_burst", 0)("desynd_refill", 0)("window_sec", window_sec)("bounty", 0)("challenge_extra", 0)
      ("min_desyndicate", 1)("desynd_fee_flat", 0)("custody_shortfall_bps", 0)));
   setup_wire_token();
   enable_epoch_advancement();
   const auto request_of = [&](uint64_t id) {
      return bond_abi.binary_to_variant("request_row", get_row_by_id(BOND_ACCOUNT, BOND_ACCOUNT, "requests"_n, id),
                                        fixture_abi_yield_function());
   };

   const auto     eth    = fc::slug_name{"ETH"}.value;
   const auto     liqeth = fc::slug_name{"LIQETH"}.value;
   start_dispatch_chain();
   const uint32_t epoch  = current_epoch();
   const auto     delivered = encode_envelope_with_mixed_attestations(epoch, {
      {ATTESTATION_TYPE_SYNDICATE_LIQ, encode_syndicate_liq(eth, ChainKind::CHAIN_KIND_EVM, user_pubkey, liqeth,
                                                            10 * LIQ_UNIT, 1, 10 * LIQ_UNIT)},
   });
   BOOST_REQUIRE_EQUAL(success(), deliver(eth, delivered));
   produce_block();

   const uint64_t id = synd_envelope("ETH", "LIQETH", epoch)["request_id"].as_uint64();
   BOOST_REQUIRE_GT(id, 0u);
   auto request = request_of(id);
   BOOST_REQUIRE_EQUAL("OPEN", request["state"].as_string());
   BOOST_REQUIRE_EQUAL("sysio.synd", request["issuer"].as_string());
   BOOST_REQUIRE_EQUAL("oppenvelope", request["schema"].as_string());
   BOOST_REQUIRE_EQUAL(10 * LIQ_UNIT, request["covered"].as_int64());
   // The statement: chain code, epoch, accepted digest and token code, little-endian, 52 bytes.
   std::vector<char> statement(52);
   auto* p = reinterpret_cast<unsigned char*>(statement.data());
   boost::endian::store_little_u64(p, eth);
   boost::endian::store_little_u32(p + 8, epoch);
   const auto digest = accepted_envelope_digest(eth);
   std::memcpy(p + 12, digest.data(), 32);
   boost::endian::store_little_u64(p + 44, liqeth);
   BOOST_CHECK(statement == request["statement"].as<std::vector<char>>());
   // The underwriter bonds a statement only when the outpost's record of the envelope carries its digest. An outpost
   // records keccak256 of the canonical bytes it emits (`envelope_hash` empty): the same digest.
   sysio::opp::Envelope emitted;
   BOOST_REQUIRE(emitted.ParseFromArray(delivered.data(), static_cast<int>(delivered.size())));
   BOOST_CHECK(std::memcmp(oracle::epoch_digest(emitted).data(), digest.data(), 32) == 0);
   BOOST_CHECK_EQUAL(0, liq_balance(USER));   // held until underwritten

   // The underwriter bonds the whole request; a crank releases the syndication rather than the next envelope's
   // step.
   BOOST_REQUIRE_EQUAL(success(), mint_shadow(UNDERWRITER, 10 * LIQ_UNIT));
   BOOST_REQUIRE_EQUAL(success(), push(BOND_ACCOUNT, bond_abi, UNDERWRITER, "accept"_n, mvo()
      ("underwriter", UNDERWRITER)("request_id", id)("amount", 10 * LIQ_UNIT)));
   BOOST_REQUIRE_EQUAL(success(), push(SYND_ACCOUNT, synd_abi, UNDERWRITER, "crank"_n, mvo()("limit", 16)));
   produce_block();
   BOOST_CHECK_EQUAL("BONDED", request_of(id)["state"].as_string());
   BOOST_CHECK_EQUAL(10 * LIQ_UNIT, liq_balance(USER));
   BOOST_CHECK_EQUAL(0, liq_balance(UNDERWRITER));
   BOOST_CHECK_EQUAL("DONE", synd_envelope("ETH", "LIQETH", epoch)["state"].as_string());

   // The bond stays at risk for the whole window, then anyone approves and the underwriter claims it back.
   BOOST_CHECK_EQUAL(wasm_assert_msg("challenge window has not passed"),
                     push(BOND_ACCOUNT, bond_abi, USER, "approve"_n, mvo()("request_id", id)));
   produce_block(fc::seconds(window_sec));
   produce_block();
   BOOST_REQUIRE_EQUAL(success(), push(BOND_ACCOUNT, bond_abi, USER, "approve"_n, mvo()("request_id", id)));
   BOOST_REQUIRE_EQUAL(success(), push(BOND_ACCOUNT, bond_abi, UNDERWRITER, "claim"_n, mvo()
      ("request_id", id)("account", UNDERWRITER)));
   produce_block();
   BOOST_CHECK_EQUAL("APPROVED", request_of(id)["state"].as_string());
   BOOST_CHECK_EQUAL(10 * LIQ_UNIT, liq_balance(UNDERWRITER));
   BOOST_CHECK_EQUAL(10 * LIQ_UNIT, liq_balance(USER));
} FC_LOG_AND_RETHROW() }

// The host-side simulator feeds canonical protobuf envelopes into the production
// msgch -> epoch consensus -> synd -> liq path. No patched OPP or dispatch stub.
BOOST_AUTO_TEST_CASE(generic_external_simulator_drives_production_dispatch) {
   for (const auto& a : sysio::testing::external::Assets) {
      BOOST_TEST_CONTEXT("chain=" << a.chain << " token=" << a.token) {
         sysio_dispatch_tester t;
         t.bootstrap_for_dispatch(a.chain, a.kind);
         t.setup_liq_for_dispatch(a.chain, a.token, a.kind);
         t.start_dispatch_chain();
         sysio::testing::external::chain outpost(a);
         const auto token = symbol::from_string(std::string("9,") + a.token);
         const auto key = a.kind == ChainKind::CHAIN_KIND_EVM ? t.uwrit_op_eth_pubkey : std::vector<char>(32, '\x42');
         const auto deposit = outpost.deposit(key, 9 * t.LIQ_UNIT);
         const auto yield = outpost.yield(2 * t.LIQ_UNIT);
         const auto epoch = t.current_epoch();
         const auto bytes = outpost.envelope(epoch, {deposit, yield, deposit});
         const auto trace = t.deliver_trace(fc::slug_name{a.chain}.value, bytes);
         BOOST_REQUIRE(trace != nullptr);
         BOOST_REQUIRE(!trace->except);
         BOOST_REQUIRE_EQUAL(2u, t.synd_items().size());
         BOOST_CHECK_EQUAL(9 * t.LIQ_UNIT, t.liq_supply(token));
         BOOST_CHECK_EQUAL(9 * t.LIQ_UNIT, t.liq_balance(t.SYND_ACCOUNT, token));
         BOOST_CHECK_EQUAL(0, t.liq_pending(token));
         BOOST_CHECK_EQUAL(2u, t.synd_cursor(a.chain)["last_sequence"].as_uint64());
         const auto envelope = t.synd_envelope(a.chain, a.token, epoch);
         BOOST_REQUIRE(!envelope.is_null());
         BOOST_CHECK_EQUAL("WAITING", envelope["state"].as_string());
         BOOST_CHECK_EQUAL(t.accepted_envelope_digest(fc::slug_name{a.chain}.value),
                           envelope["digest"].as<fc::sha256>());
         BOOST_CHECK(t.synd_rows("mismatch"_n).empty());
      }
   }
}

// Funded pre-launch imports link and settle the exact token balance.
BOOST_FIXTURE_TEST_CASE(funded_import_claims_link_and_settle, sysio_dispatch_tester) {
   using namespace sysio::testing::external;
   create_account(CLAIM_ACCOUNT);
   bootstrap_for_dispatch(First.chain, First.kind);
   deploy(TOKEN_ACCOUNT, contracts::token_wasm(), contracts::token_abi(), token_abi);
   BOOST_REQUIRE_EQUAL(success(), push(TOKEN_ACCOUNT, token_abi, TOKEN_ACCOUNT, "create"_n,
      mvo()("issuer", "sysio")("maximum_supply", "100.000000000 WIRE")));
   BOOST_REQUIRE_EQUAL(success(), push(TOKEN_ACCOUNT, token_abi, config::system_account_name, "issue"_n,
      mvo()("to", "sysio")("quantity", "100.000000000 WIRE")("memo", "import funding")));
   enable_epoch_advancement();
   const auto wire = symbol::from_string("9,WIRE");
   const auto balance = [&](name account) { return get_currency_balance(TOKEN_ACCOUNT, wire, account).get_amount(); };
   // The soak's launch import has its own funding path: pre-fund, import an
   // unlinked identity, authenticate the link, then claim the exact WIRE credit.
   constexpr uint64_t Imported = 5 * Unit;
   const auto private_key = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em);
   const auto native = fc::crypto::ethereum::address_to_bytes(private_key.get_public_key());
   const std::vector<char> native_address(native.begin(), native.end());
   BOOST_REQUIRE_EQUAL(success(), push(TOKEN_ACCOUNT, token_abi, config::system_account_name, "transfer"_n,
      mvo()("from", "sysio")("to", DCLAIM_ACCOUNT)("quantity", asset(Imported, wire))("memo", "import backing")));
   BOOST_REQUIRE_EQUAL(success(), push(DCLAIM_ACCOUNT, dclaim_abi, DCLAIM_ACCOUNT, "importseed"_n,
      mvo()("chain", First.kind)("credits", fc::variants{
         mvo()("native_address", native_address)("wire_atomic", int64_t(Imported))})));
   BOOST_REQUIRE(!get_dclaim_row("unmapped"_n, "unmapped_token", 1).is_null());
   create_eth_authex_link(CLAIM_ACCOUNT, private_key);
   BOOST_REQUIRE(get_dclaim_row("unmapped"_n, "unmapped_token", 1).is_null());
   BOOST_REQUIRE_EQUAL(Imported, get_dclaim_row("pclaims"_n, "pending_claim", CLAIM_ACCOUNT.to_uint64_t())
      ["balance"].as<asset>().get_amount());
   BOOST_REQUIRE_EQUAL(success(), push(DCLAIM_ACCOUNT, dclaim_abi, CLAIM_ACCOUNT, "claim"_n,
      mvo()("wire_account", CLAIM_ACCOUNT)));
   BOOST_REQUIRE_EQUAL(Imported, balance(CLAIM_ACCOUNT));
   BOOST_REQUIRE_EQUAL(0, balance(DCLAIM_ACCOUNT));
}
BOOST_AUTO_TEST_SUITE_END()

namespace {

using namespace sysio::opp::attestations;

constexpr auto cust_account = "sysio.cust"_n;
constexpr auto custody_bond = "sysio.bond"_n;
constexpr auto custody_andon = "sysio.andon"_n;
constexpr auto custody_holder = "splholder"_n;
constexpr auto custody_receiver = "splreceiver"_n;
constexpr auto custody_governance = "sysio"_n;
constexpr auto custody_chain = "SOLANA";
constexpr auto evm_custody_chain = "ETHEREUM";
constexpr auto custody_token = "SPLONE";
constexpr auto second_custody_token = "SPLTWO";
constexpr auto spl_program = "TokenkegQfeZyiNwAJbNbGKPFXCWuBvf9Ss623VQ5DA";
/// A registered Ethereum outpost in two spellings of one address, and the inbound contract beside it.
constexpr auto evm_outpost = "0xabcdefabcdefabcdefabcdefabcdefabcdefabcd";
constexpr auto evm_outpost_mixed_case = "0xABCDEFabcdefABCDEFabcdefABCDEFabcdefABCD";
constexpr auto evm_outpost_inbound = "0x1111111111111111111111111111111111111111";
/// Deployments no custody pair pins.
constexpr auto evm_other_outpost = "0x2222222222222222222222222222222222222222";
constexpr auto svm_other_program = "ATokenGPvbdGVxr1b2hvZbsiqW5xWH25efTNsLJA8knL";
constexpr size_t solana_key_size = 32;
constexpr size_t evm_address_width = 20;
constexpr char first_mint_byte = 'm';
constexpr char second_mint_byte = 'n';
constexpr char admitted_vault_byte = 'v';
constexpr uint32_t example_decimals = 0;
constexpr uint64_t example_deposit = 1000;
constexpr uint64_t example_minimum = 100;
constexpr uint32_t window_seconds = 60;
constexpr uint64_t deposit_valuation = 10'001;
constexpr uint32_t underwriting_timeout = 24 * window_seconds;
constexpr uint64_t default_maximum_deposit = 10'000;
constexpr uint64_t default_position_cap = 100'000;
constexpr uint32_t default_capacity = 4096;
constexpr uint64_t rounded_coverage = 20'000'000;

/// Stamp a custody message's typed mint: an SVM address of `byte` repeated over a Solana key.
template<typename Message>
void set_svm_mint(Message& message, char byte) {
   message.mutable_mint()->set_kind(CHAIN_KIND_SVM);
   message.mutable_mint()->set_address(std::string(solana_key_size, byte));
}
constexpr uint64_t partial_coverage = rounded_coverage / 2;
constexpr uint64_t shadow_seed = 100'000'000;
constexpr uint64_t percentage_fee_on_deposit = 1;
constexpr uint64_t withdrawal_gross = 500;
constexpr uint64_t withdrawal_fee = 4;
constexpr uint64_t withdrawal_net = withdrawal_gross - withdrawal_fee;
constexpr auto custody_mode = TOKEN_ADMISSION_ENABLED;
/// The largest page `sysio.cust::prune` accepts.
constexpr uint32_t maximum_prune = 32;

/// The outpost whose chain code, family, message stream and wallet a `custody_tester` speaks for.
struct custody_outpost_state {
   const char* chain;
   ChainKind kind;
   external::chain source;
   fc::crypto::private_key wallet;
};

/// Exercise the real depot route while simulating only the outpost's finalized protobuf stream.
class custody_tester : public sysio_dispatch_tester {
public:
   /// Admit two plain tokens on one custody outpost of `chain_kind`. Bonds are always in LIQSOL, so its shadow is
   /// registered here whatever the custody chain.
   custody_tester(const char* chain_code, ChainKind chain_kind)
      : chain(chain_code)
      , kind(chain_kind)
      , source({chain_code, custody_token, chain_kind, 31337})
      , wallet(new_wallet()) {
      bootstrap_for_dispatch(chain, kind);
      BOOST_REQUIRE_EQUAL(success(), set_outpost(kind == CHAIN_KIND_EVM
         ? sysio_system::test_support::evm_outpost_mvo(evm_outpost, evm_outpost_inbound)
         : sysio_system::test_support::svm_outpost_mvo(spl_program)));
      setup_liq_for_dispatch(chain, "LIQSOL", kind);
      create_accounts({cust_account, custody_bond, custody_andon, custody_holder, custody_receiver});
      deploy(cust_account, contracts::cust_wasm(), contracts::cust_abi(), cust_abi);
      deploy(custody_bond, contracts::bond_wasm(), contracts::bond_abi(), bond_abi);
      deploy(custody_andon, contracts::andon_wasm(), contracts::andon_abi(), andon_abi);
      register_mint(custody_token, first_mint_byte);
      register_mint(second_custody_token, second_mint_byte);
      // A sysio-issued bond uses the full system contract's CPU exemption action.
      setup_wire_token();
      enable_epoch_advancement();
      BOOST_REQUIRE_EQUAL(success(), push(LIQ_ACCOUNT, liq_abi, SYND_ACCOUNT, "mint"_n, mvo()
         ("to", custody_receiver)("token_code", codename_mvo("LIQSOL"))("amount", shadow_seed)));
   }

   /// Save the custody chain's registered deployment.
   action_result set_outpost(const fc::variant_object& outpost) {
      return push(CHAINS_ACCOUNT, chains_abi, CHAINS_ACCOUNT, "setoutpost"_n,
                  mvo()("code", codename_mvo(chain))("outpost", outpost));
   }

   /// Speak for `other` and keep the current outpost there, so a second swap returns to it.
   void swap_outpost(custody_outpost_state& other) {
      std::swap(chain, other.chain);
      std::swap(kind, other.kind);
      std::swap(source, other.source);
      std::swap(wallet, other.wallet);
      dispatch_chain = code(chain);
   }

   /// Bytes in a mint or vault address on the custody chain.
   size_t address_width() const { return kind == CHAIN_KIND_EVM ? evm_address_width : solana_key_size; }

   /// Register one plain mint before genesis activates normal governance.
   void register_mint(std::string_view token, char byte) {
      register_token(token, kind == CHAIN_KIND_EVM ? TOKEN_KIND_ERC20 : TOKEN_KIND_SPL, kind,
                     std::vector<char>(address_width(), byte));
   }

   /// Register one token and bind it to the custody chain.
   void register_token(std::string_view token, TokenKind token_kind, ChainKind address_kind,
                       const std::vector<char>& mint) {
      BOOST_REQUIRE_EQUAL(success(), push(TOKENS_ACCOUNT, tokens_abi, TOKENS_ACCOUNT, "regtoken"_n, mvo()
         ("kind", token_kind)("code", codename_mvo(token))("symbol_name", std::string(token))
         ("description", std::string{})("precision", example_decimals)
         ("address", mvo()("kind", address_kind)("address", mint))));
      BOOST_REQUIRE_EQUAL(success(), push(TOKENS_ACCOUNT, tokens_abi, TOKENS_ACCOUNT, "regctok"_n, mvo()
         ("chain_code", codename_mvo(chain))("token_code", codename_mvo(token))
         ("contract_addr", mint)("is_native", false)));
   }

   /// Stamp a custody message's typed mint: an address on the custody chain of `byte` repeated.
   template<typename Message>
   void set_mint(Message& message, char byte) const {
      message.mutable_mint()->set_kind(kind);
      message.mutable_mint()->set_address(std::string(address_width(), byte));
   }

   /// A new wallet of the custody chain's key type.
   fc::crypto::private_key new_wallet() const {
      using key_type = fc::crypto::private_key::key_type;
      return fc::crypto::private_key::generate(kind == CHAIN_KIND_EVM ? key_type::em : key_type::ed);
   }

   /// The bytes a wallet deposits from: the raw Ed25519 key on Solana, the compressed secp256k1 key on Ethereum.
   std::vector<char> wallet_bytes(const fc::crypto::private_key& signer) const {
      return kind == CHAIN_KIND_EVM ? em_pubkey_bytes(signer.get_public_key()) : svm_key(signer);
   }

   /// Set whole-token limits and a valuation which requires rounding to a bond increment.
   action_result configure(std::string_view token = custody_token, TokenAdmission mode = custody_mode,
                           uint64_t minimum = example_minimum, uint64_t clear_sequence = 0,
                           uint64_t position_cap = default_position_cap, uint64_t maximum = default_maximum_deposit,
                           uint64_t refill = 1, uint64_t valuation = deposit_valuation) {
      return call(custody_governance, "setconfig"_n,
                  config_fields(token, mode, minimum, clear_sequence, position_cap, maximum, refill, valuation));
   }

   /// The `setconfig` arguments `configure` signs, including the fixture's tier and screening.
   fc::variant_object config_fields(std::string_view token = custody_token, TokenAdmission mode = custody_mode,
                                    uint64_t minimum = example_minimum, uint64_t clear_sequence = 0,
                                    uint64_t position_cap = default_position_cap,
                                    uint64_t maximum = default_maximum_deposit, uint64_t refill = 1,
                                    uint64_t valuation = deposit_valuation) const {
      return pair(token)
         ("settings", mvo()("mode", mode)("min_deposit", minimum)("max_deposit", maximum)("position_cap", position_cap)
            ("intake_burst", maximum)("intake_refill", refill)("withdrawal_burst", 600)("withdrawal_refill", 1)
            ("min_withdrawal", example_minimum)("deposit_fee_bps", 10)("withdrawal_fee_bps", 20)
            ("withdrawal_flat_fee", 3)("liqsol_per_token", valuation)("challenge_window_sec", window_seconds)
            ("underwriting_timeout_sec", underwriting_timeout)("challenge_extra", 1)
            ("risk_tier", tier)("screening", screening))
         ("clear_incident_sequence", clear_sequence);
   }

   /// Capture the TokenConfig bytes a default `setconfig` queues for the outpost.
   TokenConfig queue_config() {
      const auto trace = push_trace(cust_account, cust_abi, custody_governance, "setconfig"_n, config_fields());
      for (const auto& action : trace->action_traces) {
         if (action.receiver != MSGCH_ACCOUNT || action.act.name != "queueout"_n) continue;
         const auto arguments = msgch_abi.binary_to_variant("queueout", action.act.data, fixture_abi_yield_function());
         const auto bytes = arguments["data"].as<std::vector<char>>();
         TokenConfig result;
         BOOST_REQUIRE(result.ParseFromArray(bytes.data(), bytes.size()));
         return result;
      }
      BOOST_FAIL("setconfig did not queue its token config");
      return {};
   }

   /// The raw Ed25519 public key a Solana signer deposits from.
   static std::vector<char> svm_key(const fc::crypto::private_key& signer) {
      const auto raw = signer.get_public_key().get<fc::crypto::ed::public_key_shim>().serialize();
      return {raw.begin(), raw.end()};
   }

   /// A screened-address entry for a Solana key.
   static fc::variant screened_svm(const fc::crypto::private_key& signer) {
      return mvo()("kind", CHAIN_KIND_SVM)("account", name{})("address", svm_key(signer));
   }

   /// A screened-address entry for a WIRE account.
   static fc::variant screened_wire(name account) {
      return mvo()("kind", CHAIN_KIND_WIRE)("account", account)("address", std::vector<char>{});
   }

   /// A screened-address entry for an Ethereum address.
   static fc::variant screened_evm(const std::vector<char>& address) {
      return mvo()("kind", CHAIN_KIND_EVM)("account", name{})("address", address);
   }

   /// A screened-address entry for an Ethereum wallet, by the address the host derives from its key.
   static fc::variant screened_evm(const fc::crypto::private_key& signer) {
      const auto address = fc::crypto::ethereum::address_to_bytes(signer.get_public_key());
      return screened_evm(std::vector<char>(address.begin(), address.end()));
   }

   /// Sign `screen` or `unscreen` as governance and land it so an identical later list is a new transaction.
   action_result update_screening(name action, const fc::variants& addresses, name signer = custody_governance) {
      const auto result = call(signer, action, mvo()("addresses", addresses));
      produce_blocks();
      return result;
   }

   /// Replace a built deposit's depositor with another signer.
   SyndicateToken from_signer(SyndicateToken message, const fc::crypto::private_key& signer) const {
      return from_wallet(std::move(message), wallet_bytes(signer));
   }

   /// Replace a built deposit's depositor with raw wallet bytes.
   static SyndicateToken from_wallet(SyndicateToken message, const std::vector<char>& raw) {
      message.mutable_depositor()->set_address(raw.data(), raw.size());
      return message;
   }

   /// Let every closed receipt's audit window expire, then prune each table to its end.
   void prune_all() {
      constexpr uint32_t passes = 4;
      produce_block(fc::seconds(2 * window_seconds));
      produce_blocks();
      for (uint32_t pass = 0; pass < passes; ++pass) prune_receipts(maximum_prune);
   }

   /// The pair's live receipt-slot count.
   uint64_t receipt_count(std::string_view token = custody_token) {
      return totals(token)["receipt_count"].as_uint64();
   }

   /// Shared pair parameters for every signed action.
   mvo pair(std::string_view token = custody_token) const {
      return mvo()("chain_code", codename_mvo(chain))("token_code", codename_mvo(token));
   }

   /// Read a custody table row by raw composite key.
   fc::variant custody_row(name table, const char* type, std::string_view token = custody_token,
                           std::optional<uint64_t> sequence = std::nullopt) {
      const auto data = sequence ? get_kv_row(table, token, *sequence)
                                 : get_row_by_id(cust_account, name{dispatch_chain}, table, code(token));
      return data.empty() ? fc::variant{} : cust_abi.binary_to_variant(type, data, fixture_abi_yield_function());
   }

   /// Read a table whose primary key is (chain, token, sequence).
   std::vector<char> get_kv_row(name table, std::string_view token, uint64_t sequence) {
      const auto table_id = compute_table_id(table.to_uint64_t());
      auto cursor = control->kv().open_row_cursor();
      chain::kv_row row;
      for (bool more = cursor->seek_lower({cust_account, table_id}, row);
           more && row.code == cust_account && row.table_id == table_id; more = cursor->next(row)) {
         const auto target = std::array{boost::endian::native_to_big(dispatch_chain),
                                       boost::endian::native_to_big(code(token)), boost::endian::native_to_big(sequence)};
         if (row.key.size() == sizeof(target) && std::memcmp(row.key.data(), target.data(), sizeof(target)) == 0)
            return {row.value.begin(), row.value.end()};
      }
      return {};
   }

   /// Convert mnemonic codes to the packed protobuf identity.
   static uint64_t code(std::string_view token) { return fc::slug_name{token}.value; }

   /// Decode the actual depot cord set by the custody callback.
   bool cord_pulled() {
      const auto cord = get_row_by_account(custody_andon, custody_andon, "cord"_n, "cord"_n);
      return !cord.empty() &&
         andon_abi.binary_to_variant("cord_state", cord, fixture_abi_yield_function())["pulled"].as_bool();
   }

   /// Read the pair's aggregate position.
   fc::variant totals(std::string_view token = custody_token) { return custody_row("stat"_n, "stat_row", token); }

   /// Decode one desyndication and its sent/result provenance.
   fc::variant desyndication(uint64_t id) { return custody_row("returns"_n, "return_row", custody_token, id); }

   /// Decode one held or otherwise accounted deposit.
   fc::variant deposit_receipt(uint64_t id) { return custody_row("deposits"_n, "deposit_row", custody_token, id); }

   /// Sign a WIRE action using the custody ABI.
   action_result call(name signer, name action, const fc::variant_object& fields) {
      return push(cust_account, cust_abi, signer, action, fields);
   }

   /// Configure deterministic receipt pressure and a short audit window for pruning tests.
   void audit_budget(uint32_t capacity, uint32_t seconds) {
      BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "setaudit"_n,
         pair()("receipt_limit", capacity)("audit_seconds", seconds)));
   }

   /// Prune an inclusive first page using an ordinary account's authority.
   void prune_receipts(uint32_t limit = 8) {
      BOOST_REQUIRE_EQUAL(success(), call(custody_holder, "prune"_n,
         pair()("event_from", 1)("deposit_from", 1)("desyndication_from", 1)("limit", limit)));
      produce_blocks();
   }

   /// Build a revision result from the digest of the actual queued config.
   external::attestation config_result(uint64_t sequence, std::string_view token = custody_token,
                                       bool applied = true, uint64_t liability = 0) {
      const auto config = custody_row("config"_n, "config_row", token);
      TokenConfigResult message;
      message.set_chain_code(dispatch_chain);
      message.set_token_code(code(token));
      set_mint(message, token == custody_token ? first_mint_byte : second_mint_byte);
      message.set_event_sequence(sequence);
      message.set_revision(config["pending_revision"].as_uint64());
      const auto digest = config["pending_digest"].as<fc::sha256>();
      message.set_config_digest(digest.data(), digest.data_size());
      message.set_status(applied ? TOKEN_CONFIG_STATUS_APPLIED : TOKEN_CONFIG_STATUS_REFUSED);
      message.set_refusal(applied ? TOKEN_CONFIG_REFUSAL_NONE : TOKEN_CONFIG_REFUSAL_OUTPOST_NOT_LAUNCHED);
      if (applied) message.set_vault(std::string(address_width(), admitted_vault_byte));
      message.set_liability(liability);
      message.set_vault_balance(liability);
      return {ATTESTATION_TYPE_TOKEN_CONFIG_RESULT, message.SerializeAsString()};
   }

   /// Build a deposit carrying the signer's actual key, original fee cap and running vault totals.
   SyndicateToken source_deposit(uint64_t sequence, uint64_t liability = example_deposit, uint64_t gross = example_deposit,
                                    uint64_t revision = 1, uint64_t cap = percentage_fee_on_deposit) {
      const auto raw = wallet_bytes(wallet);
      SyndicateToken message;
      message.set_chain_code(dispatch_chain);
      set_mint(message, first_mint_byte);
      message.set_event_sequence(sequence);
      message.set_revision(revision);
      message.set_decimals(example_decimals);
      message.set_risk_tier(tier);
      message.mutable_depositor()->set_kind(kind);
      message.mutable_depositor()->set_address(raw.data(), raw.size());
      message.mutable_gross()->set_amount(gross);
      message.mutable_gross()->set_token_code(code(custody_token));
      message.set_max_fee(cap);
      message.set_liability(liability);
      message.set_vault_balance(liability);
      return message;
   }

   /// Wrap a deposit into its typed attestation.
   static external::attestation deposit_event(const SyndicateToken& msg) {
      return {ATTESTATION_TYPE_SYNDICATE_TOKEN, msg.SerializeAsString()};
   }

   /// Build a sequenced freeze for the pair's admitted vault.
   TokenCustodyIncident vault_freeze(uint64_t sequence, uint64_t liability = 0, uint64_t balance = 0) {
      TokenCustodyIncident freeze;
      freeze.set_chain_code(dispatch_chain);
      freeze.set_token_code(code(custody_token));
      set_mint(freeze, first_mint_byte);
      freeze.set_vault(std::string(address_width(), admitted_vault_byte));
      freeze.set_event_sequence(sequence);
      freeze.set_kind(TOKEN_CUSTODY_INCIDENT_KIND_VAULT_FROZEN);
      freeze.set_vault_balance_observed(true);
      freeze.set_liability(liability);
      freeze.set_vault_balance(balance);
      return freeze;
   }

   /// Wrap a freeze with the protocol's inbound discriminant.
   static external::attestation vault_event(const TokenCustodyIncident& freeze) {
      return {ATTESTATION_TYPE_TOKEN_CUSTODY_INCIDENT, freeze.SerializeAsString()};
   }

   /// Build a terminal result bound to the exact queued desyndication bytes.
   external::attestation outcome(uint64_t sequence, uint64_t id, DesyndicateTokenStatus status,
                                  uint64_t liability) {
      const auto request = desyndication(id);
      DesyndicateTokenResult result;
      result.set_chain_code(dispatch_chain);
      result.set_token_code(code(custody_token));
      set_mint(result, first_mint_byte);
      result.set_event_sequence(sequence);
      result.set_desyndication_id(id);
      const auto digest = request["digest"].as<fc::sha256>();
      result.set_desyndication_digest(digest.data(), digest.data_size());
      result.set_status(status);
      result.set_paid(status == DESYNDICATE_TOKEN_STATUS_PAID ? request["net"].as_uint64() : 0);
      result.set_liability(liability);
      result.set_vault_balance(liability);
      return {ATTESTATION_TYPE_DESYNDICATE_TOKEN_RESULT, result.SerializeAsString()};
   }

   /// Deliver a custody contradiction and verify that the same envelope records a LIQ intake.
   void receive_with_liq(const external::attestation& contradiction) {
      const auto previous = synd_items().size();
      const auto sequence = previous + 1;
      const auto liq = encode_syndicate_liq(dispatch_chain, kind, wallet_bytes(wallet), code("LIQSOL"), LIQ_UNIT, sequence);
      receive({contradiction, {ATTESTATION_TYPE_SYNDICATE_LIQ, liq}});
      BOOST_REQUIRE_EQUAL(synd_items().size(), previous + 1);
   }

   /// Read the first-seen evidence for a source sequence.
   fc::variant event_receipt(uint64_t sequence) {
      return custody_row("inbox"_n, "inbox_row", custody_token, sequence);
   }

   /// Read the current incident episode.
   fc::variant incident_report() { return custody_row("incidents"_n, "incident_row"); }

   /// Decode one durable underwriting request.
   fc::variant bond_request(uint64_t id) {
      const auto data = get_row_by_id(custody_bond, custody_bond, "requests"_n, id);
      return data.empty() ? fc::variant{} :
         bond_abi.binary_to_variant("request_row", data, fixture_abi_yield_function());
   }

   /// Advance after each canonical delivery so the next envelope continues both authenticated chains.
   void receive(const std::vector<external::attestation>& events) {
      const auto epoch = current_epoch();
      BOOST_REQUIRE_EQUAL(success(), deliver(dispatch_chain, source.envelope(epoch, events)));
      produce_blocks();
   }

   /// Context for packing outbound desyndications and opening the next accepted source epoch.
   void advance_source_epoch() {
      const auto epoch = current_epoch();
      // Land pending depot actions before jumping beyond their transaction expiry.
      produce_blocks();
      produce_block(fc::seconds(2 * window_seconds));
      produce_blocks();
      BOOST_REQUIRE_EQUAL(success(), chkcons());
      produce_blocks();
      BOOST_REQUIRE_EQUAL(current_epoch(), epoch + 1);
   }

   /// Run the bounded underwriting/refund worker.
   void crank(std::string_view token = custody_token) {
      BOOST_REQUIRE_EQUAL(success(), call(custody_holder, "crank"_n, pair(token)("limit", 8)));
      produce_blocks();
   }

   /// Assert the exact recorded bond coverage and fund the request through LIQSOL.
   void accept_bond(uint64_t id = 1, uint64_t stake = rounded_coverage) {
      const auto data = get_row_by_id(custody_bond, custody_bond, "requests"_n, id);
      BOOST_REQUIRE(!data.empty());
      const auto row = bond_abi.binary_to_variant("request_row", data, fixture_abi_yield_function());
      BOOST_CHECK_EQUAL(row["covered"].as_uint64(), rounded_coverage);
      BOOST_CHECK_EQUAL(row["token_code"].as_string(), "LIQSOL");
      BOOST_REQUIRE_EQUAL(success(), push(custody_bond, bond_abi, custody_receiver, "accept"_n,
         mvo()("underwriter", custody_receiver)("request_id", id)("amount", stake)));
   }

   /// Fill the real general lane without adding any custody obligations.
   void fill_outbound_queue() {
      constexpr uint32_t general_lane_capacity = 512;
      for (uint32_t sequence = 0; sequence < general_lane_capacity; ++sequence) {
         const auto data = fc::raw::pack(sequence);
         BOOST_REQUIRE_EQUAL(success(), push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "queueout"_n,
            mvo()("chain_code", dispatch_chain)("attest_type", ATTESTATION_TYPE_OPERATOR_ACTION)("data", data)));
         if ((sequence + 1) % 32 == 0) produce_blocks();
      }
   }

   /// Capture the exact bytes sent to msgch by a withdrawal.
   DesyndicateToken queue_withdrawal(name holder, uint64_t gross = withdrawal_gross,
                                     uint64_t max_fee = withdrawal_fee) {
      const auto trace = push_trace(cust_account, cust_abi, holder, "withdraw"_n,
         pair()("holder", holder)("gross", gross)("max_fee", max_fee));
      for (const auto& action : trace->action_traces) {
         if (action.receiver != MSGCH_ACCOUNT || action.act.name != "queueout"_n) continue;
         const auto arguments = msgch_abi.binary_to_variant("queueout", action.act.data, fixture_abi_yield_function());
         const auto bytes = arguments["data"].as<std::vector<char>>();
         DesyndicateToken result;
         BOOST_REQUIRE(result.ParseFromArray(bytes.data(), bytes.size()));
         BOOST_CHECK(desyndication(result.desyndication_id())["digest"].as<fc::sha256>() == fc::sha256::hash(bytes.data(), bytes.size()));
         return result;
      }
      BOOST_FAIL("withdrawal did not queue its desyndication");
      return {};
   }

   abi_serializer cust_abi, bond_abi, andon_abi;
   /// The custody risk tier the next `configure` sets and every built deposit acknowledges.
   TokenRiskTier tier = TOKEN_RISK_TIER_STRICT;
   /// Whether the next `configure` enables the pair's governance screening list.
   bool screening = false;
   /// The custody outpost's chain code and family.
   const char* chain;
   ChainKind kind;
   external::chain source;
   fc::crypto::private_key wallet;
};

/// Custody of SPL mints on Solana.
struct spl_custody_tester : custody_tester {
   spl_custody_tester() : custody_tester(custody_chain, CHAIN_KIND_SVM) {}
};

/// Custody of ERC-20 tokens on Ethereum: issuer-risk, screened.
struct erc20_custody_tester : custody_tester {
   erc20_custody_tester() : custody_tester(evm_custody_chain, CHAIN_KIND_EVM) {
      tier = TOKEN_RISK_TIER_ISSUER_RISK;
      screening = true;
   }
};

} // namespace

BOOST_AUTO_TEST_SUITE(sysio_custody_tests)

/// An inbound custody event names its mint by kind and bytes: the pinned bytes under another kind are refused.
BOOST_FIXTURE_TEST_CASE(custody_refuses_a_mint_of_another_chain_kind, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   auto foreign = source_deposit(2);
   foreign.mutable_mint()->set_kind(CHAIN_KIND_EVM);
   receive({config_result(1), deposit_event(foreign)});
   BOOST_CHECK(event_receipt(2).is_null());
   BOOST_CHECK(totals()["held"].as_uint128() == 0);
   BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), 1);
   advance_source_epoch();
   receive({deposit_event(source_deposit(2))});
   BOOST_CHECK(totals()["held"].as_uint128() == example_deposit);
   BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), 2);
} FC_LOG_AND_RETHROW()

/// Revisions, bond approval, parked credit, transfers, fees, cancellation and desyndication closure.
BOOST_FIXTURE_TEST_CASE(custody_settles_only_through_bound_terminal_receipts, spl_custody_tester) try {
   BOOST_CHECK_NE(success(), configure(custody_token, custody_mode, 0));
   BOOST_CHECK_NE(success(), configure("LIQSOL"));
   BOOST_REQUIRE_EQUAL(success(), configure());
   produce_blocks();
   BOOST_CHECK_EQUAL(wasm_assert_msg("custody config revision unavailable"), configure());
   BOOST_REQUIRE_EQUAL(success(), configure(second_custody_token));
   start_dispatch_chain();
   const auto first = source_deposit(2);
   receive({config_result(1), config_result(1, second_custody_token, false), deposit_event(first)});
   BOOST_CHECK(totals()["held"].as_uint128() == example_deposit);
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), 0);
   BOOST_CHECK_EQUAL(totals(second_custody_token)["event_sequence"].as_uint64(), 1);
   BOOST_CHECK(totals(second_custody_token)["held"].as_uint128() == 0);

   crank();
   accept_bond();
   crank();
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), 0);
   advance_source_epoch();
   crank();
   BOOST_CHECK_EQUAL(bond_request(1)["state"].as_string(), "APPROVED");
   crank();
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), example_deposit);
   BOOST_CHECK(totals()["held"].as_uint128() == 0);
   BOOST_CHECK_EQUAL(custody_row("feepot"_n, "fee_row")["amount"].as_uint64(), percentage_fee_on_deposit);
   BOOST_CHECK_NE(success(), call(custody_holder, "sweep"_n, pair()("holder", custody_holder)));
   link_wallet(custody_holder, wallet, CHAIN_KIND_SVM);
   BOOST_REQUIRE_EQUAL(success(), call(custody_receiver, "sweep"_n, pair()("holder", custody_holder)));
   produce_blocks();
   BOOST_REQUIRE_EQUAL(success(), call(custody_receiver, "sweep"_n, pair()("holder", custody_holder)));
   BOOST_REQUIRE_EQUAL(success(), call(custody_holder, "transfer"_n, pair()
      ("from", custody_holder)("to", custody_receiver)("amount", 1)("memo", "")));
   BOOST_CHECK_NE(success(), call(custody_holder, "withdraw"_n, pair()
      ("holder", custody_holder)("gross", example_minimum - 1)("max_fee", withdrawal_fee)));
   BOOST_CHECK_NE(success(), call(custody_holder, "withdraw"_n, pair()
      ("holder", custody_holder)("gross", withdrawal_gross)("max_fee", withdrawal_fee - 1)));
   fill_outbound_queue();
   BOOST_CHECK_EQUAL(wasm_assert_msg("sysio.msgch::queueout: outbound queue is full for this outpost"),
      call(custody_holder, "withdraw"_n, pair()
         ("holder", custody_holder)("gross", withdrawal_gross)("max_fee", withdrawal_fee)));
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), example_deposit);
   BOOST_CHECK_EQUAL(totals()["desyndication_id"].as_uint64(), 0);
   BOOST_CHECK(desyndication(1).is_null());
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   const auto withdrawal = queue_withdrawal(custody_holder);
   BOOST_CHECK_EQUAL(withdrawal.net().amount(), withdrawal_net);
   BOOST_CHECK_EQUAL(withdrawal.recipient().address(), first.depositor().address());
   BOOST_CHECK_EQUAL(desyndication(1)["sent_epoch"].as_uint64(), 0);
   BOOST_CHECK_NE(success(), call(custody_holder, "withdraw"_n, pair()
      ("holder", custody_holder)("gross", withdrawal_gross)("max_fee", withdrawal_fee)));

   receive({deposit_event(first)}); // An already consumed source sequence is inert.
   advance_source_epoch();
   BOOST_CHECK_EQUAL(desyndication(1)["sent_epoch"].as_uint64(), 0);
   BOOST_CHECK_NE(success(), call(custody_governance, "canceldesynd"_n, pair()("desyndication_id", 1)));
   // A full queue spans several envelopes. Only the epoch that actually contains the desyndication may stamp it.
   constexpr uint32_t maximum_drain_epochs = 12;
   for (uint32_t count = 0; count < maximum_drain_epochs && desyndication(1)["sent_epoch"].as_uint64() == 0; ++count) {
      receive({{ATTESTATION_TYPE_OPERATORS, {}}});
      advance_source_epoch();
   }
   BOOST_REQUIRE_EQUAL(desyndication(1)["sent_epoch"].as_uint64(), current_epoch());
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "canceldesynd"_n, pair()("desyndication_id", 1)));
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   constexpr uint64_t freeze_sequence = 3;
   constexpr uint64_t cancellation_sequence = freeze_sequence + 1;
   const auto freeze = vault_freeze(freeze_sequence, example_deposit, example_deposit - 1);
   auto cancelled = outcome(cancellation_sequence, 1, DESYNDICATE_TOKEN_STATUS_CANCELLED, example_deposit);
   DesyndicateTokenResult shortfall;
   BOOST_REQUIRE(shortfall.ParseFromString(cancelled.second));
   shortfall.set_vault_balance(example_deposit - 1);
   cancelled.second = shortfall.SerializeAsString();
   receive({vault_event(freeze), cancelled, cancelled});
   BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), cancellation_sequence);
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), example_deposit - withdrawal_net);
   BOOST_CHECK_EQUAL(totals()["unpaid_withdrawals"].as_uint64(), 0);
   BOOST_CHECK_EQUAL(totals()["withheld_cancellations"].as_uint64(), withdrawal_net);
   BOOST_CHECK_EQUAL(desyndication(1)["status"].as_string(), "DESYNDICATE_TOKEN_STATUS_CANCELLED");
   BOOST_CHECK(desyndication(1)["credit_pending"].as_bool());
   BOOST_CHECK_GT(desyndication(1)["result_epoch"].as_uint64(), 0);
   BOOST_CHECK(cord_pulled());
   BOOST_CHECK_NE(success(), call(custody_holder, "recredit"_n, pair()("desyndication_id", 1)));

   BOOST_CHECK_NE(success(), call(custody_governance, "clear"_n, pair()));
   BOOST_REQUIRE_EQUAL(success(), configure(custody_token, TOKEN_ADMISSION_DRAIN, example_minimum,
                                          freeze_sequence));
   advance_source_epoch();
   receive({config_result(cancellation_sequence + 1, custody_token, true, example_deposit), cancelled});
   BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), cancellation_sequence + 1);
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "clear"_n, pair()));
   BOOST_REQUIRE_EQUAL(success(), push(custody_andon, andon_abi, custody_andon, "clear"_n, mvo()("note", "Reconciled")));
   BOOST_REQUIRE_EQUAL(success(), call(custody_receiver, "recredit"_n, pair()("desyndication_id", 1)));
   produce_blocks();
   BOOST_REQUIRE_EQUAL(success(), call(custody_receiver, "recredit"_n, pair()("desyndication_id", 1)));
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), example_deposit);
   BOOST_CHECK_EQUAL(totals()["withheld_cancellations"].as_uint64(), 0);
   BOOST_CHECK_EQUAL(custody_row("feepot"_n, "fee_row")["amount"].as_uint64(), percentage_fee_on_deposit + withdrawal_fee);

   BOOST_CHECK(!cord_pulled());
   const auto exit = queue_withdrawal(custody_holder, 1, 0);
   BOOST_CHECK_EQUAL(exit.desyndication_id(), 2);
   BOOST_CHECK_EQUAL(exit.net().amount(), 1);
   advance_source_epoch();
   const auto paid = outcome(6, 2, DESYNDICATE_TOKEN_STATUS_PAID, example_deposit - 1);
   receive({paid});
   BOOST_CHECK_EQUAL(totals()["liability"].as_uint64(), example_deposit - 1);
   BOOST_CHECK_EQUAL(totals()["unpaid_withdrawals"].as_uint64(), 0);

   advance_source_epoch();
   receive({cancelled});
   BOOST_CHECK(!cord_pulled()); // Same event bytes in a new canonical envelope are inert.
   advance_source_epoch();
   const auto conflict = outcome(cancellation_sequence, 1, DESYNDICATE_TOKEN_STATUS_PAID,
                                 example_deposit - withdrawal_net - 1);
   receive({conflict});
   BOOST_CHECK(cord_pulled());
   BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), 6);
   BOOST_CHECK_EQUAL(desyndication(1)["status"].as_string(), "DESYNDICATE_TOKEN_STATUS_CANCELLED");
} FC_LOG_AND_RETHROW()

/// Compare a retained sequence before applying its first-seen payload.
BOOST_FIXTURE_TEST_CASE(custody_applies_first_retained_bytes_after_a_conflict, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   const auto suffix = source_deposit(3, 2 * example_deposit);
   receive({config_result(1), deposit_event(suffix)});
   BOOST_CHECK_EQUAL(event_receipt(3)["status"].as_string(), "RETAINED");
   const auto first_digest = event_receipt(3)["content_digest"].as<fc::sha256>();
   advance_source_epoch();
   auto conflict = suffix;
   conflict.set_max_fee(0);
   receive_with_liq(deposit_event(conflict));
   BOOST_CHECK_EQUAL(event_receipt(3)["content_digest"].as<fc::sha256>(), first_digest);
   const auto causes = incident_report()["causes"].get_array();
   BOOST_REQUIRE_EQUAL(causes.size(), 2);
   BOOST_CHECK_EQUAL(causes[0]["cause"].as_string(), "SEQUENCE_GAP");
   BOOST_CHECK_EQUAL(causes[1]["cause"].as_string(), "CONTRADICTION");
   BOOST_CHECK_EQUAL(causes[1]["first_content_digest"].as<fc::sha256>(), first_digest);
   BOOST_CHECK_NE(success(), call(custody_governance, "clear"_n, pair()));
   advance_source_epoch();
   receive({deposit_event(source_deposit(2))});
   BOOST_CHECK_EQUAL(event_receipt(3)["status"].as_string(), "APPLIED");
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "HELD");
   BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), 3);
   BOOST_CHECK(totals()["held"].as_uint128() == 2 * example_deposit);
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "clear"_n, pair()));
   BOOST_CHECK(cord_pulled());
} FC_LOG_AND_RETHROW()

/// Bad content consumes its sequence and does not roll back LIQ intake in the same envelope.
BOOST_FIXTURE_TEST_CASE(custody_consumes_config_deposit_desyndication_and_incident_contradictions, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   BOOST_REQUIRE_EQUAL(success(), configure(second_custody_token));
   start_dispatch_chain();

   const auto bad_config = [&](uint64_t sequence, auto mutate) {
      auto event = config_result(sequence);
      TokenConfigResult result;
      BOOST_REQUIRE(result.ParseFromString(event.second));
      mutate(result);
      event.second = result.SerializeAsString();
      receive_with_liq(event);
      BOOST_CHECK_EQUAL(event_receipt(sequence)["status"].as_string(), "CONTRADICTED");
      const auto settings = custody_row("config"_n, "config_row");
      BOOST_CHECK_EQUAL(settings["revision"].as_uint64(), 0);
      BOOST_CHECK_EQUAL(settings["pending_revision"].as_uint64(), 1);
      BOOST_CHECK(totals()["held"].as_uint128() == 0);
      advance_source_epoch();
   };
   bad_config(1, [](auto& result) { result.set_revision(result.revision() + 1); });
   bad_config(2, [](auto& result) { result.set_config_digest(std::string(solana_key_size, second_mint_byte)); });
   receive({config_result(3), config_result(1, second_custody_token)});
   advance_source_epoch();

   const auto bad_deposit = [&](uint64_t sequence, uint64_t accounted, auto mutate) {
      auto deposit = source_deposit(sequence, accounted);
      mutate(deposit);
      receive_with_liq(deposit_event(deposit));
      BOOST_CHECK_EQUAL(event_receipt(sequence)["status"].as_string(), "CONTRADICTED");
      BOOST_CHECK_EQUAL(deposit_receipt(sequence)["state"].as_string(), "QUARANTINED");
      BOOST_CHECK(totals()["held"].as_uint128() == accounted);
      BOOST_CHECK_EQUAL(totals()["liability"].as_uint64(), deposit.liability());
      BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), 0);
      advance_source_epoch();
   };
   bad_deposit(4, example_deposit, [](auto& deposit) { deposit.set_revision(deposit.revision() + 1); });
   bad_deposit(5, 2 * example_deposit, [](auto& deposit) { deposit.set_decimals(example_decimals + 1); });
   bad_deposit(6, 3 * example_deposit, [](auto& deposit) { deposit.mutable_depositor()->set_kind(CHAIN_KIND_EVM); });
   BOOST_CHECK_EQUAL(wasm_assert_msg("custody receipt has no valid refund recipient or amount"),
                     call(custody_governance, "refund"_n, pair()("holder", custody_holder)("sequence", 6)));
   BOOST_CHECK(desyndication(1).is_null());
   bad_deposit(7, 4 * example_deposit, [](auto& deposit) { deposit.set_liability(deposit.liability() + 1); });

   constexpr auto accounted = 4 * example_deposit;
   DesyndicateTokenResult unknown;
   unknown.set_chain_code(dispatch_chain);
   unknown.set_token_code(code(custody_token));
   set_svm_mint(unknown, first_mint_byte);
   unknown.set_event_sequence(8);
   unknown.set_desyndication_id(1);
   unknown.set_desyndication_digest(std::string(solana_key_size, admitted_vault_byte));
   unknown.set_status(DESYNDICATE_TOKEN_STATUS_PAID);
   unknown.set_paid(withdrawal_net);
   unknown.set_vault_balance(accounted);
   unknown.set_liability(accounted);
   receive_with_liq({ATTESTATION_TYPE_DESYNDICATE_TOKEN_RESULT, unknown.SerializeAsString()});
   BOOST_CHECK_EQUAL(event_receipt(8)["status"].as_string(), "CONTRADICTED");
   BOOST_CHECK(totals()["held"].as_uint128() == accounted);
   BOOST_CHECK(desyndication(1).is_null());
   advance_source_epoch();

   auto wrong_vault = vault_freeze(9, accounted, accounted);
   wrong_vault.set_vault(std::string(solana_key_size, second_mint_byte));
   receive_with_liq(vault_event(wrong_vault));
   BOOST_CHECK_EQUAL(event_receipt(9)["status"].as_string(), "CONTRADICTED");
   BOOST_CHECK_EQUAL(incident_report()["outpost_incident_sequence"].as_uint64(), 9);
   BOOST_CHECK(totals()["held"].as_uint128() == accounted);
   BOOST_CHECK_EQUAL(totals()["liability"].as_uint64(), accounted);
   advance_source_epoch();

   // A separate pair has no prior incident, so a duplicate-report rule cannot mask the unknown desyndication check.
   auto unknown_incident_desyndication = vault_freeze(2);
   set_svm_mint(unknown_incident_desyndication, second_mint_byte);
   unknown_incident_desyndication.set_token_code(code(second_custody_token));
   unknown_incident_desyndication.set_kind(TOKEN_CUSTODY_INCIDENT_KIND_CONTRADICTION);
   unknown_incident_desyndication.set_desyndication_id(1);
   receive_with_liq(vault_event(unknown_incident_desyndication));
   BOOST_CHECK_EQUAL(custody_row("inbox"_n, "inbox_row", second_custody_token, 2)["status"].as_string(),
                     "CONTRADICTED");
   BOOST_CHECK_EQUAL(custody_row("incidents"_n, "incident_row", second_custody_token)
                     ["outpost_incident_sequence"].as_uint64(), 2);
   BOOST_CHECK(totals(second_custody_token)["held"].as_uint128() == 0);
   BOOST_CHECK_EQUAL(totals(second_custody_token)["liability"].as_uint64(), 0);
} FC_LOG_AND_RETHROW()

/// A refused result cannot prove solvency with a positive balance and no vault.
BOOST_FIXTURE_TEST_CASE(custody_refuses_snapshot_balance_without_a_vault, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1)});
   BOOST_REQUIRE_EQUAL(success(), configure());
   advance_source_epoch();

   auto malformed = config_result(2, custody_token, false);
   TokenConfigResult result;
   BOOST_REQUIRE(result.ParseFromString(malformed.second));
   BOOST_CHECK(result.vault().empty());
   result.set_vault_balance(example_deposit);
   malformed.second = result.SerializeAsString();
   receive_with_liq(malformed);
   const auto settings = custody_row("config"_n, "config_row");
   BOOST_CHECK_EQUAL(settings["pending_revision"].as_uint64(), 2);
   BOOST_CHECK_EQUAL(settings["revision"].as_uint64(), 1);
   BOOST_CHECK_EQUAL(totals()["solvency_sequence"].as_uint64(), 1);
   BOOST_CHECK_EQUAL(totals()["vault_balance"].as_uint64(), 0);
   BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), 2);
   BOOST_CHECK_EQUAL(event_receipt(2)["status"].as_string(), "CONTRADICTED");
   BOOST_CHECK(totals()["incident"].as_bool());
} FC_LOG_AND_RETHROW()

/// Both absence of a balance observation and an observed solvent balance contradict a SHORTFALL report.
BOOST_FIXTURE_TEST_CASE(custody_refuses_inconsistent_shortfall_snapshots, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   BOOST_REQUIRE_EQUAL(success(), configure(second_custody_token));
   start_dispatch_chain();
   receive({config_result(1), config_result(1, second_custody_token), deposit_event(source_deposit(2))});
   advance_source_epoch();

   auto unobserved = vault_freeze(3, example_deposit);
   unobserved.set_kind(TOKEN_CUSTODY_INCIDENT_KIND_SHORTFALL);
   unobserved.set_vault_balance_observed(false);
   receive_with_liq(vault_event(unobserved));
   BOOST_CHECK_EQUAL(event_receipt(3)["status"].as_string(), "CONTRADICTED");
   BOOST_CHECK_EQUAL(totals()["solvency_sequence"].as_uint64(), 2);
   BOOST_CHECK_EQUAL(totals()["vault_balance"].as_uint64(), example_deposit);
   advance_source_epoch();

   auto solvent = vault_freeze(2);
   solvent.set_kind(TOKEN_CUSTODY_INCIDENT_KIND_SHORTFALL);
   set_svm_mint(solvent, second_mint_byte);
   solvent.set_token_code(code(second_custody_token));
   receive_with_liq(vault_event(solvent));
   BOOST_CHECK_EQUAL(custody_row("inbox"_n, "inbox_row", second_custody_token, 2)["status"].as_string(),
                     "CONTRADICTED");
   BOOST_CHECK_EQUAL(totals(second_custody_token)["solvency_sequence"].as_uint64(), 1);
   BOOST_CHECK(totals(second_custody_token)["incident"].as_bool());
} FC_LOG_AND_RETHROW()

/// An APPLIED clear carrying a short vault must leave the pending revision and incident untouched.
BOOST_FIXTURE_TEST_CASE(custody_refuses_an_applied_incident_clear_with_a_short_vault, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1), deposit_event(source_deposit(2)),
            vault_event(vault_freeze(3, example_deposit, example_deposit))});
   BOOST_REQUIRE_EQUAL(success(), configure(custody_token, custody_mode, example_minimum, 3));
   advance_source_epoch();

   auto malformed = config_result(4, custody_token, true, example_deposit);
   TokenConfigResult result;
   BOOST_REQUIRE(result.ParseFromString(malformed.second));
   result.set_vault_balance(example_deposit - 1);
   malformed.second = result.SerializeAsString();
   receive_with_liq(malformed);
   BOOST_CHECK_EQUAL(event_receipt(4)["status"].as_string(), "CONTRADICTED");
   const auto settings = custody_row("config"_n, "config_row");
   BOOST_CHECK_EQUAL(settings["revision"].as_uint64(), 1);
   BOOST_CHECK_EQUAL(settings["pending_revision"].as_uint64(), 2);
   BOOST_CHECK_EQUAL(settings["clear_incident_sequence"].as_uint64(), 3);
   BOOST_CHECK(!incident_report()["outpost_clear_applied"].as_bool());
   BOOST_CHECK_EQUAL(totals()["solvency_sequence"].as_uint64(), 3);
} FC_LOG_AND_RETHROW()

/// An unknown incident kind still requires the outpost to acknowledge its report sequence.
BOOST_FIXTURE_TEST_CASE(custody_requires_an_outpost_clear_for_an_unspecified_incident, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1)});
   advance_source_epoch();

   auto unspecified = vault_freeze(2);
   unspecified.clear_kind();
   receive_with_liq(vault_event(unspecified));
   BOOST_CHECK_EQUAL(event_receipt(2)["status"].as_string(), "CONTRADICTED");
   BOOST_CHECK_EQUAL(incident_report()["outpost_incident_sequence"].as_uint64(), 2);
   BOOST_REQUIRE_EQUAL(success(), configure());
   advance_source_epoch();
   receive({config_result(3)});
   BOOST_CHECK_EQUAL(totals()["solvency_sequence"].as_uint64(), 3);
   BOOST_CHECK_NE(success(), call(custody_governance, "clear"_n, pair()));

   BOOST_REQUIRE_EQUAL(success(), configure(custody_token, custody_mode, example_minimum, 2));
   advance_source_epoch();
   receive({config_result(4)});
   BOOST_CHECK(incident_report()["outpost_clear_applied"].as_bool());
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "clear"_n, pair()));
} FC_LOG_AND_RETHROW()

/// Far-future arrivals retain a fixed amount of evidence and keep the reported high watermark.
BOOST_FIXTURE_TEST_CASE(custody_bounds_digest_only_gap_evidence, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1)});
   advance_source_epoch();
   constexpr uint64_t first_far_sequence = 1026;
   constexpr uint64_t retained_limit = 16;
   constexpr uint64_t overflow = 3;
   std::vector<external::attestation> events;
   for (uint64_t offset = 0; offset < retained_limit + overflow; ++offset)
      events.push_back(deposit_event(source_deposit(first_far_sequence + offset)));
   receive(events);
   const auto incident = incident_report();
   BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), 1);
   BOOST_CHECK_EQUAL(totals()["receipt_count"].as_uint64(), retained_limit + 1);
   BOOST_CHECK_EQUAL(incident["retained_digests"].as_uint64(), retained_limit);
   BOOST_CHECK_EQUAL(incident["overflow_arrivals"].as_uint64(), overflow);
   BOOST_CHECK_EQUAL(incident["retained_high"].as_uint64(), first_far_sequence + retained_limit + overflow - 1);
   BOOST_CHECK_EQUAL(event_receipt(first_far_sequence + retained_limit - 1)["status"].as_string(), "RETAINED");
   BOOST_CHECK(event_receipt(first_far_sequence + retained_limit).is_null());
   BOOST_CHECK_NE(success(), call(custody_governance, "clear"_n, pair()));
} FC_LOG_AND_RETHROW()

/// An undecodable event holds every custody pair on its source chain while LIQ and result intake continue.
BOOST_FIXTURE_TEST_CASE(custody_holds_source_chain_until_governance_clears, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   BOOST_REQUIRE_EQUAL(success(), configure(second_custody_token));
   start_dispatch_chain();
   link_wallet(custody_holder, wallet, CHAIN_KIND_SVM);
   const auto second_deposit = [&](uint64_t sequence, uint64_t liability) {
      auto deposit = source_deposit(sequence, liability);
      set_svm_mint(deposit, second_mint_byte);
      deposit.mutable_gross()->set_token_code(code(second_custody_token));
      return deposit;
   };
   receive({config_result(1), config_result(1, second_custody_token), deposit_event(source_deposit(2)),
            deposit_event(second_deposit(2, example_deposit))});
   crank();
   crank(second_custody_token);
   accept_bond(1);
   accept_bond(2);
   advance_source_epoch();
   crank();
   crank();
   crank(second_custody_token);
   BOOST_CHECK_EQUAL(bond_request(2)["state"].as_string(), "APPROVED");
   const auto withdrawal = queue_withdrawal(custody_holder);

   auto malformed = deposit_event(second_deposit(3, 2 * example_deposit));
   constexpr char unterminated_varint = '\x80';
   malformed.second.push_back(unterminated_varint);
   const auto held_epoch = current_epoch();
   receive_with_liq(malformed);
   const auto hold_data = get_row_by_id(cust_account, cust_account, "chainholds"_n, dispatch_chain);
   BOOST_REQUIRE(!hold_data.empty());
   const auto hold = cust_abi.binary_to_variant("chain_hold_row", hold_data, fixture_abi_yield_function());
   BOOST_CHECK_EQUAL(hold["epoch"].as_uint64(), held_epoch);
   BOOST_CHECK_EQUAL(hold["envelope_digest"].as<fc::sha256>(), accepted_envelope_digest(dispatch_chain));
   BOOST_CHECK_EQUAL(hold["type"].as_string(), "ATTESTATION_TYPE_SYNDICATE_TOKEN");
   BOOST_CHECK(!cord_pulled());
   BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), 2);
   BOOST_CHECK_EQUAL(totals(second_custody_token)["event_sequence"].as_uint64(), 2);
   BOOST_CHECK(totals(second_custody_token)["held"].as_uint128() == example_deposit);
   BOOST_CHECK(custody_row("inbox"_n, "inbox_row", second_custody_token, 3).is_null());
   BOOST_CHECK_EQUAL(wasm_assert_msg("custody source chain is held"),
                     call(custody_holder, "withdraw"_n,
                          pair()("holder", custody_holder)("gross", withdrawal_gross)("max_fee", withdrawal_fee)));
   crank(second_custody_token);
   BOOST_CHECK_EQUAL(totals(second_custody_token)["issued"].as_uint64(), 0);
   advance_source_epoch();

   constexpr uint64_t after_payment = example_deposit - withdrawal_net;
   receive({outcome(3, withdrawal.desyndication_id(), DESYNDICATE_TOKEN_STATUS_PAID, after_payment),
            deposit_event(source_deposit(4, after_payment + example_deposit, example_deposit, 1, 0))});
   BOOST_CHECK_EQUAL(desyndication(withdrawal.desyndication_id())["status"].as_string(), "DESYNDICATE_TOKEN_STATUS_PAID");
   BOOST_CHECK_EQUAL(deposit_receipt(4)["state"].as_string(), "REFUND_DUE");
   crank();
   BOOST_CHECK(desyndication(2).is_null());
   advance_source_epoch();

   receive_with_liq(deposit_event(second_deposit(4, 3 * example_deposit)));
   BOOST_CHECK(totals(second_custody_token)["incident"].as_bool());
   BOOST_CHECK(!totals()["incident"].as_bool());
   BOOST_CHECK_EQUAL(totals(second_custody_token)["event_sequence"].as_uint64(), 2);
   const auto causes = custody_row("incidents"_n, "incident_row", second_custody_token)["causes"].get_array();
   BOOST_REQUIRE_EQUAL(causes.size(), 1);
   BOOST_CHECK_EQUAL(causes.front()["cause"].as_string(), "SEQUENCE_GAP");
   const auto source_chain = mvo()("chain_code", codename_mvo(custody_chain));
   BOOST_CHECK_NE(success(), call(custody_holder, "clearchain"_n, source_chain));
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "clearchain"_n, source_chain));
   BOOST_CHECK(get_row_by_id(cust_account, cust_account, "chainholds"_n, dispatch_chain).empty());
   BOOST_CHECK_NE(success(), call(custody_governance, "clear"_n, pair(second_custody_token)));
   BOOST_REQUIRE_EQUAL(success(), push(custody_andon, andon_abi, custody_andon, "clear"_n, mvo()("note", "test")));
   crank(second_custody_token);
   BOOST_CHECK_EQUAL(totals(second_custody_token)["issued"].as_uint64(), 0);
   crank();
   BOOST_CHECK_EQUAL(desyndication(2)["purpose"].as_string(), "DESYNDICATE_TOKEN_PURPOSE_REFUND");
} FC_LOG_AND_RETHROW()

/// Unsent, forged, unsolicited and second terminal outcomes leave the desyndication ledger untouched.
BOOST_FIXTURE_TEST_CASE(custody_consumes_desyndication_contradictions_without_settling, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   link_wallet(custody_holder, wallet, CHAIN_KIND_SVM);
   receive({config_result(1), deposit_event(source_deposit(2))});
   crank();
   accept_bond();
   advance_source_epoch();
   crank();
   crank();
   const auto withdrawal = queue_withdrawal(custody_holder);
   const auto id = withdrawal.desyndication_id();
   const auto contradict = [&](const external::attestation& event, uint64_t sequence, uint64_t liability,
                              uint64_t unpaid) {
      receive_with_liq(event);
      BOOST_CHECK_EQUAL(event_receipt(sequence)["status"].as_string(), "CONTRADICTED");
      BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), sequence);
      BOOST_CHECK_EQUAL(totals()["unpaid_withdrawals"].as_uint64(), unpaid);
      BOOST_CHECK_EQUAL(totals()["issued"].as_uint64() + unpaid, liability);
      advance_source_epoch();
   };
   const auto make_paid = [&](uint64_t sequence, uint64_t liability) {
      return outcome(sequence, id, DESYNDICATE_TOKEN_STATUS_PAID, liability);
   };
   contradict(make_paid(3, example_deposit), 3, example_deposit, withdrawal_net);
   BOOST_CHECK_EQUAL(desyndication(id)["contradiction_sequence"].as_uint64(), 3);
   BOOST_REQUIRE_GT(desyndication(id)["sent_epoch"].as_uint64(), 0);

   auto forged = make_paid(4, example_deposit);
   DesyndicateTokenResult wrong_digest;
   BOOST_REQUIRE(wrong_digest.ParseFromString(forged.second));
   wrong_digest.set_desyndication_digest(std::string(solana_key_size, second_mint_byte));
   forged.second = wrong_digest.SerializeAsString();
   contradict(forged, 4, example_deposit, withdrawal_net);

   auto short_payment = make_paid(5, example_deposit);
   DesyndicateTokenResult wrong_amount;
   BOOST_REQUIRE(wrong_amount.ParseFromString(short_payment.second));
   wrong_amount.set_paid(withdrawal_net - 1);
   short_payment.second = wrong_amount.SerializeAsString();
   contradict(short_payment, 5, example_deposit, withdrawal_net);
   contradict(outcome(6, id, DESYNDICATE_TOKEN_STATUS_CANCELLED, example_deposit),
              6, example_deposit, withdrawal_net);

   constexpr uint64_t settled_liability = example_deposit - withdrawal_net;
   receive({make_paid(7, settled_liability)});
   BOOST_CHECK_EQUAL(totals()["unpaid_withdrawals"].as_uint64(), 0);
   advance_source_epoch();
   contradict(make_paid(8, settled_liability), 8, settled_liability, 0);
   BOOST_CHECK_EQUAL(desyndication(id)["result_sequence"].as_uint64(), 7);
} FC_LOG_AND_RETHROW()

/// Old but open deposit evidence survives prune and requires a new snapshot to clear a conflict.
BOOST_FIXTURE_TEST_CASE(custody_keeps_open_evidence_and_requires_a_fresh_config_probe, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   constexpr uint32_t week_seconds = 7 * 24 * 60 * 60;
   start_dispatch_chain();
   const auto first = source_deposit(2);
   receive({config_result(1), deposit_event(first)});
   produce_block(fc::seconds(week_seconds + 1));
   advance_source_epoch();
   prune_receipts();
   BOOST_CHECK_EQUAL(event_receipt(2)["audit_until"].as_uint64(), 0);
   auto unrelated = first;
   set_svm_mint(unrelated, second_mint_byte);
   unrelated.set_max_fee(0);
   receive({deposit_event(unrelated), deposit_event(first)});
   BOOST_CHECK(!cord_pulled());
   advance_source_epoch();
   auto conflict = first;
   conflict.set_max_fee(0);
   receive_with_liq(deposit_event(conflict));
   BOOST_CHECK_EQUAL(totals()["solvency_sequence"].as_uint64(), 2);
   BOOST_CHECK_NE(success(), call(custody_governance, "clear"_n, pair()));
   BOOST_REQUIRE_EQUAL(success(), configure());
   advance_source_epoch();
   receive({config_result(3, custody_token, true, example_deposit)});
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "clear"_n, pair()));
   BOOST_CHECK(cord_pulled());
} FC_LOG_AND_RETHROW()

/// An INVALID ruling quarantines the hold and collects the exact forfeit before pulling Andon.
BOOST_FIXTURE_TEST_CASE(custody_invalid_underwriting_quarantines_and_forfeits, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1), deposit_event(source_deposit(2))});
   crank();
   accept_bond();
   const auto challenge = [&] {
      return call(custody_receiver, "challenge"_n, pair()("challenger", custody_receiver)("sequence", 2));
   };
   set_code(LIQ_ACCOUNT, std::vector<uint8_t>{});
   produce_blocks();
   BOOST_CHECK_EQUAL(wasm_assert_msg("depot token contract has no code"), challenge());
   BOOST_CHECK_EQUAL(bond_request(1)["state"].as_string(), "BONDED");
   set_code(LIQ_ACCOUNT, contracts::liq_wasm());
   produce_blocks();
   BOOST_REQUIRE_EQUAL(success(), challenge());
   BOOST_REQUIRE_EQUAL(success(), push(custody_bond, bond_abi, custody_bond, "rslvinvalid"_n,
      mvo()("request_id", 1)));
   set_code(LIQ_ACCOUNT, std::vector<uint8_t>{});
   produce_blocks();
   crank();
   BOOST_CHECK(!deposit_receipt(2)["bond_settled"].as_bool());
   BOOST_CHECK_EQUAL(bond_request(1)["forfeit_pending"].as_uint64(), rounded_coverage);
   BOOST_CHECK(custody_row("forfeits"_n, "forfeit_row", custody_token, 2).is_null());
   BOOST_REQUIRE_EQUAL(success(), push(custody_andon, andon_abi, custody_andon, "clear"_n, mvo()("note", "test")));
   const auto claim = [&] { return call(custody_holder, "claimforfeit"_n, pair()("sequence", 2)); };
   BOOST_CHECK_EQUAL(wasm_assert_msg("depot token contract has no code"), claim());
   set_code(LIQ_ACCOUNT, contracts::liq_wasm());
   produce_blocks();
   BOOST_REQUIRE_EQUAL(success(), claim());
   BOOST_REQUIRE_EQUAL(success(), push(custody_andon, andon_abi, custody_andon, "pull"_n, mvo()("reason", "test")));
   BOOST_CHECK(totals()["held"].as_uint128() == example_deposit);
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), 0);
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "QUARANTINED");
   BOOST_CHECK_EQUAL(custody_row("forfeits"_n, "forfeit_row", custody_token, 2)["amount"].as_uint64(), rounded_coverage);
   BOOST_CHECK(totals()["incident"].as_bool());
   BOOST_CHECK(cord_pulled());
   BOOST_CHECK_NE(success(), call(custody_governance, "clear"_n, pair()));
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "refund"_n,
      pair()("holder", custody_holder)("sequence", 2)));
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "clear"_n, pair()));
   BOOST_CHECK(cord_pulled());
} FC_LOG_AND_RETHROW()

/// A transient bond deployment failure leaves the deposit waiting for the next crank.
BOOST_FIXTURE_TEST_CASE(custody_retries_underwriting_when_bond_code_is_restored, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   link_wallet(custody_holder, wallet, CHAIN_KIND_SVM);
   receive({config_result(1), deposit_event(source_deposit(2))});
   set_code(custody_bond, std::vector<uint8_t>{});
   produce_blocks();
   crank();
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "HELD");
   BOOST_CHECK(!deposit_receipt(2)["requested"].as_bool());
   BOOST_CHECK(desyndication(1).is_null());
   set_code(custody_bond, contracts::bond_wasm());
   produce_blocks();
   crank();
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "HELD");
   BOOST_CHECK(deposit_receipt(2)["requested"].as_bool());
   BOOST_CHECK_EQUAL(bond_request(1)["state"].as_string(), "OPEN");

   accept_bond(1, partial_coverage);
   set_code(custody_bond, std::vector<uint8_t>{});
   produce_blocks();
   const auto refund = [&] {
      return call(custody_holder, "refund"_n, pair()("holder", custody_holder)("sequence", 2));
   };
   BOOST_CHECK_EQUAL(wasm_assert_msg("custody underwriting contract has no code"), refund());
   produce_block(fc::seconds(underwriting_timeout + 1));
   crank();
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "HELD");
   BOOST_CHECK(!deposit_receipt(2)["bond_settled"].as_bool());
   BOOST_CHECK(desyndication(1).is_null());
   BOOST_CHECK_EQUAL(bond_request(1)["state"].as_string(), "OPEN");
   BOOST_CHECK_EQUAL(bond_request(1)["bonded"].as_uint64(), partial_coverage);
   BOOST_CHECK(!bond_request(1)["outcome_acknowledged"].as_bool());

   set_code(custody_bond, contracts::bond_wasm());
   produce_blocks();
   crank();
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUND_DUE");
   BOOST_CHECK_EQUAL(bond_request(1)["state"].as_string(), "WITHDRAWN");
   BOOST_CHECK(bond_request(1)["outcome_acknowledged"].as_bool());
   crank();
   BOOST_CHECK_EQUAL(desyndication(1)["net"].as_uint64(), example_deposit);
} FC_LOG_AND_RETHROW()

/// An out-of-range valuation moves the hold to a full refund without issuing an unusable bond request.
BOOST_FIXTURE_TEST_CASE(custody_refunds_when_pinned_coverage_exceeds_asset_range, spl_custody_tester) try {
   constexpr auto excessive_valuation = std::numeric_limits<uint64_t>::max();
   BOOST_REQUIRE_EQUAL(success(), configure(custody_token, custody_mode, example_minimum, 0,
                                            default_position_cap, default_maximum_deposit, 1, excessive_valuation));
   start_dispatch_chain();
   receive({config_result(1), deposit_event(source_deposit(2))});
   crank();
   BOOST_CHECK(bond_request(1).is_null());
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUND_QUEUED");
   BOOST_CHECK_EQUAL(desyndication(1)["net"].as_uint64(), example_deposit);
   BOOST_CHECK_EQUAL(totals()["unpaid_refunds"].as_uint64(), example_deposit);
} FC_LOG_AND_RETHROW()

/// OPEN expiry, depositor withdrawal and underfunded VALID leave no live bond behind.
BOOST_FIXTURE_TEST_CASE(custody_moves_unfunded_requests_to_refunds_while_halted, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   link_wallet(custody_holder, wallet, CHAIN_KIND_SVM);
   receive({config_result(1), deposit_event(source_deposit(2)),
            deposit_event(source_deposit(3, 2 * example_deposit)),
            deposit_event(source_deposit(4, 3 * example_deposit))});
   BOOST_REQUIRE_EQUAL(success(), push(custody_andon, andon_abi, custody_andon, "pull"_n, mvo()("reason", "test")));
   crank();
   for (uint64_t id = 1; id <= 3; ++id) BOOST_CHECK_EQUAL(bond_request(id)["state"].as_string(), "OPEN");
   accept_bond(2, partial_coverage);
   BOOST_REQUIRE_EQUAL(success(), call(custody_holder, "refund"_n, pair()("holder", custody_holder)("sequence", 3)));
   accept_bond(3, partial_coverage);
   BOOST_REQUIRE_EQUAL(success(), push(custody_bond, bond_abi, custody_bond, "rslvvalid"_n,
      mvo()("request_id", 3)));
   crank();
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "HELD");
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "REFUND_DUE");
   BOOST_CHECK_EQUAL(deposit_receipt(4)["state"].as_string(), "REFUND_DUE");
   produce_block(fc::seconds(underwriting_timeout + 1));
   crank();
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUND_DUE");
   BOOST_CHECK_EQUAL(bond_request(1)["state"].as_string(), "WITHDRAWN");
   BOOST_CHECK_EQUAL(bond_request(2)["state"].as_string(), "WITHDRAWN");
   BOOST_CHECK_EQUAL(bond_request(3)["state"].as_string(), "VALID");
   for (uint64_t id = 1; id <= 3; ++id) BOOST_CHECK(bond_request(id)["outcome_acknowledged"].as_bool());
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), 0);
   BOOST_CHECK(totals()["held"].as_uint128() == 3 * example_deposit);
   BOOST_REQUIRE_EQUAL(success(), push(custody_andon, andon_abi, custody_andon, "clear"_n, mvo()("note", "test")));
   crank();
   BOOST_CHECK_EQUAL(totals()["unpaid_refunds"].as_uint64(), example_deposit);
} FC_LOG_AND_RETHROW()

/// A provable but policy-ineligible deposit is payable in full to its original signer.
BOOST_FIXTURE_TEST_CASE(custody_refunds_rejected_proven_deposits, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   constexpr uint32_t audit_seconds = 5;
   audit_budget(default_capacity, audit_seconds);
   start_dispatch_chain();
   const auto eligible = source_deposit(2);
   const auto rejected = source_deposit(3, 2 * example_deposit, example_deposit, 1, 0);
   receive({config_result(1), deposit_event(eligible), deposit_event(rejected)});
   crank();
   BOOST_CHECK(totals()["held"].as_uint128() == example_deposit);
   BOOST_CHECK_EQUAL(totals()["unpaid_refunds"].as_uint64(), example_deposit);
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), 0);
   BOOST_CHECK_EQUAL(desyndication(1)["net"].as_uint64(), example_deposit);
   BOOST_CHECK_EQUAL(desyndication(1)["deposit_sequence"].as_uint64(), rejected.event_sequence());
   advance_source_epoch();
   BOOST_REQUIRE_GT(desyndication(1)["sent_epoch"].as_uint64(), 0);
   BOOST_CHECK_EQUAL(wasm_assert_msg("custody desyndication is not eligible for cancellation"),
                     call(custody_governance, "canceldesynd"_n, pair()("desyndication_id", 1)));
   const auto paid = outcome(4, 1, DESYNDICATE_TOKEN_STATUS_PAID, example_deposit);
   receive({paid});
   BOOST_CHECK_EQUAL(totals()["liability"].as_uint64(), example_deposit);
   BOOST_CHECK_EQUAL(totals()["unpaid_refunds"].as_uint64(), 0);
   BOOST_CHECK_EQUAL(deposit_receipt(eligible.event_sequence())["state"].as_string(), "HELD");
   BOOST_CHECK_EQUAL(deposit_receipt(rejected.event_sequence())["state"].as_string(), "REFUNDED");
   prune_receipts(); // Desyndication and refunded deposit are still within the window.
   BOOST_CHECK(!desyndication(1).is_null());
   advance_source_epoch();
   prune_receipts();
   BOOST_CHECK(desyndication(1).is_null());
   BOOST_CHECK(deposit_receipt(rejected.event_sequence()).is_null());
   BOOST_CHECK(!deposit_receipt(eligible.event_sequence()).is_null());
   receive({paid}); // Historical bytes after expiry cannot mutate the watermark or cord.
   BOOST_CHECK(!cord_pulled());
   BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), 4);
   BOOST_CHECK_EQUAL(custody_row("replaydiag"_n, "replay_diagnostic")["sequence"].as_uint64(), 4);
} FC_LOG_AND_RETHROW()

/// An inbound hold crosses the high-water mark without stalling intake or underwriting.
BOOST_FIXTURE_TEST_CASE(custody_intake_and_underwriting_continue_at_capacity, spl_custody_tester) try {
   constexpr uint32_t small_capacity = 12;
   constexpr uint64_t position_cap = 3 * example_deposit;
   BOOST_CHECK_NE(success(), configure(custody_token, custody_mode, 1));
   BOOST_CHECK_NE(success(), configure(custody_token, custody_mode, example_minimum, 0,
                                      default_position_cap, default_maximum_deposit, 0));
   BOOST_REQUIRE_EQUAL(success(), configure(custody_token, custody_mode, example_deposit, 0,
                                            position_cap, example_deposit));
   audit_budget(small_capacity, 5);
   start_dispatch_chain();
   receive({config_result(1), deposit_event(source_deposit(2)),
            deposit_event(source_deposit(3, 2 * example_deposit)),
            deposit_event(source_deposit(4, 3 * example_deposit))});
   BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), 4);
   BOOST_CHECK_EQUAL(totals()["receipt_count"].as_uint64(), small_capacity + 1);
   BOOST_CHECK(totals()["held"].as_uint128() == position_cap);
   BOOST_CHECK(!cord_pulled());
   crank();
   for (uint64_t id = 1; id <= 3; ++id) accept_bond(id);
   BOOST_REQUIRE_EQUAL(success(), push(custody_andon, andon_abi, custody_andon, "pull"_n, mvo()("reason", "test")));
   advance_source_epoch();
   crank();
   for (uint64_t id = 1; id <= 3; ++id) BOOST_CHECK_EQUAL(bond_request(id)["state"].as_string(), "APPROVED");
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), 0);
   prune_receipts();
   BOOST_CHECK_EQUAL(totals()["receipt_count"].as_uint64(), small_capacity);
   BOOST_REQUIRE_EQUAL(success(), push(custody_andon, andon_abi, custody_andon, "clear"_n, mvo()("note", "test")));
   crank();
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), example_deposit);
   BOOST_CHECK_LT(totals()["receipt_count"].as_uint64(), small_capacity);
} FC_LOG_AND_RETHROW()

/// A revision-zero incident and pre-launch refusal both consume their ordered sequence.
BOOST_FIXTURE_TEST_CASE(custody_requires_the_outpost_clear_revision_for_an_early_incident, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   constexpr uint64_t freeze_sequence = 1;
   auto first = vault_freeze(freeze_sequence);
   first.set_vault_balance_observed(false);
   receive({vault_event(first), config_result(2, custody_token, false)});
   BOOST_CHECK_EQUAL(incident_report()["outpost_incident_sequence"].as_uint64(), freeze_sequence);
   auto config = custody_row("config"_n, "config_row");
   BOOST_CHECK_EQUAL(config["last_refusal"].as_string(), "TOKEN_CONFIG_REFUSAL_OUTPOST_NOT_LAUNCHED");
   BOOST_CHECK_EQUAL(config["revision"].as_uint64(), 0);
   BOOST_CHECK_EQUAL(config["pending_revision"].as_uint64(), 0);
   BOOST_CHECK(cord_pulled());
   BOOST_CHECK_NE(success(), call(custody_governance, "clear"_n, pair()));
   BOOST_CHECK_NE(success(), configure(custody_token, custody_mode, example_minimum, freeze_sequence + 1));
   BOOST_REQUIRE_EQUAL(success(), configure(custody_token, custody_mode, example_minimum, freeze_sequence));
   advance_source_epoch();
   receive({config_result(3)});
   BOOST_CHECK(incident_report()["outpost_clear_applied"].as_bool());
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "clear"_n, pair()));
   BOOST_CHECK(!totals()["incident"].as_bool());
   BOOST_CHECK(cord_pulled());
} FC_LOG_AND_RETHROW()

namespace {
/// The deployment `custody_tester` registers for an outpost of `kind`, or a different one.
fc::mutable_variant_object custody_outpost(ChainKind kind, bool admitted = true) {
   using namespace sysio_system::test_support;
   return kind == CHAIN_KIND_EVM ? evm_outpost_mvo(admitted ? evm_outpost : evm_other_outpost, evm_outpost_inbound)
                                 : svm_outpost_mvo(admitted ? spl_program : svm_other_program);
}

/// A second active outpost, of the other chain family, has a custody pair of its own. Through it deliver events that
/// name the fixture's pair, or name the second pair on the fixture's chain, then the second pair's own deposit while
/// its chain's registered deployment is not the one the pair pinned. Custody refuses the identity of each.
void check_ignores_other_outpost(custody_tester& tester) {
   const bool on_evm = tester.kind == CHAIN_KIND_EVM;
   const char* other_code = on_evm ? custody_chain : evm_custody_chain;
   const auto other_kind = on_evm ? CHAIN_KIND_SVM : CHAIN_KIND_EVM;
   constexpr auto other_token = "OTHERTOK";
   constexpr uint32_t other_id = 1;
   BOOST_REQUIRE_EQUAL(tester.success(), tester.push(tester.EPOCH_ACCOUNT, tester.epoch_abi, tester.EPOCH_ACCOUNT,
      "setconfig"_n, mvo()("chain_code", other_code)("epoch_duration_sec", 60)("traffic_wait_sec", 0)
      ("late_window_sec", 0)("operators_per_epoch", 1)
      ("batch_operator_minimum_active", tester.SCHEDULE_GROUPS)("batch_op_groups", tester.SCHEDULE_GROUPS)
      ("epoch_retention_envelope_log_count", 200)));
   BOOST_REQUIRE_EQUAL(tester.success(), tester.push(tester.CHAINS_ACCOUNT, tester.chains_abi, tester.CHAINS_ACCOUNT,
      "regchain"_n, mvo()("kind", other_kind)("code", other_code)("external_chain_id", other_id)
      ("name", std::string("other-outpost"))("description", std::string{})
      ("outpost", custody_outpost(other_kind))));
   sysio_system::test_support::served_chains::serve(tester, {tester.BATCHOP, tester.BATCHOP_NEXT},
                                                    {{other_code, other_kind}});
   BOOST_REQUIRE_EQUAL(tester.success(), tester.push(tester.EPOCH_ACCOUNT, tester.epoch_abi, tester.EPOCH_ACCOUNT,
      "schbatchgps"_n, mvo()("chain_code", other_code)));

   using key_type = fc::crypto::private_key::key_type;
   custody_outpost_state other{other_code, other_kind, external::chain{{other_code, other_token, other_kind, other_id}},
                               fc::crypto::private_key::generate(on_evm ? key_type::ed : key_type::em)};
   tester.tier = TOKEN_RISK_TIER_ISSUER_RISK; // The only tier both chain families admit.
   BOOST_REQUIRE_EQUAL(tester.success(), tester.configure());
   tester.swap_outpost(other);
   tester.register_mint(other_token, second_mint_byte);
   BOOST_REQUIRE_EQUAL(tester.success(), tester.configure(other_token));
   tester.swap_outpost(other);
   tester.start_dispatch_chain();
   tester.receive({tester.config_result(1)});
   const auto before = fc::json::to_string(tester.totals(), fc::time_point::maximum());

   // The fixture pair's own events, then its deposit moved to the second chain's code.
   const auto own = tester.source_deposit(2);
   auto renamed = own;
   renamed.set_chain_code(fc::slug_name{other_code}.value);
   const auto report = tester.vault_freeze(2);

   // Each custody action one delivery runs, by its console: empty when custody applied the event.
   const auto deliver = [&](const std::vector<external::attestation>& events) {
      const auto trace = tester.deliver_trace(tester.dispatch_chain, tester.source.envelope(tester.current_epoch(), events));
      BOOST_REQUIRE(trace != nullptr);
      BOOST_REQUIRE(!trace->except);
      std::vector<std::string> consoles;
      for (const auto& action : trace->action_traces)
         if (action.receiver == cust_account && action.act.account == cust_account && action.act.name == "onevent"_n)
            consoles.push_back(action.console);
      tester.produce_blocks();
      return consoles;
   };
   const std::string refused = "custody: refused attestation identity";
   const std::string applied;
   const auto check_consoles = [](const std::vector<std::string>& actual, const std::vector<std::string>& expected) {
      BOOST_CHECK_EQUAL_COLLECTIONS(actual.begin(), actual.end(), expected.begin(), expected.end());
   };

   tester.swap_outpost(other);
   tester.start_dispatch_chain();
   auto deposit = tester.source_deposit(2);
   tester.set_mint(deposit, second_mint_byte);
   deposit.mutable_gross()->set_token_code(tester.code(other_token));
   // The second pair's deposit in everything but the chain it names.
   auto moved = deposit;
   moved.set_chain_code(own.chain_code());
   check_consoles(deliver({tester.deposit_event(own), tester.deposit_event(renamed), tester.vault_event(report),
                           tester.deposit_event(moved), tester.config_result(1, other_token)}),
                  {refused, refused, refused, refused, applied});
   const auto other_before = fc::json::to_string(tester.totals(other_token), fc::time_point::maximum());

   // Only the registered deployment differs between this refusal and the acceptance after it.
   tester.advance_source_epoch();
   BOOST_REQUIRE_EQUAL(tester.success(), tester.set_outpost(custody_outpost(other_kind, false)));
   check_consoles(deliver({tester.deposit_event(deposit)}), {refused});
   BOOST_CHECK_EQUAL(fc::json::to_string(tester.totals(other_token), fc::time_point::maximum()), other_before);
   BOOST_CHECK(tester.custody_row("deposits"_n, "deposit_row", other_token, 2).is_null());
   tester.advance_source_epoch();
   BOOST_REQUIRE_EQUAL(tester.success(), tester.set_outpost(custody_outpost(other_kind)));
   check_consoles(deliver({tester.deposit_event(deposit)}), {applied});
   BOOST_CHECK_EQUAL(tester.custody_row("deposits"_n, "deposit_row", other_token, 2)["state"].as_string(), "HELD");

   tester.swap_outpost(other);
   BOOST_CHECK_EQUAL(fc::json::to_string(tester.totals(), fc::time_point::maximum()), before);
   BOOST_CHECK(tester.event_receipt(2).is_null());
   BOOST_CHECK(tester.deposit_receipt(2).is_null());
   BOOST_CHECK(!tester.cord_pulled());
   // The pair's own outpost still owns sequence 2.
   tester.advance_source_epoch();
   tester.receive({tester.deposit_event(own)});
   BOOST_CHECK_EQUAL(tester.deposit_receipt(2)["state"].as_string(), "HELD");
}
} // namespace

/// Custody attestations for a Solana pair that arrive from the Ethereum outpost change nothing.
BOOST_FIXTURE_TEST_CASE(custody_ignores_the_ethereum_outpost_on_a_solana_pair, spl_custody_tester) try {
   check_ignores_other_outpost(*this);
} FC_LOG_AND_RETHROW()

/// Custody attestations for an Ethereum pair that arrive from the Solana outpost change nothing.
BOOST_FIXTURE_TEST_CASE(custody_ignores_the_solana_outpost_on_an_ethereum_pair, erc20_custody_tester) try {
   check_ignores_other_outpost(*this);
} FC_LOG_AND_RETHROW()

/// D1/D2: a pair needs a risk tier, screening needs issuer-risk, and the first applied revision pins both.
BOOST_FIXTURE_TEST_CASE(custody_pins_a_required_risk_tier_and_screening, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_UNSPECIFIED;
   BOOST_CHECK_EQUAL(wasm_assert_msg("custody risk tier must be strict or issuer-risk"), configure());
   tier = TOKEN_RISK_TIER_STRICT;
   screening = true;
   BOOST_CHECK_EQUAL(wasm_assert_msg("custody screening applies only to issuer-risk pairs"), configure());
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   screening = false;
   const auto queued = queue_config();
   BOOST_CHECK_EQUAL(queued.risk_tier(), TOKEN_RISK_TIER_ISSUER_RISK);
   BOOST_CHECK(!queued.screening());
   // Before the first applied revision nothing is pinned yet.
   auto settings = custody_row("config"_n, "config_row");
   BOOST_CHECK_EQUAL(settings["risk_tier"].as_string(), "TOKEN_RISK_TIER_UNSPECIFIED");
   BOOST_CHECK_EQUAL(settings["pending"]["risk_tier"].as_string(), "TOKEN_RISK_TIER_ISSUER_RISK");
   start_dispatch_chain();
   receive({config_result(1)});
   settings = custody_row("config"_n, "config_row");
   BOOST_CHECK_EQUAL(settings["risk_tier"].as_string(), "TOKEN_RISK_TIER_ISSUER_RISK");
   BOOST_CHECK(!settings["screening"].as_bool());

   constexpr auto changed = "custody risk tier and screening are fixed by the first applied revision";
   screening = true;
   BOOST_CHECK_EQUAL(wasm_assert_msg(changed), configure());
   screening = false;
   tier = TOKEN_RISK_TIER_STRICT;
   BOOST_CHECK_EQUAL(wasm_assert_msg(changed), configure());
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   const auto revised = queue_config();
   BOOST_CHECK_EQUAL(revised.revision(), 2);
   BOOST_CHECK_EQUAL(revised.risk_tier(), TOKEN_RISK_TIER_ISSUER_RISK);
} FC_LOG_AND_RETHROW()

/// D5: a deposit carries the pair's tier, and one that names another tier is contradicted and quarantined.
BOOST_FIXTURE_TEST_CASE(custody_quarantines_a_deposit_with_another_risk_tier, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   const auto acknowledged = source_deposit(2);
   BOOST_CHECK_EQUAL(acknowledged.risk_tier(), TOKEN_RISK_TIER_ISSUER_RISK);
   receive({config_result(1), deposit_event(acknowledged)});
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "HELD");
   BOOST_CHECK(!cord_pulled());
   advance_source_epoch();
   auto strict = source_deposit(3, 2 * example_deposit);
   strict.set_risk_tier(TOKEN_RISK_TIER_STRICT);
   receive_with_liq(deposit_event(strict));
   BOOST_CHECK_EQUAL(event_receipt(3)["status"].as_string(), "CONTRADICTED");
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "QUARANTINED");
   // A contradiction points at our code, not the issuer: it pulls the cord on an issuer-risk pair too.
   BOOST_CHECK(cord_pulled());
} FC_LOG_AND_RETHROW()

/// D4: an issuer-risk vault freeze opens only that pair's incident; a strict pair keeps settling and its freeze pulls.
BOOST_FIXTURE_TEST_CASE(custody_issuer_risk_vault_freeze_holds_only_its_pair, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   BOOST_REQUIRE_EQUAL(success(), configure());
   tier = TOKEN_RISK_TIER_STRICT;
   BOOST_REQUIRE_EQUAL(success(), configure(second_custody_token));
   start_dispatch_chain();
   link_wallet(custody_holder, wallet, CHAIN_KIND_SVM);
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   receive({config_result(1), config_result(1, second_custody_token), deposit_event(source_deposit(2))});
   advance_source_epoch();
   receive({vault_event(vault_freeze(3, example_deposit, example_deposit))});
   BOOST_CHECK_EQUAL(event_receipt(3)["status"].as_string(), "APPLIED");
   BOOST_CHECK(totals()["incident"].as_bool());
   BOOST_CHECK(!cord_pulled());
   const auto causes = incident_report()["causes"].get_array();
   BOOST_REQUIRE_EQUAL(causes.size(), 1);
   BOOST_CHECK_EQUAL(causes.front()["cause"].as_string(), "VAULT_FROZEN_REPORTED");
   BOOST_CHECK_EQUAL(wasm_assert_msg("custody pair has an unresolved incident"),
                     call(custody_receiver, "sweep"_n, pair()("holder", custody_holder)));

   // The strict pair beside it still takes deposits and underwrites them.
   tier = TOKEN_RISK_TIER_STRICT;
   auto strict_deposit = source_deposit(2);
   set_svm_mint(strict_deposit, second_mint_byte);
   strict_deposit.mutable_gross()->set_token_code(code(second_custody_token));
   advance_source_epoch();
   receive({deposit_event(strict_deposit)});
   BOOST_CHECK_EQUAL(custody_row("deposits"_n, "deposit_row", second_custody_token, 2)["state"].as_string(), "HELD");
   crank(second_custody_token);
   accept_bond(1);
   advance_source_epoch();
   crank(second_custody_token);
   crank(second_custody_token);
   BOOST_CHECK_EQUAL(totals(second_custody_token)["issued"].as_uint64(), example_deposit);
   BOOST_CHECK(!cord_pulled());

   // The same freeze on the strict pair pulls the cord.
   auto strict_freeze = vault_freeze(3, example_deposit, example_deposit);
   set_svm_mint(strict_freeze, second_mint_byte);
   strict_freeze.set_token_code(code(second_custody_token));
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   receive({vault_event(strict_freeze)});
   BOOST_CHECK(totals(second_custody_token)["incident"].as_bool());
   BOOST_CHECK(cord_pulled());
} FC_LOG_AND_RETHROW()

/// D4: a shortfall on an issuer-risk pair still pulls the cord.
BOOST_FIXTURE_TEST_CASE(custody_issuer_risk_shortfall_pulls_the_cord, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1), deposit_event(source_deposit(2))});
   advance_source_epoch();
   auto shortfall = vault_freeze(3, example_deposit, example_deposit - 1);
   shortfall.set_kind(TOKEN_CUSTODY_INCIDENT_KIND_SHORTFALL);
   receive({vault_event(shortfall)});
   BOOST_CHECK_EQUAL(event_receipt(3)["status"].as_string(), "APPLIED");
   BOOST_CHECK(totals()["incident"].as_bool());
   BOOST_CHECK(cord_pulled());
} FC_LOG_AND_RETHROW()

/// D4: a contradiction report on an issuer-risk pair still pulls the cord; only an issuer freeze is isolated.
BOOST_FIXTURE_TEST_CASE(custody_issuer_risk_contradiction_pulls_the_cord, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1), deposit_event(source_deposit(2))});
   advance_source_epoch();
   auto contradiction = vault_freeze(3, example_deposit, example_deposit);
   contradiction.set_kind(TOKEN_CUSTODY_INCIDENT_KIND_CONTRADICTION);
   receive({vault_event(contradiction)});
   BOOST_CHECK_EQUAL(event_receipt(3)["status"].as_string(), "APPLIED");
   BOOST_CHECK(totals()["incident"].as_bool());
   BOOST_CHECK(cord_pulled());
} FC_LOG_AND_RETHROW()

/// D9: a vault freeze while a deposit is BONDED does not invalidate it; release waits for the clear.
BOOST_FIXTURE_TEST_CASE(custody_bonded_deposit_survives_an_issuer_freeze, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   link_wallet(custody_holder, wallet, CHAIN_KIND_SVM);
   receive({config_result(1), deposit_event(source_deposit(2))});
   crank();
   accept_bond();
   BOOST_CHECK_EQUAL(bond_request(1)["state"].as_string(), "BONDED");
   constexpr uint64_t freeze_sequence = 3;
   advance_source_epoch();
   receive({vault_event(vault_freeze(freeze_sequence, example_deposit, example_deposit))});
   BOOST_CHECK(totals()["incident"].as_bool());
   BOOST_CHECK(!cord_pulled());
   advance_source_epoch();
   crank();
   crank();
   BOOST_CHECK_EQUAL(bond_request(1)["state"].as_string(), "APPROVED");
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "HELD");
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), 0);

   BOOST_REQUIRE_EQUAL(success(), configure(custody_token, custody_mode, example_minimum, freeze_sequence));
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   receive({config_result(freeze_sequence + 1, custody_token, true, example_deposit)});
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "clear"_n, pair()));
   BOOST_CHECK(!totals()["incident"].as_bool());
   crank();
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "CREDITED");
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), example_deposit);
   BOOST_CHECK(!cord_pulled());
} FC_LOG_AND_RETHROW()

/// D8: a strict pair's refund stays uncancellable; see also custody_refunds_rejected_proven_deposits.
BOOST_FIXTURE_TEST_CASE(custody_strict_refund_is_not_cancellable, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1), deposit_event(source_deposit(2, example_deposit, example_deposit, 1, 0))});
   crank();
   BOOST_CHECK_EQUAL(desyndication(1)["purpose"].as_string(), "DESYNDICATE_TOKEN_PURPOSE_REFUND");
   advance_source_epoch();
   BOOST_REQUIRE_GT(desyndication(1)["sent_epoch"].as_uint64(), 0);
   BOOST_CHECK_EQUAL(wasm_assert_msg("custody desyndication is not eligible for cancellation"),
                     call(custody_governance, "canceldesynd"_n, pair()("desyndication_id", 1)));
   // An unrequested CANCELLED refund result is a contradiction on a strict pair.
   receive_with_liq(outcome(3, 1, DESYNDICATE_TOKEN_STATUS_CANCELLED, example_deposit));
   BOOST_CHECK_EQUAL(event_receipt(3)["status"].as_string(), "CONTRADICTED");
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUND_QUEUED");
   BOOST_CHECK(cord_pulled());
} FC_LOG_AND_RETHROW()

/// D8: an issuer-risk refund cancel returns the units to held, then a re-queued refund pays and prunes to baseline.
BOOST_FIXTURE_TEST_CASE(custody_issuer_risk_refund_cancel_requeues_within_its_reservation, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   BOOST_REQUIRE_EQUAL(success(), configure());
   audit_budget(default_capacity, 5);
   start_dispatch_chain();
   receive({config_result(1)});
   advance_source_epoch();
   prune_all();
   const auto baseline = receipt_count();

   receive({deposit_event(source_deposit(2, example_deposit, example_deposit, 1, 0))});
   crank();
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUND_QUEUED");
   BOOST_CHECK_EQUAL(deposit_receipt(2)["refund_reservation"].as_string(), "USED");
   advance_source_epoch();
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "canceldesynd"_n, pair()("desyndication_id", 1)));
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   receive({outcome(3, 1, DESYNDICATE_TOKEN_STATUS_CANCELLED, example_deposit)});
   BOOST_CHECK_EQUAL(event_receipt(3)["status"].as_string(), "APPLIED");
   BOOST_CHECK_EQUAL(desyndication(1)["status"].as_string(), "DESYNDICATE_TOKEN_STATUS_CANCELLED");
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUND_CANCELLED");
   BOOST_CHECK(totals()["held"].as_uint128() == example_deposit);
   BOOST_CHECK_EQUAL(totals()["unpaid_refunds"].as_uint64(), 0);
   BOOST_CHECK_EQUAL(totals()["liability"].as_uint64(), example_deposit);
   BOOST_CHECK(!totals()["incident"].as_bool());
   BOOST_CHECK(!cord_pulled());

   // Re-queuing a cancelled refund is governance's call; the depositor's own authority is not enough.
   BOOST_CHECK_EQUAL(error("missing authority of sysio"),
                     call(custody_holder, "refund"_n, pair()("holder", custody_holder)("sequence", 2)));
   const auto before = receipt_count();
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "refund"_n,
      pair()("holder", custody_holder)("sequence", 2)));
   BOOST_CHECK_EQUAL(receipt_count(), before + 2);
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUND_DUE");
   BOOST_CHECK_EQUAL(deposit_receipt(2)["refund_reservation"].as_string(), "RESERVED");
   crank();
   BOOST_CHECK_EQUAL(desyndication(2)["net"].as_uint64(), example_deposit);
   advance_source_epoch();
   receive({outcome(4, 2, DESYNDICATE_TOKEN_STATUS_PAID, 0)});
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUNDED");
   BOOST_CHECK_EQUAL(totals()["liability"].as_uint64(), 0);
   BOOST_CHECK(!cord_pulled());
   prune_all();
   BOOST_CHECK_EQUAL(receipt_count(), baseline);
   BOOST_CHECK(deposit_receipt(2).is_null());
} FC_LOG_AND_RETHROW()

/// D7: screen and unscreen are governance-only, strict, and accept only well-formed WIRE or SVM entries.
BOOST_FIXTURE_TEST_CASE(custody_screening_list_validates_its_entries, spl_custody_tester) try {
   const auto key = screened_svm(wallet);
   BOOST_CHECK_EQUAL(error("missing authority of sysio"), update_screening("screen"_n, {key}, custody_holder));
   BOOST_CHECK_EQUAL(wasm_assert_msg("screen list is empty"), update_screening("screen"_n, {}));
   constexpr auto invalid =
      "screened address must be a WIRE account, a 32-byte SVM key or a 20-byte EVM address";
   BOOST_CHECK_EQUAL(wasm_assert_msg(invalid), update_screening("screen"_n, {
      mvo()("kind", CHAIN_KIND_WIRE)("account", custody_holder)("address", svm_key(wallet))}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(invalid), update_screening("screen"_n, {
      mvo()("kind", CHAIN_KIND_WIRE)("account", name{})("address", std::vector<char>{})}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(invalid), update_screening("screen"_n, {
      mvo()("kind", CHAIN_KIND_SVM)("account", custody_holder)("address", svm_key(wallet))}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(invalid), update_screening("screen"_n, {
      mvo()("kind", CHAIN_KIND_SVM)("account", name{})("address", std::vector<char>(solana_key_size - 1, 1))}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(invalid), update_screening("screen"_n, {
      mvo()("kind", CHAIN_KIND_EVM)("account", name{})("address", svm_key(wallet))}));
   BOOST_CHECK_EQUAL(wasm_assert_msg("address is not screened"), update_screening("unscreen"_n, {key}));
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {key, screened_wire(custody_holder)}));
   BOOST_CHECK_EQUAL(wasm_assert_msg("address is already screened"),
                     update_screening("screen"_n, {screened_wire(custody_holder)}));
   BOOST_CHECK_EQUAL(error("missing authority of sysio"), update_screening("unscreen"_n, {key}, custody_holder));
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {key, screened_wire(custody_holder)}));
   BOOST_CHECK_EQUAL(wasm_assert_msg("address is not screened"), update_screening("unscreen"_n, {key}));
} FC_LOG_AND_RETHROW()

/// D7: on a screening pair every way units leave or change hands refuses a listed account or key.
BOOST_FIXTURE_TEST_CASE(custody_screening_refuses_every_listed_outflow, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   screening = true;
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1), deposit_event(source_deposit(2))});
   crank();
   accept_bond();
   advance_source_epoch();
   crank();
   crank();
   BOOST_REQUIRE_EQUAL(totals()["issued"].as_uint64(), example_deposit); // Parked: the key is not linked yet.
   link_wallet(custody_holder, wallet, CHAIN_KIND_SVM);
   constexpr auto refused = "custody address is screened";
   const auto key = screened_svm(wallet);
   const auto holder = screened_wire(custody_holder);
   const auto receiver = screened_wire(custody_receiver);
   const auto sweep = [&] { return call(custody_receiver, "sweep"_n, pair()("holder", custody_holder)); };

   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {key}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), sweep());
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {key}));
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {holder}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), sweep());
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {holder}));
   BOOST_REQUIRE_EQUAL(success(), sweep());
   produce_blocks();

   const auto transfer = [&](name from, name to) {
      return call(from, "transfer"_n, pair()("from", from)("to", to)("amount", 1)("memo", ""));
   };
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {receiver}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), transfer(custody_holder, custody_receiver));
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {receiver}));
   // A recipient is also screened through the SVM key it has linked.
   const auto receiver_wallet = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::ed);
   link_wallet(custody_receiver, receiver_wallet, CHAIN_KIND_SVM);
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {screened_svm(receiver_wallet)}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), transfer(custody_holder, custody_receiver));
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {screened_svm(receiver_wallet)}));
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {holder}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), transfer(custody_holder, custody_receiver));

   const auto withdraw = [&] {
      return call(custody_holder, "withdraw"_n,
                  pair()("holder", custody_holder)("gross", withdrawal_gross)("max_fee", withdrawal_fee));
   };
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), withdraw());
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {holder}));
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {key}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), withdraw());
   // A sender is also screened through the SVM key it has linked.
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), transfer(custody_holder, custody_receiver));

   // A holder's own refund of a HELD deposit refuses a listed holder and a listed depositor key.
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {key}));
   receive({deposit_event(source_deposit(3, 2 * example_deposit))});
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "HELD");
   const auto refund = [&] { return call(custody_holder, "refund"_n, pair()("holder", custody_holder)("sequence", 3)); };
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {holder}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), refund());
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {holder}));
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {key}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), refund());
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {key}));
   BOOST_REQUIRE_EQUAL(success(), transfer(custody_holder, custody_receiver));
   BOOST_REQUIRE_EQUAL(success(), withdraw());
   BOOST_REQUIRE_EQUAL(success(), refund());
   BOOST_CHECK(!cord_pulled());
} FC_LOG_AND_RETHROW()

/// D7: a pair without screening never reads the list.
BOOST_FIXTURE_TEST_CASE(custody_unscreened_pair_ignores_the_list, spl_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   link_wallet(custody_holder, wallet, CHAIN_KIND_SVM);
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n,
      {screened_svm(wallet), screened_wire(custody_holder), screened_wire(custody_receiver)}));
   receive({config_result(1), deposit_event(source_deposit(2))});
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "HELD");
   crank();
   accept_bond();
   advance_source_epoch();
   crank();
   crank();
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "CREDITED");
   BOOST_REQUIRE_EQUAL(success(), call(custody_holder, "transfer"_n, pair()
      ("from", custody_holder)("to", custody_receiver)("amount", 1)("memo", "")));
   BOOST_REQUIRE_EQUAL(success(), call(custody_holder, "withdraw"_n,
      pair()("holder", custody_holder)("gross", withdrawal_gross)("max_fee", withdrawal_fee)));
} FC_LOG_AND_RETHROW()

/// D7/D8: a deposit from a listed key is SCREENED at intake; once unlisted, a governance refund costs no new slots.
BOOST_FIXTURE_TEST_CASE(custody_screens_a_listed_depositor_at_intake, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   screening = true;
   BOOST_REQUIRE_EQUAL(success(), configure());
   audit_budget(default_capacity, 5);
   start_dispatch_chain();
   receive({config_result(1)});
   advance_source_epoch();
   prune_all();
   const auto baseline = receipt_count();
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {screened_svm(wallet)}));
   receive({deposit_event(source_deposit(2))});
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "SCREENED");
   BOOST_CHECK(totals()["held"].as_uint128() == example_deposit);
   crank();
   BOOST_CHECK(bond_request(1).is_null());
   BOOST_CHECK(desyndication(1).is_null());
   BOOST_CHECK_EQUAL(wasm_assert_msg("custody address is screened"),
                     call(custody_governance, "refund"_n, pair()("holder", custody_holder)("sequence", 2)));
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {screened_svm(wallet)}));
   const auto before = receipt_count();
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "refund"_n,
      pair()("holder", custody_holder)("sequence", 2)));
   BOOST_CHECK_EQUAL(receipt_count(), before);
   crank();
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUND_QUEUED");
   advance_source_epoch();
   receive({outcome(3, 1, DESYNDICATE_TOKEN_STATUS_PAID, 0)});
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUNDED");
   prune_all();
   BOOST_CHECK_EQUAL(receipt_count(), baseline);
   BOOST_CHECK(!cord_pulled());
} FC_LOG_AND_RETHROW()

/// D7: a depositor listed after HELD whose bond times out is SCREENED at the refund-queue site, with no refund sent,
/// and the refund behind it in the order is still queued.
BOOST_FIXTURE_TEST_CASE(custody_screens_a_timed_out_refund_without_sending_it, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   screening = true;
   BOOST_REQUIRE_EQUAL(success(), configure());
   audit_budget(default_capacity, 5);
   start_dispatch_chain();
   receive({config_result(1)});
   advance_source_epoch();
   prune_all();
   const auto baseline = receipt_count();
   const auto other = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::ed);
   receive({deposit_event(source_deposit(2)),
            deposit_event(from_signer(source_deposit(3, 2 * example_deposit), other))});
   crank();
   BOOST_CHECK_EQUAL(bond_request(1)["state"].as_string(), "OPEN");
   BOOST_CHECK_EQUAL(bond_request(2)["state"].as_string(), "OPEN");
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {screened_svm(wallet)}));
   produce_block(fc::seconds(underwriting_timeout + 1));
   crank(); // Both requests time out and both deposits become refundable.
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUND_DUE");
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "REFUND_DUE");
   crank(); // The listed head of the refund order is screened, and nothing is sent.
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "SCREENED");
   BOOST_CHECK_EQUAL(bond_request(1)["state"].as_string(), "WITHDRAWN");
   BOOST_CHECK(bond_request(1)["outcome_acknowledged"].as_bool());
   BOOST_CHECK(desyndication(1).is_null());
   BOOST_CHECK_EQUAL(totals()["desyndication_id"].as_uint64(), 0);
   BOOST_CHECK_EQUAL(totals()["unpaid_refunds"].as_uint64(), 0);
   crank(); // The refund behind it is queued.
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "REFUND_QUEUED");
   BOOST_CHECK_EQUAL(desyndication(1)["deposit_sequence"].as_uint64(), 3);
   BOOST_CHECK(desyndication(1)["recipient"].as<std::vector<char>>() == svm_key(other));
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "SCREENED");
   BOOST_CHECK_EQUAL(totals()["unpaid_refunds"].as_uint64(), example_deposit);
   BOOST_CHECK(totals()["held"].as_uint128() == example_deposit);

   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {screened_svm(wallet)}));
   const auto before = receipt_count();
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "refund"_n,
      pair()("holder", custody_holder)("sequence", 2)));
   BOOST_CHECK_EQUAL(receipt_count(), before);
   crank();
   BOOST_CHECK_EQUAL(desyndication(2)["deposit_sequence"].as_uint64(), 2);
   BOOST_CHECK_EQUAL(desyndication(2)["net"].as_uint64(), example_deposit);
   advance_source_epoch();
   receive({outcome(4, 1, DESYNDICATE_TOKEN_STATUS_PAID, example_deposit),
            outcome(5, 2, DESYNDICATE_TOKEN_STATUS_PAID, 0)});
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUNDED");
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "REFUNDED");
   prune_all();
   BOOST_CHECK_EQUAL(receipt_count(), baseline);
   BOOST_CHECK(!cord_pulled());
} FC_LOG_AND_RETHROW()

/// D7: release screens a listed depositor key and a key linked to a listed WIRE account, settles both bonds, and keeps
/// releasing the deposits behind them. Governance cannot refund a deposit while the linked account stays listed.
BOOST_FIXTURE_TEST_CASE(custody_screens_a_listed_release_without_stopping_the_loop, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   screening = true;
   BOOST_REQUIRE_EQUAL(success(), configure());
   audit_budget(default_capacity, 5);
   start_dispatch_chain();
   receive({config_result(1)});
   advance_source_epoch();
   prune_all();
   const auto baseline = receipt_count();
   const auto linked = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::ed);
   const auto other = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::ed);
   link_wallet(custody_holder, linked, CHAIN_KIND_SVM);
   receive({deposit_event(source_deposit(2)),
            deposit_event(from_signer(source_deposit(3, 2 * example_deposit), linked)),
            deposit_event(from_signer(source_deposit(4, 3 * example_deposit), other))});
   crank();
   accept_bond(1);
   accept_bond(2);
   accept_bond(3);
   advance_source_epoch();
   crank();
   BOOST_CHECK_EQUAL(bond_request(1)["state"].as_string(), "APPROVED");
   BOOST_CHECK_EQUAL(bond_request(2)["state"].as_string(), "APPROVED");
   // The second depositor's key is not listed; only the WIRE account it is linked to is.
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n,
      {screened_svm(wallet), screened_wire(custody_holder)}));
   crank();
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "SCREENED");
   BOOST_CHECK(deposit_receipt(2)["bond_settled"].as_bool());
   BOOST_CHECK_EQUAL(deposit_receipt(2)["request_id"].as_uint64(), 1);
   BOOST_CHECK(bond_request(1)["outcome_acknowledged"].as_bool());
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "SCREENED");
   BOOST_CHECK(deposit_receipt(3)["bond_settled"].as_bool());
   BOOST_CHECK_EQUAL(deposit_receipt(3)["request_id"].as_uint64(), 2);
   BOOST_CHECK(bond_request(2)["outcome_acknowledged"].as_bool());
   BOOST_CHECK_EQUAL(deposit_receipt(4)["state"].as_string(), "CREDITED");
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), example_deposit);
   BOOST_CHECK(totals()["held"].as_uint128() == 2 * example_deposit);

   // Unlisting the key alone does not clear the deposit its linked account made.
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {screened_svm(wallet)}));
   const auto before = receipt_count();
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "refund"_n,
      pair()("holder", custody_holder)("sequence", 2)));
   BOOST_CHECK_EQUAL(wasm_assert_msg("custody address is screened"), call(custody_governance, "refund"_n,
      pair()("holder", custody_holder)("sequence", 3)));
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "SCREENED");
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {screened_wire(custody_holder)}));
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "refund"_n,
      pair()("holder", custody_holder)("sequence", 3)));
   BOOST_CHECK_EQUAL(receipt_count(), before);
   crank();
   crank();
   BOOST_CHECK_EQUAL(desyndication(1)["deposit_sequence"].as_uint64(), 2);
   BOOST_CHECK_EQUAL(desyndication(2)["deposit_sequence"].as_uint64(), 3);
   BOOST_CHECK(desyndication(2)["recipient"].as<std::vector<char>>() == svm_key(linked));
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   receive({outcome(5, 1, DESYNDICATE_TOKEN_STATUS_PAID, 2 * example_deposit),
            outcome(6, 2, DESYNDICATE_TOKEN_STATUS_PAID, example_deposit)});
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUNDED");
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "REFUNDED");
   prune_all();
   BOOST_CHECK_EQUAL(receipt_count(), baseline);
   BOOST_CHECK(!cord_pulled());
} FC_LOG_AND_RETHROW()

/// D7/D8: a cancelled refund whose depositor is listed lands in SCREENED; once unlisted it re-queues at 2 slots.
BOOST_FIXTURE_TEST_CASE(custody_screens_a_cancelled_refund_of_a_listed_depositor, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   screening = true;
   BOOST_REQUIRE_EQUAL(success(), configure());
   audit_budget(default_capacity, 5);
   start_dispatch_chain();
   receive({config_result(1)});
   advance_source_epoch();
   prune_all();
   const auto baseline = receipt_count();
   receive({deposit_event(source_deposit(2, example_deposit, example_deposit, 1, 0))});
   crank();
   advance_source_epoch();
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "canceldesynd"_n, pair()("desyndication_id", 1)));
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {screened_svm(wallet)}));
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   receive({outcome(3, 1, DESYNDICATE_TOKEN_STATUS_CANCELLED, example_deposit)});
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "SCREENED");
   BOOST_CHECK_EQUAL(deposit_receipt(2)["refund_reservation"].as_string(), "USED");
   BOOST_CHECK(totals()["held"].as_uint128() == example_deposit);
   BOOST_CHECK(!cord_pulled());
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {screened_svm(wallet)}));
   const auto before = receipt_count();
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "refund"_n,
      pair()("holder", custody_holder)("sequence", 2)));
   BOOST_CHECK_EQUAL(receipt_count(), before + 2);
   crank();
   advance_source_epoch();
   receive({outcome(4, 2, DESYNDICATE_TOKEN_STATUS_PAID, 0)});
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUNDED");
   prune_all();
   BOOST_CHECK_EQUAL(receipt_count(), baseline);
} FC_LOG_AND_RETHROW()

/// D7: a key linked to a listed WIRE account is screened at intake, and at the refund-queue site when the account is
/// listed after intake. Neither sends a refund, and governance cannot refund either deposit until the account is
/// unlisted, although the key itself is never listed.
BOOST_FIXTURE_TEST_CASE(custody_screens_the_refund_of_a_key_linked_to_a_listed_account, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   screening = true;
   BOOST_REQUIRE_EQUAL(success(), configure());
   audit_budget(default_capacity, 5);
   start_dispatch_chain();
   receive({config_result(1)});
   advance_source_epoch();
   prune_all();
   const auto baseline = receipt_count();
   link_wallet(custody_holder, wallet, CHAIN_KIND_SVM);
   const auto account = screened_wire(custody_holder);
   constexpr auto refused = "custody address is screened";
   const auto refund = [&](uint64_t sequence) {
      return call(custody_governance, "refund"_n, pair()("holder", custody_holder)("sequence", sequence));
   };

   // A fee over the deposit's cap makes the amount one the pair refuses, which would otherwise be refunded.
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {account}));
   receive({deposit_event(source_deposit(2, example_deposit, example_deposit, 1, 0))});
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "SCREENED");
   crank();
   BOOST_CHECK(bond_request(1).is_null());
   BOOST_CHECK(desyndication(1).is_null());
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {account}));

   advance_source_epoch();
   receive({deposit_event(source_deposit(3, 2 * example_deposit, example_deposit, 1, 0))});
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "REFUND_DUE");
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {account}));
   crank();
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "SCREENED");
   BOOST_CHECK(desyndication(1).is_null());
   BOOST_CHECK_EQUAL(totals()["desyndication_id"].as_uint64(), 0);
   BOOST_CHECK_EQUAL(totals()["unpaid_refunds"].as_uint64(), 0);
   BOOST_CHECK(totals()["held"].as_uint128() == 2 * example_deposit);

   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), refund(2));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), refund(3));
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {account}));
   const auto before = receipt_count();
   BOOST_REQUIRE_EQUAL(success(), refund(2));
   BOOST_REQUIRE_EQUAL(success(), refund(3));
   BOOST_CHECK_EQUAL(receipt_count(), before);
   crank();
   crank();
   BOOST_CHECK_EQUAL(desyndication(1)["deposit_sequence"].as_uint64(), 2);
   BOOST_CHECK_EQUAL(desyndication(2)["deposit_sequence"].as_uint64(), 3);
   advance_source_epoch();
   receive({outcome(4, 1, DESYNDICATE_TOKEN_STATUS_PAID, example_deposit),
            outcome(5, 2, DESYNDICATE_TOKEN_STATUS_PAID, 0)});
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUNDED");
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "REFUNDED");
   prune_all();
   BOOST_CHECK_EQUAL(receipt_count(), baseline);
   BOOST_CHECK(!cord_pulled());
} FC_LOG_AND_RETHROW()

/// D7/D8: a cancelled refund whose key is linked to a listed WIRE account lands in SCREENED, and governance cannot
/// re-queue it until the account is unlisted.
BOOST_FIXTURE_TEST_CASE(custody_screens_a_cancelled_refund_of_a_listed_linked_account, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   screening = true;
   BOOST_REQUIRE_EQUAL(success(), configure());
   audit_budget(default_capacity, 5);
   start_dispatch_chain();
   receive({config_result(1)});
   advance_source_epoch();
   prune_all();
   const auto baseline = receipt_count();
   link_wallet(custody_holder, wallet, CHAIN_KIND_SVM);
   receive({deposit_event(source_deposit(2, example_deposit, example_deposit, 1, 0))});
   crank();
   advance_source_epoch();
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "canceldesynd"_n, pair()("desyndication_id", 1)));
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {screened_wire(custody_holder)}));
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   receive({outcome(3, 1, DESYNDICATE_TOKEN_STATUS_CANCELLED, example_deposit)});
   BOOST_CHECK_EQUAL(event_receipt(3)["status"].as_string(), "APPLIED");
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "SCREENED");
   BOOST_CHECK_EQUAL(deposit_receipt(2)["refund_reservation"].as_string(), "USED");
   BOOST_CHECK(totals()["held"].as_uint128() == example_deposit);
   BOOST_CHECK(!cord_pulled());
   const auto refund = [&] {
      return call(custody_governance, "refund"_n, pair()("holder", custody_holder)("sequence", 2));
   };
   BOOST_CHECK_EQUAL(wasm_assert_msg("custody address is screened"), refund());
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {screened_wire(custody_holder)}));
   const auto before = receipt_count();
   BOOST_REQUIRE_EQUAL(success(), refund());
   BOOST_CHECK_EQUAL(receipt_count(), before + 2);
   crank();
   advance_source_epoch();
   receive({outcome(4, 2, DESYNDICATE_TOKEN_STATUS_PAID, 0)});
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "REFUNDED");
   prune_all();
   BOOST_CHECK_EQUAL(receipt_count(), baseline);
   BOOST_CHECK(!cord_pulled());
} FC_LOG_AND_RETHROW()

namespace {
/// Every unit the outpost owes is one the depot accounts for.
void check_backed(custody_tester& tester) {
   const auto row = tester.totals();
   BOOST_CHECK(row["held"].as_uint128() + row["issued"].as_uint64() + row["unpaid_withdrawals"].as_uint64() +
               row["unpaid_refunds"].as_uint64() + row["withheld_cancellations"].as_uint64() ==
               row["liability"].as_uint64());
   BOOST_CHECK(!row["incident"].as_bool());
   BOOST_CHECK(!tester.cord_pulled());
}

/// Link a key to an account along the node-owner path, which takes no signature by the key.
void record_evm_link(custody_tester& tester, name account, const fc::crypto::private_key& signer) {
   const auto address = fc::crypto::ethereum::address_to_bytes(signer.get_public_key());
   BOOST_REQUIRE_EQUAL(tester.success(), tester.push(tester.AUTHEX_ACCOUNT, tester.authex_abi, tester.AUTHEX_ACCOUNT,
      "recordlink"_n, mvo()("account", account)("chain_kind", CHAIN_KIND_EVM)("pub_key", signer.get_public_key())
      ("native_address", std::vector<char>(address.begin(), address.end()))));
}

/// Decode a hex test vector.
std::vector<char> evm_vector(const std::string& hex) {
   std::vector<char> bytes(hex.size() / 2);
   BOOST_REQUIRE_EQUAL(fc::from_hex(hex, bytes.data(), bytes.size()), bytes.size());
   return bytes;
}
} // namespace

/// E2: an Ethereum pair is an issuer-risk ERC-20 named by 20 bytes. Its config carries no token program.
BOOST_FIXTURE_TEST_CASE(custody_admits_only_an_issuer_risk_erc20_on_ethereum, erc20_custody_tester) try {
   const std::vector<char> address(evm_address_width, 'x');
   const std::vector<char> wide(solana_key_size, 'y');
   register_token("SPLKIND", TOKEN_KIND_SPL, CHAIN_KIND_EVM, address);
   register_token("WIDE", TOKEN_KIND_ERC20, CHAIN_KIND_EVM, wide);
   register_token("ZERO", TOKEN_KIND_ERC20, CHAIN_KIND_EVM, std::vector<char>(evm_address_width, 0));
   constexpr auto invalid = "registry binding is not an active token custody candidate";
   for (const auto token : {"SPLKIND", "WIDE", "ZERO", "LIQSOL"})
      BOOST_CHECK_EQUAL(wasm_assert_msg(invalid), configure(token));

   tier = TOKEN_RISK_TIER_STRICT;
   screening = false;
   BOOST_CHECK_EQUAL(wasm_assert_msg("EVM custody pairs must be issuer-risk"), configure());
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   screening = true;
   const auto queued = queue_config();
   BOOST_CHECK_EQUAL(queued.mint().kind(), CHAIN_KIND_EVM);
   BOOST_CHECK_EQUAL(queued.mint().address(), std::string(evm_address_width, first_mint_byte));
   BOOST_CHECK(queued.token_program().empty());
   BOOST_CHECK_EQUAL(queued.risk_tier(), TOKEN_RISK_TIER_ISSUER_RISK);
   BOOST_CHECK(queued.screening());
   BOOST_CHECK(custody_row("config"_n, "config_row")["chain_kind"].as<ChainKind>() == CHAIN_KIND_EVM);
} FC_LOG_AND_RETHROW()

/// E2: an ERC-20 bound to a Solana outpost is not a custody candidate, whatever its tier.
BOOST_FIXTURE_TEST_CASE(custody_refuses_an_erc20_on_solana, spl_custody_tester) try {
   register_token("ERCKIND", TOKEN_KIND_ERC20, CHAIN_KIND_SVM, std::vector<char>(solana_key_size, 'x'));
   register_token("NARROW", TOKEN_KIND_SPL, CHAIN_KIND_SVM, std::vector<char>(evm_address_width, 'y'));
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   for (const auto token : {"ERCKIND", "NARROW"})
      BOOST_CHECK_EQUAL(wasm_assert_msg("registry binding is not an active token custody candidate"),
                        configure(token));
} FC_LOG_AND_RETHROW()

/// E2: deposit, underwriting, release, withdrawal, refund and both cancellations settle on an Ethereum pair, with
/// every unit of liability accounted for after each step. Wallets cross the wire as 33-byte compressed keys.
BOOST_FIXTURE_TEST_CASE(custody_settles_every_outcome_on_ethereum, erc20_custody_tester) try {
   const auto key = em_pubkey_bytes(wallet.get_public_key());
   const std::string wire_key(key.begin(), key.end());
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1), deposit_event(source_deposit(2))});
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "HELD");
   BOOST_CHECK(deposit_receipt(2)["depositor"].as<std::vector<char>>() == key);
   check_backed(*this);
   crank();
   BOOST_CHECK_EQUAL(bond_request(1)["schema"].as_string(), "tokendeposit");
   accept_bond();
   advance_source_epoch();
   crank();
   crank();
   BOOST_CHECK_EQUAL(deposit_receipt(2)["state"].as_string(), "CREDITED");
   check_backed(*this);
   BOOST_CHECK_EQUAL(wasm_assert_msg("holder has no linked wallet on the custody chain"),
                     call(custody_receiver, "sweep"_n, pair()("holder", custody_holder)));
   link_wallet(custody_holder, wallet, CHAIN_KIND_EVM);
   BOOST_REQUIRE_EQUAL(success(), call(custody_receiver, "sweep"_n, pair()("holder", custody_holder)));
   BOOST_REQUIRE_EQUAL(success(), call(custody_holder, "transfer"_n, pair()
      ("from", custody_holder)("to", custody_receiver)("amount", 1)("memo", "")));
   check_backed(*this);

   // A withdrawal is paid to the holder's linked key.
   const auto paid = queue_withdrawal(custody_holder);
   BOOST_CHECK_EQUAL(paid.recipient().kind(), CHAIN_KIND_EVM);
   BOOST_CHECK_EQUAL(paid.recipient().address(), wire_key);
   BOOST_CHECK_EQUAL(paid.mint().kind(), CHAIN_KIND_EVM);
   check_backed(*this);
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   uint64_t liability = example_deposit - withdrawal_net;
   receive({outcome(3, 1, DESYNDICATE_TOKEN_STATUS_PAID, liability)});
   BOOST_CHECK_EQUAL(desyndication(1)["status"].as_string(), "DESYNDICATE_TOKEN_STATUS_PAID");
   check_backed(*this);
   advance_source_epoch();

   // A cancelled withdrawal returns the holder's units.
   const auto issued = totals()["issued"].as_uint64();
   const auto cancelled = queue_withdrawal(custody_holder, example_minimum, withdrawal_fee);
   check_backed(*this);
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "canceldesynd"_n, pair()("desyndication_id", 2)));
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   BOOST_CHECK_EQUAL(totals()["unpaid_withdrawals"].as_uint64(), cancelled.net().amount());
   receive({outcome(4, 2, DESYNDICATE_TOKEN_STATUS_CANCELLED, liability)});
   BOOST_CHECK_EQUAL(desyndication(2)["status"].as_string(), "DESYNDICATE_TOKEN_STATUS_CANCELLED");
   check_backed(*this);
   if (desyndication(2)["credit_pending"].as_bool())
      BOOST_REQUIRE_EQUAL(success(), call(custody_receiver, "recredit"_n, pair()("desyndication_id", 2)));
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), issued);
   check_backed(*this);
   advance_source_epoch();

   // A refused deposit is refunded to the key it came from; its first refund is cancelled and sent again.
   liability += example_deposit;
   receive({deposit_event(source_deposit(5, liability, example_deposit, 1, 0))});
   BOOST_CHECK_EQUAL(deposit_receipt(5)["state"].as_string(), "REFUND_DUE");
   check_backed(*this);
   crank();
   BOOST_CHECK(desyndication(3)["recipient"].as<std::vector<char>>() == key);
   check_backed(*this);
   advance_source_epoch();
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "canceldesynd"_n, pair()("desyndication_id", 3)));
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   receive({outcome(6, 3, DESYNDICATE_TOKEN_STATUS_CANCELLED, liability)});
   BOOST_CHECK(totals()["held"].as_uint128() == example_deposit);
   check_backed(*this);
   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "refund"_n,
      pair()("holder", custody_holder)("sequence", 5)));
   crank();
   check_backed(*this);
   advance_source_epoch();
   liability -= example_deposit;
   receive({outcome(7, 4, DESYNDICATE_TOKEN_STATUS_PAID, liability)});
   BOOST_CHECK_EQUAL(deposit_receipt(5)["state"].as_string(), "REFUNDED");
   BOOST_CHECK_EQUAL(totals()["liability"].as_uint64(), liability);
   check_backed(*this);
} FC_LOG_AND_RETHROW()

/// E3: the address derived from a compressed key matches ethers' for both parities and the host's for random keys,
/// and bytes that are not a compressed curve point are refused.
BOOST_FIXTURE_TEST_CASE(custody_derives_the_address_of_a_compressed_key, erc20_custody_tester) try {
   // Public keys of private keys 1 and 6, and of the curve order minus 1 (key 1 with the other parity).
   const std::string generator_x = "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798";
   struct vector { std::string key, address; };
   const std::vector<vector> vectors{
      {"02" + generator_x, "7e5f4552091a69125d5dfcb7b8c2659029395bdf"},
      {"03fff97bd5755eeea420453a14355235d382f6472f8568a18b2f057a1460297556",
       "e57bfe9f44b819898f47bf37e5af72a0783e1141"},
      {"03" + generator_x, "80c0dbf239224071c59dd8970ab9d542e3414ab2"}};
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   fc::variants entries;
   std::vector<external::attestation> events{config_result(1)};
   uint64_t sequence = 1;
   const auto deposit = [&](const std::vector<char>& key) {
      ++sequence;
      events.push_back(deposit_event(from_wallet(source_deposit(sequence, (sequence - 1) * example_deposit), key)));
   };
   for (const auto& [key, address] : vectors) {
      entries.push_back(screened_evm(evm_vector(address)));
      deposit(evm_vector(key));
   }
   constexpr uint32_t random_keys = 4;
   for (uint32_t count = 0; count < random_keys; ++count) {
      const auto signer = new_wallet();
      entries.push_back(screened_evm(signer));
      deposit(wallet_bytes(signer));
   }
   const auto last_listed = sequence;
   deposit(wallet_bytes(wallet));
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, entries));
   receive(events);
   for (uint64_t id = 2; id <= last_listed; ++id)
      BOOST_CHECK_EQUAL(deposit_receipt(id)["state"].as_string(), "SCREENED");
   BOOST_CHECK_EQUAL(deposit_receipt(last_listed + 1)["state"].as_string(), "HELD");
   BOOST_CHECK(!cord_pulled());

   // x = 5 is on no point, x = p + 1 is not canonical, and 0x04 is not a compressed prefix.
   for (const auto& bad : {"02" + std::string(63, '0') + "5",
                           std::string("02fffffffffffffffffffffffffffffffffffffffffffffffffffffffefffffc30"),
                           "04" + generator_x, generator_x}) {
      advance_source_epoch();
      events.clear();
      deposit(evm_vector(bad));
      receive(events);
      BOOST_CHECK_EQUAL(event_receipt(sequence)["status"].as_string(), "CONTRADICTED");
      BOOST_CHECK_EQUAL(deposit_receipt(sequence)["state"].as_string(), "QUARANTINED");
   }
} FC_LOG_AND_RETHROW()

/// E3: an Ethereum entry is a nonzero 20-byte address with no account, never a key.
BOOST_FIXTURE_TEST_CASE(custody_screens_ethereum_by_address_not_key, erc20_custody_tester) try {
   constexpr auto invalid =
      "screened address must be a WIRE account, a 32-byte SVM key or a 20-byte EVM address";
   const auto refused = [&](const fc::variant& entry) {
      BOOST_CHECK_EQUAL(wasm_assert_msg(invalid), update_screening("screen"_n, {entry}));
   };
   refused(screened_evm(wallet_bytes(wallet)));
   refused(screened_evm(std::vector<char>(evm_address_width, 0)));
   refused(screened_evm(std::vector<char>(evm_address_width - 1, 1)));
   refused(mvo()("kind", CHAIN_KIND_EVM)("account", custody_holder)
                ("address", std::vector<char>(evm_address_width, 1)));
   refused(mvo()("kind", CHAIN_KIND_SVM)("account", name{})("address", std::vector<char>(evm_address_width, 1)));
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {screened_evm(wallet)}));
   BOOST_CHECK_EQUAL(wasm_assert_msg("address is already screened"),
                     update_screening("screen"_n, {screened_evm(wallet)}));
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {screened_evm(wallet)}));
} FC_LOG_AND_RETHROW()

/// E3: on an Ethereum pair every way units leave or change hands refuses a listed address, including one linked
/// along the node-owner path, and `sweep` credits only the account release would have.
BOOST_FIXTURE_TEST_CASE(custody_screening_refuses_every_listed_ethereum_outflow, erc20_custody_tester) try {
   constexpr auto second = "zsecond"_n;
   create_accounts({second});
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1), deposit_event(source_deposit(2))});
   crank();
   accept_bond();
   advance_source_epoch();
   crank();
   crank();
   BOOST_REQUIRE_EQUAL(totals()["issued"].as_uint64(), example_deposit); // Parked: the key is not linked yet.
   constexpr auto refused = "custody address is screened";
   const auto address = screened_evm(wallet);
   const auto sweep = [&](name holder) { return call(custody_receiver, "sweep"_n, pair()("holder", holder)); };
   link_wallet(custody_holder, wallet, CHAIN_KIND_EVM);
   record_evm_link(*this, second, wallet);

   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {address}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), sweep(custody_holder));
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {address}));
   BOOST_CHECK_EQUAL(wasm_assert_msg("sweep requires the account custody releases to for this wallet"), sweep(second));
   BOOST_REQUIRE_EQUAL(success(), sweep(custody_holder));

   const auto transfer = [&](name from, name to) {
      const auto result = call(from, "transfer"_n, pair()("from", from)("to", to)("amount", 1)("memo", ""));
      produce_blocks();
      return result;
   };
   // The recipient's link was recorded along the node-owner path.
   const auto receiver_wallet = new_wallet();
   record_evm_link(*this, custody_receiver, receiver_wallet);
   BOOST_REQUIRE_EQUAL(success(), transfer(custody_holder, custody_receiver));
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {screened_evm(receiver_wallet)}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), transfer(custody_holder, custody_receiver));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), transfer(custody_receiver, custody_holder));
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {screened_evm(receiver_wallet)}));

   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {address}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), transfer(custody_holder, custody_receiver));
   // The second account holds the same key, so it is listed too.
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), transfer(custody_receiver, second));
   const auto withdraw = [&] {
      return call(custody_holder, "withdraw"_n,
                  pair()("holder", custody_holder)("gross", withdrawal_gross)("max_fee", withdrawal_fee));
   };
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), withdraw());
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {address}));

   // A holder's own refund of a HELD deposit.
   receive({{ATTESTATION_TYPE_OPERATORS, {}}});
   advance_source_epoch();
   receive({deposit_event(source_deposit(3, 2 * example_deposit))});
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "HELD");
   const auto refund = [&] {
      return call(custody_holder, "refund"_n, pair()("holder", custody_holder)("sequence", 3));
   };
   BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {address}));
   BOOST_CHECK_EQUAL(wasm_assert_msg(refused), refund());
   BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {address}));
   BOOST_REQUIRE_EQUAL(success(), transfer(custody_holder, custody_receiver));
   BOOST_REQUIRE_EQUAL(success(), withdraw());
   BOOST_REQUIRE_EQUAL(success(), refund());
   check_backed(*this);
} FC_LOG_AND_RETHROW()

/// E3: a listed address stops its deposit at intake, at the refund queue, at release and at a cancelled refund. Each
/// lands in SCREENED without sending anything, and governance refunds it only once the address is unlisted.
BOOST_FIXTURE_TEST_CASE(custody_screens_a_listed_ethereum_depositor_wherever_it_stands, erc20_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   const auto intake = new_wallet();
   const auto refused = new_wallet();
   const auto released = new_wallet();
   const auto cancelled = new_wallet();
   const auto state_of = [&](uint64_t sequence) { return deposit_receipt(sequence)["state"].as_string(); };
   const auto screen = [&](const fc::crypto::private_key& signer) {
      BOOST_REQUIRE_EQUAL(success(), update_screening("screen"_n, {screened_evm(signer)}));
   };
   screen(intake);
   receive({config_result(1),
            deposit_event(from_signer(source_deposit(2), intake)),
            deposit_event(from_signer(source_deposit(3, 2 * example_deposit), released)),
            deposit_event(from_signer(source_deposit(4, 3 * example_deposit, example_deposit, 1, 0), cancelled))});
   BOOST_CHECK_EQUAL(state_of(2), "SCREENED");
   crank(); // Requests the second deposit's bond and queues the third's refund.
   BOOST_CHECK_EQUAL(state_of(4), "REFUND_QUEUED");
   accept_bond();
   advance_source_epoch();
   crank();
   BOOST_CHECK_EQUAL(bond_request(1)["state"].as_string(), "APPROVED");
   screen(released);
   crank();
   BOOST_CHECK_EQUAL(state_of(3), "SCREENED");
   BOOST_CHECK_EQUAL(totals()["issued"].as_uint64(), 0);

   BOOST_REQUIRE_EQUAL(success(), call(custody_governance, "canceldesynd"_n, pair()("desyndication_id", 1)));
   receive({deposit_event(from_signer(source_deposit(5, 4 * example_deposit, example_deposit, 1, 0), refused))});
   BOOST_CHECK_EQUAL(state_of(5), "REFUND_DUE");
   screen(refused);
   crank();
   BOOST_CHECK_EQUAL(state_of(5), "SCREENED");
   BOOST_CHECK(desyndication(2).is_null());
   screen(cancelled);
   advance_source_epoch();
   receive({outcome(6, 1, DESYNDICATE_TOKEN_STATUS_CANCELLED, 4 * example_deposit)});
   BOOST_CHECK_EQUAL(state_of(4), "SCREENED");
   BOOST_CHECK(totals()["held"].as_uint128() == 4 * example_deposit);
   check_backed(*this);

   const std::array deposits{std::pair{2, &intake}, std::pair{3, &released}, std::pair{4, &cancelled},
                             std::pair{5, &refused}};
   for (const auto& [sequence, signer] : deposits) {
      const auto refund = [&] {
         return call(custody_governance, "refund"_n, pair()("holder", custody_holder)("sequence", sequence));
      };
      BOOST_CHECK_EQUAL(wasm_assert_msg("custody address is screened"), refund());
      BOOST_REQUIRE_EQUAL(success(), update_screening("unscreen"_n, {screened_evm(*signer)}));
      BOOST_REQUIRE_EQUAL(success(), refund());
      crank();
      BOOST_CHECK_EQUAL(state_of(sequence), "REFUND_QUEUED");
   }
   check_backed(*this);
} FC_LOG_AND_RETHROW()

/// The Ethereum outpost's fullest envelope of deposits, one message each, is accepted and recorded in one delivery.
/// Each comes from its own linked wallet, so screening derives an address and reads both the wallet's and the
/// account's entries every time.
BOOST_FIXTURE_TEST_CASE(custody_records_the_most_ethereum_deposits_an_envelope_holds_in_one_delivery,
                        erc20_custody_tester) try {
   constexpr uint64_t first_deposit = 2; // The config result is sequence 1.
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   const auto admission = source.envelope(current_epoch(), {config_result(1)});
   BOOST_REQUIRE_EQUAL(success(), deliver(dispatch_chain, admission));
   sysio::opp::Envelope accepted;
   BOOST_REQUIRE(accepted.ParseFromArray(admission.data(), static_cast<int>(admission.size())));

   std::vector<std::string> deposits;
   for (size_t i = 0; i < MAX_ENVELOPE_ATTESTATIONS; ++i) {
      const name depositor = twelve_character_name(i);
      const auto signer = new_wallet();
      create_account(depositor);
      link_wallet(depositor, signer, kind);
      produce_block();
      deposits.push_back(
         from_signer(source_deposit(first_deposit + i, (i + 1) * example_deposit), signer).SerializeAsString());
   }
   advance_source_epoch();
   const auto envelope_bytes = encode_envelope_with_message_per_attestation(
      current_epoch(), ATTESTATION_TYPE_SYNDICATE_TOKEN, deposits,
      oracle::digest_bytes(oracle::epoch_digest(accepted)), accepted.messages(0).header().message_id());
   BOOST_REQUIRE_LE(envelope_bytes.size(), MAX_ENVELOPE_BYTES);

   const auto trace = deliver_trace(dispatch_chain, envelope_bytes);
   BOOST_REQUIRE(trace != nullptr);
   BOOST_REQUIRE(!trace->except);
   BOOST_TEST_MESSAGE("deliver of " << MAX_ENVELOPE_ATTESTATIONS << " Ethereum custody deposits ("
                      << envelope_bytes.size() << " bytes) ran " << trace->elapsed.count()
                      << " us; max_transaction_cpu_usage "
                      << control->get_global_properties().configuration.max_transaction_cpu_usage << " us");

   for (uint64_t sequence = first_deposit; sequence < first_deposit + MAX_ENVELOPE_ATTESTATIONS; ++sequence)
      BOOST_CHECK_EQUAL(deposit_receipt(sequence)["state"].as_string(), "HELD");
   BOOST_CHECK(totals()["held"].as_uint128() == MAX_ENVELOPE_ATTESTATIONS * example_deposit);
   BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), first_deposit + MAX_ENVELOPE_ATTESTATIONS - 1);
   check_backed(*this);
} FC_LOG_AND_RETHROW()

/// E7: an Ethereum config result without a vault carries no balance, so a liability beside it is no shortfall. The
/// same result naming its vault is an observation.
BOOST_FIXTURE_TEST_CASE(custody_reads_no_balance_from_an_ethereum_result_without_a_vault, erc20_custody_tester) try {
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1), deposit_event(source_deposit(2))});
   const auto refusal = [&](uint64_t sequence, bool with_vault) {
      const auto event = config_result(sequence, custody_token, false, example_deposit);
      TokenConfigResult result;
      BOOST_REQUIRE(result.ParseFromString(event.second));
      result.set_vault_balance(0);
      if (with_vault) result.set_vault(std::string(address_width(), admitted_vault_byte));
      return external::attestation{event.first, result.SerializeAsString()};
   };
   const auto refuse_next_revision = [&](uint64_t sequence, bool with_vault) {
      advance_source_epoch();
      BOOST_REQUIRE_EQUAL(success(), configure());
      receive({refusal(sequence, with_vault)});
      BOOST_CHECK_EQUAL(totals()["event_sequence"].as_uint64(), sequence);
   };
   refuse_next_revision(3, false);
   BOOST_CHECK_EQUAL(event_receipt(3)["status"].as_string(), "APPLIED");
   BOOST_CHECK(incident_report().is_null());
   check_backed(*this);
   refuse_next_revision(4, true);
   BOOST_CHECK(totals()["incident"].as_bool());
   BOOST_CHECK(cord_pulled());
} FC_LOG_AND_RETHROW()

/// E7: on Solana a config result without a vault is still a balance of zero.
BOOST_FIXTURE_TEST_CASE(custody_reads_a_zero_balance_from_a_solana_result_without_a_vault, spl_custody_tester) try {
   tier = TOKEN_RISK_TIER_ISSUER_RISK;
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1), deposit_event(source_deposit(2))});
   advance_source_epoch();
   BOOST_REQUIRE_EQUAL(success(), configure());
   const auto event = config_result(3, custody_token, false, example_deposit);
   TokenConfigResult result;
   BOOST_REQUIRE(result.ParseFromString(event.second));
   result.set_vault_balance(0);
   receive({{event.first, result.SerializeAsString()}});
   BOOST_CHECK(totals()["incident"].as_bool());
   BOOST_CHECK(cord_pulled());
} FC_LOG_AND_RETHROW()

/// E2: re-saving the Ethereum outpost's address in another letter case leaves the pair bound to it; another address
/// unbinds it.
BOOST_FIXTURE_TEST_CASE(custody_binds_an_ethereum_outpost_by_its_bytes, erc20_custody_tester) try {
   using sysio_system::test_support::evm_outpost_mvo;
   BOOST_REQUIRE_EQUAL(success(), configure());
   start_dispatch_chain();
   receive({config_result(1), deposit_event(source_deposit(2))});
   advance_source_epoch();
   BOOST_REQUIRE_EQUAL(success(), set_outpost(evm_outpost_mvo(evm_outpost_mixed_case, evm_outpost_inbound)));
   receive({deposit_event(source_deposit(3, 2 * example_deposit))});
   BOOST_CHECK_EQUAL(deposit_receipt(3)["state"].as_string(), "HELD");
   BOOST_REQUIRE_EQUAL(success(), configure());
   check_backed(*this);

   advance_source_epoch();
   BOOST_REQUIRE_EQUAL(success(), set_outpost(evm_outpost_mvo(evm_other_outpost, evm_outpost_inbound)));
   receive({deposit_event(source_deposit(4, 3 * example_deposit))});
   BOOST_CHECK(event_receipt(4).is_null());
   BOOST_CHECK(deposit_receipt(4).is_null());
   BOOST_CHECK(totals()["held"].as_uint128() == 2 * example_deposit);
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
