#include <boost/test/unit_test.hpp>
#include <boost/asio/local/stream_protocol.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/http.hpp>
#include <magic_enum/magic_enum.hpp>

#include <array>
#include <chrono>
#include <future>
#include <limits>
#include <set>
#include <stdexcept>
#include <thread>

#include <fc/filesystem.hpp>
#include <fc/io/json.hpp>
#include <fc/io/raw.hpp>

#include <sysio/chain/abi_serializer.hpp>
#include <sysio/trace_api/abi_data_handler.hpp>
#include <sysio/trace_api/bloom_sidecar.hpp>
#include <sysio/trace_api/request_handler.hpp>
#include <sysio/trace_api/store_provider.hpp>
#include <sysio/trace_api/test_common.hpp>
#include <sysio/trace_api/trace_api_plugin.hpp>

using namespace sysio;
using namespace sysio::trace_api;
using namespace sysio::trace_api::test_common;

namespace {

constexpr auto ok = magic_enum::enum_integer(boost::beast::http::status::ok);
constexpr auto unprocessable_entity = magic_enum::enum_integer(boost::beast::http::status::unprocessable_entity);
constexpr auto oversized_block_error = "trace_block_exceeds_byte_budget";
constexpr auto actions_field = "actions";
constexpr auto transfers_field = "transfers";
constexpr auto block_num_start_field = "block_num_start";
constexpr auto block_num_end_field = "block_num_end";
constexpr auto block_num_field = "block_num";
constexpr auto byte_limit_field = "byte_limit";
constexpr auto global_sequence_field = "global_sequence";
constexpr auto error_field = "error";
constexpr auto error_name_field = "name";
constexpr auto params_field = "params";
constexpr auto return_data_field = "return_data";
const auto token_contract = "sysio.token"_n;
const auto transfer_action = "transfer"_n;

// ---------------------------------------------------------------------------
// Fixture
// ---------------------------------------------------------------------------

struct get_actions_fixture {
   struct mock_logfile_provider {
      mock_logfile_provider(get_actions_fixture& f) : fixture(f) {}

      get_block_t get_block(uint32_t height) {
         fixture.bump_scan_guard();
         auto it = fixture.blocks.find(height);
         if (it == fixture.blocks.end()) return {};
         // pending_blocks is a per-block override for tests that need to exercise
         // the "pending" branch of block_status emission. Default is irreversible.
         const bool irreversible = fixture.pending_blocks.find(height) == fixture.pending_blocks.end();
         return std::make_tuple(data_log_entry{it->second}, irreversible);
      }

      // Stride/slice mapping is a fixture knob so tests can exercise the per-slice bloom skip path with a small
      // stride rather than the production default of 10,000 blocks.
      uint32_t slice_stride() const noexcept { return fixture.mock_slice_stride; }
      // Not noexcept: bump_scan_guard() may throw to break a non-terminating scan (see scan_guard).
      uint32_t slice_number(uint32_t block_num) const { fixture.bump_scan_guard(); return block_num / fixture.mock_slice_stride; }

      // Default: no sidecar -> invalid bloom_reader -> may_contain_* returns true -> caller scans as before.  Tests
      // that want to exercise skipping install a function that returns a valid reader for specific slices.
      bloom_reader get_bloom(uint32_t slice_number) const {
         return fixture.mock_get_bloom(slice_number);
      }

      get_actions_fixture& fixture;
   };

   struct mock_data_handler_provider {
      mock_data_handler_provider(get_actions_fixture& f) : fixture(f) {}

      std::tuple<fc::variant, std::optional<fc::variant>> serialize_to_variant(const action_trace_v0& a) {
         return fixture.mock_data_handler(a);
      }

      // Production shared_provider exposes decode(); the request_handler's
      // get_actions path calls decode() directly so a decode_error field can
      // be surfaced on failure.  The mock builds a decode_result from the
      // tuple returned by mock_data_handler, subject to the page's byte budget.
      abi_data_handler::decode_result decode(const action_trace_v0& a, fc::variant_size_budget& budget,
                                             fc::json_fragments& fragments) {
         auto [params, return_data] = fixture.mock_data_handler(a);
         if (!fixture.mock_serialized_params.empty()) {
            budget.charge(fixture.mock_serialized_params.size(), fc::json_fragments::budget_copies);
            params = fragments.add(fixture.mock_serialized_params);
         }
         if (!params.is_null())
            budget.charge_value(params);
         if (return_data)
            budget.charge_value(*return_data);
         abi_data_handler::decode_result r;
         r.params      = std::move(params);
         r.return_data = std::move(return_data);
         r.status      = r.params.is_null()
                           ? abi_data_handler::decode_status::not_attempted
                           : abi_data_handler::decode_status::ok;
         return r;
      }

      get_actions_fixture& fixture;
   };

   using impl_type = request_handler<mock_logfile_provider, mock_data_handler_provider>;

   explicit get_actions_fixture(size_t page_bytes = max_action_page_bytes)
   : impl(mock_logfile_provider(*this), mock_data_handler_provider(*this),
          [](const std::string& msg){ fc_dlog(fc::logger::default_logger(), "{}", msg); }, page_bytes)
   {}

   struct parsed_page {
      fc::variants actions;
      uint32_t last_block_num;
   };

   /// Decode the wire page for the assertions shared with existing range tests.
   static parsed_page parse_page(actions_result result, const char* field) {
      auto [status, body] = make_actions_response(std::move(result));
      BOOST_REQUIRE_EQUAL(status, ok);
      const auto page = fc::json::from_string(body);
      return {page[field].get_array(), page[block_num_end_field].as<uint32_t>()};
   }

   parsed_page get_actions(const action_query& query) {
      return parse_page(impl.get_actions(query), actions_field);
   }

   parsed_page get_token_transfer_actions(const action_query& query) {
      return parse_page(impl.get_token_transfer_actions(query), transfers_field);
   }

   /// Exercise the request and response paths shared with the registered range routes.
   std::pair<int, fc::variant> get_range_response(action_query query, variant_shape shape) {
      if (shape == variant_shape::slim) {
         query.receiver = query.account = token_contract;
         query.action = transfer_action;
      }
      auto [status, body] = make_actions_response(shape == variant_shape::full ? impl.get_actions(query)
                                                                              : impl.get_token_transfer_actions(query));
      return {status, fc::json::from_string(body)};
   }

   // Default: no ABI decoding — params/return_data absent from result
   std::function<std::tuple<fc::variant, std::optional<fc::variant>>(const action_trace_v0&)>
   mock_data_handler = [](const action_trace_v0&) -> std::tuple<fc::variant, std::optional<fc::variant>> {
      return {};
   };
   std::string mock_serialized_params;

   std::map<uint32_t, block_trace_v0> blocks;
   std::set<uint32_t>                 pending_blocks; // blocks that should report "pending" instead of the default "irreversible"
   uint32_t mock_slice_stride = 10;
   std::function<bloom_reader(uint32_t)> mock_get_bloom = [](uint32_t) { return bloom_reader{}; };

   // Optional runaway-scan guard.  When non-zero, the mock throws once get_block + slice_number have
   // together been called more than this many times.  This turns a scan loop that fails to terminate
   // (e.g. a uint32_t block_num wrapping at UINT32_MAX) into a fast, localized failure instead of a hang
   // that would stall the entire test binary.  Disabled (0) by default so the other tests are unaffected.
   uint64_t scan_guard = 0;
   uint64_t scan_calls = 0;
   void bump_scan_guard() {
      if (scan_guard != 0 && ++scan_calls > scan_guard)
         throw std::runtime_error("get_actions_impl exceeded scan guard -- probable non-terminating scan");
   }

   impl_type impl;
};

// ---------------------------------------------------------------------------
// Builders
// ---------------------------------------------------------------------------

action_trace_v0 make_action(uint64_t seq, chain::name receiver, chain::name account,
                             chain::name act, chain::bytes data = {}) {
   action_trace_v0 a{};
   a.global_sequence = seq;
   a.receiver        = receiver;
   a.account         = account;
   a.action          = act;
   a.data            = std::move(data);
   return a;
}

transaction_trace_v0 make_trx(chain::transaction_id_type id, uint32_t block_num,
                               std::vector<action_trace_v0> actions) {
   transaction_trace_v0 trx;
   trx.id       = id;
   trx.actions  = std::move(actions);
   trx.block_num  = block_num;
   trx.block_time = chain::block_timestamp_type(0);
   return trx;
}

block_trace_v0 make_block(uint32_t num, std::vector<transaction_trace_v0> trxs) {
   block_trace_v0 blk;
   blk.number       = num;
   blk.producer     = "bp.one"_n;
   blk.transactions = std::move(trxs);
   return blk;
}

// Convenience: one action per block, sequential global_sequences
static const chain::transaction_id_type TRX1 =
   "0000000000000000000000000000000000000000000000000000000000000001"_h;
static const chain::transaction_id_type TRX2 =
   "0000000000000000000000000000000000000000000000000000000000000002"_h;
static const chain::transaction_id_type TRX3 =
   "0000000000000000000000000000000000000000000000000000000000000003"_h;

// Build a block whose single transaction carries `count` matching actions with sequential
// global_sequences starting at `first_seq`.  Used by the response-ceiling tests, which need to
// drive the matching-action count above max_actions_per_response.  receiver/account/action default
// to the values matched by the get_token_transfers filter so the same builder feeds both shapes.
block_trace_v0 make_block_with_actions(uint32_t block_num, uint32_t count, uint64_t first_seq,
                                       chain::name receiver = "sysio.token"_n,
                                       chain::name account  = "sysio.token"_n,
                                       chain::name act      = "transfer"_n) {
   std::vector<action_trace_v0> actions;
   actions.reserve(count);
   for (uint32_t i = 0; i < count; ++i)
      actions.push_back(make_action(first_seq + i, receiver, account, act));
   return make_block(block_num, { make_trx(TRX1, block_num, std::move(actions)) });
}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Test suite
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_SUITE(get_actions_tests)

// No blocks in the queried range -> empty result
BOOST_FIXTURE_TEST_CASE(empty_range, get_actions_fixture)
{
   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 10;

   auto r = get_actions(q);

   BOOST_TEST(r.actions.empty());
}

// Filter that matches nothing returns empty result
BOOST_FIXTURE_TEST_CASE(no_matching_filter, get_actions_fixture)
{
   blocks[1] = make_block(1, {
      make_trx(TRX1, 1, { make_action(1, "sysio.token"_n, "sysio.token"_n, "transfer"_n) })
   });

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 1;
   q.receiver        = "alice"_n;  // alice is not a receiver in this block

   auto r = get_actions(q);

   BOOST_TEST(r.actions.empty());
}

// receiver filter: keeps only actions where receiver matches
BOOST_FIXTURE_TEST_CASE(filter_by_receiver, get_actions_fixture)
{
   // Two actions: original transfer (receiver=sysio.token) + inline notification (receiver=bob)
   blocks[1] = make_block(1, {
      make_trx(TRX1, 1, {
         make_action(1, "sysio.token"_n, "sysio.token"_n, "transfer"_n),
         make_action(2, "bob"_n,         "sysio.token"_n, "transfer"_n)
      })
   });

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 1;
   q.receiver        = "sysio.token"_n;

   auto r = get_actions(q);

   BOOST_REQUIRE_EQUAL(r.actions.size(), 1u);
   BOOST_TEST(r.actions[0].get_object()["receiver"].as_string() == "sysio.token");
   BOOST_TEST(r.actions[0].get_object()["global_sequence"].as_uint64() == 1u);
}

// account filter: keeps only actions where account (code) matches
BOOST_FIXTURE_TEST_CASE(filter_by_account, get_actions_fixture)
{
   blocks[1] = make_block(1, {
      make_trx(TRX1, 1, {
         make_action(1, "alice"_n, "sysio.token"_n, "transfer"_n),
         make_action(2, "alice"_n, "mycontract"_n,  "foo"_n)
      })
   });

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 1;
   q.account         = "sysio.token"_n;

   auto r = get_actions(q);

   BOOST_REQUIRE_EQUAL(r.actions.size(), 1u);
   BOOST_TEST(r.actions[0].get_object()["account"].as_string() == "sysio.token");
   BOOST_TEST(r.actions[0].get_object()["global_sequence"].as_uint64() == 1u);
}

// action name filter: keeps only the named action
BOOST_FIXTURE_TEST_CASE(filter_by_action_name, get_actions_fixture)
{
   blocks[1] = make_block(1, {
      make_trx(TRX1, 1, {
         make_action(1, "sysio.token"_n, "sysio.token"_n, "transfer"_n),
         make_action(2, "sysio"_n,       "sysio"_n,       "newaccount"_n)
      })
   });

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 1;
   q.action          = "transfer"_n;

   auto r = get_actions(q);

   BOOST_REQUIRE_EQUAL(r.actions.size(), 1u);
   BOOST_TEST(r.actions[0].get_object()["name"].as_string() == "transfer");
}

// Actions are returned across multiple blocks; missing blocks in the log are skipped
BOOST_FIXTURE_TEST_CASE(multi_block_scan, get_actions_fixture)
{
   blocks[1] = make_block(1, { make_trx(TRX1, 1, { make_action(1, "a"_n, "tok"_n, "transfer"_n) }) });
   blocks[2] = make_block(2, { make_trx(TRX2, 2, { make_action(2, "a"_n, "tok"_n, "transfer"_n) }) });
   // block 3 is missing (gap in trace log)
   blocks[4] = make_block(4, { make_trx(TRX3, 4, { make_action(3, "a"_n, "tok"_n, "transfer"_n) }) });

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 5;

   auto r = get_actions(q);

   BOOST_REQUIRE_EQUAL(r.actions.size(), 3u);
   BOOST_TEST(r.actions[0].get_object()["block_num"].as<uint32_t>() == 1u);
   BOOST_TEST(r.actions[1].get_object()["block_num"].as<uint32_t>() == 2u);
   BOOST_TEST(r.actions[2].get_object()["block_num"].as<uint32_t>() == 4u);
}

// Per-trx cpu / net totals are emitted on every action variant in the full
// (get_actions) shape, alongside trx_id / block_num / block_time /
// producer_block_id, so callers can attribute resource usage to the parent
// transaction without a separate lookup.  Deliberately distinct from
// action-level cpu_usage_us / net_usage which are per-action and in different
// units (action net_usage is bytes; trx net_usage_words is ceil/8).
BOOST_FIXTURE_TEST_CASE(emits_trx_resource_totals_in_full_shape, get_actions_fixture)
{
   transaction_trace_v0 trx = make_trx(TRX1, 1, {
      make_action(1, "sysio.token"_n, "sysio.token"_n, "transfer"_n),
      make_action(2, "bob"_n,         "sysio.token"_n, "transfer"_n)
   });
   trx.cpu_usage_us    = 1234;
   trx.net_usage_words = fc::unsigned_int{56};
   blocks[1] = make_block(1, { std::move(trx) });

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 1;

   auto r = get_actions(q);

   BOOST_REQUIRE_EQUAL(r.actions.size(), 2u);
   for (const auto& a : r.actions) {
      const auto& obj = a.get_object();
      BOOST_TEST(obj["trx_cpu_usage_us"].as<uint32_t>()    == 1234u);
      BOOST_TEST(obj["trx_net_usage_words"].as<uint32_t>() == 56u);
   }
}

// Slim (get_token_transfers) omits all resource fields - both action-level
// cpu_usage_us / net_usage and the trx-level totals.  Per-trx context
// (trx_id, block_num, etc.) still appears so transfers can be located in the
// chain.
BOOST_FIXTURE_TEST_CASE(slim_shape_omits_trx_resource_totals, get_actions_fixture)
{
   transaction_trace_v0 trx = make_trx(TRX1, 1, {
      make_action(1, "sysio.token"_n, "sysio.token"_n, "transfer"_n)
   });
   trx.cpu_usage_us    = 1234;
   trx.net_usage_words = fc::unsigned_int{56};
   blocks[1] = make_block(1, { std::move(trx) });

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 1;
   q.receiver        = "sysio.token"_n;
   q.account         = "sysio.token"_n;
   q.action          = "transfer"_n;

   auto r = get_token_transfer_actions(q);

   BOOST_REQUIRE_EQUAL(r.actions.size(), 1u);
   const auto& obj = r.actions[0].get_object();
   BOOST_TEST(obj.contains("trx_id"));
   BOOST_TEST(!obj.contains("trx_cpu_usage_us"));
   BOOST_TEST(!obj.contains("trx_net_usage_words"));
   BOOST_TEST(!obj.contains("cpu_usage_us"));
   BOOST_TEST(!obj.contains("net_usage"));
}

// Every action carries a block_status mirroring get_block's "status" field, sourced from the same
// data log tuple so trace_api remains the single source of truth for "is this action's block final."
// Both shapes (full / slim) emit it: an exchange consuming get_token_transfers needs finality just
// as much as a general consumer of get_actions. Operators that want only-irreversible responses can
// run nodeop in irreversible mode -- every block returned will then carry "irreversible".
BOOST_FIXTURE_TEST_CASE(emits_block_status_per_action, get_actions_fixture)
{
   blocks[1] = make_block(1, { make_trx(TRX1, 1, { make_action(1, "a"_n, "tok"_n, "transfer"_n) }) });
   blocks[2] = make_block(2, { make_trx(TRX2, 2, { make_action(2, "a"_n, "tok"_n, "transfer"_n) }) });
   pending_blocks.insert(2); // block 1 irreversible, block 2 still pending

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 2;

   auto r_full = get_actions(q);
   BOOST_REQUIRE_EQUAL(r_full.actions.size(), 2u);
   BOOST_TEST(r_full.actions[0].get_object()["block_status"].as_string() == "irreversible");
   BOOST_TEST(r_full.actions[1].get_object()["block_status"].as_string() == "pending");

   q.receiver = "a"_n;
   q.account  = "tok"_n;
   q.action   = "transfer"_n;
   auto r_slim = get_token_transfer_actions(q);
   BOOST_REQUIRE_EQUAL(r_slim.actions.size(), 2u);
   BOOST_TEST(r_slim.actions[0].get_object()["block_status"].as_string() == "irreversible");
   BOOST_TEST(r_slim.actions[1].get_object()["block_status"].as_string() == "pending");
}

// ABI-decoded params are included in the result when the data handler returns them
BOOST_FIXTURE_TEST_CASE(abi_decoded_params_included, get_actions_fixture)
{
   blocks[1] = make_block(1, {
      make_trx(TRX1, 1, {
         make_action(1, "sysio.token"_n, "sysio.token"_n, "transfer"_n, {0x01, 0x02})
      })
   });

   mock_data_handler = [](const action_trace_v0&) -> std::tuple<fc::variant, std::optional<fc::variant>> {
      return { fc::mutable_variant_object()("amount", 100), std::nullopt };
   };

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 1;

   auto r = get_actions(q);

   BOOST_REQUIRE_EQUAL(r.actions.size(), 1u);
   const auto& obj = r.actions[0].get_object();
   BOOST_REQUIRE(obj.contains("params"));
   BOOST_TEST(obj["params"].get_object()["amount"].as<int>() == 100);
   BOOST_TEST(!obj.contains("return_data"));
}

// When the data handler returns null, no params field is emitted
BOOST_FIXTURE_TEST_CASE(no_params_when_handler_returns_null, get_actions_fixture)
{
   blocks[1] = make_block(1, {
      make_trx(TRX1, 1, { make_action(1, "alice"_n, "contract"_n, "foo"_n, {static_cast<char>(0xAB)}) })
   });

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 1;

   auto r = get_actions(q);

   BOOST_REQUIRE_EQUAL(r.actions.size(), 1u);
   const auto& obj = r.actions[0].get_object();
   BOOST_TEST(!obj.contains("params"));
   BOOST_TEST(obj["data"].as_string() == "ab");  // raw hex always present
}

// Verifies the receiver+account+action filter used by get_token_transfers:
// exactly one result per transfer (the original; notification copy is excluded)
BOOST_FIXTURE_TEST_CASE(token_transfer_filter_excludes_notifications, get_actions_fixture)
{
   blocks[1] = make_block(1, {
      make_trx(TRX1, 1, {
         make_action(1, "sysio.token"_n, "sysio.token"_n, "transfer"_n),  // original
         make_action(2, "bob"_n,         "sysio.token"_n, "transfer"_n)   // inline notification
      })
   });

   // This is the filter preset used by POST /v1/trace_api/get_token_transfers
   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 1;
   q.receiver        = "sysio.token"_n;
   q.account         = "sysio.token"_n;
   q.action          = "transfer"_n;

   auto r = get_actions(q);

   BOOST_REQUIRE_EQUAL(r.actions.size(), 1u);
   BOOST_TEST(r.actions[0].get_object()["global_sequence"].as_uint64() == 1u);
   BOOST_TEST(r.actions[0].get_object()["receiver"].as_string() == "sysio.token");
}

// Actions within a transaction are returned sorted by global_sequence (execution order),
// not the schedule order in which the chain stored them.  The divergence matters when
// an action queues both an inline AND a require_recipient notification — notifications
// execute before inlines, so the inline's global_sequence is higher than later-scheduled
// notifications'.  Sorting gives clients a consistent execution view matching what
// chain_plugin's push_transaction does and what the legacy get_block response returned.
BOOST_FIXTURE_TEST_CASE(actions_sorted_by_global_sequence, get_actions_fixture)
{
   blocks[1] = make_block(1, {
      make_trx(TRX1, 1, {
         make_action(5, "a"_n, "tok"_n, "transfer"_n),  // schedule order: 5
         make_action(1, "a"_n, "tok"_n, "transfer"_n),  // schedule order: 1
         make_action(3, "a"_n, "tok"_n, "transfer"_n)   // schedule order: 3
      })
   });

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 1;

   auto r = get_actions(q);

   BOOST_REQUIRE_EQUAL(r.actions.size(), 3u);
   BOOST_TEST(r.actions[0].get_object()["global_sequence"].as_uint64() == 1u);
   BOOST_TEST(r.actions[1].get_object()["global_sequence"].as_uint64() == 3u);
   BOOST_TEST(r.actions[2].get_object()["global_sequence"].as_uint64() == 5u);
}

// Realistic scenario exercising top-level actions, notifications (receiver != account),
// inline actions triggered by a notification handler, and the inline's own notifications.
//
// Scenario: alice transfers 1 SYS to bob.contract via sysio.token::transfer.
//   bob.contract has a notif handler that fires an inline logger::log action.
//   logger::log has an audit account notification handler.
//
// Expected global_sequence order (chain-assigned, monotonic):
//   100: sysio.token::transfer     (receiver=sysio.token, account=sysio.token)  <- original
//   101: sysio.token::transfer     (receiver=alice,       account=sysio.token)  <- notif to sender
//   102: sysio.token::transfer     (receiver=bob.contract,account=sysio.token)  <- notif to recipient
//   103: logger::log               (receiver=logger,      account=logger)       <- inline from 102
//   104: logger::log               (receiver=audit,       account=logger)       <- notif from 103
BOOST_FIXTURE_TEST_CASE(complex_inline_and_notification_ordering, get_actions_fixture)
{
   blocks[1] = make_block(1, {
      make_trx(TRX1, 1, {
         make_action(100, "sysio.token"_n,  "sysio.token"_n, "transfer"_n),
         make_action(101, "alice"_n,        "sysio.token"_n, "transfer"_n),
         make_action(102, "bob.contract"_n, "sysio.token"_n, "transfer"_n),
         make_action(103, "logger"_n,       "logger"_n,      "log"_n),
         make_action(104, "audit"_n,        "logger"_n,      "log"_n)
      })
   });

   // No filter: all 5 actions in global_sequence order.
   {
      action_query q;
      q.block_num_start = 1;
      q.block_num_end   = 1;

      auto r = get_actions(q);

      BOOST_REQUIRE_EQUAL(r.actions.size(), 5u);
      BOOST_TEST(r.actions[0].get_object()["global_sequence"].as_uint64() == 100u);
      BOOST_TEST(r.actions[1].get_object()["global_sequence"].as_uint64() == 101u);
      BOOST_TEST(r.actions[2].get_object()["global_sequence"].as_uint64() == 102u);
      BOOST_TEST(r.actions[3].get_object()["global_sequence"].as_uint64() == 103u);
      BOOST_TEST(r.actions[4].get_object()["global_sequence"].as_uint64() == 104u);
   }

   // receiver=sysio.token: only the original execution; notifications to alice/bob excluded.
   {
      action_query q;
      q.block_num_start = 1;
      q.block_num_end   = 1;
      q.receiver        = "sysio.token"_n;

      auto r = get_actions(q);

      BOOST_REQUIRE_EQUAL(r.actions.size(), 1u);
      BOOST_TEST(r.actions[0].get_object()["global_sequence"].as_uint64() == 100u);
      BOOST_TEST(r.actions[0].get_object()["receiver"].as_string() == "sysio.token");
   }

   // account=sysio.token: original + both notifications (3 rows), ordered by global_seq.
   {
      action_query q;
      q.block_num_start = 1;
      q.block_num_end   = 1;
      q.account         = "sysio.token"_n;

      auto r = get_actions(q);

      BOOST_REQUIRE_EQUAL(r.actions.size(), 3u);
      BOOST_TEST(r.actions[0].get_object()["global_sequence"].as_uint64() == 100u);
      BOOST_TEST(r.actions[1].get_object()["global_sequence"].as_uint64() == 101u);
      BOOST_TEST(r.actions[2].get_object()["global_sequence"].as_uint64() == 102u);
      BOOST_TEST(r.actions[0].get_object()["receiver"].as_string() == "sysio.token");
      BOOST_TEST(r.actions[1].get_object()["receiver"].as_string() == "alice");
      BOOST_TEST(r.actions[2].get_object()["receiver"].as_string() == "bob.contract");
   }

   // account=logger: the inline from bob.contract's notif handler + its notification to audit.
   {
      action_query q;
      q.block_num_start = 1;
      q.block_num_end   = 1;
      q.account         = "logger"_n;

      auto r = get_actions(q);

      BOOST_REQUIRE_EQUAL(r.actions.size(), 2u);
      BOOST_TEST(r.actions[0].get_object()["global_sequence"].as_uint64() == 103u);
      BOOST_TEST(r.actions[1].get_object()["global_sequence"].as_uint64() == 104u);
      BOOST_TEST(r.actions[0].get_object()["receiver"].as_string() == "logger");
      BOOST_TEST(r.actions[1].get_object()["receiver"].as_string() == "audit");
   }

   // receiver=bob.contract + action=transfer: exactly the one notification to the recipient.
   {
      action_query q;
      q.block_num_start = 1;
      q.block_num_end   = 1;
      q.receiver        = "bob.contract"_n;
      q.action          = "transfer"_n;

      auto r = get_actions(q);

      BOOST_REQUIRE_EQUAL(r.actions.size(), 1u);
      BOOST_TEST(r.actions[0].get_object()["global_sequence"].as_uint64() == 102u);
   }
}

// Per-slice bloom skip: a valid bloom that does not contain the queried receiver causes get_actions_impl to advance
// past the entire slice without scanning any of its blocks.  The fixture observes "no scan" by having get_block
// return a single well-known action in every block; if the scan ran, the result would include that action.
BOOST_FIXTURE_TEST_CASE(bloom_skips_entire_slice_when_receiver_absent, get_actions_fixture) {
   fc::temp_directory tempdir;

   // Three slices of 10 blocks each; populate every block so a non-skipped scan would always find the single action.
   mock_slice_stride = 10;
   for (uint32_t n = 1; n < 30; ++n) {
      blocks[n] = make_block(n, { make_trx(TRX1, n, { make_action(n, "alice"_n, "alice"_n, "transfer"_n) }) });
   }

   // Build bloom sidecars for slices 0, 1, 2.  Slice 1 is the only one that contains alice; slices 0 and 2 have no
   // receivers at all (empty blooms -> every probe misses).
   auto bloom_for = [&tempdir](std::size_t idx, bool with_alice) {
      bloom_builder b;
      if (with_alice) {
         action_trace_v0 a{};
         a.receiver = "alice"_n;
         a.account  = "alice"_n;
         a.action   = "transfer"_n;
         b.add_action(a);
      }
      const auto path = tempdir.path() / ("bloom_slice_" + std::to_string(idx) + ".log");
      b.finalize_and_write(path);
      return path;
   };
   const auto slice0_path = bloom_for(0, /*with_alice=*/false);
   const auto slice1_path = bloom_for(1, /*with_alice=*/true);
   const auto slice2_path = bloom_for(2, /*with_alice=*/false);

   mock_get_bloom = [slice0_path, slice1_path, slice2_path](uint32_t slice) -> bloom_reader {
      switch (slice) {
         case 0: return bloom_reader{slice0_path};
         case 1: return bloom_reader{slice1_path};
         case 2: return bloom_reader{slice2_path};
         default: return bloom_reader{};
      }
   };

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 29;
   q.receiver        = "alice"_n;

   auto r = get_actions(q);

   // All hits come from slice 1 (blocks 10..19).  Slices 0 and 2 were bloom-skipped without any get_block call.
   BOOST_REQUIRE_EQUAL(r.actions.size(), 10u);
   for (const auto& a : r.actions) {
      const auto block_num = a.get_object()["block_num"].as_uint64();
      BOOST_TEST(block_num >= 10u);
      BOOST_TEST(block_num <= 19u);
   }
}

// Sanity check that a query with no filter cannot bloom-skip: even if the mock would return an empty bloom for
// every slice, we still scan because there's nothing to probe against.  Without this behaviour callers would see
// empty results on unfiltered queries once sidecars exist.
BOOST_FIXTURE_TEST_CASE(bloom_not_consulted_when_no_filter, get_actions_fixture) {
   mock_slice_stride = 10;
   for (uint32_t n = 1; n < 15; ++n) {
      blocks[n] = make_block(n, { make_trx(TRX1, n, { make_action(n, "alice"_n, "alice"_n, "transfer"_n) }) });
   }
   // If the handler ever calls get_bloom under this configuration, fail loudly.
   mock_get_bloom = [](uint32_t) -> bloom_reader {
      BOOST_FAIL("get_bloom should not be called when no filter is set");
      return bloom_reader{};
   };

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 14;
   auto r = get_actions(q);
   BOOST_CHECK_EQUAL(r.actions.size(), 14u);
}

// Regression: block_num_end defaults to (and the HTTP layer accepts) UINT32_MAX, which is unvalidated
// client input.  The scan loop drove a uint32_t counter, so once block_num reached UINT32_MAX the
// ++block_num wrapped back to 0 and the loop ran forever, re-scanning the whole range on every wrap.  A
// single request with a high block_num_start and the default end was enough to hang the API thread.  A
// 64-bit loop counter terminates correctly.  scan_guard turns a re-introduced wrap into a fast failure.
BOOST_FIXTURE_TEST_CASE(scan_terminates_at_uint32_max_end, get_actions_fixture)
{
   constexpr uint32_t max_block = std::numeric_limits<uint32_t>::max();
   blocks[max_block] = make_block(max_block, {
      make_trx(TRX1, max_block, { make_action(1, "a"_n, "tok"_n, "transfer"_n) })
   });

   scan_guard = 1000; // far above the 3-block range below; trips fast if the counter wraps.

   action_query q;
   q.block_num_start = max_block - 2; // only blocks [max-2, max] are in range
   q.block_num_end   = max_block;     // the value that used to wrap the uint32_t counter

   auto r = get_actions(q);

   BOOST_REQUIRE_EQUAL(r.actions.size(), 1u);
   BOOST_TEST(r.actions[0].get_object()["block_num"].as<uint32_t>() == max_block);
}

// Regression for the per-slice bloom skip-jump near the top of the range.  slice_last was computed as
// (slice+1)*stride - 1 in uint32_t; for block_num near UINT32_MAX, (slice+1)*stride overflows and wraps
// to a small value, so std::min(slice_last, end) drove block_num *backwards* and the scan looped forever.
// Computing the jump in 64-bit keeps it monotonic.  An empty-but-valid bloom makes every slice
// skip-eligible, so the very first iteration exercises the jump from the top of the range.
BOOST_FIXTURE_TEST_CASE(bloom_skip_jump_terminates_near_uint32_max, get_actions_fixture)
{
   fc::temp_directory tempdir;
   mock_slice_stride = 10;

   // Empty bloom: valid() is true, every receiver probe misses -> every slice is skip-eligible.
   bloom_builder b;
   const auto bloom_path = tempdir.path() / "empty_bloom.log";
   b.finalize_and_write(bloom_path);
   mock_get_bloom = [bloom_path](uint32_t) -> bloom_reader { return bloom_reader{bloom_path}; };

   scan_guard = 1000; // trips fast if the slice jump sends block_num backwards and re-scans.

   action_query q;
   q.block_num_start = std::numeric_limits<uint32_t>::max() - 5;
   q.block_num_end   = std::numeric_limits<uint32_t>::max();
   q.receiver        = "alice"_n; // skip_eligible == true

   // The bloom misses every slice, so nothing is scanned; the scan must still terminate.
   auto r = get_actions(q);
   BOOST_TEST(r.actions.empty());
}

// The composite (receiver, action) bloom can skip a slice even when the receiver alone is present:
// alice exists in every slice, but only slice 1 ever pairs her with "transfer".  A (receiver, action)
// query must therefore skip slices 0 and 2 on the composite probe.
BOOST_FIXTURE_TEST_CASE(bloom_skips_slice_on_recv_action_composite, get_actions_fixture) {
   fc::temp_directory tempdir;

   mock_slice_stride = 10;
   for (uint32_t n = 1; n < 30; ++n) {
      const chain::name act = (n >= 10 && n < 20) ? "transfer"_n : "other"_n;
      blocks[n] = make_block(n, { make_trx(TRX1, n, { make_action(n, "alice"_n, "alice"_n, act) }) });
   }

   auto bloom_for = [&tempdir](std::size_t idx, chain::name action) {
      bloom_builder b;
      action_trace_v0 a{};
      a.receiver = "alice"_n;
      a.account  = "alice"_n;
      a.action   = action;
      b.add_action(a);
      const auto path = tempdir.path() / ("bloom_ra_slice_" + std::to_string(idx) + ".log");
      b.finalize_and_write(path);
      return path;
   };
   const auto slice0_path = bloom_for(0, "other"_n);
   const auto slice1_path = bloom_for(1, "transfer"_n);
   const auto slice2_path = bloom_for(2, "other"_n);

   mock_get_bloom = [slice0_path, slice1_path, slice2_path](uint32_t slice) -> bloom_reader {
      switch (slice) {
         case 0: return bloom_reader{slice0_path};
         case 1: return bloom_reader{slice1_path};
         case 2: return bloom_reader{slice2_path};
         default: return bloom_reader{};
      }
   };

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 29;
   q.receiver        = "alice"_n;
   q.action          = "transfer"_n;

   auto r = get_actions(q);

   // The receiver probe passes everywhere (alice is in every slice's bloom); only the composite
   // probe can rule slices 0 and 2 out.  All hits must come from slice 1 (blocks 10..19).
   BOOST_REQUIRE_EQUAL(r.actions.size(), 10u);
   for (const auto& a : r.actions) {
      const auto block_num = a.get_object()["block_num"].as_uint64();
      BOOST_TEST(block_num >= 10u);
      BOOST_TEST(block_num <= 19u);
   }
}

// ---------------------------------------------------------------------------
// HTTP-layer helpers (free functions shared with trace_api_plugin.cpp handlers)
// ---------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(parse_query_block_range_rejects_oversized_values) {
   constexpr uint64_t too_big = uint64_t{std::numeric_limits<uint32_t>::max()} + 1;
   // Present fields parse; absent fields keep their defaults.
   {
      action_query q;
      parse_query_block_range(fc::mutable_variant_object()("block_num_start", 100)("block_num_end", 200), q);
      BOOST_TEST(q.block_num_start == 100u);
      BOOST_TEST(q.block_num_end == 200u);
   }
   {
      action_query q;
      parse_query_block_range(fc::mutable_variant_object()("block_num_start", 100), q);
      BOOST_TEST(q.block_num_start == 100u);
      BOOST_TEST(q.block_num_end == std::numeric_limits<uint32_t>::max());
   }
   {
      action_query q;
      parse_query_block_range(fc::mutable_variant_object(), q);
      BOOST_TEST(q.block_num_start == 0u);
      BOOST_TEST(q.block_num_end == std::numeric_limits<uint32_t>::max());
   }
   // Boundary: exactly uint32 max is accepted.
   {
      action_query q;
      parse_query_block_range(
         fc::mutable_variant_object()("block_num_end", uint64_t{std::numeric_limits<uint32_t>::max()}), q);
      BOOST_TEST(q.block_num_end == std::numeric_limits<uint32_t>::max());
   }
   // 2^32 used to wrap to block 0 via as<uint32_t>(); it must throw (handler turns this into a 400).
   {
      action_query q;
      BOOST_CHECK_THROW(parse_query_block_range(fc::mutable_variant_object()("block_num_start", too_big), q),
                        fc::exception);
   }
   // Mixed oversized start with small end would have bypassed the start <= end validation after
   // truncation (2^32 -> 0); it must throw instead of silently passing.
   {
      action_query q;
      BOOST_CHECK_THROW(
         parse_query_block_range(fc::mutable_variant_object()("block_num_start", too_big)("block_num_end", 5), q),
         fc::exception);
   }
   // Negative values are rejected, not wrapped.
   {
      action_query q;
      BOOST_CHECK_THROW(parse_query_block_range(fc::mutable_variant_object()("block_num_start", -1), q),
                        fc::exception);
   }
}

BOOST_AUTO_TEST_CASE(canonical_default_mirrors_single_filter) {
   // receiver only -> account mirrored
   {
      action_query q;
      q.receiver = "alice"_n;
      apply_canonical_default(q, /*include_notifications=*/false);
      BOOST_REQUIRE(q.account);
      BOOST_TEST(*q.account == "alice"_n);
   }
   // account only -> receiver mirrored
   {
      action_query q;
      q.account = "dex"_n;
      apply_canonical_default(q, /*include_notifications=*/false);
      BOOST_REQUIRE(q.receiver);
      BOOST_TEST(*q.receiver == "dex"_n);
   }
   // both set -> untouched
   {
      action_query q;
      q.receiver = "alice"_n;
      q.account  = "dex"_n;
      apply_canonical_default(q, /*include_notifications=*/false);
      BOOST_TEST(*q.receiver == "alice"_n);
      BOOST_TEST(*q.account  == "dex"_n);
   }
   // neither set -> untouched
   {
      action_query q;
      apply_canonical_default(q, /*include_notifications=*/false);
      BOOST_CHECK(!q.receiver);
      BOOST_CHECK(!q.account);
   }
   // include_notifications opts out of mirroring entirely
   {
      action_query q;
      q.receiver = "alice"_n;
      apply_canonical_default(q, /*include_notifications=*/true);
      BOOST_CHECK(!q.account);
   }
}

BOOST_AUTO_TEST_CASE(clamp_query_range_bounds_span) {
   // Within range: untouched.
   {
      action_query q;
      q.block_num_start = 100;
      q.block_num_end   = 150;
      clamp_query_range(q, 1000);
      BOOST_TEST(q.block_num_end == 150u);
   }
   // Over range: clamped to start + range - 1.
   {
      action_query q;
      q.block_num_start = 100;
      q.block_num_end   = std::numeric_limits<uint32_t>::max();
      clamp_query_range(q, 1000);
      BOOST_TEST(q.block_num_end == 1099u);
   }
   // Near the top of the uint32 range: 64-bit math keeps end at the requested value instead of wrapping.
   {
      action_query q;
      q.block_num_start = std::numeric_limits<uint32_t>::max() - 2;
      q.block_num_end   = std::numeric_limits<uint32_t>::max();
      clamp_query_range(q, 1000);
      BOOST_TEST(q.block_num_end == std::numeric_limits<uint32_t>::max());
   }
}

BOOST_AUTO_TEST_CASE(clamp_query_end_to_recorded_bounds_scan) {
   // Recorded watermark inside the window: end pulled back to it.
   {
      action_query q;
      q.block_num_start = 100;
      q.block_num_end   = 1099;
      clamp_query_end_to_recorded(q, /*last_recorded=*/500);
      BOOST_TEST(q.block_num_end == 500u);
   }
   // Watermark beyond the window: untouched.
   {
      action_query q;
      q.block_num_start = 100;
      q.block_num_end   = 1099;
      clamp_query_end_to_recorded(q, /*last_recorded=*/5000);
      BOOST_TEST(q.block_num_end == 1099u);
   }
   // Nothing recorded in the window yet: collapses to just below start so resume-at-end+1 retries.
   {
      action_query q;
      q.block_num_start = 100;
      q.block_num_end   = 1099;
      clamp_query_end_to_recorded(q, /*last_recorded=*/50);
      BOOST_TEST(q.block_num_end == 99u);
   }
   // Degenerate start == 0 with an empty store: end pinned at 0 (no uint32 underflow).
   {
      action_query q;
      q.block_num_start = 0;
      q.block_num_end   = 999;
      clamp_query_end_to_recorded(q, /*last_recorded=*/0);
      BOOST_TEST(q.block_num_end == 0u);
   }
}

// ---------------------------------------------------------------------------
// Response cardinality ceiling (max_actions_per_response)
// ---------------------------------------------------------------------------
// The block window bounds how many blocks are scanned; max_actions_per_response bounds how many
// matching actions are materialized from that window, so a broad query cannot build an unbounded
// response.  The scan stops at a block boundary once the ceiling is reached: the last block is
// returned in full (never partial) and last_block_num reports it, so a client resumes at
// last_block_num + 1 without skipping or duplicating an action.

// Under the ceiling the whole requested window is reported as scanned -- including trailing blocks
// that held no data -- so a resuming client advances past them instead of re-scanning.
BOOST_FIXTURE_TEST_CASE(under_ceiling_reports_requested_end, get_actions_fixture)
{
   blocks[1] = make_block(1, { make_trx(TRX1, 1, { make_action(1, "a"_n, "tok"_n, "transfer"_n) }) });
   blocks[2] = make_block(2, { make_trx(TRX2, 2, { make_action(2, "a"_n, "tok"_n, "transfer"_n) }) });

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 5;   // blocks 3..5 hold no data

   auto r = get_actions(q);

   BOOST_REQUIRE_EQUAL(r.actions.size(), 2u);
   BOOST_TEST(r.last_block_num == 5u);
}

// Crossing the ceiling across several blocks stops the scan at a block boundary: the result holds a
// whole number of blocks, overshoots the ceiling by less than one block, and last_block_num is below
// the requested end.
BOOST_FIXTURE_TEST_CASE(ceiling_truncates_at_block_boundary, get_actions_fixture)
{
   constexpr uint32_t per_block = 1000;
   const uint32_t stop_block   = (max_actions_per_response + per_block - 1) / per_block;
   const uint32_t total_blocks = stop_block + 5;

   uint64_t seq = 1;
   for (uint32_t b = 1; b <= total_blocks; ++b, seq += per_block)
      blocks[b] = make_block_with_actions(b, per_block, seq);

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = total_blocks;

   auto r = get_actions(q);

   BOOST_TEST(r.actions.size() >= static_cast<size_t>(max_actions_per_response));
   BOOST_TEST(r.actions.size() <  static_cast<size_t>(max_actions_per_response) + per_block);
   BOOST_REQUIRE_EQUAL(r.actions.size(), static_cast<size_t>(per_block) * stop_block);
   BOOST_TEST(r.last_block_num == stop_block);
   BOOST_TEST(r.last_block_num <  q.block_num_end);

   // No action from beyond the reported boundary leaked into the result.
   for (const auto& a : r.actions) {
      const uint32_t bn = a.get_object()["block_num"].as<uint32_t>();
      BOOST_TEST(bn >= 1u);
      BOOST_TEST(bn <= r.last_block_num);
   }
}

// A single block whose matching actions exceed the ceiling is still returned in full (forward
// progress -- the client never gets stuck unable to page past it), and the scan stops there rather
// than spilling into later blocks.
BOOST_FIXTURE_TEST_CASE(single_block_over_ceiling_returns_full_block, get_actions_fixture)
{
   const uint32_t count = max_actions_per_response + 500;
   blocks[1] = make_block_with_actions(1, count, 1);
   blocks[2] = make_block_with_actions(2, 10, uint64_t{count} + 1);  // must not be scanned

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = 2;

   auto r = get_actions(q);

   BOOST_REQUIRE_EQUAL(r.actions.size(), static_cast<size_t>(count));
   BOOST_TEST(r.last_block_num == 1u);
   for (const auto& a : r.actions)
      BOOST_TEST(a.get_object()["block_num"].as<uint32_t>() == 1u);
}

// Resuming from last_block_num + 1 after a truncation yields the remaining actions with no gap and
// no duplicate: the two pages together cover the full global_sequence range exactly once.
BOOST_FIXTURE_TEST_CASE(resume_after_ceiling_has_no_gap_or_duplicate, get_actions_fixture)
{
   constexpr uint32_t per_block  = 1000;
   const uint32_t stop_block     = (max_actions_per_response + per_block - 1) / per_block;
   const uint32_t total_blocks   = stop_block + 3;
   const uint64_t total_actions  = static_cast<uint64_t>(per_block) * total_blocks;

   uint64_t seq = 1;
   for (uint32_t b = 1; b <= total_blocks; ++b, seq += per_block)
      blocks[b] = make_block_with_actions(b, per_block, seq);

   action_query q1;
   q1.block_num_start = 1;
   q1.block_num_end   = total_blocks;
   auto r1 = get_actions(q1);
   BOOST_TEST(r1.last_block_num < total_blocks);    // first page truncated

   action_query q2;
   q2.block_num_start = r1.last_block_num + 1;
   q2.block_num_end   = total_blocks;
   auto r2 = get_actions(q2);
   BOOST_TEST(r2.last_block_num == total_blocks);    // remaining fits in one page

   std::set<uint64_t> seqs;
   for (const auto& a : r1.actions) seqs.insert(a.get_object()["global_sequence"].as_uint64());
   for (const auto& a : r2.actions) seqs.insert(a.get_object()["global_sequence"].as_uint64());

   // No duplicates across pages, and the union is the contiguous full set [1, total_actions].
   BOOST_REQUIRE_EQUAL(r1.actions.size() + r2.actions.size(), static_cast<size_t>(total_actions));
   BOOST_REQUIRE_EQUAL(seqs.size(), static_cast<size_t>(total_actions));
   BOOST_TEST(*seqs.begin()  == 1u);
   BOOST_TEST(*seqs.rbegin() == total_actions);
}

// get_token_transfers funnels through the same get_actions_impl, so the ceiling applies to the slim
// shape identically.
BOOST_FIXTURE_TEST_CASE(ceiling_applies_to_token_transfers, get_actions_fixture)
{
   constexpr uint32_t per_block = 1000;
   const uint32_t stop_block   = (max_actions_per_response + per_block - 1) / per_block;
   const uint32_t total_blocks = stop_block + 2;

   uint64_t seq = 1;
   for (uint32_t b = 1; b <= total_blocks; ++b, seq += per_block)
      blocks[b] = make_block_with_actions(b, per_block, seq);  // receiver==account==sysio.token, transfer

   action_query q;
   q.block_num_start = 1;
   q.block_num_end   = total_blocks;
   q.receiver        = "sysio.token"_n;
   q.account         = "sysio.token"_n;
   q.action          = "transfer"_n;

   auto r = get_token_transfer_actions(q);

   BOOST_TEST(r.actions.size() >= static_cast<size_t>(max_actions_per_response));
   BOOST_TEST(r.actions.size() <  static_cast<size_t>(max_actions_per_response) + per_block);
   BOOST_TEST(r.last_block_num == stop_block);
   BOOST_TEST(r.last_block_num <  q.block_num_end);
}

/// A byte-limited page rolls back all tentative results from the next block.
BOOST_AUTO_TEST_CASE(byte_budget_preserves_block_pagination)
{
   constexpr uint32_t first_block = 20;
   constexpr uint32_t middle_block = 21;
   constexpr uint32_t last_block = 22;
   get_actions_fixture baseline;
   baseline.blocks[first_block] = make_block_with_actions(first_block, 1, 1);
   baseline.blocks[middle_block] = make_block_with_actions(middle_block, 2, 2);
   baseline.blocks[last_block] = make_block_with_actions(last_block, 1, 4);

   for (const auto shape : {variant_shape::full, variant_shape::slim}) {
      const auto* field = shape == variant_shape::full ? actions_field : transfers_field;
      action_query middle_query{.block_num_start = middle_block, .block_num_end = middle_block};
      const auto [status, response] = baseline.get_range_response(middle_query, shape);
      BOOST_REQUIRE_EQUAL(status, ok);
      const auto& actions = response[field].get_array();
      BOOST_REQUIRE_EQUAL(actions.size(), 2u);

      // These fixtures have no raw payload; the two complete variants and the envelope exactly fill a page.
      fc::variant_size_budget measured(max_action_page_bytes);
      measured.charge(action_page_envelope_bytes);
      for (const auto& action : actions)
         measured.charge_value(action);
      const auto limit = max_action_page_bytes - measured.remaining();

      get_actions_fixture limited(limit);
      limited.blocks = baseline.blocks;
      action_query query{.block_num_start = first_block, .block_num_end = last_block};
      std::vector<uint64_t> sequences;
      for (const auto expected_end : {first_block, middle_block, last_block}) {
         const auto [page_status, page] = limited.get_range_response(query, shape);
         BOOST_REQUIRE_EQUAL(page_status, ok);
         BOOST_TEST(page[block_num_start_field].as_uint64() == query.block_num_start);
         BOOST_REQUIRE_EQUAL(page[block_num_end_field].as_uint64(), expected_end);
         for (const auto& action : page[field].get_array())
            sequences.push_back(action[global_sequence_field].as_uint64());
         query.block_num_start = expected_end + 1;
      }
      const std::vector<uint64_t> expected{1, 2, 3, 4};
      BOOST_TEST(sequences == expected, boost::test_tools::per_element());

      get_actions_fixture one_byte_short(limit - 1);
      one_byte_short.blocks = baseline.blocks;
      const auto [error_status, error] = one_byte_short.get_range_response(middle_query, shape);
      BOOST_REQUIRE_EQUAL(error_status, unprocessable_entity);
      BOOST_TEST(error[block_num_field].as_uint64() == middle_block);
      BOOST_TEST(error[byte_limit_field].as_uint64() == limit - 1);
   }
}

/// An oversized action or return payload is refused before decode, and the same handler can serve the next request.
BOOST_AUTO_TEST_CASE(byte_budget_rejects_oversized_block_and_recovers)
{
   constexpr size_t limit = 16 * 1024;
   constexpr uint32_t oversized_block = 2;
   constexpr uint32_t normal_block = 3;
   constexpr uint64_t oversized_sequence = 2;

   for (const auto shape : {variant_shape::full, variant_shape::slim}) {
      const auto* field = shape == variant_shape::full ? actions_field : transfers_field;
      for (bool oversized_return : {false, true}) {
         get_actions_fixture fixture(limit);
         fixture.blocks[oversized_block] = make_block_with_actions(oversized_block, 2, 1);
         fixture.blocks[normal_block] = make_block_with_actions(normal_block, 1, 3);
         auto& oversized = fixture.blocks[oversized_block].transactions.front().actions.back();
         auto& payload = oversized_return ? oversized.return_value : oversized.data;
         payload.resize(limit / 3); // Raw bytes fit, while raw bytes plus their hex copies overflow.

         std::vector<uint64_t> decoded_sequences;
         fixture.mock_data_handler = [&](const action_trace_v0& action) {
            decoded_sequences.push_back(action.global_sequence);
            return std::tuple<fc::variant, std::optional<fc::variant>>{};
         };
         // Start before the oversized block to cover a fully scanned block with zero matches.
         action_query query{.block_num_start = oversized_block - 1, .block_num_end = normal_block};
         const auto [status, error] = fixture.get_range_response(query, shape);
         BOOST_REQUIRE_EQUAL(status, unprocessable_entity);
         BOOST_TEST(error[error_field][error_name_field].as_string() == oversized_block_error);
         BOOST_TEST(error[block_num_field].as_uint64() == oversized_block);
         BOOST_TEST(error[byte_limit_field].as_uint64() == limit);
         BOOST_TEST(!error.get_object().contains(block_num_end_field));
         BOOST_REQUIRE_EQUAL(decoded_sequences.size(), 1u);
         BOOST_TEST(decoded_sequences.front() < oversized_sequence);

         query.block_num_start = normal_block;
         const auto [normal_status, normal] = fixture.get_range_response(query, shape);
         BOOST_REQUIRE_EQUAL(normal_status, ok);
         BOOST_TEST(normal[block_num_end_field].as_uint64() == normal_block);
         const auto& actions = normal[field].get_array();
         BOOST_REQUIRE_EQUAL(actions.size(), 1u);
         BOOST_TEST(actions.front()[global_sequence_field].as_uint64() == 3u);
         BOOST_REQUIRE_EQUAL(decoded_sequences.size(), 2u);
      }
   }
}

/// Escaped decoded output can exceed the byte allowance even with no raw action or return payload.
BOOST_AUTO_TEST_CASE(byte_budget_includes_decoded_output_and_json_escaping)
{
   constexpr size_t limit = 16 * 1024;
   constexpr size_t decoded_size = limit / 4;
   for (const auto shape : {variant_shape::full, variant_shape::slim}) {
      get_actions_fixture fixture(limit);
      fixture.blocks[1] = make_block_with_actions(1, 1, 1);
      for (char decoded_byte : {'x', '\x01'}) {
         fixture.mock_data_handler = [decoded_byte](const action_trace_v0&) {
            return std::tuple<fc::variant, std::optional<fc::variant>>{
               fc::variant(), fc::variant(std::string(decoded_size, decoded_byte))};
         };
         const auto [status, response] =
            fixture.get_range_response(action_query{.block_num_start = 1, .block_num_end = 1}, shape);
         BOOST_TEST(status == (decoded_byte == 'x' ? ok : unprocessable_entity));
      }
   }
}

/// Serialized fragments already in a page reduce the allowance for its next block.
BOOST_AUTO_TEST_CASE(byte_budget_counts_serialized_fragments_across_blocks)
{
   constexpr size_t limit = 64 * 1024;
   constexpr size_t memo_bytes = 20 * 1024;
   constexpr auto memo_field = "memo";
   constexpr uint32_t first_block = 1;
   constexpr uint32_t second_block = 2;
   const std::string memo(memo_bytes, 'x');
   const auto fragment = fc::json::to_string(fc::variant(fc::mutable_variant_object()(memo_field, memo)),
                                             fc::json::yield_function_t{});

   for (const auto shape : {variant_shape::full, variant_shape::slim}) {
      auto* field = shape == variant_shape::full ? actions_field : transfers_field;
      get_actions_fixture fixture(limit);
      fixture.mock_serialized_params = fragment;
      fixture.blocks[first_block] = make_block_with_actions(first_block, 1, first_block);
      fixture.blocks[second_block] = make_block_with_actions(second_block, 1, second_block);

      action_query query{.block_num_start = first_block, .block_num_end = second_block};
      for (const auto expected_end : {first_block, second_block}) {
         const auto [status, page] = fixture.get_range_response(query, shape);
         BOOST_REQUIRE_EQUAL(status, ok);
         BOOST_REQUIRE_EQUAL(page[block_num_end_field].as_uint64(), expected_end);
         const auto& actions = page[field].get_array();
         BOOST_REQUIRE_EQUAL(actions.size(), 1u);
         BOOST_TEST(actions.front()[global_sequence_field].as_uint64() == expected_end);
         BOOST_TEST(actions.front()[params_field][memo_field].get_string().size() == memo.size());
         query.block_num_start = expected_end + 1;
      }
   }
}

/// Exercise both raw HTTP routes, including Protobuf field types and recovery after a budget rejection.
BOOST_AUTO_TEST_CASE(range_routes_recover_after_byte_budget_rejection)
{
   namespace http = boost::beast::http;
   namespace asio = boost::asio;
   using namespace std::chrono_literals;
   constexpr uint32_t first_block = 1;
   constexpr uint32_t oversized_block = 2;
   constexpr uint32_t last_block = 3;
   constexpr uint32_t slice_stride = 10'000;
   constexpr size_t compression_stride = 64 * 1024;
   constexpr size_t oversized_memo_bytes = max_action_page_bytes / 48;
   constexpr int http_version = 11;
   constexpr auto message_type = "protobuf::test.Transfer";
   constexpr auto receipt_type = "receipt";
   constexpr auto memo_field = "memo";
   constexpr auto amount_field = "amount";
   constexpr auto ratio_field = "ratio";
   constexpr auto receipt_code_field = "code";
   constexpr auto receipt_value_field = "value";
   constexpr auto memo_value = "quotes \" and backslash \\ and newline \n";
   constexpr auto large_amount = "9007199254740993";
   constexpr double ratio = 1.25;

   chain::abi_def abi;
   abi.version = "sysio::abi/1.3";
   abi.actions.emplace_back(chain::action_def{transfer_action, message_type, ""});
   abi.structs.emplace_back(chain::struct_def{receipt_type, "", {
      {receipt_code_field, "uint8"}, {receipt_value_field, message_type}}});
   abi.action_results.value.emplace_back(chain::action_result_def{transfer_action, receipt_type});
   abi.protobuf_types.value = R"({"file":[{"name":"transfer.proto","package":"test","syntax":"proto3",
      "messageType":[{"name":"Transfer","field":[{"name":"memo","number":1,"type":"TYPE_STRING"},
      {"name":"amount","number":2,"type":"TYPE_UINT64"},{"name":"ratio","number":3,"type":"TYPE_DOUBLE"}]}]}]})";
   const auto yield = chain::abi_serializer::create_depth_yield_function();
   chain::abi_serializer serializer(abi, yield);
   const fc::variant payload(fc::mutable_variant_object()
      (memo_field, memo_value)(amount_field, large_amount)(ratio_field, ratio));
   const auto protobuf_data = serializer.variant_to_binary(message_type, payload, yield);
   const auto nested_return = serializer.variant_to_binary(receipt_type, fc::mutable_variant_object()
      (receipt_code_field, 1)(receipt_value_field, payload), yield);

   fc::temp_directory directory;
   const auto trace_dir = directory.path() / "traces";
   const auto socket_path = directory.path() / "trace.sock";
   {
      store_provider store(trace_dir, slice_stride, {}, {}, compression_stride);
      store.append_abi(first_block, token_contract, 0, fc::raw::pack(abi));
      for (auto number : {first_block, oversized_block, last_block}) {
         auto block = make_block_with_actions(number, 1, number);
         auto& action = block.transactions.front().actions.front();
         if (number == oversized_block) {
            action.data = serializer.variant_to_binary(message_type,
               fc::mutable_variant_object()(memo_field, std::string(oversized_memo_bytes, 'x')), yield);
         } else {
            action.data = protobuf_data;
            action.return_value = nested_return;
         }
         store.append(block);
      }
      store.append_lib(last_block);
   }

   appbase::scoped_app app;
   const std::array args{"trace-test", "--data-dir", directory.path().c_str(), "--config-dir", directory.path().c_str(),
                         "--http-server-address", "", "--unix-socket-path", socket_path.c_str()};
   BOOST_REQUIRE(app->initialize<trace_api_rpc_plugin>(args.size(), const_cast<char**>(args.data())));
   std::promise<void> listening;
   auto ready = listening.get_future();
   bool ready_sent = false;
   std::thread app_thread([&] {
      try {
         app->startup();
         app->executor().set_main_thread_id();
         app->executor().post(appbase::priority::low, appbase::exec_queue::read_write, [&] {
            ready_sent = true;
            listening.set_value();
         });
         app->exec();
      } catch (...) {
         if (!ready_sent)
            listening.set_exception(std::current_exception());
      }
   });
   auto shutdown = fc::make_scoped_exit([&] {
      app->quit();
      app_thread.join();
   });
   BOOST_REQUIRE(ready.wait_for(10s) == std::future_status::ready);
   ready.get();

   const auto request_page = [&](const char* route, uint32_t start) {
      asio::io_context io;
      asio::local::stream_protocol::socket socket(io);
      socket.connect(asio::local::stream_protocol::endpoint(socket_path.string()));
      http::request<http::string_body> request{http::verb::post, route, http_version};
      request.body() = fc::json::to_string(fc::mutable_variant_object()
         (block_num_start_field, start)(block_num_end_field, last_block), fc::time_point::maximum());
      request.prepare_payload();
      http::write(socket, request);
      http::response<http::string_body> response;
      boost::beast::flat_buffer buffer;
      std::optional<boost::system::error_code> read_error;
      http::async_read(socket, buffer, response, [&](boost::system::error_code error, size_t) {
         read_error = error;
      });
      io.run_for(10s);
      if (!read_error) {
         socket.cancel();
         io.restart();
         io.run();
         BOOST_FAIL("Timed out waiting for a Trace API response");
      }
      BOOST_REQUIRE_MESSAGE(!*read_error, read_error->message());
      BOOST_TEST(response[http::field::content_type] == "application/json");
      BOOST_TEST(response.body().size() <= max_action_page_bytes);
      return std::pair{response.result(), fc::json::from_string(response.body())};
   };

   constexpr std::array routes{
      std::pair{"/v1/trace_api/get_actions", actions_field},
      std::pair{"/v1/trace_api/get_token_transfers", transfers_field}
   };
   for (const auto& [route, field] : routes) {
      const auto [first_status, first] = request_page(route, first_block);
      BOOST_REQUIRE(first_status == http::status::ok);
      BOOST_TEST(first[block_num_end_field].as_uint64() == first_block);
      const auto& first_actions = first[field].get_array();
      BOOST_REQUIRE_EQUAL(first_actions.size(), 1u);
      const auto& action = first_actions.front();
      const auto check_payload = [&](const fc::variant& value) {
         BOOST_REQUIRE(value.is_object());
         BOOST_TEST(value[memo_field].as_string() == memo_value);
         BOOST_REQUIRE(value[amount_field].is_string());
         BOOST_TEST(value[amount_field].as_string() == large_amount);
         BOOST_REQUIRE(value[ratio_field].is_string());
         BOOST_TEST(value[ratio_field].as_string() == fc::variant(ratio).as_string());
      };
      check_payload(action[params_field]);
      BOOST_REQUIRE(action[return_data_field].is_object());
      BOOST_TEST(action[return_data_field][receipt_code_field].as_uint64() == 1u);
      check_payload(action[return_data_field][receipt_value_field]);
      BOOST_TEST(action["data"].as_string() == fc::to_hex(protobuf_data.data(), protobuf_data.size()));
      BOOST_TEST(action["return_value"].as_string() == fc::to_hex(nested_return.data(), nested_return.size()));

      const auto [rejection_status, rejection] = request_page(route, oversized_block);
      BOOST_REQUIRE(rejection_status == http::status::unprocessable_entity);
      BOOST_TEST(rejection[error_field][error_name_field].as_string() == oversized_block_error);
      BOOST_TEST(rejection[block_num_field].as_uint64() == oversized_block);
      BOOST_TEST(rejection[byte_limit_field].as_uint64() == max_action_page_bytes);

      const auto [normal_status, normal] = request_page(route, last_block);
      BOOST_REQUIRE(normal_status == http::status::ok);
      BOOST_TEST(normal[block_num_end_field].as_uint64() == last_block);
      const auto& actions = normal[field].get_array();
      BOOST_REQUIRE_EQUAL(actions.size(), 1u);
      BOOST_TEST(actions.front()[global_sequence_field].as_uint64() == 3u);
      check_payload(actions.front()[params_field]);
   }
}

BOOST_AUTO_TEST_SUITE_END()
