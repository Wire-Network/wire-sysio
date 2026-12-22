#include "blocklog_actions.hpp"
#include <sysio/chain/abi_serializer.hpp>
#include <sysio/chain/block_log.hpp>
#include <sysio/chain/config.hpp>
#include <sysio/chain/fork_database.hpp>
#include <memory>
#include <optional>

#include <fc/bitutil.hpp>
#include <fc/filesystem.hpp>
#include <fc/io/json.hpp>
#include <fc/variant.hpp>

#include <boost/exception/diagnostic_information.hpp>
#include <boost/program_options.hpp>

#include <chrono>

#ifndef _WIN32
#define FOPEN(p, m) fopen(p, m)
#else
#define CAT(s1, s2) s1##s2
#define PREL(s) CAT(L, s)
#define FOPEN(p, m) _wfopen(p, PREL(m))
#endif

using namespace sysio::chain;
namespace bpo = boost::program_options;
using bpo::options_description;
using bpo::variables_map;

struct report_time {
   report_time(std::string desc)
       : _start(std::chrono::high_resolution_clock::now()), _desc(desc) {
   }

   void report() {
      const auto duration = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::high_resolution_clock::now() - _start).count() / 1000;
      ilog("sys-util - {} took {} msec", _desc, duration);
   }

   const std::chrono::high_resolution_clock::time_point _start;
   const std::string _desc;
};


void blocklog_actions::setup(CLI::App& app) {
   // callback helper with error code handling
   auto err_guard = [this](int (blocklog_actions::*fun)()) {
      try {
         initialize();
         int rc = (this->*fun)();
         if(rc) throw(CLI::RuntimeError(rc));
      } catch(...) {
         print_exception();
         throw(CLI::RuntimeError(-1));
      }
   };

   // main command
   auto* sub = app.add_subcommand("block-log", "Blocklog utility");
   sub->require_subcommand();
   sub->fallthrough();

   // fallthrough options
   sub->add_option("--blocks-dir", opt->blocks_dir, "The location of the blocks directory (absolute path or relative to the current directory).");

   // subcommand - print log
   auto* print_log = sub->add_subcommand("print-log", "Print the blocks of blocks.log and the fork database as JSON")->callback([err_guard]() { err_guard(&blocklog_actions::read_log); });
   print_log->add_option("--output-file,-o", opt->output_file, "The file to write the output to (absolute or relative path).  If not specified then output is to stdout.");
   print_log->add_option("--first,-f", opt->first_block, "The first block number to print.");
   print_log->add_option("--last,-l", opt->last_block, "The last block number to print.");
   print_log->add_flag("--no-pretty-print", opt->no_pretty_print, "Do not pretty print the output.  Useful if piping to jq to improve performance.");
   print_log->add_flag("--as-json-array", opt->as_json_array, "Print out json blocks wrapped in json array (otherwise the output is free-standing json objects).");

   std::map<std::string, print_from_t> print_from_map{
      {"both",      print_from_t::both     },
      {"block_log", print_from_t::block_log},
      {"fork_db",   print_from_t::fork_db  }
   };
   //add_option, not add_flag: a flag only accepts its value in --print-from=<value> form, silently
   // rejecting the conventional "--print-from <value>" spelling
   print_log
      ->add_option("--print-from", opt->print_from,
                   "Whether to print blocks from the block log, fork database, or both. Default is both.")
      ->transform(CLI::CheckedTransformer(print_from_map, CLI::ignore_case));

   // subcommand - make index
   auto* make_index = sub->add_subcommand("make-index", "Create blocks.index from blocks.log in 'blocks-dir', writing it to <blocks-dir>/blocks.index unless 'output-file' is given.")->callback([err_guard]() { err_guard(&blocklog_actions::make_index); });
   make_index->add_option("--output-file,-o", opt->output_file, "The file to write the index to (absolute or relative path).  If not specified then the index is written to <blocks-dir>/blocks.index.");

   // subcommand - trim blocklog
   auto* trim_blocklog = sub->add_subcommand("trim-blocklog", "Trim blocks.log and blocks.index in 'blocks-dir' to blocks 'first' through 'last'. Must give both 'first' and 'last'.")->callback([err_guard]() { err_guard(&blocklog_actions::trim_blocklog); });
   trim_blocklog->add_option("--first,-f", opt->first_block, "The first block number to keep, or 0 to keep the log's first block.")->required();
   trim_blocklog->add_option("--last,-l", opt->last_block, "The last block number to keep, or 4294967295 to keep the log's last block.")->required();

   // subcommand - extract blocks
   auto* extract_blocks = sub->add_subcommand("extract-blocks", "Extract blocks 'first' through 'last' of blocks.log in 'blocks-dir' to a block log and index in 'output-dir'. Must give both 'first' and 'last'.")->callback([err_guard]() { err_guard(&blocklog_actions::extract_blocks); });
   extract_blocks->add_option("--first,-f", opt->first_block, "The first block number to extract; it must be in the log.")->required();
   extract_blocks->add_option("--last,-l", opt->last_block, "The last block number to extract; a block past the end of the log extracts through the log's last block.")->required();
   extract_blocks->add_option("--output-dir", opt->output_dir, "The output directory for the block log extracted from blocks-dir.")->required();

   // subcommand - split blocks
   auto* split_blocks = sub->add_subcommand("split-blocks", "Split the blocks.log based on the stride and store the result in the specified 'output-dir'.")->callback([err_guard]() { err_guard(&blocklog_actions::split_blocks); });
   split_blocks->add_option("--blocks-dir", opt->blocks_dir, "The location of the blocks directory (absolute path or relative to the current directory).");
   split_blocks->add_option("--output-dir", opt->output_dir, "The output directory for the split block log.")->required();
   split_blocks->add_option("--stride", opt->stride, "The number of blocks to split into each file.")->required();

   // subcommand - merge blocks
   auto* merge_blocks = sub->add_subcommand("merge-blocks", "Merge block log files in 'blocks-dir' with the file pattern 'blocks-\\d+-\\d+.[log,index]' to 'output-dir' whenever possible."
          "The files in 'blocks-dir' will be kept without change.")->callback([err_guard]() { err_guard(&blocklog_actions::merge_blocks); });
   merge_blocks->add_option("--blocks-dir", opt->blocks_dir, "The location of the blocks directory (absolute path or relative to the current directory).");
   merge_blocks->add_option("--output-dir", opt->output_dir, "The output directory for the merged block log.")->required();

   // subcommand - smoke test
   sub->add_subcommand("smoke-test", "Quick test that blocks.log and blocks.index are well formed and agree with each other.")->callback([err_guard]() { err_guard(&blocklog_actions::smoke_test); });

   // subcommand - vacuum
   sub->add_subcommand("vacuum", "Vacuum a pruned blocks.log in to an un-pruned blocks.log")->callback([err_guard]() { err_guard(&blocklog_actions::do_vacuum); });

   // subcommand - genesis
   auto* genesis = sub->add_subcommand("genesis", "Extract genesis_state from blocks.log as JSON")->callback([err_guard]() { err_guard(&blocklog_actions::do_genesis); });
   genesis->add_option("--output-file,-o", opt->output_file, "The file to write the output to (absolute or relative path).  If not specified then output is to stdout.");
}

void blocklog_actions::initialize() {
   try {
      std::filesystem::path bld = opt->blocks_dir;
      if(bld.is_relative())
         opt->blocks_dir = (std::filesystem::current_path() / bld).string();
      else
         opt->blocks_dir = bld.string();

      if(!opt->output_file.empty()) {
         bld = opt->output_file;
         if(bld.is_relative())
            opt->output_file = (std::filesystem::current_path() / bld).string();
         else
            opt->output_file = bld.string();
      }

      //if the log is pruned, keep it that way by passing in a config with a large block pruning value. There is otherwise no
      // way to tell block_log "keep the current non/pruneness of the log"
      if(block_log::is_pruned_log(opt->blocks_dir))
         opt->blog_conf = prune_blocklog_config { .prune_blocks = UINT32_MAX };
   }
   FC_LOG_AND_RETHROW()
}

int blocklog_actions::make_index() {
   const std::filesystem::path blocks_dir = opt->blocks_dir;
   std::filesystem::path out_file = blocks_dir / "blocks.index";
   const std::filesystem::path block_file = blocks_dir / "blocks.log";
   if(!opt->output_file.empty()) out_file = opt->output_file;

   report_time rt("making index");
   const auto log_level = fc::logger::default_logger().get_log_level();
   fc::logger::default_logger().set_log_level(fc::log_level::debug);
   block_log::construct_index(block_file.generic_string(), out_file.generic_string());
   fc::logger::default_logger().set_log_level(log_level);
   rt.report();

   return 0;
}

int blocklog_actions::trim_blocklog() {
   report_time rt("trimming blocklog");
   // --first 0 and --last 4294967295 keep that end of the log
   const std::optional<uint32_t> first =
      opt->first_block == 0 ? std::nullopt : std::optional<uint32_t>(opt->first_block);
   const std::optional<uint32_t> last =
      opt->last_block == std::numeric_limits<uint32_t>::max() ? std::nullopt : std::optional<uint32_t>(opt->last_block);
   block_log::trim_blocklog(opt->blocks_dir, std::filesystem::path(opt->blocks_dir) / "old", first, last);
   rt.report();
   return 0;
}

int blocklog_actions::extract_blocks() {
   extract_block_range(opt->blocks_dir, opt->output_dir, opt->first_block, opt->last_block);
   return 0;
}

int blocklog_actions::do_genesis() {
   std::filesystem::path bld = opt->blocks_dir;

   auto context = block_log::extract_chain_context(opt->blocks_dir,opt->blocks_dir);
   
   if (!context) {
      std::cerr << "No blocks log found at '" << opt->blocks_dir.c_str() << "'." << std::endl;
      return -1;
   }

   if(!std::holds_alternative<genesis_state>(*context)) {
      std::cerr << "Block log at '" << opt->blocks_dir.c_str()
                  << "' does not contain a genesis state, it only has the chain-id." << std::endl;
      return -1;
   } 

   const genesis_state& gs = std::get<genesis_state>(*context);

   // just print if output not set
   if(opt->output_file.empty()) {
      std::cout << json::to_pretty_string(gs) << std::endl;
   } else {
      std::filesystem::path p = opt->output_file;
      if(p.is_relative()) {
         p = std::filesystem::current_path() / p;
      }

      if(!fc::json::save_to_file(gs, p, true)) {
         std::cerr << "Error occurred while writing genesis JSON to '" << p.generic_string() << "'" << std::endl;
         return -1;
      }

      std::cout << "Saved genesis JSON to '" << p.generic_string() << "'" << std::endl;
   }
   return 0;
}

void blocklog_actions::extract_block_range(std::filesystem::path block_dir, std::filesystem::path output_dir, uint32_t start, uint32_t last) {
   report_time rt("extracting block range");
   block_log::extract_block_range(block_dir, output_dir, start, last);
   rt.report();
}

int blocklog_actions::smoke_test() {
   using namespace std;
   std::filesystem::path block_dir = opt->blocks_dir;
   cout << "\nSmoke test of blocks.log and blocks.index in directory " << block_dir << '\n';
   block_log::smoke_test(block_dir, 0);
   cout << "\nno problems found\n"; // if get here there were no exceptions
   return 0;
}

int blocklog_actions::do_vacuum() {
   std::filesystem::path bld = opt->blocks_dir;
   auto full_path = (bld / "blocks.log").generic_string();

   if(!std::filesystem::exists(bld / "blocks.log")) {
      std::cerr << "No blocks.log found at '" << full_path << "'." << std::endl;
      return -1;
   }

   if(!std::holds_alternative<sysio::chain::prune_blocklog_config>(opt->blog_conf)) {
      std::cerr << "blocks.log is not a pruned log; nothing to vacuum" << std::endl;
      return -1;
   }
   block_log blocks(opt->blocks_dir);// turns off pruning this performs a vacuum
   std::cout << "Successfully vacuumed block log" << std::endl;
   return 0;
}

int blocklog_actions::read_log() {
   const bool print_log     = opt->print_from == print_from_t::both || opt->print_from == print_from_t::block_log;
   const bool print_fork_db = opt->print_from == print_from_t::both || opt->print_from == print_from_t::fork_db;

   report_time rt(print_log && print_fork_db ? "reading both block log and fork_db"
                                             : (print_log ? "reading block log" : "reading fork_db"));

   // open and check both sources before writing any output
   std::optional<block_log> block_logger;
   uint32_t                 log_head_num = 0;
   if (print_log) {
      block_logger.emplace(opt->blocks_dir, opt->blog_conf);
      const signed_block_ptr head = block_logger->read_head();
      SYS_ASSERT(head, block_log_exception, "No blocks found in block log");
      log_head_num = head->block_num();
      ilog("existing block log contains block num {} through block num {}", block_logger->first_block_num(),
           log_head_num);
   }

   // newest block first
   block_branch_t fork_db_branch;
   const std::filesystem::path fork_db_dir =
      std::filesystem::path(opt->blocks_dir) / config::reversible_blocks_dir_name;
   if (print_fork_db && std::filesystem::exists(fork_db_dir / config::fork_db_filename)) {
      ilog("opening fork_db");
      fork_database_t fork_db(fork_db_dir);
      fork_db.open([](block_timestamp_type timestamp, const flat_set<digest_type>& cur_features,
                      const vector<digest_type>& new_features) {});
      fork_db_branch = fork_db.fetch_branch_from_head();
      if (fork_db_branch.empty()) {
         elog("no blocks available in reversible block database: only block_log blocks are available");
      } else {
         const uint32_t fork_db_first_num = fork_db_branch.back()->block_num();
         ilog("existing reversible fork_db block num {} through block num {} ", fork_db_first_num,
              fork_db_branch.front()->block_num());
         SYS_ASSERT(!print_log || log_head_num + 1 == fork_db_first_num, block_log_exception,
                    "fork_db does not start at end of block log");
      }
   }

   std::ofstream output_blocks;
   if (!opt->output_file.empty())
      output_blocks = open_output_file(opt->output_file);
   std::ostream& out = output_blocks.is_open() ? output_blocks : std::cout;

   fc::variant pretty_output;
   bool contains_obj = false;
   auto print_block = [&](const signed_block_ptr& next) {
      abi_serializer::to_variant(
            *next,
            pretty_output,
            [](account_name n) { return std::optional<abi_serializer>(); },
            fc::seconds(1));
      const auto block_id = next->calculate_id();
      const uint32_t ref_block_prefix = block_id._hash[1];
      const auto enhanced_object = fc::mutable_variant_object("block_num", next->block_num())("id", block_id)("ref_block_prefix", ref_block_prefix)(pretty_output.get_object());
      fc::variant v(std::move(enhanced_object));
      if (opt->as_json_array && contains_obj)
         out << ",";
      if(opt->no_pretty_print)
         out << fc::json::to_string(v, fc::time_point::maximum());
      else
         out << fc::json::to_pretty_string(v) << "\n";
      contains_obj = true;
   };

   if(opt->as_json_array)
      out << "[";

   // stop at the first failed write; close_output_file, or main for stdout, reports it
   if (print_log) {
      uint32_t block_num = std::max(opt->first_block, block_logger->first_block_num());
      signed_block_ptr next;
      while (out && block_num <= opt->last_block && (next = block_logger->read_block_by_num(block_num))) {
         print_block(next);
         ++block_num;
      }
   }

   for (auto bitr = fork_db_branch.rbegin(); out && bitr != fork_db_branch.rend(); ++bitr) {
      const uint32_t block_num = (*bitr)->block_num();
      if (block_num < opt->first_block)
         continue;
      if (block_num > opt->last_block)
         break;
      print_block(*bitr);
   }

   if(opt->as_json_array)
      out << "]\n";
   if (output_blocks.is_open())
      close_output_file(output_blocks, opt->output_file);
   rt.report();

   return 0;
}

int blocklog_actions::split_blocks() {
   block_log::split_blocklog(opt->blocks_dir, opt->output_dir, opt->stride);
   return 0;

}

int blocklog_actions::merge_blocks() {
   block_log::merge_blocklogs(opt->blocks_dir, opt->output_dir);
   return 0;
}