#include <boost/test/unit_test.hpp>
#include <boost/algorithm/string/predicate.hpp>
#include <sysio/testing/tester.hpp>
#include <sysio/chain/block_log.hpp>
#include <sysio/chain/wast_to_wasm.hpp>
#include <sysio/chain/sysio_contract.hpp>
#include <sysio/chain/kv_table_objects.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <sysio/testing/bls_utils.hpp>
#include <sysio/testing/kv_map_store.hpp>
#include <boost/iostreams/filtering_stream.hpp>
#include <boost/iostreams/copy.hpp>
#include <boost/iostreams/filter/gzip.hpp>

#include <fstream>
#include <array>
#include <cstdlib>
#include <ranges>
#include <set>
#include <filesystem>
#include <string_view>

#include <contracts.hpp>

namespace bio = boost::iostreams;

sysio::chain::asset core_from_string(const std::string& s) {
  return sysio::chain::asset::from_string(s + " " CORE_SYMBOL_NAME);
}

using bls_private_key = fc::crypto::bls::private_key;
using bls_public_key = fc::crypto::bls::public_key;

namespace sysio::testing {

namespace {
   constexpr auto             kv_engine_env_name = "SYSIO_TEST_KV_ENGINE";
   constexpr std::string_view kv_engine_map      = "map";
   constexpr auto             state_file_name    = "shared_memory.bin";

   /// RAM NODE_DADDY self-issues at bootstrap. An issuer pays for its policy rows, and a tier-1 owner's personal RAM
   /// covers 40 of them, fewer than many tests issue with the default account policy.
   constexpr std::string_view node_daddy_self_funded_ram = "0.1000 SYS";
   constexpr std::string_view zero_sys                   = "0.0000 SYS";

   /// The policy create_account has NODE_DADDY issue: NET and CPU weight each, and RAM weight, which covers the
   /// wasm tests' contracts.
   constexpr std::string_view account_policy_bandwidth_weight = "0.0010 SYS";
   constexpr std::string_view account_policy_ram_weight       = "10.0000 SYS";

   /// Sign `trx` with the active key of each of `signers`, once per distinct key.
   void sign_with_active_keys(signed_transaction& trx, const vector<account_name>& signers,
                              const chain_id_type& chain_id) {
      std::set<public_key_type> signed_keys;
      for (const account_name& signer : signers) {
         const private_key_type key = base_tester::get_private_key(signer, "active");
         if (signed_keys.insert(key.get_public_key()).second)
            trx.sign(key, chain_id);
      }
   }

} // namespace

   kv_engine default_kv_engine() {
      const char* engine = std::getenv(kv_engine_env_name);
      return engine && engine == kv_engine_map ? kv_engine::map : kv_engine::chainbase;
   }

   fc::logger test_logger = fc::logger::default_logger();

   // required by boost::unit_test::data
   std::ostream& operator<<(std::ostream& os, setup_policy p) {
      switch(p) {
         case setup_policy::none:
            os << "none";
            break;
         case setup_policy::preactivate_feature_only:
            os << "preactivate_feature_only";
            break;
         case setup_policy::preactivate_feature_and_new_bios:
            os << "preactivate_feature_and_new_bios";
            break;
         case setup_policy::full_except_do_not_set_finalizers:
            os << "full_except_do_not_set_finalizers";
            break;
         case setup_policy::full:
            os << "full";
            break;
         default:
            FC_ASSERT(false, "Unknown setup_policy");
      }
      return os;
   }

   std::string read_wast( const char* fn ) {
      std::ifstream wast_file(fn);
      FC_ASSERT( wast_file.is_open(), "wast file cannot be found" );
      wast_file.seekg(0, std::ios::end);
      std::vector<char> wast;
      int len = wast_file.tellg();
      FC_ASSERT( len >= 0, "wast file length is -1" );
      wast.resize(len+1);
      wast_file.seekg(0, std::ios::beg);
      wast_file.read(wast.data(), wast.size());
      wast[wast.size()-1] = '\0';
      wast_file.close();
      return {wast.data()};
   }

   std::vector<uint8_t> read_wasm( const char* fn ) {
      std::ifstream wasm_file(fn, std::ios::binary);
      FC_ASSERT( wasm_file.is_open(), "wasm file cannot be found" );
      wasm_file.seekg(0, std::ios::end);
      std::vector<uint8_t> wasm;
      int len = wasm_file.tellg();
      FC_ASSERT( len >= 0, "wasm file length is -1" );
      wasm.resize(len);
      wasm_file.seekg(0, std::ios::beg);
      wasm_file.read((char*)wasm.data(), wasm.size());
      wasm_file.close();
      return wasm;
   }

   std::vector<char> read_abi( const char* fn ) {
      std::ifstream abi_file(fn);
      FC_ASSERT( abi_file.is_open(), "abi file cannot be found" );
      abi_file.seekg(0, std::ios::end);
      std::vector<char> abi;
      int len = abi_file.tellg();
      FC_ASSERT( len >= 0, "abi file length is -1" );
      abi.resize(len+1);
      abi_file.seekg(0, std::ios::beg);
      abi_file.read(abi.data(), abi.size());
      abi[abi.size()-1] = '\0';
      abi_file.close();
      return abi;
   }

   namespace {
      std::string read_gzipped_snapshot( const char* fn ) {
         std::ifstream file(fn, std::ios_base::in | std::ios_base::binary);
         bio::filtering_streambuf<bio::input> in;

         in.push(bio::gzip_decompressor());
         in.push(file);

         std::stringstream decompressed;
         bio::copy(in, decompressed);
         return decompressed.str();
      }
   }

   std::string read_binary_snapshot( const char* fn ) {
      return read_gzipped_snapshot(fn);
   }

   fc::variant read_json_snapshot( const char* fn ) {
      return fc::json::from_string( read_gzipped_snapshot(fn) );
   }

   const fc::microseconds base_tester::abi_serializer_max_time = fc::seconds(10);

   bool expect_assert_message(const fc::exception& ex, string expected) {
      BOOST_TEST_MESSAGE("LOG : " << "expected: " << expected << ", actual: " << ex.get_log().at(0).get_message());
      return (ex.get_log().at(0).get_message().find(expected) != std::string::npos);
   }

   fc::variant_object filter_fields(const fc::variant_object& filter, const fc::variant_object& value) {
      fc::mutable_variant_object res;
      for( auto& entry : filter ) {
         auto it = value.find(entry.key());
         res( it->key(), it->value() );
      }
      return res;
   }

   protocol_feature_set make_protocol_feature_set(const subjective_restriction_map& custom_subjective_restrictions) {
      protocol_feature_set pfs;

      map< builtin_protocol_feature_t, std::optional<digest_type> > visited_builtins;

      std::function<digest_type(builtin_protocol_feature_t)> add_builtins =
      [&pfs, &visited_builtins, &add_builtins, &custom_subjective_restrictions]
      ( builtin_protocol_feature_t codename ) -> digest_type {
         auto res = visited_builtins.emplace( codename, std::optional<digest_type>() );
         if( !res.second ) {
            SYS_ASSERT( res.first->second, protocol_feature_exception,
                        "invariant failure: cycle found in builtin protocol feature dependencies"
            );
            return *res.first->second;
         }

         auto f = protocol_feature_set::make_default_builtin_protocol_feature( codename,
         [&add_builtins]( builtin_protocol_feature_t d ) {
            return add_builtins( d );
         } );

         const auto itr = custom_subjective_restrictions.find(codename);
         if( itr != custom_subjective_restrictions.end() ) {
            f.subjective_restrictions = itr->second;
         }

         const auto& pf = pfs.add_feature( f );
         res.first->second = pf.feature_digest;

         return pf.feature_digest;
      };

      for( const auto& p : builtin_protocol_feature_codenames ) {
         add_builtins( p.first );
      }

      return pfs;
   }

   bool base_tester::is_same_chain( base_tester& other ) const {
     return control->head().id() == other.control->head().id();
   }

   void base_tester::init(const setup_policy policy, db_read_mode read_mode, std::optional<uint32_t> genesis_max_inline_action_size) {
      auto def_conf = default_config(tempdir, genesis_max_inline_action_size);
      def_conf.first.read_mode = read_mode;
      cfg = def_conf.first;

      open(def_conf.second, call_startup_t::yes);
      execute_setup_policy(policy);
   }

   void base_tester::init(controller::config config, const snapshot_reader_ptr& snapshot) {
      cfg = std::move(config);
      open(snapshot);
   }

   void base_tester::init(controller::config config, const genesis_state& genesis, call_startup_t call_startup) {
      cfg = std::move(config);
      open(genesis, call_startup);
   }

   void base_tester::init(controller::config config) {
      cfg = std::move(config);
      open(default_genesis().compute_chain_id());
   }

   void base_tester::init(controller::config config, protocol_feature_set&& pfs, const snapshot_reader_ptr& snapshot) {
      cfg = std::move(config);
      open(std::move(pfs), snapshot);
   }

   void base_tester::init(controller::config config, protocol_feature_set&& pfs, const genesis_state& genesis) {
      cfg = std::move(config);
      open(std::move(pfs), genesis, call_startup_t::yes);
   }

   void base_tester::init(controller::config config, protocol_feature_set&& pfs) {
      cfg = std::move(config);
      open(std::move(pfs), default_genesis().compute_chain_id());
   }

   void base_tester::execute_setup_policy(const setup_policy policy) {
      switch (policy) {
         case setup_policy::preactivate_feature_only: {
            // preactivate is available at genesis
            produce_block();
            break;
         }
         case setup_policy::preactivate_feature_and_new_bios: {
            produce_block();
            set_bios_contract();
            produce_block();
            init_roa();
            break;
         }
         case setup_policy::full:
         case setup_policy::full_except_do_not_set_finalizers: {
            produce_block();
            set_bios_contract();
            preactivate_all_builtin_protocol_features();
            produce_block();
            if( policy == setup_policy::full ) {
               init_roa();
               // BLS voting is slow. Use only 1 finalizer for default testser.
               finalizer_keys fin_keys(*this, 1u /* num_keys */, 1u /* finset_size */);
               fin_keys.activate_savanna(0u /* first_key_idx */);
            }

            break;
         }
         case setup_policy::none:
         default:
            break;
      };
   }

   void base_tester::close() {
      control.reset();
      chain_transactions.clear();
      blocks_signaled.clear();
   }

   bool base_tester::is_open() const { return !!control; }

   void base_tester::open( const snapshot_reader_ptr& snapshot ) {
      open( make_protocol_feature_set(), snapshot );
   }

   void base_tester::open( const genesis_state& genesis, call_startup_t call_startup ) {
      open( make_protocol_feature_set(), genesis, call_startup );
   }

   void base_tester::open( std::optional<chain_id_type> expected_chain_id ) {
      open( make_protocol_feature_set(), expected_chain_id );
   }

   bool base_tester::_check_signal(const block_id_type& id, block_signal sig) {
      auto update_sig = fc::make_scoped_exit([&]() { blocks_signaled[id] = sig; });

      auto itr = blocks_signaled.find(id);
      bool present = itr != blocks_signaled.end();

      switch(sig) {
      case block_signal::block_start:
         return true;  // only block number is signaled,

      case block_signal::accepted_block_header:
         // should get accepted_block_header signal before accepted_block signal; more than once only when an
         // interrupted application of the block is retried
         return !present || itr->second == block_signal::accepted_block_header;

      case block_signal::accepted_block:
         // should get accepted_block signal after accepted_block_header signal
         // or after accepted_block (on fork switch, accepted block signaled when block re-applied)
         // or first thing on restart if applying out of the forkdb
         return !present || (present && (itr->second == block_signal::accepted_block_header ||
                                         itr->second == block_signal::accepted_block));

      case block_signal::irreversible_block:
         // can be signaled on restart as the first thing since other signals happened before shutdown
         return !present ||
                (present && itr->second == block_signal::accepted_block);
      }

      return false;
   }

   void base_tester::open( protocol_feature_set&& pfs, std::optional<chain_id_type> expected_chain_id, const std::function<void()>& lambda ) {
      if( !expected_chain_id ) {
         expected_chain_id = controller::extract_chain_id_from_db( cfg.state_dir );
         if( !expected_chain_id ) {
            std::filesystem::path retained_dir;
            auto partitioned_config = std::get_if<partitioned_blocklog_config>(&cfg.blog);
            if (partitioned_config) {
               retained_dir = partitioned_config->retained_dir;
               if (retained_dir.is_relative())
                  retained_dir = cfg.blocks_dir/retained_dir;
            }
            expected_chain_id = block_log::extract_chain_id( cfg.blocks_dir, retained_dir );
         }
      }

      const bool state_exists = std::filesystem::exists(cfg.state_dir / state_file_name);
      control.reset( new controller(cfg, std::move(pfs), *expected_chain_id) );
      if (_kv_engine == kv_engine::map) {
         // Heap state outlives close() the way chainbase's file does, and only as long as that file.
         if (!kv_map_store || !state_exists) kv_map_store = make_map_kv_store();
         control->testing_set_kv_store(kv_map_store);
      }
      if (root_matches) {
         control->initialize_root_extensions(std::move(*root_matches));
      }
      control->add_indices();
      control->testing_allow_voting(true);
      if (lambda) lambda();
      [[maybe_unused]] auto block_start_connection = control->block_start().connect([](block_num_type num) {
         // only block number is signaled, in forking tests will get the same block number more than once.
      });
      [[maybe_unused]] auto accepted_block_header_connection = control->accepted_block_header().connect([&](const block_signal_params& t) {
            [[maybe_unused]] const auto& [block, id] = t;
            assert(block);
            assert(_check_signal(id, block_signal::accepted_block_header));
         });
      chain_transactions.clear();
      [[maybe_unused]] auto accepted_block_connection = control->accepted_block().connect([this](const block_signal_params& t) {
            const auto& [block, id] = t;
            assert(block);
            assert(block->block_num() > lib_number);
            assert(_check_signal(id, block_signal::accepted_block));

            for (auto receipt : block->transactions) {
               chain_transactions.insert_or_assign(receipt.trx.id(), std::move(receipt));
            }
         });

      control->set_async_voting(async_t::no);      // vote synchronously so we don't have to wait for votes
      control->set_async_aggregation(async_t::no); // aggregate votes synchronously for `_check_for_vote_if_needed`

      lib_id = control->fork_db_has_root() ? control->fork_db_root().id() : block_id_type{};
      lib_number = block_header::num_from_id(lib_id);
      lib_block = control->fetch_block_by_id(lib_id);
      [[maybe_unused]] auto lib_connection = control->irreversible_block().connect([&](const block_signal_params& t) {
         const auto& [ block, id ] = t;
         assert(block);
         assert(_check_signal(id, block_signal::irreversible_block));
         lib_block = block;
         lib_id    = id;
         assert(lib_block->block_num() > lib_number); // let's make sure that lib always increases
         lib_number = lib_block->block_num();
     });

      if (_open_callback)
         _open_callback();
   }

   void base_tester::open( protocol_feature_set&& pfs, const snapshot_reader_ptr& snapshot ) {
      const auto& snapshot_chain_id = controller::extract_chain_id( *snapshot );
      snapshot->return_to_header();
      open(std::move(pfs), snapshot_chain_id, [&snapshot,&control=this->control]() {
         control->startup( [](){}, []() { return false; }, snapshot );
      });
      apply_blocks();
   }

   void base_tester::open( protocol_feature_set&& pfs, const genesis_state& genesis, call_startup_t call_startup ) {
      if (call_startup == call_startup_t::yes) {
         open(std::move(pfs), genesis.compute_chain_id(), [&genesis,&control=this->control]() {
            control->startup( [](){}, []() { return false; }, genesis );
         });
         apply_blocks();
      } else {
         open(std::move(pfs), genesis.compute_chain_id(), nullptr);
      }
   }

   void base_tester::open( protocol_feature_set&& pfs, std::optional<chain_id_type> expected_chain_id ) {
      open(std::move(pfs), expected_chain_id, [&control=this->control]() {
         control->startup( [](){}, []() { return false; } );
      });
      apply_blocks();
   }

   void base_tester::push_block(const signed_block_ptr& b) {
      auto block_id = b->calculate_id();
      auto [best_fork, obh] = control->accept_block(block_id, b);
      unapplied_transactions.add_aborted( control->abort_block() );
      SYS_ASSERT(obh, unlinkable_block_exception, "block did not link {}:{}", b->block_num(), b->calculate_id());
      const block_handle& bh = *obh;
      control->apply_blocks( [this]( const transaction_metadata_ptr& trx ) {
         unapplied_transactions.add_forked( trx );
      }, [this]( const transaction_id_type& id ) {
         return unapplied_transactions.get_trx( id );
      } );

      auto itr = last_produced_block.find(b->producer);
      if (itr == last_produced_block.end() || b->block_num() > block_header::num_from_id(itr->second)) {
         last_produced_block[b->producer] = block_id;
      }
      _check_for_vote_if_needed(*control, bh);
   }

   void base_tester::apply_blocks() {
      while (control->apply_blocks( {}, {} ).status == controller::apply_blocks_result_t::status_t::incomplete)
         ;
   }

   signed_block_ptr base_tester::_produce_block( fc::microseconds skip_time, bool skip_pending_trxs ) {
      auto res = _produce_block( skip_time, skip_pending_trxs, false );
      return res.block;
   }

   produce_block_result_t base_tester::_produce_block( fc::microseconds skip_time, bool skip_pending_trxs, bool no_throw ) {
      produce_block_result_t res;

      auto head_time = control->head().block_time();
      auto next_time = head_time + skip_time;
      static transaction_trace_ptr onblock_trace;

      if( !control->is_building_block() || control->pending_block_time() != next_time ) {
         res.onblock_trace = _start_block( next_time );
      } else {
         res.onblock_trace = std::move(onblock_trace); // saved from _start_block call in last _produce_block
      }

      if( !skip_pending_trxs ) {
         for( auto itr = unapplied_transactions.begin(); itr != unapplied_transactions.end();  ) {
            const auto& trx = itr->trx_meta->packed_trx()->get_transaction();
            cpu_usage_t billed_cpu_us(trx.total_actions(), DEFAULT_BILLED_CPU_TIME_US);
            auto trace = control->test_push_transaction( itr->trx_meta, fc::time_point::maximum(), fc::microseconds::maximum(), billed_cpu_us, true );
            if(!no_throw && trace->except) {
               assert(trace->except_ptr);
               std::rethrow_exception(trace->except_ptr);
            }
            itr = unapplied_transactions.erase( itr );
            res.unapplied_transaction_traces.emplace_back( std::move(trace) );
         }
      }

      res.block = _finish_block();

      onblock_trace = _start_block( next_time + fc::microseconds(config::block_interval_us));

      if (_produce_block_callback)
         _produce_block_callback(res.block);

      return res;
   }

   transaction_trace_ptr base_tester::_start_block(fc::time_point block_time) {
      auto producer = control->head_active_producers().get_scheduled_producer(block_time);

      unapplied_transactions.add_aborted( control->abort_block() );

      vector<digest_type> feature_to_be_activated;
      // First add protocol features to be activated WITHOUT preactivation
      feature_to_be_activated.insert(
         feature_to_be_activated.end(),
         protocol_features_to_be_activated_wo_preactivation.begin(),
         protocol_features_to_be_activated_wo_preactivation.end()
      );
      // Then add protocol features to be activated WITH preactivation
      const auto preactivated_protocol_features = control->get_preactivated_protocol_features();
      feature_to_be_activated.insert(
         feature_to_be_activated.end(),
         preactivated_protocol_features.begin(),
         preactivated_protocol_features.end()
      );

      auto onblock_trace = control->start_block( block_time,
                                                 feature_to_be_activated,
                                                 controller::block_status::incomplete );

      // Clear the list, if start block finishes successfuly, the protocol features should be assumed to be activated
      protocol_features_to_be_activated_wo_preactivation.clear();
      return onblock_trace;
   }

   signed_block_ptr base_tester::_finish_block() {
      FC_ASSERT( control->is_building_block(), "must first start a block before it can be finished" );

      auto auth = control->pending_block_signing_authority();
      auto producer_name = control->pending_block_producer();
      vector<private_key_type> signing_keys;

      auto default_active_key = get_public_key( producer_name, "active");
      producer_authority::for_each_key(auth, [&](const public_key_type& key){
         const auto& iter = block_signing_private_keys.find(key);
         if(iter != block_signing_private_keys.end()) {
            signing_keys.push_back(iter->second);
         } else if (key == default_active_key) {
            signing_keys.emplace_back( get_private_key( producer_name, "active") );
         }
      });

      control->assemble_and_complete_block( [&]( digest_type d ) {
         std::vector<signature_type> result;
         result.reserve(signing_keys.size());
         for (const auto& k: signing_keys)
             result.emplace_back(k.sign(d));

         return result;
      } );

      control->commit_block();

      last_produced_block[control->head().producer()] = control->head().id();

      block_handle head = control->head();

      last_produced_block[producer_name] = head.id();
      _check_for_vote_if_needed(*control, head);
      return head.block();
   }

   void base_tester::_check_for_vote_if_needed(controller& c, const block_handle& bh) {
      if (_expect_votes) {
         // `_expect_votes` should be true *only* when we expect an active finalizer to
         // vote on every block.
         // This is not the case for tests with forks, so for these tests we should set
         // `_expect_votes` to false by calling `base_tester::do_check_for_votes(false)`
         // ----------------------------------------------------------------------------
         FC_ASSERT(!c.get_testing_allow_voting_flag() || !c.is_block_missing_finalizer_votes(bh), "Missing expected vote");
      }
   }

   signed_block_ptr base_tester::produce_blocks( uint32_t n, bool empty ) {
      signed_block_ptr res;
      bool allow_voting_originally = control->get_testing_allow_voting_flag();

      for (uint32_t i = 0; i < n; ++i) {
         // For performance, only vote on the last four to move finality.
         // Modify testing_allow_voting only if it was set to true originally;
         // otherwise the testing_allow_voting would be set to true when the following condition is met even though the user of
         // `produce_blocks` wants it to be true.
         if (allow_voting_originally && n > 6) {
            // Some tests like the ones for proposer policy transition rely on LIB advance
            // at least every round (12 blocks). Vote first 2 out of every 12 blocks.
            control->testing_allow_voting((i%12) < 2  || i >= n - 4); // This is 4 instead of 3 because the extra block has to be produced to log_irreversible
         }
         res = empty ? produce_empty_block() : produce_block();
      }
      return res;
   }

   void base_tester::produce_blocks_until_end_of_round() {
      uint64_t blocks_per_round;
      while(true) {
         blocks_per_round = control->active_producers().producers.size() * config::producer_repetitions;
         produce_block();
         if (control->head().block_num() % blocks_per_round == (blocks_per_round - 1)) break;
      }
   }

   void base_tester::produce_blocks_for_n_rounds(const uint32_t num_of_rounds) {
      for(uint32_t i = 0; i < num_of_rounds; i++) {
         produce_blocks_until_end_of_round();
      }
   }

   void base_tester::produce_min_num_of_blocks_to_spend_time_wo_inactive_prod(const fc::microseconds target_elapsed_time) {
      fc::microseconds elapsed_time;
      while (elapsed_time < target_elapsed_time) {
         for(uint32_t i = 0; i < control->active_producers().producers.size(); i++) {
            const auto time_to_skip = fc::milliseconds(config::producer_repetitions * config::block_interval_ms);
            produce_block(time_to_skip);
            elapsed_time += time_to_skip;
         }
         // if it is more than 24 hours, producer will be marked as inactive
         const auto time_to_skip = fc::seconds(23 * 60 * 60);
         produce_block(time_to_skip);
         elapsed_time += time_to_skip;
      }

   }


  void base_tester::set_transaction_headers( transaction& trx, uint32_t expiration ) const {
     trx.expiration = fc::time_point_sec{control->head().block_time() + fc::seconds(expiration)};
     trx.set_reference_block( control->head().id() );

     trx.max_net_usage_words = 0; // No limit
     trx.max_cpu_usage_ms = 0; // No limit
  }


   transaction_trace_ptr base_tester::create_account( account_name a, account_name creator,
                                                      bool multisig, bool include_code, bool include_roa_policy, bool include_ram_gift) {
      signed_transaction trx;
      set_transaction_headers(trx);

      authority owner_auth;
      if( multisig ) {
         // multisig between account's owner key and creators active permission
         owner_auth = authority(2, {key_weight{get_public_key( a, "owner" ), 1}}, {permission_level_weight{{creator, sysio::chain::config::active_name}, 1}});
      } else {
         owner_auth =  authority( get_public_key( a, "owner" ) );
      }

      authority active_auth( get_public_key( a, "active" ) );

      auto sort_permissions = []( authority& auth ) {
         std::sort( auth.accounts.begin(), auth.accounts.end(),
                    []( const permission_level_weight& lhs, const permission_level_weight& rhs ) {
                        return lhs.permission < rhs.permission;
                    }
                  );
      };

      if( include_code ) {
         FC_ASSERT( owner_auth.threshold <= std::numeric_limits<weight_type>::max(), "threshold is too high" );
         FC_ASSERT( active_auth.threshold <= std::numeric_limits<weight_type>::max(), "threshold is too high" );
         owner_auth.accounts.push_back( permission_level_weight{ {a, config::sysio_code_name},
                                                                 static_cast<weight_type>(owner_auth.threshold) } );
         sort_permissions(owner_auth);
         active_auth.accounts.push_back( permission_level_weight{ {a, config::sysio_code_name},
                                                                  static_cast<weight_type>(active_auth.threshold) } );
         sort_permissions(active_auth);
      }

      trx.actions.emplace_back( vector<permission_level>{{creator,sysio::chain::config::active_name}},
                                newaccount{
                                   .creator  = creator,
                                   .name     = a,
                                   .owner    = owner_auth,
                                   .active   = active_auth,
                                });

      // The code on sysio: setalimits is on sysio.bios and sysio.system; setacctram marks sysio.system, whose
      // newaccount gives a new account newaccount_ram and zero NET and CPU. Under sysio.bios it starts unlimited.
      const bool under_roa = has_roa && !sysio::chain::config::is_system_account(a);
      bool sysio_sets_limits = false;
      bool newaccount_sets_limits = false;
      if (under_roa) {
         const auto* acnt = control->find_account_metadata(sysio::chain::config::system_account_name);
         FC_ASSERT(acnt != nullptr, "system account metadata not found");
         const abi_def abi = acnt->get_abi();
         const auto has_action = [&](action_name name) {
            return std::ranges::any_of(abi.actions, [&](const auto& action) { return action.name == name; });
         };
         sysio_sets_limits = has_action("setalimits"_n);
         newaccount_sets_limits = has_action("setacctram"_n);
      }
      // Without setalimits on sysio the new account keeps unlimited limits, so it gets no policy: sysio.roa refuses
      // a policy for an unlimited owner.
      include_roa_policy &= under_roa && sysio_sets_limits;
      include_ram_gift &= under_roa && sysio_sets_limits;

      bool sets_limits = false;
      const auto set_limits = [&](int64_t ram_bytes, int64_t bandwidth_weight) {
         sets_limits = true;
         trx.actions.emplace_back(get_action(sysio::chain::config::system_account_name, "setalimits"_n,
                                             vector<permission_level>{{sysio::chain::config::system_account_name, sysio::chain::config::active_name}},
                                             fc::mutable_variant_object()
                                             ("account", a)
                                             ("ram_bytes", ram_bytes)
                                             ("net_weight", bandwidth_weight)
                                             ("cpu_weight", bandwidth_weight)));
      };
      // The limits are set in the policy's transaction, so a failed grant leaves no account behind.
      if (include_ram_gift) {
         // provide ram for the account, similar to what the sysio.system contract does; NET and CPU stay unlimited
         // unless a policy follows
         set_limits(static_cast<int64_t>(newaccount_ram), include_roa_policy ? 0 : -1);
      } else if (include_roa_policy && !newaccount_sets_limits) {
         // unlimited under sysio.bios: the policy supplies all of its limits
         set_limits(0, 0);
      }

      if( include_roa_policy ) {
         trx.actions.emplace_back(get_action(config::roa_account_name, "addpolicy"_n,
                                             vector<permission_level>{
                                                {NODE_DADDY, sysio::chain::config::active_name},
                                             },
                                             mutable_variant_object()
                                             ("owner", a)
                                             ("issuer", NODE_DADDY)
                                             ("net_weight", std::string(account_policy_bandwidth_weight))
                                             ("cpu_weight", std::string(account_policy_bandwidth_weight))
                                             ("ram_weight", std::string(account_policy_ram_weight))
                                             ("network_gen", 0)
                                             ("time_block", 0)
         ));
      }

      set_transaction_headers(trx);
      // the creator, sysio for setalimits, and NODE_DADDY for the policy
      vector<account_name> signers{creator};
      if (sets_limits)
         signers.push_back(sysio::chain::config::system_account_name);
      if (include_roa_policy)
         signers.push_back(NODE_DADDY);
      sign_with_active_keys(trx, signers, control->get_chain_id());
      return push_transaction( trx );
   }

   transaction_trace_ptr base_tester::register_node_owner(account_name owner, uint32_t tier) {
      signed_transaction trx;
      set_transaction_headers(trx);

      wlog("Registering node owner: {} with tier: {}", owner, tier);

      trx.actions.emplace_back(get_action(config::roa_account_name, "forcereg"_n,
                                          vector<permission_level>{{config::roa_account_name, sysio::chain::config::active_name}},
                                          mutable_variant_object()
                                          ("owner", owner)
                                          ("tier", tier)
      ));
      set_transaction_headers(trx);
      trx.sign(get_private_key(config::roa_account_name, "active"), control->get_chain_id());
      return push_transaction(trx);
   }

   std::optional<action> base_tester::finite_limits_action(account_name account) const {
      if (control->db().find<account_object, by_name>(account) == nullptr)
         return std::nullopt; // left for the contract to reject

      int64_t ram = 0, net = 0, cpu = 0;
      control->get_resource_limits_manager().get_account_limits(account, ram, net, cpu);
      const bool sysio_account = sysio::chain::config::is_system_account(account);
      if (ram >= 0 && (sysio_account || (net >= 0 && cpu >= 0)))
         return std::nullopt;

      constexpr int64_t finite_floor = 0;
      return get_action(sysio::chain::config::system_account_name, "setalimits"_n,
                        vector<permission_level>{{sysio::chain::config::system_account_name,
                                                  sysio::chain::config::active_name}},
                        fc::mutable_variant_object()
                        ("account", account)
                        ("ram_bytes", std::max(ram, finite_floor))
                        ("net_weight", sysio_account ? net : std::max(net, finite_floor))
                        ("cpu_weight", sysio_account ? cpu : std::max(cpu, finite_floor)));
   }

   transaction_trace_ptr base_tester::add_roa_policy(account_name issuer, account_name owner, string net_weight,
                                                     string cpu_weight, string ram_weight, uint32_t time_block,
                                                     int64_t network_gen) {
      signed_transaction trx;
      set_transaction_headers(trx);

      // The limits change in the same transaction as the grant: an unlimited RAM limit set to 0 on its own would fail
      // the end-of-transaction RAM check.
      std::optional<action> finite_limits = finite_limits_action(owner);
      const bool sets_limits = finite_limits.has_value();
      if (sets_limits)
         trx.actions.emplace_back(std::move(*finite_limits));

      trx.actions.emplace_back(get_action(config::roa_account_name, "addpolicy"_n,
                                          vector<permission_level>{{issuer, sysio::chain::config::active_name}},
                                          fc::mutable_variant_object
                                          ("owner", owner)
                                          ("issuer", issuer)
                                          ("net_weight", net_weight)
                                          ("cpu_weight", cpu_weight)
                                          ("ram_weight", ram_weight)
                                          ("time_block", time_block)
                                          ("network_gen", network_gen)
      ));

      set_transaction_headers(trx);
      vector<account_name> signers{issuer};
      if (sets_limits)
         signers.push_back(sysio::chain::config::system_account_name);
      sign_with_active_keys(trx, signers, control->get_chain_id());
      return push_transaction(trx);
   }

   transaction_trace_ptr base_tester::expand_roa_policy(account_name issuer, account_name owner, string net_weight,
                                                     string cpu_weight, string ram_weight, int64_t network_gen) {
      signed_transaction trx;
      set_transaction_headers(trx);

      trx.actions.emplace_back(get_action("sysio.roa"_n, "expandpolicy"_n,
                                          vector<permission_level>{{issuer, sysio::chain::config::active_name}},
                                          fc::mutable_variant_object
                                          ("owner", owner)
                                          ("issuer", issuer)
                                          ("net_weight", net_weight)
                                          ("cpu_weight", cpu_weight)
                                          ("ram_weight", ram_weight)
                                          ("network_gen", network_gen)
      ));

      set_transaction_headers(trx);
      trx.sign(get_private_key(issuer, "active"), control->get_chain_id());
      return push_transaction(trx);
   }

   transaction_trace_ptr base_tester::reduce_roa_policy(account_name issuer, account_name owner, string net_weight,
                                                     string cpu_weight, string ram_weight, int64_t network_gen) {
      signed_transaction trx;
      set_transaction_headers(trx);

      trx.actions.emplace_back(get_action("sysio.roa"_n, "reducepolicy"_n,
                                          vector<permission_level>{{issuer, sysio::chain::config::active_name}},
                                          fc::mutable_variant_object
                                          ("owner", owner)
                                          ("issuer", issuer)
                                          ("net_weight", net_weight)
                                          ("cpu_weight", cpu_weight)
                                          ("ram_weight", ram_weight)
                                          ("network_gen", network_gen)
      ));

      set_transaction_headers(trx);
      trx.sign(get_private_key(issuer, "active"), control->get_chain_id());
      return push_transaction(trx);
   }

   transaction_trace_ptr base_tester::push_transaction( packed_transaction& trx,
                                                        fc::time_point deadline,
                                                        uint32_t billed_cpu_time_us
                                                      )
   { try {
      if( !control->is_building_block() )
         _start_block(control->head().block_time() + fc::microseconds(config::block_interval_us));

      auto ptrx = std::make_shared<packed_transaction>(trx);
      auto time_limit = deadline == fc::time_point::maximum() ?
            fc::microseconds::maximum() :
            fc::microseconds( deadline - fc::time_point::now() );
      auto fut = transaction_metadata::start_recover_keys( ptrx, control->get_thread_pool(), control->get_chain_id(), time_limit, transaction_metadata::trx_type::input );
      const bool explicit_billed_cpu_time = billed_cpu_time_us > 0;
      cpu_usage_t billed_cpu_us;
      if (explicit_billed_cpu_time)
         billed_cpu_us.insert(billed_cpu_us.end(), trx.get_transaction().total_actions(), billed_cpu_time_us/trx.get_transaction().total_actions());
      auto r = control->test_push_transaction( fut.get(), deadline, fc::microseconds::maximum(), billed_cpu_us, explicit_billed_cpu_time );
      if( r->except_ptr ) std::rethrow_exception( r->except_ptr );
      return r;
   } FC_RETHROW_EXCEPTIONS( warn, "transaction_header: {}", fc::json::to_log_string(transaction_header(trx.get_transaction())) ) }

   transaction_trace_ptr base_tester::push_transaction( signed_transaction& trx,
                                                        fc::time_point deadline,
                                                        uint32_t billed_cpu_time_us,
                                                        bool no_throw,
                                                        transaction_metadata::trx_type trx_type
                                                      )
   { try {
      if( !control->is_building_block() )
         _start_block(control->head().block_time() + fc::microseconds(config::block_interval_us));
      auto c = packed_transaction::compression_type::none;

      if( fc::raw::pack_size(trx) > 1000 ) { // needed for cfa test
         c = packed_transaction::compression_type::zlib;
      }

      auto time_limit = deadline == fc::time_point::maximum() ?
            fc::microseconds::maximum() :
            fc::microseconds( deadline - fc::time_point::now() );
      auto ptrx = std::make_shared<packed_transaction>( trx, c );
      if (c == packed_transaction::compression_type::zlib)
         ptrx->decompress();
      auto fut = transaction_metadata::start_recover_keys( ptrx, control->get_thread_pool(), control->get_chain_id(), time_limit, trx_type );
      bool explicit_billed_cpu_time = billed_cpu_time_us > 0 && trx_type != transaction_metadata::trx_type::read_only;
      if (trx_type == transaction_metadata::trx_type::implicit)
         explicit_billed_cpu_time = true;
      cpu_usage_t billed_cpu_us;
      if (explicit_billed_cpu_time)
         billed_cpu_us.insert(billed_cpu_us.end(), trx.total_actions(), billed_cpu_time_us/trx.total_actions());
      auto r = control->test_push_transaction( fut.get(), deadline, fc::microseconds::maximum(), billed_cpu_us, explicit_billed_cpu_time );
      if (no_throw) return r;
      if( r->except_ptr ) std::rethrow_exception( r->except_ptr );
      return r;
   } FC_RETHROW_EXCEPTIONS( warn, "transaction_header: {}, billed_cpu_time_us: {}",
                            fc::json::to_log_string(transaction_header(trx)), billed_cpu_time_us )
   }

   typename base_tester::action_result base_tester::push_action(action&& act, uint64_t authorizer) {
      signed_transaction trx;
      if (authorizer) {
         act.authorization = vector<permission_level>{
               {account_name(authorizer), config::sysio_payer_name},
               {account_name(authorizer), sysio::chain::config::active_name}
      };
      }
      trx.actions.emplace_back(std::move(act));
      set_transaction_headers(trx);
      if (authorizer) {
         trx.sign(get_private_key(account_name(authorizer), "active"), control->get_chain_id());
      }
      try {
         push_transaction(trx);
      } catch (const fc::exception& ex) {
         elog("{}", ex.to_detail_string());
         return error(ex.top_message()); // top_message() is assumed by many tests; otherwise they fail
         //return error(ex.to_detail_string());
      }
      produce_block();
      BOOST_REQUIRE_EQUAL(true, chain_has_transaction(trx.id()));
      return success();
   }

   typename base_tester::action_result base_tester::push_contract_paid_action(action&& act, uint64_t authorizer) {
      signed_transaction trx;
      if (authorizer) {
         act.authorization = vector<permission_level>{
            {account_name(authorizer), sysio::chain::config::active_name}};
      }
      trx.actions.emplace_back(std::move(act));
      set_transaction_headers(trx);
      if (authorizer) {
         trx.sign(get_private_key(account_name(authorizer), "active"), control->get_chain_id());
      }
      try {
         push_transaction(trx);
      } catch (const fc::exception& ex) {
         elog("{}", ex.to_detail_string());
         return error(ex.top_message()); // top_message() is assumed by many tests; otherwise they fail
         //return error(ex.to_detail_string());
      }
      produce_block();
      BOOST_REQUIRE_EQUAL(true, chain_has_transaction(trx.id()));
      return success();
   }

   transaction_trace_ptr base_tester::push_action( const account_name& code,
                                                   const action_name& acttype,
                                                   const account_name& actor,
                                                   const variant_object& data,
                                                   uint32_t expiration
                                                 )

   {
      vector<permission_level> auths;
      auths.push_back( permission_level{actor, sysio::chain::config::active_name} );
      return push_action( code, acttype, auths, data, expiration );
   }

   transaction_trace_ptr base_tester::push_action( const account_name& code,
                                                   const action_name& acttype,
                                                   const vector<account_name>& actors,
                                                   const variant_object& data,
                                                   uint32_t expiration
                                                 )

   {
      vector<permission_level> auths;
      for (const auto& actor : actors) {
         auths.push_back( permission_level{actor, sysio::chain::config::active_name} );
      }
      return push_action( code, acttype, auths, data, expiration );
   }

   transaction_trace_ptr base_tester::push_action( const account_name& code,
                                                   const action_name& acttype,
                                                   const vector<permission_level>& auths,
                                                   const variant_object& data,
                                                   uint32_t expiration
                                                 )

   { try {
      signed_transaction trx;
      trx.actions.emplace_back( get_action( code, acttype, auths, data ) );
      set_transaction_headers( trx, expiration );
      for (const auto& auth : auths) {
         if (auth.permission == config::sysio_payer_name) {
            continue;
         }
         trx.sign( get_private_key( auth.actor, auth.permission.to_string() ), control->get_chain_id() );
      }

      return push_transaction( trx );
   } FC_CAPTURE_AND_RETHROW( "code {}, acttype {}, auths {}, data {}, expiration {}", code, acttype, auths, fc::json::to_log_string(data), expiration ) }

   action base_tester::get_action( account_name code, action_name acttype, vector<permission_level> auths,
                                   const variant_object& data )const { try {
      const auto* acnt = control->find_account_metadata(code);
      FC_ASSERT(acnt != nullptr, "account metadata not found");
      auto abi = acnt->get_abi();
      chain::abi_serializer abis(std::move(abi), fixture_abi_yield_function());

      string action_type_name = abis.get_action_type(acttype);
      FC_ASSERT( action_type_name != string(), "unknown action type {}", acttype );

      action act(std::move(auths), code, acttype,
                 abis.variant_to_binary(action_type_name, data,
                                        fixture_abi_yield_function()));
      return act;
   } FC_CAPTURE_AND_RETHROW("") }

   transaction_trace_ptr base_tester::push_reqauth( account_name from, const vector<permission_level>& auths, const vector<private_key_type>& keys ) {
      fc::variant pretty_trx = fc::mutable_variant_object()
         ("actions", fc::variants({
            fc::mutable_variant_object()
               ("account", name(sysio::chain::config::system_account_name))
               ("name", "reqauth")
               ("authorization", auths)
               ("data", fc::mutable_variant_object()
                  ("from", from)
               )
            })
        );

      signed_transaction trx;
      abi_serializer::from_variant(pretty_trx, trx, get_resolver(), fixture_abi_yield_function());
      set_transaction_headers(trx);
      for(auto iter = keys.begin(); iter != keys.end(); iter++)
         trx.sign( *iter, control->get_chain_id() );
      return push_transaction( trx );
   }


    transaction_trace_ptr base_tester::push_reqauth(account_name from, string role, bool multi_sig) {
        if (!multi_sig) {
            return push_reqauth(from, vector<permission_level>{{from, config::owner_name}},
                                        {get_private_key(from, role)});
        } else {
            return push_reqauth(from, vector<permission_level>{{from, config::owner_name}},
                                        {get_private_key(from, role), get_private_key( sysio::chain::config::system_account_name, "active" )} );
        }
    }


   transaction_trace_ptr base_tester::transfer( account_name from, account_name to, string amount, string memo, account_name currency ) {
      return transfer( from, to, asset::from_string(amount), memo, currency );
   }


   transaction_trace_ptr base_tester::transfer( account_name from, account_name to, asset amount, string memo, account_name currency ) {
      fc::variant pretty_trx = fc::mutable_variant_object()
         ("actions", fc::variants({
            fc::mutable_variant_object()
               ("account", currency)
               ("name", "transfer")
               ("authorization", fc::variants({
                  fc::mutable_variant_object()
                     ("actor", from)
                     ("permission", name(sysio::chain::config::active_name))
               }))
               ("data", fc::mutable_variant_object()
                  ("from", from)
                  ("to", to)
                  ("quantity", amount)
                  ("memo", memo)
               )
            })
         );

      signed_transaction trx;
      abi_serializer::from_variant(pretty_trx, trx, get_resolver(), fixture_abi_yield_function());
      set_transaction_headers(trx);

      trx.sign( get_private_key( from, name(sysio::chain::config::active_name).to_string() ), control->get_chain_id()  );
      return push_transaction( trx );
   }


   transaction_trace_ptr base_tester::issue( account_name to, string amount, account_name currency, string memo ) {
      fc::variant pretty_trx = fc::mutable_variant_object()
         ("actions", fc::variants({
            fc::mutable_variant_object()
               ("account", currency)
               ("name", "issue")
               ("authorization", fc::variants({
                  fc::mutable_variant_object()
                     ("actor", currency )
                     ("permission", name(sysio::chain::config::active_name))
               }))
               ("data", fc::mutable_variant_object()
                  ("to", to)
                  ("quantity", amount)
                  ("memo", memo)
               )
            })
         );

      signed_transaction trx;
      abi_serializer::from_variant(pretty_trx, trx, get_resolver(), fixture_abi_yield_function());
      set_transaction_headers(trx);

      trx.sign( get_private_key( currency, name(sysio::chain::config::active_name).to_string() ), control->get_chain_id()  );
      return push_transaction( trx );
   }


   void base_tester::link_authority( account_name account, account_name code, permission_name req, action_name type ) {
      signed_transaction trx;

      trx.actions.emplace_back( vector<permission_level>{{account, sysio::chain::config::active_name}},
                                linkauth(account, code, type, req));
      set_transaction_headers(trx);
      trx.sign( get_private_key( account, "active" ), control->get_chain_id()  );

      push_transaction( trx );
   }


   void base_tester::unlink_authority( account_name account, account_name code, action_name type ) {
      signed_transaction trx;

      trx.actions.emplace_back( vector<permission_level>{{account, sysio::chain::config::active_name}},
                                unlinkauth(account, code, type ));
      set_transaction_headers(trx);
      trx.sign( get_private_key( account, "active" ), control->get_chain_id()  );

      push_transaction( trx );
   }


   void base_tester::set_authority( account_name account,
                               permission_name perm,
                               authority auth,
                               permission_name parent,
                               const vector<permission_level>& auths,
                               const vector<private_key_type>& keys) { try {
      signed_transaction trx;

      trx.actions.emplace_back( auths,
                                updateauth{
                                   .account    = account,
                                   .permission = perm,
                                   .parent     = parent,
                                   .auth       = std::move(auth),
                                });

         set_transaction_headers(trx);
      for (const auto& key: keys) {
         trx.sign( key, control->get_chain_id()  );
      }

      push_transaction( trx );
   } FC_CAPTURE_AND_RETHROW( "account {} perm {} auth {} parent {}", account, perm, fc::json::to_log_string(auth), parent ) }


   void base_tester::set_authority( account_name account,
                                    permission_name perm,
                                    authority auth,
                                    permission_name parent) {
      set_authority(account, perm, auth, parent, { { account, config::owner_name } }, { get_private_key( account, "owner" ) });
   }



   void base_tester::delete_authority( account_name account,
                                    permission_name perm,
                                    const vector<permission_level>& auths,
                                    const vector<private_key_type>& keys ) { try {
         signed_transaction trx;
         trx.actions.emplace_back( auths,
                                   deleteauth(account, perm) );

         set_transaction_headers(trx);
         for (const auto& key: keys) {
            trx.sign( key, control->get_chain_id()  );
         }

         push_transaction( trx );
      } FC_CAPTURE_AND_RETHROW( "account {} perm {}", account, perm ) }


   void base_tester::delete_authority( account_name account,
                                       permission_name perm ) {
      delete_authority(account, perm, { permission_level{ account, config::owner_name } }, { get_private_key( account, "owner" ) });
   }

   void base_tester::set_contract( account_name account, const vector<uint8_t>& wasm, const std::string& abi_json ) {
      auto abi = fc::json::from_string(abi_json).template as<abi_def>();

      signed_transaction trx;
      trx.actions.emplace_back( vector<permission_level>{{account, sysio::chain::config::active_name}},
         setcode{
            .account    = account,
            .vmtype     = 0,
            .vmversion  = 0,
            .code       = bytes(wasm.begin(), wasm.end())
         });
      trx.actions.emplace_back( vector<permission_level>{{account,sysio::chain::config::active_name}},
         setabi{
            .account    = account,
            .abi        = fc::raw::pack(abi)
         });
      set_transaction_headers(trx);
      trx.sign( get_private_key(account, "active"), control->get_chain_id());
      push_transaction(trx);
   }


   void base_tester::set_code( account_name account, const char* wast, const private_key_type* signer  ) try {
      set_code(account, wast_to_wasm(wast), signer);
   } FC_CAPTURE_AND_RETHROW( "account {}", account )


   void base_tester::set_code( account_name account, const vector<uint8_t> wasm, const private_key_type* signer ) try {
      // If native-module runtime, auto-register the native .so for this WASM
      if (cfg.wasm_runtime == chain::wasm_interface::vm_type::native_module) {
         native_module_context_holder::try_register_from_wasm(wasm);
      }

      signed_transaction trx;
      trx.actions.emplace_back( vector<permission_level>{{account,sysio::chain::config::active_name}},
                                setcode{
                                   .account    = account,
                                   .vmtype     = 0,
                                   .vmversion  = 0,
                                   .code       = bytes(wasm.begin(), wasm.end())
                                });

      set_transaction_headers(trx);
      if( signer ) {
         trx.sign( *signer, control->get_chain_id()  );
      } else {
         trx.sign( get_private_key( account, "active" ), control->get_chain_id()  );
      }
      push_transaction( trx );
   } FC_CAPTURE_AND_RETHROW( "account {}", account )


   void base_tester::set_abi( account_name account, const std::string& abi_json, const private_key_type* signer ) {
      auto abi = fc::json::from_string(abi_json).template as<abi_def>();
      signed_transaction trx;
      trx.actions.emplace_back( vector<permission_level>{{account,sysio::chain::config::active_name}},
                                setabi{
                                   .account    = account,
                                   .abi        = fc::raw::pack(abi)
                                });

      set_transaction_headers(trx);
      if( signer ) {
         trx.sign( *signer, control->get_chain_id()  );
      } else {
         trx.sign( get_private_key( account, "active" ), control->get_chain_id()  );
      }
      push_transaction( trx );
   }

   void base_tester::set_privileged( account_name name ) {
      push_action(sysio::chain::config::system_account_name, "setpriv"_n, sysio::chain::config::system_account_name,  fc::mutable_variant_object()("account", name)("is_priv", 1));
   }

   bool base_tester::is_code_cached( sysio::chain::account_name name ) const {
      const account_metadata_object* receiver_account = control->find_account_metadata( name );
      if ( receiver_account == nullptr || receiver_account->code_hash == digest_type() ) return false;
      return control->get_wasm_interface().is_code_cached( receiver_account->code_hash, receiver_account->vm_type, receiver_account->vm_version );
   }


   bool base_tester::chain_has_transaction( const transaction_id_type& txid ) const {
      return chain_transactions.count(txid) != 0;
   }


   const transaction_receipt& base_tester::get_transaction_receipt( const transaction_id_type& txid ) const {
      return chain_transactions.at(txid);
   }

   /**
    *  Reads balance as stored by generic_currency contract
    */

   asset base_tester::get_currency_balance( const account_name& code,
                                       const symbol&       asset_symbol,
                                       const account_name& account ) const {
      share_type result = 0;

      // KV storage: key = [scope(account):8B BE][pk(sym_code):8B BE], table_id from "accounts"
      auto key = make_kv_scoped_key(account, asset_symbol.to_symbol_code().value);
      auto table_id = compute_table_id("accounts"_n.to_uint64_t());

      const auto row = control->kv().find_row( code, table_id, key.to_string_view() );
      if ( row ) {
         fc::datastream<const char *> ds(row->value.data(), row->value.size());
         fc::raw::unpack(ds, result);
      }

      return asset(result, asset_symbol);
   }

   vector<char> base_tester::get_row_by_account( name code, name scope, name table, const account_name& act ) const {
      return get_row_by_id( code, scope, table, act.to_uint64_t() );
   }

   vector<char> base_tester::get_row_by_id( name code, name scope, name table, uint64_t id ) const {
      vector<char> data;
      const auto& kv = control->kv();
      auto table_id = compute_table_id(table.to_uint64_t());

      // Try scoped key first: [scope:8B BE][pk:8B BE] (kv_multi_index / scoped_table)
      {
         auto key = make_kv_scoped_key(scope, id);
         if ( const auto row = kv.find_row( code, table_id, key.to_string_view() ) ) {
            data.assign( row->value.begin(), row->value.end() );
            return data;
         }
      }

      // Fall back to unscoped key: [pk:8B BE] (kv::table)
      {
         char key_buf[kv_pri_key_size];
         kv_encode_be64(key_buf, id);
         std::string_view key_sv(key_buf, kv_pri_key_size);
         if ( const auto row = kv.find_row( code, table_id, key_sv ) ) {
            data.assign( row->value.begin(), row->value.end() );
            return data;
         }
      }

      return data;
   }

   vector<uint8_t> base_tester::to_uint8_vector(const string& s) {
      vector<uint8_t> v(s.size());
      copy(s.begin(), s.end(), v.begin());
      return v;
   };


   vector<uint8_t> base_tester::to_uint8_vector(uint64_t x) {
      vector<uint8_t> v(sizeof(x));
      *reinterpret_cast<uint64_t*>(v.data()) = x;
      return v;
   };


   uint64_t base_tester::to_uint64(fc::variant x) {
      vector<uint8_t> blob;
      fc::from_variant<uint8_t>(x, blob);
      FC_ASSERT(8 == blob.size());
      return *reinterpret_cast<uint64_t*>(blob.data());
   }


   string base_tester::to_string(fc::variant x) {
      vector<uint8_t> v;
      fc::from_variant<uint8_t>(x, v);
      string s(v.size(), 0);
      copy(v.begin(), v.end(), s.begin());
      return s;
   }


   void base_tester::sync_with(base_tester& other) {
      // Already in sync?
      if (control->head().id() == other.control->head().id())
         return;
      // If other has a longer chain than we do, sync it to us first
      if (control->head().block_num() < other.control->head().block_num())
         return other.sync_with(*this);

      auto sync_dbs = [](base_tester& a, base_tester& b) {
         for( uint32_t i = 1; i <= a.control->head().block_num(); ++i ) {

            auto block = a.control->fetch_block_by_number(i);
            if( block ) { //&& !b.control->is_known_block(block->id()) ) {
               auto id = block->calculate_id();
               auto [best_head, obh] = b.control->accept_block( id, block );
               b.control->abort_block();
               SYS_ASSERT(obh, unlinkable_block_exception, "block did not link {}", id);
               b.control->apply_blocks({}, trx_meta_cache_lookup{});
            }
         }
      };

      sync_dbs(*this, other);
      sync_dbs(other, *this);
   }

   void base_tester::set_bios_contract() {
      set_code(sysio::chain::config::system_account_name, contracts::sysio_bios_wasm());
      set_abi(sysio::chain::config::system_account_name, contracts::sysio_bios_abi());
   }

   void base_tester::init_roa() {
      // Create the ROA account and mark it as privileged
      create_account(config::roa_account_name, sysio::chain::config::system_account_name, false, true, false, false);
      create_account("sysio.acct"_n, sysio::chain::config::system_account_name, false, false, false, false); // used for tracking account creation
      create_account("sysio.authex"_n, sysio::chain::config::system_account_name, false, false, false, false); // used for account linking
      set_contract(config::roa_account_name, contracts::sysio_roa_wasm(), contracts::sysio_roa_abi().data());
      push_action(sysio::chain::config::system_account_name, "setpriv"_n,
                  sysio::chain::config::system_account_name,
                  fc::mutable_variant_object()("account", config::roa_account_name)("is_priv", 1)
      );

      // Call sysio.roa activateroa with total_sys of 75496.0000 SYS and bytes_per_unit of 104
      push_action(config::roa_account_name, "activateroa"_n, config::roa_account_name,
                  fc::mutable_variant_object()
                  ("total_sys", asset::from_string("75496.0000 SYS"))
                  ("bytes_per_unit", 104)
      );

      // Setup default node daddy for easier resource allocation during testing
      create_account(NODE_DADDY, sysio::chain::config::system_account_name, false, false, false, false);
      register_node_owner(NODE_DADDY, 1);
      expand_roa_policy(NODE_DADDY, NODE_DADDY, std::string(zero_sys), std::string(zero_sys),
                        std::string(node_daddy_self_funded_ram), 0);
      has_roa = true;
   }

   vector<producer_authority> base_tester::get_producer_authorities( const vector<account_name>& producer_names )const {
       // Create producer schedule
       vector<producer_authority> schedule;
       schedule.reserve(producer_names.size());
       for (auto& producer_name: producer_names) {
          schedule.emplace_back(producer_authority{ producer_name, block_signing_authority_v0{1, {{ get_public_key( producer_name, "active" ), 1}} } });
       }
       return schedule;
   }

   transaction_trace_ptr base_tester::set_producers(const vector<account_name>& producer_names) {
      auto schedule = get_producer_authorities( producer_names );

      return set_producer_schedule(schedule);
   }

   transaction_trace_ptr base_tester::set_producer_schedule(const vector<producer_authority>& schedule ) {
      // FC reflection does not create variants that are compatible with ABI 1.1 so we manually translate.
      fc::variants schedule_variant;
      schedule_variant.reserve(schedule.size());
      for( const auto& e: schedule ) {
         schedule_variant.emplace_back(e.get_abi_variant());
      }

      return push_action( sysio::chain::config::system_account_name, "setprods"_n, sysio::chain::config::system_account_name,
                          fc::mutable_variant_object()("schedule", schedule_variant));
   }

   transaction_trace_ptr base_tester::set_producers_legacy(const vector<account_name>& producer_names) {
      auto schedule = get_producer_authorities( producer_names );
      // down-rank to old version

      vector<legacy::producer_key> legacy_keys;
      legacy_keys.reserve(schedule.size());
      for (const auto &p : schedule) {
         std::visit([&legacy_keys, &p](const auto& auth){
            legacy_keys.emplace_back(legacy::producer_key{p.producer_name, auth.keys.front().key});
         }, p.authority);
      }

      return push_action( sysio::chain::config::system_account_name, "setprodkeys"_n, sysio::chain::config::system_account_name,
                          fc::mutable_variant_object()("schedule", legacy_keys));
   }

   base_tester::set_finalizers_output_t base_tester::set_finalizers(std::span<const account_name> finalizer_names) {
      auto num_finalizers = finalizer_names.size();
      std::vector<finalizer_policy_input::finalizer_info> finalizers_info;
      finalizers_info.reserve(num_finalizers);
      for (const auto& f: finalizer_names) {
         finalizers_info.push_back({.name = f, .weight = 1});
      }

      finalizer_policy_input policy_input = {
         .finalizers       = finalizers_info,
         .threshold        = num_finalizers * 2 / 3 + 1,
         .local_finalizers = std::vector<account_name>{finalizer_names.begin(), finalizer_names.end()}
      };

      return set_finalizers(policy_input);
   }

   base_tester::set_finalizers_output_t base_tester::set_finalizers(const finalizer_policy_input& input) {
      set_finalizers_output_t res;

      chain::bls_pub_key_sig_provider_map_t local_finalizer_keys;
      fc::variants finalizer_auths;

      for (const auto& f: input.finalizers) {
         auto [privkey, pubkey, pop, sig_prov] = get_bls_key( f.name );

         // if it is a local finalizer, set up public to private key mapping for voting
         if( auto it = std::ranges::find_if(input.local_finalizers, [&](const auto& name) { return name == f.name; });
             it != input.local_finalizers.end()) {
            local_finalizer_keys[pubkey.to_string()] = sig_prov;
            res.privkeys.emplace_back(privkey);
         };

         res.pubkeys.emplace_back(pubkey);

         finalizer_auths.emplace_back(
            fc::mutable_variant_object()
               ("description", f.name.to_string() + " description")
               ("weight", f.weight)
               ("public_key", pubkey.to_string())
               ("pop", pop.to_string()));
      }

      control->test_set_node_finalizer_keys(local_finalizer_keys);

      fc::mutable_variant_object fin_policy_variant;
      fin_policy_variant("threshold", input.threshold);
      fin_policy_variant("finalizers", std::move(finalizer_auths));

      res.setfinalizer_trace =
         push_action( sysio::chain::config::system_account_name, "setfinalizer"_n, sysio::chain::config::system_account_name,
                      fc::mutable_variant_object()("finalizer_policy", std::move(fin_policy_variant)));
      return res;
   }

   void base_tester::set_node_finalizers(std::span<const account_name> names) {
      bls_pub_key_sig_provider_map_t local_finalizer_keys;
      for (auto name: names) {
         auto [privkey, pubkey, pop, sig_prov] = get_bls_key(name);
         local_finalizer_keys[pubkey.to_string()] = sig_prov;
      }
      control->test_set_node_finalizer_keys(local_finalizer_keys);
   }

   base_tester::set_finalizers_output_t base_tester::set_active_finalizers(std::span<const account_name> names) {
      finalizer_policy_input input;
      input.finalizers.reserve(names.size());
      for (auto name : names)
         input.finalizers.emplace_back(name, 1);

      // same as contracts/sysio.system/src/finalizer_key.cpp
      input.threshold = (names.size() * 2) / 3 + 1;
      return set_finalizers(input);
   }

   void base_tester::schedule_protocol_features_wo_preactivation(const vector<digest_type>& feature_digests) {
      protocol_features_to_be_activated_wo_preactivation.insert(
         protocol_features_to_be_activated_wo_preactivation.end(),
         feature_digests.begin(),
         feature_digests.end()
      );
   }

   void base_tester::preactivate_protocol_features(const vector<digest_type>& feature_digests) {
      for( const auto& feature_digest: feature_digests ) {
         push_action( sysio::chain::config::system_account_name, "activate"_n, sysio::chain::config::system_account_name,
                      fc::mutable_variant_object()("feature_digest", feature_digest) );
      }
   }

   void base_tester::preactivate_savanna_protocol_features() {
      vector<digest_type> feature_digests;

      preactivate_protocol_features( feature_digests );
   }

   void base_tester::preactivate_builtin_protocol_features(const std::vector<builtin_protocol_feature_t>& builtins) {
      const auto& pfm = control->get_protocol_feature_manager();
      const auto& pfs = pfm.get_protocol_feature_set();
      const auto current_block_num  =  control->head().block_num() + (control->is_building_block() ? 1 : 0);
      const auto current_block_time = ( control->is_building_block() ? control->pending_block_time()
                                        : control->head().block_time() + fc::milliseconds(config::block_interval_ms) );

      set<digest_type>    preactivation_set;
      vector<digest_type> preactivations;

      std::function<void(const digest_type&)> add_digests =
      [&pfm, &pfs, current_block_num, current_block_time, &preactivation_set, &preactivations, &add_digests]
      ( const digest_type& feature_digest ) {
         const auto& pf = pfs.get_protocol_feature( feature_digest );
         FC_ASSERT( pf.builtin_feature, "called add_digests on a non-builtin protocol feature" );
         if( !pf.enabled || pf.earliest_allowed_activation_time > current_block_time
             || pfm.is_builtin_activated( *pf.builtin_feature, current_block_num ) ) return;

         auto res = preactivation_set.emplace( feature_digest );
         if( !res.second ) return;

         for( const auto& dependency : pf.dependencies ) {
            add_digests( dependency );
         }

         preactivations.emplace_back( feature_digest );
      };

      for( const auto& f : builtins ) {
         auto digest = pfs.get_builtin_digest( f);
         if( !digest ) continue;
         add_digests( *digest );
      }

      preactivate_protocol_features( preactivations );
   }

   std::vector<builtin_protocol_feature_t> base_tester::get_all_builtin_protocol_features() {
      std::vector<builtin_protocol_feature_t> builtins;
      for( const auto& f : builtin_protocol_feature_codenames ) {
         builtins.push_back( f.first );
      }

      // Sorting is here to ensure a consistent order across platforms given that it is
      // pulling the items from an std::unordered_map. This order is important because
      // it impacts the block IDs generated and written out to logs for some tests such
      // as the deep-mind tests.
      std::sort( builtins.begin(), builtins.end() );

      return builtins;
   }

   void base_tester::preactivate_all_builtin_protocol_features() {
      preactivate_builtin_protocol_features( get_all_builtin_protocol_features() );
   }

   tester::tester(const std::function<void(controller&)>& control_setup, setup_policy policy, db_read_mode read_mode) {
      auto def_conf            = default_config(tempdir);
      def_conf.first.read_mode = read_mode;
      cfg                      = def_conf.first;

      base_tester::open(make_protocol_feature_set(), def_conf.second.compute_chain_id(),
                        [&genesis = def_conf.second, &control = this->control, &control_setup]() {
                           control_setup(*control);
                           control->startup([]() {}, []() { return false; }, genesis);
                        });

      execute_setup_policy(policy);
   }

   unique_ptr<controller> validating_tester::create_validating_node(controller::config vcfg, const genesis_state& genesis, bool use_genesis, deep_mind_handler* dmlog) {
      unique_ptr<controller> validating_node = std::make_unique<controller>(vcfg, make_protocol_feature_set(), genesis.compute_chain_id());
      validating_node->add_indices();

      if(dmlog)
      {
         validating_node->enable_deep_mind(dmlog);
      }
      if (use_genesis) {
         validating_node->startup( [](){}, []() { return false; }, genesis );
      }
      else {
         validating_node->startup( [](){}, []() { return false; } );
      }
      return validating_node;
   }

   bool fc_exception_message_is::operator()( const fc::exception& ex ) {
      auto message = ex.get_log().at( 0 ).get_message();
      bool match = (message == expected);
      if( !match ) {
         BOOST_TEST_MESSAGE( "LOG: expected: " << expected << ", actual: " << message );
      }
      return match;
   }

   bool fc_exception_message_starts_with::operator()( const fc::exception& ex ) {
      auto message = ex.get_log().at( 0 ).get_message();
      bool match = boost::algorithm::starts_with( message, expected );
      if( !match ) {
         BOOST_TEST_MESSAGE( "LOG: expected: " << expected << ", actual: " << message );
      }
      return match;
   }

   bool fc_exception_message_contains::operator()( const fc::exception& ex ) {
      auto message = ex.get_log().at( 0 ).get_message();
      bool match = message.find(expected) != std::string::npos;
      if( !match ) {
         BOOST_TEST_MESSAGE( "LOG: expected: " << expected << ", actual: " << message );
      }
      return match;
   }

   bool fc_assert_exception_message_is::operator()( const fc::assert_exception& ex ) {
      auto message = ex.get_log().at( 0 ).get_message();
      bool match = false;
      auto pos = message.find( ": " );
      if( pos != std::string::npos ) {
         message = message.substr( pos + 2 );
         match = (message == expected);
      }
      if( !match ) {
         BOOST_TEST_MESSAGE( "LOG: expected: " << expected << ", actual: " << message );
      }
      return match;
   }

   bool fc_assert_exception_message_starts_with::operator()( const fc::assert_exception& ex ) {
      auto message = ex.get_log().at( 0 ).get_message();
      bool match = false;
      auto pos = message.find( ": " );
      if( pos != std::string::npos ) {
         message = message.substr( pos + 2 );
         match = boost::algorithm::starts_with( message, expected );
      }
      if( !match ) {
         BOOST_TEST_MESSAGE( "LOG: expected: " << expected << ", actual: " << message );
      }
      return match;
   }

   bool sysio_assert_message_is::operator()( const sysio_assert_message_exception& ex ) {
      auto message = ex.get_log().at( 0 ).get_message();
      bool match = (message == expected);
      if( !match ) {
         BOOST_TEST_MESSAGE( "LOG: expected: " << expected << ", actual: " << message );
      }
      return match;
   }

   bool sysio_assert_message_starts_with::operator()( const sysio_assert_message_exception& ex ) {
      auto message = ex.get_log().at( 0 ).get_message();
      bool match = boost::algorithm::starts_with( message, expected );
      if( !match ) {
         BOOST_TEST_MESSAGE( "LOG: expected: " << expected << ", actual: " << message );
      }
      return match;
   }

   bool sysio_assert_code_is::operator()( const sysio_assert_code_exception& ex ) {
      auto message = ex.get_log().at( 0 ).get_message();
      bool match = (message == expected);
      if( !match ) {
         BOOST_TEST_MESSAGE( "LOG: expected: " << expected << ", actual: " << message );
      }
      return match;
   }

   const std::string mock::webauthn_private_key::_origin = "mock.webauthn.invalid";
   const sha256 mock::webauthn_private_key::_origin_hash = fc::sha256::hash(mock::webauthn_private_key::_origin);
}  /// sysio::testing

std::ostream& operator<<( std::ostream& osm, const fc::variant& v ) {
   //fc::json::to_stream( osm, v );
   osm << fc::json::to_pretty_string( v );
   return osm;
}

std::ostream& operator<<( std::ostream& osm, const fc::variant_object& v ) {
   osm << fc::variant(v);
   return osm;
}

std::ostream& operator<<( std::ostream& osm, const fc::variant_object::entry& e ) {
   osm << "{ " << e.key() << ": " << e.value() << " }";
   return osm;
}
