#include <boost/test/unit_test.hpp>
#include <sysio/testing/tester.hpp>
#include <sysio/chain/abi_serializer.hpp>
#include <sysio/opp/opp.hpp>
#include <sysio/opp/opp.pb.h>
#include <sysio/opp/attestations/attestations.pb.h>
#include <fc/variant_object.hpp>
#include <fc/slug_name.hpp>

#include "contracts.hpp"
#include "contract_test_support.hpp"
#include <sysio/chain/action.hpp>

using namespace sysio::testing;
using namespace sysio;
using namespace sysio::chain;
using namespace fc;

using mvo = fc::mutable_variant_object;

namespace {

/// A one-of-a-kind attestation payload carrying `index`, so repeated `queueout`s never collapse as
/// duplicate transactions and a shipped row can be traced back to its `queueout`.
std::vector<char> indexed_payload(uint32_t index) {
   return {static_cast<char>(index >> 24), static_cast<char>(index >> 16),
           static_cast<char>(index >> 8), static_cast<char>(index)};
}

/// The index an `indexed_payload` carries.
uint32_t payload_index(const std::string& data) {
   BOOST_REQUIRE_EQUAL(data.size(), 4u);
   return (uint32_t{static_cast<uint8_t>(data[0])} << 24) | (uint32_t{static_cast<uint8_t>(data[1])} << 16) |
          (uint32_t{static_cast<uint8_t>(data[2])} << 8) | uint32_t{static_cast<uint8_t>(data[3])};
}

} // anonymous namespace

class sysio_msgch_tester : public tester {
public:
   static constexpr auto MSGCH_ACCOUNT  = "sysio.msgch"_n;
   static constexpr auto EPOCH_ACCOUNT  = "sysio.epoch"_n;
   static constexpr auto CHALG_ACCOUNT  = "sysio.chalg"_n;
   static constexpr auto CHAINS_ACCOUNT = "sysio.chains"_n;

   sysio_msgch_tester() {
      produce_blocks(2);

      create_accounts({
         MSGCH_ACCOUNT, EPOCH_ACCOUNT, CHALG_ACCOUNT, CHAINS_ACCOUNT,
         "batchop1"_n, "batchop2"_n, "batchop3"_n,
         "batchop4"_n, "batchop5"_n, "batchop.a"_n,
         "batchop.b"_n
      });
      produce_blocks(2);

      set_code(MSGCH_ACCOUNT, contracts::msgch_wasm());
      set_abi(MSGCH_ACCOUNT, contracts::msgch_abi().data());
      set_privileged(MSGCH_ACCOUNT);

      set_code(CHAINS_ACCOUNT, contracts::chains_wasm());
      set_abi(CHAINS_ACCOUNT, contracts::chains_abi().data());
      set_privileged(CHAINS_ACCOUNT);

      produce_blocks();

      const auto* accnt = control->find_account_metadata(MSGCH_ACCOUNT);
      BOOST_REQUIRE(accnt != nullptr);
      abi_def abi;
      BOOST_REQUIRE_EQUAL(abi_serializer::to_abi(accnt->abi, abi), true);
      abi_ser.set_abi(std::move(abi), fixture_abi_yield_function());
   }

   action_result push_msgch_action(name signer, name action_name, const variant_object& data) {
      return push_msgch_action(signer, action_name, vector<permission_level>{{signer, config::active_name}}, data);
   }
   action_result push_msgch_action(name signer, name action_name, std::vector<permission_level> auths, const variant_object& data) {
      base_tester::push_action(MSGCH_ACCOUNT, action_name, std::move(auths), data);
      return success();
   }

   action_result deliver(name op, uint64_t chain_code,
                         std::vector<char> data = {}) {
      return push_msgch_action(op, "deliver"_n, mvo()
         ("batch_op_name", op)
         ("chain_code", chain_code)
         ("data", data)
      );
   }

   action_result evalcons(uint64_t req_id) {
      return push_msgch_action(MSGCH_ACCOUNT, "evalcons"_n, mvo()
         ("req_id", req_id)
      );
   }

   action_result queueout(uint64_t chain_code, uint16_t attest_type, std::vector<char> data = {}) {
      return push_msgch_action(MSGCH_ACCOUNT, "queueout"_n, mvo()
         ("chain_code", chain_code)
         ("attest_type", attest_type)
         ("data", data)
      );
   }

   action_result regchain(opp::types::ChainKind kind,
                          std::string_view code,
                          uint32_t chain_id) {
      base_tester::push_action(CHAINS_ACCOUNT, "regchain"_n, CHAINS_ACCOUNT, mvo()
         ("kind",              kind)
         ("code",              code)
         ("external_chain_id", chain_id)
         ("name",              std::string("outpost"))
         ("description",       std::string{})
         ("outpost", sysio_system::test_support::no_outpost_mvo())
      );
      return success();
   }

   action_result buildenv(uint64_t chain_code) {
      return push_msgch_action(MSGCH_ACCOUNT, "buildenv"_n, {{
         EPOCH_ACCOUNT, config::active_name
      }}, mvo()
         ("chain_code", chain_code)
      );
   }

   fc::sha256 make_hash(const std::string& seed) {
      return fc::sha256::hash(seed);
   }

   // ── Table read helpers ──

   fc::variant get_outbound_envelope(uint64_t id) {
      auto data = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outenvelopes"_n, id);
      return data.empty() ? fc::variant() : abi_ser.binary_to_variant(
         "outbound_envelope", data,
         fixture_abi_yield_function());
   }

   fc::variant get_envelope(uint64_t id) {
      auto data = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "envelopes"_n, id);
      return data.empty() ? fc::variant() : abi_ser.binary_to_variant(
         "envelope_entry", data,
         fixture_abi_yield_function());
   }

   fc::variant get_attestation(uint64_t id) {
      auto data = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "attestations"_n, id);
      return data.empty() ? fc::variant() : abi_ser.binary_to_variant(
         "attestation_entry", data,
         fixture_abi_yield_function());
   }

   abi_serializer abi_ser;
};

// ---- Tests ----

BOOST_AUTO_TEST_SUITE(sysio_msgch_tests)
BOOST_FIXTURE_TEST_CASE(deliver_invalid_request, sysio_msgch_tester) { try {
   opp::Envelope env;
   env.set_epoch_envelope_index(1);
   env.set_epoch_timestamp(1775612516983);

   std::vector<char> data(env.ByteSizeLong());
   env.SerializeToArray(data.data(), static_cast<int>(data.size()));
   BOOST_REQUIRE_EXCEPTION(
      deliver("batchop1"_n, 999, data),
      sysio_assert_message_exception,
      sysio_assert_message_is("epoch state not initialized")

   );
} FC_LOG_AND_RETHROW() }

BOOST_FIXTURE_TEST_CASE(queueout_basic, sysio_msgch_tester) { try {
   // Chain_code is the chain's slug_name value. queueout requires a
   // registered chain row -- a pure registration/ops gate (the terminal
   // account estimator that once lived behind it is deleted): an unregistered
   // code would otherwise create a READY row no epoch fan-out ever drains.
   const uint64_t chain_code = fc::slug_name{"ETH"}.value;
   BOOST_REQUIRE_EQUAL(success(), regchain(opp::types::CHAIN_KIND_EVM, "ETH", 1));
   BOOST_REQUIRE_EQUAL(success(), queueout(chain_code, opp::types::ATTESTATION_TYPE_OPERATORS));

   // `mint_att_id`'s first call returns id=1 — the `attseq` singleton at
   // pk=0 is the sequence row itself, so attestation ids start at 1 to
   // avoid collision with it. See `sysio.msgch.cpp::mint_att_id` docstring.
   auto attest = get_attestation(1);
   BOOST_REQUIRE(!attest.is_null());
   BOOST_REQUIRE_EQUAL(chain_code, attest["chain_code"].as_uint64());
} FC_LOG_AND_RETHROW() }

/// An outpost takes the depot's epochs in sequence, so an epoch with nothing READY still ships an envelope, with no
/// attestations.
BOOST_FIXTURE_TEST_CASE(buildenv_ships_an_envelope_with_nothing_ready, sysio_msgch_tester) { try {
   const uint64_t chain_code = fc::slug_name{"ETH"}.value;
   BOOST_REQUIRE_EQUAL(success(), regchain(opp::types::CHAIN_KIND_EVM, "ETH", 1));
   BOOST_REQUIRE_EQUAL(success(), buildenv(chain_code));

   const fc::variant row = get_outbound_envelope(1);
   BOOST_REQUIRE(!row.is_null());
   BOOST_REQUIRE_EQUAL(chain_code, row["chain_code"].as_uint64());
   const std::vector<char> raw = row["raw_envelope"].as<std::vector<char>>();
   opp::Envelope env;
   BOOST_REQUIRE(env.ParseFromArray(raw.data(), static_cast<int>(raw.size())));
   BOOST_REQUIRE_EQUAL(env.messages_size(), 1);
   BOOST_REQUIRE_EQUAL(env.messages(0).payload().attestations_size(), 0);
   // The outposts refuse a message of any other payload version, an empty one included.
   constexpr uint32_t supported_payload_version = 1;
   BOOST_REQUIRE_EQUAL(env.messages(0).payload().version(), supported_payload_version);
} FC_LOG_AND_RETHROW() }

/// `buildenv` stamps the envelope's destination from the chain's `sysio.chains` row, so it refuses a chain that has
/// none, even with nothing READY.
BOOST_FIXTURE_TEST_CASE(buildenv_refuses_an_unregistered_chain, sysio_msgch_tester) { try {
   const uint64_t chain_code = fc::slug_name{"ETH"}.value;
   BOOST_REQUIRE_EXCEPTION(buildenv(chain_code), sysio_assert_message_exception,
                           sysio_assert_message_is("sysio.msgch::buildenv: chain_code is not registered"));
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_SUITE_END()

// ---------------------------------------------------------------------------
//  envelope_log tests — exercises the audit-trail row + cap-and-evict
//  behaviour of `buildenv`. The fixture also deploys `sysio.epoch` so the
//  `write_envelope_log` helper can read each outpost's
//  `2 × cfg.epoch_retention_envelope_log_count` cap.
// ---------------------------------------------------------------------------
class sysio_msgch_envlog_tester : public tester {
public:
   static constexpr auto MSGCH_ACCOUNT  = "sysio.msgch"_n;
   static constexpr auto EPOCH_ACCOUNT  = "sysio.epoch"_n;
   static constexpr auto CHALG_ACCOUNT  = "sysio.chalg"_n;
   static constexpr auto CHAINS_ACCOUNT = "sysio.chains"_n;

   sysio_msgch_envlog_tester() {
      produce_blocks(2);
      create_accounts({ MSGCH_ACCOUNT, EPOCH_ACCOUNT, CHALG_ACCOUNT, CHAINS_ACCOUNT });
      produce_blocks(2);

      set_code(MSGCH_ACCOUNT, contracts::msgch_wasm());
      set_abi (MSGCH_ACCOUNT, contracts::msgch_abi().data());
      set_privileged(MSGCH_ACCOUNT);

      set_code(EPOCH_ACCOUNT, contracts::epoch_wasm());
      set_abi (EPOCH_ACCOUNT, contracts::epoch_abi().data());
      set_privileged(EPOCH_ACCOUNT);

      set_code(CHAINS_ACCOUNT, contracts::chains_wasm());
      set_abi (CHAINS_ACCOUNT, contracts::chains_abi().data());
      set_privileged(CHAINS_ACCOUNT);

      produce_blocks();

      const auto* msgch_accnt = control->find_account_metadata(MSGCH_ACCOUNT);
      BOOST_REQUIRE(msgch_accnt != nullptr);
      abi_def msgch_abi_;
      BOOST_REQUIRE_EQUAL(abi_serializer::to_abi(msgch_accnt->abi, msgch_abi_), true);
      msgch_abi.set_abi(std::move(msgch_abi_),
                        fixture_abi_yield_function());
   }

   action_result push_action(name account, name signer, name action_name, const variant_object& data) {
      try {
         base_tester::push_action(account, action_name, signer, data);
         return success();
      } catch (const fc::exception& e) {
         return error(e.top_message());
      }
   }

   /// Bring both outposts' `epoch_config` to a known retention value, the per-outpost
   /// `write_envelope_log` cap.
   void bootstrap_epoch_config(uint32_t retention_count) {
      // setconfig: allow any group/operator-count combination; we don't
      // exercise group rotation here, just the outpost roster.
      for (const std::string_view chain : {"ETH", "SOL"}) {
         BOOST_REQUIRE_EQUAL(success(),
            push_action(EPOCH_ACCOUNT, EPOCH_ACCOUNT, "setconfig"_n, mvo()
               ("chain_code", chain)
               ("epoch_duration_sec", 60)
               ("traffic_wait_sec", 0)
               ("late_window_sec", 0)
               ("operators_per_epoch", 1)
               ("batch_operator_minimum_active", 1)
               ("batch_op_groups", 1)
               ("epoch_retention_envelope_log_count", retention_count)
            ));
      }
   }

   /// Replacement for `regoutpost` — register a chain row in sysio.chains.
   /// The slug_name `code` carries the per-chain identity that used to come
   /// from `ChainKind`. Tests pass a deterministic spelling derived from the
   /// `kind` so successive callers don't collide.
   void register_outpost(opp::types::ChainKind kind, uint32_t chain_id) {
      const char* code = "ETH";
      if (kind == opp::types::CHAIN_KIND_SVM) code = "SOL";
      else if (kind == opp::types::CHAIN_KIND_EVM) code = "ETH";
      BOOST_REQUIRE_EQUAL(success(),
         push_action(CHAINS_ACCOUNT, CHAINS_ACCOUNT, "regchain"_n, mvo()
            ("kind",              kind)
            ("code",              code)
            ("external_chain_id", chain_id)
            ("name",              std::string("outpost"))
            ("description",       std::string{})
            ("outpost", sysio_system::test_support::no_outpost_mvo())
         ));
   }

   action_result queueout(uint64_t chain_code, uint32_t attest_type) {
      return push_action(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "queueout"_n, mvo()
         ("chain_code",   chain_code)
         ("attest_type",  attest_type)
         ("data",         std::vector<char>{0x01, 0x02, 0x03})
      );
   }

   /// Variable-payload `queueout` for envelope-cap tests. Pattern matches
   /// the production attestation flow but lets the test author dial in the
   /// exact per-attestation size needed to drive the packing loop across
   /// the `MAX_ENVELOPE_BYTES` boundary.
   action_result queueout_with_data(uint64_t chain_code,
                                    uint32_t attest_type,
                                    std::vector<char> data) {
      return push_action(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "queueout"_n, mvo()
         ("chain_code",   chain_code)
         ("attest_type",  attest_type)
         ("data",         std::move(data))
      );
   }

   /// Count READY-status attestations for `chain_code` by probing the
   /// table by-id. Avoids needing an ABI binding for the secondary index.
   uint32_t count_ready_attestations(uint64_t chain_code, uint64_t scan_until) {
      uint32_t n = 0;
      for (uint64_t id = 0; id < scan_until; ++id) {
         auto data = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "attestations"_n, id);
         if (data.empty()) continue;
         auto row = msgch_abi.binary_to_variant(
            "attestation_entry", data,
            fixture_abi_yield_function());
         if (row["chain_code"].as_uint64() != chain_code) continue;
         // status == READY (matches AttestationStatus::ATTESTATION_STATUS_READY,
         // the value the contract emits for queued-but-not-yet-bundled rows).
         if (row["status"].as<sysio::opp::types::AttestationStatus>() ==
             sysio::opp::types::AttestationStatus::ATTESTATION_STATUS_READY) ++n;
      }
      return n;
   }

   action_result buildenv(uint64_t chain_code) {
      return push_action(MSGCH_ACCOUNT, EPOCH_ACCOUNT, "buildenv"_n, mvo()
         ("chain_code", chain_code)
      );
   }

   /// Queue `count` general-lane rows for `chain_code`, with payloads `indexed_payload(first)` onward,
   /// producing a block every `per_block` so the pending block stays inside its limits.
   void queue_general(uint64_t chain_code, uint32_t first, uint32_t count, uint32_t per_block = 20) {
      for (uint32_t i = 0; i < count; ++i) {
         BOOST_REQUIRE_EQUAL(success(), queueout_with_data(chain_code, opp::types::ATTESTATION_TYPE_DESYNDICATE_LIQ,
                                                           indexed_payload(first + i)));
         if ((i + 1) % per_block == 0) produce_block();
      }
      produce_block();
   }

   /// The outpost's general-lane READY count in `outqueue`; 0 before its first such row.
   uint32_t queued_attestations(uint64_t chain_code) {
      const auto data = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outqueue"_n, chain_code);
      if (data.empty()) return 0;
      const auto row = msgch_abi.binary_to_variant(
         "outbound_queue_entry", data, fixture_abi_yield_function());
      return row["queued"].as<uint32_t>();
   }

   /// The attestations of the envelope `buildenv` last built for `chain_code`, in shipped order. Earlier
   /// emits the outpost has not acknowledged stay in `outenvelopes`, so this reads the newest row.
   std::vector<opp::AttestationEntry> shipped_attestations(uint64_t chain_code, uint64_t scan_until = 16) {
      fc::variant newest;
      for (uint64_t id = 0; id < scan_until; ++id) {
         const auto data = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outenvelopes"_n, id);
         if (data.empty()) continue;
         auto row = msgch_abi.binary_to_variant("outbound_envelope", data, fixture_abi_yield_function());
         if (row["chain_code"].as_uint64() == chain_code) newest = std::move(row);
      }
      BOOST_REQUIRE_MESSAGE(!newest.is_null(), "no outbound envelope for the outpost");
      const auto raw = newest["raw_envelope"].as<std::vector<char>>();
      opp::Envelope env;
      BOOST_REQUIRE(env.ParseFromArray(raw.data(), static_cast<int>(raw.size())));
      BOOST_REQUIRE_EQUAL(env.messages_size(), 1);
      const auto& shipped = env.messages(0).payload().attestations();
      return {shipped.begin(), shipped.end()};
   }

   /// Return the newest outbound envelope row in a small id scan (the chain tip).
   fc::variant find_outbound_envelope(uint64_t scan_until = 16) {
      fc::variant newest;
      for (uint64_t id = 0; id < scan_until; ++id) {
         auto data = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outenvelopes"_n, id);
         if (data.empty()) continue;
         newest = msgch_abi.binary_to_variant(
            "outbound_envelope", data,
            fixture_abi_yield_function());
      }
      return newest;
   }

   /// Number of live `outenvelopes` rows in the id range `[0, scan_until)`.
   uint32_t outbound_envelope_count(uint64_t scan_until = 16) {
      uint32_t n = 0;
      for (uint64_t id = 0; id < scan_until; ++id) {
         if (!get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outenvelopes"_n, id).empty()) ++n;
      }
      return n;
   }

   /// The `envlog` rows of outpost `chain_code` in the id range `[0, max_id_exclusive)`, in id order.
   std::vector<fc::variant> envlog_rows_of(uint64_t chain_code, uint64_t max_id_exclusive) {
      std::vector<fc::variant> rows;
      for (uint64_t id = 0; id < max_id_exclusive; ++id) {
         const auto data = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "envlog"_n, id);
         if (data.empty()) continue;
         auto row = msgch_abi.binary_to_variant("envelope_log_entry", data, fixture_abi_yield_function());
         if (row["chain_code"].as_uint64() == chain_code) rows.push_back(std::move(row));
      }
      return rows;
   }

   /// Count populated `envlog` rows in the id range `[0, max_id_exclusive)`.
   /// Cheap enough for the test scales here (≤ a few thousand probes).
   uint32_t envlog_row_count_until(uint64_t max_id_exclusive) {
      uint32_t n = 0;
      for (uint64_t id = 0; id < max_id_exclusive; ++id) {
         if (!get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "envlog"_n, id).empty()) ++n;
      }
      return n;
   }

   abi_serializer msgch_abi;
};

BOOST_AUTO_TEST_SUITE(sysio_msgch_envlog_tests)

namespace {

using fc::slug_name_literals::operator""_s;

/// `chain_code` is the chain's slug_name value (uint64). All envlog
/// tests register one EVM-class chain via `register_outpost(...)` which uses
/// the spelling `"ETH"`. ETH_OUTPOST_ID is the slug_name's packed value.
constexpr uint64_t ETH_OUTPOST_ID = "ETH"_s.value;

constexpr auto EVM_TEST_ATTESTATION_TYPE       = opp::types::ATTESTATION_TYPE_OPERATORS;

using sysio_system::test_support::envelope_limits::MAX_ENVELOPE_ATTESTATIONS;
using sysio_system::test_support::envelope_limits::MAX_ENVELOPE_BYTES;

/// Mirrors of the envelope sizing in `sysio.msgch.hpp` (contract headers are not host-compilable).
constexpr size_t ENVELOPE_BASELINE_BYTES    = 512;
constexpr size_t ATTESTATION_OVERHEAD_BYTES = 24;
/// The largest attestation `data` `queueout` accepts: what an otherwise empty envelope carries.
constexpr size_t MAX_ATTESTATION_DATA_BYTES =
   MAX_ENVELOPE_BYTES - ENVELOPE_BASELINE_BYTES - ATTESTATION_OVERHEAD_BYTES;

/// Mirrors of the outbound queue bounds in `sysio.msgch.hpp`.
constexpr uint32_t MAX_QUEUED_ATTESTATIONS   = 512;
constexpr size_t   SCHEDULE_LANE_BYTES       = 24 * 1024;
constexpr size_t   MAX_GENERAL_ATTESTATION_DATA_BYTES =
   MAX_ENVELOPE_BYTES - ENVELOPE_BASELINE_BYTES - SCHEDULE_LANE_BYTES - ATTESTATION_OVERHEAD_BYTES;

/// Mirrors of the window ceilings `sysio.epoch::setconfig` enforces in `sysio.epoch.hpp`.
constexpr uint32_t MAX_BATCH_OP_GROUPS     = 8;
constexpr uint32_t MAX_OPERATORS_PER_EPOCH = 7;

/// `register_outpost(CHAIN_KIND_SVM, ...)` registers the spelling `"SOL"`.
constexpr uint64_t SOL_OUTPOST_ID = "SOL"_s.value;

/// A general-lane type (anything but OPERATORS and BATCH_OPERATOR_GROUPS), as `queue_general` queues.
constexpr auto GENERAL_LANE_TYPE = opp::types::ATTESTATION_TYPE_DESYNDICATE_LIQ;

constexpr auto QUEUE_FULL_ERROR =
   "assertion failure with message: sysio.msgch::queueout: outbound queue is full for this outpost";

} // anonymous namespace

/// Smoke: queueout + buildenv writes one row to `envlog` with the
/// expected `endpoints` (WIRE → outpost) and survives the post-buildenv
/// cleanup of consumed attestations.
BOOST_FIXTURE_TEST_CASE(buildenv_writes_envlog_row, sysio_msgch_envlog_tester) { try {
   bootstrap_epoch_config(/*retention=*/200);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   produce_blocks();

   BOOST_REQUIRE_EQUAL(success(), queueout(/*chain_code=*/ETH_OUTPOST_ID, EVM_TEST_ATTESTATION_TYPE));
   BOOST_REQUIRE_EQUAL(success(), buildenv(/*chain_code=*/ETH_OUTPOST_ID));
   produce_blocks();

   // envlog ids start at 1 (write_envelope_log uses
   // `std::max<uint64_t>(1, tbl.available_primary_key())`).
   auto data = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "envlog"_n, 1);
   BOOST_REQUIRE(!data.empty());
   auto row = msgch_abi.binary_to_variant(
      "envelope_log_entry", data,
      fixture_abi_yield_function());
   BOOST_REQUIRE_EQUAL(1u, row["id"].as_uint64());
   BOOST_REQUIRE_EQUAL(ETH_OUTPOST_ID, row["chain_code"].as_uint64());
   BOOST_REQUIRE_EQUAL(1u, row["chain_seq"].as_uint64());
   // start = WIRE/1, end = ETH/31337. ABI serializer reflects the
   // ChainKind enum back as its symbolic name; the `chain_id` field is a
   // `vuint32_t` and surfaces as `{"value": N}`.
   BOOST_REQUIRE(opp::types::CHAIN_KIND_WIRE ==
                 row["endpoints"]["start"]["kind"].as<opp::types::ChainKind>());
   BOOST_REQUIRE_EQUAL(1u, row["endpoints"]["start"]["id"]["value"].as_uint64());
   BOOST_REQUIRE(opp::types::CHAIN_KIND_EVM ==
                 row["endpoints"]["end"]["kind"].as<opp::types::ChainKind>());
   BOOST_REQUIRE_EQUAL(31337u, row["endpoints"]["end"]["id"]["value"].as_uint64());
} FC_LOG_AND_RETHROW() }

/// Eviction at the boundary. With `retention=2` an outpost keeps `2 * 2 = 4` rows, so the fifth
/// write evicts the outpost's oldest row and leaves ids 2..5.
BOOST_FIXTURE_TEST_CASE(envlog_evicts_oldest_rows_on_overflow, sysio_msgch_envlog_tester) { try {
   bootstrap_epoch_config(/*retention=*/2);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   produce_blocks();

   for (uint32_t i = 0; i < 5; ++i) {
      BOOST_REQUIRE_EQUAL(success(), queueout(ETH_OUTPOST_ID, EVM_TEST_ATTESTATION_TYPE));
      BOOST_REQUIRE_EQUAL(success(), buildenv(ETH_OUTPOST_ID));
      produce_blocks();
   }

   const auto rows = envlog_rows_of(ETH_OUTPOST_ID, 10);
   BOOST_REQUIRE_EQUAL(4u, rows.size());
   for (uint64_t i = 0; i < rows.size(); ++i) {
      BOOST_REQUIRE_EQUAL(i + 2, rows[i]["id"].as_uint64());
      BOOST_REQUIRE_EQUAL(i + 2, rows[i]["chain_seq"].as_uint64());
   }
} FC_LOG_AND_RETHROW() }

/// Retention is per outpost. SOL logs two rows first, so they hold the lowest ids; ETH then logs far
/// past its own cap. ETH evicts only its own oldest rows, keeping its newest four, and SOL's rows
/// survive untouched.
BOOST_FIXTURE_TEST_CASE(envlog_retention_is_per_outpost, sysio_msgch_envlog_tester) { try {
   constexpr uint32_t kRetention    = 2;
   constexpr uint32_t kRowsPerEpoch = 2;   ///< mirror of ENVELOPE_LOG_ROWS_PER_EPOCH
   constexpr uint32_t kCap          = kRetention * kRowsPerEpoch;
   constexpr uint32_t kSolWrites    = 2;
   constexpr uint32_t kEthWrites    = 10;
   constexpr uint64_t kScan         = kSolWrites + kEthWrites + 4;
   bootstrap_epoch_config(kRetention);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   register_outpost(opp::types::CHAIN_KIND_SVM, 0);
   produce_blocks();

   for (uint32_t i = 0; i < kSolWrites; ++i) {
      BOOST_REQUIRE_EQUAL(success(), queueout_with_data(SOL_OUTPOST_ID, EVM_TEST_ATTESTATION_TYPE, indexed_payload(i)));
      BOOST_REQUIRE_EQUAL(success(), buildenv(SOL_OUTPOST_ID));
      produce_blocks();
   }
   for (uint32_t i = 0; i < kEthWrites; ++i) {
      BOOST_REQUIRE_EQUAL(success(), queueout(ETH_OUTPOST_ID, EVM_TEST_ATTESTATION_TYPE));
      BOOST_REQUIRE_EQUAL(success(), buildenv(ETH_OUTPOST_ID));
      produce_blocks();
   }

   const auto sol_rows = envlog_rows_of(SOL_OUTPOST_ID, kScan);
   BOOST_REQUIRE_EQUAL(kSolWrites, sol_rows.size());
   for (uint64_t i = 0; i < sol_rows.size(); ++i) {
      BOOST_REQUIRE_EQUAL(i + 1, sol_rows[i]["id"].as_uint64());
      BOOST_REQUIRE_EQUAL(i + 1, sol_rows[i]["chain_seq"].as_uint64());
   }

   const auto eth_rows = envlog_rows_of(ETH_OUTPOST_ID, kScan);
   BOOST_REQUIRE_EQUAL(kCap, eth_rows.size());
   for (uint64_t i = 0; i < eth_rows.size(); ++i) {
      BOOST_REQUIRE_EQUAL(kEthWrites - kCap + 1 + i, eth_rows[i]["chain_seq"].as_uint64());
      BOOST_REQUIRE_EQUAL(kSolWrites + kEthWrites - kCap + 1 + i, eth_rows[i]["id"].as_uint64());
   }
} FC_LOG_AND_RETHROW() }

/// WNS-18 / WIRE-348: without inbound consensus nothing is acknowledged, so `buildenv` keeps every
/// prior emit. The acknowledged half is `buildenv_erases_acknowledged_outenvelope`.
BOOST_FIXTURE_TEST_CASE(buildenv_retains_unacknowledged_outenvelopes, sysio_msgch_envlog_tester) { try {
   bootstrap_epoch_config(/*retention=*/200);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   produce_blocks();

   // outenvelopes ids start at 1 (same `std::max<uint64_t>(1, ...)` pattern
   // as envlog / attestations).
   BOOST_REQUIRE_EQUAL(success(), queueout(ETH_OUTPOST_ID, EVM_TEST_ATTESTATION_TYPE));
   BOOST_REQUIRE_EQUAL(success(), buildenv(ETH_OUTPOST_ID));
   produce_blocks();
   auto first = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outenvelopes"_n, 1);
   BOOST_REQUIRE(!first.empty());
   BOOST_REQUIRE_EQUAL(1u, outbound_envelope_count());

   BOOST_REQUIRE_EQUAL(success(), queueout(ETH_OUTPOST_ID, EVM_TEST_ATTESTATION_TYPE));
   BOOST_REQUIRE_EQUAL(success(), buildenv(ETH_OUTPOST_ID));
   produce_blocks();

   // Both rows live: the outpost acknowledged neither.
   first = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outenvelopes"_n, 1);
   BOOST_REQUIRE(!first.empty());
   auto second = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "outenvelopes"_n, 2);
   BOOST_REQUIRE(!second.empty());
   BOOST_REQUIRE_EQUAL(2u, outbound_envelope_count());

   // The tip is the newest row, not the retained row 1.
   auto tip = find_outbound_envelope();
   BOOST_REQUIRE(!tip.is_null());
   BOOST_REQUIRE_EQUAL(2u, tip["id"].as_uint64());
} FC_LOG_AND_RETHROW() }

/// `attestations` PROCESSED rows for a given outpost are dropped at the
/// end of `buildenv`. The first round's row is gone after buildenv, and
/// the second round's queueout populates a fresh row that's still
/// present pre-buildenv.
BOOST_FIXTURE_TEST_CASE(buildenv_drops_processed_attestations, sysio_msgch_envlog_tester) { try {
   bootstrap_epoch_config(/*retention=*/200);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   produce_blocks();

   BOOST_REQUIRE_EQUAL(success(), queueout(ETH_OUTPOST_ID, EVM_TEST_ATTESTATION_TYPE));   // id 0, READY
   BOOST_REQUIRE_EQUAL(success(), buildenv(ETH_OUTPOST_ID));          // → PROCESSED → erased
   produce_blocks();
   auto a0 = get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "attestations"_n, 0);
   BOOST_REQUIRE(a0.empty());

   BOOST_REQUIRE_EQUAL(success(), queueout(ETH_OUTPOST_ID, EVM_TEST_ATTESTATION_TYPE));   // id 1 (or next), READY
   produce_blocks();
   // Find the row at any id in [0..10) — `available_primary_key()` may
   // resume at 1 after a delete, but the precise value is an
   // implementation detail.
   bool found = false;
   for (uint64_t id = 0; id < 10; ++id) {
      if (!get_row_by_id(MSGCH_ACCOUNT, MSGCH_ACCOUNT, "attestations"_n, id).empty()) {
         found = true;
         break;
      }
   }
   BOOST_REQUIRE(found);
} FC_LOG_AND_RETHROW() }

/// Packing-loop coverage for `MAX_ENVELOPE_BYTES = 32 768`. Queue 6
/// attestations of 8 KiB each (cumulative ≈ 48 KiB, ~50 % over the cap),
/// call `buildenv`, and assert:
///   * the emitted `outenvelopes` row is ≤ 32 768 bytes (cross-chain cap),
///   * a non-trivial subset of READY attestations remained queued for the
///     next epoch (the un-included tail),
///   * a second `buildenv` drains the remainder under the same cap.
/// This is the §6c boundary test that turns "analytical max" into
/// "demonstrated max" on the WIRE side.
BOOST_FIXTURE_TEST_CASE(buildenv_packs_until_cap_then_leaves_remainder,
                        sysio_msgch_envlog_tester) { try {
   bootstrap_epoch_config(/*retention=*/200);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   produce_blocks();

   // 8 KiB of payload per attestation. With ENVELOPE_BASELINE_BYTES = 512
   // and ATTESTATION_OVERHEAD_BYTES = 24 in the contract's estimator,
   // each entry costs 24 + 8192 = 8216 bytes; (32 768 − 512) / 8216 ≈ 3.9
   // → 3 entries fit, 3 stay queued. Exact fit count depends on the
   // estimator's conservative margin; the assertions below check the
   // invariants ("≤ cap", "some remainder", "drains on next emit") rather
   // than a hardcoded fit count, keeping the test robust to small
   // estimator tweaks. The queued total is sized so exactly two emits drain
   // it at the 32 KiB cap — invariant 3 requires an empty queue after emit#2.
   constexpr size_t  PER_ATTEST_BYTES   = 8 * 1024;
   constexpr uint32_t TOTAL_ATTESTATIONS = 6;

   // Vary one byte per attestation so each tx has a distinct payload —
   // identical transactions in the same block collapse to a single
   // dedup'd tx, which would silently halve our queue depth.
   for (uint32_t i = 0; i < TOTAL_ATTESTATIONS; ++i) {
      std::vector<char> payload(PER_ATTEST_BYTES, 0x42);
      payload[0] = static_cast<char>(i);
      BOOST_REQUIRE_EQUAL(success(),
         queueout_with_data(/*chain_code=*/ETH_OUTPOST_ID, EVM_TEST_ATTESTATION_TYPE, payload));
   }
   produce_blocks();

   // First emit: packs as many as fit, drops the rest in queue.
   BOOST_REQUIRE_EQUAL(success(), buildenv(/*chain_code=*/ETH_OUTPOST_ID));
   produce_blocks();

   // The newest emit; earlier ones are retained because nothing is acknowledged here.
   fc::variant emitted_row = find_outbound_envelope();
   BOOST_REQUIRE(!emitted_row.is_null());
   const uint64_t emitted_id = emitted_row["id"].as_uint64();

   // ── Invariant 1: emitted envelope is at or under the cross-chain cap.
   const auto& raw = emitted_row["raw_envelope"].as<std::vector<char>>();
   BOOST_TEST_MESSAGE("emit#1 envelope size = " << raw.size() << " bytes");
   BOOST_REQUIRE_LE(raw.size(), MAX_ENVELOPE_BYTES);

   // ── Invariant 2: NOT every attestation made it into this envelope —
   //    the packing loop genuinely dropped some onto the next epoch.
   //    `count_ready_attestations` counts un-emitted (still READY) rows.
   uint32_t still_ready = count_ready_attestations(/*chain_code=*/ETH_OUTPOST_ID,
                                                   /*scan_until=*/TOTAL_ATTESTATIONS + 4);
   BOOST_TEST_MESSAGE("emit#1 leftover READY = " << still_ready);
   BOOST_REQUIRE_GT(still_ready, 0u);
   BOOST_REQUIRE_LT(still_ready, TOTAL_ATTESTATIONS);

   // ── Invariant 3: a follow-up emit drains the remainder under the same
   //    cap. After this emit, no READY attestations should remain queued.
   BOOST_REQUIRE_EQUAL(success(), buildenv(/*chain_code=*/ETH_OUTPOST_ID));
   produce_blocks();

   // The new tip; emit#1's row is still present (unacknowledged).
   fc::variant emitted_row_2 = find_outbound_envelope();
   BOOST_REQUIRE(!emitted_row_2.is_null());
   BOOST_REQUIRE_NE(emitted_id, emitted_row_2["id"].as_uint64());
   const auto& raw2 = emitted_row_2["raw_envelope"].as<std::vector<char>>();
   BOOST_TEST_MESSAGE("emit#2 envelope size = " << raw2.size() << " bytes");
   BOOST_REQUIRE_LE(raw2.size(), MAX_ENVELOPE_BYTES);

   uint32_t still_ready_after_emit2 =
      count_ready_attestations(/*chain_code=*/ETH_OUTPOST_ID, /*scan_until=*/TOTAL_ATTESTATIONS + 4);
   BOOST_REQUIRE_EQUAL(still_ready_after_emit2, 0u);
} FC_LOG_AND_RETHROW() }

/// WNS-56: a row no envelope can carry would abort every later `buildenv`, and with it
/// `sysio.epoch::advance`. `queueout` refuses it, so only the producer's own transaction reverts.
BOOST_FIXTURE_TEST_CASE(queueout_rejects_an_attestation_no_envelope_can_carry,
                        sysio_msgch_envlog_tester) { try {
   bootstrap_epoch_config(/*retention=*/200);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   produce_blocks();

   const std::vector<char> oversized(MAX_ATTESTATION_DATA_BYTES + 1, 0x42);
   BOOST_REQUIRE_EQUAL(
      error("assertion failure with message: sysio.msgch::queueout: attestation exceeds MAX_ATTESTATION_DATA_BYTES"),
      queueout_with_data(ETH_OUTPOST_ID, EVM_TEST_ATTESTATION_TYPE, oversized));
   BOOST_REQUIRE_EQUAL(0u, count_ready_attestations(ETH_OUTPOST_ID, /*scan_until=*/4));
} FC_LOG_AND_RETHROW() }

/// The largest row `queueout` accepts fits an otherwise empty envelope, which is what keeps
/// `buildenv`'s single-attestation guards unreachable: it ships alone, and the row behind it waits.
BOOST_FIXTURE_TEST_CASE(buildenv_ships_an_attestation_at_the_cap_alone, sysio_msgch_envlog_tester) { try {
   bootstrap_epoch_config(/*retention=*/200);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   produce_blocks();

   const std::vector<char> at_cap(MAX_ATTESTATION_DATA_BYTES, 0x42);
   const std::vector<char> next_row(1, 0x01);
   BOOST_REQUIRE_EQUAL(success(), queueout_with_data(ETH_OUTPOST_ID, EVM_TEST_ATTESTATION_TYPE, at_cap));
   BOOST_REQUIRE_EQUAL(success(), queueout_with_data(ETH_OUTPOST_ID, EVM_TEST_ATTESTATION_TYPE, next_row));
   produce_blocks();

   BOOST_REQUIRE_EQUAL(success(), buildenv(ETH_OUTPOST_ID));
   produce_blocks();

   const auto row = find_outbound_envelope();
   BOOST_REQUIRE(!row.is_null());
   const auto raw = row["raw_envelope"].as<std::vector<char>>();
   BOOST_TEST_MESSAGE("at-cap envelope size = " << raw.size() << " bytes");
   BOOST_REQUIRE_LE(raw.size(), MAX_ENVELOPE_BYTES);
   opp::Envelope env;
   BOOST_REQUIRE(env.ParseFromArray(raw.data(), static_cast<int>(raw.size())));
   BOOST_REQUIRE_EQUAL(env.messages_size(), 1);
   BOOST_REQUIRE_EQUAL(env.messages(0).payload().attestations_size(), 1);
   BOOST_REQUIRE_EQUAL(env.messages(0).payload().attestations(0).data().size(), MAX_ATTESTATION_DATA_BYTES);
   BOOST_REQUIRE_EQUAL(1u, count_ready_attestations(ETH_OUTPOST_ID, /*scan_until=*/4));
} FC_LOG_AND_RETHROW() }

/// WIRE-415: OPERATORS and BATCH_OPERATOR_GROUPS ship ahead of a general-lane backlog queued before
/// them, so the rosters an outpost needs for the next epoch never wait behind it. The backlog keeps
/// its `queueout` order.
BOOST_FIXTURE_TEST_CASE(buildenv_ships_the_schedule_lane_ahead_of_a_backlog, sysio_msgch_envlog_tester) { try {
   bootstrap_epoch_config(/*retention=*/200);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   produce_blocks();

   constexpr uint32_t BACKLOG = 4;
   queue_general(ETH_OUTPOST_ID, /*first=*/0, BACKLOG);
   BOOST_REQUIRE_EQUAL(success(), queueout_with_data(ETH_OUTPOST_ID, opp::types::ATTESTATION_TYPE_OPERATORS,
                                                     indexed_payload(100)));
   BOOST_REQUIRE_EQUAL(success(), queueout_with_data(ETH_OUTPOST_ID,
                                                     opp::types::ATTESTATION_TYPE_BATCH_OPERATOR_GROUPS,
                                                     indexed_payload(101)));
   produce_blocks();

   BOOST_REQUIRE_EQUAL(success(), buildenv(ETH_OUTPOST_ID));
   produce_blocks();

   const auto shipped = shipped_attestations(ETH_OUTPOST_ID);
   BOOST_REQUIRE_EQUAL(shipped.size(), BACKLOG + 2);
   BOOST_REQUIRE_EQUAL(shipped[0].type(), opp::types::ATTESTATION_TYPE_OPERATORS);
   BOOST_REQUIRE_EQUAL(shipped[1].type(), opp::types::ATTESTATION_TYPE_BATCH_OPERATOR_GROUPS);
   for (uint32_t i = 0; i < BACKLOG; ++i) {
      BOOST_REQUIRE_EQUAL(shipped[2 + i].type(), GENERAL_LANE_TYPE);
      BOOST_REQUIRE_EQUAL(payload_index(shipped[2 + i].data()), i);
   }
   BOOST_REQUIRE_EQUAL(0u, queued_attestations(ETH_OUTPOST_ID));
} FC_LOG_AND_RETHROW() }

/// WIRE-415: an envelope carries at most MAX_ENVELOPE_ATTESTATIONS rows however small they are, so
/// `buildenv`'s work per outpost stays fixed. The rest ship next time, in order.
BOOST_FIXTURE_TEST_CASE(buildenv_stops_at_the_attestation_cap, sysio_msgch_envlog_tester) { try {
   bootstrap_epoch_config(/*retention=*/200);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   produce_blocks();

   constexpr uint32_t LEFT_OVER = 3;
   constexpr uint32_t QUEUED    = MAX_ENVELOPE_ATTESTATIONS + LEFT_OVER;
   queue_general(ETH_OUTPOST_ID, /*first=*/0, QUEUED);
   BOOST_REQUIRE_EQUAL(QUEUED, queued_attestations(ETH_OUTPOST_ID));

   BOOST_REQUIRE_EQUAL(success(), buildenv(ETH_OUTPOST_ID));
   produce_blocks();
   const auto first = shipped_attestations(ETH_OUTPOST_ID);
   BOOST_REQUIRE_EQUAL(first.size(), MAX_ENVELOPE_ATTESTATIONS);
   for (uint32_t i = 0; i < first.size(); ++i) {
      BOOST_REQUIRE_EQUAL(payload_index(first[i].data()), i);
   }
   BOOST_REQUIRE_EQUAL(LEFT_OVER, count_ready_attestations(ETH_OUTPOST_ID, /*scan_until=*/QUEUED + 2));
   BOOST_REQUIRE_EQUAL(LEFT_OVER, queued_attestations(ETH_OUTPOST_ID));

   BOOST_REQUIRE_EQUAL(success(), buildenv(ETH_OUTPOST_ID));
   produce_blocks();
   const auto second = shipped_attestations(ETH_OUTPOST_ID);
   BOOST_REQUIRE_EQUAL(second.size(), LEFT_OVER);
   for (uint32_t i = 0; i < second.size(); ++i) {
      BOOST_REQUIRE_EQUAL(payload_index(second[i].data()), MAX_ENVELOPE_ATTESTATIONS + i);
   }
   BOOST_REQUIRE_EQUAL(0u, count_ready_attestations(ETH_OUTPOST_ID, /*scan_until=*/QUEUED + 2));
   BOOST_REQUIRE_EQUAL(0u, queued_attestations(ETH_OUTPOST_ID));
} FC_LOG_AND_RETHROW() }

/// WIRE-415: `buildenv` takes only its own outpost's rows; another outpost's queue and count are
/// untouched until its own `buildenv`.
BOOST_FIXTURE_TEST_CASE(buildenv_ships_only_its_own_outposts_rows, sysio_msgch_envlog_tester) { try {
   bootstrap_epoch_config(/*retention=*/200);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   register_outpost(opp::types::CHAIN_KIND_SVM, 1);
   produce_blocks();

   queue_general(SOL_OUTPOST_ID, /*first=*/0, /*count=*/2);
   queue_general(ETH_OUTPOST_ID, /*first=*/2, /*count=*/1);
   queue_general(SOL_OUTPOST_ID, /*first=*/3, /*count=*/1);

   BOOST_REQUIRE_EQUAL(success(), buildenv(ETH_OUTPOST_ID));
   produce_blocks();
   const auto eth = shipped_attestations(ETH_OUTPOST_ID);
   BOOST_REQUIRE_EQUAL(eth.size(), 1u);
   BOOST_REQUIRE_EQUAL(payload_index(eth[0].data()), 2u);
   BOOST_REQUIRE_EQUAL(3u, count_ready_attestations(SOL_OUTPOST_ID, /*scan_until=*/8));
   BOOST_REQUIRE_EQUAL(3u, queued_attestations(SOL_OUTPOST_ID));
   BOOST_REQUIRE_EQUAL(0u, queued_attestations(ETH_OUTPOST_ID));

   BOOST_REQUIRE_EQUAL(success(), buildenv(SOL_OUTPOST_ID));
   produce_blocks();
   const auto sol = shipped_attestations(SOL_OUTPOST_ID);
   BOOST_REQUIRE_EQUAL(sol.size(), 3u);
   BOOST_REQUIRE_EQUAL(payload_index(sol[0].data()), 0u);
   BOOST_REQUIRE_EQUAL(payload_index(sol[1].data()), 1u);
   BOOST_REQUIRE_EQUAL(payload_index(sol[2].data()), 3u);
   BOOST_REQUIRE_EQUAL(0u, queued_attestations(SOL_OUTPOST_ID));
} FC_LOG_AND_RETHROW() }

/// WIRE-415: the largest window's schedule rows fit SCHEDULE_LANE_BYTES, so a general row at
/// MAX_GENERAL_ATTESTATION_DATA_BYTES always ships beside them. Built at the extremes `sysio.epoch` allows:
/// 8 groups of 7, 13-character names, and an EVM and an SVM link on every operator.
BOOST_AUTO_TEST_CASE(the_largest_windows_schedule_fits_its_lane_budget) { try {
   constexpr size_t EVM_KEY_BYTES = 33;   // a compressed EM key, as authex stores it
   constexpr size_t SVM_KEY_BYTES = 32;   // an ED key
   const std::string longest_name = "zzzzzzzzzzzzj";

   opp::attestations::Operators           roster;
   opp::attestations::BatchOperatorGroups groups;
   groups.set_active_group_index(MAX_BATCH_OP_GROUPS - 1);
   groups.set_epoch_index(std::numeric_limits<uint32_t>::max());
   groups.set_epoch_duration_sec(std::numeric_limits<uint32_t>::max());
   for (uint32_t g = 0; g < MAX_BATCH_OP_GROUPS; ++g) {
      auto* group = groups.add_groups();
      for (uint32_t m = 0; m < MAX_OPERATORS_PER_EPOCH; ++m) {
         auto* member = group->add_operators();
         member->set_kind(opp::types::CHAIN_KIND_WIRE);
         member->set_address(longest_name);

         auto* entry = roster.add_operators();
         entry->mutable_account()->set_name(longest_name);
         entry->set_type(opp::types::OPERATOR_TYPE_BATCH);
         entry->set_status(opp::types::OPERATOR_STATUS_SLASHED);   // the widest status varint
         auto* evm = entry->add_addresses();
         evm->set_kind(opp::types::CHAIN_KIND_EVM);
         evm->set_address(std::string(EVM_KEY_BYTES, '\xff'));
         auto* svm = entry->add_addresses();
         svm->set_kind(opp::types::CHAIN_KIND_SVM);
         svm->set_address(std::string(SVM_KEY_BYTES, '\xff'));
      }
   }

   const size_t schedule_bytes =
      2 * ATTESTATION_OVERHEAD_BYTES + roster.ByteSizeLong() + groups.ByteSizeLong();
   BOOST_TEST_MESSAGE("largest window's schedule lane = " << schedule_bytes << " bytes");
   BOOST_REQUIRE_LE(schedule_bytes, SCHEDULE_LANE_BYTES);
} FC_LOG_AND_RETHROW() }

/// WIRE-415: a general-lane row may carry at most MAX_GENERAL_ATTESTATION_DATA_BYTES, what fits beside a
/// full schedule lane. A schedule row keeps the whole-envelope cap.
BOOST_FIXTURE_TEST_CASE(queueout_caps_general_rows_to_fit_beside_the_schedule, sysio_msgch_envlog_tester) { try {
   bootstrap_epoch_config(/*retention=*/200);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   produce_blocks();

   const std::vector<char> over_general_cap(MAX_GENERAL_ATTESTATION_DATA_BYTES + 1, 0x42);
   BOOST_REQUIRE_EQUAL(
      error("assertion failure with message: "
            "sysio.msgch::queueout: attestation exceeds MAX_GENERAL_ATTESTATION_DATA_BYTES"),
      queueout_with_data(ETH_OUTPOST_ID, GENERAL_LANE_TYPE, over_general_cap));
   BOOST_REQUIRE_EQUAL(success(), queueout_with_data(ETH_OUTPOST_ID, GENERAL_LANE_TYPE,
                                                     std::vector<char>(MAX_GENERAL_ATTESTATION_DATA_BYTES, 0x42)));
   BOOST_REQUIRE_EQUAL(success(), queueout_with_data(ETH_OUTPOST_ID, opp::types::ATTESTATION_TYPE_OPERATORS,
                                                     over_general_cap));
} FC_LOG_AND_RETHROW() }

/// WIRE-415: a general row at its cap ships in the same envelope as a schedule lane at its budget, so
/// the general lane moves every epoch.
BOOST_FIXTURE_TEST_CASE(buildenv_ships_a_general_row_at_its_cap_beside_a_full_schedule,
                        sysio_msgch_envlog_tester) { try {
   bootstrap_epoch_config(/*retention=*/200);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   produce_blocks();

   // The schedule budget split between the two schedule rows, each charged its overhead.
   constexpr size_t BATCH_OPERATOR_GROUPS_BYTES = 4 * 1024;
   constexpr size_t OPERATORS_BYTES =
      SCHEDULE_LANE_BYTES - 2 * ATTESTATION_OVERHEAD_BYTES - BATCH_OPERATOR_GROUPS_BYTES;
   BOOST_REQUIRE_EQUAL(success(), queueout_with_data(ETH_OUTPOST_ID, GENERAL_LANE_TYPE,
                                                     std::vector<char>(MAX_GENERAL_ATTESTATION_DATA_BYTES, 0x42)));
   BOOST_REQUIRE_EQUAL(success(), queueout_with_data(ETH_OUTPOST_ID, opp::types::ATTESTATION_TYPE_OPERATORS,
                                                     std::vector<char>(OPERATORS_BYTES, 0x43)));
   BOOST_REQUIRE_EQUAL(success(), queueout_with_data(ETH_OUTPOST_ID,
                                                     opp::types::ATTESTATION_TYPE_BATCH_OPERATOR_GROUPS,
                                                     std::vector<char>(BATCH_OPERATOR_GROUPS_BYTES, 0x44)));
   produce_blocks();

   BOOST_REQUIRE_EQUAL(success(), buildenv(ETH_OUTPOST_ID));
   produce_blocks();

   const auto shipped = shipped_attestations(ETH_OUTPOST_ID);
   BOOST_REQUIRE_EQUAL(shipped.size(), 3u);
   BOOST_REQUIRE_EQUAL(shipped[0].type(), opp::types::ATTESTATION_TYPE_OPERATORS);
   BOOST_REQUIRE_EQUAL(shipped[1].type(), opp::types::ATTESTATION_TYPE_BATCH_OPERATOR_GROUPS);
   BOOST_REQUIRE_EQUAL(shipped[2].type(), GENERAL_LANE_TYPE);
   BOOST_REQUIRE_EQUAL(shipped[2].data().size(), MAX_GENERAL_ATTESTATION_DATA_BYTES);
   BOOST_REQUIRE_EQUAL(0u, count_ready_attestations(ETH_OUTPOST_ID, /*scan_until=*/6));
} FC_LOG_AND_RETHROW() }

/// WIRE-415: an outpost holds at most MAX_QUEUED_ATTESTATIONS general-lane rows; the next one fails its
/// producer's transaction. Schedule rows and other outposts are unaffected, and shipping rows frees
/// exactly that many places.
BOOST_FIXTURE_TEST_CASE(queueout_refuses_general_rows_past_the_queue_cap, sysio_msgch_envlog_tester) { try {
   bootstrap_epoch_config(/*retention=*/200);
   register_outpost(opp::types::CHAIN_KIND_EVM, 31337);
   register_outpost(opp::types::CHAIN_KIND_SVM, 1);
   produce_blocks();

   uint32_t next_index = 0;
   queue_general(ETH_OUTPOST_ID, next_index, MAX_QUEUED_ATTESTATIONS);
   next_index += MAX_QUEUED_ATTESTATIONS;
   BOOST_REQUIRE_EQUAL(MAX_QUEUED_ATTESTATIONS, queued_attestations(ETH_OUTPOST_ID));

   BOOST_REQUIRE_EQUAL(error(QUEUE_FULL_ERROR),
                       queueout_with_data(ETH_OUTPOST_ID, GENERAL_LANE_TYPE, indexed_payload(next_index++)));
   BOOST_REQUIRE_EQUAL(success(), queueout_with_data(ETH_OUTPOST_ID, opp::types::ATTESTATION_TYPE_OPERATORS,
                                                     indexed_payload(next_index++)));
   queue_general(SOL_OUTPOST_ID, next_index++, /*count=*/1);
   BOOST_REQUIRE_EQUAL(MAX_QUEUED_ATTESTATIONS, queued_attestations(ETH_OUTPOST_ID));

   // The OPERATORS row ships first, then MAX_ENVELOPE_ATTESTATIONS - 1 general rows.
   BOOST_REQUIRE_EQUAL(success(), buildenv(ETH_OUTPOST_ID));
   produce_blocks();
   constexpr uint32_t FREED = MAX_ENVELOPE_ATTESTATIONS - 1;
   BOOST_REQUIRE_EQUAL(MAX_QUEUED_ATTESTATIONS - FREED, queued_attestations(ETH_OUTPOST_ID));

   queue_general(ETH_OUTPOST_ID, next_index, FREED);
   next_index += FREED;
   BOOST_REQUIRE_EQUAL(MAX_QUEUED_ATTESTATIONS, queued_attestations(ETH_OUTPOST_ID));
   BOOST_REQUIRE_EQUAL(error(QUEUE_FULL_ERROR),
                       queueout_with_data(ETH_OUTPOST_ID, GENERAL_LANE_TYPE, indexed_payload(next_index++)));
} FC_LOG_AND_RETHROW() }

// queueout carries no ABI-level auth. Without the depot-contract gate, any account could call it
// directly and inject a forged READY attestation that buildenv() then packs into the depot's
// group-signed outbound envelope (a forged DESYNDICATE_LIQ the outpost executes).
// A direct call from a non-depot account must revert at the auth gate, which is the first statement
// in queueout (before any state read), so this holds regardless of epoch-state setup. The authorized
// path (msgch self / epoch / opreg / synd) is covered by the queueout()/buildenv() helpers
// used throughout this suite, which sign as the depot and succeed.
BOOST_FIXTURE_TEST_CASE(queueout_rejects_unauthorized_caller, sysio_msgch_tester) { try {
   std::vector<char> forged(8, 0x7f);
   BOOST_REQUIRE_EXCEPTION(
      push_msgch_action("batchop1"_n, "queueout"_n,
                        {{ "batchop1"_n, config::active_name }},
                        mvo()("chain_code", 999)("attest_type", (uint16_t)7)("data", forged)),
      sysio_assert_message_exception,
      sysio_assert_message_is("queueout: caller not authorized to queue outbound attestations"));
} FC_LOG_AND_RETHROW() }

BOOST_AUTO_TEST_SUITE_END()
