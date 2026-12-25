#include <sysio/chain/webassembly/interface.hpp>
#include <sysio/chain/account_object.hpp>
#include <sysio/chain/authorization_manager.hpp>
#include <sysio/chain/transaction_context.hpp>
#include <sysio/chain/apply_context.hpp>
#include <sysio/chain/permission_object.hpp>

namespace sysio { namespace chain { namespace webassembly {
   namespace {
      /// Elements decoded and comparisons made between consecutive calls to checktime while a set is unpacked.
      constexpr uint32_t set_steps_per_checktime = 256;

      /// Unpacks a set a contract provides, empty if @p data is, calling checktime while it is decoded and sorted.
      template<typename T>
      flat_set<T> unpack_provided( span<const char> data, const char* what, const transaction_context& trx_context ) {
         flat_set<T> provided;
         if( data.empty() )
            return provided;

         fc::datastream<const char*> ds( data.data(), data.size() );
         uint32_t steps = 0;
         fc::raw::unpack( ds, provided, [&]() {
            if( steps++ % set_steps_per_checktime == 0 )
               trx_context.checktime();
         } );
         assert_all_unpacked( ds, what );
         return provided;
      }
   }

   bool interface::check_transaction_authorization( span<const char> trx_data,
                                                    span<const char> pubkeys_data,
                                                    span<const char> perms_data ) const {
      transaction trx;
      fc::datastream<const char*> ds( trx_data.data(), trx_data.size() );
      fc::raw::unpack( ds, trx );
      assert_all_unpacked( ds, "check_transaction_authorization" );
      SYS_ASSERT( trx.transaction_extensions.empty(), invalid_transaction_extension,
                  "transaction extensions are not currently supported" );
      SYS_ASSERT( trx.context_free_actions.empty(), transaction_exception,
                  "context-free actions are not supported" );

      const flat_set<public_key_type> provided_keys =
         unpack_provided<public_key_type>( pubkeys_data, "provided public keys", context.trx_context );
      const flat_set<permission_level> provided_permissions =
         unpack_provided<permission_level>( perms_data, "provided permissions", context.trx_context );

      try {
         context.control
                .get_authorization_manager()
                .check_authorization( trx.actions,
                                      provided_keys,
                                      provided_permissions,
                                      std::bind(&transaction_context::checktime, &context.trx_context),
                                      false
                                    );
         return true;
      } catch( const authorization_exception& ) {
      } catch( const permission_query_exception& ) { // an action names a permission that does not exist
      }

      return false;
   }

   bool interface::check_permission_authorization( account_name account, permission_name permission,
                                                   span<const char> pubkeys_data,
                                                   span<const char> perms_data ) const {
      const flat_set<public_key_type> provided_keys =
         unpack_provided<public_key_type>( pubkeys_data, "provided public keys", context.trx_context );
      const flat_set<permission_level> provided_permissions =
         unpack_provided<permission_level>( perms_data, "provided permissions", context.trx_context );

      try {
         context.control
                .get_authorization_manager()
                .check_authorization( account,
                                      permission,
                                      provided_keys,
                                      provided_permissions,
                                      std::bind(&transaction_context::checktime, &context.trx_context),
                                      false
                                    );
         return true;
      } catch( const authorization_exception& e ) {}

      return false;
   }

   int32_t interface::get_permission_lower_bound( account_name account, permission_name permission, span<char> buffer ) {
      const auto& idx = context.db.get_index<permission_index>().indices().get<by_owner>();
      auto itr = idx.lower_bound( boost::make_tuple( account, permission ) );
      if( itr == idx.end() || itr->owner != account )
         return -1;

      // Resolve parent permission name (parent is stored as OID, root has id 0)
      permission_name parent_name;
      if( itr->parent._id != 0 ) {
         const auto* parent_obj = context.db.find<permission_object>( itr->parent );
         if( parent_obj )
            parent_name = parent_obj->name;
      }

      // Serialize: perm_name, parent_name, last_updated, authority
      authority auth = itr->auth.to_authority();
      size_t data_size = fc::raw::pack_size( itr->name ) + fc::raw::pack_size( parent_name )
                       + fc::raw::pack_size( itr->last_updated ) + fc::raw::pack_size( auth );

      std::vector<char> data( data_size );
      fc::datastream<char*> ds( data.data(), data.size() );
      fc::raw::pack( ds, itr->name );
      fc::raw::pack( ds, parent_name );
      fc::raw::pack( ds, itr->last_updated );
      fc::raw::pack( ds, auth );

      return static_cast<int32_t>( copy_to_buffer( data, buffer ) );
   }
}}} // ns sysio::chain::webassembly
