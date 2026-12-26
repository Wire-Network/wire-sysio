/**
  @defgroup sysclienttool

  @section intro Introduction to clio

  `clio` is a command line tool that interfaces with the REST api exposed by @ref nodeop. In order to use `clio` you will need to
  have a local copy of `nodeop` running and configured to load the 'sysio::chain_api_plugin'.

   clio contains documentation for all of its commands. For a list of all commands known to clio, simply run it with no arguments:
```
$ ./clio
Command Line Interface to SYSIO Client
Usage: programs/clio/clio [OPTIONS] SUBCOMMAND

Options:
  -h,--help                   Print this help message and exit
  -u,--url TEXT=http://localhost:8888/
                              the http URL where nodeop is running
  --wallet-url TEXT=http://localhost:8888/
                              the http URL where kiod is running
  -r,--header                 pass specific HTTP header, repeat this option to pass multiple headers
  -n,--no-verify              don't verify peer certificate when using HTTPS
  -v,--verbose                output verbose errors and action output

Subcommands:
  version                     Retrieve version information
  create                      Create various items, on and off the blockchain
  get                         Retrieve various items and information from the blockchain
  set                         Set or update blockchain state
  transfer                    Transfer tokens from account to account
  net                         Interact with local p2p network connections
  wallet                      Interact with local wallet
  sign                        Sign a transaction
  push                        Push arbitrary transactions to the blockchain
  multisig                    Multisig contract commands

```
To get help with any particular subcommand, run it with no arguments as well:
```
$ ./clio create
Create various items, on and off the blockchain
Usage: ./clio create SUBCOMMAND

Subcommands:
  key                         Create a new keypair and print the public and private keys
  account                     Create a new account on the blockchain (assumes system contract does not restrict RAM usage)

$ ./clio create account
Create a new account on the blockchain (assumes system contract does not restrict RAM usage)
Usage: ./clio create account [OPTIONS] creator name OwnerKey ActiveKey

Positionals:
  creator TEXT                The name of the account creating the new account
  name TEXT                   The name of the new account
  OwnerKey TEXT               The owner public key for the new account
  ActiveKey TEXT              The active public key for the new account

Options:
  -x,--expiration             set the time in seconds before a transaction expires, defaults to 30s
  -s,--skip-sign              Specify if unlocked wallet keys should be used to sign transaction
  -d,--dont-broadcast         don't broadcast transaction to the network (just print to stdout)
  -p,--permission TEXT ...    An account and permission level to authorize, as in 'account@permission' (defaults to 'creator@active')
```
*/

#include <pwd.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <cmath>
#include <string>
#include <string_view>
#include <vector>
#include <regex>
#include <iomanip>
#include <iostream>
#include <limits>
#include <locale>
#include <optional>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <fc/crypto/elliptic_ed.hpp>
#include <fc/crypto/elliptic_em.hpp>
#include <fc/crypto/ethereum/ethereum_utils.hpp>
#include <fc/crypto/hex.hpp>
#include <fc/crypto/keccak256.hpp>
#include <fc/crypto/rand.hpp>
#include <magic_enum/magic_enum.hpp>
#include <sysio/opp/depot/authex_link.hpp>
#include <sysio/opp/types/types.pb.h>
#include <fc/variant.hpp>
#include <fc/io/datastream.hpp>
#include <fc/io/json.hpp>
#include <fc/io/console.hpp>
#include <fc/exception/exception.hpp>
#include <fc/variant_object.hpp>
#include <fc/io/fstream.hpp>
#include <fc/io/secure_file.hpp>
#include <fc/process.hpp>

#include <sysio/chain/name.hpp>
#include <sysio/chain/config.hpp>
#include <sysio/chain/trace.hpp>
#include <sysio/chain_plugin/chain_plugin.hpp>
#include <sysio/chain_plugin/account_query_db.hpp>
#include <sysio/chain/contract_types.hpp>
#include <sysio/version/version.hpp>

#include <boost/asio.hpp>
#include <boost/format.hpp>
#include <boost/process/v1/spawn.hpp>
#include <boost/process/v1/child.hpp>
#include <boost/process/v1/io.hpp>
#include <boost/range/adaptor/transformed.hpp>
#include <boost/algorithm/string.hpp>
#include <boost/range/algorithm/copy.hpp>

#define CLI11_HAS_FILESYSTEM 0
#include <CLI/CLI.hpp>

#include "help_text.hpp"
#include "localize.hpp"
#include "config.hpp"
#include "httpc.hpp"
#include "generate_shell_completion.hpp"

#include <ranges>

using namespace std;
using namespace sysio;
using namespace sysio::chain;
using namespace sysio::client::help;
using namespace sysio::client::http;
using namespace sysio::client::localize;
using namespace sysio::client::config;

namespace {
/// sysio.system identifiers used by the `system` subcommands.
namespace sysio_system {
   constexpr name             action_claimpay     = "claimpay"_n;
   constexpr name             action_claimnodedis = "claimnodedis"_n;
   constexpr std::string_view table_producers     = "producers";
   constexpr std::string_view index_prodrank      = "prodrank";
} // namespace sysio_system

/// sysio.roa identifiers used by the `system` subcommands.
namespace sysio_roa {
   constexpr name action_newuser = "newuser"_n;
} // namespace sysio_roa
} // namespace

template <typename... Types>
bool try_each_type(const std::tuple<Types...>&, auto&& func) {
   return [&]<std::size_t... Idxs>(std::index_sequence<Idxs...>) {
      return (func.template operator()<std::tuple_element_t<Idxs, std::tuple<Types...>>>() || ...);
   }(std::make_index_sequence<sizeof...(Types)>{});
}

/// Calls `func.template operator()<Type>()` for the member of `Types` whose unqualified name is `type_name`. Returns
/// false when no member has that name or the call throws.
template <typename... Types>
bool try_type_named(const std::tuple<Types...>& types, const std::string& type_name, auto&& func) {
   return try_each_type(types, [&]<typename Type>() {
      const std::string demangled = boost::core::demangle(typeid(Type).name());
      if (demangled.substr(demangled.find_last_of(':') + 1) != type_name)
         return false;
      try {
         func.template operator()<Type>();
         return true;
      } catch (...) {
         return false;
      }
   });
}

FC_DECLARE_EXCEPTION( explained_exception, 9000000, "explained exception, see error log" );
FC_DECLARE_EXCEPTION( localized_exception, 10000000, "an error occured" );
#define SYSC_ASSERT( TEST, ... ) \
  FC_EXPAND_MACRO( \
    FC_MULTILINE_MACRO_BEGIN \
      if( UNLIKELY(!(TEST)) ) \
      {                                                   \
        std::cerr << localized( __VA_ARGS__ ) << std::endl;  \
        FC_THROW_EXCEPTION( explained_exception, #TEST ); \
      }                                                   \
    FC_MULTILINE_MACRO_END \
  )

//copy pasta from kiod's main.cpp
std::filesystem::path determine_home_directory()
{
   std::filesystem::path home;
   struct passwd* pwd = getpwuid(getuid());
   if(pwd) {
      home = pwd->pw_dir;
   }
   else {
      home = getenv("HOME");
   }
   if(home.empty())
      home = "./";
   return home;
}

std::string clean_output( std::string str ) {
   const bool escape_control_chars = false;
   return fc::escape_string( str, nullptr, escape_control_chars );
}

/// Writes `content` to the file at `path`, replacing it. Prints an error naming `path` and throws if the file cannot
/// be opened, written or closed.
void write_file(const string& path, std::string_view content) {
   std::ofstream out(path, std::ios::binary);
   SYSC_ASSERT( out.is_open(), "ERROR: Unable to open ${path} for writing", ("path", path) );
   out << content;
   out.close();
   SYSC_ASSERT( !out.fail(), "ERROR: Unable to write ${path}", ("path", path) );
}

string default_url = "http://127.0.0.1:8888";
string default_wallet_url = "unix://" + (determine_home_directory() / ".config" / "wire" / key_store_executable_name / "data" / (string(key_store_executable_name) + ".sock")).string();
string wallet_url; //to be set to default_wallet_url in main
string wallet_dir{""};
std::map<name, std::string>  abi_files_override;

auto   tx_expiration = fc::seconds(30);
const fc::microseconds abi_serializer_max_time = fc::seconds(10); // No risk to client side serialization taking a long time
string tx_ref_block_num_or_id;
bool   tx_dont_broadcast = false;
bool   tx_unpack_data = false;
bool   tx_return_packed = false;
bool   tx_skip_sign = false;
bool   tx_print_json = false;
bool   tx_rtn_failure_trace = true;
bool   tx_dry_run = false;
bool   tx_read = false;
bool   tx_retry_lib = false;
uint16_t tx_retry_num_blocks = 0;
bool   tx_use_old_rpc = false;
bool   tx_use_old_send_rpc = false;
string tx_json_save_file;
sysio::client::http::config_t http_config;
bool   no_auto_kiod = false;
bool   verbose = false;
int    return_code = 0;

uint8_t  tx_max_cpu_usage = 0;
uint32_t tx_max_net_usage = 0;

vector<string> tx_permission;
string tx_payer;

enum class tx_compression_type {
   none,
   zlib,
   default_compression
};
static std::map<std::string, tx_compression_type> compression_type_map{
   {"none", tx_compression_type::none },
   {"zlib", tx_compression_type::zlib }
};
tx_compression_type tx_compression = tx_compression_type::default_compression;
packed_transaction::compression_type to_compression_type( tx_compression_type t ) {
   switch( t ) {
      case tx_compression_type::none: return packed_transaction::compression_type::none;
      case tx_compression_type::zlib: return packed_transaction::compression_type::zlib;
      case tx_compression_type::default_compression: return packed_transaction::compression_type::none;
      default: SYS_ASSERT(false, unknown_transaction_compression, "unknown transaction compression type");
   }
}

void add_standard_transaction_options(CLI::App* cmd, string default_permission = "") {
   CLI::callback_t parse_expiration = [](CLI::results_t res) -> bool {
      double value_s;
      if (res.size() == 0 || !CLI::detail::lexical_cast(res[0], value_s)) {
         return false;
      }

      tx_expiration = fc::seconds(static_cast<uint64_t>(value_s));
      return true;
   };

   cmd->add_option("-x,--expiration", parse_expiration, localized("Set the time in seconds before a transaction expires, defaults to 30s"));
   cmd->add_flag("-s,--skip-sign", tx_skip_sign, localized("Specify if unlocked wallet keys should be used to sign transaction"));
   cmd->add_flag("-j,--json", tx_print_json, localized("Print result as JSON"));
   cmd->add_option("--json-file", tx_json_save_file, localized("Save result in JSON format into a file"));
   cmd->add_flag("-d,--dont-broadcast", tx_dont_broadcast, localized("Don't broadcast transaction to the network (just print to stdout)"));
   cmd->add_flag("-u,--unpack-action-data", tx_unpack_data, localized("Unpack all action data within transaction, needs interaction with ${n} unless --abi-file. Used in conjunction with --dont-broadcast.", ("n", node_executable_name)));
   cmd->add_flag("--return-packed", tx_return_packed, localized("Used in conjunction with --dont-broadcast to get the packed transaction"));
   cmd->add_option("-r,--ref-block", tx_ref_block_num_or_id, (localized("Set the reference block num or block id used for TAPOS (Transaction as Proof-of-Stake)")));
   cmd->add_flag("--use-old-rpc", tx_use_old_rpc, localized("Use old RPC push_transaction, rather than new RPC send_transaction"));
   cmd->add_flag("--use-old-send-rpc", tx_use_old_send_rpc, localized("Use old RPC send_transaction, rather than new RPC /v1/chain/send_transaction2"));
   cmd->add_option("--compression", tx_compression, localized("Compression for transaction 'none' or 'zlib'"))->transform(
         CLI::CheckedTransformer(compression_type_map, CLI::ignore_case));

   string msg = "An account and permission level to authorize, as in 'account@permission'";
   if(!default_permission.empty())
      msg += " (defaults to '" + default_permission + "')";
   cmd->add_option("-p,--permission", tx_permission, localized(msg.c_str()));
   cmd->add_option("-P,--payer", tx_payer, localized("Pass in explicit payer permission"));


   cmd->add_option("--max-cpu-usage-ms", tx_max_cpu_usage, localized("Set an upper limit on the milliseconds of cpu usage budget, for the execution of the transaction (defaults to 0 which means no limit)"));
   cmd->add_option("--max-net-usage", tx_max_net_usage, localized("Set an upper limit on the net usage budget, in bytes, for the transaction (defaults to 0 which means no limit)"));

   cmd->add_option("-t,--return-failure-trace", tx_rtn_failure_trace, localized("Return partial traces on failed transactions"));
   cmd->add_option("--retry-irreversible", tx_retry_lib, localized("Request node to retry transaction until it is irreversible or expires, blocking call"));
   cmd->add_option("--retry-num-blocks", tx_retry_num_blocks, localized("Request node to retry transaction until in a block of given height, blocking call"));
}

bool is_public_key_str(const std::string& potential_key_str) {
   return boost::istarts_with(potential_key_str, "SYS") || boost::istarts_with(potential_key_str, "PUB_R1") ||  boost::istarts_with(potential_key_str, "PUB_K1") ||  boost::istarts_with(potential_key_str, "PUB_WA");
}

class signing_keys_option {
public:
   signing_keys_option() {}
   void add_option(CLI::App* cmd) {
      cmd->add_option("--sign-with", public_key_json, localized("The public key or json array of public keys to sign with"));
   }

   std::vector<public_key_type> get_keys() {
      std::vector<public_key_type> signing_keys;
      if (!public_key_json.empty()) {
         if (is_public_key_str(public_key_json)) {
            try {
               signing_keys.push_back(public_key_type::from_string(public_key_json));
            } SYS_RETHROW_EXCEPTIONS(public_key_type_exception, "Invalid public key: {}", public_key_json)
         } else {
            fc::variant json_keys;
            try {
               json_keys = fc::json::from_string(public_key_json, fc::json::parse_type::relaxed_parser);
            } SYS_RETHROW_EXCEPTIONS(json_parse_exception, "Fail to parse JSON from string: {}", public_key_json);
            try {
               std::vector<public_key_type> keys = json_keys.template as<std::vector<public_key_type>>();
               signing_keys = std::move(keys);
            } SYS_RETHROW_EXCEPTIONS(public_key_type_exception, "Invalid public key array format '{}'",
                                     fc::json::to_string(json_keys, fc::time_point::maximum()))
         }
      }
      return signing_keys;
   }
private:
   string public_key_json;
};

signing_keys_option signing_keys_opt;


void add_standard_transaction_options_plus_signing(CLI::App* cmd, string default_permission = "") {
   add_standard_transaction_options(cmd, default_permission);
   signing_keys_opt.add_option(cmd);
}

vector<chain::permission_level> get_account_permissions(const vector<string>& permissions) {
   auto fixedPermissions = permissions | boost::adaptors::transformed([](const string& p) {
      vector<string> pieces;
      split(pieces, p, boost::algorithm::is_any_of("@"));
      if( pieces.size() == 1 ) pieces.push_back( "active" );
      return chain::permission_level{ .actor = name(pieces[0]), .permission = name(pieces[1]) };
   });
   vector<chain::permission_level> accountPermissions;
   boost::range::copy(fixedPermissions, back_inserter(accountPermissions));
   if (!tx_payer.empty()) {
      // sysio.payer must be the first authorization; action::payer() only inspects position 0.
      accountPermissions.insert(accountPermissions.begin(), chain::permission_level{ .actor = name(tx_payer), .permission = name("sysio.payer") });
   }
   return accountPermissions;
}

vector<chain::permission_level> get_account_permissions(const vector<string>& permissions, const chain::permission_level& default_permission) {
   if (permissions.empty()) {
      vector<chain::permission_level> accountPermissions{default_permission};
      if (!tx_payer.empty()) {
         // sysio.payer must be the first authorization; action::payer() only inspects position 0.
         accountPermissions.insert(accountPermissions.begin(), chain::permission_level{ .actor = name(tx_payer), .permission = name("sysio.payer") });
      }
      return accountPermissions;
   } else {
      return get_account_permissions(tx_permission);
   }
}

/// Authorizations for a multisig action signed by `signer`: the `-p` permissions, or `signer@active` when there
/// are none, behind the `-P` payer. An empty `signer` is set to the first actor that is not the payer marker.
vector<chain::permission_level> get_signer_permissions(string& signer, std::string_view signer_param) {
   auto permissions = signer.empty()
      ? get_account_permissions(tx_permission)
      : get_account_permissions(tx_permission, {name(signer), sysio::chain::config::active_name});
   const auto signer_permission = std::ranges::find_if(permissions, [](const chain::permission_level& p) {
      return p.permission != sysio::chain::config::sysio_payer_name;
   });
   SYS_ASSERT(signer_permission != permissions.end(), missing_auth_exception,
              "Authority is not provided (either by multisig parameter <{}> or -p)", signer_param);
   if (signer.empty()) {
      signer = signer_permission->actor.to_string();
   }
   return permissions;
}

template<typename T>
fc::variant call( const std::string& url,
                  const std::string& path,
                  const T& v ) {
   try {
      return sysio::client::http::do_http_call(http_config, url, path, fc::variant(v));
   }
   catch(connection_exception& e) {
      std::string exec_name;
      if(url == ::default_url) {
         exec_name = node_executable_name;
      } else if(url == ::wallet_url) {
         exec_name = key_store_executable_name;
      }
      std::cerr << localized( "Failed http request to ${n} at ${u}; is ${n} running?\n"
                              "  Error: Connection refused or malformed URL",
                              ("n", exec_name)("u", url)) << std::endl;
      throw;
   }
}

template<typename T>
fc::variant call( const std::string& path,
                  const T& v ) { return call( ::default_url, path, fc::variant( v) ); }

template<>
fc::variant call( const std::string& url,
                  const std::string& path) { return call( url, path, fc::variant() ); }

sysio::chain_apis::read_only::get_consensus_parameters_results get_consensus_parameters() {
   return call(::default_url, get_consensus_parameters_func).as<sysio::chain_apis::read_only::get_consensus_parameters_results>();
}

sysio::chain_apis::get_info_db::get_info_results get_info() {
   return call(::default_url, get_info_func).as<sysio::chain_apis::get_info_db::get_info_results>();
}

string generate_nonce_string() {
   return std::to_string(fc::time_point::now().time_since_epoch().count());
}

/// A uniformly random name; every 64-bit value is one.
name generate_random_name() {
   std::array<char, sizeof(uint64_t)> random_bytes;
   fc::rand_bytes(random_bytes.data(), static_cast<int>(random_bytes.size()));
   return name{std::bit_cast<uint64_t>(random_bytes)};
}

//resolver for ABI serializer to decode actions in proposed transaction in multisig contract
auto abi_serializer_resolver = [](const name& account) -> std::optional<abi_serializer> {
   static unordered_map<account_name, std::optional<abi_serializer> > abi_cache;
   auto it = abi_cache.find( account );
   if ( it == abi_cache.end() ) {
      std::optional<abi_serializer> abis;
      if (abi_files_override.find(account) != abi_files_override.end()) {
         abis.emplace( fc::json::from_file(abi_files_override[account]).as<abi_def>(), abi_serializer::create_yield_function( abi_serializer_max_time ));
      } else {
         const auto raw_abi_result = call(get_raw_abi_func, fc::mutable_variant_object("account_name", account));
         const auto raw_abi_blob = raw_abi_result["abi"].as_blob().data;
         if (raw_abi_blob.size() != 0) {
            abis.emplace(fc::raw::unpack<abi_def>(raw_abi_blob), abi_serializer::create_yield_function( abi_serializer_max_time ));
         } else {
            std::cerr << "ABI for contract " << account.to_string() << " not found. Action data will be shown in hex only." << std::endl;
         }
      }
      abi_cache.emplace( account, abis );

      return abis;
   }
   return it->second;
};

auto abi_serializer_resolver_empty = [](const name& account) -> std::optional<abi_serializer> {
   return std::optional<abi_serializer>();
};

/// Builds a packed transaction from its JSON form through the constructors, which inflate a zlib-compressed one.
/// `signatures` and `compression` may be omitted.
packed_transaction to_packed_transaction(const fc::variant& var) {
   fc::mutable_variant_object mvo(var);
   if (!mvo.contains("signatures"))
      mvo("signatures", fc::variants());
   if (!mvo.contains("compression"))
      mvo("compression", packed_transaction::compression_type::none);
   packed_transaction ptrx;
   abi_serializer::from_variant(fc::variant(std::move(mvo)), ptrx, abi_serializer_resolver_empty,
                                abi_serializer::create_yield_function(abi_serializer_max_time));
   return ptrx;
}

void prompt_for_wallet_password(string& pw, const string& name) {
   if(pw.size() == 0 && name != "SecureEnclave") {
      std::cout << localized("password: ");
      fc::set_console_echo(false);
      std::getline( std::cin, pw, '\n' );
      fc::set_console_echo(true);
      std::cout << std::endl;
   }
}

void get_or_prompt_wallet_password(string& pw, const string& name) {
   if (!pw.empty())
      return;

   if (const char * pw_env = getenv("WALLET_PW"); !!pw_env && strlen(pw_env) > 0) {
      pw.append(pw_env);
   }

   if (!pw.empty())
      return;

   prompt_for_wallet_password(pw, name);
};


fc::variant determine_required_keys(const signed_transaction& trx) {
   // TODO better error checking
   //wdump((trx));
   const auto& public_keys = call(wallet_url, wallet_public_keys);
   auto get_arg = fc::mutable_variant_object
           ("transaction", static_cast<transaction>(trx))
           ("available_keys", public_keys);
   const auto& required_keys = call(get_required_keys, get_arg);
   return required_keys["required_keys"];
}

void sign_transaction(signed_transaction& trx, fc::variant& required_keys, const chain_id_type& chain_id) {
   fc::variants sign_args = {fc::variant(trx), required_keys, fc::variant(chain_id)};
   const auto& signed_trx = call(wallet_url, wallet_sign_trx, sign_args);
   trx = signed_trx.as<signed_transaction>();
}

fc::variant push_transaction( signed_transaction& trx, const std::vector<public_key_type>& signing_keys = std::vector<public_key_type>() )
{
   auto info = get_info();

   if (trx.signatures.size() == 0) { // #5445 can't change txn content if already signed
      trx.expiration = fc::time_point_sec{info.head_block_time + tx_expiration};

      // Set tapos, default to last irreversible block if it's not specified by the user
      block_id_type ref_block_id = info.last_irreversible_block_id;
      try {
         fc::variant ref_block;
         if (!tx_ref_block_num_or_id.empty()) {
            ref_block = call(get_block_func, fc::mutable_variant_object("block_num_or_id", tx_ref_block_num_or_id));
            ref_block_id = ref_block["id"].as<block_id_type>();
         }
      } SYS_RETHROW_EXCEPTIONS(invalid_ref_block_exception, "Invalid reference block num or id: {}", tx_ref_block_num_or_id);
      trx.set_reference_block(ref_block_id);

      trx.max_cpu_usage_ms = tx_max_cpu_usage;
      trx.max_net_usage_words = (tx_max_net_usage + 7)/8;
   }

   auto sign_trx = [&] () {
      fc::variant required_keys;
      if (signing_keys.size() > 0) {
         required_keys = fc::variant(signing_keys);
      }
      else {
         required_keys = determine_required_keys(trx);
      }
      sign_transaction(trx, required_keys, info.chain_id);
   };
   if (!tx_skip_sign && !tx_read) {
      // sign dry-run transactions only when explcitly requested
      if ( tx_dry_run ) {
         if ( signing_keys.size() > 0 ) {
            sign_trx();
         }
      } else {
         sign_trx();
      }
   }

   packed_transaction::compression_type compression = to_compression_type( tx_compression );
   if (!tx_dont_broadcast) {
      SYSC_ASSERT( !(tx_use_old_rpc && tx_use_old_send_rpc), "ERROR: --use-old-rpc and --use-old-send-rpc are mutually exclusive" );
      SYSC_ASSERT( !(tx_retry_lib && tx_retry_num_blocks > 0), "ERROR: --retry-irreversible and --retry-num-blocks are mutually exclusive" );
      if (tx_use_old_rpc) {
         SYSC_ASSERT( !tx_dry_run, "ERROR: --dry-run can not be used with --use-old-rpc" );
         SYSC_ASSERT( !tx_read, "ERROR: --read can not be used with --use-old-rpc" );
         SYSC_ASSERT( !tx_rtn_failure_trace, "ERROR: --return-failure-trace can not be used with --use-old-rpc" );
         SYSC_ASSERT( !tx_retry_lib, "ERROR: --retry-irreversible can not be used with --use-old-rpc" );
         SYSC_ASSERT( !tx_retry_num_blocks, "ERROR: --retry-num-blocks can not be used with --use-old-rpc" );
         return call( push_txn_func, packed_transaction( trx, compression ) );
      } else if (tx_use_old_send_rpc) {
         SYSC_ASSERT( !tx_dry_run, "ERROR: --dry-run can not be used with --use-old-send-rpc" );
         SYSC_ASSERT( !tx_read, "ERROR: --read can not be used with --use-old-send-rpc" );
         SYSC_ASSERT( !tx_rtn_failure_trace, "ERROR: --return-failure-trace can not be used with --use-old-send-rpc" );
         SYSC_ASSERT( !tx_retry_lib, "ERROR: --retry-irreversible can not be used with --use-old-send-rpc" );
         SYSC_ASSERT( !tx_retry_num_blocks, "ERROR: --retry-num-blocks can not be used with --use-old-send-rpc" );
         try {
            return call( send_txn_func, packed_transaction( trx, compression ) );
         } catch( chain::missing_chain_api_plugin_exception& ) {
            std::cerr << "New RPC send_transaction may not be supported. Add flag --use-old-rpc to use old RPC push_transaction instead." << std::endl;
            throw;
         }
      } else {
         if( tx_read || tx_dry_run ) {
            SYSC_ASSERT( !tx_retry_lib, "ERROR: --retry-irreversible can not be used with --read or --dry-run" );
            SYSC_ASSERT( !tx_retry_num_blocks, "ERROR: --retry-num-blocks can not be used with --read or --dry-run" );
            try {
               auto args = fc::mutable_variant_object ("transaction", packed_transaction(trx,compression));
               if( tx_read ) {
                  return call( send_read_only_txn_func, args );
               } else {
                  return call( compute_txn_func, args );
               }
            } catch( chain::missing_chain_api_plugin_exception& ) {
               std::cerr << "New RPC compute_transaction or send_read_only_transaction may not be supported. Submit to a different node." << std::endl;
               throw;
            }
         } else {
            try {
               bool retry = tx_retry_lib || tx_retry_num_blocks > 0;
               auto args = fc::mutable_variant_object()
                     ( "return_failure_trace", tx_rtn_failure_trace )
                     ( "retry_trx", retry );
               if( tx_retry_num_blocks > 0 ) args( "retry_trx_num_blocks", tx_retry_num_blocks );
               args( "transaction", packed_transaction( trx, compression ) );
               return call( send2_txn_func, args );
            } catch( chain::missing_chain_api_plugin_exception& ) {
               std::cerr << "New RPC send_transaction2 may not be supported.\n"
                         << "Add flag --use-old-send-rpc or --use-old-rpc to use old RPC send_transaction." << std::endl;
               throw;
            }
         }
      }
   } else {
      if (!tx_return_packed) {
         if( tx_unpack_data ) {
            fc::variant unpacked_data_trx;
            abi_serializer::to_variant(trx, unpacked_data_trx, abi_serializer_resolver, abi_serializer_max_time);
            return unpacked_data_trx;
         } else {
            return fc::variant(trx);
         }
      } else {
         SYSC_ASSERT( !tx_unpack_data, "ERROR: --unpack-action-data not supported with --return-packed" );
        return fc::variant(packed_transaction(trx, compression));
      }
   }

   SYSC_ASSERT( false, "control reaches end of push_transaction" );
   return {};
}

fc::variant push_actions(std::vector<chain::action>&& actions, const std::vector<public_key_type>& signing_keys = std::vector<public_key_type>() ) {
   signed_transaction trx;
   trx.actions = std::forward<decltype(actions)>(actions);

   return push_transaction(trx, signing_keys);
}

void print_return_value( const fc::variant& at ) {
   std::string return_value, return_value_prefix{"return value: "};
   const auto  & iter_value = at.get_object().find("return_value_data");
   const auto  & iter_hex   = at.get_object().find("return_value_hex_data");

   if( iter_value != at.get_object().end() ) {
      return_value = fc::json::to_string(iter_value->value(), fc::time_point::maximum());
   }
   else if( iter_hex != at.get_object().end() ) {
      return_value = iter_hex->value().as_string();
      return_value_prefix = "return value (hex): ";
   }

   if( !return_value.empty() ) {
      if( return_value.size() > 100 ) {
         return_value = return_value.substr(0, 100) + "...";
      }
      cout << "=>" << std::setw(46) << std::right << return_value_prefix << return_value << "\n";
   }
}

void print_action( const fc::variant& at ) {
   auto receiver = at["receiver"].as_string();
   const auto& act = at["act"].get_object();
   auto code = act["account"].as_string();
   auto func = act["name"].as_string();
   auto args = fc::json::to_string( act["data"], fc::time_point::maximum() );
   auto console = at["console"].as_string();

   /*
   if( code == "sysio" && func == "setcode" )
      args = args.substr(40)+"...";
   if( name(code) == sysio::chain::config::system_account_name && func == "setabi" )
      args = args.substr(40)+"...";
   */
   if( args.size() > 100 ) args = args.substr(0,100) + "...";
   cout << "#" << std::setw(14) << right << receiver << " <= " << std::setw(28) << std::left << (code +"::" + func) << " " << args << "\n";
   print_return_value(at);
   if( console.size() ) {
      std::stringstream ss(console);
      string line;
      while( std::getline( ss, line ) ) {
         cout << ">> " << clean_output( std::move( line ) ) << "\n";
         if( !verbose ) break;
         line.clear();
      }
   }
}

bytes variant_to_bin( const account_name& account, const action_name& action, const fc::variant& action_args_var ) {
   auto abis = abi_serializer_resolver( account );
   FC_ASSERT( abis, "No ABI found for {}", account);

   auto action_type = abis->get_action_type( action );
   FC_ASSERT( !action_type.empty(), "Unknown action {} in contract {}", action, account );
   return abis->variant_to_binary( action_type, action_args_var, abi_serializer::create_yield_function( abi_serializer_max_time ) );
}

fc::variant bin_to_variant( const account_name& account, const action_name& action, const bytes& action_args) {
   auto abis = abi_serializer_resolver( account );
   FC_ASSERT( abis, "No ABI found for {}", account);

   auto action_type = abis->get_action_type( action );
   FC_ASSERT( !action_type.empty(), "Unknown action {} in contract {}", action, account );
   return abis->binary_to_variant( action_type, action_args, abi_serializer::create_yield_function( abi_serializer_max_time ) );
}

fc::variant json_from_file_or_string(const string& file_or_str, fc::json::parse_type ptype = fc::json::parse_type::legacy_parser)
{
   regex r("^[ \t]*[\{\[]");
   bool looks_like_json = regex_search(file_or_str, r);
   std::error_code ec;
   if ( !looks_like_json && std::filesystem::is_regular_file(file_or_str, ec) ) {
      try {
         return fc::json::from_file(file_or_str, ptype);
      } SYS_RETHROW_EXCEPTIONS(json_parse_exception, "Fail to parse JSON from file: {}", file_or_str);

   } else if (looks_like_json) {
      try {
         return fc::json::from_string(file_or_str, ptype);
      } SYS_RETHROW_EXCEPTIONS(json_parse_exception, "Fail to parse JSON from string: {}", file_or_str);
   } else {
      return file_or_str;
   }
}

bytes json_or_file_to_bin( const account_name& account, const action_name& action, const string& data_or_filename ) {
   fc::variant action_args_var;
   if( !data_or_filename.empty() ) {
      action_args_var = json_from_file_or_string(data_or_filename, fc::json::parse_type::relaxed_parser);
   }
   return variant_to_bin( account, action, action_args_var );
}

void print_action_tree( const fc::variant& action ) {
   print_action( action );
   if( action.get_object().contains( "inline_traces" ) ) {
      const auto& inline_traces = action["inline_traces"].get_array();
      for( const auto& t : inline_traces ) {
         print_action_tree( t );
      }
   }
}

int get_return_code( const fc::variant& result ) {
   // if a trx with a processed, then check to see if it failed execution for return value
   int r = 0;
   if (result.is_object() && result.get_object().contains("processed")) {
      const auto& processed = result["processed"];
      if( processed.is_object() && processed.get_object().contains( "except" ) ) {
         const auto& except = processed["except"];
         if( except.is_object() ) {
            try {
               auto soft_except = except.as<fc::exception>();
               auto code = soft_except.code();
               if( code > std::numeric_limits<int>::max() ) {
                  r = 1;
               } else {
                  r = static_cast<int>( code );
               }
               if( r == 0 ) r = 1;
            } catch( ... ) {
               r = 1;
            }
         }
      }
   }
   return r;
}

void print_result( const fc::variant& result ) { try {
      if (result.is_object() && result.get_object().contains("processed")) {
         const auto& processed = result["processed"];
         const auto& transaction_id = processed["id"].as_string();
         string status = "failed";
         int64_t net = -1;
         int64_t cpu = -1;
         if( processed.get_object().contains( "receipt" )) {
            const auto& receipt = processed["receipt"];
            if( receipt.is_object()) {
               status = "executed";
               net = processed["net_usage"].as_int64();
               cpu = processed["total_cpu_usage_us"].as_int64();
            }
         }

         cerr << status << " transaction: " << transaction_id << "  ";
         if (!tx_read) {
            if( net < 0 ) {
               cerr << "<unknown>";
            } else {
               cerr << net;
            }
            cerr << " bytes  ";
            if( cpu < 0 ) {
               cerr << "<unknown>";
            } else {
               cerr << cpu;
            }
            cerr << " us\n";
         } else {
            int64_t elapsed = -1;
            if (processed.get_object().contains( "elapsed" )) {
               elapsed = processed["elapsed"].as_int64();
            }
            cerr << " elapsed ";
            if (elapsed < 0) {
               cerr << "<unknown>";
            } else {
               cerr << elapsed;
            }
            cerr << " us\n";
         }

         if( status == "failed" ) {
            auto soft_except = processed["except"].as<std::optional<fc::exception>>();
            if( soft_except ) {
               elog("{}", soft_except->to_detail_string());
            }
         } else {
            const auto& actions = processed["action_traces"].get_array();
            for( const auto& a : actions ) {
               print_action_tree( a );
            }
            if (!tx_read && !tx_dry_run)
               wlog( "\rwarning: transaction executed locally, but may not be confirmed by the network yet" );
         }
      } else {
         cerr << fc::json::to_pretty_string( result ) << endl;
      }
} FC_CAPTURE_AND_RETHROW( "{}", fc::json::to_log_string(result) ) }

using std::cout;
/// Pushes `actions` in one transaction and prints the result per the standard transaction options. Returns the
/// node's response, or the unsent transaction under --dont-broadcast.
fc::variant send_actions(std::vector<chain::action>&& actions,
                         const std::vector<public_key_type>& signing_keys = std::vector<public_key_type>()) {
   std::ofstream out;
   if (tx_json_save_file.length()) {
      out.open(tx_json_save_file);
      FC_ASSERT(!out.fail(), "ERROR: Failed to create file \"{}\"", tx_json_save_file);
   }
   auto result = push_actions( std::move(actions), signing_keys);

   string jsonstr;
   if (tx_json_save_file.length()) {
      jsonstr = fc::json::to_pretty_string( result );
      out << jsonstr;
      out.close();
   }
   return_code = get_return_code( result );
   if( tx_print_json ) {
      if (jsonstr.length() == 0) {
         jsonstr = fc::json::to_pretty_string( result );
      }
      cout << jsonstr << endl;
   } else {
      print_result( result );
   }
   return result;
}

chain::permission_level to_permission_level(const std::string& s) {
   auto at_pos = s.find('@');
   return permission_level { name(s.substr(0, at_pos)), name(s.substr(at_pos + 1)) };
}

chain::action create_newaccount(const name& creator, const name& newaccount, authority owner, authority active) {
   return action {
      get_account_permissions(tx_permission, {creator,sysio::chain::config::active_name}),
      sysio::chain::newaccount{
         .creator      = creator,
         .name         = newaccount,
         .owner        = owner,
         .active       = active
      }
   };
}

chain::action create_action(const vector<permission_level>& authorization, const account_name& code, const action_name& act, const fc::variant& args) {
   return chain::action{authorization, code, act, variant_to_bin(code, act, args)};
}

fc::variant regproducer_variant(const account_name& producer, const public_key_type& key, const string& url, uint16_t location) {
   return fc::mutable_variant_object()
            ("producer", producer)
            ("producer_key", key)
            ("url", url)
            ("location", location)
            ;
}

chain::action create_transfer(const string& contract, const name& sender, const name& recipient, asset amount, const string& memo ) {

   auto transfer = fc::mutable_variant_object
      ("from", sender)
      ("to", recipient)
      ("quantity", amount)
      ("memo", memo);

   return action {
      get_account_permissions(tx_permission, {sender,sysio::chain::config::active_name}),
      name(contract), "transfer"_n, variant_to_bin( name(contract), "transfer"_n, transfer )
   };
}

chain::action create_setabi(const name& account, const bytes& abi) {
   return action {
      get_account_permissions(tx_permission, {account,sysio::chain::config::active_name}),
      setabi{
         .account   = account,
         .abi       = abi
      }
   };
}

chain::action create_setcode(const name& account, const bytes& code) {
   return action {
      get_account_permissions(tx_permission, {account,sysio::chain::config::active_name}),
      setcode{
         .account   = account,
         .vmtype    = 0,
         .vmversion = 0,
         .code      = code
      }
   };
}

/**
 * Build a @c sysio.roa::setsyscode action.
 *
 * Unlike the native @c "set code" (which sends the chain's own @c setcode authorized by the
 * target account), system-contract deployment is routed through @c sysio.roa: the privileged
 * roa contract performs the inline @c setcode + @c setpriv and then gifts exactly the RAM the
 * code consumes out of sysio's pool -- a conserving transfer, reclaimed on redeploy of smaller
 * code. The outer action is therefore authorized by @c sysio@active, not by the target account.
 *
 * The action data is packed against the live @c sysio.roa ABI (same path as @ref create_transfer),
 * so the bytes are byte-identical to what the chain serializer expects.
 *
 * @param account the account to deploy system code to (must already be under ROA management,
 *                i.e. carry a finite RAM quota -- giftram rejects an unlimited target)
 * @param code    the contract WASM bytes (empty to clear)
 * @return the unsigned setsyscode action
 */
chain::action create_setsyscode(const name& account, const bytes& code) {
   auto args = fc::mutable_variant_object
      ("account",   account)
      ("vmtype",    0)
      ("vmversion", 0)
      ("code",      fc::to_hex(code.data(), code.size()));
   return action {
      get_account_permissions(tx_permission, {"sysio"_n, sysio::chain::config::active_name}),
      "sysio.roa"_n, "setsyscode"_n,
      variant_to_bin( "sysio.roa"_n, "setsyscode"_n, args )
   };
}

/**
 * Build a @c sysio.roa::setsysabi action. The roa contract sets the abi via an inline @c setabi
 * and reconciles the gifted RAM exactly from sysio's pool (reclaimed if the new abi is smaller or
 * cleared). Authorized by @c sysio@active. See @ref create_setsyscode for the routing rationale.
 *
 * @param account the account to set the system ABI for
 * @param abi     the packed @c abi_def bytes, e.g. @c fc::raw::pack(abi_def) (empty to clear)
 * @return the unsigned setsysabi action
 */
chain::action create_setsysabi(const name& account, const bytes& abi) {
   auto args = fc::mutable_variant_object
      ("account", account)
      ("abi",     fc::to_hex(abi.data(), abi.size()));
   return action {
      get_account_permissions(tx_permission, {"sysio"_n, sysio::chain::config::active_name}),
      "sysio.roa"_n, "setsysabi"_n,
      variant_to_bin( "sysio.roa"_n, "setsysabi"_n, args )
   };
}

chain::action create_updateauth(const name& account, const name& permission, const name& parent, const authority& auth) {
   return action { get_account_permissions(tx_permission, {account,sysio::chain::config::active_name}),
                   updateauth{account, permission, parent, auth}};
}

chain::action create_deleteauth(const name& account, const name& permission) {
   return action { get_account_permissions(tx_permission, {account,sysio::chain::config::active_name}),
                   deleteauth{account, permission}};
}

chain::action create_linkauth(const name& account, const name& code, const name& type, const name& requirement) {
   return action { get_account_permissions(tx_permission, {account,sysio::chain::config::active_name}),
                   linkauth{account, code, type, requirement}};
}

chain::action create_unlinkauth(const name& account, const name& code, const name& type) {
   return action { get_account_permissions(tx_permission, {account,sysio::chain::config::active_name}),
                   unlinkauth{account, code, type}};
}

authority parse_json_authority(const std::string& authorityJsonOrFile) {
   fc::variant authority_var = json_from_file_or_string(authorityJsonOrFile);
   try {
      return authority_var.as<authority>();
   } SYS_RETHROW_EXCEPTIONS(authority_type_exception, "Invalid authority format '{}'",
                            fc::json::to_string(authority_var, fc::time_point::maximum()))
}

authority parse_json_authority_or_key(const std::string& authorityJsonOrFile) {
   if (is_public_key_str(authorityJsonOrFile)) {
      try {
         return authority(public_key_type::from_string(authorityJsonOrFile));
      } SYS_RETHROW_EXCEPTIONS(public_key_type_exception, "Invalid public key: {}", authorityJsonOrFile)
   } else {
      auto result = parse_json_authority(authorityJsonOrFile);
      result.sort_fields();
      SYS_ASSERT( sysio::chain::validate(result), authority_type_exception, "Authority failed validation! ensure that keys, accounts, and waits are sorted and that the threshold is valid and satisfiable!");
      return result;
   }
}

asset to_asset( account_name code, const string& s ) {
   static map< pair<account_name, sysio::chain::symbol_code>, sysio::chain::symbol> cache;
   auto a = asset::from_string( s );
   sysio::chain::symbol_code sym = a.get_symbol().to_symbol_code();
   auto it = cache.find( make_pair(code, sym) );
   auto sym_str = a.symbol_name();
   if ( it == cache.end() ) {
      auto json = call(get_currency_stats_func, fc::mutable_variant_object("json", false)
                       ("code", code)
                       ("symbol", sym_str)
      );
      auto obj = json.get_object();
      auto obj_it = obj.find( sym_str );
      if (obj_it != obj.end()) {
         auto result = obj_it->value().as<sysio::chain_apis::read_only::get_currency_stats_result>();
         auto p = cache.emplace( make_pair( code, sym ), result.max_supply.get_symbol() );
         it = p.first;
      } else {
         SYS_THROW(symbol_type_exception, "Symbol {} is not supported by token contract {}", sym_str, code);
      }
   }
   auto expected_symbol = it->second;
   if ( a.decimals() < expected_symbol.decimals() ) {
      auto factor = expected_symbol.precision() / a.precision();
      a = asset( a.get_amount() * factor, expected_symbol );
   } else if ( a.decimals() > expected_symbol.decimals() ) {
      SYS_THROW(symbol_type_exception, "Too many decimal digits in {}, only {} supported", fc::json::to_log_string(a), expected_symbol.decimals());
   } // else precision matches
   return a;
}

inline asset to_asset( const string& s ) {
   return to_asset( "sysio.token"_n, s );
}

/// Prints to stderr the authority an `updateauth` is about to set on `level`. Entries it adds or removes, compared with
/// `current`, are marked. `current` is the authority the node returned, null when the node lists no such permission.
void print_authority_change(const permission_level& level, const name& parent, const authority* current,
                            const authority& updated) {
   std::cerr << (current ? localized("Authority to set on '${actor}@${permission}', with '+' and '-' marking changes "
                                     "to the one returned by ${url}:",
                                     ("actor", level.actor)("permission", level.permission)("url", default_url))
                         : localized("Authority to set on '${actor}@${permission}', a permission not listed by ${url}:",
                                     ("actor", level.actor)("permission", level.permission)("url", default_url)))
             << '\n';
   if( !parent.empty() ) // `owner` has none
      std::cerr << "   parent: " << parent << '\n';
   std::cerr << "   threshold: " << updated.threshold << '\n';

   auto print_entries = [](std::string_view title, const auto& before, const auto& after, const auto& to_text) {
      std::cerr << "   " << title << ":\n";
      auto print_entry = [&](char mark, const auto& entry) {
         std::cerr << "    " << mark << ' ' << entry.weight << ' ' << to_text(entry) << '\n';
      };
      for( const auto& entry : before ) {
         if( !std::ranges::contains(after, entry) )
            print_entry('-', entry);
      }
      for( const auto& entry : after ) {
         print_entry(std::ranges::contains(before, entry) ? ' ' : '+', entry);
      }
   };
   const authority none;
   const authority& before = current ? *current : none;
   print_entries("keys", before.keys, updated.keys, [](const key_weight& k) { return k.key.to_string({}); });
   print_entries("accounts", before.accounts, updated.accounts, [](const permission_level_weight& a) {
      return a.permission.actor.to_string() + '@' + a.permission.permission.to_string();
   });
   std::cerr << std::flush;
}

/// Asks on the terminal whether to continue, and throws unless the answer is yes. Returns without asking when
/// `assume_yes` is set, or when stdin or stderr, where the question goes, is not a terminal.
void confirm_on_terminal(bool assume_yes) {
   if( assume_yes || !isatty(STDIN_FILENO) || !isatty(STDERR_FILENO) )
      return;
   std::cerr << localized("Continue? [y/N] ") << std::flush;
   string answer;
   std::getline( std::cin, answer, '\n' );
   SYSC_ASSERT( boost::iequals(answer, "y") || boost::iequals(answer, "yes"),
                "ERROR: Not confirmed, nothing was signed or sent" );
}

struct set_account_permission_subcommand {
   string account;
   string permission;
   string authority_json_or_file;
   string parent;
   bool add_code = false;
   bool remove_code = false;
   bool assume_yes = false;

   set_account_permission_subcommand(CLI::App* accountCmd) {
      auto permissions_cmd = accountCmd->add_subcommand("permission", localized("Set parameters dealing with account permissions"));
      permissions_cmd->add_option("account", account, localized("The account to set/delete a permission authority for"))->required();
      permissions_cmd->add_option("permission", permission, localized("The permission name to set/delete an authority for"))->required();
      permissions_cmd->add_option("authority", authority_json_or_file, localized("[delete] NULL, [create/update] public key, JSON string or filename defining the authority, [code] contract name"));
      permissions_cmd->add_option("parent", parent, localized("[create] The permission name of this parents permission, defaults to 'active'"));
      permissions_cmd->add_flag("--add-code", add_code, localized("[code] add '${code}' permission to specified permission authority", ("code", name(config::sysio_code_name))));
      permissions_cmd->add_flag("--remove-code", remove_code, localized("[code] remove '${code}' permission from specified permission authority", ("code", name(config::sysio_code_name))));
      permissions_cmd->add_flag("-y,--yes", assume_yes,
                                localized("[code] Do not ask to confirm the resulting authority, as when stdin or "
                                          "stderr is not a terminal"));

      add_standard_transaction_options(permissions_cmd, "account@active");

      permissions_cmd->callback([this] {
         SYSC_ASSERT( !(add_code && remove_code), "ERROR: Either --add-code or --remove-code can be set" );
         SYSC_ASSERT( (add_code ^ remove_code) || !authority_json_or_file.empty(), "ERROR: authority should be specified unless add or remove code permission" );

         authority auth;

         bool need_parent = parent.empty() && (name(permission) != name("owner"));
         bool need_auth = add_code || remove_code;

         if ( !need_auth && boost::iequals(authority_json_or_file, "null") ) {
            send_actions( { create_deleteauth(name(account), name(permission)) } );
            return;
         }

         if ( need_parent || need_auth ) {
            fc::variant json = call(get_account_func, fc::mutable_variant_object("account_name", account));
            auto res = json.as<sysio::chain_apis::read_only::get_account_results>();
            auto itr = std::find_if(res.permissions.begin(), res.permissions.end(), [&](const auto& perm) {
               return perm.perm_name == name(permission);
            });

            if ( need_parent ) {
               // see if we can auto-determine the proper parent
               if ( itr != res.permissions.end() ) {
                  parent = (*itr).parent.to_string();
               } else {
                  // if this is a new permission and there is no parent we default to "active"
                  parent = sysio::chain::config::active_name.to_string();
               }
            }

            if ( need_auth ) {
               auto actor = (authority_json_or_file.empty()) ? name(account) : name(authority_json_or_file);
               auto code_name = config::sysio_code_name;

               if ( itr != res.permissions.end() ) {
                  // fetch existing authority
                  auth = (*itr).required_auth;

                  auto code_perm = permission_level { actor, code_name };
                  auto itr2 = std::lower_bound(auth.accounts.begin(), auth.accounts.end(), code_perm, [&](const auto& perm_level, const auto& value) {
                     return perm_level.permission < value; // Safe since valid authorities must order the permissions in accounts in ascending order
                  });

                  if ( add_code ) {
                     if ( itr2 != auth.accounts.end() && itr2->permission == code_perm ) {
                        // authority already contains code permission, promote its weight to satisfy threshold
                        if ( (*itr2).weight < auth.threshold ) {
                           if ( auth.threshold > std::numeric_limits<weight_type>::max() ) {
                              std::cerr << "ERROR: Threshold is too high to be satisfied by sole code permission" << std::endl;
                              return;
                           }
                           std::cerr << localized("The weight of '${actor}@${code}' in '${permission}' permission authority will be increased up to threshold",
                                                  ("actor", actor)("code", code_name)("permission", permission)) << std::endl;
                           (*itr2).weight = static_cast<weight_type>(auth.threshold);
                        } else {
                           std::cerr << localized("ERROR: The permission '${permission}' already contains '${actor}@${code}'",
                                                  ("permission", permission)("actor", actor)("code", code_name)) << std::endl;
                           return ;
                        }
                     } else {
                        // add code permission to specified authority
                        if ( auth.threshold > std::numeric_limits<weight_type>::max() ) {
                           std::cerr << "ERROR: Threshold is too high to be satisfied by sole code permission" << std::endl;
                           return;
                        }
                        auth.accounts.insert( itr2, permission_level_weight {
                           .permission = { actor, code_name },
                           .weight = static_cast<weight_type>(auth.threshold)
                        });
                     }
                  } else {
                     if ( itr2 != auth.accounts.end() && itr2->permission == code_perm ) {
                        // remove code permission, if authority becomes empty by the removal of code permission, delete permission
                        auth.accounts.erase( itr2 );
                        if ( auth.keys.empty() && auth.accounts.empty() ) {
                           std::cerr << localized("The authority of '${account}@${permission}' returned by ${url} "
                                                  "holds only '${actor}@${code}'. The permission will be deleted.",
                                                  ("account", account)("permission", permission)("url", default_url)
                                                  ("actor", actor)("code", code_name)) << std::endl;
                           confirm_on_terminal(assume_yes);
                           send_actions( { create_deleteauth(name(account), name(permission)) } );
                           return;
                        }
                     } else {
                        // authority doesn't contain code permission
                        std::cerr << localized("ERROR: '${actor}@${code}' does not exist in '${permission}' permission authority",
                                               ("actor", actor)("code", code_name)("permission", permission)) << std::endl;
                        return;
                     }
                  }
               } else {
                  if ( add_code ) {
                     // create new permission including code permission
                     auth.threshold = 1;
                     auth.accounts.push_back( permission_level_weight {
                        .permission = { actor, code_name },
                        .weight = 1
                     });
                  } else {
                     // specified permission doesn't exist, so failed to remove code permission from it
                     std::cerr << localized("ERROR: The permission '${permission}' does not exist", ("permission", permission)) << std::endl;
                     return;
                  }
               }

               print_authority_change( {name(account), name(permission)}, name(parent),
                                       itr != res.permissions.end() ? &itr->required_auth : nullptr, auth );
               confirm_on_terminal(assume_yes);
            }
         }

         if ( !need_auth ) {
            auth = parse_json_authority_or_key(authority_json_or_file);
         }

         send_actions( { create_updateauth(name(account), name(permission), name(parent), auth) } );
      });
   }
};

struct set_action_permission_subcommand {
   string accountStr;
   string codeStr;
   string actionStr;
   string requirementStr;

   set_action_permission_subcommand(CLI::App* actionRoot) {
      auto permissions_cmd = actionRoot->add_subcommand("permission", localized("Set parameters dealing with account permissions"));
      permissions_cmd->add_option("account", accountStr, localized("The account to set/delete a permission authority for"))->required();
      permissions_cmd->add_option("code", codeStr, localized("The account that owns the code for the action"))->required();
      permissions_cmd->add_option("action", actionStr, localized("The name of the action [use ALL for all actions]"))->required();
      permissions_cmd->add_option("requirement", requirementStr, localized("The permission name required for executing the given action [use NULL to delete]"))->required();

      add_standard_transaction_options_plus_signing(permissions_cmd, "account@active");

      permissions_cmd->callback([this] {
         name account = name(accountStr);
         name code = name(codeStr);
         name action = (actionStr == "ALL") ? name{} : name(actionStr);
         bool is_delete = (requirementStr == "NULL");

         if (is_delete) {
            send_actions({create_unlinkauth(account, code, action)}, signing_keys_opt.get_keys());
         } else {
            name requirement = name(requirementStr);
            send_actions({create_linkauth(account, code, action, requirement)}, signing_keys_opt.get_keys());
         }
      });
   }
};


bool local_port_used() {
    using namespace boost::asio;

    io_context io_ctx;
    local::stream_protocol::endpoint endpoint(wallet_url.substr(strlen("unix://")));
    local::stream_protocol::socket socket(io_ctx);
    boost::system::error_code ec;
    socket.connect(endpoint, ec);

    return !ec;
}

void try_local_port(uint32_t duration) {
   using namespace std::chrono;
   auto start_time = duration_cast<std::chrono::milliseconds>( system_clock::now().time_since_epoch() ).count();
   while ( !local_port_used()) {
      if (duration_cast<std::chrono::milliseconds>( system_clock::now().time_since_epoch()).count() - start_time > duration ) {
         std::cerr << "Unable to connect to " << key_store_executable_name << ", if " << key_store_executable_name << " is running please kill the process and try again.\n";
         throw connection_exception(fc::log_messages{FC_LOG_MESSAGE(error, "Unable to connect to {}", key_store_executable_name)});
      }
   }
}

void ensure_kiod_running(CLI::App* app) {
    if (no_auto_kiod)
        return;
    // get, version, net, convert do not require kiod

    if (tx_skip_sign || app->got_subcommand("get") || app->got_subcommand("version") || app->got_subcommand("net") || app->got_subcommand("convert"))
        return;
    if (app->get_subcommand("create")->got_subcommand("key")) // create key does not require wallet
       return;
    if (!app->get_subcommand("sign")->get_subcommands().empty()) // sign em_digest etc. take their key, not the wallet's
       return;
    if (app->get_subcommand("multisig")->got_subcommand("review")) // multisig review does not require wallet
       return;
    if (auto* subapp = app->get_subcommand("system")) {
       if (subapp->got_subcommand("listproducers")) // system list* do not require wallet
         return;
    }

    if (local_port_used())
       return;

    // Parse unix socket path from wallet_url
    std::string socket_path;
    std::filesystem::path data_dir_path;
    if (wallet_url.starts_with("unix://")) {
        socket_path = wallet_url.substr(strlen("unix://"));
        auto socket_abs_path = std::filesystem::path(socket_path);
        data_dir_path = socket_abs_path.parent_path();
        socket_path = socket_abs_path.filename().string();
    } else {
        // HTTP/HTTPS URLs - don't auto-launch
        return;
    }

    const std::filesystem::path parent_path = fc::program_path().parent_path();
    auto binPath = parent_path / key_store_executable_name;
    if (!std::filesystem::exists(binPath)) {
        binPath = parent_path.parent_path() / "kiod"/ key_store_executable_name;
    }

    if (std::filesystem::exists(binPath)) {
        namespace bp = boost::process::v1;
        binPath = std::filesystem::canonical(binPath);

        vector<std::string> pargs;
        pargs.push_back("--data-dir");
        pargs.push_back(data_dir_path.string());

        if (!wallet_dir.empty()) {
          pargs.push_back("--wallet-dir");
          pargs.push_back(std::filesystem::absolute(wallet_dir));
        }

        pargs.push_back("--http-server-address");
        pargs.push_back("");
        pargs.push_back("--unix-socket-path");
        pargs.push_back(socket_path);

        bp::child ksys(binPath.string(), pargs,
                                     bp::std_in.close(),
                                     bp::std_out > bp::null,
                                     bp::std_err > bp::null);
        if (ksys.running()) {
            std::cerr << binPath << " launched" << std::endl;
            ksys.detach();
            try_local_port(2000);
        } else {
            std::cerr << "No wallet service listening on " << wallet_url << ". Failed to launch " << binPath << std::endl;
        }
    } else {
        std::cerr << "No wallet service listening on "
                  << ". Cannot automatically start " << key_store_executable_name << " because " << key_store_executable_name << " was not found." << std::endl;
    }
}


CLI::callback_t obsoleted_option_host_port = [](CLI::results_t) {
   std::cerr << localized("Host and port options (-H, --wallet-host, etc.) have been replaced with -u/--url and --wallet-url\n"
                          "Use for example -u http://localhost:8888 or --url https://example.invalid/\n");
   exit(1);
   return false;
};

struct register_producer_subcommand {
   string producer_str;
   string producer_key_str;
   string url;
   uint16_t loc = 0;

   register_producer_subcommand(CLI::App* actionRoot) {
      auto register_producer = actionRoot->add_subcommand("regproducer", localized("Register a new producer"));
      register_producer->add_option("account", producer_str, localized("The account to register as a producer"))->required();
      register_producer->add_option("producer_key", producer_key_str, localized("The producer's public key"))->required();
      register_producer->add_option<string>("url", url, localized("The URL where info about producer can be found"))->capture_default_str();
      register_producer->add_option("location", loc, localized("Relative location for purpose of nearest neighbor scheduling"))->capture_default_str();
      add_standard_transaction_options_plus_signing(register_producer, "account@active");


      register_producer->callback([this] {
         public_key_type producer_key;
         try {
            producer_key = public_key_type::from_string(producer_key_str);
         } SYS_RETHROW_EXCEPTIONS(public_key_type_exception, "Invalid producer public key: {}", producer_key_str)

         auto regprod_var = regproducer_variant(name(producer_str), producer_key, url, loc );
         auto accountPermissions = get_account_permissions(tx_permission, {name(producer_str), sysio::chain::config::active_name});
         send_actions({create_action(accountPermissions, sysio::chain::config::system_account_name, "regproducer"_n, regprod_var)}, signing_keys_opt.get_keys());
      });
   }
};

/// `create account`: the native `newaccount` action, which only a privileged creator may send.
struct create_account_subcommand {
   string creator;
   string account_name;
   string owner_key_str;
   string active_key_str;

   create_account_subcommand(CLI::App* actionRoot) {
      auto createAccount = actionRoot->add_subcommand("account",
         localized("Create a new account with the native newaccount action; the creator must be a privileged account "
                   "(a tier-1 node owner uses \"system newuser\" instead)"));
      createAccount->add_option("creator", creator, localized("The name of the account creating the new account"))->required();
      createAccount->add_option("name", account_name, localized("The name of the new account"))->required();
      createAccount->add_option("OwnerKey", owner_key_str, localized("The owner public key, permission level, or authority for the new account"))->required();
      createAccount->add_option("ActiveKey", active_key_str, localized("The active public key, permission level, or authority for the new account"));

      add_standard_transaction_options_plus_signing(createAccount, "creator@active");

      createAccount->callback([this] {
         authority owner, active;
            if( owner_key_str.find('{') != string::npos ) {
               try{
                  owner = parse_json_authority_or_key(owner_key_str);
               } SYS_RETHROW_EXCEPTIONS( explained_exception, "Invalid owner authority: {}", owner_key_str )
            } else if( owner_key_str.find('@') != string::npos ) {
               try {
                  owner = authority(to_permission_level(owner_key_str));
            } SYS_RETHROW_EXCEPTIONS(explained_exception, "Invalid owner permission level: {}", owner_key_str)
         } else {
            try {
               owner = authority(public_key_type::from_string(owner_key_str));
            } SYS_RETHROW_EXCEPTIONS(public_key_type_exception, "Invalid owner public key: {}", owner_key_str);
         }

         if (active_key_str.empty()) {
            active = owner;
         } else if (active_key_str.find('{') != string::npos) {
            try{
               active = parse_json_authority_or_key(active_key_str);
               } SYS_RETHROW_EXCEPTIONS( explained_exception, "Invalid active authority: {}", owner_key_str )
            }else if( active_key_str.find('@') != string::npos ) {
               try {
                  active = authority(to_permission_level(active_key_str));
            } SYS_RETHROW_EXCEPTIONS(explained_exception, "Invalid active permission level: {}", active_key_str)
         } else {
            try {
               active = authority(public_key_type::from_string(active_key_str));
            } SYS_RETHROW_EXCEPTIONS(public_key_type_exception, "Invalid active public key: {}", active_key_str);
         }

         auto create = create_newaccount(name(creator), name(account_name), owner, active);

         // New logic: Always just send the create action.
         send_actions({ create }, signing_keys_opt.get_keys());
      });
   }
};


struct unregister_producer_subcommand {
   string producer_str;

   unregister_producer_subcommand(CLI::App* actionRoot) {
      auto unregister_producer = actionRoot->add_subcommand("unregprod", localized("Unregister an existing producer"));
      unregister_producer->add_option("account", producer_str, localized("The account to unregister as a producer"))->required();
      add_standard_transaction_options_plus_signing(unregister_producer, "account@active");

      unregister_producer->callback([this] {
         fc::variant act_payload = fc::mutable_variant_object()
                  ("producer", producer_str);

         auto accountPermissions = get_account_permissions(tx_permission, {name(producer_str), sysio::chain::config::active_name});
         send_actions({create_action(accountPermissions, sysio::chain::config::system_account_name, "unregprod"_n, act_payload)}, signing_keys_opt.get_keys());
      });
   }
};

/// `system listproducers`: the sysio.system `producers` table in rank order, read through its `prodrank` index.
struct list_producers_subcommand {
   /// Column widths of the text listing; the url is last and unpadded.
   static constexpr int producer_width = 13;
   static constexpr int status_width   = 9;
   static constexpr int location_width = 9;
   static constexpr int key_width      = 57;

   /// A `producers` row's state: `inactive` when parked or terminated, `demoted` when on standby for unserved rounds.
   enum class producer_status { active, demoted, inactive };

   bool print_json = false;
   uint32_t limit = 50;
   uint32_t time_limit_ms = 0;
   std::string lower;

   static producer_status status_of(const fc::variant& row) {
      if (!row["is_active"].as_bool())
         return producer_status::inactive;
      if (row["is_demoted"].as_bool())
         return producer_status::demoted;
      return producer_status::active;
   }

   list_producers_subcommand(CLI::App* actionRoot) {
      CLI::App* list_producers =
         actionRoot->add_subcommand("listproducers", localized("List registered producers in rank order"));
      list_producers->add_flag("--json,-j", print_json, localized("Output in JSON format"));
      list_producers->add_option("-l,--limit", limit, localized("The maximum number of rows to return"));
      list_producers->add_option("-L,--lower", lower,
         localized("Lower bound key printed by the previous page, defaults to the first producer"));
      list_producers->add_option("--time-limit", time_limit_ms, localized("Limit time of execution in milliseconds"));
      list_producers->callback([this] {
         fc::mutable_variant_object mo;
         mo("json", true)
           ("code", config::system_account_name)
           ("table", sysio_system::table_producers)
           ("index_name", sysio_system::index_prodrank)
           ("limit", limit)
           ("values_only", true);
         if( !lower.empty() ) mo("lower_bound", lower);
         if( time_limit_ms != 0 ) mo("time_limit_ms", time_limit_ms);
         const fc::variant raw_result = call(get_table_func, mo);
         if ( print_json ) {
            std::cout << fc::json::to_pretty_string(raw_result) << std::endl;
            return;
         }
         const sysio::chain_apis::read_only::get_table_rows_result result =
            raw_result.as<sysio::chain_apis::read_only::get_table_rows_result>();
         if ( result.rows.empty() && !result.more ) {
            std::cout << "No producers found" << std::endl;
            return;
         }
         std::cout << std::left << std::setw(producer_width) << "Producer" << ' '
                   << std::setw(status_width) << "Status" << ' '
                   << std::setw(location_width) << "Location" << ' '
                   << std::setw(key_width) << "Producer key" << " Url\n";
         for ( const fc::variant& row : result.rows ) {
            std::cout << std::left << std::setw(producer_width) << row["owner"].as_string() << ' '
                      << std::setw(status_width) << magic_enum::enum_name(status_of(row)) << ' '
                      << std::setw(location_width) << row["location"].as_uint64() << ' '
                      << std::setw(key_width) << row["producer_key"].as_string() << ' '
                      << clean_output(row["url"].as_string()) << '\n';
         }
         // Single-quoted so it pastes into a shell: the key is a JSON object of number and name strings.
         if ( result.more )
            std::cout << "-L '" << clean_output( result.next_key ) << "' for more" << std::endl;
      });
   }
};

/// `system newuser`: a tier-1 node owner creates an account it sponsors through `sysio.roa::newuser`. The contract
/// names the account `<creator>.<generated>` from the number of the block that executes it and returns the name.
/// clio prints the name as final only when the trace comes from a block, as it does with --retry-num-blocks; the
/// name in a speculative trace is printed as provisional, since the block that includes the transaction decides it.
struct new_user_subcommand {
   string creator_str;
   string public_key_str;
   string nonce_str;

   /// The name `sysio.roa::newuser` returned in a trace, and whether that trace came from a block.
   struct new_account {
      std::string name;
      bool        from_block = false;
   };

   /// The new account in an executed `result`, if its trace carries the decoded return value.
   static std::optional<new_account> find_new_account(const fc::variant& result) {
      if (!result.is_object() || !result.get_object().contains("processed"))
         return {};
      const fc::variant&        processed        = result["processed"];
      const fc::variant_object& processed_object = processed.get_object();
      if (!processed_object.contains("action_traces"))
         return {};
      const bool from_block =
         processed_object.contains("producer_block_id") && !processed["producer_block_id"].is_null();
      for (const fc::variant& trace : processed["action_traces"].get_array()) {
         const fc::variant_object& trace_object = trace.get_object();
         const fc::variant_object& act          = trace["act"].get_object();
         if (name(trace["receiver"].as_string()) == config::roa_account_name &&
             name(act["name"].as_string()) == sysio_roa::action_newuser && trace_object.contains("return_value_data")) {
            return new_account{trace["return_value_data"].as_string(), from_block};
         }
      }
      return {};
   }

   new_user_subcommand(CLI::App* actionRoot) {
      CLI::App* new_user = actionRoot->add_subcommand("newuser",
         localized("Create an account sponsored by a tier-1 node owner through sysio.roa, "
                   "named <creator>.<generated>"));
      new_user->add_option("creator", creator_str,
                           localized("The tier-1 node owner sponsoring the account"))->required();
      new_user->add_option("public_key", public_key_str,
                           localized("The public key for the new account's owner and active permissions"))->required();
      new_user->add_option("--nonce", nonce_str,
                           localized("A name the creator has not sponsored with before, defaults to a random one"));
      add_standard_transaction_options_plus_signing(new_user, "creator@active");

      new_user->callback([this] {
         public_key_type public_key;
         try {
            public_key = public_key_type::from_string(public_key_str);
         } SYS_RETHROW_EXCEPTIONS(public_key_type_exception, "Invalid public key: {}", public_key_str)

         const name creator(creator_str);
         const name nonce = nonce_str.empty() ? generate_random_name() : name(nonce_str);
         const fc::variant act_payload = fc::mutable_variant_object()
            ("creator", creator)
            ("nonce", nonce)
            ("pubkey", public_key);
         const vector<chain::permission_level> permissions =
            get_account_permissions(tx_permission, {creator, config::active_name});
         const fc::variant result =
            send_actions({create_action(permissions, config::roa_account_name, sysio_roa::action_newuser, act_payload)},
                         signing_keys_opt.get_keys());
         if (tx_print_json || return_code != 0)
            return;
         const std::optional<new_account> account = find_new_account(result);
         if (!account)
            return;
         if (account->from_block) {
            std::cout << localized("new account: ${account}", ("account", account->name)) << std::endl;
         } else {
            std::cout << localized("provisional account name: ${account} (the block that includes the transaction "
                                   "decides the name; --retry-num-blocks 1 waits for it)", ("account", account->name))
                      << std::endl;
         }
      });
   }
};

struct get_schedule_subcommand {
   bool print_json = false;

   void print(const char* name, const fc::variant& schedule) {
      if (schedule.is_null()) {
         printf("%s schedule empty\n\n", name);
         return;
      }
      printf("%s schedule version %s\n", name, schedule["version"].as_string().c_str());
      printf("    %-13s %s\n", "Producer", "Producer Authority");
      printf("    %-13s %s\n", "=============", "==================");
      for( auto& row: schedule["producers"].get_array() ) {
         if( row.get_object().contains("block_signing_key") ) {
            // pre 2.0
            printf( "    %-13s %s\n", row["producer_name"].as_string().c_str(), row["block_signing_key"].as_string().c_str() );
         } else {
            printf( "    %-13s ", row["producer_name"].as_string().c_str() );
            auto a = row["authority"].as<block_signing_authority>();
            static_assert( std::is_same<decltype(a), std::variant<block_signing_authority_v0>>::value,
                           "Updates maybe needed if block_signing_authority changes" );
            block_signing_authority_v0 auth = std::get<block_signing_authority_v0>(a);
            printf( "%s\n", fc::json::to_string( auth, fc::time_point::maximum() ).c_str() );
         }
      }
      printf("\n");
   }

   get_schedule_subcommand(CLI::App* actionRoot) {
      auto get_schedule = actionRoot->add_subcommand("schedule", localized("Retrieve the producer schedule"));
      get_schedule->add_flag("--json,-j", print_json, localized("Output in JSON format"));
      get_schedule->callback([this] {
         auto result = call(get_schedule_func, fc::mutable_variant_object());
         if ( print_json ) {
            std::cout << fc::json::to_pretty_string(result) << std::endl;
            return;
         }
         print("active", result["active"]);
         print("pending", result["pending"]);
      });
   }
};

struct get_transaction_id_subcommand {
   string trx_to_check;

   get_transaction_id_subcommand(CLI::App* actionRoot) {
      auto get_transaction_id = actionRoot->add_subcommand("transaction_id", localized("Get transaction id given transaction object"));
      get_transaction_id->add_option("transaction", trx_to_check, localized("The JSON string or filename defining the transaction which transaction id we want to retrieve"))->required();

      get_transaction_id->callback([&] {
         try {
            fc::variant trx_var = json_from_file_or_string(trx_to_check);
            if( trx_var.is_object() ) {
               fc::variant_object& vo = trx_var.get_object();
               // if actions.data & actions.hex_data provided, use the hex_data since only currently support unexploded data
               if( vo.contains("actions") ) {
                  if( vo["actions"].is_array() ) {
                     fc::mutable_variant_object mvo{vo};
                     fc::variants& action_variants = mvo["actions"].get_array();
                     for( auto& action_v : action_variants ) {
                        if( !action_v.is_object() ) {
                           std::cerr << "Empty 'action' in transaction" << endl;
                           return;
                        }
                        fc::variant_object& action_vo = action_v.get_object();
                        if( action_vo.contains( "data" ) && action_vo.contains( "hex_data" ) ) {
                           fc::mutable_variant_object maction_vo{action_vo};
                           maction_vo["data"] = maction_vo["hex_data"];
                           action_vo = maction_vo;
                           vo = mvo;
                        } else if( action_vo.contains( "data" ) ) {
                           if( !action_vo["data"].is_string() ) {
                              std::cerr << "get transaction_id only supports un-exploded 'data' (hex form)" << std::endl;
                              return;
                           }
                        }
                     }
                  } else {
                     std::cerr << "transaction JSON 'actions' is not an array" << std::endl;
                     return;
                  }
               } else {
                  std::cerr << "transaction JSON does not include 'actions'" << std::endl;
                  return;
               }
               auto trx = trx_var.as<transaction>();
               transaction_id_type id = trx.id();
               if( id == transaction().id() ) {
                  std::cerr << "file/string does not represent a transaction" << std::endl;
               } else {
                  std::cout << id.str() << std::endl;
               }
            } else {
               std::cerr << "file/string does not represent a transaction" << std::endl;
            }
         } SYS_RETHROW_EXCEPTIONS(transaction_type_exception, "Fail to parse transaction JSON '{}'", trx_to_check)
      });
   }
};

/// A `system` subcommand named after a sysio.system claim action whose only argument is the claiming account, which
/// also authorizes it: `claimpay` and `claimnodedis`.
struct system_claim_subcommand {
   string account;
   name   claim_action;

   system_claim_subcommand(CLI::App* actionRoot, name action_name, std::string_view description)
      : claim_action(action_name) {
      CLI::App* claim =
         actionRoot->add_subcommand(claim_action.to_string(), localized(std::string(description).c_str()));
      claim->add_option("account", account, localized("The claiming account"))->required();
      add_standard_transaction_options_plus_signing(claim, "account@active");

      claim->callback([this] {
         const fc::variant act_payload = fc::mutable_variant_object()
                  ("account_name", account);
         const vector<chain::permission_level> permissions =
            get_account_permissions(tx_permission, {name(account), config::active_name});
         send_actions({create_action(permissions, config::system_account_name, claim_action, act_payload)},
                      signing_keys_opt.get_keys());
      });
   }
};

struct protocol_features_t {
   std::string names;
   std::unordered_map<std::string, std::string> digests {}; // from name to digest
};

protocol_features_t get_supported_protocol_features() {
   protocol_features_t results;

   auto prot_features = call(producer_get_supported_protocol_features_func, fc::mutable_variant_object("exclude_disabled", true)
       ("exclude_unactivatable", true)
    );

   if ( !prot_features.is_array() ) {
      std::cerr << "protocol features not an array" << endl;
      return {};
   }
   fc::variants& feature_variants = prot_features.get_array();

   for( auto& feature_v : feature_variants ) {
      if( !feature_v.is_object() ) {
         std::cerr << "feature_v not an object" << endl;
         return {};
      }
      fc::variant_object& feature_vo = feature_v.get_object();
      if( !feature_vo.contains( "feature_digest" ) ) {
         std::cerr << "feature_digest is missing" << std::endl;
         return {};
      }
      if( !feature_vo["feature_digest"].is_string() ) {
         std::cerr << "feature_digest not a string" << std::endl;
         return {};
      }
      auto digest = feature_vo["feature_digest"].as_string();

      if( !feature_vo.contains( "specification" ) ) {
         std::cerr << "specification is missing" << std::endl;
         return {};
      }
      if( !feature_vo["specification"].is_array() ) {
         std::cerr << "specification not an array" << std::endl;
         return {};
      }
      const fc::variants& spec_variants = feature_vo["specification"].get_array();
      if ( spec_variants.size() != 1 ) {
         std::cerr << "specification array size " << spec_variants.size() << " not 1 " <<  std::endl;
         return {};
      }
      if ( !spec_variants[0].is_object() ) {
         std::cerr << "spec_variants[0] not an object" << endl;
         return {};
      }
      const fc::variant_object& spec_vo = spec_variants[0].get_object();
      if ( !spec_vo.contains( "value" ) ) {
         std::cerr << "value is missing" << endl;
         return {};
      }
      if ( !spec_vo["value"].is_string() ) {
         std::cerr << "value not a string" << std::endl;
         return {};
      }
      auto name = spec_vo["value"].as_string();

      results.names += name;
      results.names += "\n";
      results.digests.emplace(name, digest);
   }

   return results;
};

struct activate_subcommand {
   string feature_name_str;
   std::string account_str = "sysio";
   std::string permission_str = "sysio";

   activate_subcommand(CLI::App* actionRoot) {
      auto activate = actionRoot->add_subcommand("activate", localized("Activate protocol feature by name"));
      activate->add_option("feature",  feature_name_str, localized("The name, can be found from \"clio get supported_protoctol_features\" command"))->required();
      activate->add_option("-a,--account", account_str, localized("The contract account name, default is sysio"));
      activate->add_option("-p,--permission", permission_str, localized("The permission level to authorize, default is sysio"));
      activate->fallthrough(false);

      activate->callback([this] {
         string action="activate";
         string data;
         std::locale loc;
         vector<std::string> permissions = { permission_str };
         for(auto & c : feature_name_str) c = std::toupper(c, loc);
         protocol_features_t supported_features;
         supported_features = get_supported_protocol_features();
         if( supported_features.digests.find(feature_name_str) != supported_features.digests.end() ){
            std::string digest = supported_features.digests[feature_name_str];
            data =  "[\"" + digest + "\"]";
         } else {
            std::cerr << feature_name_str << " is unknown. Following protocol features are supported" << std::endl << std::endl;
            std::cerr << supported_features.names << std::endl;
            return;
         }
         fc::variant action_args_var;
         action_args_var = json_from_file_or_string(data, fc::json::parse_type::relaxed_parser);
         auto accountPermissions = get_account_permissions(permissions);
         send_actions({chain::action{accountPermissions, name(account_str), name(action),
                                     variant_to_bin( name(account_str), name(action), action_args_var ) }}, signing_keys_opt.get_keys());
      });
   }
};

// ——— External wallet keys ———
// An Ethereum (EM) or Solana (ED) key is held by an external wallet. The commands below take the key the way the
// wallet exports it and sign exactly what that wallet signs, so a script can act for the wallet without a browser.

/// `--private-key` help for a command that takes an EM key.
constexpr std::string_view em_private_key_help =
   "PVT_EM_... or a raw 0x Ethereum hex secret. Omit to enter it at the prompt; passing it here exposes the secret in "
   "ps/shell history";
/// `--private-key` help for a command that takes an ED key.
constexpr std::string_view ed_private_key_help =
   "PVT_ED_... or the base58 Solana secret key. Omit to enter it at the prompt; passing it here exposes the secret in "
   "ps/shell history";
/// `--private-key` help for a command that takes an EM or an ED key.
constexpr std::string_view external_private_key_help =
   "PVT_EM_..., a raw 0x Ethereum hex secret, or PVT_ED_ followed by the base58 Solana secret key. Omit to enter it "
   "at the prompt; passing it here exposes the secret in ps/shell history";

/// Number of hex characters in a sha256 digest.
constexpr std::size_t sha256_hex_length = 2 * sizeof(fc::sha256);

/// `text`, or the private key typed at a hidden prompt when `text` is empty. The prompt goes to stderr, so stdout
/// carries only the command's output.
std::string private_key_text_or_prompt(std::string text) {
   if (text.empty()) {
      std::cerr << localized("private key: ");
      fc::set_console_echo(false);
      std::getline(std::cin, text, '\n');
      fc::set_console_echo(true);
      std::cerr << std::endl;
   }
   return text;
}

/// `text` parsed as a private key of `type` (`unknown`: the type its PVT_ prefix names), checked by deriving its public
/// key: a secret that decodes can still be no key, such as a secp256k1 scalar of zero or one not below the curve order.
/// Any failure becomes a bare "Invalid private key", as for `wallet import`: fc's decoders can quote their input (the
/// base58 decoder quotes all of it), and clio prints the exception, so a mistyped secret would otherwise reach the
/// terminal or a log.
fc::crypto::private_key parse_private_key(const std::string& text, fc::crypto::private_key::key_type type) {
   try {
      auto key = fc::crypto::private_key::from_string(text, type);
      static_cast<void>(key.get_public_key());
      return key;
   } catch (...) {
      SYS_THROW(private_key_type_exception, "Invalid private key");
   }
}

/// Characters JSON allows before a value.
constexpr std::string_view json_whitespace = " \t\r\n";
/// First character of a JSON object; every transaction, packed or not, is one.
constexpr char json_object_open = '{';

/// Whether a `clio sign` argument can be a transaction: JSON object text, or the name of an existing file. Nothing
/// else is handed to the transaction parser, whose errors quote their input, so a mistyped key is never printed.
bool looks_like_transaction(const std::string& text) {
   const auto first = text.find_first_not_of(json_whitespace);
   std::error_code ec;
   return (first != std::string::npos && text[first] == json_object_open) || std::filesystem::is_regular_file(text, ec);
}

/// An external wallet key whose type its text names (PVT_EM_... or PVT_ED_...), or else the raw hex secret of an
/// Ethereum key. Other Wire key types parse too; a caller that needs an EM or ED key refuses them.
fc::crypto::private_key parse_external_private_key(const std::string& text) {
   const std::string_view wire_private_prefix = fc::crypto::constants::private_key_base_prefix;
   return parse_private_key(text, text.starts_with(wire_private_prefix) ? fc::crypto::private_key::key_type::unknown
                                                                        : fc::crypto::private_key::key_type::em);
}

/// Hex characters in a raw Ethereum secret: the 32-byte secp256k1 secret an Ethereum wallet exports.
constexpr std::size_t ethereum_secret_hex_length = 2 * sizeof(fc::em::private_key_secret);

/// Whether `text` is a raw Ethereum secret as a wallet exports it: 64 hex characters, with or without 0x. No WIF key
/// matches, since WIF is base58 and at most 52 characters long.
bool is_raw_ethereum_secret(const std::string& text) {
   const std::string hex = fc::trim_hex_prefix(text);
   return hex.size() == ethereum_secret_hex_length &&
          std::ranges::all_of(hex, [](unsigned char c) { return std::isxdigit(c) != 0; });
}

/// A `wallet import` key: a raw Ethereum secret is an EM key; any other text is the type its PVT_ prefix names, or a
/// legacy WIF K1 key.
fc::crypto::private_key parse_wallet_private_key(const std::string& text) {
   return parse_private_key(text, is_raw_ethereum_secret(text) ? fc::crypto::private_key::key_type::em
                                                               : fc::crypto::private_key::key_type::unknown);
}

/// A 32-byte sha256 digest given as 64 hex characters, with an optional 0x prefix.
fc::sha256 parse_sha256_hex(std::string text) {
   if (text.rfind("0x", 0) == 0 || text.rfind("0X", 0) == 0)
      text = text.substr(2);
   SYSC_ASSERT(text.size() == sha256_hex_length, "ERROR: digest must be a 32-byte sha256 (64 hex chars, 0x optional)");
   return fc::sha256(text);
}

/// `sign em_digest`: sign a 32-byte sha256 digest with an EM key the way nodeop checks an EM transaction signature.
struct sign_em_digest_subcommand {
   string digest_hex;
   string private_key_text;

   explicit sign_em_digest_subcommand(CLI::App* sign_cmd) {
      auto cmd = sign_cmd->add_subcommand(
         "em_digest",
         localized("Sign a 32-byte sha256 digest with an EM key (EIP-191 personal_sign), printing SIG_EM_"));
      cmd->add_option("digest", digest_hex, localized("32-byte sha256 digest, 64 hex chars (0x optional)"))->required();
      cmd->add_option("--private-key", private_key_text, localized(em_private_key_help.data()))->expected(0, 1);
      cmd->callback([this] {
         const auto digest = parse_sha256_hex(digest_hex);
         const auto key = parse_private_key(private_key_text_or_prompt(private_key_text),
                                            fc::crypto::private_key::key_type::em);
         // private_key::sign dispatches to em::sign_sha256, which wraps the digest in the EIP-191 personal_sign
         // envelope before secp256k1 -- identical to what MetaMask produces and to what nodeop recovers. Emit the
         // prefixed SIG_EM_ form, which is what `clio push transaction --signature` and send_transaction2 expect.
         std::cout << localized("Signature: ${sig}", ("sig", key.sign(digest).to_string({}, true))) << std::endl;
      });
   }
};

/// `sign em_digest_recover`: the PUB_EM_ key that made an `em_digest` signature over a digest.
struct sign_em_digest_recover_subcommand {
   string signature_text;
   string digest_hex;

   explicit sign_em_digest_recover_subcommand(CLI::App* sign_cmd) {
      auto cmd = sign_cmd->add_subcommand(
         "em_digest_recover", localized("Recover the PUB_EM_ from a SIG_EM_ over a 32-byte sha256 digest (EIP-191)"));
      cmd->add_option("signature", signature_text, localized("SIG_EM_... signature to recover from"))->required();
      cmd->add_option("digest", digest_hex, localized("32-byte sha256 digest, 64 hex chars (0x optional)"))->required();
      cmd->callback([this] {
         const auto sig = fc::crypto::signature::from_string(signature_text, fc::crypto::signature::sig_type::em);
         const auto digest = parse_sha256_hex(digest_hex);
         // public_key::recover dispatches to em::recover, which applies the same EIP-191 envelope before recovery.
         // Emit the prefixed PUB_EM_ form so it compares directly against a key registered in an account's authority.
         const auto pub = fc::crypto::public_key::recover(sig, digest);
         std::cout << localized("Public key: ${key}", ("key", pub.to_string({}, true))) << std::endl;
      });
   }
};

/// How one key type's wallet signs a text message, for its `sign <key type>_message` command.
struct wallet_message_scheme {
   fc::crypto::private_key::key_type key_type;         ///< The one key type the command takes.
   std::string_view                  command;          ///< The `sign` subcommand.
   std::string_view                  description;      ///< Its help line.
   std::string_view                  private_key_help; ///< Its `--private-key` help.
};

/// An Ethereum wallet's message signature: EIP-191 personal_sign over the message bytes (MetaMask personal_sign,
/// ethers signMessage).
constexpr wallet_message_scheme em_wallet_message{
   fc::crypto::private_key::key_type::em, "em_message",
   "Sign a text message with an EM key as an Ethereum wallet does (EIP-191 personal_sign over the UTF-8 bytes), "
   "printing JSON",
   em_private_key_help};

/// A Solana wallet's message signature: ed25519 over the raw message bytes (signMessage).
constexpr wallet_message_scheme ed_wallet_message{
   fc::crypto::private_key::key_type::ed, "ed_message",
   "Sign a text message with an ED key as a Solana wallet does (ed25519 over the UTF-8 bytes, signMessage), "
   "printing JSON",
   ed_private_key_help};

/// Sign `message` as `key`'s wallet signs a message: EIP-191 personal_sign over the bytes for an EM key, ed25519
/// over the raw bytes for an ED key. Nothing is hashed with sha256 first: the wallet signs the message itself.
///
/// @throws fc::invalid_arg_exception for any other key type.
fc::crypto::signature sign_wallet_message(const fc::crypto::private_key& key, std::span<const uint8_t> message) {
   using key_type = fc::crypto::private_key::key_type;
   switch (key.type()) {
      case key_type::em:
         return fc::crypto::signature(fc::crypto::signature::storage_type(
            key.get<fc::em::private_key_shim>().sign_keccak256(fc::crypto::ethereum::hash_user_message(message))));
      case key_type::ed:
         return fc::crypto::signature(fc::crypto::signature::storage_type(
            key.get<fc::crypto::ed::private_key_shim>().sign_raw(message.data(), message.size())));
      default:
         FC_THROW_EXCEPTION(fc::invalid_arg_exception, "no wallet message signature for a {} key",
                            std::string{magic_enum::enum_name(key.type())});
   }
}

/// `sign em_message` / `sign ed_message`: sign text as one key type's wallet signs a message, for off-chain checks
/// such as an account API that sponsors an account only for a request the funding wallet signed.
struct sign_wallet_message_subcommand {
   string message;
   string private_key_text;

   sign_wallet_message_subcommand(CLI::App* sign_cmd, const wallet_message_scheme& scheme) {
      auto cmd = sign_cmd->add_subcommand(std::string{scheme.command}, localized(scheme.description.data()));
      cmd->add_option("--message", message, localized("The exact text to sign, as UTF-8"))->required();
      cmd->add_option("--private-key", private_key_text, localized(scheme.private_key_help.data()))->expected(0, 1);
      cmd->callback([this, key_type = scheme.key_type] {
         const auto key = parse_private_key(private_key_text_or_prompt(private_key_text), key_type);
         const std::span<const uint8_t> bytes{reinterpret_cast<const uint8_t*>(message.data()), message.size()};
         fc::mutable_variant_object out;
         out("pub_key", key.get_public_key().to_string({}, true))
            ("sig", sign_wallet_message(key, bytes).to_string({}, true))
            ("message", message);
         std::cout << fc::json::to_pretty_string(out) << std::endl;
      });
   }
};

/// sysio.authex identifiers clio sends.
namespace authex {
constexpr auto account           = "sysio.authex"_n;
constexpr auto action_createlink = "createlink"_n;
} // namespace authex

/// `system createlink`: link an Ethereum or Solana key to an account. createlink accepts a link only with that key's
/// signature over `<public key>|<account>|<chain kind>|<nonce>|<WIRE chain ID>|createlink auth v2`; this signs it the way the key's
/// wallet would (MetaMask personal_sign for EM, Solana signMessage for ED), through the host helper the contract
/// tests share, and sends createlink authorized by the account.
struct createlink_subcommand {
   string   account_str;
   string   private_key_text;
   uint64_t nonce = 0;

   explicit createlink_subcommand(CLI::App* system_cmd) {
      auto cmd = system_cmd->add_subcommand(
         "createlink", localized("Link an Ethereum or Solana key to an account: sign the sysio.authex::createlink "
                                 "proof with the key and send createlink"));
      cmd->add_option("account", account_str, localized("The account to link the key to"))->required();
      cmd->add_option("--private-key", private_key_text, localized(external_private_key_help.data()))->expected(0, 1);
      auto nonce_opt = cmd->add_option(
         "--nonce", nonce,
         localized("Milliseconds since the Unix epoch, signed into the proof; createlink accepts it at most 10 minutes "
                   "before the block that runs it (default: the head block time)"));
      add_standard_transaction_options_plus_signing(cmd, "account@active");
      cmd->callback([this, nonce_opt] {
         namespace authex_link = sysio::opp::depot::authex_link;
         const name account(account_str);
         SYSC_ASSERT(account.to_string() == account_str, "ERROR: ${account} is not a valid account name",
                     ("account", account_str));
         const auto key = parse_external_private_key(private_key_text_or_prompt(private_key_text));
         const auto pub = key.get_public_key();
         // createlink pairs only EM with EVM and ED with SVM: any other key type is refused here, before sending.
         const auto chain_kind = authex_link::chain_kind_for(pub);
         const auto info = get_info();
         const uint64_t proof_nonce = nonce_opt->count() > 0 ? nonce
            : info.head_block_time.time_since_epoch().count() / fc::milliseconds(1).count();
         const auto args = fc::mutable_variant_object()
            ("chain_kind", sysio::opp::types::ChainKind_Name(chain_kind))
            ("account", account)
            ("sig", authex_link::sign(key, account.to_string(), chain_kind, proof_nonce, info.chain_id).to_string({}, true))
            ("pub_key", pub.to_string({}, true))
            ("nonce", proof_nonce);
         const auto permissions = get_account_permissions(tx_permission, {account, config::active_name});
         send_actions({create_action(permissions, authex::account, authex::action_createlink, args)},
                      signing_keys_opt.get_keys());
      });
   }
};

void get_account( const string& accountName, const string& coresym, bool json_format ) {
   fc::variant json;
   if (coresym.empty()) {
      json = call(get_account_func, fc::mutable_variant_object("account_name", accountName));
   }
   else {
      json = call(get_account_func, fc::mutable_variant_object("account_name", accountName)("expected_core_symbol", symbol::from_string(coresym)));
   }

   auto res = json.as<sysio::chain_apis::read_only::get_account_results>();
   if (!json_format) {
      if(res.privileged) std::cout << "privileged: true" << std::endl;

      constexpr size_t indent_size = 5;
      const string indent(indent_size, ' ');

      std::cout << "permissions: " << std::endl;
      unordered_map<name, vector<name>/*children*/> tree;
      vector<name> roots; //we don't have multiple roots, but we can easily handle them here, so let's do it just in case
      unordered_map<name, sysio::chain_apis::permission> cache;
      for ( auto& perm : res.permissions ) {
         if ( perm.parent ) {
            tree[perm.parent].push_back( perm.perm_name );
         } else {
            roots.push_back( perm.perm_name );
         }
         auto name = perm.perm_name; //keep copy before moving `perm`, since thirst argument of emplace can be evaluated first
         // looks a little crazy, but should be efficient
         cache.insert( std::make_pair(name, std::move(perm)) );
      }

      using dfs_fn_t = std::function<void (const sysio::chain_apis::permission&, int)>;
      std::function<void (account_name, int, dfs_fn_t&)> dfs_exec = [&]( account_name name, int depth, dfs_fn_t& f ) -> void {
         auto& p = cache.at(name);

         f(p, depth);
         auto it = tree.find( name );
         if (it != tree.end()) {
            auto& children = it->second;
            sort( children.begin(), children.end() );
            for ( auto& n : children ) {
               // we have a tree, not a graph, so no need to check for already visited nodes
               dfs_exec( n, depth+1, f );
            }
         } // else it's a leaf node
      };

      dfs_fn_t print_auth = [&]( const sysio::chain_apis::permission& p, int depth ) -> void {
         std::cout << indent << std::string(depth*3, ' ') << p.perm_name << ' ' << std::setw(5) << p.required_auth.threshold << ":    ";

         const char *sep = "";
         for ( auto it = p.required_auth.keys.begin(); it != p.required_auth.keys.end(); ++it ) {
            std::cout << sep << it->weight << ' ' << it->key.to_string({});
            sep = ", ";
         }
         for ( auto& acc : p.required_auth.accounts ) {
            std::cout << sep << acc.weight << ' ' << acc.permission.actor.to_string() << '@' << acc.permission.permission.to_string();
            sep = ", ";
         }
         std::cout << std::endl;
      };
      std::sort(roots.begin(), roots.end());
      for ( auto r : roots ) {
         dfs_exec( r, 0, print_auth );
      }
      std::cout << std::endl;

      std::cout << "permission links: " << std::endl;
      dfs_fn_t print_links = [&](const sysio::chain_apis::permission& p, int) -> void {
         if (p.linked_actions) {
            if (!p.linked_actions->empty()) {
               std::cout << indent << p.perm_name.to_string() + ":" << std::endl;
               for ( auto it = p.linked_actions->begin(); it != p.linked_actions->end(); ++it ) {
                  auto action_value = it->action ? it->action->to_string() : std::string("*");
                  std::cout << indent << indent << it->account << "::" << action_value << std::endl;
               }
            }
         }
      };

      for ( auto r : roots ) {
         dfs_exec( r, 0, print_links);
      }

      // print linked actions
      std::cout << indent << "sysio.any: " << std::endl;
      for (const auto& it : res.sysio_any_linked_actions) {
         auto action_value = it.action ? it.action->to_string() : std::string("*");
         std::cout << indent << indent << it.account << "::" << action_value << std::endl;
      }

      std::cout << std::endl;

      auto to_pretty_net = []( int64_t nbytes, uint8_t width_for_units = 5 ) {
         if(nbytes == -1) {
             // special case. Treat it as unlimited
             return std::string("unlimited");
         }

         string unit = "bytes";
         double bytes = static_cast<double> (nbytes);
         if (bytes >= 1024 * 1024 * 1024 * 1024ll) {
             unit = "TiB";
             bytes /= 1024 * 1024 * 1024 * 1024ll;
         } else if (bytes >= 1024 * 1024 * 1024) {
             unit = "GiB";
             bytes /= 1024 * 1024 * 1024;
         } else if (bytes >= 1024 * 1024) {
             unit = "MiB";
             bytes /= 1024 * 1024;
         } else if (bytes >= 1024) {
             unit = "KiB";
             bytes /= 1024;
         }
         std::stringstream ss;
         ss << setprecision(4);
         ss << bytes << " ";
         if( width_for_units > 0 )
            ss << std::left << setw( width_for_units );
         ss << unit;
         return ss.str();
      };



      std::cout << "memory: " << std::endl
                << indent << "quota: " << std::setw(15) << to_pretty_net(res.ram_quota) << "  used: " << std::setw(15) << to_pretty_net(res.ram_usage) << std::endl << std::endl;

      std::cout << "net bandwidth: " << std::endl;

      /// A signed duration of `nmicro` microseconds, in the largest unit its magnitude exceeds one of.
      auto to_pretty_duration = []( int64_t nmicro, uint8_t width_for_units = 5 ) {
         string unit = "us";
         double micro = static_cast<double>(nmicro);
         const double magnitude = std::abs( micro );

         if( magnitude > 1000000*60*60ll ) {
            micro /= 1000000*60*60ll;
            unit = "hr";
         }
         else if( magnitude > 1000000*60 ) {
            micro /= 1000000*60;
            unit = "min";
         }
         else if( magnitude > 1000000 ) {
            micro /= 1000000;
            unit = "sec";
         }
         else if( magnitude > 1000 ) {
            micro /= 1000;
            unit = "ms";
         }
         std::stringstream ss;
         ss << setprecision(4);
         ss << micro << " ";
         if( width_for_units > 0 )
            ss << std::left << setw( width_for_units );
         ss << unit;
         return ss.str();
      };

      /// A CPU amount or limit of `nmicro` microseconds, where -1 means unlimited.
      auto to_pretty_time = [&to_pretty_duration]( int64_t nmicro, uint8_t width_for_units = 5 ) {
         if(nmicro == -1) {
            // special case. Treat it as unlimited
            return std::string("unlimited");
         }
         return to_pretty_duration( nmicro, width_for_units );
      };

      std::cout << std::fixed << setprecision(3);
      std::cout << indent << std::left << std::setw(11) << "used:" << std::right << std::setw(18);
      if( res.net_limit.current_used ) {
         std::cout << to_pretty_net(*res.net_limit.current_used) << "\n";
      } else {
         std::cout << to_pretty_net(res.net_limit.used) << "    ( out of date )\n";
      }
      std::cout << indent << std::left << std::setw(11) << "available:" << std::right << std::setw(18) << to_pretty_net( res.net_limit.available ) << "\n";
      std::cout << indent << std::left << std::setw(11) << "limit:"     << std::right << std::setw(18) << to_pretty_net( res.net_limit.max ) << "\n";
      std::cout << std::endl;

      std::cout << "cpu bandwidth:" << std::endl;

      std::cout << std::fixed << setprecision(3);
      std::cout << indent << std::left << std::setw(11) << "used:" << std::right << std::setw(18);
      if( res.cpu_limit.current_used ) {
         std::cout << to_pretty_time(*res.cpu_limit.current_used) << "\n";
      } else {
         std::cout << to_pretty_time(res.cpu_limit.used) << "    ( out of date )\n";
      }
      std::cout << indent << std::left << std::setw(11) << "available:" << std::right << std::setw(18) << to_pretty_time( res.cpu_limit.available ) << "\n";
      std::cout << indent << std::left << std::setw(11) << "limit:"     << std::right << std::setw(18) << to_pretty_time( res.cpu_limit.max ) << "\n";
      std::cout << std::endl;

      if( res.subjective_cpu_bill_limit ) {
         const auto& cpu_bill = *res.subjective_cpu_bill_limit;
         std::cout << "subjective cpu bandwidth:" << std::endl;
         std::cout << indent << std::left << std::setw(11) << "used:"
                   << std::right << std::setw(18) << to_pretty_time( cpu_bill.used ) << "\n";
         // The allowance is a signed adjustment the node adds to an account's objective CPU, so -1 is 1 us less,
         // not unlimited.
         std::cout << indent << std::left << std::setw(11) << "allowed:"
                   << std::right << std::setw(18) << to_pretty_duration( cpu_bill.max ) << "\n";
         std::cout << std::endl;
      }

      if( res.subjective_net_bill_limit ) {
         const auto& net_bill = *res.subjective_net_bill_limit;
         std::cout << "subjective net bandwidth:" << std::endl;
         std::cout << indent << std::left << std::setw(11) << "used:"
                   << std::right << std::setw(18) << to_pretty_net( net_bill.used ) << "\n";
         std::cout << indent << std::left << std::setw(11) << "allowed:"
                   << std::right << std::setw(18) << to_pretty_net( net_bill.max ) << "\n";
         std::cout << std::endl;
      }

      if( res.core_liquid_balance ) {
         std::cout << res.core_liquid_balance->get_symbol().name() << " balances: " << std::endl;
         std::cout << indent << std::left << std::setw(11)
                   << "liquid:" << std::right << std::setw(18) << *res.core_liquid_balance << std::endl;
         std::cout << std::endl;
      }

      std::cout << std::endl;
   } else {
      std::cout << fc::json::to_pretty_string(json) << std::endl;
   }
}

CLI::callback_t header_opt_callback = [](CLI::results_t res) {
   vector<string>::iterator itr;

   for (itr = res.begin(); itr != res.end(); itr++) {
       http_config.headers.push_back(*itr);
   }

   return true;
};

CLI::callback_t abi_files_overide_callback = [](CLI::results_t account_abis) {
   for (vector<string>::iterator itr = account_abis.begin(); itr != account_abis.end(); ++itr) {
      size_t delim = itr->find(":");
      std::string acct_name, abi_path;
      if (delim != std::string::npos) {
         acct_name = itr->substr(0, delim);
         abi_path = itr->substr(delim + 1);
      }
      if (acct_name.length() == 0 || abi_path.length() == 0) {
         std::cerr << "please specify --abi-file in form of <contract name>:<abi file path>.\n";
         return false;
      }
      abi_files_override[name(acct_name)] = abi_path;
   }
   return true;
};

struct set_url_no_trailing_slash {
   std::string& url;
   set_url_no_trailing_slash(std::string& bind_arg) : url(bind_arg) {}
   void operator()(const std::string& from) const {
      url = from;
      if (url.size() && url.back()=='/') url.resize(url.size()-1); // remove trailing slash
   }
};

struct get_block_params {
   string blockArg;
   bool get_bhs = false;
   bool get_binfo = false;
   bool get_braw  = false;
   bool get_bheader = false;
   bool get_bheader_extensions = false;
};

int main( int argc, char** argv ) {

   fc::logger::default_logger().set_log_level(fc::log_level::debug);

   setlocale(LC_CTYPE, "C.UTF-8");

   // GET ENV OVERRIDE VARS
   if (auto env_nodeop_url = getenv("NODEOP_URL"); env_nodeop_url) {
      default_url = env_nodeop_url;
   }

   if (auto env_wallet_url = getenv("WALLET_URL"); env_wallet_url) {
      default_wallet_url = env_wallet_url;
   }

   wallet_url = default_wallet_url;

   if (auto env_wallet_dir = getenv("WALLET_DIR"); env_wallet_dir) {
      wallet_dir = env_wallet_dir;
   }

   CLI::App app{"Command Line Interface to SYSIO Client"};

   // custom leap formatter
   auto fmt = std::make_shared<CLI::LeapFormatter>();
   app.formatter(fmt);

   // enable help-all, display help on error
   app.set_help_all_flag("--help-all", "Show all help");
   app.failure_message(CLI::FailureMessage::help);
   app.require_subcommand();

   // Hide obsolete options by putting them into a group with an empty name.
   app.add_option( "-H,--host", obsoleted_option_host_port, localized("The host where ${n} is running", ("n", node_executable_name)) )->group("");
   app.add_option( "-p,--port", obsoleted_option_host_port, localized("The port where ${n} is running", ("n", node_executable_name)) )->group("");
   app.add_option( "--wallet-dir", wallet_dir, localized("Override the default wallet directory") )->default_str("")->group("");
   app.add_option( "--wallet-host", obsoleted_option_host_port, localized("The host where ${k} is running", ("k", key_store_executable_name)) )->group("");
   app.add_option( "--wallet-port", obsoleted_option_host_port, localized("The port where ${k} is running", ("k", key_store_executable_name)) )->group("");

   app.add_option_function<std::string>( "-u,--url", set_url_no_trailing_slash(::default_url),
      localized( "The http/https URL where ${n} is running", ("n", node_executable_name)))->default_str(::default_url);
   app.add_option_function<std::string>( "--wallet-url", set_url_no_trailing_slash(wallet_url),
      localized("The http/https URL where ${k} is running", ("k", key_store_executable_name)))->default_str(::default_wallet_url);

   app.add_option( "--abi-file", abi_files_overide_callback, localized("In form of <contract name>:<abi file path>, use a local abi file for serialization and deserialization instead of getting the abi data from the blockchain; repeat this option to pass multiple abi files for different contracts"))->type_size(0, 1000);
   app.add_option( "-r,--header", header_opt_callback, localized("Pass specific HTTP header; repeat this option to pass multiple headers"));
   app.add_flag( "-n,--no-verify", http_config.no_verify_cert, localized("Don't verify peer certificate when using HTTPS"));
   app.add_flag( "--no-auto-" + string(key_store_executable_name), no_auto_kiod, localized("Don't automatically launch a ${k} if one is not currently running", ("k", key_store_executable_name)));
   app.parse_complete_callback([&app]{ ensure_kiod_running(&app);});

   app.add_flag( "-v,--verbose", verbose, localized("Output verbose errors and action console output"));
   app.add_flag("--print-request", http_config.print_request, localized("Print HTTP request to STDERR"));
   app.add_flag("--print-response", http_config.print_response, localized("Print HTTP response to STDERR"));
   app.add_flag("--http-verbose", http_config.verbose, localized("Print HTTP verbose information to STDERR"));
   app.add_flag("--http-trace", http_config.trace, localized("Print HTTP debug trace information to STDERR"));

   { // generate-completion subcommand
      auto completion_cmd = app.add_subcommand("generate-completion", localized("Generate shell completion script"));
      completion_cmd->require_subcommand();

      auto gen_bash = [&]() { no_auto_kiod = true; generate_bash_completion(app); };
      completion_cmd->add_subcommand("bash", localized("Generate bash completion script. clio generate-completion bash > ~/.local/share/bash-completion/completions/clio"))->callback(gen_bash);
      auto gen_zsh = [&]() { no_auto_kiod = true; generate_zsh_completion(app); };
      completion_cmd->add_subcommand("zsh", localized("Generate zsh completion script. clio generate-completion zsh > ~/.config/zsh/completions/_clio"))->callback(gen_zsh);
      auto gen_fish = [&]() { no_auto_kiod = true; generate_fish_completion(app); };
      completion_cmd->add_subcommand("fish", localized("Generate fish completion script. clio generate-completion fish > ~/.config/fish/completions/clio.fish"))->callback(gen_fish);
   }

   auto version_cmd = app.add_subcommand("version", localized("Retrieve version information"));
   version_cmd->require_subcommand();

   version_cmd->add_subcommand("client", localized("Retrieve basic version information of the client"))->callback([] {
      std::cout << sysio::version::version_client() << '\n';
   });

   version_cmd->add_subcommand("full", localized("Retrieve full version information of the client"))->callback([] {
     std::cout << sysio::version::version_full() << '\n';
   });

   // Create subcommand
   auto create_cmd = app.add_subcommand("create", localized("Create various items, on and off the blockchain"));
   create_cmd->require_subcommand();

   bool r1 = false;
   bool k1 = false;
   bool em = false;
   bool sol = false;
   string key_file;
   bool print_console = false;
   // create key
   auto create_key_cmd = create_cmd->add_subcommand("key", localized("Create a new keypair and print the public and private keys"))->callback( [&r1, &k1, &em, &sol, &key_file, &print_console](){
      if (key_file.empty() && !print_console) {
         std::cerr << "ERROR: Either indicate a file using \"--file\" or pass \"--to-console\"" << std::endl;
         return;
      }

      // --k1/--r1/--em/--sol are mutually exclusive (enforced by CLI11 ->excludes()
      // below, so any combination is a non-zero parse error). No flag => the default
      // K1 key in its legacy unprefixed form; --k1 => the same K1 key in the prefixed
      // PVT_K1_/PUB_K1_ form; --r1/--em/--sol => that curve (always prefixed).
      auto kt = crypto::private_key::key_type::k1;
      if      (sol) kt = crypto::private_key::key_type::ed;   // Solana ed25519
      else if (em)  kt = crypto::private_key::key_type::em;   // Ethereum-style secp256k1 (MetaMask personal_sign)
      else if (r1)  kt = crypto::private_key::key_type::r1;

      // K1 has a legacy unprefixed form; --k1 requests the prefixed PVT_K1_/PUB_K1_
      // form. r1/em/ed are only ever emitted in their prefixed (PVT_*_/PUB_*_) form.
      const bool include_prefix = (kt != crypto::private_key::key_type::k1) || k1;

      auto pk    = private_key_type::generate(kt);
      auto privs = pk.to_string({}, include_prefix);
      auto pubs  = pk.get_public_key().to_string({}, include_prefix);
      if (print_console) {
         std::cout << localized("Private key: ${key}", ("key",  privs) ) << std::endl;
         std::cout << localized("Public key: ${key}", ("key", pubs ) ) << std::endl;
      } else {
         std::cerr << localized("saving keys to ${filename}", ("filename", key_file)) << std::endl;
         fc::write_secure_file(key_file, localized("Private key: ${key}", ("key", privs)) + "\n" +
                                            localized("Public key: ${key}", ("key", pubs)) + "\n");
      }
   });
   auto k1_flag  = create_key_cmd->add_flag( "--k1", k1, "Generate a key using the K1 curve (Bitcoin) with PUB_K1_ & PVT_K1_ prefix instead of legacy"  );
   auto r1_flag  = create_key_cmd->add_flag( "--r1", r1, "Generate a key using the R1 curve (iPhone), instead of the K1 curve (Bitcoin)"  );
   auto em_flag  = create_key_cmd->add_flag( "--em", em, "Generate an EM key (Ethereum-style secp256k1, PUB_EM_/PVT_EM_) for MetaMask/external personal_sign"  );
   auto sol_flag = create_key_cmd->add_flag( "--sol", sol, "Generate a Solana key (ed25519, PUB_ED_/PVT_ED_) for external Solana signers"  );
   // --k1/--r1/--em/--sol are mutually exclusive; selecting more than one is a usage error.
   k1_flag->excludes(r1_flag)->excludes(em_flag)->excludes(sol_flag);
   r1_flag->excludes(em_flag)->excludes(sol_flag);
   em_flag->excludes(sol_flag);
   create_key_cmd->add_option("-f,--file", key_file, localized("Name of file to write private/public key output to. (Must be set, unless \"--to-console\" is passed"));
   create_key_cmd->add_flag( "--to-console", print_console, localized("Print private/public keys to console."));

   // create account
   auto createAccount = create_account_subcommand( create_cmd );

   // convert subcommand
   auto convert_cmd = app.add_subcommand("convert", localized("Pack and unpack transactions")); // TODO also add converting action args based on abi from here ?
   convert_cmd->require_subcommand();

   // pack transaction
   string plain_signed_transaction_json;
   bool pack_action_data_flag = false;
   auto pack_transaction_cmd = convert_cmd->add_subcommand("pack_transaction", localized("From plain signed JSON to packed form"));
   pack_transaction_cmd->add_option("transaction", plain_signed_transaction_json, localized("The plain signed JSON (string)"))->required();
   pack_transaction_cmd->add_flag("--pack-action-data", pack_action_data_flag, localized("Pack all action data within transaction, needs interaction with ${n}", ("n", node_executable_name)));
   pack_transaction_cmd->callback([&] {
      fc::variant trx_var = json_from_file_or_string( plain_signed_transaction_json );
      if( pack_action_data_flag ) {
         signed_transaction trx;
         try {
            abi_serializer::from_variant( trx_var, trx, abi_serializer_resolver, abi_serializer::create_yield_function( abi_serializer_max_time ) );
         } SYS_RETHROW_EXCEPTIONS( transaction_type_exception, "Invalid transaction format: '{}'",
                                   fc::json::to_string(trx_var, fc::time_point::maximum()))
         std::cout << fc::json::to_pretty_string( packed_transaction( trx, packed_transaction::compression_type::none )) << std::endl;
      } else {
         try {
            signed_transaction trx = trx_var.as<signed_transaction>();
            std::cout << fc::json::to_pretty_string( fc::variant( packed_transaction( trx, packed_transaction::compression_type::none ))) << std::endl;
         } SYS_RETHROW_EXCEPTIONS( transaction_type_exception, "Fail to convert transaction, --pack-action-data likely needed" )
      }
   });

   // unpack transaction
   string packed_transaction_json;
   bool unpack_action_data_flag = false;
   auto unpack_transaction_cmd = convert_cmd->add_subcommand("unpack_transaction", localized("From packed to plain signed JSON form"));
   unpack_transaction_cmd->add_option("transaction", packed_transaction_json, localized("The packed transaction JSON (string containing packed_trx and optionally compression fields)"))->required();
   unpack_transaction_cmd->add_flag("--unpack-action-data", unpack_action_data_flag, localized("Unpack all action data within transaction, needs interaction with ${n}", ("n", node_executable_name)));
   unpack_transaction_cmd->callback([&] {
      fc::variant packed_trx_var = json_from_file_or_string( packed_transaction_json );
      packed_transaction packed_trx;
      try {
         packed_trx = to_packed_transaction( packed_trx_var );
      } SYS_RETHROW_EXCEPTIONS( transaction_type_exception, "Invalid packed transaction format: '{}'",
                                fc::json::to_string(packed_trx_var, fc::time_point::maximum()))
      signed_transaction strx = packed_trx.get_signed_transaction();
      fc::variant trx_var;
      if( unpack_action_data_flag ) {
         abi_serializer::to_variant( strx, trx_var, abi_serializer_resolver, abi_serializer_max_time );
      } else {
         trx_var = strx;
      }
      std::cout << fc::json::to_pretty_string( trx_var ) << std::endl;
   });

   // pack action data
   string unpacked_action_data_account_string;
   string unpacked_action_data_name_string;
   string unpacked_action_data_string;
   auto pack_action_data_cmd = convert_cmd->add_subcommand("pack_action_data", localized("From JSON action data to packed form"));
   pack_action_data_cmd->add_option("account", unpacked_action_data_account_string, localized("The name of the account hosting the contract"))->required();
   pack_action_data_cmd->add_option("name", unpacked_action_data_name_string, localized("The name of the function called by this action"))->required();
   pack_action_data_cmd->add_option("unpacked_action_data", unpacked_action_data_string, localized("The action data expressed as JSON"))->required();
   pack_action_data_cmd->callback([&] {
      fc::variant unpacked_action_data_json = json_from_file_or_string(unpacked_action_data_string);
      bytes packed_action_data_string;
      try {
         packed_action_data_string = variant_to_bin(name(unpacked_action_data_account_string), name(unpacked_action_data_name_string), unpacked_action_data_json);
      } SYS_RETHROW_EXCEPTIONS(transaction_type_exception, "Fail to parse unpacked action data JSON")
      std::cout << fc::to_hex(packed_action_data_string.data(), packed_action_data_string.size()) << std::endl;
   });

   // unpack action data
   string packed_action_data_account_string;
   string packed_action_data_name_string;
   string packed_action_data_string;
   auto unpack_action_data_cmd = convert_cmd->add_subcommand("unpack_action_data", localized("From packed to JSON action data form"));
   unpack_action_data_cmd->add_option("account", packed_action_data_account_string, localized("The name of the account that hosts the contract"))->required();
   unpack_action_data_cmd->add_option("name", packed_action_data_name_string, localized("The name of the function that's called by this action"))->required();
   unpack_action_data_cmd->add_option("packed_action_data", packed_action_data_string, localized("The action data expressed as packed hex string"))->required();
   unpack_action_data_cmd->callback([&] {
      SYS_ASSERT( packed_action_data_string.size() >= 2, transaction_type_exception, "No packed_action_data found" );
      vector<char> packed_action_data_blob(packed_action_data_string.size()/2);
      fc::from_hex(packed_action_data_string, packed_action_data_blob.data(), packed_action_data_blob.size());
      fc::variant unpacked_action_data_json = bin_to_variant(name(packed_action_data_account_string), name(packed_action_data_name_string), packed_action_data_blob);
      std::cout << fc::json::to_pretty_string(unpacked_action_data_json) << std::endl;
   });

   string abi_file_name;
   auto abi_to_hash_cmd = convert_cmd->add_subcommand("abi_to_hash", localized("From abi file to hash"));
   abi_to_hash_cmd->add_option("abi-file", abi_file_name, localized("The ABI file name"))->required();
   abi_to_hash_cmd->callback([&] {
      SYS_ASSERT( std::filesystem::exists( abi_file_name ), abi_file_not_found, "ABI file not found: {}", abi_file_name  );
      auto abi_bytes = fc::raw::pack(fc::json::from_file(abi_file_name).as<abi_def>());
      auto abi_hash = fc::sha256::hash( abi_bytes.data(), abi_bytes.size() );
      std::cout << "ABI hash: " << abi_hash.str() << std::endl;
   });

   string wasm_file_name;
   auto wasm_to_hash_cmd = convert_cmd->add_subcommand("wasm_to_hash", localized("From WASM file to hash"));
   wasm_to_hash_cmd->add_option("wasm-file", wasm_file_name, localized("The WASM file name"))->required();
   wasm_to_hash_cmd->callback([&] {
      SYS_ASSERT( std::filesystem::exists( wasm_file_name ), wasm_file_not_found, "WASM file not found: {}", wasm_file_name );
      std::string wasm_str;
      fc::read_file_contents(wasm_file_name, wasm_str);
      SYS_ASSERT( !wasm_str.empty(), wasm_file_not_found, "Empty WASM file: {}", wasm_file_name );
      const string binary_wasm_header("\x00\x61\x73\x6d\x01\x00\x00\x00", 8);
      SYSC_ASSERT( wasm_str.starts_with(binary_wasm_header),
                   "ERROR: ${file} doesn't look like a binary WASM file. Is it something else, like WAST?",
                   ("file", wasm_file_name) );
      auto wasm_hash = fc::sha256::hash(wasm_str.data(), wasm_str.size());
      std::cout << "WASM hash: " << wasm_hash.str() << std::endl;
   });

   // ---- convert keccak256 ----
   string keccak_input;
   bool keccak_hex_input = false;
   auto keccak_cmd = convert_cmd->add_subcommand("keccak256", localized("Compute Keccak-256 hash of input data"));
   keccak_cmd->add_option("data", keccak_input, localized("Input data (text by default, or hex with --hex)"))->required();
   keccak_cmd->add_flag("--hex", keccak_hex_input, localized("Interpret input as hex-encoded bytes"));
   keccak_cmd->callback([&] {
      std::vector<uint8_t> bytes;
      if (keccak_hex_input) {
         bytes = fc::from_hex(keccak_input);
      } else {
         bytes.assign(keccak_input.begin(), keccak_input.end());
      }
      auto hash = fc::crypto::keccak256::hash(std::span<const uint8_t>(bytes.data(), bytes.size()));
      std::cout << hash.str() << std::endl;
   });

   // ---- convert sha256 ----
   string sha256_input;
   bool sha256_hex_input = false;
   auto sha256_cmd = convert_cmd->add_subcommand("sha256", localized("Compute SHA-256 hash of input data"));
   sha256_cmd->add_option("data", sha256_input, localized("Input data (text by default, or hex with --hex)"))->required();
   sha256_cmd->add_flag("--hex", sha256_hex_input, localized("Interpret input as hex-encoded bytes"));
   sha256_cmd->callback([&] {
      std::vector<char> bytes;
      if (sha256_hex_input) {
         auto hb = fc::from_hex(sha256_input);
         bytes.assign(hb.begin(), hb.end());
      } else {
         bytes.assign(sha256_input.begin(), sha256_input.end());
      }
      auto hash = fc::sha256::hash(bytes.data(), bytes.size());
      std::cout << hash.str() << std::endl;
   });

   string k1_private_key;
   auto k1_private_key_cmd = convert_cmd->add_subcommand("k1_private_key", localized("Generate all forms of K1 key"));
   k1_private_key_cmd->add_option("--private-key", k1_private_key, localized("Private key in to import, prompts if not provided"))->expected(0, 1);
   k1_private_key_cmd->add_option("-f,--file", key_file, localized("Name of file to write private/public key output to. (Must be set, unless \"--to-console\" is passed"));
   k1_private_key_cmd->add_flag( "--to-console", print_console, localized("Print private/public keys to console."));
   k1_private_key_cmd->callback([&k1_private_key, &key_file, &print_console] {
      if (key_file.empty() && !print_console) {
         std::cerr << "ERROR: Either indicate a file using \"--file\" or pass \"--to-console\"" << std::endl;
         return;
      }
      if (k1_private_key.empty()) {
         std::cout << localized("private key: ");
         fc::set_console_echo(false);
         std::getline(std::cin, k1_private_key, '\n');
         fc::set_console_echo(true);
         std::cout << std::endl;
      }
      auto privk = fc::crypto::private_key::from_string(k1_private_key, fc::crypto::private_key::key_type::k1);
      auto pubk  = privk.get_public_key();
      if (print_console) {
         std::cout << localized("Private key: ${key}", ("key", privk.to_string({})) ) << std::endl;
         std::cout << localized("Public key: ${key}", ("key", pubk.to_string({}) ) ) << std::endl;
         std::cout << localized("Private key: ${key}", ("key", privk.to_string({}, true)) ) << std::endl;
         std::cout << localized("Public key: ${key}", ("key", pubk.to_string({}, true) ) ) << std::endl;
      } else {
         std::cerr << localized("saving keys to ${filename}", ("filename", key_file)) << std::endl;
         fc::write_secure_file(key_file,
                               localized("Private key: ${key}", ("key", privk.to_string({}))) + "\n" +
                                  localized("Public key: ${key}", ("key", pubk.to_string({}))) + "\n" +
                                  localized("Private key: ${key}", ("key", privk.to_string({}, true))) + "\n" +
                                  localized("Public key: ${key}", ("key", pubk.to_string({}, true))) + "\n");
      }
   });

   string k1_public_key;
   auto k1_public_key_cmd = convert_cmd->add_subcommand("k1_public_key", localized("Generate both forms of K1 public key"));
   k1_public_key_cmd->add_option("public-key", k1_public_key, localized("Public key in to convert"))->required();
   k1_public_key_cmd->callback([&k1_public_key] {
      auto pubk = fc::crypto::public_key::from_string(k1_public_key, fc::crypto::public_key::key_type::k1);
      std::cout << localized("Public key: ${key}", ("key", pubk.to_string({}) ) ) << std::endl;
      std::cout << localized("Public key: ${key}", ("key", pubk.to_string({}, true) ) ) << std::endl;
   });

   // EM (Ethereum-style secp256k1) key import: a raw Ethereum secret (what MetaMask exports) as a Wire PVT_EM_ key,
   // through libfc's own em path, the same code the chain runs. Signing with an external wallet's key is under `sign`.
   string em_private_key;
   auto em_private_key_cmd = convert_cmd->add_subcommand("em_private_key", localized("Convert a raw Ethereum secret (or PVT_EM_) to Wire PVT_EM_/PUB_EM_ key forms"));
   em_private_key_cmd->add_option("--private-key", em_private_key, localized(em_private_key_help.data()))
      ->expected(0, 1);
   em_private_key_cmd->add_option("-f,--file", key_file, localized("Name of file to write private/public key output to. (Must be set, unless \"--to-console\" is passed"));
   em_private_key_cmd->add_flag("--to-console", print_console, localized("Print private/public keys to console."));
   em_private_key_cmd->callback([&] {
      if (key_file.empty() && !print_console) {
         std::cerr << "ERROR: Either indicate a file using \"--file\" or pass \"--to-console\"" << std::endl;
         return;
      }
      const auto privk = parse_private_key(private_key_text_or_prompt(em_private_key),
                                           fc::crypto::private_key::key_type::em);
      auto pubk  = privk.get_public_key();
      if (print_console) {
         std::cout << localized("Private key: ${key}", ("key", privk.to_string({}, true)) ) << std::endl;
         std::cout << localized("Public key: ${key}",  ("key", pubk.to_string({}, true))  ) << std::endl;
      } else {
         std::cerr << localized("saving keys to ${filename}", ("filename", key_file)) << std::endl;
         fc::write_secure_file(key_file, localized("Private key: ${key}", ("key", privk.to_string({}, true))) + "\n" +
                                            localized("Public key: ${key}", ("key", pubk.to_string({}, true))) + "\n");
      }
   });

   // ——— Ethereum keypair -> Wire K1 ———
   // An Ethereum keypair is plain secp256k1, the SAME curve as Wire K1, so an existing Ethereum key can be
   // reused AS a Wire K1 signing key. Two caveats are surfaced in the help text and matter for the user:
   //   * K1 signs with Wire's STANDARD secp256k1 scheme, NOT Ethereum's EIP-191 personal_sign. A browser
   //     wallet (MetaMask) cannot produce K1 signatures for Wire transactions; the private key must live in
   //     a Wire signer (kiod). To keep signing with the Ethereum wallet, import the key as EM instead
   //     (`convert em_private_key`), which preserves the EIP-191 path.
   //   * The Ethereum address is keccak256(uncompressed pubkey)[-20:] -- a hash, not reversible to a key. It
   //     is printed only so the converted key can be matched to the expected Ethereum account.

   // Standard Ethereum address (low 20 bytes of keccak256 over the 64-byte X||Y) from an EM public key.
   auto eth_address_of = [](const fc::em::public_key& em_pub) -> std::string {
      const auto unc = em_pub.serialize_uncompressed();   // 65 bytes: 0x04 || X(32) || Y(32)
      const auto h = fc::crypto::keccak256::hash(
         std::span<const uint8_t>{ reinterpret_cast<const uint8_t*>(unc.data()) + 1, 64 });
      return "0x" + fc::to_hex(reinterpret_cast<const char*>(h.data()) + 12, 20);
   };

   string eth_k1_secret;
   auto eth_to_k1_private_cmd = convert_cmd->add_subcommand("eth_to_k1_private",
      localized("Reuse an existing Ethereum private key as a Wire K1 signing pair (same secp256k1 secret), "
                "printing PVT_K1_/PUB_K1_ and the matching Ethereum address. NOTE: a K1 key signs with Wire's "
                "standard scheme, not Ethereum EIP-191 -- MetaMask cannot sign for it, so the private key must "
                "be held in a Wire signer (kiod). To keep signing with MetaMask instead, use `convert em_private_key`."));
   eth_to_k1_private_cmd->add_option("--private-key", eth_k1_secret,
      localized("Raw Ethereum secret: 0x<64 hex> or 64 hex. Omit to enter it at the prompt; passing it here "
                "exposes the secret in ps/shell history"))->expected(0, 1);
   eth_to_k1_private_cmd->add_option("-f,--file", key_file, localized("Write key output to this file (or pass --to-console)"));
   eth_to_k1_private_cmd->add_flag("--to-console", print_console, localized("Print keys to console."));
   eth_to_k1_private_cmd->callback([&] {
      if (key_file.empty() && !print_console) {
         std::cerr << "ERROR: Either indicate a file using \"--file\" or pass \"--to-console\"" << std::endl;
         return;
      }
      if (eth_k1_secret.empty()) {
         std::cout << localized("Ethereum private key: ");
         fc::set_console_echo(false);
         std::getline(std::cin, eth_k1_secret, '\n');
         fc::set_console_echo(true);
         std::cout << std::endl;
      }
      // Same secp256k1 secret, re-tagged as a Wire K1 key (ecc shim) rather than EM.
      const auto em_priv = fc::em::private_key::from_native_string(eth_k1_secret);
      const auto k1_priv = fc::crypto::private_key::regenerate<fc::ecc::private_key_shim>(em_priv.get_secret());
      const auto k1_pub  = k1_priv.get_public_key();
      const std::string addr = eth_address_of(em_priv.get_public_key());
      if (print_console) {
         std::cout << localized("Private key: ${k}", ("k", k1_priv.to_string({}, true))) << std::endl;
         std::cout << localized("Public key: ${k}",  ("k", k1_pub.to_string({}, true)))  << std::endl;
         std::cout << localized("Ethereum address: ${a}", ("a", addr)) << std::endl;
      } else {
         std::cerr << localized("saving keys to ${f}", ("f", key_file)) << std::endl;
         fc::write_secure_file(key_file, localized("Private key: ${k}", ("k", k1_priv.to_string({}, true))) + "\n" +
                                            localized("Public key: ${k}", ("k", k1_pub.to_string({}, true))) + "\n" +
                                            localized("Ethereum address: ${a}", ("a", addr)) + "\n");
      }
   });

   string eth_k1_pubhex;
   auto eth_to_k1_public_cmd = convert_cmd->add_subcommand("eth_to_k1_public",
      localized("Convert an Ethereum uncompressed public key (0x04<128 hex>, or 0x<128 hex> for raw X||Y) to a "
                "Wire PUB_K1_, plus the matching Ethereum address. Use this to register an account's K1 key "
                "without handling the private key; signing needs a Wire signer holding that key, such as a KMS: "
                "signature provider for a key kept in AWS KMS."));
   eth_to_k1_public_cmd->add_option("public-key", eth_k1_pubhex,
      localized("Ethereum uncompressed public key: 0x04 + 128 hex (65 bytes) or 128 hex (64-byte X||Y)"))->required();
   eth_to_k1_public_cmd->callback([&] {
      std::string s = eth_k1_pubhex;
      if (s.rfind("0x", 0) == 0 || s.rfind("0X", 0) == 0) s = s.substr(2);
      SYSC_ASSERT(s.size() == 130 || s.size() == 128,
                  "ERROR: expected an uncompressed Ethereum public key: 0x04+128 hex (65 bytes) or 128 hex (64-byte X||Y)");
      if (s.size() == 130) {
         SYSC_ASSERT(s.substr(0, 2) == "04", "ERROR: 65-byte form must begin with the 04 uncompressed prefix");
         s = s.substr(2);   // drop 04; keep X||Y
      }
      std::array<char, 65> unc{};
      unc[0] = static_cast<char>(0x04);
      fc::from_hex(s, unc.data() + 1, 64);
      const fc::em::public_key em_pub{ unc };
      const auto compressed = em_pub.serialize();   // 33-byte compressed point
      const fc::crypto::public_key k1_pub{
         fc::crypto::public_key::storage_type{ fc::ecc::public_key_shim{ compressed } } };
      std::cout << localized("Public key: ${k}", ("k", k1_pub.to_string({}, true))) << std::endl;
      std::cout << localized("Ethereum address: ${a}", ("a", eth_address_of(em_pub))) << std::endl;
   });

   string name_input;
   auto name_cmd = convert_cmd->add_subcommand("name", localized("Convert between sysio::name and uint64_t, printing both interpretations"));
   name_cmd->add_option("input", name_input, localized("A sysio name or uint64_t value (decimal, or 0x-prefixed hex)"))->required();
   name_cmd->callback([&name_input] {
      bool any_success = false;
      try {
         name n{name_input};
         std::cout << localized("As sysio::name : \"${name}\" -> uint64_t: ${value}",
                                ("name", n.to_string())("value", n.to_uint64_t())) << std::endl;
         any_success = true;
      } catch (const fc::exception&) {}
      // Unsigned decimal, or hexadecimal with an explicit 0x prefix; no sign, whitespace or octal.
      std::string_view digits = name_input;
      int base = 10;
      if (digits.starts_with("0x") || digits.starts_with("0X")) {
         digits.remove_prefix(2);
         base = 16;
      }
      uint64_t v = 0;
      const char* const digits_end = digits.data() + digits.size();
      const std::from_chars_result parsed = std::from_chars(digits.data(), digits_end, v, base);
      if (parsed.ec == std::errc{} && parsed.ptr == digits_end) {
         name n{v};
         std::cout << localized("As uint64_t    : ${value} -> sysio::name: \"${name}\"",
                                ("value", v)("name", n.to_string())) << std::endl;
         any_success = true;
      }
      if (!any_success) {
         std::cerr << localized("ERROR: Input is neither a valid sysio::name nor a uint64_t") << std::endl;
         FC_THROW_EXCEPTION(explained_exception, "invalid name input");
      }
   });

   // pack hex
   using try_types = std::tuple<signed_block, transaction_trace, action_trace, transaction_receipt,
                                packed_transaction, signed_transaction, transaction, abi_def, action>;
   string json;
   string type;
   string abi_file;
   auto pack_hex = convert_cmd->add_subcommand("pack_hex", localized("From JSON to packed HEX form"));
   pack_hex->add_option("json", json, localized("The JSON of built-in types including: signed_block, transaction/action_trace, transaction, action, abi_def"))->required();
   pack_hex->add_option("--type", type, (localized("Type of the JSON data")))->required();
   pack_hex->add_option("--abi-file", abi_file, localized("The abi file that contains --type for packing"));
   pack_hex->callback([&] {
      fc::variant unpacked_json = json_from_file_or_string(json);

      std::cerr << "Packing: " << fc::json::to_pretty_string(unpacked_json) << "\n" << std::endl;
      bool success = false;
      std::optional<abi_def> abi;
      if (!abi_file.empty()) {
         abi = json::from_file(abi_file).as<abi_def>();
      }
      const abi_serializer s =
         abi ? abi_serializer(*abi, abi_serializer::create_yield_function(abi_serializer_max_time))
             : abi_serializer{};
      // A built-in type of the same name is used only when the ABI does not define the type.
      if (s.is_type(type, abi_serializer_max_time)) {
         try {
            auto v = s.variant_to_binary(type, unpacked_json, fc::microseconds::maximum());
            std::cout << fc::json::to_pretty_string(v) << std::endl;
            success = true;
         } catch (...) {}
      } else {
         success = try_type_named(try_types{}, type, [&]<typename Type>() {
            Type t;
            from_variant(unpacked_json, t);
            std::cout << fc::json::to_pretty_string(fc::raw::pack(t)) << std::endl;
         });
      }
      SYSC_ASSERT( success, "ERROR: Unable to convert the JSON to type: ${type}", ("type", type) );
   });

   // unpack hex
   string packed_hex;
   auto unpack_hex = convert_cmd->add_subcommand("unpack_hex", localized("From packed HEX to JSON form"));
   unpack_hex->add_option("hex", packed_hex, localized("The packed HEX of built-in types including: signed_block, transaction/action_trace, transaction, action, abi_def"))->required();
   unpack_hex->add_option("--type", type, (localized("Type of the HEX data, if not specified then some common types are attempted")));
   unpack_hex->add_option("--abi-file", abi_file, localized("The abi file that contains --type for unpacking"));
   unpack_hex->callback([&] {
      SYS_ASSERT( packed_hex.size() >= 2, misc_exception, "No packed HEX data found" );
      SYS_ASSERT( packed_hex.size() % 2 == 0, misc_exception, "Packed HEX has an odd number of digits" );
      vector<char> packed_blob(packed_hex.size()/2);
      fc::from_hex(packed_hex, packed_blob.data(), packed_blob.size());
      // Reads one value from the whole payload with `unpack`; bytes left after it fail the conversion.
      auto unpack_whole = [&](const auto& unpack) -> fc::variant {
         fc::datastream<const char*> ds(packed_blob.data(), packed_blob.size());
         fc::variant value = unpack(ds);
         FC_ASSERT( ds.remaining() == 0, "{} bytes left after the value", ds.remaining() );
         return value;
      };
      auto print_builtin = [&]<typename Type>() {
         std::cout << fc::json::to_pretty_string(unpack_whole([](fc::datastream<const char*>& ds) {
            Type value;
            fc::raw::unpack(ds, value);
            return fc::variant(value);
         })) << std::endl;
      };
      bool success = false;
      if (!type.empty()) {
         std::optional<abi_def> abi;
         if (!abi_file.empty()) {
            abi = json::from_file(abi_file).as<abi_def>();
         }
         const abi_serializer s =
            abi ? abi_serializer(*abi, abi_serializer::create_yield_function(abi_serializer_max_time))
                : abi_serializer{};
         // A built-in type of the same name is used only when the ABI does not define the type.
         if (s.is_type(type, abi_serializer_max_time)) {
            try {
               const fc::variant v = unpack_whole([&](fc::datastream<const char*>& ds) {
                  return s.binary_to_variant(type, ds, fc::microseconds::maximum());
               });
               std::cout << fc::json::to_pretty_string(v) << std::endl;
               success = true;
            } catch (...) {}
         } else {
            success = try_type_named(try_types{}, type, print_builtin);
         }
      } else {
         SYS_ASSERT( abi_file.empty(), misc_exception, "--type required if --abi-file specified");
         success = try_each_type(try_types{}, [&]<typename Type>(){
            try {
               print_builtin.template operator()<Type>();
               return true;
            } catch(...) {}
            return false;
         });
      }
      if (!success) {
         std::cerr << "ERROR: Unable to convert the packed hex";
         if (!type.empty()) {
            std::cerr << " to type: " << type;
         }
         std::cerr << std::endl;
         FC_THROW_EXCEPTION( explained_exception, "unable to convert the packed hex" );
      }
   });

   // validate subcommand
   auto validate_cmd = app.add_subcommand("validate", localized("Validate transactions"));
   validate_cmd->require_subcommand();

   // validate signatures
   string trx_json_to_validate;
   string str_chain_id;
   auto validate_signatures_cmd = validate_cmd->add_subcommand("signatures", localized("Validate signatures and recover public keys"));
   validate_signatures_cmd->add_option("transaction", trx_json_to_validate,
                                    localized("The JSON string or filename defining the transaction to validate"))->required()->capture_default_str();
   validate_signatures_cmd->add_option("-c,--chain-id", str_chain_id, localized("The chain id that will be used in signature verification"));

   validate_signatures_cmd->callback([&] {
      fc::variant trx_var = json_from_file_or_string(trx_json_to_validate);
      signed_transaction trx;
      try {
        abi_serializer::from_variant( trx_var, trx, abi_serializer_resolver_empty, abi_serializer::create_yield_function( abi_serializer_max_time ) );
      } SYS_RETHROW_EXCEPTIONS(transaction_type_exception, "Invalid transaction format: '{}'",
                               fc::json::to_string(trx_var, fc::time_point::maximum()))

      std::optional<chain_id_type> chain_id;

      if( str_chain_id.size() == 0 ) {
         ilog( "grabbing chain_id from {}", node_executable_name );
         auto info = get_info();
         chain_id = info.chain_id;
      } else {
         chain_id = chain_id_type(str_chain_id);
      }

      flat_set<public_key_type> recovered_pub_keys;
      trx.get_signature_keys( *chain_id, fc::time_point::maximum(), recovered_pub_keys, false );

      std::cout << fc::json::to_pretty_string(recovered_pub_keys) << std::endl;
   });

   // Get subcommand
   auto get_cmd = app.add_subcommand("get", localized("Retrieve various items and information from the blockchain"));
   get_cmd->require_subcommand();

   // get info
   get_cmd->add_subcommand("info", localized("Get current blockchain information"))->callback([] {
      std::cout << fc::json::to_pretty_string(get_info()) << std::endl;
   });

   // get finalizer info
   get_cmd->add_subcommand("finalizer_info", localized("Get current finalizer information"))->callback([] {
      std::cout << fc::json::to_pretty_string(call(get_finalizer_info_func, fc::mutable_variant_object())) << std::endl;
   });

   // get transaction status
   string status_transaction_id;
   auto get_transaction_status_cmd = get_cmd->add_subcommand("transaction-status", localized("Get transaction status information"));
   get_transaction_status_cmd->add_option("id", status_transaction_id, localized("ID of the transaction to retrieve"))->required();
   get_transaction_status_cmd->callback([&status_transaction_id] {
      try {
         chain::transaction_id_type transaction_id(status_transaction_id);
      } catch (...) {
         std::cerr << "Unable to convert " << status_transaction_id << " to transaction id." << std::endl;
         throw;
      }
      auto arg= fc::mutable_variant_object( "id", status_transaction_id);
      std::cout << fc::json::to_pretty_string(call(get_transaction_status_func, arg)) << std::endl;
   });

   // get consensus parameters
   get_cmd->add_subcommand("consensus_parameters", localized("Get current blockchain consensus parameters"))->callback([] {
      std::cout << fc::json::to_pretty_string(get_consensus_parameters()) << std::endl;
   });

   // get block
   get_block_params params;

   auto get_block_cmd = get_cmd->add_subcommand("block", localized("Retrieve a full block from the blockchain"));
   get_block_cmd->add_option("block", params.blockArg, localized("The number or ID of the block to retrieve"))->required();
   get_block_cmd->add_flag("--info", params.get_binfo, localized("Get block info from the blockchain by block num only") );
   get_block_cmd->add_flag("--raw", params.get_braw, localized("Get raw block from the blockchain") );
   get_block_cmd->add_flag("--header", params.get_bheader, localized("Get block header from the blockchain") );
   get_block_cmd->add_flag("--header-with-extensions", params.get_bheader_extensions, localized("Get block header with block exntesions from the blockchain") );
   get_block_cmd->add_flag("--header-state", params.get_bhs,
      localized("Get the block number, id and header from the fork database, or the block log once irreversible"));

   get_block_cmd->callback([&params] {
      int num_flags = params.get_bhs + params.get_binfo + params.get_braw + params.get_bheader + params.get_bheader_extensions;
      SYSC_ASSERT( num_flags <= 1, "ERROR: Only one of the following flags can be set: --info, --raw, --header, "
                                   "--header-with-extensions, --header-state." );
      if (params.get_binfo) {
         std::optional<int64_t> block_num;
         try {
            block_num = fc::to_int64(params.blockArg);
         } catch (...) {
            // error is handled in assertion below
         }
         SYSC_ASSERT( block_num.has_value() && (*block_num > 0) && (*block_num <= std::numeric_limits<uint32_t>::max()),
                      "Invalid block num: ${block_num}", ("block_num", params.blockArg) );
         const auto arg = fc::variant_object("block_num", static_cast<uint32_t>(*block_num));
         std::cout << fc::json::to_pretty_string(call(get_block_info_func, arg)) << std::endl;
      } else {
         const auto arg = fc::variant_object("block_num_or_id", params.blockArg);
         if (params.get_braw) {
            std::cout << fc::json::to_pretty_string(call(get_raw_block_func, arg)) << std::endl;
         } else if (params.get_bhs) {
            std::cout << fc::json::to_pretty_string(call(get_block_header_state_func, arg)) << std::endl;
         } else if (params.get_bheader || params.get_bheader_extensions) {
            std::cout << fc::json::to_pretty_string(
               call(get_block_header_func,
                    fc::mutable_variant_object("block_num_or_id", params.blockArg)
                                              ("include_extensions", params.get_bheader_extensions))) << std::endl;
         } else {
            std::cout << fc::json::to_pretty_string(call(get_block_func, arg)) << std::endl;
         }
      }
   });

   // get account
   string accountName;
   string coresym;
   bool print_json = false;
   auto get_account_cmd = get_cmd->add_subcommand("account", localized("Retrieve an account from the blockchain"));
   get_account_cmd->add_option("name", accountName, localized("The name of the account to retrieve"))->required();
   get_account_cmd->add_option("core-symbol", coresym, localized("The expected core symbol of the chain you are querying"));
   get_account_cmd->add_flag("--json,-j", print_json, localized("Output in JSON format") );
   get_account_cmd->callback([&]() { get_account(accountName, coresym, print_json); });

   // get accounts
   vector<string> authorizers;
   CLI::App* get_accounts_cmd = get_cmd->add_subcommand("accounts",
      localized("Retrieve the account permissions that accounts, account@permission levels and public keys satisfy in "
                "part or whole; the node must set enable-account-queries = true"));
   get_accounts_cmd->add_option("authorizers", authorizers,
      localized("Each an account (any of its permissions), an account@permission or a public key"))->required();
   get_accounts_cmd->callback([&] {
      sysio::chain_apis::account_query_db::get_accounts_by_authorizers_params query;
      for (const string& authorizer : authorizers) {
         if (authorizer.find('@') != string::npos) {
            const permission_level level = to_permission_level(authorizer);
            SYSC_ASSERT(!level.actor.empty(), "ERROR: '${a}' names no account", ("a", authorizer));
            query.accounts.push_back({level});
         } else if (!authorizer.empty() && name::is_valid_literal(authorizer)) {
            query.accounts.push_back({permission_level{name(authorizer), name{}}});
         } else {
            try {
               query.keys.push_back(public_key_type::from_string(authorizer));
            } SYS_RETHROW_EXCEPTIONS(public_key_type_exception,
                                     "'{}' is not an account, account@permission or public key", authorizer)
         }
      }
      try {
         std::cout << fc::json::to_pretty_string(call(get_accounts_by_authorizers_func, query)) << std::endl;
      } catch (const chain::missing_chain_api_plugin_exception&) {
         SYSC_ASSERT(false, "ERROR: ${url} does not serve get_accounts_by_authorizers, which needs chain_api_plugin "
                            "with enable-account-queries = true", ("url", ::default_url));
      }
   });

   // get code
   string codeFilename;
   string abiFilename;
   bool code_as_wasm = true;
   auto get_code_cmd = get_cmd->add_subcommand("code", localized("Retrieve the code and ABI for an account"));
   get_code_cmd->add_option("name", accountName, localized("The name of the account whose code should be retrieved"))->required();
   get_code_cmd->add_option("-c,--code",codeFilename, localized("The name of the file to save the contract wasm to") );
   get_code_cmd->add_option("-a,--abi",abiFilename, localized("The name of the file to save the contract .abi to") );
   get_code_cmd->add_flag("--wasm", code_as_wasm, localized("Save contract as wasm (ignored, default)"));
   get_code_cmd->callback([&] {
      string code_hash, wasm, abi;
      try {
         const auto result = call(get_raw_code_and_abi_func, fc::mutable_variant_object("account_name", accountName));
         const std::vector<char> wasm_v = result["wasm"].as_blob().data;
         const std::vector<char> abi_v = result["abi"].as_blob().data;

         fc::sha256 hash;
         if(wasm_v.size())
            hash = fc::sha256::hash(wasm_v.data(), wasm_v.size());
         code_hash = hash.str();

         wasm = string(wasm_v.begin(), wasm_v.end());

         abi_def abi_d;
         if(abi_serializer::to_abi(abi_v, abi_d))
            abi = fc::json::to_pretty_string(abi_d);
      }
      catch(chain::missing_chain_api_plugin_exception&) {
         //see if this is an old nodeop that doesn't support get_raw_code_and_abi
         const auto old_result = call(get_code_func, fc::mutable_variant_object("account_name", accountName)("code_as_wasm",code_as_wasm));
         code_hash = old_result["code_hash"].as_string();
         wasm = old_result["wasm"].as_string();
         std::cout << localized("Warning: communicating to older ${n} which returns malformed binary wasm", ("n", node_executable_name)) << std::endl;
         abi = fc::json::to_pretty_string(old_result["abi"]);
      }

      std::cout << localized("code hash: ${code_hash}", ("code_hash", code_hash)) << std::endl;

      if( codeFilename.size() ){
         std::cout << localized("saving wasm to ${codeFilename}", ("codeFilename", codeFilename)) << std::endl;
         write_file(codeFilename, wasm);
      }
      if( abiFilename.size() ) {
         std::cout << localized("saving abi to ${abiFilename}", ("abiFilename", abiFilename)) << std::endl;
         write_file(abiFilename, abi);
      }
   });

   // get abi
   string filename;
   auto get_abi_cmd = get_cmd->add_subcommand("abi", localized("Retrieve the ABI for an account"));
   get_abi_cmd->add_option("name", accountName, localized("The name of the account whose abi should be retrieved"))->required();
   get_abi_cmd->add_option("-f,--file",filename, localized("The name of the file to save the contract .abi to instead of writing to console") );
   get_abi_cmd->callback([&] {
      const auto raw_abi_result = call(get_raw_abi_func, fc::mutable_variant_object("account_name", accountName));
      const auto raw_abi_blob = raw_abi_result["abi"].as_blob().data;
      if (raw_abi_blob.size() != 0) {
          const auto abi = fc::json::to_pretty_string(fc::raw::unpack<abi_def>(raw_abi_blob));
          if (filename.size()) {
              std::cerr << localized("saving abi to ${filename}", ("filename", filename)) << std::endl;
              write_file(filename, abi);
          } else {
              std::cout << abi << "\n";
          }
      } else {
        FC_THROW_EXCEPTION(key_not_found_exception, "Key {}", accountName);
      }
   });

   // get table
   string scope;
   string code;
   string table;
   string lower;
   string upper;
   string find_key;
   string index_name;
   bool binary = false;
   uint32_t limit = 50;
   uint32_t time_limit_ms = 0;
   bool reverse = false;
   bool show_payer = false;
   auto get_table_cmd = get_cmd->add_subcommand( "table", localized("Retrieve the contents of a database table"));
   get_table_cmd->add_option( "account", code, localized("The contract account that owns the table") )->required();
   get_table_cmd->add_option( "table", table, localized("The name of the table as specified by the contract ABI") )->required();
   get_table_cmd->add_option( "-S,--scope", scope, localized("Scope for scoped tables (e.g., account name for token balances)") );
   get_table_cmd->add_option( "-f,--find", find_key, localized("Exact key lookup (JSON key object). Cannot be combined with --lower/--upper") );
   get_table_cmd->add_option( "--index", index_name, localized("Secondary index name (e.g., 'byowner') or position number (e.g., '2')") );
   get_table_cmd->add_option( "-l,--limit", limit, localized("The maximum number of rows to return") );
   get_table_cmd->add_option( "-L,--lower", lower, localized("JSON representation of lower bound key (inclusive)") );
   get_table_cmd->add_option( "-U,--upper", upper, localized("JSON representation of upper bound key (exclusive)") );
   get_table_cmd->add_option( "--time-limit", time_limit_ms, localized("Limit time of execution in milliseconds") );
   get_table_cmd->add_flag( "-b,--binary", binary, localized("Return values as hex rather than ABI-decoded JSON") );
   get_table_cmd->add_flag( "-r,--reverse", reverse, localized("Iterate in reverse order") );
   get_table_cmd->add_flag( "--show-payer", show_payer, localized("Include RAM payer in each row") );

   get_table_cmd->callback([&] {
      if( !find_key.empty() && (!lower.empty() || !upper.empty()) ) {
         std::cerr << "ERROR: --find cannot be combined with --lower or --upper" << std::endl;
         throw CLI::RuntimeError(1);
      }

      fc::mutable_variant_object mo;
      mo( "json", !binary )
        ( "code", code )
        ( "table", table );
      if( !scope.empty() )     mo( "scope", scope );
      if( !find_key.empty() )  mo( "find", find_key );
      if( !index_name.empty()) mo( "index_name", index_name );
      if( !lower.empty() )     mo( "lower_bound", lower );
      if( !upper.empty() )     mo( "upper_bound", upper );
      mo( "limit", limit )
        ( "reverse", reverse )
        ( "show_payer", show_payer );
      if( time_limit_ms != 0 ) mo( "time_limit_ms", time_limit_ms );
      auto result = call( get_table_func, mo );

      std::cout << fc::json::to_pretty_string(result)
                << std::endl;
   });

   auto get_scope_cmd = get_cmd->add_subcommand( "scope", localized("Retrieve a list of scopes and tables owned by a contract"));
   get_scope_cmd->add_option( "contract", code, localized("The contract who owns the table") )->required();
   get_scope_cmd->add_option( "-t,--table", table, localized("The name of the table as filter") );
   get_scope_cmd->add_option( "-l,--limit", limit, localized("The maximum number of rows to return") );
   get_scope_cmd->add_option( "--time-limit", time_limit_ms, localized("Limit time of execution in milliseconds"));
   get_scope_cmd->add_option( "-L,--lower", lower, localized("Lower bound of scope") );
   get_scope_cmd->add_option( "-U,--upper", upper, localized("Upper bound of scope") );
   get_scope_cmd->add_flag("-r,--reverse", reverse, localized("Iterate in reverse order"));
   get_scope_cmd->callback([&] {
      fc::mutable_variant_object mo;
      mo( "code", code )
        ( "table", table )
        ( "lower_bound", lower )
        ( "upper_bound", upper )
        ( "limit", limit )
        ( "reverse", reverse );
      if( time_limit_ms != 0 ) mo( "time_limit_ms", time_limit_ms );
      auto result = call( get_table_by_scope_func, mo );

      std::cout << fc::json::to_pretty_string(result)
                << std::endl;
   });

   // currency accessors
   // get currency balance
   string symbol;
   bool currency_balance_print_json = false;
   auto get_currency_cmd = get_cmd->add_subcommand( "currency", localized("Retrieve information related to standard currencies"));
   get_currency_cmd->require_subcommand();
   auto get_balance_cmd = get_currency_cmd->add_subcommand( "balance", localized("Retrieve the balance of an account for a given currency"));
   get_balance_cmd->add_option( "contract", code, localized("The contract that operates the currency") )->required();
   get_balance_cmd->add_option( "account", accountName, localized("The account to query balances for") )->required();
   get_balance_cmd->add_option( "symbol", symbol, localized("The symbol for the currency if the contract operates multiple currencies") );
   get_balance_cmd->add_flag("--json,-j", currency_balance_print_json, localized("Output in JSON format") );
   get_balance_cmd->callback([&] {
      auto result = call(get_currency_balance_func, fc::mutable_variant_object
         ("account", accountName)
         ("code", code)
         ("symbol", symbol.empty() ? fc::variant() : symbol)
      );
      if (!currency_balance_print_json) {
        const auto& rows = result.get_array();
        for( const auto& r : rows ) {
           std::cout << clean_output( r.as_string() ) << std::endl;
        }
      } else {
        std::cout << fc::json::to_pretty_string(result) << std::endl;
      }
   });

   auto get_currency_stats_cmd = get_currency_cmd->add_subcommand( "stats", localized("Retrieve the stats of for a given currency"));
   get_currency_stats_cmd->add_option( "contract", code, localized("The contract that operates the currency") )->required();
   get_currency_stats_cmd->add_option( "symbol", symbol, localized("The symbol for the currency if the contract operates multiple currencies") )->required();
   get_currency_stats_cmd->callback([&] {
      auto result = call(get_currency_stats_func, fc::mutable_variant_object("json", false)
         ("code", code)
         ("symbol", symbol)
      );

      std::cout << fc::json::to_pretty_string(result)
                << std::endl;
   });

   // get transaction (history api plugin)
   string transaction_id_str;
   // get transaction_trace (trace api plugin)
   auto get_transaction_trace_cmd = get_cmd->add_subcommand("transaction_trace", localized("Retrieve a transaction from trace logs"));
   get_transaction_trace_cmd->add_option("id", transaction_id_str, localized("ID of the transaction to retrieve"))->required();
   get_transaction_trace_cmd->callback([&] {
      auto arg= fc::mutable_variant_object( "id", transaction_id_str);
      std::cout << fc::json::to_pretty_string(call(get_transaction_trace_func, arg)) << std::endl;
   });

   // get block_trace
   string blockNum;
   auto get_block_trace_cmd = get_cmd->add_subcommand("block_trace", localized("Retrieve a block from trace logs"));
   get_block_trace_cmd->add_option("block", blockNum, localized("The number of the block to retrieve"))->required();

   get_block_trace_cmd->callback([&] {
      auto arg= fc::mutable_variant_object( "block_num", blockNum);
      std::cout << fc::json::to_pretty_string(call(get_block_trace_func, arg)) << std::endl;
   });

   // Block window of a trace API scan. The node caps a scan at its trace-max-block-range, at its last recorded block
   // and at its per-response action limit, reports the range it scanned, and is resumed at block_num_end + 1. Without
   // --block-num-start clio scans the most recent window: the default trace-max-block-range of blocks ending at
   // --block-num-end or the head, whichever is lower, paged by that resume rule until it is covered or nothing more
   // is recorded, so it reaches the latest recorded block whatever cuts a page short. When the node has recorded
   // nothing in that window, the window ends at the node's last recorded block instead.
   static constexpr uint32_t trace_default_max_block_range = 1000; // trace_api_plugin's default trace-max-block-range
   /// The --block-num-start / --block-num-end of one trace command.
   struct trace_block_range {
      uint32_t start = 0;
      uint32_t end   = std::numeric_limits<uint32_t>::max();
   };
   auto add_trace_block_range_options = [](CLI::App* cmd, trace_block_range& range) {
      cmd->add_option("--block-num-start", range.start,
                      localized("First block to scan, inclusive; without it the scan covers the most recent "
                                "${n} blocks up to --block-num-end or the head", ("n", trace_default_max_block_range)));
      cmd->add_option("--block-num-end", range.end,
                      localized("Last block to scan, inclusive, defaults to the head; with --block-num-start the "
                                "node caps the scan at its trace-max-block-range and reports the range it scanned"));
   };
   // `items_field` names the response's result array: `actions` or `transfers`.
   auto send_trace_scan = [](CLI::App* cmd, const trace_block_range& range, const string& path,
                             const string& items_field, fc::mutable_variant_object request) -> fc::variant {
      if (cmd->count("--block-num-start") > 0) {
         request("block_num_start", range.start)("block_num_end", range.end);
         return call(path, request);
      }
      // One request for the blocks [start, end].
      auto scan = [&](uint32_t start, uint32_t end) {
         request("block_num_start", start)("block_num_end", end);
         return call(path, request);
      };
      // The window of trace_default_max_block_range blocks ending at `tip`, paged until it is covered or the node
      // has nothing more recorded.
      auto scan_window = [&](uint32_t tip) {
         const uint32_t start       = tip - std::min(tip, trace_default_max_block_range - 1);
         uint32_t       scanned_end = start == 0 ? 0 : start - 1;
         fc::variants   items;
         for (uint32_t next = start;;) {
            const fc::variant page       = scan(next, tip);
            const uint32_t    page_start = page["block_num_start"].as<uint32_t>();
            const uint32_t    page_end   = page["block_num_end"].as<uint32_t>();
            if (page_end < page_start) // nothing recorded from `next` on
               break;
            const fc::variants& page_items = page.get_object()[items_field].get_array();
            items.insert(items.end(), page_items.begin(), page_items.end());
            scanned_end = page_end;
            if (page_end >= tip)
               break;
            next = page_end + 1;
         }
         return fc::mutable_variant_object()
            ("block_num_start", start)
            ("block_num_end", scanned_end)
            (items_field, std::move(items));
      };

      const fc::mutable_variant_object window = scan_window(std::min(range.end, get_info().head_block_num));
      const uint32_t start = window["block_num_start"].as<uint32_t>();
      if (start == 0 || window["block_num_end"].as<uint32_t>() >= start)
         return window;
      // Nothing recorded from `start` on: the node's last recorded block is below it. A one-block scan reports the
      // block scanned when the node has recorded it and nothing scanned when not, so search for the last one.
      uint32_t recorded         = 0;
      uint32_t highest_possible = start - 1;
      while (recorded < highest_possible) {
         const uint32_t probe = recorded + (highest_possible - recorded + 1) / 2;
         if (scan(probe, probe)["block_num_end"].as<uint32_t>() >= probe)
            recorded = probe;
         else
            highest_possible = probe - 1;
      }
      return scan_window(recorded);
   };

   // get actions
   string            trace_receiver;
   string            trace_account;
   string            trace_action;
   bool              trace_include_notifications = false;
   trace_block_range actions_range;
   CLI::App* get_actions_cmd = get_cmd->add_subcommand("actions",
      localized("Retrieve actions from trace logs in a block range, filtered by receiver, contract account and "
                "action name"));
   get_actions_cmd->add_option("--receiver", trace_receiver, localized("Only actions run by this receiver"));
   get_actions_cmd->add_option("--account", trace_account, localized("Only actions of this contract account"));
   get_actions_cmd->add_option("--action", trace_action, localized("Only actions with this name"));
   get_actions_cmd->add_flag("--include-notifications", trace_include_notifications,
                             localized("Also match notifications when only one of --receiver and --account is given"));
   add_trace_block_range_options(get_actions_cmd, actions_range);
   get_actions_cmd->callback([&] {
      fc::mutable_variant_object arg;
      arg("include_notifications", trace_include_notifications);
      if (!trace_receiver.empty()) arg("receiver", name(trace_receiver));
      if (!trace_account.empty())  arg("account", name(trace_account));
      if (!trace_action.empty())   arg("action", name(trace_action));
      std::cout << fc::json::to_pretty_string(
                      send_trace_scan(get_actions_cmd, actions_range, get_actions_trace_func, "actions", arg))
                << std::endl;
   });

   // get token_transfers
   string            trace_token_contract;
   trace_block_range token_transfers_range;
   CLI::App* get_token_transfers_cmd = get_cmd->add_subcommand("token_transfers",
      localized("Retrieve token transfers from trace logs in a block range, one per transfer"));
   get_token_transfers_cmd->add_option("--contract,-c", trace_token_contract,
                                       localized("The token contract, defaults to sysio.token"));
   add_trace_block_range_options(get_token_transfers_cmd, token_transfers_range);
   get_token_transfers_cmd->callback([&] {
      fc::mutable_variant_object arg;
      if (!trace_token_contract.empty()) arg("token_contract", name(trace_token_contract));
      std::cout << fc::json::to_pretty_string(send_trace_scan(get_token_transfers_cmd, token_transfers_range,
                                                              get_token_transfers_trace_func, "transfers", arg))
                << std::endl;
   });

   get_schedule_subcommand getSchedule{get_cmd};
   auto getTransactionId = get_transaction_id_subcommand{get_cmd};

   // get supported_protocol_features
   get_cmd->add_subcommand("supported_protocol_features", localized("Get supported protocol features"))->callback([] {
      protocol_features_t supported_features;
      supported_features = get_supported_protocol_features();
      std::cout << supported_features.names << std::endl;
   });

   // get activated_protocol_features
   uint32_t activated_features_lower = 0;
   uint32_t activated_features_upper = std::numeric_limits<uint32_t>::max();
   bool     activated_features_by_block_num = false;
   bool     activated_features_reverse      = false;
   CLI::App* get_activated_features_cmd = get_cmd->add_subcommand("activated_protocol_features",
      localized("Get the protocol features activated on the chain, in activation order"));
   get_activated_features_cmd->add_option("-L,--lower", activated_features_lower,
      localized("Lowest activation ordinal to return, inclusive, or block number with --search-by-block-num"));
   get_activated_features_cmd->add_option("-U,--upper", activated_features_upper,
      localized("Highest activation ordinal to return, inclusive, or block number with --search-by-block-num"));
   get_activated_features_cmd->add_flag("--search-by-block-num", activated_features_by_block_num,
      localized("Bound by activation block number instead of activation ordinal"));
   get_activated_features_cmd->add_flag("-r,--reverse", activated_features_reverse,
                                        localized("Iterate in reverse order"));
   get_activated_features_cmd->callback([&] {
      const fc::variant arg = fc::mutable_variant_object()
         ("lower_bound", activated_features_lower)
         ("upper_bound", activated_features_upper)
         ("search_by_block_num", activated_features_by_block_num)
         ("reverse", activated_features_reverse);
      std::cout << fc::json::to_pretty_string(call(get_activated_protocol_features_func, arg)) << std::endl;
   });

   // set subcommand
   auto set_cmd = app.add_subcommand("set", localized("Set or update blockchain state"));
   set_cmd->require_subcommand();

   // set contract subcommand
   string account;
   string contractPath;
   string wasmPath;
   string abiPath;
   bool shouldSend = true;
   bool contract_clear = false;
   bool suppress_duplicate_check = false;
   // Set true by the "system setcode"/"system setabi" callbacks so the shared code/abi callbacks
   // emit the sysio.roa-routed setsyscode/setsysabi action instead of the native setcode/setabi.
   // Those subcommands are registered under `system` (below) since they require sysio.roa deployed.
   bool sys_variant = false;
   auto code_cmd = set_cmd->add_subcommand("code", localized("Create or update the code on an account"));
   code_cmd->add_option("account", account, localized("The account to set code for"))->required();
   code_cmd->add_option("code-file", wasmPath, localized("The path containing the contract WASM"));//->required();
   code_cmd->add_flag( "-c,--clear", contract_clear, localized("Remove code on an account"));
   code_cmd->add_flag( "--suppress-duplicate-check", suppress_duplicate_check, localized("Don't check for duplicate"));

   auto abi_cmd = set_cmd->add_subcommand("abi", localized("Create or update the abi on an account"));
   abi_cmd->add_option("account", account, localized("The account to set the ABI for"))->required();
   abi_cmd->add_option("abi-file", abiPath, localized("The path containing the contract ABI"));//->required();
   abi_cmd->add_flag( "-c,--clear", contract_clear, localized("Remove abi on an account"));
   abi_cmd->add_flag( "--suppress-duplicate-check", suppress_duplicate_check, localized("Don't check for duplicate"));

   // Note: the system-contract code/abi variants (`system setcode` / `system setabi`, routed through
   // sysio.roa) are registered under the `system` subcommand group further below, since they require
   // sysio.roa to be deployed. They reuse the set code/abi callbacks defined here via sys_variant.

   auto contract_cmd = set_cmd->add_subcommand("contract", localized("Create or update the contract on an account"));
   contract_cmd->add_option("account", account, localized("The account to publish a contract for"))
                      ->required();
   contract_cmd->add_option("contract-dir", contractPath, localized("The path containing the .wasm and .abi"));
                      // ->required();
   contract_cmd->add_option("wasm-file", wasmPath, localized("The file containing the contract WASM relative to contract-dir"));
 //                     ->check(CLI::ExistingFile);
   contract_cmd->add_option("abi-file,-a,--abi", abiPath, localized("The ABI for the contract relative to contract-dir"));
 //                                ->check(CLI::ExistingFile);
   contract_cmd->add_flag( "-c,--clear", contract_clear, localized("Remove contract on an account"));
   contract_cmd->add_flag( "--suppress-duplicate-check", suppress_duplicate_check, localized("Don't check for duplicate"));

   std::vector<chain::action> actions;
   auto set_code_callback = [&]() {

      std::vector<char> old_wasm;
      bool duplicate = false;
      fc::sha256 old_hash, new_hash;
      if (!suppress_duplicate_check) {
         try {
            const auto result = call(get_code_hash_func, fc::mutable_variant_object("account_name", account));
            old_hash = fc::sha256(result["code_hash"].as_string());
         } catch (...) {
            std::cerr << "Failed to get existing code hash, continue without duplicate check..." << std::endl;
            suppress_duplicate_check = true;
         }
      }

      bytes code_bytes;
      if(!contract_clear){
        std::string wasm;

        // contractPath (set by contract-dir argument) is only applicable
        // to "set contract" command. It is empty for "set code" and can be
        // empty for "set contract.
        if(!contractPath.empty()) {
           std::filesystem::path cpath = std::filesystem::canonical(std::filesystem::path(contractPath));

           if( wasmPath.empty() ) {
              wasmPath = (cpath / std::filesystem::path(cpath.filename().generic_string()+".wasm")).generic_string();
           } else if ( std::filesystem::path(wasmPath).is_relative() ) {
              wasmPath = (cpath / std::filesystem::path(wasmPath)).generic_string();
           }
        }

        std::cerr << localized(("Reading WASM from " + wasmPath + "...").c_str()) << std::endl;
        fc::read_file_contents(wasmPath, wasm);
        SYS_ASSERT( !wasm.empty(), wasm_file_not_found, "no wasm file found {}", wasmPath );

        const string binary_wasm_header("\x00\x61\x73\x6d\x01\x00\x00\x00", 8);
        if(wasm.compare(0, 8, binary_wasm_header))
           std::cerr << localized("WARNING: ") << wasmPath << localized(" doesn't look like a binary WASM file. Is it something else, like WAST? Trying anyway...") << std::endl;
        code_bytes = bytes(wasm.begin(), wasm.end());
      } else {
        code_bytes = bytes();
      }

      // The ROA variant (system setcode) is never a no-op on byte-identical code: sysio.roa::setsyscode
      // also flips the target privileged and reconciles gifted RAM out of sysio's pool. Skipping on a
      // code match would leave those side effects unapplied, so only native set code may skip a
      // duplicate redeploy -- the ROA path always emits the action.
      if (!suppress_duplicate_check && !sys_variant) {
         if (code_bytes.size()) {
            new_hash = fc::sha256::hash(&(code_bytes[0]), code_bytes.size());
         }
         duplicate = (old_hash == new_hash);
      }

      if (!duplicate) {
         actions.emplace_back( sys_variant ? create_setsyscode(name(account), code_bytes)
                                           : create_setcode(name(account), code_bytes) );
         if ( shouldSend ) {
            std::cerr << localized("Setting Code...") << std::endl;
            if( tx_compression == tx_compression_type::default_compression )
               tx_compression = tx_compression_type::zlib;
            send_actions(std::move(actions), signing_keys_opt.get_keys());
         }
      } else {
         std::cerr << localized("Skipping set code because the new code is the same as the existing code") << std::endl;
      }
   };

   auto set_abi_callback = [&]() {

      bytes old_abi;
      bool duplicate = false;
      if (!suppress_duplicate_check) {
         try {
            const auto result = call(get_raw_abi_func, fc::mutable_variant_object("account_name", account));
            old_abi = result["abi"].as_blob().data;
         } catch (...) {
            std::cerr << "Failed to get existing raw abi, continue without duplicate check..." << std::endl;
            suppress_duplicate_check = true;
         }
      }

      bytes abi_bytes;
      if(!contract_clear){
        // contractPath (set by contract-dir argument) is only applicable
        // to "set contract" command. It is empty for "set abi" and can be
        // empty for "set contract.
        if(!contractPath.empty()) {
           std::filesystem::path cpath = std::filesystem::canonical(std::filesystem::path(contractPath));

           if( abiPath.empty() ) {
              abiPath = (cpath / std::filesystem::path(cpath.filename().generic_string()+".abi")).generic_string();
           } else if ( std::filesystem::path(abiPath).is_relative() ) {
              abiPath = (cpath / std::filesystem::path(abiPath)).generic_string();
           }
        }

        SYS_ASSERT( std::filesystem::exists( abiPath ), abi_file_not_found, "no abi file found {}", abiPath );

        abi_bytes = fc::raw::pack(fc::json::from_file(abiPath).as<abi_def>());
      } else {
        abi_bytes = bytes();
      }

      // The ROA variant (system setabi) is never a no-op on byte-identical abi: sysio.roa::setsysabi
      // still reconciles gifted RAM out of sysio's pool. Only native set abi may skip a duplicate
      // redeploy -- the ROA path always emits the action.
      if (!suppress_duplicate_check && !sys_variant) {
         duplicate = (old_abi.size() == abi_bytes.size() && std::equal(old_abi.begin(), old_abi.end(), abi_bytes.begin()));
      }

      if (!duplicate) {
         try {
            actions.emplace_back( sys_variant ? create_setsysabi(name(account), abi_bytes)
                                              : create_setabi(name(account), abi_bytes) );
         } SYS_RETHROW_EXCEPTIONS(abi_type_exception,  "Fail to parse ABI JSON")
         if ( shouldSend ) {
            std::cerr << localized("Setting ABI...") << std::endl;
            if( tx_compression == tx_compression_type::default_compression )
               tx_compression = tx_compression_type::zlib;
            send_actions(std::move(actions), signing_keys_opt.get_keys());
         }
      } else {
         std::cerr << localized("Skipping set abi because the new abi is the same as the existing abi") << std::endl;
      }
   };

   add_standard_transaction_options_plus_signing(contract_cmd, "account@active");
   add_standard_transaction_options_plus_signing(code_cmd, "account@active");
   add_standard_transaction_options_plus_signing(abi_cmd, "account@active");
   contract_cmd->callback([&] {
      if(!contract_clear) SYS_ASSERT( !contractPath.empty(), contract_exception, " contract-dir {} is null ", contractPath );
      shouldSend = false;
      set_code_callback();
      set_abi_callback();
      if (actions.size()) {
         std::cerr << localized("Publishing contract...") << std::endl;
         if( tx_compression == tx_compression_type::default_compression )
            tx_compression = tx_compression_type::zlib;
         send_actions(std::move(actions), signing_keys_opt.get_keys());
      } else {
         std::cout << "no transaction is sent" << std::endl;
      }
   });
   code_cmd->callback(set_code_callback);
   abi_cmd->callback(set_abi_callback);

   // set account
   auto set_account_cmd = set_cmd->add_subcommand("account", localized("Set or update blockchain account state"))->require_subcommand();

   // set account permission
   auto setAccountPermission = set_account_permission_subcommand(set_account_cmd);

   // set action
   auto set_action_cmd = set_cmd->add_subcommand("action", localized("Set or update blockchain action state"))->require_subcommand();

   // set action permission
   auto setActionPermission = set_action_permission_subcommand(set_action_cmd);

   // Transfer subcommand
   string con = "sysio.token";
   string sender;
   string recipient;
   string amount;
   string memo;

   auto transfer_cmd = app.add_subcommand("transfer", localized("Transfer tokens from account to account"));
   transfer_cmd->add_option("sender", sender, localized("The account sending tokens"))->required();
   transfer_cmd->add_option("recipient", recipient, localized("The account receiving tokens"))->required();
   transfer_cmd->add_option("amount", amount, localized("The amount of tokens to send"))->required();
   transfer_cmd->add_option("memo", memo, localized("The memo for the transfer"));
   transfer_cmd->add_option("--contract,-c", con, localized("The contract that controls the token, defaults to sysio.token for asset amounts"));

   add_standard_transaction_options_plus_signing(transfer_cmd, "sender@active");
   transfer_cmd->callback([&] {
      auto transfer_amount = to_asset(name(con), amount);
      auto transfer = create_transfer(con, name(sender), name(recipient), transfer_amount, memo);
      send_actions( { transfer }, signing_keys_opt.get_keys());
   });

   // Net subcommand
   string new_host;
   auto net_cmd = app.add_subcommand( "net", localized("Interact with local p2p network connections"));
   net_cmd->require_subcommand();
   auto connect_cmd = net_cmd->add_subcommand("connect", localized("Start a new connection to a peer"));
   connect_cmd->add_option("host", new_host, localized("The hostname:port to connect to."))->required();
   connect_cmd->callback([&] {
      const auto& v = call(::default_url, net_connect, new_host);
      std::cout << fc::json::to_pretty_string(v) << std::endl;
   });

   auto disconnect_cmd = net_cmd->add_subcommand("disconnect", localized("Close an existing connection"));
   disconnect_cmd->add_option("host", new_host, localized("The hostname:port to disconnect from."))->required();
   disconnect_cmd->callback([&] {
      const auto& v = call(::default_url, net_disconnect, new_host);
      std::cout << fc::json::to_pretty_string(v) << std::endl;
   });

   auto status_cmd = net_cmd->add_subcommand("status", localized("Status of existing connection"));
   status_cmd->add_option("host", new_host, localized("The hostname:port to query status of connection"))->required();
   status_cmd->callback([&] {
      const auto& v = call(::default_url, net_status, new_host);
      std::cout << fc::json::to_pretty_string(v) << std::endl;
   });

   auto connections_cmd = net_cmd->add_subcommand("peers", localized("Status of all existing peers"));
   connections_cmd->callback([&] {
      const auto& v = call(::default_url, net_connections);
      std::cout << fc::json::to_pretty_string(v) << std::endl;
   });



   // Wallet subcommand
   auto wallet_cmd = app.add_subcommand( "wallet", localized("Interact with local wallet"));
   wallet_cmd->require_subcommand();
   // create wallet
   string wallet_name = "default";
   string password_file;
   /// CLI11 option storage is referenced by registered callbacks after subcommand setup blocks exit.
   string wallet_key_str;
   string wallet_rm_key_str;
   string wallet_rm_name;
   string wallet_create_key_type;
   string new_key_name;
   string current_key_name;
   string pub_key_str;
   string priv_key_str;
   auto create_wallet_cmd = wallet_cmd->add_subcommand("create", localized("Create a new wallet locally"));
   create_wallet_cmd->add_option("-n,--name", wallet_name, localized("The name of the new wallet"))->capture_default_str();
   create_wallet_cmd->add_option("-f,--file", password_file, localized("Name of file to write wallet password output to. (Must be set, unless \"--to-console\" is passed"));
   create_wallet_cmd->add_flag( "--to-console", print_console, localized("Print password to console."));
   create_wallet_cmd->callback([&wallet_name, &password_file, &print_console] {
      SYSC_ASSERT( !password_file.empty() ^ print_console, "ERROR: Either indicate a file using \"--file\" or pass \"--to-console\"" );
      std::optional<fc::secure_output_file> password_out;
      if (!password_file.empty())
         password_out.emplace(password_file);

      const auto& v = call(wallet_url, wallet_create, wallet_name);
      std::cout << localized("Creating wallet: ${wallet_name}", ("wallet_name", wallet_name)) << std::endl;
      std::cout << localized("Save password to use in the future to unlock this wallet.") << std::endl;
      std::cout << localized("Without password imported keys will not be retrievable.") << std::endl;
      if (print_console) {
         std::cout << fc::json::to_pretty_string(v) << std::endl;
      } else {
         std::cerr << localized("saving password to ${filename}", ("filename", password_file)) << std::endl;
         auto password_str = fc::json::to_pretty_string(v);
         boost::replace_all(password_str, "\"", "");
         auto& out = password_out.value();
         out.write(password_str);
         out.close();
      }
   });

   // open wallet
   auto open_wallet_cmd = wallet_cmd->add_subcommand("open", localized("Open an existing wallet"));
   open_wallet_cmd->add_option("-n,--name", wallet_name, localized("The name of the wallet to open"));
   open_wallet_cmd->callback([&wallet_name] {
      call(wallet_url, wallet_open, wallet_name);
      std::cout << localized("Opened: ${wallet_name}", ("wallet_name", wallet_name)) << std::endl;
   });

   // lock wallet
   auto lock_wallet_cmd = wallet_cmd->add_subcommand("lock", localized("Lock wallet"));
   lock_wallet_cmd->add_option("-n,--name", wallet_name, localized("The name of the wallet to lock"));
   lock_wallet_cmd->callback([&wallet_name] {
      call(wallet_url, wallet_lock, wallet_name);
      std::cout << localized("Locked: ${wallet_name}", ("wallet_name", wallet_name)) << std::endl;
   });

   // lock all wallets
   {
      auto lock_all_wallets_cmd = wallet_cmd->add_subcommand("lock_all", localized("Lock all unlocked wallets"));
      lock_all_wallets_cmd->callback([] {
         call(wallet_url, wallet_lock_all);
         std::cout << localized("Locked All Wallets") << std::endl;
      });
   }

   // unlock wallet
   string wallet_pw;
   {
      auto unlock_wallet_cmd = wallet_cmd->add_subcommand("unlock", localized("Unlock wallet"));
      unlock_wallet_cmd->add_option("-n,--name", wallet_name, localized("The name of the wallet to unlock"));
      unlock_wallet_cmd->add_option("--password", wallet_pw, localized("The password returned by wallet create"))->expected(0, 1);
      unlock_wallet_cmd->callback([&wallet_name, &wallet_pw] {
         prompt_for_wallet_password(wallet_pw, wallet_name);

         fc::variants vs = {fc::variant(wallet_name), fc::variant(wallet_pw)};
         call(wallet_url, wallet_unlock, vs);
         std::cout << localized("Unlocked: ${wallet_name}", ("wallet_name", wallet_name)) << std::endl;
      });
   }

   // import keys into wallet
   {
      auto import_wallet_cmd = wallet_cmd->add_subcommand("import", localized("Import private key into wallet"));
      import_wallet_cmd->add_option("-n,--name", wallet_name, localized("The name of the wallet to import key into"));
      import_wallet_cmd
         ->add_option("--private-key", wallet_key_str,
                      localized("Private key to import (WIF, PVT_K1_/PVT_R1_/PVT_EM_/PVT_ED_/PVT_BLS_ prefixed, or a "
                                "raw Ethereum secret: 64 hex, 0x optional)"))
         ->expected(0, 1);
      import_wallet_cmd->callback([&wallet_name, &wallet_key_str] {
         if( wallet_key_str.size() == 0 ) {
            std::cout << localized("private key: ");
            fc::set_console_echo(false);
            std::getline( std::cin, wallet_key_str, '\n' );
            fc::set_console_echo(true);
         }

         const private_key_type wallet_key = parse_wallet_private_key(wallet_key_str);
         public_key_type pubkey = wallet_key.get_public_key();

         fc::variants vs = {fc::variant(wallet_name), fc::variant(wallet_key)};
         call(wallet_url, wallet_import_key, vs);
         std::cout << localized("imported private key for: ${pubkey}", ("pubkey", pubkey.to_string({}))) << std::endl;
      });
   }

   // remove keys from wallet
   {
      auto remove_key_wallet_cmd = wallet_cmd->add_subcommand("remove_key", localized("Remove public_key and associated private_key from wallet"));
      remove_key_wallet_cmd->add_option("-n,--name", wallet_name, localized("The name of the wallet to remove key from"));
      remove_key_wallet_cmd->add_option("key", wallet_rm_key_str, localized("Public key to remove"))->required();
      remove_key_wallet_cmd->add_option("--password", wallet_pw, localized("The password returned by wallet create"))->expected(0, 1);
      remove_key_wallet_cmd->callback([&wallet_name, &wallet_pw, &wallet_rm_key_str] {
         prompt_for_wallet_password(wallet_pw, wallet_name);
         try {
            public_key_type pubkey = public_key_type::from_string(wallet_rm_key_str);
         } catch (...) {
            SYS_THROW(public_key_type_exception, "Invalid public key: {}", wallet_rm_key_str)
         }
         fc::variants vs = {fc::variant(wallet_name), fc::variant(wallet_pw), fc::variant(wallet_rm_key_str)};
         call(wallet_url, wallet_remove_key, vs);
         std::cout << localized("removed private key for: ${pubkey}", ("pubkey", wallet_rm_key_str)) << std::endl;
      });
   }

   {
      auto remove_name_wallet_cmd = wallet_cmd->add_subcommand("remove_name", localized("Remove named key set from wallet"));
      remove_name_wallet_cmd->add_option("-n,--name", wallet_name, localized("The name of the wallet to remove key set from"));
      remove_name_wallet_cmd->add_option("name", wallet_rm_name, localized("The named set to remove"))->required();
      remove_name_wallet_cmd->add_option("--password", wallet_pw, localized("The password returned by wallet create"))->expected(0, 1);
      remove_name_wallet_cmd->callback([&wallet_name, &wallet_pw, &wallet_rm_name] {
         prompt_for_wallet_password(wallet_pw, wallet_name);
         fc::variants vs = {fc::variant(wallet_name), fc::variant(wallet_pw), fc::variant(wallet_rm_name)};
         call(wallet_url, wallet_remove_name, vs);
         std::cout << localized("removed: ${n}", ("n", wallet_rm_name)) << std::endl;
      });
   }

   // create a key within wallet
   {
      auto create_key_in_wallet_cmd = wallet_cmd->add_subcommand("create_key", localized("Create private key within wallet"));
      create_key_in_wallet_cmd->add_option("-n,--name", wallet_name, localized("The name of the wallet to create key into"))->capture_default_str();
      create_key_in_wallet_cmd->add_option("key_type", wallet_create_key_type, localized("Key type to create (K1/R1/EM/ED)"))->type_name("K1/R1/EM/ED")->capture_default_str();
      create_key_in_wallet_cmd->callback([&wallet_name, &wallet_create_key_type] {
         //an empty key type is allowed -- it will let the underlying wallet pick which type it prefers
         fc::variants vs = {fc::variant(wallet_name), fc::variant(wallet_create_key_type)};
         const auto& v = call(wallet_url, wallet_create_key, vs);
         std::cout << localized("Created new private key with a public key of: ") << fc::json::to_pretty_string(v) << std::endl;
      });
   }

   // list wallets
   {
      auto list_wallet_cmd = wallet_cmd->add_subcommand("list", localized("List opened wallets, * = unlocked"));
      list_wallet_cmd->callback([] {
         std::cout << localized("Wallets:") << std::endl;
         const auto& v = call(wallet_url, wallet_list);
         std::cout << fc::json::to_pretty_string(v) << std::endl;
      });
   }

   // list keys
   {
      auto list_keys_cmd = wallet_cmd->add_subcommand("keys", localized("List of public keys from all unlocked wallets."));
      list_keys_cmd->callback([] {
         const auto& v = call(wallet_url, wallet_public_keys);
         std::cout << fc::json::to_pretty_string(v) << std::endl;
      });
   }

   // list keys by name
   {
      auto list_keys_by_name_cmd = wallet_cmd->add_subcommand("keys_by_name", localized("List of public keys from all unlocked wallets."));
      list_keys_by_name_cmd->add_option("-n,--name", wallet_name, localized("The name of the wallet to list keys from"))->capture_default_str();
      list_keys_by_name_cmd->add_option("--password", wallet_pw, localized("The password returned by wallet create"))->expected(0, 1);
      list_keys_by_name_cmd->callback([&] {
         get_or_prompt_wallet_password(wallet_pw, wallet_name);
         fc::variants vs = {fc::variant(wallet_name), fc::variant(wallet_pw)};
         const auto& v = call(wallet_url, wallet_list_keys_by_name, vs);
         std::cout << fc::json::to_pretty_string(v) << std::endl;
      });
   }


   {
      struct set_key_name_criteria {
         std::string uri_path;
         std::string value;
      };

      auto set_key_name_cmd = wallet_cmd->add_subcommand("set_key_name", localized("Set a key name."));
      set_key_name_cmd->add_option("-n,--name", wallet_name, localized("The name of the wallet to list keys from"))->capture_default_str();
      set_key_name_cmd->add_option("--password", wallet_pw, localized("The password returned by wallet create"))->expected(0, 1);
      set_key_name_cmd->add_option("--public-key", pub_key_str, localized("Public key mapped to desired name"));
      set_key_name_cmd->add_option("--private-key", priv_key_str, localized("Private key mapped to desired name"));
      set_key_name_cmd->add_option("--current-key-name", current_key_name, localized("Existing key name mapped to key pair"));
      set_key_name_cmd->add_option("--new-key-name", new_key_name, localized("Desired key name"))->required(true);
      set_key_name_cmd->callback([&] {

         // DETERMINE CRITERIA PROVIDED, MAX 1
         auto criteria_candidates = vector<set_key_name_criteria>{
                                                          {wallet_set_key_name_with_public_key, pub_key_str},
                                                          {wallet_set_key_name_with_private_key, priv_key_str},
                                                          {wallet_set_key_name, current_key_name}
                                                       } | views::filter([&](const set_key_name_criteria& c) { return !c.value.empty(); })
         | ranges::to<std::vector>();

         SYSC_ASSERT(criteria_candidates.size() == 1, "ERROR: Exactly one of --public-key, --private-key, or --current-key-name must be provided");
         get_or_prompt_wallet_password(wallet_pw, wallet_name);

         auto criteria = criteria_candidates.front();

         fc::variants vs = {
            fc::variant(wallet_name),
            fc::variant(wallet_pw),
            fc::variant(new_key_name),
            fc::variant(criteria.value),
         };
         call(wallet_url, criteria.uri_path, vs);
         std::cout << localized("Set name to ${n}", ("n", new_key_name)) << std::endl;
      });
   }

   // list private keys
   auto list_priv_keys_cmd = wallet_cmd->add_subcommand("private_keys", localized("List of private keys from an unlocked wallet."));
   list_priv_keys_cmd->add_option("-n,--name", wallet_name, localized("The name of the wallet to list keys from"))->capture_default_str();
   list_priv_keys_cmd->add_option("--password", wallet_pw, localized("The password returned by wallet create"))->expected(0, 1);
   list_priv_keys_cmd->callback([&] {
      get_or_prompt_wallet_password(wallet_pw, wallet_name);
      fc::variants vs = {fc::variant(wallet_name), fc::variant(wallet_pw)};
      const auto& v = call(wallet_url, wallet_list_keys, vs);
      std::cout << fc::json::to_pretty_string(v) << std::endl;
   });

   auto stop_kiod_cmd = wallet_cmd->add_subcommand("stop", localized("Stop ${k}.", ("k", key_store_executable_name)));
   stop_kiod_cmd->callback([] {
      const auto& v = call(wallet_url, kiod_stop);
      if ( !v.is_object() || v.get_object().size() != 0 ) { //on success kiod responds with empty object
         std::cerr << fc::json::to_pretty_string(v) << std::endl;
      } else {
         std::cout << "OK" << std::endl;
      }
   });

   // sign subcommand
   string trx_json_to_sign;
   string str_private_key;
   str_chain_id = {};
   string str_private_key_file;
   string str_public_key;
   bool push_trx = false;

   auto sign_cmd = app.add_subcommand("sign", localized("Sign a transaction"));
   // Not required(): the em_* / ed_* subcommands below sign other payloads. CLI11 would demand a required positional
   // for them too, and would even take a subcommand's name as the transaction.
   sign_cmd->add_option("transaction", trx_json_to_sign,
                                  localized("The JSON string or filename defining the transaction to sign"))->capture_default_str();
   sign_cmd->add_option("-k,--private-key", str_private_key, localized("The private key that will be used to sign the transaction"))->expected(0, 1);
   sign_cmd->add_option("--public-key", str_public_key, localized("Ask ${exec} to sign with the corresponding private key of the given public key", ("exec", key_store_executable_name)));
   sign_cmd->add_option("-c,--chain-id", str_chain_id, localized("The chain id that will be used to sign the transaction"));
   sign_cmd->add_flag("-p,--push-transaction", push_trx, localized("Push transaction after signing"));

   sign_cmd->callback([&] {
      // CLI11 runs this callback after a subcommand's own; a subcommand signs something other than a transaction.
      if (!sign_cmd->get_subcommands().empty())
         return;
      // An optional `transaction` lets `-k` take the next argument even when it is the transaction (`sign -k <trx>`,
      // key typed at the prompt), which CLI11 left to the positional while it was required. Take it back only when it
      // can be a transaction: anything else may be a mistyped key, which the transaction parser would print.
      if (trx_json_to_sign.empty() && looks_like_transaction(str_private_key))
         std::swap(trx_json_to_sign, str_private_key);
      SYSC_ASSERT( !trx_json_to_sign.empty(), "ERROR: transaction is required" );
      SYSC_ASSERT( str_private_key.empty() || str_public_key.empty(), "ERROR: Either -k/--private-key or --public-key or none of them can be set" );
      fc::variant trx_var = json_from_file_or_string(trx_json_to_sign);

      // If transaction was packed, unpack it before signing
      bool was_packed_trx = false;
      if( trx_var.is_object() ) {
         fc::variant_object& vo = trx_var.get_object();
         if( vo.contains("packed_trx") ) {
            packed_transaction packed_trx;
            try {
              packed_trx = to_packed_transaction( trx_var );
            } SYS_RETHROW_EXCEPTIONS( transaction_type_exception, "Invalid packed transaction format: '{}'",
                                      fc::json::to_string(trx_var, fc::time_point::maximum()))
           const signed_transaction& strx = packed_trx.get_signed_transaction();
           trx_var = strx;
           was_packed_trx = true;
         }
      }

      signed_transaction trx;
      try {
        abi_serializer::from_variant( trx_var, trx, abi_serializer_resolver_empty, abi_serializer::create_yield_function( abi_serializer_max_time ) );
      } SYS_RETHROW_EXCEPTIONS(transaction_type_exception, "Invalid transaction format: '{}'",
                               fc::json::to_string(trx_var, fc::time_point::maximum()))

      std::optional<chain_id_type> chain_id;

      if( str_chain_id.size() == 0 ) {
         ilog( "grabbing chain_id from {}", node_executable_name );
         auto info = get_info();
         chain_id = info.chain_id;
      } else {
         chain_id = chain_id_type(str_chain_id);
      }

      if( str_public_key.size() > 0 ) {
         public_key_type pub_key;
         try {
            pub_key = public_key_type::from_string(str_public_key);
         } SYS_RETHROW_EXCEPTIONS(public_key_type_exception, "Invalid public key: {}", str_public_key)
         fc::variant keys_var(flat_set<public_key_type>{ pub_key });
         sign_transaction(trx, keys_var, *chain_id);
      } else {
         if( str_private_key.size() == 0 ) {
            std::cerr << localized("private key: ");
            fc::set_console_echo(false);
            std::getline( std::cin, str_private_key, '\n' );
            fc::set_console_echo(true);
         }
         trx.sign(parse_private_key(str_private_key, fc::crypto::private_key::key_type::unknown), *chain_id);
      }

      if(push_trx) {
         auto trx_result = call(push_txn_func, packed_transaction(trx, packed_transaction::compression_type::none));
         std::cout << fc::json::to_pretty_string(trx_result) << std::endl;
      } else {
         if ( was_packed_trx ) { // pack it as before
           std::cout << fc::json::to_pretty_string(packed_transaction(trx,packed_transaction::compression_type::none)) << std::endl;
         } else {
           std::cout << fc::json::to_pretty_string(trx) << std::endl;
         }
      }
   });

   // Signatures by an external wallet's key: `sign <key type>_<payload>`, so each scheme stays unambiguous as more key
   // types are added.
   sign_cmd->require_subcommand(0, 1);
   auto signEmDigest = sign_em_digest_subcommand(sign_cmd);
   auto signEmDigestRecover = sign_em_digest_recover_subcommand(sign_cmd);
   auto signEmMessage = sign_wallet_message_subcommand(sign_cmd, em_wallet_message);
   auto signEdMessage = sign_wallet_message_subcommand(sign_cmd, ed_wallet_message);

   // Push subcommand
   auto push_cmd = app.add_subcommand("push", localized("Push arbitrary transactions to the blockchain"));
   push_cmd->require_subcommand();

   // push action
   string contract_account;
   string action;
   string data;
   vector<string> permissions;
   auto action_cmd = push_cmd->add_subcommand("action", localized("Push a transaction with a single action"));
   action_cmd->fallthrough(false);
   action_cmd->add_option("account", contract_account,
                                 localized("The account providing the contract to execute"))->required()->capture_default_str();
   action_cmd->add_option("action", action,
                                 localized("A JSON string or filename defining the action to execute on the contract"))->required()->capture_default_str();
   action_cmd->add_option("data", data, localized("The arguments to the contract"))->required();
   action_cmd->add_flag("--dry-run", tx_dry_run, localized("Specify an action is dry-run"));
   action_cmd->add_flag("--read", tx_read, localized("Specify an action is read-only"));

   add_standard_transaction_options_plus_signing(action_cmd);
   action_cmd->callback([&] {
      fc::variant action_args_var;
      if( !data.empty() ) {
         action_args_var = json_from_file_or_string(data, fc::json::parse_type::relaxed_parser);
      }
      auto accountPermissions = get_account_permissions(tx_permission);

      send_actions({chain::action{accountPermissions, name(contract_account), name(action),
                                  variant_to_bin( name(contract_account), name(action), action_args_var ) }}, signing_keys_opt.get_keys());
   });

   // push transaction
   string trx_to_push;

   std::vector<string> extra_signatures;
   CLI::callback_t extra_sig_opt_callback = [&](CLI::results_t res) {
     vector<string>::iterator itr;
     for (itr = res.begin(); itr != res.end(); ++itr) {
       extra_signatures.push_back(*itr);
     }
     return true;
   };

   auto trx_cmd = push_cmd->add_subcommand("transaction", localized("Push an arbitrary JSON transaction"));
   trx_cmd->add_option("transaction", trx_to_push, localized("The JSON string or filename defining the transaction to push"))->required();
   trx_cmd->add_option("--signature", extra_sig_opt_callback, localized("append a signature to the transaction; repeat this option to append multiple signatures"))->type_size(0, 1000);
   add_standard_transaction_options_plus_signing(trx_cmd);
   trx_cmd->add_flag("--dry-run", tx_dry_run, localized("Specify a transaction is dry-run"));
   trx_cmd->add_flag("--read", tx_read, localized("Specify a transaction is read-only"));

   trx_cmd->callback([&] {
      fc::variant trx_var = json_from_file_or_string(trx_to_push);
      signed_transaction trx;
      try {
         trx = trx_var.as<signed_transaction>();
      } catch( const std::exception& ) {
         // unable to convert so try via abi
         abi_serializer::from_variant( trx_var, trx, abi_serializer_resolver, abi_serializer::create_yield_function( abi_serializer_max_time ) );
      }
      for (const string& sig : extra_signatures) {
         trx.signatures.push_back(fc::crypto::signature::from_string(sig));
      }
      std::cout << fc::json::to_pretty_string( push_transaction( trx, signing_keys_opt.get_keys() )) << std::endl;
   });

   // push transactions
   string trxs_json;
   auto trxs_cmd = push_cmd->add_subcommand("transactions", localized("Push an array of arbitrary JSON transactions"));
   trxs_cmd->add_option("transactions", trxs_json, localized("The JSON string or filename defining the array of the transactions to push"))->required();
   trxs_cmd->callback([&] {
      fc::variant trx_var = json_from_file_or_string(trxs_json);
      auto trxs_result = call(push_txns_func, trx_var);
      std::cout << fc::json::to_pretty_string(trxs_result) << std::endl;
   });


   // multisig subcommand
   auto msig_cmd = app.add_subcommand("multisig", localized("Multisig contract commands"));
   msig_cmd->require_subcommand();

   // multisig propose
   string proposal_name;
   string requested_perm;
   string transaction_perm;
   string proposed_transaction;
   string proposed_contract;
   string proposed_action;
   string proposer;
   unsigned int proposal_expiration_hours = 24;
   CLI::callback_t parse_expiration_hours = [&](CLI::results_t res) -> bool {
      unsigned int value_s;
      if (res.size() == 0 || !CLI::detail::lexical_cast(res[0], value_s)) {
         return false;
      }

      proposal_expiration_hours = static_cast<uint64_t>(value_s);
      return true;
   };

   auto propose_action_cmd = msig_cmd->add_subcommand("propose", localized("Propose action"));
   add_standard_transaction_options_plus_signing(propose_action_cmd, "proposer@active");
   propose_action_cmd->add_option("proposal_name", proposal_name, localized("The proposal name (string)"))->required();
   propose_action_cmd->add_option("requested_permissions", requested_perm, localized("The JSON string or filename defining requested permissions"))->required();
   propose_action_cmd->add_option("trx_permissions", transaction_perm, localized("The JSON string or filename defining transaction permissions"))->required();
   propose_action_cmd->add_option("contract", proposed_contract, localized("The contract to which deferred transaction should be delivered"))->required();
   propose_action_cmd->add_option("action", proposed_action, localized("The action of deferred transaction"))->required();
   propose_action_cmd->add_option("data", proposed_transaction, localized("The JSON string or filename defining the action to propose"))->required();
   propose_action_cmd->add_option("proposer", proposer, localized("Account proposing the transaction"));
   propose_action_cmd->add_option("proposal_expiration", parse_expiration_hours, localized("Proposal expiration interval in hours"));

   propose_action_cmd->callback([&] {
      fc::variant requested_perm_var = json_from_file_or_string(requested_perm);
      fc::variant transaction_perm_var = json_from_file_or_string(transaction_perm);
      fc::variant trx_var = json_from_file_or_string(proposed_transaction);
      transaction proposed_trx;
      try {
         proposed_trx = trx_var.as<transaction>();
      } SYS_RETHROW_EXCEPTIONS(transaction_type_exception, "Invalid transaction format: '{}'",
                               fc::json::to_string(trx_var, fc::time_point::maximum()))
      bytes proposed_trx_serialized = variant_to_bin( name(proposed_contract), name(proposed_action), trx_var );

      vector<permission_level> reqperm;
      try {
         reqperm = requested_perm_var.as<vector<permission_level>>();
      } SYS_RETHROW_EXCEPTIONS(transaction_type_exception, "Wrong requested permissions format: '{}'", fc::json::to_log_string(requested_perm_var));

      vector<permission_level> trxperm;
      try {
         trxperm = transaction_perm_var.as<vector<permission_level>>();
      } SYS_RETHROW_EXCEPTIONS(transaction_type_exception, "Wrong transaction permissions format: '{}'", fc::json::to_log_string(transaction_perm_var));

      auto accountPermissions = get_signer_permissions(proposer, "proposer");

      transaction trx;

      trx.expiration = fc::time_point_sec( fc::time_point::now() + fc::hours(proposal_expiration_hours) );
      trx.ref_block_num = 0;
      trx.ref_block_prefix = 0;
      trx.max_net_usage_words = 0;
      trx.max_cpu_usage_ms = 0;
      trx.actions = { chain::action(trxperm, name(proposed_contract), name(proposed_action), proposed_trx_serialized) };

      fc::to_variant(trx, trx_var);

      auto args = fc::mutable_variant_object()
         ("proposer", proposer )
         ("proposal_name", proposal_name)
         ("requested", requested_perm_var)
         ("trx", trx_var);

      send_actions({chain::action{accountPermissions, "sysio.msig"_n, "propose"_n, variant_to_bin( "sysio.msig"_n, "propose"_n, args ) }}, signing_keys_opt.get_keys());
   });

   //multisig propose transaction
   auto propose_trx_cmd = msig_cmd->add_subcommand("propose_trx", localized("Propose transaction"));
   add_standard_transaction_options_plus_signing(propose_trx_cmd, "proposer@active");
   propose_trx_cmd->add_option("proposal_name", proposal_name, localized("The proposal name (string)"))->required();
   propose_trx_cmd->add_option("requested_permissions", requested_perm, localized("The JSON string or filename defining requested permissions"))->required();
   propose_trx_cmd->add_option("transaction", trx_to_push, localized("The JSON string or filename defining the transaction to push"))->required();
   propose_trx_cmd->add_option("proposer", proposer, localized("Account proposing the transaction"));

   propose_trx_cmd->callback([&] {
      fc::variant requested_perm_var = json_from_file_or_string(requested_perm);
      fc::variant trx_var = json_from_file_or_string(trx_to_push);

      // The propose action takes the inner trx as a `transaction`, and the
      // chain `transaction` ABI types `action.data` as `bytes`. variant_to_bin
      // (below) only handles the case where each action's `data` is already a
      // hex string. If the user handed us structured `data` objects — the
      // natural shape, the same one `clio push transaction` accepts — the
      // literal cast below throws "Bad Cast — Invalid cast from object_type to
      // string" and we fall through to the ABI-resolver-aware decoder, which
      // fetches each contract's ABI on demand and recursively encodes the
      // inner action data. Mirrors the fallback in the `push transaction`
      // callback (~line 3145). Strict superset of the old behavior: if the
      // input is already in the legacy hex-data form, the literal cast
      // succeeds and we never enter the catch.
      try {
         (void)trx_var.as<transaction>();
      } catch ( const std::exception& ) {
         transaction trx;
         try {
            abi_serializer::from_variant( trx_var, trx, abi_serializer_resolver,
                                          abi_serializer::create_yield_function( abi_serializer_max_time ) );
         } SYS_RETHROW_EXCEPTIONS( transaction_type_exception,
                                   "Failed to encode proposed transaction. If actions reference contracts whose ABI cannot be fetched, "
                                   "either deploy them first or pre-encode action data as hex." )
         trx_var = trx; // implicit conversion serializes vector<char> action data as hex
      }

      auto account_permissions = get_signer_permissions(proposer, "proposer");

      auto args = fc::mutable_variant_object()
         ("proposer", proposer )
         ("proposal_name", proposal_name)
         ("requested", requested_perm_var)
         ("trx", trx_var);

      send_actions({chain::action{account_permissions, "sysio.msig"_n, "propose"_n, variant_to_bin( "sysio.msig"_n, "propose"_n, args ) }}, signing_keys_opt.get_keys());
   });


   // multisig review
   bool show_approvals_in_multisig_review = false;
   auto review_cmd = msig_cmd->add_subcommand("review", localized("Review transaction"));
   review_cmd->add_option("proposer", proposer, localized("The proposer name (string)"))->required();
   review_cmd->add_option("proposal_name", proposal_name, localized("The proposal name (string)"))->required();
   review_cmd->add_flag( "--show-approvals", show_approvals_in_multisig_review, localized("Show the status of the approvals requested within the proposal") );

   review_cmd->callback([&] {
      // Fetch the proposal via the contract's read-only `getproposal` action instead of
      // reaching into the `proposal` KV row directly. The contract reassembles chunked
      // proposals on its side and returns a single struct with `packed_transaction`
      // populated regardless of how the bytes are physically laid out on disk. This
      // makes clio storage-layout-agnostic — if sysio.msig refactors its tables again
      // in the future, this code keeps working as long as `getproposal`'s signature
      // is preserved.
      auto getproposal_args = fc::mutable_variant_object()
         ("proposer",      proposer)
         ("proposal_name", proposal_name);

      chain::action getproposal_act{
         {},                                  // no authorization needed for a read-only call
         "sysio.msig"_n, "getproposal"_n,
         variant_to_bin( "sysio.msig"_n, "getproposal"_n, fc::variant(getproposal_args) )
      };

      signed_transaction ro_trx;
      ro_trx.actions.push_back( getproposal_act );

      // Tapos / expiration: read-only trxs are never broadcast or persisted, but the
      // chain still validates the header. Use the same defaults `push_transaction` uses.
      auto info = get_info();
      ro_trx.expiration = fc::time_point_sec{ info.head_block_time + tx_expiration };
      ro_trx.set_reference_block( info.last_irreversible_block_id );

      fc::variant result1;
      try {
         result1 = call( send_read_only_txn_func,
                         fc::mutable_variant_object("transaction",
                            packed_transaction( ro_trx, packed_transaction::compression_type::none )) );
      } catch( chain::missing_chain_api_plugin_exception& ) {
         std::cerr << "send_read_only_transaction RPC is not supported by this node — "
                      "ensure the API node is started with --read-only-threads N (N >= 1) and is "
                      "not a producer node." << std::endl;
         throw;
      } catch( const fc::exception& e ) {
         // The contract's `proptable.get(..., "proposal not found")` assertion surfaces
         // here as a generic fc::exception (do_http_call constructs one from the chain's
         // error envelope at httpc.cpp:83) with code 3050003 / sysio_assert_message
         // and "proposal not found" embedded in the log message. Print the historical
         // friendly message for that specific case and rethrow everything else, so
         // network errors, server errors, parse failures, and unrelated contract
         // assertions are not silently masked as a missing proposal.
         if( e.to_string().find("proposal not found") != std::string::npos ) {
            std::cerr << "Proposal not found" << std::endl;
            return;
         }
         throw;
      }

      // The action's return value is the assembled `proposal` struct. chain_plugin
      // ABI-decodes it into `return_value_data` when the contract's ABI has an
      // `action_results` entry for the action — which sysio.msig's ABI does. Pull
      // the decoded variant out of the trace and use it the same way the old
      // get_table_rows code path used the row's "value" field.
      //
      // The envelope walk is wrapped in a try/catch because any of the
      // `get_object()` / `get_array()` / `operator[]` accesses can throw on a
      // misshapen response (bad_cast_exception for wrong types,
      // key_not_found_exception for missing fields). We take the address of the
      // final decoded object so `proposal_object` can be used by the downstream
      // code without duplicating the ~200 KiB packed_transaction field — the
      // pointed-to variant_object lives inside `result1`, which outlives the try
      // block. On any parse failure we print the raw response so the user can
      // diagnose what the node actually returned.
      const fc::variant_object* proposal_object_ptr = nullptr;
      try {
         const auto& processed = result1.get_object()["processed"].get_object();
         const auto& action_traces = processed["action_traces"].get_array();
         if( action_traces.empty() ) {
            std::cerr << "Proposal not found" << std::endl;
            return;
         }
         const auto& first_trace = action_traces[0].get_object();
         if( !first_trace.contains("return_value_data") ) {
            std::cerr << "Node returned no decoded action_results for sysio.msig::getproposal — "
                         "the chain may be running a sysio.msig version that does not expose this action." << std::endl;
            return;
         }
         proposal_object_ptr = &first_trace["return_value_data"].get_object();
         if( (*proposal_object_ptr)["proposal_name"] != proposal_name ) {
            std::cerr << "Proposal not found" << std::endl;
            return;
         }
      } catch( const fc::exception& e ) {
         std::cerr << "Unexpected shape in send_read_only_transaction response from node for "
                      "sysio.msig::getproposal on " << proposer << "/" << proposal_name << ".\n"
                      "Error: " << e.to_string() << "\n"
                      "Response: " << fc::json::to_pretty_string( result1 ) << std::endl;
         return;
      }
      const auto& proposal_object = *proposal_object_ptr;

      enum class approval_status {
         unapproved,
         approved,
         invalidated
      };

      std::map<permission_level, std::pair<fc::time_point, approval_status>>                               all_approvals;
      std::map<sysio::account_name, std::pair<fc::time_point, vector<decltype(all_approvals)::iterator>>>  provided_approvers;

      bool new_multisig = true;
      if( show_approvals_in_multisig_review ) {
         fc::variants rows2;

         try {
            const auto& result2 = call(get_table_func, fc::mutable_variant_object("json", true)
                                       ("code", "sysio.msig")
                                       ("scope", proposer)
                                       ("table", "approvals2")
                                       ("find", fc::json::to_string(fc::mutable_variant_object("proposal_name", name(proposal_name).to_uint64_t()), fc::time_point::maximum()))
                                 );
            rows2 = result2.get_object()["rows"].get_array();
         } catch( ... ) {
            new_multisig = false;
         }

         if( !rows2.empty() && rows2[0]["value"].get_object()["proposal_name"] == proposal_name ) {
            const auto& approvals_object = rows2[0]["value"].get_object();

            for( const auto& ra : approvals_object["requested_approvals"].get_array() ) {
               auto pl = ra["level"].as<permission_level>();
               all_approvals.emplace( pl, std::make_pair(ra["time"].as<fc::time_point>(), approval_status::unapproved) );
            }

            for( const auto& pa : approvals_object["provided_approvals"].get_array() ) {
               auto pl = pa["level"].as<permission_level>();
               auto res = all_approvals.emplace( pl, std::make_pair(pa["time"].as<fc::time_point>(), approval_status::approved) );
               provided_approvers[pl.actor].second.push_back( res.first );
            }
         } else {
            const auto result3 = call(get_table_func, fc::mutable_variant_object("json", true)
                                       ("code", "sysio.msig")
                                       ("scope", proposer)
                                       ("table", "approvals")
                                       ("find", fc::json::to_string(fc::mutable_variant_object("proposal_name", name(proposal_name).to_uint64_t()), fc::time_point::maximum()))
                                 );
            const auto& rows3 = result3.get_object()["rows"].get_array();
            if( rows3.empty() || rows3[0]["value"].get_object()["proposal_name"] != proposal_name ) {
               std::cerr << "Proposal not found" << std::endl;
               return;
            }

            const auto& approvals_object = rows3[0]["value"].get_object();

            for( const auto& ra : approvals_object["requested_approvals"].get_array() ) {
               auto pl = ra.as<permission_level>();
               all_approvals.emplace( pl, std::make_pair(fc::time_point{}, approval_status::unapproved) );
            }

            for( const auto& pa : approvals_object["provided_approvals"].get_array() ) {
               auto pl = pa.as<permission_level>();
               auto res = all_approvals.emplace( pl, std::make_pair(fc::time_point{}, approval_status::approved) );
               provided_approvers[pl.actor].second.push_back( res.first );
            }
         }

         if( new_multisig ) {
            for( auto& a : provided_approvers ) {
               const auto result4 = call(get_table_func, fc::mutable_variant_object("json", true)
                                          ("code", "sysio.msig")
                                          ("scope", "sysio.msig")
                                          ("table", "invals")
                                          ("find", fc::json::to_string(fc::mutable_variant_object("account", a.first.to_uint64_t()), fc::time_point::maximum()))
                                    );
               const auto& rows4 = result4.get_object()["rows"].get_array();
               if( rows4.empty() || rows4[0]["value"].get_object()["account"].as<sysio::name>() != a.first ) {
                  continue;
               }

               auto invalidation_time = rows4[0]["value"].get_object()["last_invalidation_time"].as<fc::time_point>();
               a.second.first = invalidation_time;

               for( auto& itr : a.second.second ) {
                  if( invalidation_time >= itr->second.first ) {
                     itr->second.second = approval_status::invalidated;
                  }
               }
            }
         }
      }

      const bytes trx_blob = proposal_object["packed_transaction"].as<bytes>();
      const transaction trx = fc::raw::unpack<transaction>(trx_blob);
      const transaction_id_type trx_id = trx.id();

      // `approve` compares its proposal_hash with the sha256 of the stored bytes: computed from an inline proposal,
      // stored as `trx_hash` for a chunked one.
      SYSC_ASSERT( digest_type::hash(trx_blob.data(), trx_blob.size()) == trx_id &&
                      proposal_object["trx_hash"].get_string() == trx_id.str(),
                   "ERROR: The packed transaction of proposal ${proposal} does not match its transaction id ${id}",
                   ("proposal", proposal_name)("id", trx_id) );

      fc::mutable_variant_object obj;
      obj["proposer"] = proposer;
      obj["proposal_name"] = proposal_name;
      obj["transaction_id"] = trx_id;

      // Of the row's fields only these are printed.
      for( const char* field : {"packed_transaction", "earliest_exec_time", "chunk_count", "total_size", "trx_hash"} ) {
         if( const auto entry = proposal_object.find(field); entry != proposal_object.end() ) {
            obj.set( entry->key(), entry->value() );
         }
      }

      fc::variant trx_var;
      abi_serializer abi;
      abi.to_variant(trx, trx_var, abi_serializer_resolver, abi_serializer::create_yield_function( abi_serializer_max_time ));
      obj["transaction"] = trx_var;

      if( show_approvals_in_multisig_review ) {
         fc::variants approvals;

         for( const auto& approval : all_approvals ) {
            fc::mutable_variant_object approval_obj;
            approval_obj["level"] = approval.first;
            switch( approval.second.second ) {
               case approval_status::unapproved:
               {
                  approval_obj["status"] = "unapproved";
                  if( approval.second.first != fc::time_point{} ) {
                     approval_obj["last_unapproval_time"] = approval.second.first;
                  }
               }
               break;
               case approval_status::approved:
               {
                  approval_obj["status"] = "approved";
                  if( new_multisig ) {
                     approval_obj["last_approval_time"] = approval.second.first;
                  }
               }
               break;
               case approval_status::invalidated:
               {
                  approval_obj["status"] = "invalidated";
                  approval_obj["last_approval_time"] = approval.second.first;
                  approval_obj["invalidation_time"] = provided_approvers[approval.first.actor].first;
               }
               break;
            }

            approvals.push_back( std::move(approval_obj) );
         }

         obj["approvals"] = std::move(approvals);
      }

      std::cout << fc::json::to_pretty_string(obj) << std::endl;
   });

   string perm;
   string proposal_hash;
   auto approve_or_unapprove = [&](const string& action) {
      fc::variant perm_var = json_from_file_or_string(perm);

      auto args = fc::mutable_variant_object()
         ("proposer", proposer)
         ("proposal_name", proposal_name)
         ("level", perm_var);

      if( proposal_hash.size() ) {
         args("proposal_hash", proposal_hash);
      }

      auto accountPermissions = get_account_permissions(tx_permission, {name(proposer), sysio::chain::config::active_name});
      send_actions({chain::action{accountPermissions, "sysio.msig"_n, name(action), variant_to_bin( "sysio.msig"_n, name(action), args ) }}, signing_keys_opt.get_keys());
   };

   // multisig approve
   auto approve = msig_cmd->add_subcommand("approve", localized("Approve proposed transaction"));
   add_standard_transaction_options_plus_signing(approve, "proposer@active");
   approve->add_option("proposer", proposer, localized("The proposer name (string)"))->required();
   approve->add_option("proposal_name", proposal_name, localized("The proposal name (string)"))->required();
   approve->add_option("permissions", perm, localized("The JSON string of filename defining approving permissions"))->required();
   approve->add_option("proposal_hash", proposal_hash, localized("Hash of the proposed transaction being approved (its transaction ID, printed by `multisig review` as transaction_id)"))->required();
   approve->callback([&] { approve_or_unapprove("approve"); });

   // multisig unapprove
   auto unapprove = msig_cmd->add_subcommand("unapprove", localized("Unapprove proposed transaction"));
   add_standard_transaction_options_plus_signing(unapprove, "proposer@active");
   unapprove->add_option("proposer", proposer, localized("The proposer name (string)"))->required();
   unapprove->add_option("proposal_name", proposal_name, localized("The proposal name (string)"))->required();
   unapprove->add_option("permissions", perm, localized("The JSON string of filename defining approving permissions"))->required();
   unapprove->callback([&] { approve_or_unapprove("unapprove"); });

   // multisig invalidate
   string invalidator;
   auto invalidate = msig_cmd->add_subcommand("invalidate", localized("Invalidate all multisig approvals of an account"));
   add_standard_transaction_options_plus_signing(invalidate, "invalidator@active");
   invalidate->add_option("invalidator", invalidator, localized("Invalidator name (string)"))->required();
   invalidate->callback([&] {
      auto args = fc::mutable_variant_object()
         ("account", invalidator);

      auto accountPermissions = get_account_permissions(tx_permission, {name(invalidator), sysio::chain::config::active_name});
      send_actions({chain::action{accountPermissions, "sysio.msig"_n, "invalidate"_n, variant_to_bin( "sysio.msig"_n, "invalidate"_n, args ) }}, signing_keys_opt.get_keys());
   });

   // multisig cancel
   string canceler;
   auto cancel = msig_cmd->add_subcommand("cancel", localized("Cancel proposed transaction"));
   add_standard_transaction_options_plus_signing(cancel, "canceler@active");
   cancel->add_option("proposer", proposer, localized("The proposer name (string)"))->required();
   cancel->add_option("proposal_name", proposal_name, localized("The proposal name (string)"))->required();
   cancel->add_option("canceler", canceler, localized("The canceler name (string)"));
   cancel->callback([&]() {
      auto accountPermissions = get_signer_permissions(canceler, "canceler");
      auto args = fc::mutable_variant_object()
         ("proposer", proposer)
         ("proposal_name", proposal_name)
         ("canceler", canceler);

      send_actions({chain::action{accountPermissions, "sysio.msig"_n, "cancel"_n, variant_to_bin( "sysio.msig"_n, "cancel"_n, args ) }}, signing_keys_opt.get_keys());
      }
   );

   // multisig exec
   string executer;
   auto exec = msig_cmd->add_subcommand("exec", localized("Execute proposed transaction"));
   add_standard_transaction_options_plus_signing(exec, "executer@active");
   exec->add_option("proposer", proposer, localized("The proposer name (string)"))->required();
   exec->add_option("proposal_name", proposal_name, localized("The proposal name (string)"))->required();
   exec->add_option("executer", executer, localized("The account paying for execution (string)"));
   exec->callback([&] {
      auto accountPermissions = get_signer_permissions(executer, "executer");

      auto args = fc::mutable_variant_object()
         ("proposer", proposer )
         ("proposal_name", proposal_name)
         ("executer", executer);

      send_actions({chain::action{accountPermissions, "sysio.msig"_n, "exec"_n, variant_to_bin( "sysio.msig"_n, "exec"_n, args ) }}, signing_keys_opt.get_keys());
      }
   );

   // wrap subcommand
   auto wrap = app.add_subcommand("wrap", localized("Wrap contract commands"));
   wrap->require_subcommand();

   // wrap exec
   string wrap_con = "sysio.wrap";
   executer = "";
   string trx_to_exec;
   auto wrap_exec = wrap->add_subcommand("exec", localized("Execute a transaction while bypassing authorization checks"));
   add_standard_transaction_options_plus_signing(wrap_exec, "executer@active & --contract@active");
   wrap_exec->add_option("executer", executer, localized("Account executing the transaction and paying for the deferred transaction RAM"))->required();
   wrap_exec->add_option("transaction", trx_to_exec, localized("The JSON string or filename defining the transaction to execute"))->required();
   wrap_exec->add_option("--contract,-c", wrap_con, localized("The account which controls the wrap contract"));

   wrap_exec->callback([&] {
      fc::variant trx_var = json_from_file_or_string(trx_to_exec);

      auto accountPermissions = get_account_permissions(tx_permission);
      if( accountPermissions.empty() ) {
         accountPermissions = vector<permission_level>{{name(executer), sysio::chain::config::active_name}, {name(wrap_con), sysio::chain::config::active_name}};
      }

      auto args = fc::mutable_variant_object()
         ("executer", executer )
         ("trx", trx_var);

      send_actions({chain::action{accountPermissions, name(wrap_con), "exec"_n, variant_to_bin( name(wrap_con), "exec"_n, args ) }}, signing_keys_opt.get_keys());
   });

   // system subcommand
   auto system = app.add_subcommand("system", localized("Send sysio.system contract action to the blockchain."));
   system->require_subcommand();

   new_user_subcommand newUser{system};
   auto registerProducer = register_producer_subcommand(system);
   auto unregisterProducer = unregister_producer_subcommand(system);

   auto listProducers = list_producers_subcommand(system);

   system_claim_subcommand claimPay{system, sysio_system::action_claimpay,
      "Claim the epoch pay credited to a producer, standby or batch operator"};
   system_claim_subcommand claimNodeDistribution{system, sysio_system::action_claimnodedis,
      "Claim the vested node owner distribution"};

   auto activate = activate_subcommand(system);

   auto createLink = createlink_subcommand(system);

   // System-contract code/abi deployment routed through sysio.roa: the privileged roa contract
   // performs the inline setcode/setabi, makes the target privileged, and gifts the exact RAM out of
   // sysio's pool (a conserving transfer, reclaimed on redeploy of smaller code). Grouped under
   // `system` because they depend on sysio.roa being deployed -- unlike the native `set code`/`set
   // abi`. They reuse the `set code`/`set abi` callbacks (file reading, duplicate check, send) via
   // sys_variant, and default to sysio@active because sysio.roa::setsyscode/setsysabi require sysio's
   // authorization. (set_code_callback/set_abi_callback and the shared option vars are declared in
   // the `set` block above and remain in scope here.)
   auto setcode_cmd = system->add_subcommand("setcode", localized("Deploy or update code on a system-contract account via sysio.roa (gifts RAM from sysio)"));
   setcode_cmd->add_option("account", account, localized("The account to set system code for"))->required();
   setcode_cmd->add_option("code-file", wasmPath, localized("The path containing the contract WASM"));
   setcode_cmd->add_flag( "-c,--clear", contract_clear, localized("Remove code on an account"));
   setcode_cmd->add_flag( "--suppress-duplicate-check", suppress_duplicate_check, localized("Don't check for duplicate"));

   auto setabi_cmd = system->add_subcommand("setabi", localized("Set or update the abi on a system-contract account via sysio.roa (gifts RAM from sysio)"));
   setabi_cmd->add_option("account", account, localized("The account to set the system ABI for"))->required();
   setabi_cmd->add_option("abi-file", abiPath, localized("The path containing the contract ABI"));
   setabi_cmd->add_flag( "-c,--clear", contract_clear, localized("Remove abi on an account"));
   setabi_cmd->add_flag( "--suppress-duplicate-check", suppress_duplicate_check, localized("Don't check for duplicate"));

   add_standard_transaction_options_plus_signing(setcode_cmd, "sysio@active");
   add_standard_transaction_options_plus_signing(setabi_cmd, "sysio@active");
   setcode_cmd->callback([&]() { sys_variant = true; set_code_callback(); });
   setabi_cmd->callback([&]() { sys_variant = true; set_abi_callback(); });

   auto handle_error = [&](const auto& e)
   {
      // attempt to extract the error code if one is present
      if (!print_recognized_errors(e, verbose)) {
         // Error is not recognized
         if (!print_help_text(e) || verbose) {
            elog("Failed with error: {}", verbose ? e.to_detail_string() : e.to_string());
         }
      }
      return 1;
   };

   try {
       app.parse(argc, argv);
   } catch (const CLI::ParseError &e) {
       return app.exit(e);
   } catch (const explained_exception& e) {
      return 1;
   } catch (connection_exception& e) {
      if (verbose) {
         elog("connect error: {}", e.to_detail_string());
      }
      return 1;
   } catch ( const std::bad_alloc& ) {
      elog("bad alloc");
      return 1;
   } catch( const boost::interprocess::bad_alloc& ) {
      elog("bad alloc");
      return 1;
   } catch (const fc::exception& e) {
     // IF THE WALLET IS ALREADY UNLOCKED, IGNORE THE ERROR AS THE USER'S
     // DESIRED RESULT IS THE RESULT
     if (std::string(e.name()).contains("wallet_unlocked_exception"))
        return 0;

      return handle_error(e);
   } catch (const std::exception& e) {
      return handle_error(fc::std_exception_wrapper::from_current_exception(e));
   }

   return return_code;
}
