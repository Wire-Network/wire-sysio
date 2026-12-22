/**
 * @file test_block_metrics.cpp
 * @brief Unit tests for the block metrics in `sysio::metrics::catalog_type` (suite `prometheus_block_metrics`).
 */

#include <boost/test/unit_test.hpp>

#include <string>
#include <vector>

#include "../src/metrics.hpp"
#include "report_value.hpp"

using namespace sysio;
using sysio::metrics::catalog_type;

namespace {

using block_time_metrics = producer_plugin::block_time_metrics;

/// Checks the time series of one block set in @p report, `produced` or `speculative`, against the sums of @p blocks.
/// @param blocks_series the set's block count series
void check_block_set(const std::string& report, const std::string& set, const std::string& blocks_series,
                     const std::vector<block_time_metrics>& blocks) {
   block_time_metrics sum;
   for (const block_time_metrics& b : blocks) {
      sum.block_total_time += b.block_total_time;
      sum.block_idle_time += b.block_idle_time;
      sum.num_success_trx += b.num_success_trx;
      sum.success_trx_time += b.success_trx_time;
      sum.num_fail_trx += b.num_fail_trx;
      sum.fail_trx_time += b.fail_trx_time;
      sum.num_transient_trx += b.num_transient_trx;
      sum.transient_trx_time += b.transient_trx_time;
      sum.block_other_time += b.block_other_time;
   }
   const std::string suffix = "_" + set + "_block";
   BOOST_TEST_CONTEXT("block set " << set) {
      BOOST_CHECK_EQUAL(series_value(report, blocks_series), blocks.size());
      BOOST_CHECK_EQUAL(series_value(report, "nodeop_total_time_us" + suffix), sum.block_total_time.count());
      BOOST_CHECK_EQUAL(series_value(report, "nodeop_idle_time_us" + suffix), sum.block_idle_time.count());
      BOOST_CHECK_EQUAL(series_value(report, "nodeop_num_success_trx" + suffix), sum.num_success_trx);
      BOOST_CHECK_EQUAL(series_value(report, "nodeop_success_trx_time_us" + suffix), sum.success_trx_time.count());
      BOOST_CHECK_EQUAL(series_value(report, "nodeop_num_failed_trx" + suffix), sum.num_fail_trx);
      BOOST_CHECK_EQUAL(series_value(report, "nodeop_fail_trx_time_us" + suffix), sum.fail_trx_time.count());
      BOOST_CHECK_EQUAL(series_value(report, "nodeop_num_transient_trx" + suffix), sum.num_transient_trx);
      BOOST_CHECK_EQUAL(series_value(report, "nodeop_transient_trx_time_us" + suffix),
                        sum.transient_trx_time.count());
      BOOST_CHECK_EQUAL(series_value(report, "nodeop_other_time_us" + suffix), sum.block_other_time.count());
   }
}

void check_produced_set(const std::string& report, const std::vector<block_time_metrics>& blocks) {
   check_block_set(report, "produced", "nodeop_blocks_produced", blocks);
}

void check_speculative_set(const std::string& report, const std::vector<block_time_metrics>& blocks) {
   check_block_set(report, "speculative", "nodeop_blocks_speculative_num", blocks);
}

} // namespace

BOOST_AUTO_TEST_SUITE(prometheus_block_metrics)

// A produced block updates the produced series and the block height gauges; an aborted speculative block after it
// updates only the speculative series and the current block number.
BOOST_AUTO_TEST_CASE(produced_then_aborted_block_update_their_own_series) {
   const chain::produced_block_metrics contents{.subjective_bill_account_size_total = 7,
                                                .trxs_produced_total                = 3,
                                                .cpu_usage                          = fc::microseconds(300),
                                                .total_elapsed_time                 = fc::microseconds(250),
                                                .total_time                         = fc::microseconds(400),
                                                .net_usage_bytes                    = 512,
                                                .last_irreversible                  = 90,
                                                .head_block_num                     = 100};
   const block_time_metrics produced{.block_producer     = chain::name("alice"),
                                     .block_num          = 100,
                                     .block_total_time   = fc::microseconds(500),
                                     .block_idle_time    = fc::microseconds(50),
                                     .num_success_trx    = 3,
                                     .success_trx_time   = fc::microseconds(200),
                                     .num_fail_trx       = 1,
                                     .fail_trx_time      = fc::microseconds(20),
                                     .num_transient_trx  = 2,
                                     .transient_trx_time = fc::microseconds(30),
                                     .block_other_time   = fc::microseconds(40)};
   const block_time_metrics aborted{.block_producer     = chain::name("bob"),
                                    .block_num          = 101,
                                    .block_total_time   = fc::microseconds(600),
                                    .block_idle_time    = fc::microseconds(70),
                                    .num_success_trx    = 2,
                                    .success_trx_time   = fc::microseconds(150),
                                    .num_fail_trx       = 4,
                                    .fail_trx_time      = fc::microseconds(80),
                                    .num_transient_trx  = 1,
                                    .transient_trx_time = fc::microseconds(10),
                                    .block_other_time   = fc::microseconds(25)};

   catalog_type cat;
   cat.update(contents);
   cat.update(cat.produced_metrics, produced);
   std::string out = cat.report();
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_block_num"), 100);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_head_block_num"), 100);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_last_irreversible"), 90);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_trxs_produced_total"), 3);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_subjective_bill_account_size_total"), 7);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_produced_elapsed_us_total"), 250);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_produced_us_total"), 400);
   check_produced_set(out, {produced});
   check_speculative_set(out, {});

   cat.update(cat.speculative_metrics, aborted);
   out = cat.report();
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_block_num"), 101);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_head_block_num"), 100);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_last_irreversible"), 90);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_trxs_produced_total"), 3);
   check_produced_set(out, {produced});
   check_speculative_set(out, {aborted});

   cat.update(cat.speculative_metrics, aborted);
   cat.update(cat.produced_metrics, produced);
   out = cat.report();
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_block_num"), 100);
   check_produced_set(out, {produced, produced});
   check_speculative_set(out, {aborted, aborted});
}

// Block net usage is exported in bytes for produced and incoming blocks, alongside cpu usage in microseconds.
BOOST_AUTO_TEST_CASE(net_usage_exported_in_bytes) {
   catalog_type cat;
   cat.update(chain::produced_block_metrics{.cpu_usage = fc::microseconds(300), .net_usage_bytes = 512});
   cat.update(chain::incoming_block_metrics{.cpu_usage = fc::microseconds(700), .net_usage_bytes = 1024});
   std::string out = cat.report();
   BOOST_CHECK(out.find("# HELP nodeop_net_usage_bytes_total total net usage in bytes for blocks\n") !=
               std::string::npos);
   BOOST_CHECK(out.find("nodeop_net_usage_us") == std::string::npos);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_net_usage_bytes_total{block_type=\"produced\"}"), 512);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_net_usage_bytes_total{block_type=\"incoming\"}"), 1024);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_cpu_usage_us_total{block_type=\"produced\"}"), 300);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_cpu_usage_us_total{block_type=\"incoming\"}"), 700);

   cat.update(chain::incoming_block_metrics{.cpu_usage = fc::microseconds(100), .net_usage_bytes = 2048});
   out = cat.report();
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_net_usage_bytes_total{block_type=\"produced\"}"), 512);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_net_usage_bytes_total{block_type=\"incoming\"}"), 3072);
   BOOST_CHECK_EQUAL(series_value(out, "nodeop_cpu_usage_us_total{block_type=\"incoming\"}"), 800);
}

BOOST_AUTO_TEST_SUITE_END()
