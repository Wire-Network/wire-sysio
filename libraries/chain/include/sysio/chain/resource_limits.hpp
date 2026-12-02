#pragma once
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/types.hpp>
#include <sysio/chain/config.hpp>
#include <sysio/chain/trace.hpp>
#include <sysio/chain/snapshot.hpp>
#include <sysio/chain/block_timestamp.hpp>
#include <sysio/chain/transaction_metadata.hpp>
#include <chainbase/chainbase.hpp>
#include <set>

namespace sysio { namespace chain {

   class deep_mind_handler;

   namespace resource_limits {
   namespace impl {
      template<typename T>
      struct ratio {
         static_assert(std::is_integral<T>::value, "ratios must have integral types");
         T numerator;
         T denominator;

         friend inline bool operator ==( const ratio& lhs, const ratio& rhs ) {
            return std::tie(lhs.numerator, lhs.denominator) == std::tie(rhs.numerator, rhs.denominator);
         }

         friend inline bool operator !=( const ratio& lhs, const ratio& rhs ) {
            return !(lhs == rhs);
         }
      };
   }

   using ratio = impl::ratio<uint64_t>;

   struct elastic_limit_parameters {
      uint64_t target;           // the desired usage
      uint64_t max;              // the maximum usage
      uint32_t periods;          // the number of aggregation periods that contribute to the average usage

      uint32_t max_multiplier;   // the multiplier by which virtual space can oversell usage when uncongested
      ratio    contract_rate;    // the rate at which a congested resource contracts its limit
      ratio    expand_rate;       // the rate at which an uncongested resource expands its limits

      void validate()const; // throws if the parameters do not satisfy basic sanity checks

      friend inline bool operator ==( const elastic_limit_parameters& lhs, const elastic_limit_parameters& rhs ) {
         return std::tie(lhs.target, lhs.max, lhs.periods, lhs.max_multiplier, lhs.contract_rate, lhs.expand_rate)
                  == std::tie(rhs.target, rhs.max, rhs.periods, rhs.max_multiplier, rhs.contract_rate, rhs.expand_rate);
      }

      friend inline bool operator !=( const elastic_limit_parameters& lhs, const elastic_limit_parameters& rhs ) {
         return !(lhs == rhs);
      }
   };

   struct account_resource_limit {
      int64_t used = 0; ///< quantity used in current window
      int64_t available = 0; ///< quantity available in current window (based upon fractional reserve)
      int64_t max = 0; ///< max per window under current congestion
      block_timestamp_type last_usage_update_time; ///< last usage timestamp
      int64_t current_used = 0;  ///< current usage according to the given timestamp
   };

   class resource_limits_manager {
      public:

         explicit resource_limits_manager(chainbase::database& db, std::function<deep_mind_handler*(bool is_trx_transient)> get_deep_mind_logger)
         :_db(db), _get_deep_mind_logger(get_deep_mind_logger)
         {
         }

         void add_indices();
         void initialize_database();
         size_t expected_snapshot_row_count() const;
         void add_to_snapshot( const snapshot_writer_ptr& snapshot, snapshot_written_row_counter& row_counter ) const;
         void read_from_snapshot( const snapshot_reader_ptr& snapshot, std::atomic_size_t& read_row_count, boost::asio::io_context& ctx );
         void validate_snapshot_state() const;

         /// Creates the resource row of a new account and returns the RAM to bill the account for it.
         int64_t initialize_account( const account_name& account, bool is_trx_transient );

         /// The RAM billed to an account for its resource rows, from initialize_account until remove_account.
         static int64_t account_resources_billable_size();

         /// Whether `account` has a resource row. Every account has one, except a retired account whose row
         /// remove_account released.
         bool has_account_resources( const account_name& account ) const;

         /**
          * Removes the resource row of an account that no longer uses any RAM, with any limit change waiting for
          * the end of the block, and takes its committed RAM, NET and CPU out of the chain-wide totals at once.
          * Reading or writing its limits or usage afterwards throws account_query_exception.
          */
         void remove_account( const account_name& account, bool is_trx_transient );

         void set_block_parameters( const elastic_limit_parameters& cpu_limit_parameters, const elastic_limit_parameters& net_limit_parameters );

         void update_account_usage( const accounts_billing_t& accounts, uint32_t ordinal );
         void add_transaction_usage( const accounts_billing_t& accounts, uint64_t total_cpu_usage, uint64_t total_net_usage, uint32_t ordinal, bool is_trx_transient = false );

         void add_pending_ram_usage( const account_name account, int64_t ram_delta, bool is_trx_transient = false );
         void verify_account_ram_usage( const account_name accunt )const;

         /// set_account_limits returns true if new ram_bytes limit is more restrictive than the previously set one
         bool set_account_limits( const account_name& account, int64_t ram_bytes, int64_t net_weight, int64_t cpu_weight, bool is_trx_transient);
         void get_account_limits( const account_name& account, int64_t& ram_bytes, int64_t& net_weight, int64_t& cpu_weight) const;

         bool is_unlimited_cpu( const account_name& account ) const;

         void process_account_limit_updates();
         void process_block_usage( uint32_t block_num );

         // accessors
         uint64_t get_total_cpu_weight() const;
         uint64_t get_total_net_weight() const;

         uint64_t get_virtual_block_cpu_limit() const;
         uint64_t get_virtual_block_net_limit() const;

         uint64_t get_block_cpu_limit() const;
         uint64_t get_block_net_limit() const;

         /// Available CPU for `name`. With `current_time`, usage decays to that time first, for an account whose window
         /// update_account_usage has not brought up to date in this block.
         std::pair<int64_t, bool> get_account_cpu_limit( const account_name& name, uint32_t greylist_limit = config::maximum_elastic_resource_multiplier,
                                                         const std::optional<block_timestamp_type>& current_time = {} ) const;
         /// Available NET for `name`, with `current_time` as for get_account_cpu_limit.
         std::pair<int64_t, bool>
         get_account_net_limit( const account_name& name,
                                uint32_t greylist_limit = config::maximum_elastic_resource_multiplier,
                                const std::optional<block_timestamp_type>& current_time = {} ) const;

         std::pair<account_resource_limit, bool>
         get_account_cpu_limit_ex( const account_name& name, uint32_t greylist_limit = config::maximum_elastic_resource_multiplier, const std::optional<block_timestamp_type>& current_time={} ) const;
         std::pair<account_resource_limit, bool>
         get_account_net_limit_ex( const account_name& name, uint32_t greylist_limit = config::maximum_elastic_resource_multiplier, const std::optional<block_timestamp_type>& current_time={} ) const;

         int64_t get_account_ram_usage( const account_name& name ) const;

      private:
         chainbase::database&         _db;
         std::function<deep_mind_handler*(bool is_trx_transient)> _get_deep_mind_logger;
   };
} } } /// sysio::chain

FC_REFLECT( sysio::chain::resource_limits::account_resource_limit, (used)(available)(max)(last_usage_update_time)(current_used) )
FC_REFLECT( sysio::chain::resource_limits::ratio, (numerator)(denominator))
FC_REFLECT( sysio::chain::resource_limits::elastic_limit_parameters, (target)(max)(periods)(max_multiplier)(contract_rate)(expand_rate))