/// Cross-contract dispatch tests for accepted OPP envelopes: LIQ intake,
/// node-owner registration, source binding, and blocked unsupported payloads.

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
/// single malformed SYNDICATE_LIQ attestation (its handler refuses the payload without a
/// value-bearing effect). Probe once with `target_bytes` of padding to measure the fixed protobuf
/// overhead, then rebuild with the pad shrunk by that overhead: at sizes near the 32 KiB envelope cap every nested length
/// prefix and the `data_size` varint sit in the same 3-byte width band (16 KiB .. 2 MiB), so the
/// second pass lands exactly on target — the final REQUIRE pins it.
std::vector<char> encode_envelope_padded_to(uint32_t epoch_index, size_t target_bytes) {
   auto probe = encode_envelope_with_one_attestation(
      epoch_index, sysio::opp::types::ATTESTATION_TYPE_SYNDICATE_LIQ, std::string(target_bytes, 'x'));
   BOOST_REQUIRE_GT(probe.size(), target_bytes);
   const size_t overhead = probe.size() - target_bytes;
   auto padded = encode_envelope_with_one_attestation(
      epoch_index, sysio::opp::types::ATTESTATION_TYPE_SYNDICATE_LIQ,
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
   const std::vector<uint8_t>& eth_address,
   const std::string& commit_id = {})
{
   sysio::opp::attestations::NodeOwnerRegistration reg;
   reg.mutable_account()->set_name(account);
   reg.set_tier(tier);
   reg.set_actor_pub_key(eth_pubkey_bytes.data(), eth_pubkey_bytes.size());
   auto* actor = reg.mutable_actor();
   actor->set_address(eth_address.data(), eth_address.size());
   if (!commit_id.empty()) {
      reg.set_commit_id(commit_id);
      actor->set_kind(ChainKind::CHAIN_KIND_EVM);
      reg.mutable_token_contract()->set_kind(ChainKind::CHAIN_KIND_EVM);
      reg.mutable_token_contract()->set_address(std::string(20, 't'));
      reg.set_token_id(tier);
      reg.set_token_amount(1);
   }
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
      sysio_system::test_support::initialize_depot_identity(*this, chains_abi);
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

   /// Link `account` to the EM key behind `priv` through a user-created `createlink`.
   std::vector<char> create_eth_authex_link(name account, const fc::crypto::private_key& priv) {
      using namespace fc::crypto;
      using namespace sysio::opp::types;

      auto pub  = priv.get_public_key();
      const uint64_t nonce = control->head().block_time().time_since_epoch().count() / 1000;
      auto sig = sign_createlink(priv, account.to_string(), ChainKind::CHAIN_KIND_EVM, nonce, get_chain_id());

      BOOST_REQUIRE_EQUAL(success(), push(AUTHEX_ACCOUNT, authex_abi, account,
         "createlink"_n, mvo()
            ("chain_kind", ChainKind::CHAIN_KIND_EVM)
            ("account",    account.to_string())
            ("sig",        sig)
            ("pub_key",    pub)
            ("nonce",      nonce)));

      return em_pubkey_bytes(pub);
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
   /// Scan only minted ids, using the channel's own sequence as the exclusive bound.
   fc::variant find_queued_attestation(const char* type_name, uint32_t type_value) {
      const auto counter = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "attseq"_n, 0);
      if (counter.empty()) return fc::variant();
      const auto scan_until = msgch_abi.binary_to_variant(
         "att_seq_entry", counter, fixture_abi_yield_function())["next"].as_uint64();
      for (uint64_t id = 1; id < scan_until; ++id) {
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

/// One source-authorized order for mixed-envelope and upgrade-retry dispatch regressions.
class swap_order_dispatch_tester : public sysio_dispatch_tester {
public:
   static constexpr auto SWAP_ACCOUNT = "sysio.swap"_n;
   static constexpr auto KEEPER = "orders.keep"_n;
   static constexpr auto ORDER_TABLE = "swaporders"_n;
   static constexpr uint64_t ORDER_ID = 1;
   static constexpr uint64_t MIN_NATIVE = 10;
   static constexpr uint64_t ORDER_LIFETIME_SEC = 3600;
   abi_serializer order_abi;

   /// Propose one real ETH-to-Solana order funded by the fixture's linked source wallet.
   void setup_swap_order() {
      bootstrap_for_dispatch();
      setup_liq_for_dispatch();
      create_accounts({SWAP_ACCOUNT, KEEPER});
      produce_blocks();
      deploy(SWAP_ACCOUNT, contracts::swap_wasm(), contracts::swap_abi(), order_abi);
      BOOST_REQUIRE_EQUAL(success(), push(CHAINS_ACCOUNT, chains_abi, CHAINS_ACCOUNT, "regchain"_n,
         mvo()("kind", CHAIN_KIND_SVM)("code", "SOLANA")("external_chain_id", 1)
              ("name", "Solana")("description", std::string{})
              ("outpost", sysio_system::test_support::no_outpost_mvo())));
      BOOST_REQUIRE_EQUAL(success(), regtoken(TOKEN_KIND_LIQ, "LIQSOL", "SOLANA", CHAIN_KIND_SVM));
      const auto sol = symbol::from_string("9,LIQSOL");
      BOOST_REQUIRE_EQUAL(success(), push(LIQ_ACCOUNT, liq_abi, LIQ_ACCOUNT, "create"_n,
         mvo()("sym", sol)("chain_code", codename_mvo("SOLANA"))("token_code", codename_mvo("LIQSOL"))));
      BOOST_REQUIRE_EQUAL(success(), push(SWAP_ACCOUNT, order_abi, UWRIT_OP, "allowswap"_n,
         mvo()("holder", UWRIT_OP)("keeper", KEEPER)));
      const uint64_t deadline = control->pending_block_time().sec_since_epoch() + ORDER_LIFETIME_SEC;
      BOOST_REQUIRE_EQUAL(success(), push(SWAP_ACCOUNT, order_abi, KEEPER, "proposeord"_n,
         mvo()("holder", UWRIT_OP)("keeper", KEEPER)("id", ORDER_ID)("input", asset(LIQ_UNIT, LIQETH_SYM))
              ("min_return", asset(LIQ_UNIT, sol))("max_fee", LIQ_UNIT)
              ("destination", mvo()("linked_key", std::vector<char>(32, 'a'))
                 ("token_account", std::vector<char>(32, 'b'))("pool", std::vector<char>(32, 'c'))
                 ("terms_id", std::vector<char>(32)) ("min_native", MIN_NATIVE)("deadline", deadline))));
      start_dispatch_chain();
   }

   /// Read the order as raw bytes so a blocked dispatch must preserve every field.
   std::vector<char> raw_order() {
      return get_row_by_id(SWAP_ACCOUNT, UWRIT_OP, ORDER_TABLE, ORDER_ID);
   }

   /// Decode the real order row for accepted approval and revision assertions.
   fc::variant order() {
      const auto raw = raw_order();
      BOOST_REQUIRE(!raw.empty());
      return order_abi.binary_to_variant("order_record", raw, fixture_abi_yield_function());
   }

   /// Lower the proposed minimum, then authorize the order using its original committed terms.
   std::vector<typed_attestation> swap_messages() {
      const auto terms = order()["destination"]["terms_id"].as<std::vector<char>>();
      sysio::opp::attestations::SwapOrderUpdate update;
      update.set_order_id(ORDER_ID);
      update.set_terms_id(terms.data(), terms.size());
      update.mutable_approver()->set_kind(CHAIN_KIND_EVM);
      update.mutable_approver()->set_address(uwrit_op_eth_pubkey.data(), uwrit_op_eth_pubkey.size());
      update.set_revision(1);
      update.set_min_return_delta(LIQ_UNIT / 2);
      update.set_min_native_delta(0);
      sysio::opp::attestations::SwapOrderApproval approval;
      approval.set_order_id(ORDER_ID);
      approval.set_terms_id(terms.data(), terms.size());
      *approval.mutable_approver() = update.approver();
      approval.mutable_credit()->set_amount(LIQ_UNIT);
      approval.mutable_credit()->set_token_code(fc::slug_name{"LIQETH"}.value);
      return {{ATTESTATION_TYPE_SWAP_ORDER_UPDATE, update.SerializeAsString()},
              {ATTESTATION_TYPE_SWAP_ORDER_APPROVAL, approval.SerializeAsString()}};
   }
};

// ---- Tests ----

BOOST_AUTO_TEST_SUITE(sysio_dispatch_tests)

/// Holder edits cannot consume queued origin deltas; cancellation beats either counter.
BOOST_FIXTURE_TEST_CASE(holder_updates_accumulate_with_queued_origin_deltas, swap_order_dispatch_tester) try {
   setup_swap_order();
   const auto local_update = [&](name signer, uint64_t return_delta, uint64_t native_delta) {
      return push(SWAP_ACCOUNT, order_abi, signer, "updateorder"_n,
         mvo()("holder", UWRIT_OP)("id", ORDER_ID)
              ("min_return_delta", return_delta)("min_native_delta", native_delta));
   };
   BOOST_REQUIRE_EQUAL(error("missing authority of " + UWRIT_OP.to_string() + "/active"),
                       local_update(KEEPER, LIQ_UNIT / 10, 1));
   BOOST_REQUIRE_EQUAL(success(), local_update(UWRIT_OP, LIQ_UNIT / 10, 1));
   produce_block();
   BOOST_REQUIRE_EQUAL(success(), local_update(UWRIT_OP, LIQ_UNIT / 10, 1));
   BOOST_CHECK_EQUAL(order()["revision"].as_uint64(), 0u);
   BOOST_CHECK_EQUAL(order()["source_revision"].as_uint64(), 0u);

   auto messages = swap_messages();
   sysio::opp::attestations::SwapOrderUpdate update;
   BOOST_REQUIRE(update.ParseFromString(messages.front().second));
   update.set_revision(2);
   update.set_min_return_delta(LIQ_UNIT / 10);
   update.set_min_native_delta(1);
   messages.emplace_back(ATTESTATION_TYPE_SWAP_ORDER_UPDATE, update.SerializeAsString());
   messages.emplace_back(messages.back()); // A repeated delivery is not a second delta.
   const auto trace = deliver_trace(dispatch_chain,
      encode_envelope_with_mixed_attestations(current_epoch(), messages));
   BOOST_REQUIRE(trace && !trace->except);
   BOOST_CHECK_EQUAL(order()["status"].as_string(), "pending");
   BOOST_CHECK_EQUAL(order()["revision"].as_uint64(), 0u);
   BOOST_CHECK_EQUAL(order()["source_revision"].as_uint64(), 2u);
   BOOST_CHECK_EQUAL(order()["min_return"].as<asset>().get_amount(), LIQ_UNIT / 5);
   BOOST_CHECK_EQUAL(order()["destination"]["min_native"].as_uint64(), 7u);
   BOOST_REQUIRE_EQUAL(wasm_assert_msg("swap order: revision does not lower an applicable minimum"),
                       local_update(UWRIT_OP, 0, 0));
} FC_LOG_AND_RETHROW()

/// A matching cancellation is terminal even after a newer source revision was accepted.
BOOST_FIXTURE_TEST_CASE(delayed_origin_cancel_wins_over_newer_updates, swap_order_dispatch_tester) try {
   setup_swap_order();
   auto messages = swap_messages();
   sysio::opp::attestations::SwapOrderUpdate update;
   BOOST_REQUIRE(update.ParseFromString(messages.front().second));
   update.set_revision(2);
   messages.front().second = update.SerializeAsString();
   update.set_revision(1);
   update.set_cancelled(true);
   messages.emplace_back(ATTESTATION_TYPE_SWAP_ORDER_UPDATE, update.SerializeAsString());
   update.set_revision(3);
   update.set_cancelled(false);
   messages.emplace_back(ATTESTATION_TYPE_SWAP_ORDER_UPDATE, update.SerializeAsString());
   const auto cancellation_trace = deliver_trace(dispatch_chain,
      encode_envelope_with_mixed_attestations(current_epoch(), messages));
   BOOST_REQUIRE(cancellation_trace && !cancellation_trace->except);
   BOOST_CHECK_EQUAL(order()["status"].as_string(), "cancelled");
   BOOST_REQUIRE_EQUAL(wasm_assert_msg("swap order: terminal order"),
      push(SWAP_ACCOUNT, order_abi, UWRIT_OP, "updateorder"_n,
         mvo()("holder", UWRIT_OP)("id", ORDER_ID)("min_return_delta", 1)("min_native_delta", 1)));
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(origin_approval_activates_only_its_matching_order, sysio_dispatch_tester) try {
   constexpr auto swap = "sysio.swap"_n;
   constexpr auto holder = "orders.alice"_n;
   constexpr auto keeper = "orders.keep"_n;
   constexpr auto secondary = "orders.alt"_n;
   const auto sol = symbol::from_string("9,LIQSOL");
   bootstrap_for_dispatch();
   setup_liq_for_dispatch();
   create_accounts({swap, holder, keeper, secondary});
   produce_blocks();
   abi_serializer swap_abi;
   deploy(swap, contracts::swap_wasm(), contracts::swap_abi(), swap_abi);
   BOOST_REQUIRE_EQUAL(success(), push(CHAINS_ACCOUNT, chains_abi, CHAINS_ACCOUNT, "regchain"_n,
      mvo()("kind", ChainKind::CHAIN_KIND_SVM)("code", "SOLANA")("external_chain_id", 1)
           ("name", "Solana")("description", std::string{})
           ("outpost", sysio_system::test_support::no_outpost_mvo())));
   BOOST_REQUIRE_EQUAL(success(), regtoken(TokenKind::TOKEN_KIND_LIQ, "LIQSOL", "SOLANA", ChainKind::CHAIN_KIND_SVM));
   BOOST_REQUIRE_EQUAL(success(), push(LIQ_ACCOUNT, liq_abi, LIQ_ACCOUNT, "create"_n,
      mvo()("sym", sol)("chain_code", codename_mvo("SOLANA"))("token_code", codename_mvo("LIQSOL"))));

   const auto private_key = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em);
   const auto origin_key = create_eth_authex_link(holder, private_key);
   const auto public_key = private_key.get_public_key();
   const auto address = fc::crypto::ethereum::address_to_bytes(public_key);
   BOOST_REQUIRE_EQUAL(success(), push(AUTHEX_ACCOUNT, authex_abi, AUTHEX_ACCOUNT, "recordlink"_n,
      mvo()("account", secondary)("chain_kind", ChainKind::CHAIN_KIND_EVM)
           ("pub_key", public_key)("native_address", std::vector<char>(address.begin(), address.end()))));
   BOOST_REQUIRE_EQUAL(success(), push(swap, swap_abi, secondary, "allowswap"_n,
      mvo()("holder", secondary)("keeper", keeper)));
   const auto grant = [&] {
      return push(swap, swap_abi, holder, "allowswap"_n, mvo()("holder", holder)("keeper", keeper));
   };
   BOOST_REQUIRE_EQUAL(success(), grant());
   const auto propose = [&](uint64_t id, uint64_t deadline, name proposing_holder = "orders.alice"_n) {
      return push(swap, swap_abi, keeper, "proposeord"_n,
         mvo()("holder", proposing_holder)("keeper", keeper)("id", id)("input", asset(LIQ_UNIT, LIQETH_SYM))
              ("min_return", asset(LIQ_UNIT, sol))("max_fee", LIQ_UNIT)
              ("destination", mvo()("linked_key", std::vector<char>(32, 'a'))
                 ("token_account", std::vector<char>(32, 'b'))("pool", std::vector<char>(32, 'c'))
                 ("terms_id", std::vector<char>(32))("min_native", 10)("deadline", deadline)));
   };
   const auto order = [&](uint64_t id) {
      const auto bytes = get_row_by_id(swap, holder, "swaporders"_n, id);
      BOOST_REQUIRE(!bytes.empty());
      return swap_abi.binary_to_variant("order_record", bytes, fixture_abi_yield_function());
   };
   const auto terms = [&](uint64_t id) { return order(id)["destination"]["terms_id"].as<std::vector<char>>(); };
   const auto deadline = control->pending_block_time().sec_since_epoch() + 20;
   BOOST_REQUIRE_EQUAL(wasm_assert_msg("swap order: holder is not the source wallet funding account"),
                       propose(1, deadline + 600, secondary));
   BOOST_REQUIRE_EQUAL(success(), propose(1, deadline + 600));
   produce_block();
   BOOST_REQUIRE_EQUAL(success(), grant());
   BOOST_REQUIRE_EQUAL(success(), propose(2, deadline));
   BOOST_REQUIRE_EQUAL(success(), propose(3, deadline + 600));
   for (const uint64_t id : {7, 8, 9, 10}) {
      BOOST_REQUIRE_EQUAL(success(), propose(id, deadline + 600));
   }
   // Seed the outcome of the depot trade here. The syndication fixture executes the actual trade.
   auto& store = const_cast<kv_store&>(control->kv());
   const auto table = compute_table_id("swaporders"_n.to_uint64_t());
   for (const uint64_t id : {4, 5, 6, 11}) {
      BOOST_REQUIRE_EQUAL(success(), propose(id, deadline + 600));
      const auto key = make_kv_scoped_key(holder.to_uint64_t(), id);
      const auto stored = store.find_row(swap, table, key.to_string_view());
      BOOST_REQUIRE(stored.has_value());
      auto settled = mvo(order(id).get_object());
      settled("status", "executed")("output", asset(LIQ_UNIT, sol))
             ("conversion_amount", LIQ_UNIT)("conversion_queued", id != 11);
      const auto bytes = swap_abi.variant_to_binary("order_record", settled, fixture_abi_yield_function());
      store.update_row(*stored, stored->payer, {bytes.data(), bytes.size()});
   }
   produce_blocks(50);
   start_dispatch_chain();

   const auto token_code = fc::slug_name{"LIQETH"}.value;
   using namespace sysio::opp::attestations;
   using sysio::opp::types::ATTESTATION_TYPE_SWAP_ORDER_APPROVAL;
   using sysio::opp::types::ATTESTATION_TYPE_SWAP_ORDER_UPDATE;
   const auto approval = [](uint64_t id, const std::vector<char>& hash, const std::vector<char>& key,
                            int64_t credit, uint64_t token) {
      SwapOrderApproval message;
      message.set_order_id(id);
      message.set_terms_id(hash.data(), hash.size());
      message.mutable_approver()->set_kind(ChainKind::CHAIN_KIND_EVM);
      message.mutable_approver()->set_address(key.data(), key.size());
      message.mutable_credit()->set_amount(credit);
      message.mutable_credit()->set_token_code(token);
      return typed_attestation{ATTESTATION_TYPE_SWAP_ORDER_APPROVAL, message.SerializeAsString()};
   };
   const auto update = [&](uint64_t revision, uint64_t return_delta, uint64_t id = 3,
                           uint64_t native_delta = 0, bool cancelled = false) {
      SwapOrderUpdate message;
      message.set_order_id(id);
      const auto hash = terms(id);
      message.set_terms_id(hash.data(), hash.size());
      message.mutable_approver()->set_kind(ChainKind::CHAIN_KIND_EVM);
      message.mutable_approver()->set_address(origin_key.data(), origin_key.size());
      message.set_revision(revision);
      message.set_min_return_delta(return_delta);
      message.set_min_native_delta(native_delta);
      message.set_cancelled(cancelled);
      return typed_attestation{ATTESTATION_TYPE_SWAP_ORDER_UPDATE, message.SerializeAsString()};
   };
   const auto exact = approval(3, terms(3), origin_key, LIQ_UNIT, token_code);
   auto wrong_family_approval = exact;
   SwapOrderApproval wrong_approval;
   BOOST_REQUIRE(wrong_approval.ParseFromString(wrong_family_approval.second));
   wrong_approval.mutable_approver()->set_kind(CHAIN_KIND_SVM);
   wrong_family_approval.second = wrong_approval.SerializeAsString();
   auto wrong_family_update = update(1, LIQ_UNIT / 2);
   SwapOrderUpdate wrong_update;
   BOOST_REQUIRE(wrong_update.ParseFromString(wrong_family_update.second));
   wrong_update.mutable_approver()->set_kind(CHAIN_KIND_SVM);
   wrong_family_update.second = wrong_update.SerializeAsString();

   const auto unlinked_key = em_pubkey_bytes(fc::crypto::private_key::generate(
      fc::crypto::private_key::key_type::em).get_public_key());
   const auto trace = deliver_trace(dispatch_chain, encode_envelope_with_mixed_attestations(current_epoch(), {
      {ATTESTATION_TYPE_SWAP_ORDER_APPROVAL, std::string(1, '\x0a')},
      {ATTESTATION_TYPE_SWAP_ORDER_UPDATE, std::string(1, '\x0a')},
      wrong_family_approval,
      wrong_family_update,
      approval(1, terms(1), origin_key, LIQ_UNIT, token_code),
      approval(2, terms(2), origin_key, LIQ_UNIT, token_code),
      approval(3, terms(3), origin_key, LIQ_UNIT - 1, token_code),
      approval(3, terms(3), origin_key, LIQ_UNIT, fc::slug_name{"LIQTWO"}.value),
      approval(3, terms(3), unlinked_key, LIQ_UNIT, token_code),
      approval(3, terms(2), origin_key, LIQ_UNIT, token_code),
      update(2, LIQ_UNIT / 2),
      exact,
      update(1, LIQ_UNIT / 3),
      update(9, 0),
      update(10, LIQ_UNIT / 2),
      update(10, LIQ_UNIT, 4),
      update(11, LIQ_UNIT / 2, 4),
      update(1, 0, 5, 2),
      update(2, 0, 6, 0, true),
      update(1, 0, 11, 1), // An unsent initial conversion remains revision zero after an origin edit.
      approval(7, terms(7), origin_key, LIQ_UNIT, token_code),
      approval(8, terms(8), origin_key, LIQ_UNIT, token_code),
      approval(9, terms(9), origin_key, LIQ_UNIT, token_code),
      approval(10, terms(10), origin_key, LIQ_UNIT, token_code),
      // Either committed order of the same two reductions reaches the same floors.
      update(1, LIQ_UNIT / 10, 7, 1),
      update(2, LIQ_UNIT / 5, 7, 2),
      update(1, LIQ_UNIT / 5, 8, 2),
      update(2, LIQ_UNIT / 10, 8, 1),
      // Equal positive reductions are independent additions, not duplicate values.
      update(1, LIQ_UNIT / 10, 9),
      update(2, LIQ_UNIT / 10, 9),
      update(2, LIQ_UNIT / 10, 9),
      update(1, 0, 10, 1),
      update(2, 0, 10, 1),
      update(3, 0, 10, 8),
      exact,
   }));
   BOOST_REQUIRE(trace && !trace->except);
   std::string console;
   for (const auto& at : trace->action_traces) console += at.console;
   for (const auto reason : {"invalid swap payload", "wrong source key family",
                              "keeper grant revoked", "order expired", "credit below order input",
                              "wrong source chain or token", "unlinked source key", "no matching order",
                              "stale revision", "no matching proposed order", "revision does not lower an applicable minimum"}) {
      BOOST_CHECK_MESSAGE(console.find(reason) != std::string::npos, reason << " missing from " << console);
   }
   BOOST_CHECK_EQUAL(order(1)["status"].as_string(), "proposed");
   BOOST_CHECK_EQUAL(order(2)["status"].as_string(), "proposed");
   BOOST_CHECK_EQUAL(order(3)["status"].as_string(), "pending");
   BOOST_CHECK_EQUAL(order(3)["revision"].as_uint64(), 0u);
   BOOST_CHECK_EQUAL(order(3)["source_revision"].as_uint64(), 10u);
   BOOST_CHECK_EQUAL(order(3)["min_return"].as<asset>().get_amount(), 1);
   BOOST_CHECK_EQUAL(order(4)["revision"].as_uint64(), 0u);
   BOOST_CHECK(order(4)["conversion_queued"].as_bool());
   BOOST_CHECK_EQUAL(order(5)["revision"].as_uint64(), 1u);
   BOOST_CHECK_EQUAL(order(5)["destination"]["min_native"].as_uint64(), 8u);
   BOOST_CHECK(!order(5)["conversion_queued"].as_bool());
   BOOST_CHECK_EQUAL(order(6)["revision"].as_uint64(), 1u);
   BOOST_CHECK(order(6)["conversion_cancelled"].as_bool());
   BOOST_CHECK(!order(6)["conversion_queued"].as_bool());
   for (const uint64_t id : {7, 8}) {
      BOOST_CHECK_EQUAL(order(id)["revision"].as_uint64(), 0u);
      BOOST_CHECK_EQUAL(order(id)["min_return"].as<asset>().get_amount(), LIQ_UNIT * 7 / 10);
      BOOST_CHECK_EQUAL(order(id)["destination"]["min_native"].as_uint64(), 7u);
   }
   BOOST_CHECK_EQUAL(order(9)["revision"].as_uint64(), 0u);
   BOOST_CHECK_EQUAL(order(9)["min_return"].as<asset>().get_amount(), LIQ_UNIT * 8 / 10);
   BOOST_CHECK_EQUAL(order(10)["revision"].as_uint64(), 0u);
   BOOST_CHECK_EQUAL(order(10)["min_return"].as<asset>().get_amount(), LIQ_UNIT);
   BOOST_CHECK_EQUAL(order(10)["destination"]["min_native"].as_uint64(), 1u);
   const auto emit = [&](uint64_t id) {
      return push(swap, swap_abi, secondary, "emitconv"_n, mvo()("holder", holder)("id", id));
   };
   BOOST_CHECK_EQUAL(wasm_assert_msg("swap order: revision already queued"), emit(4));
   BOOST_REQUIRE_EQUAL(success(), emit(5));
   constexpr auto conversion_type = sysio::opp::types::ATTESTATION_TYPE_AUTO_CONVERT_LIQ;
   const auto outbound = find_queued_attestation("ATTESTATION_TYPE_AUTO_CONVERT_LIQ", conversion_type);
   BOOST_REQUIRE(!outbound.is_null());
   const auto payload = outbound["data"].as<std::vector<char>>();
   AutoConvertLIQ converted;
   BOOST_REQUIRE(converted.ParseFromArray(payload.data(), static_cast<int>(payload.size())));
   BOOST_CHECK_EQUAL(converted.revision(), 1u);
   BOOST_CHECK_EQUAL(converted.min_native(), 8u);
   BOOST_CHECK(!converted.cancelled());
   produce_block();
   BOOST_CHECK_EQUAL(wasm_assert_msg("swap order: revision already queued"), emit(5));
   // A direct holder edit of an executed order changes only its remaining native minimum.
   const auto return_minimum = order(5)["min_return"].as<asset>();
   const auto source_revision = order(5)["source_revision"].as_uint64();
   BOOST_REQUIRE_EQUAL(success(), push(swap, swap_abi, holder, "updateorder"_n,
      mvo()("holder", holder)("id", 5)("min_return_delta", LIQ_UNIT)("min_native_delta", 1)));
   BOOST_CHECK_EQUAL(order(5)["min_return"].as<asset>(), return_minimum);
   BOOST_CHECK_EQUAL(order(5)["destination"]["min_native"].as_uint64(), 7u);
   BOOST_CHECK_EQUAL(order(5)["source_revision"].as_uint64(), source_revision);
   BOOST_CHECK_EQUAL(order(5)["revision"].as_uint64(), 2u);
   BOOST_REQUIRE_EQUAL(success(), emit(5));

   // Revised snapshots must leave the same 10% headroom as origin updates.
   constexpr uint32_t outbound_capacity = 512;
   constexpr uint32_t update_headroom_percent = 10;
   constexpr uint32_t update_limit = outbound_capacity * (100 - update_headroom_percent) / 100;
   const auto destination_chain = fc::slug_name{"SOLANA"}.value;
   const auto queued = [&] {
      const auto bytes = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outqueue"_n, destination_chain);
      return msgch_abi.binary_to_variant("outbound_queue_entry", bytes,
         fixture_abi_yield_function())["queued"].as_uint64();
   };
   const auto queue_return = [&](uint64_t request_id) {
      DesyndicateLIQ request;
      request.set_request_id(request_id);
      const auto payload = request.SerializeAsString();
      return push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "queueout"_n,
         mvo()("chain_code", destination_chain)("attest_type", ATTESTATION_TYPE_DESYNDICATE_LIQ)
              ("data", std::vector<char>(payload.begin(), payload.end())));
   };
   for (uint32_t i = queued(); i < update_limit; ++i) {
      BOOST_REQUIRE_EQUAL(success(), queue_return(i));
      if (i % 20 == 0) produce_block();
   }
   BOOST_REQUIRE_EQUAL(update_limit, queued());
   BOOST_REQUIRE_EQUAL(success(), push(swap, swap_abi, holder, "updateorder"_n,
      mvo()("holder", holder)("id", 5)("min_return_delta", 0)("min_native_delta", 1)));
   BOOST_CHECK_EQUAL(wasm_assert_msg("sysio.msgch::queueout: conversion updates must leave outbound headroom"),
                     emit(5));
   BOOST_CHECK_EQUAL(order(5)["destination"]["min_native"].as_uint64(), 6u);
   BOOST_CHECK(!order(5)["conversion_queued"].as_bool());
   BOOST_CHECK_EQUAL(update_limit, queued());
   BOOST_CHECK_EQUAL(order(11)["revision"].as_uint64(), 0u);
   BOOST_CHECK_EQUAL(order(11)["source_revision"].as_uint64(), 1u);
   BOOST_CHECK_EQUAL(order(11)["destination"]["min_native"].as_uint64(), 9u);
   BOOST_REQUIRE_EQUAL(success(), emit(11)); // Amended initial requests retain normal admission.
   BOOST_REQUIRE_EQUAL(success(), queue_return(update_limit)); // Ordinary returns retain headroom.

   // The holder can cancel the remaining conversion of an origin-authorized order.
   BOOST_REQUIRE_EQUAL(success(), push(swap, swap_abi, holder, "cancelorder"_n,
      mvo()("holder", holder)("id", 5)));
   BOOST_CHECK(order(5)["conversion_cancelled"].as_bool());
   BOOST_CHECK_EQUAL(order(5)["revision"].as_uint64(), 3u);
   BOOST_REQUIRE_EQUAL(success(), emit(5)); // Cancellation also retains normal admission.
   BOOST_REQUIRE_EQUAL(success(), emit(6));
   BOOST_CHECK(order(6)["conversion_queued"].as_bool());
   BOOST_CHECK_EQUAL(liq_balance(holder), 0); // Approval authorizes the order and never mints.
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(dispatch_blocks_out_of_scope_types, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();

   const auto eth_code = fc::slug_name{"ETH"}.value;
   start_dispatch_chain();
   auto envelope = encode_envelope_with_one_attestation(
      current_epoch(),
      sysio::opp::types::ATTESTATION_TYPE_OPERATORS,
      std::string{});

   const auto attseq_before = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "attseq"_n, 0);
   BOOST_REQUIRE_EQUAL(success(), deliver(/*chain_code=*/eth_code, envelope));

   auto op = get_operator(UWRIT_OP);
   BOOST_REQUIRE(!op.is_null());
   const auto& balances = op["balances"].get_array();
   BOOST_REQUIRE_EQUAL(0u, balances.size());
   BOOST_REQUIRE(!get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "inpending"_n, eth_code).empty());
   BOOST_REQUIRE(get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outpcons"_n, eth_code).empty());
   // The blocked envelope must leave the attestation ID allocator unchanged.
   BOOST_REQUIRE(attseq_before == get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "attseq"_n, 0));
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
      sysio::opp::types::ATTESTATION_TYPE_SYNDICATE_LIQ,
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

BOOST_FIXTURE_TEST_CASE(tracked_node_commits_share_depositor_but_keep_one_outcome_per_commit, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch("ETHEREUM");
   const auto eth_code = fc::slug_name{"ETHEREUM"}.value;
   const auto eth_pub = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em).get_public_key();
   const auto eth_address = fc::crypto::ethereum::address_to_bytes(eth_pub);
   const auto eth_bytes = em_uncompressed_pubkey_bytes(eth_pub);
   constexpr name first = "trackedone"_n;
   constexpr name second = "trackedtwo"_n;
   constexpr name rejected = "trackedbad"_n;
   create_accounts({rejected});
   const auto encode = [&](name owner, uint32_t tier, name authority, char commit) {
      return encode_node_owner_registration(owner.to_string(), tier, sysio::opp::types::WIRE_KEY_TYPE_K1,
         k1_pubkey_bytes(get_public_key(authority, "active")), eth_bytes, eth_address, std::string(32, commit));
   };
   start_dispatch_chain();
   const auto first_commit = encode(first, 2, first, 'a');
   const auto trace = deliver_trace(eth_code, encode_envelope_with_attestations(
      current_epoch(), sysio::opp::types::ATTESTATION_TYPE_NODE_OWNER_REG_V2,
      {first_commit, encode(second, 3, first, 'b'), first_commit, encode(rejected, 3, first, 'c')}));
   BOOST_REQUIRE(trace && !trace->except);
   const auto epoch_state_data = get_row_by_id(EPOCH_ACCOUNT, EPOCH_ACCOUNT, "epochstate"_n, eth_code);
   const auto epoch_state = epoch_abi.binary_to_variant("epoch_state", epoch_state_data, fixture_abi_yield_function());
   BOOST_CHECK(epoch_state["traffic_since"].as<fc::time_point>().time_since_epoch().count() > 0);
   BOOST_REQUIRE_EQUAL(get_nodeowner(first)["tier"].as<uint32_t>(), 2u);
   BOOST_REQUIRE_EQUAL(get_nodeowner(second)["tier"].as<uint32_t>(), 3u);
   const auto& authorization = control->get_authorization_manager();
   const auto first_auth = authorization.get_permission({first, config::active_name}).auth.to_authority();
   const auto second_auth = authorization.get_permission({second, config::active_name}).auth.to_authority();
   BOOST_CHECK(first_auth == second_auth);
   BOOST_CHECK(get_nodeowner(rejected).is_null());
   BOOST_CHECK_EQUAL(get_nodeownerreg(rejected)["reason"].as_string(),
                     sysio::opp::attestations::NodeOwnerRejectReason_Name(
                        sysio::opp::attestations::NODE_OWNER_REJECT_REASON_ACCOUNT_EXISTS));
   for (uint64_t id : {1u, 2u, 3u}) {
      BOOST_CHECK(!get_row_by_id(ROA_ACCOUNT, ROA_ACCOUNT, "noderesults"_n, id).empty());
   }
   BOOST_CHECK(get_row_by_id(ROA_ACCOUNT, ROA_ACCOUNT, "noderesults"_n, 4).empty());
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(node_owner_result_envelopes_resume_at_the_first_unshipped_commit, sysio_dispatch_tester) { try {
   using sysio::opp::attestations::NodeOwnerResult;
   using sysio::opp::attestations::NODE_OWNER_REJECT_REASON_INVALID_COMMIT;
   using sysio::opp::attestations::NODE_OWNER_REJECT_REASON_NONE;
   constexpr name owner = "trackedone"_n;
   constexpr uint32_t reply_cap = 8;
   bootstrap_for_dispatch("ETHEREUM");
   start_dispatch_chain();

   const auto wire_key = k1_pubkey_bytes(get_public_key(owner, "active"));
   const auto depositor = fc::crypto::private_key::generate(fc::crypto::private_key::key_type::em).get_public_key();
   const auto eth_key = em_uncompressed_pubkey_bytes(depositor);
   const auto address = fc::crypto::ethereum::address_to_bytes(depositor);
   std::vector<std::string> registrations;
   for (uint32_t index = 0; index <= reply_cap; ++index) {
      // The first commitment is accepted. An invalid tier on the others will
      // route to rejectnode and give each escrowed NFT a terminal outcome.
      registrations.push_back(encode_node_owner_registration(owner.to_string(), index == 0 ? 2 : 4,
         sysio::opp::types::WIRE_KEY_TYPE_K1, wire_key, eth_key, address,
         std::string(32, static_cast<char>('a' + index))));
   }
   const auto delivery = deliver_trace(dispatch_chain, encode_envelope_with_attestations(
      current_epoch(), sysio::opp::types::ATTESTATION_TYPE_NODE_OWNER_REG_V2, registrations));
   BOOST_REQUIRE(delivery && !delivery->except);
   BOOST_CHECK(std::any_of(delivery->action_traces.begin(), delivery->action_traces.end(), [](const auto& action) {
      return action.receiver == EPOCH_ACCOUNT && action.act.account == EPOCH_ACCOUNT
         && action.act.name == "notetraffic"_n;
   }));

   const auto epoch_state = [&] {
      const auto data = get_row_by_id(EPOCH_ACCOUNT, EPOCH_ACCOUNT, "epochstate"_n, dispatch_chain);
      return epoch_abi.binary_to_variant("epoch_state", data, fixture_abi_yield_function());
   };
   const auto advance_to_due = [&] {
      const auto due = epoch_state()["due_at"].as<fc::time_point>();
      BOOST_REQUIRE(due > fc::time_point());
      produce_blocks();
      if (due > control->pending_block_time()) {
         const auto interval = fc::milliseconds(config::block_interval_ms);
         produce_block(due - interval - control->head().block_time());
      }
      BOOST_REQUIRE_EQUAL(success(), push(EPOCH_ACCOUNT, epoch_abi, MSGCH_ACCOUNT, "advance"_n,
         mvo()("chain_code", "ETHEREUM")));
      produce_blocks();
   };
   const auto read_replies = [&] {
      std::vector<NodeOwnerResult> replies;
      const auto rows = sysio_system::test_support::table_rows(
         *this, MSGCH_ACCOUNT, "outenvelopes"_n, msgch_abi, "outbound_envelope");
      BOOST_REQUIRE(!rows.empty());
      const auto raw = rows.back()["raw_envelope"].as<std::vector<char>>();
      sysio::opp::Envelope envelope;
      BOOST_REQUIRE(envelope.ParseFromArray(raw.data(), static_cast<int>(raw.size())));
      for (const auto& message : envelope.messages()) {
         for (const auto& entry : message.payload().attestations()) {
            if (entry.type() != sysio::opp::types::ATTESTATION_TYPE_NODE_OWNER_RESULT) continue;
            BOOST_REQUIRE(replies.emplace_back().ParseFromString(entry.data()));
         }
      }
      return replies;
   };
   const auto check_cursor = [&](uint64_t expected) {
      const auto data = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "nodereplycur"_n, 0);
      BOOST_REQUIRE(!data.empty());
      const auto row = msgch_abi.binary_to_variant("node_reply_cursor", data, fixture_abi_yield_function());
      BOOST_CHECK_EQUAL(row["next"].as_uint64(), expected);
   };

   advance_to_due();
   BOOST_REQUIRE_EQUAL(current_epoch(), 2u);
   const auto first = read_replies();
   BOOST_REQUIRE_EQUAL(first.size(), reply_cap);
   for (uint32_t index = 0; index < first.size(); ++index) {
      BOOST_CHECK_EQUAL(first[index].commit_id(), std::string(32, static_cast<char>('a' + index)));
      BOOST_CHECK_EQUAL(first[index].accepted(), index == 0);
      BOOST_CHECK_EQUAL(first[index].reason(), index == 0
         ? NODE_OWNER_REJECT_REASON_NONE : NODE_OWNER_REJECT_REASON_INVALID_COMMIT);
   }
   check_cursor(reply_cap + 1);

   // No general traffic was queued. The unsent result must wake the new epoch.
   advance_to_due();
   BOOST_REQUIRE_EQUAL(current_epoch(), 3u);
   const auto rest = read_replies();
   BOOST_REQUIRE_EQUAL(rest.size(), 1u);
   BOOST_CHECK_EQUAL(rest.front().commit_id(), std::string(32, static_cast<char>('a' + reply_cap)));
   BOOST_CHECK_EQUAL(rest.front().reason(), NODE_OWNER_REJECT_REASON_INVALID_COMMIT);
   check_cursor(reply_cap + 2);
   BOOST_CHECK(epoch_state()["due_at"].as<fc::time_point>() == fc::time_point());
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
   BOOST_CHECK_EQUAL(rejected["reason"].as_string(),
                     sysio::opp::attestations::NodeOwnerRejectReason_Name(
                        sysio::opp::attestations::NODE_OWNER_REJECT_REASON_ACCOUNT_EXISTS));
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
// (OPERATORS, BATCH_OPERATOR_GROUPS) block dispatch even when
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
   BOOST_REQUIRE(!get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "inpending"_n, eth_code).empty());
   BOOST_CHECK(get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outpcons"_n, eth_code).empty());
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
   BOOST_CHECK_EQUAL(rejected["reason"].as_string(),
                     sysio::opp::attestations::NodeOwnerRejectReason_Name(
                        sysio::opp::attestations::NODE_OWNER_REJECT_REASON_TIER_CAP_REACHED));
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
   BOOST_CHECK_EQUAL(get_nodeownerreg(second)["reason"].as_string(),
                     sysio::opp::attestations::NodeOwnerRejectReason_Name(
                        sysio::opp::attestations::NODE_OWNER_REJECT_REASON_TIER_CAP_REACHED));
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
      BOOST_CHECK_EQUAL(audit["reason"].as_string(),
                     sysio::opp::attestations::NodeOwnerRejectReason_Name(
                        sysio::opp::attestations::NODE_OWNER_REJECT_REASON_NAME_INVALID));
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
   auto envelope = encode_envelope_with_one_attestation(
      epoch0,
      sysio::opp::types::ATTESTATION_TYPE_SYNDICATE_LIQ,
      std::string(1, '\x0a'));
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
      return encode_envelope_with_one_attestation(epoch, sysio::opp::types::ATTESTATION_TYPE_SYNDICATE_LIQ,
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
   BOOST_REQUIRE_EQUAL(wasm_assert_msg("sysio.chains: depot identity requires the bootstrap window"),
      push(CHAINS_ACCOUNT, chains_abi, CHAINS_ACCOUNT, "setdepotid"_n, mvo()("chain_id", get_chain_id())));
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

   const auto valid = encode_envelope_with_one_attestation(
      epoch0,
      sysio::opp::types::ATTESTATION_TYPE_SYNDICATE_LIQ,
      std::string(1, '\x0a'));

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
// payload is refused by its supported handler. After the last attestation sysio.msgch closes
// the envelope with one `closeenv`.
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

// Retired payloads block the whole envelope, preserving current LIQ obligations for an upgrade.
BOOST_FIXTURE_TEST_CASE(retired_attestations_block_liq_without_consuming_it,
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
   BOOST_REQUIRE(synd_items().empty());
   BOOST_CHECK_EQUAL(0, liq_supply());
   BOOST_CHECK_EQUAL(0, liq_balance(SYND_ACCOUNT));
   BOOST_REQUIRE(!get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "inpending"_n, eth).empty());
   BOOST_REQUIRE(get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outpcons"_n, eth).empty());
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
         ("sig", sign_createlink(linked_sol_priv, UWRIT_OP.to_string(), SVM, link_nonce, get_chain_id()))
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

// An envelope of supported syndication messages refused by their payload-specific rules
// sends sysio.synd nothing, not even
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
   // A supported handler refuses malformed data; these envelopes only have to reach consensus.
   const std::vector<typed_attestation> filler{{ATTESTATION_TYPE_SYNDICATE_LIQ, std::string(1, '\x0a')}};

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
/// A handler-capable upgrade resumes a pending LIQ snapshot atomically and cannot mint it twice.
BOOST_FIXTURE_TEST_CASE(pending_liq_snapshot_dispatches_value_once, sysio_dispatch_tester) { try {
   bootstrap_for_dispatch();
   setup_liq_for_dispatch();
   start_dispatch_chain();
   const uint32_t epoch = current_epoch();
   const auto eth = fc::slug_name{"ETH"}.value;
   const auto liqeth = fc::slug_name{"LIQETH"}.value;
   const auto raw = encode_envelope_with_one_attestation(epoch, ATTESTATION_TYPE_SYNDICATE_LIQ,
      encode_syndicate_liq(eth, CHAIN_KIND_EVM, uwrit_op_eth_pubkey, liqeth, LIQ_UNIT, 1));
   const auto checksum = fc::sha256::hash(raw.data(), raw.size());
   // Model the durable pending state at the moment an upgrade supplies the missing handler.
   const auto pending = mvo()("chain_code", eth)("epoch_index", epoch)
      ("winning_checksum", checksum)("raw_data", raw);
   sysio_system::test_support::write_kv_row(*this, MSGCH_ACCOUNT, "inpending"_n, eth,
      msgch_abi.variant_to_binary("pending_inbound_entry", pending, fixture_abi_yield_function()));
   BOOST_REQUIRE_EQUAL(success(), chkcons());
   produce_blocks();
   BOOST_REQUIRE(get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "inpending"_n, eth).empty());
   BOOST_REQUIRE_EQUAL(1u, synd_items().size());
   BOOST_REQUIRE_EQUAL(LIQ_UNIT, liq_supply());
   BOOST_REQUIRE_EQUAL("WAITING", synd_envelope("ETH", "LIQETH", epoch)["state"].as_string());
   const auto accepted = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outpcons"_n, eth);
   BOOST_REQUIRE(!accepted.empty());
   BOOST_REQUIRE_EQUAL(success(), push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "evalcons"_n,
      mvo()("chain_code", eth)("epoch_index", epoch)));
   produce_blocks();
   BOOST_REQUIRE_EQUAL(1u, synd_items().size());
   BOOST_REQUIRE_EQUAL(LIQ_UNIT, liq_supply());
   BOOST_CHECK(accepted == get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outpcons"_n, eth));
} FC_LOG_AND_RETHROW() }

/// An outbound-only conversion entry prevents both new inbound handlers from partially applying.
BOOST_AUTO_TEST_CASE(unsupported_conversion_blocks_swap_approval_and_update) { try {
   for (const bool approval_first : {false, true}) {
      BOOST_TEST_CONTEXT("approval first " << approval_first) {
         swap_order_dispatch_tester t;
         t.setup_swap_order();
         auto messages = t.swap_messages();
         if (approval_first) std::reverse(messages.begin(), messages.end());
         messages.insert(messages.begin() + 1, {ATTESTATION_TYPE_AUTO_CONVERT_LIQ, {}});
         const auto raw = encode_envelope_with_mixed_attestations(t.current_epoch(), messages);
         const auto order_before = t.raw_order();
         const auto attseq_before = t.get_row_by_id(t.MSGCH_ACCOUNT, t.MSGCH_ACCOUNT, "attseq"_n, 0);
         const auto delivery = t.deliver_trace(t.dispatch_chain, raw);
         BOOST_REQUIRE(delivery && !delivery->except);
         t.produce_blocks();
         const auto pending = t.get_row_by_id(t.MSGCH_ACCOUNT, t.MSGCH_ACCOUNT, "inpending"_n, t.dispatch_chain);
         BOOST_REQUIRE(!pending.empty());
         for (unsigned retry = 0; retry < 2; ++retry) {
            BOOST_REQUIRE_EQUAL(t.success(), t.chkcons());
            t.produce_blocks();
            BOOST_CHECK(order_before == t.raw_order());
            BOOST_CHECK(pending == t.get_row_by_id(t.MSGCH_ACCOUNT, t.MSGCH_ACCOUNT, "inpending"_n, t.dispatch_chain));
            BOOST_CHECK(attseq_before == t.get_row_by_id(t.MSGCH_ACCOUNT, t.MSGCH_ACCOUNT, "attseq"_n, 0));
            BOOST_REQUIRE(t.get_row_by_id(t.MSGCH_ACCOUNT, t.MSGCH_ACCOUNT, "outpcons"_n, t.dispatch_chain).empty());
            BOOST_REQUIRE_EQUAL(0, t.liq_supply());
         }
      }
   }
} FC_LOG_AND_RETHROW() }

/// Even privileged account authorization cannot replace the conversion producer's inline sender.
BOOST_FIXTURE_TEST_CASE(auto_conversion_queue_requires_swap_inline_sender, swap_order_dispatch_tester) { try {
   setup_swap_order();
   for (const name caller : {MSGCH_ACCOUNT, SWAP_ACCOUNT}) {
      BOOST_REQUIRE_EQUAL(wasm_assert_msg("swap order: invalid inline sender"),
         push(MSGCH_ACCOUNT, msgch_abi, caller, "queueout"_n,
            mvo()("chain_code", dispatch_chain)
                 ("attest_type", magic_enum::enum_integer(ATTESTATION_TYPE_AUTO_CONVERT_LIQ))
                 ("data", std::vector<char>{})));
      produce_blocks();
   }
} FC_LOG_AND_RETHROW() }

/// A handler-capable upgrade must dispatch the new swap types once from the pinned bytes.
BOOST_FIXTURE_TEST_CASE(pending_swap_snapshot_dispatches_approval_and_update_once, swap_order_dispatch_tester) { try {
   setup_swap_order();
   const uint32_t epoch = current_epoch();
   const auto raw = encode_envelope_with_mixed_attestations(epoch, swap_messages());
   const auto pending = mvo()("chain_code", dispatch_chain)("epoch_index", epoch)
      ("winning_checksum", fc::sha256::hash(raw.data(), raw.size()))("raw_data", raw);
   sysio_system::test_support::write_kv_row(*this, MSGCH_ACCOUNT, "inpending"_n, dispatch_chain,
      msgch_abi.variant_to_binary("pending_inbound_entry", pending, fixture_abi_yield_function()));
   const auto retry = push_trace(MSGCH_ACCOUNT, msgch_abi, BATCHOP, "chkcons"_n,
      mvo()("chain_code", dispatch_chain));
   BOOST_REQUIRE(retry && !retry->except);
   BOOST_CHECK(synd_actions(retry).empty());
   produce_blocks();
   const auto accepted = order();
   BOOST_REQUIRE_EQUAL("pending", accepted["status"].as_string());
   BOOST_REQUIRE_EQUAL(0u, accepted["revision"].as_uint64());
   BOOST_REQUIRE_EQUAL(1u, accepted["source_revision"].as_uint64());
   BOOST_REQUIRE_EQUAL(LIQ_UNIT / 2, accepted["min_return"].as<asset>().get_amount());
   BOOST_REQUIRE_EQUAL(0, liq_supply());
   BOOST_REQUIRE(get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "inpending"_n, dispatch_chain).empty());
   const auto order_after = raw_order();
   const auto attseq_after = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "attseq"_n, 0);
   BOOST_REQUIRE_EQUAL(success(), push(MSGCH_ACCOUNT, msgch_abi, MSGCH_ACCOUNT, "evalcons"_n,
      mvo()("chain_code", dispatch_chain)("epoch_index", epoch)));
   produce_blocks();
   BOOST_CHECK(order_after == raw_order());
   BOOST_CHECK(attseq_after == get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "attseq"_n, 0));
} FC_LOG_AND_RETHROW() }

/// Every schema type without a depot handler, plus raw future and retired types, blocks all
/// value-bearing effects. Indices span messages, and repeated permissionless retries retain bytes.
BOOST_AUTO_TEST_CASE(unsupported_types_preserve_the_whole_envelope) { try {
   constexpr int32_t future_type = 65000;
   constexpr int32_t retired_type = 60950;
   constexpr std::array<int32_t, 9> unsupported_types{
      magic_enum::enum_integer(ATTESTATION_TYPE_UNSPECIFIED),
      magic_enum::enum_integer(ATTESTATION_TYPE_OPERATOR_ACTION),
      magic_enum::enum_integer(ATTESTATION_TYPE_OPERATORS),
      magic_enum::enum_integer(ATTESTATION_TYPE_BATCH_OPERATOR_GROUPS),
      magic_enum::enum_integer(ATTESTATION_TYPE_DESYNDICATE_LIQ),
      magic_enum::enum_integer(ATTESTATION_TYPE_NODE_OWNER_RESULT),
      magic_enum::enum_integer(ATTESTATION_TYPE_AUTO_CONVERT_LIQ), future_type, retired_type};
   for (const int32_t raw_type : unsupported_types) {
      BOOST_TEST_CONTEXT("raw type " << raw_type) {
         sysio_dispatch_tester t;
         t.bootstrap_for_dispatch();
         t.setup_liq_for_dispatch();
         t.start_dispatch_chain();
         const auto eth = fc::slug_name{"ETH"}.value;
         const auto liqeth = fc::slug_name{"LIQETH"}.value;
         const uint32_t epoch = t.current_epoch();
         const auto intake = encode_syndicate_liq(eth, CHAIN_KIND_EVM, t.uwrit_op_eth_pubkey, liqeth, t.LIQ_UNIT, 1);
         const auto bytes = encode_envelope_with_mixed_attestations(epoch,
            {{ATTESTATION_TYPE_SYNDICATE_LIQ, intake}}, {}, {}, {raw_type});
         sysio::opp::Envelope env;
         BOOST_REQUIRE(env.ParseFromArray(bytes.data(), static_cast<int>(bytes.size())));
         // Message zero carries supported value. Message one starts with the unsupported entry.
         const auto unsupported = env.messages(0).payload().attestations(0);
         env.mutable_messages(0)->mutable_payload()->mutable_attestations()->DeleteSubrange(0, 1);
         oracle::finalize_header(*env.mutable_messages(0), {}, ENVELOPE_TIMESTAMP_MS);
         const auto previous = env.messages(0).header().message_id();
         auto* second = env.add_messages();
         second->mutable_payload()->set_version(MESSAGE_PAYLOAD_VERSION);
         *second->mutable_payload()->add_attestations() = unsupported;
         auto* suffix = second->mutable_payload()->add_attestations();
         suffix->set_type(ATTESTATION_TYPE_SYNDICATE_LIQ);
         suffix->set_data(encode_syndicate_liq(eth, CHAIN_KIND_EVM, t.uwrit_op_eth_pubkey, liqeth, t.LIQ_UNIT, 2));
         suffix->set_data_size(static_cast<uint32_t>(suffix->data().size()));
         oracle::finalize_header(*second, previous, ENVELOPE_TIMESTAMP_MS);
         const auto raw = serialize_envelope(env);
         const auto outbound_before = t.get_row_by_id(t.MSGCH_ACCOUNT, t.MSGCH_ACCOUNT, "outenvelopes"_n, eth);
         const auto attseq_before = t.get_row_by_id(t.MSGCH_ACCOUNT, t.MSGCH_ACCOUNT, "attseq"_n, 0);
         const auto delivery = t.deliver_trace(eth, raw);
         BOOST_REQUIRE(delivery && !delivery->except);
         BOOST_CHECK_NE(std::string::npos, t.all_console(delivery).find("index=1 decoded_type="));
         t.produce_blocks();
         const auto pending_before = t.get_row_by_id(t.MSGCH_ACCOUNT, t.MSGCH_ACCOUNT, "inpending"_n, eth);
         BOOST_REQUIRE(!pending_before.empty());
         const auto pinned = t.msgch_abi.binary_to_variant("pending_inbound_entry", pending_before,
                                                          t.fixture_abi_yield_function());
         BOOST_REQUIRE(pinned["raw_data"].as<std::vector<char>>() == raw);
         BOOST_REQUIRE_EQUAL(fc::sha256::hash(raw.data(), raw.size()).str(), pinned["winning_checksum"].as_string());
         for (unsigned retry = 0; retry < 2; ++retry) {
            BOOST_REQUIRE_EQUAL(t.success(), t.chkcons());
            t.produce_blocks();
            BOOST_CHECK(pending_before == t.get_row_by_id(t.MSGCH_ACCOUNT, t.MSGCH_ACCOUNT, "inpending"_n, eth));
            BOOST_REQUIRE_EQUAL(epoch, t.current_epoch());
            BOOST_REQUIRE(t.get_row_by_id(t.MSGCH_ACCOUNT, t.MSGCH_ACCOUNT, "outpcons"_n, eth).empty());
            BOOST_REQUIRE(attseq_before == t.get_row_by_id(t.MSGCH_ACCOUNT, t.MSGCH_ACCOUNT, "attseq"_n, 0));
            BOOST_REQUIRE(t.synd_items().empty());
            BOOST_REQUIRE_EQUAL(0, t.liq_supply());
            BOOST_REQUIRE(t.get_envelope(1)["raw_data"].as<std::vector<char>>() == raw);
            BOOST_REQUIRE(outbound_before == t.get_row_by_id(t.MSGCH_ACCOUNT, t.MSGCH_ACCOUNT, "outenvelopes"_n, eth));
         }
      }
   }
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_SUITE_END()
