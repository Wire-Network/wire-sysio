#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <sysio/chain/resource_limits_private.hpp>
#include <sysio/chain/transaction_metadata.hpp>
#include <sysio/chain/transaction.hpp>
#include <sysio/chain/deep_mind.hpp>
#include <boost/tuple/tuple_io.hpp>
#include <sysio/chain/database_utils.hpp>
#include <algorithm>
#include <ranges>

namespace sysio { namespace chain { namespace resource_limits {

using resource_index_set = index_set<
   resource_index,
   resource_pending_index,
   resource_limits_state_index,
   resource_limits_config_index
>;

static_assert( config::rate_limiting_precision > 0, "config::rate_limiting_precision must be positive" );

namespace {
   /// The resource row of `account`. Every account has one from newaccount until retire_account releases it.
   const resource_object& get_account_resources( const chainbase::database& db, const account_name& account ) {
      const auto* usage = db.find<resource_object, by_owner>( account );
      SYS_ASSERT( usage != nullptr, account_query_exception,
                  "Account {} has no resource limits; it does not exist or was retired", account );
      return *usage;
   }

   /// Takes an account's committed `value` out of the chain-wide `total`. A negative value is unlimited and is not
   /// counted in the total.
   void remove_from_total( uint64_t& total, int64_t value, std::string_view which ) {
      if( value > 0 ) {
         SYS_ASSERT( total >= static_cast<uint64_t>(value), rate_limiting_state_inconsistent,
                     "underflow when reverting old value to {}", which );
         total -= value;
      }
   }
}

static uint64_t update_elastic_limit(uint64_t current_limit, uint64_t average_usage, const elastic_limit_parameters& params) {
   uint64_t result = current_limit;
   if (average_usage > params.target ) {
      result = result * params.contract_rate;
   } else {
      result = result * params.expand_rate;
   }
   return std::min(std::max(result, params.max), params.max * params.max_multiplier);
}

void elastic_limit_parameters::validate()const {
   // At the very least ensure parameters are not set to values that will cause divide by zero errors later on.
   // Stricter checks for sensible values can be added later.
   SYS_ASSERT( periods > 0, resource_limit_exception, "elastic limit parameter 'periods' cannot be zero" );
   SYS_ASSERT( contract_rate.denominator > 0, resource_limit_exception, "elastic limit parameter 'contract_rate' is not a well-defined ratio" );
   SYS_ASSERT( expand_rate.denominator > 0, resource_limit_exception, "elastic limit parameter 'expand_rate' is not a well-defined ratio" );
}


void resource_limits_state_object::update_virtual_cpu_limit( const resource_limits_config_object& cfg ) {
   //idump((average_block_cpu_usage.average()));
   virtual_cpu_limit = update_elastic_limit(virtual_cpu_limit, average_block_cpu_usage.average(), cfg.cpu_limit_parameters);
   //idump((virtual_cpu_limit));
}

void resource_limits_state_object::update_virtual_net_limit( const resource_limits_config_object& cfg ) {
   virtual_net_limit = update_elastic_limit(virtual_net_limit, average_block_net_usage.average(), cfg.net_limit_parameters);
}

void resource_limits_manager::add_indices() {
   resource_index_set::add_indices(_db);
}

void resource_limits_manager::initialize_database() {
   const auto& config = _db.create<resource_limits_config_object>([](resource_limits_config_object& config){
      // see default settings in the declaration
   });

   const auto& state = _db.create<resource_limits_state_object>([&config](resource_limits_state_object& state){
      // see default settings in the declaration

      // start the chain off in a way that it is "congested" aka slow-start
      state.virtual_cpu_limit = config.cpu_limit_parameters.max;
      state.virtual_net_limit = config.net_limit_parameters.max;
   });

   // At startup, no transaction specific logging is possible
   if (auto dm_logger = _get_deep_mind_logger(false)) {
      dm_logger->on_init_resource_limits(config, state);
   }
}

size_t resource_limits_manager::expected_snapshot_row_count() const {
   size_t ret = 0;
   resource_index_set::walk_indices([this, &ret]( auto utils ) {
      ret += _db.get_index<typename decltype(utils)::index_t>().size();
   });
   return ret;
}

void resource_limits_manager::add_to_snapshot( const snapshot_writer_ptr& snapshot, snapshot_written_row_counter& row_counter ) const {
   resource_index_set::walk_indices([this, &snapshot, &row_counter]( auto utils ){
      snapshot->write_section<typename decltype(utils)::index_t::value_type>([this, &row_counter]( auto& section ){
         decltype(utils)::walk(_db, [this, &section, &row_counter]( const auto &row ) {
            section.add_row(row, _db);
            row_counter.progress();
         });
      });
   });
}

void resource_limits_manager::read_from_snapshot( const snapshot_reader_ptr& snapshot, std::atomic_size_t& read_row_count, boost::asio::io_context& ctx ) {
   resource_index_set::walk_indices_via_post(ctx, [this, &snapshot, &read_row_count]( auto utils ){
      snapshot->read_section<typename decltype(utils)::index_t::value_type>([this, &read_row_count]( auto& section ) {
         decltype(utils)::preallocate(_db, section.row_count());
         bool more = !section.empty();
         while(more) {
            decltype(utils)::create(_db, [this, &section, &more]( auto &row ) {
               more = section.read_row(row, _db);
            });
            read_row_count.fetch_add(1u, std::memory_order_relaxed);
         }
      });
   });
}

void resource_limits_manager::validate_snapshot_state() const {
   const auto& config_idx = _db.get_index<resource_limits_config_index>();
   SYS_ASSERT(config_idx.size() == 1, snapshot_exception,
              "Expected exactly 1 resource_limits_config_object, found {}", config_idx.size());

   const auto& state_idx = _db.get_index<resource_limits_state_index>();
   SYS_ASSERT(state_idx.size() == 1, snapshot_exception,
              "Expected exactly 1 resource_limits_state_object, found {}", state_idx.size());

   const auto& config = _db.get<resource_limits_config_object>();
   config.cpu_limit_parameters.validate();
   config.net_limit_parameters.validate();
   SYS_ASSERT(config.cpu_limit_parameters.max > 0, snapshot_exception,
              "resource_limits_config_object cpu_limit_parameters.max must be positive");
   SYS_ASSERT(config.net_limit_parameters.max > 0, snapshot_exception,
              "resource_limits_config_object net_limit_parameters.max must be positive");
   SYS_ASSERT(config.cpu_limit_parameters.max_multiplier > 0, snapshot_exception,
              "resource_limits_config_object cpu_limit_parameters.max_multiplier must be positive");
   SYS_ASSERT(config.net_limit_parameters.max_multiplier > 0, snapshot_exception,
              "resource_limits_config_object net_limit_parameters.max_multiplier must be positive");
   SYS_ASSERT(config.account_cpu_usage_average_window > 0, snapshot_exception,
              "resource_limits_config_object account_cpu_usage_average_window must be positive");
   SYS_ASSERT(config.account_net_usage_average_window > 0, snapshot_exception,
              "resource_limits_config_object account_net_usage_average_window must be positive");

   const auto& state = _db.get<resource_limits_state_object>();
   SYS_ASSERT(state.virtual_cpu_limit > 0, snapshot_exception,
              "resource_limits_state_object virtual_cpu_limit must be positive");
   SYS_ASSERT(state.virtual_net_limit > 0, snapshot_exception,
              "resource_limits_state_object virtual_net_limit must be positive");
}

int64_t resource_limits_manager::initialize_account(const account_name& account, bool is_trx_transient) {
   const auto& usage = _db.create<resource_object>([&]( resource_object& bl ) {
      bl.owner = account;
   });

   if (auto dm_logger = _get_deep_mind_logger(is_trx_transient)) {
      dm_logger->on_newaccount_resource_limits(usage);
   }

   return account_resources_billable_size();
}

int64_t resource_limits_manager::account_resources_billable_size() {
   return config::billable_size_v<resource_object> + config::billable_size_v<resource_pending_object>;
}

bool resource_limits_manager::has_account_resources( const account_name& account ) const {
   return _db.find<resource_object, by_owner>( account ) != nullptr;
}

void resource_limits_manager::remove_account( const account_name& account, bool is_trx_transient ) {
   const auto& usage = get_account_resources( _db, account );
   SYS_ASSERT( usage.ram_usage == 0, rate_limiting_state_inconsistent,
               "Account {} still uses {} bytes of RAM", account, usage.ram_usage );

   // A limit change waiting for the end of the block is dropped with the row it would have changed.
   if( const auto* pending = _db.find<resource_pending_object, by_owner>( account ) ) {
      _db.remove( *pending );
   }

   const auto& state = _db.get<resource_limits_state_object>();
   _db.modify( state, [&]( resource_limits_state_object& rso ) {
      remove_from_total( rso.total_ram_bytes,  usage.ram_bytes,  "ram_bytes" );
      remove_from_total( rso.total_cpu_weight, usage.cpu_weight, "cpu_weight" );
      remove_from_total( rso.total_net_weight, usage.net_weight, "net_weight" );
   });
   if( auto dm_logger = _get_deep_mind_logger( is_trx_transient ) ) {
      dm_logger->on_update_resource_limits_state( state );
   }

   _db.remove( usage );
}

void resource_limits_manager::set_block_parameters(const elastic_limit_parameters& cpu_limit_parameters, const elastic_limit_parameters& net_limit_parameters ) {
   cpu_limit_parameters.validate();
   net_limit_parameters.validate();
   const auto& config = _db.get<resource_limits_config_object>();
   if( config.cpu_limit_parameters == cpu_limit_parameters && config.net_limit_parameters == net_limit_parameters )
      return;
   _db.modify(config, [&](resource_limits_config_object& c){
      c.cpu_limit_parameters = cpu_limit_parameters;
      c.net_limit_parameters = net_limit_parameters;

      // set_block_parameters is called by controller::finish_block,
      // where transaction specific logging is not possible
      if (auto dm_logger = _get_deep_mind_logger(false)) {
         dm_logger->on_update_resource_limits_config(c);
      }
   });
}

void resource_limits_manager::update_account_usage(const accounts_billing_t& accounts, uint32_t time_slot ) {
   const auto& config = _db.get<resource_limits_config_object>();
   for(const auto& a: accounts | std::views::keys) {
      const auto& usage = get_account_resources(_db, a);
      _db.modify( usage, [&]( auto& bu ){
          bu.net_usage.add( 0, time_slot, config.account_net_usage_average_window );
          bu.cpu_usage.add( 0, time_slot, config.account_cpu_usage_average_window );
      });
   }
}

void resource_limits_manager::add_transaction_usage(const accounts_billing_t& accounts, uint64_t total_cpu_usage, uint64_t total_net_usage, uint32_t time_slot, bool is_trx_transient ) {
   const auto& state = _db.get<resource_limits_state_object>();
   const auto& config = _db.get<resource_limits_config_object>();

   for( const auto& [a, billing] : accounts ) {

      const auto& usage = get_account_resources(_db, a);

      // Inline the net/cpu weight lookup to avoid the redundant resource_object fetch
      // that get_account_limits() would perform (it re-fetches the same object we already have).
      int64_t net_weight;
      int64_t cpu_weight;
      const auto* pending = _db.find<resource_pending_object,by_owner>( a );
      if( pending ) {
         net_weight = pending->net_weight;
         cpu_weight = pending->cpu_weight;
      } else {
         net_weight = usage.net_weight;
         cpu_weight = usage.cpu_weight;
      }

      _db.modify( usage, [&]( auto& bu ){
          if( billing.pays_net )
             bu.net_usage.add( billing.net_usage, time_slot, config.account_net_usage_average_window );
          bu.cpu_usage.add( billing.cpu_usage_us, time_slot, config.account_cpu_usage_average_window );

         if (auto dm_logger = _get_deep_mind_logger(is_trx_transient)) {
            dm_logger->on_update_account_usage(bu);
         }
      });

      if( cpu_weight >= 0 && state.total_cpu_weight > 0 ) {
         uint128_t window_size = config.account_cpu_usage_average_window;
         auto virtual_network_capacity_in_window = (uint128_t)state.virtual_cpu_limit * window_size;
         auto cpu_used_in_window                 = ((uint128_t)usage.cpu_usage.value_ex * window_size) / (uint128_t)config::rate_limiting_precision;

         uint128_t user_weight     = (uint128_t)cpu_weight;
         uint128_t all_user_weight = state.total_cpu_weight;

         auto max_user_use_in_window = (virtual_network_capacity_in_window * user_weight) / all_user_weight;

         SYS_ASSERT( cpu_used_in_window <= max_user_use_in_window,
                     tx_cpu_usage_exceeded,
                     "authorizing account '{}' has insufficient objective cpu resources for this transaction,"
                     " used in window {}us, allowed in window {}us",
                     a,
                     cpu_used_in_window,
                     max_user_use_in_window );
      }

      if( billing.pays_net && net_weight >= 0 && state.total_net_weight > 0) {

         uint128_t window_size = config.account_net_usage_average_window;
         auto virtual_network_capacity_in_window = (uint128_t)state.virtual_net_limit * window_size;
         auto net_used_in_window                 = ((uint128_t)usage.net_usage.value_ex * window_size) / (uint128_t)config::rate_limiting_precision;

         uint128_t user_weight     = (uint128_t)net_weight;
         uint128_t all_user_weight = state.total_net_weight;

         auto max_user_use_in_window = (virtual_network_capacity_in_window * user_weight) / all_user_weight;

         SYS_ASSERT( net_used_in_window <= max_user_use_in_window,
                     tx_net_usage_exceeded,
                     "authorizing account '{}' has insufficient net resources for this transaction,"
                     " used in window {}, allowed in window {}",
                     a,
                     net_used_in_window,
                     max_user_use_in_window );

      }
   }

   // account for this transaction in the block and do not exceed those limits either
   _db.modify(state, [&](resource_limits_state_object& rls){
      rls.pending_cpu_usage += total_cpu_usage;
      rls.pending_net_usage += total_net_usage;
   });

   SYS_ASSERT( state.pending_cpu_usage <= config.cpu_limit_parameters.max, block_resource_exhausted, "Block has insufficient cpu resources" );
   SYS_ASSERT( state.pending_net_usage <= config.net_limit_parameters.max, block_resource_exhausted, "Block has insufficient net resources" );
}

void resource_limits_manager::add_pending_ram_usage( const account_name account, int64_t ram_delta, bool is_trx_transient ) {
   if (ram_delta == 0) {
      return;
   }

   const auto& usage  = get_account_resources(_db, account);

   SYS_ASSERT( ram_delta <= 0 || UINT64_MAX - usage.ram_usage >= (uint64_t)ram_delta, transaction_exception,
              "Ram usage delta would overflow UINT64_MAX");
   SYS_ASSERT(ram_delta >= 0 || usage.ram_usage >= (uint64_t)(-ram_delta), transaction_exception,
              "Ram usage delta would underflow UINT64_MAX");

   _db.modify( usage, [&]( auto& u ) {
      u.ram_usage += ram_delta;

      if (auto dm_logger = _get_deep_mind_logger(is_trx_transient)) {
         dm_logger->on_ram_event(account, u.ram_usage, ram_delta);
      }
   });
}

void resource_limits_manager::verify_account_ram_usage( const account_name account )const {
   int64_t ram_bytes; int64_t net_weight; int64_t cpu_weight;
   get_account_limits( account, ram_bytes, net_weight, cpu_weight );
   const auto& usage  = get_account_resources(_db, account);

   if( ram_bytes >= 0 ) {
      SYS_ASSERT( usage.ram_usage <= static_cast<uint64_t>(ram_bytes), ram_usage_exceeded,
                  "account {} has insufficient ram; needs {} bytes has {} bytes",
                  account, usage.ram_usage, ram_bytes );
   }
}

int64_t resource_limits_manager::get_account_ram_usage( const account_name& name )const {
   return get_account_resources(_db, name).ram_usage;
}

bool resource_limits_manager::set_account_limits( const account_name& account, int64_t ram_bytes, int64_t net_weight, int64_t cpu_weight, bool is_trx_transient) {
   /*
    * Since we need to delay these until the next resource limiting boundary, these are created in a "pending" object
    * or adjusted in an existing "pending" object.  The chain controller will collapse "pending" objects into
    * the actual state at the next appropriate boundary.
    */
   auto find_or_create_pending_limits = [&]() -> const resource_pending_object& {
      const auto* pending_limits = _db.find<resource_pending_object, by_owner>( account );
      if (pending_limits == nullptr) {
         const auto& limits = get_account_resources(_db, account);
         return _db.create<resource_pending_object>([&](resource_pending_object& pending_limits){
            pending_limits.owner = limits.owner;
            pending_limits.ram_bytes = limits.ram_bytes;
            pending_limits.net_weight = limits.net_weight;
            pending_limits.cpu_weight = limits.cpu_weight;
         });
      } else {
         return *pending_limits;
      }
   };

   // update the users weights directly
   auto& limits = find_or_create_pending_limits();

   bool decreased_limit = false;

   if( ram_bytes >= 0 ) {

      decreased_limit = ( (limits.ram_bytes < 0) || (ram_bytes < limits.ram_bytes) );

      /*
      if( limits.ram_bytes < 0 ) {
         SYS_ASSERT(ram_bytes >= usage.ram_usage, wasm_execution_error, "converting unlimited account would result in overcommitment [commit=${c}, desired limit=${l}]", ("c", usage.ram_usage)("l", ram_bytes));
      } else {
         SYS_ASSERT(ram_bytes >= usage.ram_usage, wasm_execution_error, "attempting to release committed ram resources [commit=${c}, desired limit=${l}]", ("c", usage.ram_usage)("l", ram_bytes));
      }
      */
   }

   _db.modify( limits, [&]( resource_pending_object& pending_limits ){
      pending_limits.ram_bytes = ram_bytes;
      pending_limits.net_weight = net_weight;
      pending_limits.cpu_weight = cpu_weight;

      if (auto dm_logger = _get_deep_mind_logger(is_trx_transient)) {
         dm_logger->on_set_account_limits(pending_limits);
      }
   });

   return decreased_limit;
}

void resource_limits_manager::get_account_limits( const account_name& account, int64_t& ram_bytes, int64_t& net_weight, int64_t& cpu_weight ) const {
   const auto* pending_buo = _db.find<resource_pending_object,by_owner>( account );
   if (pending_buo) {
      ram_bytes  = pending_buo->ram_bytes;
      net_weight = pending_buo->net_weight;
      cpu_weight = pending_buo->cpu_weight;
   } else {
      const auto& buo = get_account_resources(_db, account);
      ram_bytes  = buo.ram_bytes;
      net_weight = buo.net_weight;
      cpu_weight = buo.cpu_weight;
   }
}

bool resource_limits_manager::is_unlimited_cpu( const account_name& account ) const {
   const auto* buo = _db.find<resource_object,by_owner>( account );
   if (buo) {
      return buo->cpu_weight == -1;
   }
   return false;
}

void resource_limits_manager::process_account_limit_updates() {
   auto& multi_index = _db.get_mutable_index<resource_pending_index>();
   auto& by_owner_index = multi_index.indices().get<by_owner>();

   // convenience local lambda to reduce clutter
   auto update_state_and_value = [](uint64_t &total, int64_t &value, int64_t pending_value, const char* debug_which) -> void {
      remove_from_total(total, value, debug_which);

      if (pending_value > 0) {
         SYS_ASSERT(UINT64_MAX - total >= static_cast<uint64_t>(pending_value), rate_limiting_state_inconsistent,
                    "overflow when applying new value to {}", debug_which);
         total += pending_value;
      }

      value = pending_value;
   };

   const auto& state = _db.get<resource_limits_state_object>();
   _db.modify(state, [&](resource_limits_state_object& rso){
      while(!by_owner_index.empty()) {
         const auto& itr = by_owner_index.begin();

         const auto& actual_entry = get_account_resources(_db, itr->owner);
         _db.modify(actual_entry, [&](resource_object& rlo){
            update_state_and_value(rso.total_ram_bytes,  rlo.ram_bytes,  itr->ram_bytes, "ram_bytes");
            update_state_and_value(rso.total_cpu_weight, rlo.cpu_weight, itr->cpu_weight, "cpu_weight");
            update_state_and_value(rso.total_net_weight, rlo.net_weight, itr->net_weight, "net_weight");
         });

         multi_index.remove(*itr);
      }

      // process_account_limit_updates is called by controller::finish_block,
      // where transaction specific logging is not possible
      if (auto dm_logger = _get_deep_mind_logger(false)) {
         dm_logger->on_update_resource_limits_state(state);
      }
   });
}

void resource_limits_manager::process_block_usage(uint32_t block_num) {
   const auto& s = _db.get<resource_limits_state_object>();
   const auto& config = _db.get<resource_limits_config_object>();
   _db.modify(s, [&](resource_limits_state_object& state){
      // apply pending usage, update virtual limits and reset the pending

      state.average_block_cpu_usage.add(state.pending_cpu_usage, block_num, config.cpu_limit_parameters.periods);
      state.update_virtual_cpu_limit(config);
      state.pending_cpu_usage = 0;

      state.average_block_net_usage.add(state.pending_net_usage, block_num, config.net_limit_parameters.periods);
      state.update_virtual_net_limit(config);
      state.pending_net_usage = 0;

      // process_block_usage is called by controller::finish,
      // where transaction specific logging is not possible
      if (auto dm_logger = _get_deep_mind_logger(false)) {
         dm_logger->on_update_resource_limits_state(state);
      }
   });

}

uint64_t resource_limits_manager::get_total_cpu_weight() const {
   const auto& state = _db.get<resource_limits_state_object>();
   return state.total_cpu_weight;
}

uint64_t resource_limits_manager::get_total_net_weight() const {
   const auto& state = _db.get<resource_limits_state_object>();
   return state.total_net_weight;
}

uint64_t resource_limits_manager::get_virtual_block_cpu_limit() const {
   const auto& state = _db.get<resource_limits_state_object>();
   return state.virtual_cpu_limit;
}

uint64_t resource_limits_manager::get_virtual_block_net_limit() const {
   const auto& state = _db.get<resource_limits_state_object>();
   return state.virtual_net_limit;
}

uint64_t resource_limits_manager::get_block_cpu_limit() const {
   const auto& state = _db.get<resource_limits_state_object>();
   const auto& config = _db.get<resource_limits_config_object>();
   return config.cpu_limit_parameters.max - state.pending_cpu_usage;
}

uint64_t resource_limits_manager::get_block_net_limit() const {
   const auto& state = _db.get<resource_limits_state_object>();
   const auto& config = _db.get<resource_limits_config_object>();
   return config.net_limit_parameters.max - state.pending_net_usage;
}

std::pair<int64_t, bool> resource_limits_manager::get_account_cpu_limit( const account_name& name, uint32_t greylist_limit,
                                                                         const std::optional<block_timestamp_type>& current_time ) const {
   auto [arl, greylisted] = get_account_cpu_limit_ex(name, greylist_limit, current_time);
   if( current_time && arl.max >= 0 ) // limited account: available against the decayed usage
      return {std::max<int64_t>(arl.max - arl.current_used, 0), greylisted};
   return {arl.available, greylisted};
}

std::pair<account_resource_limit, bool>
resource_limits_manager::get_account_cpu_limit_ex( const account_name& name, uint32_t greylist_limit, const std::optional<block_timestamp_type>& current_time) const {

   const auto& state = _db.get<resource_limits_state_object>();
   const auto& usage = get_account_resources(_db, name);
   const auto& config = _db.get<resource_limits_config_object>();

   int64_t cpu_weight, x, y;
   get_account_limits( name, x, y, cpu_weight );

   if( cpu_weight < 0 || state.total_cpu_weight == 0 ) {
      return {{ -1, -1, -1, block_timestamp_type(usage.cpu_usage.last_ordinal), -1 }, false};
   }

   account_resource_limit arl;

   uint128_t window_size = config.account_cpu_usage_average_window;

   bool greylisted = false;
   uint128_t virtual_cpu_capacity_in_window = window_size;
   if( greylist_limit < config::maximum_elastic_resource_multiplier ) {
      uint64_t greylisted_virtual_cpu_limit = config.cpu_limit_parameters.max * greylist_limit;
      if( greylisted_virtual_cpu_limit < state.virtual_cpu_limit ) {
         virtual_cpu_capacity_in_window *= greylisted_virtual_cpu_limit;
         greylisted = true;
      } else {
         virtual_cpu_capacity_in_window *= state.virtual_cpu_limit;
      }
   } else {
      virtual_cpu_capacity_in_window *= state.virtual_cpu_limit;
   }

   uint128_t user_weight     = (uint128_t)cpu_weight;
   uint128_t all_user_weight = (uint128_t)state.total_cpu_weight;

   auto max_user_use_in_window = (virtual_cpu_capacity_in_window * user_weight) / all_user_weight;
   auto cpu_used_in_window  = impl::integer_divide_ceil((uint128_t)usage.cpu_usage.value_ex * window_size, (uint128_t)config::rate_limiting_precision);

   if( max_user_use_in_window <= cpu_used_in_window )
      arl.available = 0;
   else
      arl.available = impl::downgrade_cast<int64_t>(max_user_use_in_window - cpu_used_in_window);

   arl.used = impl::downgrade_cast<int64_t>(cpu_used_in_window);
   arl.max = impl::downgrade_cast<int64_t>(max_user_use_in_window);
   arl.last_usage_update_time = block_timestamp_type(usage.cpu_usage.last_ordinal);
   arl.current_used = arl.used;
   if ( current_time ) {
      if (current_time->slot > usage.cpu_usage.last_ordinal) {
         auto history_usage = usage.cpu_usage;
         history_usage.add(0, current_time->slot, window_size);
         arl.current_used = impl::downgrade_cast<int64_t>(impl::integer_divide_ceil((uint128_t)history_usage.value_ex * window_size, (uint128_t)config::rate_limiting_precision));
      }
   }
   return {arl, greylisted};
}

std::pair<int64_t, bool>
resource_limits_manager::get_account_net_limit( const account_name& name, uint32_t greylist_limit,
                                                const std::optional<block_timestamp_type>& current_time ) const {
   auto [arl, greylisted] = get_account_net_limit_ex(name, greylist_limit, current_time);
   if( current_time && arl.max >= 0 ) // limited account: available against the decayed usage
      return {std::max<int64_t>(arl.max - arl.current_used, 0), greylisted};
   return {arl.available, greylisted};
}

std::pair<account_resource_limit, bool>
resource_limits_manager::get_account_net_limit_ex( const account_name& name, uint32_t greylist_limit, const std::optional<block_timestamp_type>& current_time) const {
   const auto& config = _db.get<resource_limits_config_object>();
   const auto& state  = _db.get<resource_limits_state_object>();
   const auto& usage  = get_account_resources(_db, name);

   int64_t net_weight, x, y;
   get_account_limits( name, x, net_weight, y );

   if( net_weight < 0 || state.total_net_weight == 0) {
      return {{ -1, -1, -1, block_timestamp_type(usage.net_usage.last_ordinal), -1 }, false};
   }

   account_resource_limit arl;

   uint128_t window_size = config.account_net_usage_average_window;

   bool greylisted = false;
   uint128_t virtual_network_capacity_in_window = window_size;
   if( greylist_limit < config::maximum_elastic_resource_multiplier ) {
      uint64_t greylisted_virtual_net_limit = config.net_limit_parameters.max * greylist_limit;
      if( greylisted_virtual_net_limit < state.virtual_net_limit ) {
         virtual_network_capacity_in_window *= greylisted_virtual_net_limit;
         greylisted = true;
      } else {
         virtual_network_capacity_in_window *= state.virtual_net_limit;
      }
   } else {
      virtual_network_capacity_in_window *= state.virtual_net_limit;
   }

   uint128_t user_weight     = (uint128_t)net_weight;
   uint128_t all_user_weight = (uint128_t)state.total_net_weight;

   auto max_user_use_in_window = (virtual_network_capacity_in_window * user_weight) / all_user_weight;
   auto net_used_in_window  = impl::integer_divide_ceil((uint128_t)usage.net_usage.value_ex * window_size, (uint128_t)config::rate_limiting_precision);

   if( max_user_use_in_window <= net_used_in_window )
      arl.available = 0;
   else
      arl.available = impl::downgrade_cast<int64_t>(max_user_use_in_window - net_used_in_window);

   arl.used = impl::downgrade_cast<int64_t>(net_used_in_window);
   arl.max = impl::downgrade_cast<int64_t>(max_user_use_in_window);
   arl.last_usage_update_time = block_timestamp_type(usage.net_usage.last_ordinal);
   arl.current_used = arl.used;
   if ( current_time ) {
      if (current_time->slot > usage.net_usage.last_ordinal) {
         auto history_usage = usage.net_usage;
         history_usage.add(0, current_time->slot, window_size);
         arl.current_used = impl::downgrade_cast<int64_t>(impl::integer_divide_ceil((uint128_t)history_usage.value_ex * window_size, (uint128_t)config::rate_limiting_precision));
      }
   }
   return {arl, greylisted};
}

} } } /// sysio::chain::resource_limits
