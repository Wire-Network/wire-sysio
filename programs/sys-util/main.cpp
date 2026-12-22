#include <fc/bitutil.hpp>
#include <fc/filesystem.hpp>
#include <fc/io/json.hpp>
#include <fc/variant.hpp>

#include <CLI/CLI.hpp>

#include "actions/blocklog_actions.hpp"
#include "actions/bls_actions.hpp"
#include "actions/chain_actions.hpp"
#include "actions/generic_actions.hpp"
#include "actions/shiplog_actions.hpp"
#include "actions/snapshot_actions.hpp"

#include <cstdlib>
#include <iostream>
#include <memory>

int main(int argc, char** argv) {
   fc::logger::default_logger().set_log_level(fc::log_level::debug);

   CLI::App app{"sysio Command Line Utility"};

   // custom leap formatter
   auto fmt = std::make_shared<CLI::LeapFormatter>();
   app.formatter(fmt);

   app.set_help_all_flag("--help-all", "Show all help");
   app.failure_message(CLI::FailureMessage::help);
   app.require_subcommand();

   // generics sc tree
   auto generic_subcommand = std::make_shared<generic_actions>();
   generic_subcommand->setup(app);

   // blocklog sc tree from sysio-blocklog
   auto blocklog_subcommand = std::make_shared<blocklog_actions>();
   blocklog_subcommand->setup(app);

   // ship-log sc tree
   auto shiplog_subcommand = std::make_shared<shiplog_actions>();
   shiplog_subcommand->setup(app);

   // bls sc tree
   auto bls_subcommand = std::make_shared<bls_actions>();
   bls_subcommand->setup(app);

   // snapshot sc tree
   auto snapshot_subcommand = std::make_shared<snapshot_actions>();
   snapshot_subcommand->setup(app);

   // chain subcommand from nodeop chain_plugin
   auto chain_subcommand = std::make_shared<chain_actions>();
   chain_subcommand->setup(app);

   // parse
   CLI11_PARSE(app, argc, argv);

   // a command's output to stdout can still be buffered, so its write error may surface only here
   std::cout.flush();
   if (!std::cout) {
      std::cerr << "Unable to write to stdout" << std::endl;
      return EXIT_FAILURE;
   }
   return EXIT_SUCCESS;
}
