#include <boost/test/unit_test.hpp>

#include <fc/bitutil.hpp>

#include <sysio/chain/block_log.hpp>
#include <sysio/chain/block.hpp>
#include <fstream>
#include <optional>
#include <regex>
#include <set>

using namespace sysio::chain;

struct block_log_extract_fixture {
   block_log_extract_fixture() {
      log.emplace(dir.path());
      log->reset(genesis_state(), signed_block::create_signed_block(signed_block::create_mutable_block({})));
      BOOST_REQUIRE_EQUAL(log->first_block_num(), 1u);
      BOOST_REQUIRE_EQUAL(log->head()->block_num(), 1u);
      for(uint32_t i = 2; i < 13; ++i) {
         add(i);
      }
      BOOST_REQUIRE_EQUAL(log->head()->block_num(), 12u);
   };

   void add(uint32_t index) {
      auto p = signed_block::create_mutable_block({});
      p->previous._hash[0] = fc::endian_reverse_u32(index-1);
      auto sp = signed_block::create_signed_block(std::move(p));
      log->append(sp, sp->calculate_id());
   }

   static void rename_blocks_files(std::filesystem::path dir) {
   // rename blocks files with block number range with those without
   // i.e.   blocks-1-100.index  --> blocks.index
   //        blocks-1-100.log    --> blocks.log
      for (std::filesystem::directory_iterator itr(dir); itr != std::filesystem::directory_iterator{}; ++itr ) {
         auto file_path = itr->path();
         if ( !std::filesystem::is_regular_file( file_path )) continue;
         std::regex block_range_expression("blocks-\\d+-\\d+");
         auto new_path = std::regex_replace(file_path.string(), block_range_expression, "blocks");
         if (new_path != file_path) {
            std::filesystem::rename(file_path, new_path);
         }
      }
   }

   /// Copy the fixture's blocks.log and blocks.index, holding blocks 1-12, into `to`.
   void copy_log_to(const std::filesystem::path& to) const {
      for (const char* name : {"blocks.log", "blocks.index"})
         std::filesystem::copy_file(dir.path() / name, to / name);
   }

   /// Contents of the file at `path`.
   static std::string read_file(const std::filesystem::path& path) {
      std::ifstream file(path, std::ios::binary);
      return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
   }

   /// Check that blocks.log and blocks.index in `blocks_dir` match the fixture's byte for byte.
   void check_unchanged(const std::filesystem::path& blocks_dir) const {
      for (const char* name : {"blocks.log", "blocks.index"})
         BOOST_CHECK_MESSAGE(read_file(blocks_dir / name) == read_file(dir.path() / name), name << " changed");
   }

   /// Check that blocks.log and blocks.index in `blocks_dir` are well formed and hold blocks `first` through `last`.
   static void check_holds(const std::filesystem::path& blocks_dir, uint32_t first, uint32_t last) {
      BOOST_REQUIRE_NO_THROW(block_log::smoke_test(blocks_dir, 1));
      BOOST_CHECK_EQUAL(block_log::extract_first_block_num(blocks_dir), first);
      BOOST_CHECK_EQUAL(std::filesystem::file_size(blocks_dir / "blocks.index"), (last - first + 1) * sizeof(uint64_t));
   }

   /// Check that `out_dir` holds exactly one blocks-<first>-<last> pair per range of `ranges`, each holding its range.
   static void check_ranges(const std::filesystem::path&                      out_dir,
                            const std::vector<std::pair<uint32_t, uint32_t>>& ranges) {
      std::set<std::string> expected;
      for (const auto& [first, last] : ranges) {
         const std::string base = "blocks-" + std::to_string(first) + "-" + std::to_string(last);
         expected.insert(base + ".log");
         expected.insert(base + ".index");
         fc::temp_directory staged;
         std::filesystem::copy_file(out_dir / (base + ".log"), staged.path() / "blocks.log");
         std::filesystem::copy_file(out_dir / (base + ".index"), staged.path() / "blocks.index");
         check_holds(staged.path(), first, last);
      }
      std::set<std::string> found;
      for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(out_dir))
         found.insert(entry.path().filename().string());
      BOOST_CHECK_EQUAL_COLLECTIONS(found.begin(), found.end(), expected.begin(), expected.end());
   }

   genesis_state gs;
   fc::temp_directory dir;
   std::optional<block_log> log;
};

BOOST_AUTO_TEST_SUITE(block_log_extraction_tests)

/** An active log created before interrupted startup has no preamble to read. */
BOOST_AUTO_TEST_CASE(empty_active_log_reports_interrupted_initialization) {
   fc::temp_directory active_dir;
   {
      block_log uninitialized(active_dir.path());
   }
   const auto expected = (active_dir.path() / "blocks.log").generic_string() +
                         " is empty: the launch that created it did not complete startup. "
                         "Rerun once with --delete-all-blocks.";
   BOOST_REQUIRE_EXCEPTION(block_log::extract_chain_context(active_dir.path(), {}), block_log_exception,
                           [&](const auto& ex) { return ex.top_message() == expected; });
}

BOOST_AUTO_TEST_CASE(empty_retained_log_is_rejected) {
   fc::temp_directory active_dir;
   fc::temp_directory retained_dir;
   {
      std::ofstream log(retained_dir.path() / "blocks-3-7.log", std::ios::binary);
   }
   BOOST_CHECK_THROW(block_log::extract_chain_context(active_dir.path(), retained_dir.path()),
                     std::ios_base::failure);
}

BOOST_FIXTURE_TEST_CASE(extract_from_middle, block_log_extract_fixture) try {

   fc::temp_directory output_dir;
   block_num_type start=3, end=7;
   block_log::extract_block_range(dir.path(), output_dir.path(), start, end);
   rename_blocks_files(output_dir.path());
   block_log new_log(output_dir.path());

   auto id = gs.compute_chain_id();
   auto extracted_id = new_log.extract_chain_id(output_dir.path());
   BOOST_REQUIRE(extracted_id.has_value());
   BOOST_REQUIRE_EQUAL(*extracted_id, id);
   BOOST_REQUIRE_EQUAL(new_log.first_block_num(), 3u);
   BOOST_REQUIRE_EQUAL(new_log.head()->block_num(), 7u);


} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(extract_from_start, block_log_extract_fixture) try {

   fc::temp_directory output_dir;
   block_num_type start=1, end=7;
   block_log::extract_block_range(dir.path(), output_dir.path(), start, end);
   rename_blocks_files(output_dir.path());
   block_log new_log(output_dir.path());

   auto id = gs.compute_chain_id();
   auto extracted_id = new_log.extract_chain_id(output_dir.path());
   BOOST_REQUIRE(extracted_id.has_value());
   BOOST_REQUIRE_EQUAL(*extracted_id, id);
   BOOST_REQUIRE_EQUAL(new_log.first_block_num(), 1u);
   BOOST_REQUIRE_EQUAL(new_log.head()->block_num(), 7u);

} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(reextract_from_start, block_log_extract_fixture) try {

   fc::temp_directory output_dir;
   block_num_type start=1, end=9;
   block_log::extract_block_range(dir.path(), output_dir.path(), start, end);
   rename_blocks_files(output_dir.path());
   fc::temp_directory output_dir2;
   end=6;
   block_log::extract_block_range(output_dir.path(), output_dir2.path(), start, end);
   rename_blocks_files(output_dir2.path());
   block_log new_log(output_dir2.path());

   auto id = gs.compute_chain_id();
   auto extracted_id = new_log.extract_chain_id(output_dir2.path());
   BOOST_REQUIRE(extracted_id.has_value());
   BOOST_REQUIRE_EQUAL(*extracted_id, id);
   BOOST_REQUIRE_EQUAL(new_log.first_block_num(), 1u);
   BOOST_REQUIRE_EQUAL(new_log.head()->block_num(), 6u);

} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(extract_to_end, block_log_extract_fixture) try {

   fc::temp_directory output_dir;
   block_num_type start=5, end=std::numeric_limits<block_num_type>::max();
   block_log::extract_block_range(dir.path(), output_dir.path(), start, end);
   rename_blocks_files(output_dir.path());
   block_log new_log(output_dir.path());

   auto id = gs.compute_chain_id();
   auto extracted_id = new_log.extract_chain_id(output_dir.path());
   BOOST_REQUIRE(extracted_id.has_value());
   BOOST_REQUIRE_EQUAL(*extracted_id, id);
   BOOST_REQUIRE_EQUAL(new_log.first_block_num(), 5u);
   BOOST_REQUIRE_EQUAL(new_log.head()->block_num(), 12u);

} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(trim_invalid_range_changes_nothing, block_log_extract_fixture) try {
   using range = std::pair<std::optional<uint32_t>, std::optional<uint32_t>>;
   for (const auto& [first, last] : {range{8, 5}, range{0, 5}, range{std::nullopt, 0}, range{std::nullopt, 13},
                                     range{13, std::nullopt}, range{2, 13}, range{13, 20}}) {
      fc::temp_directory blocks_dir;
      copy_log_to(blocks_dir.path());
      BOOST_CHECK_THROW(block_log::trim_blocklog(blocks_dir.path(), blocks_dir.path() / "old", first, last),
                        block_log_exception);
      check_unchanged(blocks_dir.path());
      BOOST_CHECK(!std::filesystem::exists(blocks_dir.path() / "old"));
   }

   // a log starting above block 1 rejects a first block below its start
   fc::temp_directory blocks_dir;
   copy_log_to(blocks_dir.path());
   block_log::trim_blocklog(blocks_dir.path(), blocks_dir.path() / "old", 5, std::nullopt);
   const std::string trimmed_log = read_file(blocks_dir.path() / "blocks.log");
   const std::string trimmed_index = read_file(blocks_dir.path() / "blocks.index");
   BOOST_CHECK_THROW(block_log::trim_blocklog(blocks_dir.path(), blocks_dir.path() / "old", 3, 10),
                     block_log_exception);
   BOOST_CHECK(read_file(blocks_dir.path() / "blocks.log") == trimmed_log);
   BOOST_CHECK(read_file(blocks_dir.path() / "blocks.index") == trimmed_index);

   // the new files are built in temp_dir, so it must not be the log's own directory
   fc::temp_directory same_dir;
   copy_log_to(same_dir.path());
   BOOST_CHECK_THROW(block_log::trim_blocklog(same_dir.path(), same_dir.path(), 3, std::nullopt), block_log_exception);
   check_unchanged(same_dir.path());
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(trim_keeps_range, block_log_extract_fixture) try {
   struct trim_case {
      std::optional<uint32_t> first, last;
      uint32_t                kept_first, kept_last;
   };
   for (const trim_case& c : {trim_case{3, 9, 3, 9}, trim_case{1, 9, 1, 9}, trim_case{std::nullopt, 9, 1, 9},
                              trim_case{3, 12, 3, 12}, trim_case{3, std::nullopt, 3, 12}, trim_case{12, 12, 12, 12},
                              trim_case{1, 1, 1, 1}}) {
      fc::temp_directory blocks_dir;
      copy_log_to(blocks_dir.path());
      block_log::trim_blocklog(blocks_dir.path(), blocks_dir.path() / "old", c.first, c.last);
      check_holds(blocks_dir.path(), c.kept_first, c.kept_last);
      // a front trim moves the replaced files to the temp directory
      if (c.kept_first > 1) {
         BOOST_CHECK(read_file(blocks_dir.path() / "old" / "old.log") == read_file(dir.path() / "blocks.log"));
         BOOST_CHECK(read_file(blocks_dir.path() / "old" / "old.index") == read_file(dir.path() / "blocks.index"));
      } else {
         BOOST_CHECK(!std::filesystem::exists(blocks_dir.path() / "old"));
      }
   }
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(trim_to_own_endpoints_changes_nothing, block_log_extract_fixture) try {
   using range = std::pair<std::optional<uint32_t>, std::optional<uint32_t>>;
   for (const auto& [first, last] : {range{1, 12}, range{std::nullopt, std::nullopt}, range{1, std::nullopt},
                                     range{std::nullopt, 12}}) {
      fc::temp_directory blocks_dir;
      copy_log_to(blocks_dir.path());
      block_log::trim_blocklog(blocks_dir.path(), blocks_dir.path() / "old", first, last);
      check_unchanged(blocks_dir.path());
      BOOST_CHECK(!std::filesystem::exists(blocks_dir.path() / "old"));
   }
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(extract_writes_one_range, block_log_extract_fixture) try {
   struct extract_case {
      block_num_type start, end, first, last;
   };
   for (const extract_case& c : {extract_case{5, 40, 5, 12}, extract_case{5, 12, 5, 12},
                                 extract_case{5, std::numeric_limits<block_num_type>::max(), 5, 12},
                                 extract_case{1, 40, 1, 12}, extract_case{1, 3, 1, 3}, extract_case{7, 7, 7, 7}}) {
      fc::temp_directory output_dir;
      block_log::extract_block_range(dir.path(), output_dir.path(), c.start, c.end);
      check_ranges(output_dir.path(), {{c.first, c.last}});
   }
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(extract_rejects_unavailable_range, block_log_extract_fixture) try {
   using range = std::pair<block_num_type, block_num_type>;
   for (const auto& [start, end] : {range{9, 5}, range{13, 20}, range{0, 5}}) {
      fc::temp_directory output_dir;
      BOOST_CHECK_THROW(block_log::extract_block_range(dir.path(), output_dir.path() / "out", start, end),
                        block_log_exception);
      BOOST_CHECK(!std::filesystem::exists(output_dir.path() / "out"));
   }
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(split_writes_every_block_once, block_log_extract_fixture) try {
   struct split_case {
      uint32_t                                   stride, source_first;
      std::vector<std::pair<uint32_t, uint32_t>> ranges;
   };
   const uint32_t max_stride = std::numeric_limits<uint32_t>::max();
   for (const split_case& c : {split_case{max_stride, 1, {{1, 12}}},
                               split_case{12, 1, {{1, 12}}},
                               split_case{5, 1, {{1, 5}, {6, 10}, {11, 12}}},
                               split_case{max_stride, 3, {{3, 12}}},
                               split_case{5, 3, {{3, 5}, {6, 10}, {11, 12}}},
                               split_case{4, 3, {{3, 4}, {5, 8}, {9, 12}}}}) {
      fc::temp_directory source_dir, output_dir;
      copy_log_to(source_dir.path());
      if (c.source_first > 1)
         block_log::trim_blocklog(source_dir.path(), source_dir.path() / "old", c.source_first, std::nullopt);
      block_log::split_blocklog(source_dir.path(), output_dir.path() / "split", c.stride);
      check_ranges(output_dir.path() / "split", c.ranges);
   }
} FC_LOG_AND_RETHROW()

BOOST_FIXTURE_TEST_CASE(split_rejects_zero_stride, block_log_extract_fixture) try {
   fc::temp_directory output_dir;
   BOOST_CHECK_THROW(block_log::split_blocklog(dir.path(), output_dir.path() / "split", 0), block_log_exception);
   BOOST_CHECK(!std::filesystem::exists(output_dir.path() / "split"));
} FC_LOG_AND_RETHROW()

BOOST_AUTO_TEST_SUITE_END()
