#include <sysio/chain/sysio_contract.hpp>

#include <sysio/chain/controller.hpp>
#include <sysio/chain/transaction_context.hpp>
#include <sysio/chain/apply_context.hpp>
#include <sysio/chain/transaction.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/deep_mind.hpp>

#include <sysio/chain/account_object.hpp>
#include <sysio/chain/code_object.hpp>
#include <sysio/chain/permission_object.hpp>
#include <sysio/chain/permission_link_object.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/chain/contract_types.hpp>
#include <sysio/chain/kv_store.hpp>

#include <sysio/chain/wasm_interface.hpp>
#include <sysio/chain/abi_serializer.hpp>

#include <sysio/chain/authorization_manager.hpp>
#include <sysio/chain/resource_limits.hpp>
#include <fc/io/raw.hpp>

namespace sysio::chain {

void validate_authority_precondition( const apply_context& context, const authority& auth ) {
   for(const auto& a : auth.accounts) {
      auto* acct = context.db.find<account_object, by_name>(a.permission.actor);
      SYS_ASSERT( acct != nullptr, action_validate_exception,
                  "account '{}' does not exist",
                  a.permission.actor
                );

      if( a.permission.permission == config::sysio_code_name || a.permission.permission == config::sysio_payer_name )
         continue; // virtual sysio.code permission does not really exist but is allowed

      try {
         context.control.get_authorization_manager().get_permission({a.permission.actor, a.permission.permission});
      } catch( const permission_query_exception& ) {
         SYS_THROW( action_validate_exception,
                    "permission '{}' does not exist",
                    a.permission
                  );
      }
   }

   if( context.trx_context.enforce_whiteblacklist && context.control.is_speculative_block() ) {
      for( const auto& p : auth.keys ) {
         context.control.check_key_list( p.key );
      }
   }
}

/// An authority as JSON for error messages, its lists limited as to_limited_log_string does.
static std::string to_limited_string( const authority& auth ) {
   return fmt::format( R"({{"threshold":{},"keys":{},"accounts":{}}})", auth.threshold,
                       fc::json::to_limited_log_string(auth.keys), fc::json::to_limited_log_string(auth.accounts) );
}

/**
 *  This method is called assuming precondition_system_newaccount succeeds a
 */
void apply_sysio_newaccount(apply_context& context) {
   SYS_ASSERT( !context.trx_context.is_read_only(), action_validate_exception, "newaccount not allowed in read-only transaction" );
   auto create = context.get_action().data_as<newaccount>();
   try {
      context.require_authorization(create.creator);
      auto& authorization = context.control.get_mutable_authorization_manager();

      SYS_ASSERT(validate(create.owner), action_validate_exception, "Invalid owner authority");
      SYS_ASSERT(validate(create.active), action_validate_exception, "Invalid active authority");

      auto& db = context.db;

      auto name_str = name(create.name).to_string();

      SYS_ASSERT(!create.name.empty(), action_validate_exception, "account name cannot be empty");
      SYS_ASSERT(name_str.size() <= 12, action_validate_exception, "account names can only be 12 chars long");

      // Ensure only privileged accounts can create new accounts
      const auto* creator = db.find<account_metadata_object, by_name>(create.creator);
      SYS_ASSERT(creator && creator->is_privileged(), action_validate_exception, "Only privileged accounts can create new accounts");

      auto existing_account = db.find<account_object, by_name>(create.name);
      SYS_ASSERT(existing_account == nullptr, account_name_exists_exception,
                 "Cannot create account named {}, as that name is already taken",
                 create.name);

      int64_t ram_delta = 0;
      db.create<account_object>([&](auto& a) {
         a.name = create.name;
      });
      ram_delta += config::billable_size_v<account_object>;

      const auto& owner_permission  = authorization.create_permission( create.name, config::owner_name, 0,
                                                                       create.owner, context.trx_context.is_transient() );
      const auto& active_permission = authorization.create_permission( create.name, sysio::chain::config::active_name, owner_permission.id,
                                                                       create.active, context.trx_context.is_transient() );

      // Checked once both exist, so either may name the other.
      for (const auto& auth : { create.owner, create.active }) {
         validate_authority_precondition(context, auth);
      }

      ram_delta += billable_ram_size(owner_permission) + billable_ram_size(active_permission);

      ram_delta += context.control.get_mutable_resource_limits_manager().initialize_account(create.name, context.trx_context.is_transient());

      if (auto dm_logger = context.control.get_deep_mind_logger(context.trx_context.is_transient())) {
         dm_logger->on_ram_trace(RAM_EVENT_ID("${name}", ("name", create.name)), "account", "add", "newaccount");
      }

      context.add_ram_usage(create.name, ram_delta);

} FC_CAPTURE_AND_RETHROW( R"(create {{"creator":"{}","name":"{}","owner":{},"active":{}}})", create.creator,
                          create.name, to_limited_string(create.owner), to_limited_string(create.active) ) }

void apply_sysio_setcode(apply_context& context) {
   SYS_ASSERT( !context.trx_context.is_read_only(), action_validate_exception, "setcode not allowed in read-only transaction" );
   auto& db = context.db;
   auto  act = context.get_action().data_as<setcode>();
   context.require_authorization(act.account);

   SYS_ASSERT( act.vmtype == 0, invalid_contract_vm_type, "code should be 0" );
   SYS_ASSERT( act.vmversion == 0, invalid_contract_vm_version, "version should be 0" );

   fc::sha256 code_hash; /// default is the all zeros hash

   int64_t code_size = (int64_t)act.code.size();

   if( code_size > 0 ) {
     code_hash = fc::sha256::hash( act.code.data(), (uint32_t)act.code.size() );
     wasm_interface::validate(context.control, act.code);
   }

   int64_t old_size  = 0;
   int64_t new_size  = code_size * config::setcode_ram_bytes_multiplier;

   SYS_ASSERT( context.control.find_account(act.account) != nullptr, account_query_exception, "Account not found {}", act.account );
   const auto* account_metadata = db.find<account_metadata_object,by_name>(act.account);
   int64_t metadata_ram_delta  = 0;
   if(account_metadata == nullptr){
      metadata_ram_delta += config::billable_size_v<account_metadata_object>;
      account_metadata = &db.create<account_metadata_object>([&](auto& a) {
         a.name = act.account;
      });
   } else {
      bool existing_code = (account_metadata->code_hash != digest_type());

      SYS_ASSERT( code_size > 0 || existing_code, set_exact_code, "contract is already cleared" );

      if( existing_code ) {
         const code_object& old_code_entry = db.get<code_object, by_code_hash>(
            boost::make_tuple(std::cref(account_metadata->code_hash), account_metadata->vm_type, account_metadata->vm_version));
         SYS_ASSERT( old_code_entry.code_hash != code_hash, set_exact_code,
                     "contract is already running this version of code" );
         old_size  = (int64_t)old_code_entry.code.size() * config::setcode_ram_bytes_multiplier;
         if( old_code_entry.code_ref_count == 1 ) {
            // Read before the remove: it frees a row created in this undo session, or any row when there is none.
            const block_num_type first_block_used = old_code_entry.first_block_used;
            db.remove(old_code_entry);
            context.control.code_block_num_last_used(account_metadata->code_hash,
                                                     account_metadata->vm_type,
                                                     account_metadata->vm_version,
                                                     first_block_used,
                                                     context.control.head().block_num() + 1);
         } else {
            db.modify(old_code_entry, [](code_object& o) {
               --o.code_ref_count;
            });
         }
      }
   }

   if( code_size > 0 ) {
      const code_object* new_code_entry = db.find<code_object, by_code_hash>(
                                             boost::make_tuple(code_hash, act.vmtype, act.vmversion) );
      if( new_code_entry ) {
         db.modify(*new_code_entry, [&](code_object& o) {
            ++o.code_ref_count;
         });
      } else {
         db.create<code_object>([&](code_object& o) {
            o.code_hash = code_hash;
            o.code.assign(act.code.data(), code_size);
            o.code_ref_count = 1;
            o.first_block_used = context.control.head().block_num() + 1;
            o.vm_type = act.vmtype;
            o.vm_version = act.vmversion;
         });
      }
   }

   db.modify( *account_metadata, [&]( auto& a ) {
      a.code_sequence += 1;
      a.code_hash = code_hash;
      a.vm_type = act.vmtype;
      a.vm_version = act.vmversion;
      a.last_code_update = context.control.pending_block_time();
   });

   if (new_size != old_size || metadata_ram_delta > 0) {
      if (auto dm_logger = context.control.get_deep_mind_logger(context.trx_context.is_transient())) {
         const char* operation = "update";
         if (old_size <= 0) {
            operation = "add";
         } else if (new_size <= 0) {
            operation = "remove";
         }

         dm_logger->on_ram_trace(RAM_EVENT_ID("${account}", ("account", act.account)), "code", operation, "setcode");
      }

      context.add_ram_usage( act.account, new_size - old_size + metadata_ram_delta );
   }
}

void apply_sysio_setabi(apply_context& context) {
   SYS_ASSERT( !context.trx_context.is_read_only(), action_validate_exception, "setabi ot allowed in read-only transaction" );
   auto& db  = context.db;
   auto  act = context.get_action().data_as<setabi>();

   context.require_authorization(act.account);

   SYS_ASSERT( context.control.find_account(act.account) != nullptr, account_query_exception,
               "Account not found {}", act.account );
   const auto* account_metadata = db.find<account_metadata_object,by_name>(act.account);
   int64_t metadata_ram_delta  = 0;
   if(account_metadata == nullptr){
      metadata_ram_delta += config::billable_size_v<account_metadata_object>;
      account_metadata = &db.create<account_metadata_object>([&](auto& a) {
         a.name = act.account;
      });
   }

   int64_t abi_size = act.abi.size();

   int64_t old_size = (int64_t)account_metadata->abi.size();
   int64_t new_size = abi_size;

   db.modify( *account_metadata, [&]( auto& a ) {
      a.abi_sequence += 1;
      a.abi.assign(act.abi.data(), abi_size);
   });

   if (new_size != old_size || metadata_ram_delta > 0) {
      if (auto dm_logger = context.control.get_deep_mind_logger(context.trx_context.is_transient())) {
         const char* operation = "update";
         if (old_size <= 0) {
            operation = "add";
         } else if (new_size <= 0) {
            operation = "remove";
         }

         dm_logger->on_ram_trace(RAM_EVENT_ID("${account}", ("account", act.account)), "abi", operation, "setabi");
      }

      context.add_ram_usage( act.account, new_size - old_size + metadata_ram_delta );
   }
}

void apply_sysio_updateauth(apply_context& context) {
   SYS_ASSERT( !context.trx_context.is_read_only(), action_validate_exception, "updateauth not allowed in read-only transaction" );

   auto update = context.get_action().data_as<updateauth>();

   context.require_authorization(update.account); // only here to mark the single authority on this action as used

   auto& authorization = context.control.get_mutable_authorization_manager();
   auto& db = context.db;

   SYS_ASSERT(!update.permission.empty(), action_validate_exception, "Cannot create authority with empty name");
   SYS_ASSERT( update.permission.to_string().find( "sysio." ) != 0, action_validate_exception,
               "Permission names that start with 'sysio.' are reserved" );
   SYS_ASSERT(update.permission != update.parent, action_validate_exception, "Cannot set an authority as its own parent");
   db.get<account_object, by_name>(update.account);
   SYS_ASSERT(validate(update.auth), action_validate_exception,
              "Invalid authority: {}", to_limited_string(update.auth));
   if( update.permission == sysio::chain::config::active_name )
      SYS_ASSERT(update.parent == config::owner_name, action_validate_exception,
                 "Cannot change active authority's parent from owner, update: {}", update.parent );
   if (update.permission == config::owner_name)
      SYS_ASSERT(update.parent.empty(), action_validate_exception, "Cannot change owner authority's parent");
   else
      SYS_ASSERT(!update.parent.empty(), action_validate_exception, "Only owner permission can have empty parent" );

   validate_authority_precondition(context, update.auth);



   auto permission = authorization.find_permission({update.account, update.permission});

   // If a parent_id of 0 is going to be used to indicate the absence of a parent, then we need to make sure that the chain
   // initializes permission_index with a dummy object that reserves the id of 0.
   authorization_manager::permission_id_type parent_id = 0;
   if( update.permission != config::owner_name ) {
      auto& parent = authorization.get_permission({update.account, update.parent});
      parent_id = parent.id;
   }

   if( permission ) {
      SYS_ASSERT(parent_id == permission->parent, action_validate_exception,
                 "Changing parent authority is not currently supported");


      int64_t old_size = billable_ram_size(*permission);

      authorization.modify_permission( *permission, update.auth, context.trx_context.is_transient() );

      int64_t new_size = billable_ram_size(*permission);

      if (auto dm_logger = context.control.get_deep_mind_logger(context.trx_context.is_transient())) {
         dm_logger->on_ram_trace(RAM_EVENT_ID("${id}", ("id", permission->id)), "auth", "update", "updateauth_update");
      }

      context.add_ram_usage( permission->owner, new_size - old_size );
   } else {
      const auto& p = authorization.create_permission( update.account, update.permission, parent_id, update.auth, context.trx_context.is_transient() );

      int64_t new_size = billable_ram_size(p);

      if (auto dm_logger = context.control.get_deep_mind_logger(context.trx_context.is_transient())) {
         dm_logger->on_ram_trace(RAM_EVENT_ID("${id}", ("id", p.id)), "auth", "add", "updateauth_create");
      }

      context.add_ram_usage( update.account, new_size );
   }
}

void apply_sysio_deleteauth(apply_context& context) {
//   context.require_write_lock( config::sysio_auth_scope );

   SYS_ASSERT( !context.trx_context.is_read_only(), action_validate_exception, "deleteauth not allowed in read-only transaction" );

   auto remove = context.get_action().data_as<deleteauth>();
   context.require_authorization(remove.account); // only here to mark the single authority on this action as used

   SYS_ASSERT(remove.permission != sysio::chain::config::active_name, action_validate_exception, "Cannot delete active authority");
   SYS_ASSERT(remove.permission != config::owner_name, action_validate_exception, "Cannot delete owner authority");

   auto& authorization = context.control.get_mutable_authorization_manager();
   auto& db = context.db;

   { // Check for links to this permission
      const auto& index = db.get_index<permission_link_index, by_permission_name>();
      auto range = index.equal_range(boost::make_tuple(remove.account, remove.permission));
      SYS_ASSERT(range.first == range.second, action_validate_exception,
                 "Cannot delete a linked authority. Unlink the authority first. This authority is linked to {}::{}.",
                 range.first->code, range.first->message_type);
   }

   const auto& permission = authorization.get_permission({remove.account, remove.permission});
   int64_t old_size = billable_ram_size(permission);

   if (auto dm_logger = context.control.get_deep_mind_logger(context.trx_context.is_transient())) {
      dm_logger->on_ram_trace(RAM_EVENT_ID("${id}", ("id", permission.id)), "auth", "remove", "deleteauth");
   }

   authorization.remove_permission( permission, context.trx_context.is_transient() );

   context.add_ram_usage( remove.account, -old_size );

}

void apply_sysio_linkauth(apply_context& context) {
//   context.require_write_lock( config::sysio_auth_scope );

   SYS_ASSERT( !context.trx_context.is_read_only(), action_validate_exception, "linkauth not allowed in read-only transaction" );

   auto requirement = context.get_action().data_as<linkauth>();
   try {
      SYS_ASSERT(!requirement.requirement.empty(), action_validate_exception, "Required permission cannot be empty");

      context.require_authorization(requirement.account); // only here to mark the single authority on this action as used

      auto& db = context.db;
      const auto *account = db.find<account_object, by_name>(requirement.account);
      SYS_ASSERT(account != nullptr, account_query_exception,
                 "Failed to retrieve account: {}", requirement.account); // Redundant?
      const auto *code = db.find<account_object, by_name>(requirement.code);
      SYS_ASSERT(code != nullptr, account_query_exception,
                 "Failed to retrieve code for account: {}", requirement.code);
      if( requirement.requirement != config::sysio_any_name ) {
         const permission_object* permission = nullptr;
         permission = db.find<permission_object, by_owner>(
                        boost::make_tuple( requirement.account, requirement.requirement )
                      );

         SYS_ASSERT(permission != nullptr, permission_query_exception,
                    "Failed to retrieve permission: {}", requirement.requirement);
      }

      auto link_key = boost::make_tuple(requirement.account, requirement.code, requirement.type);
      auto link = db.find<permission_link_object, by_action_name>(link_key);

      if( link ) {
         SYS_ASSERT(link->required_permission != requirement.requirement, action_validate_exception,
                    "Attempting to update required authority, but new requirement is same as old");
         db.modify(*link, [requirement = requirement.requirement](permission_link_object& link) {
             link.required_permission = requirement;
         });
      } else {
         const auto& l =  db.create<permission_link_object>([&requirement](permission_link_object& link) {
            link.account = requirement.account;
            link.code = requirement.code;
            link.message_type = requirement.type;
            link.required_permission = requirement.requirement;
         });

         if (auto dm_logger = context.control.get_deep_mind_logger(context.trx_context.is_transient())) {
            dm_logger->on_ram_trace(RAM_EVENT_ID("${id}", ("id", l.id)), "auth_link", "add", "linkauth");
         }

         context.add_ram_usage(
            l.account,
            (int64_t)(config::billable_size_v<permission_link_object>)
         );
      }

  } FC_CAPTURE_AND_RETHROW("requirement {}", fc::json::to_log_string(requirement))
}

void apply_sysio_unlinkauth(apply_context& context) {
//   context.require_write_lock( config::sysio_auth_scope );

   SYS_ASSERT( !context.trx_context.is_read_only(), action_validate_exception, "unlinkauth not allowed in read-only transaction" );

   auto& db = context.db;
   auto unlink = context.get_action().data_as<unlinkauth>();

   context.require_authorization(unlink.account); // only here to mark the single authority on this action as used

   auto link_key = boost::make_tuple(unlink.account, unlink.code, unlink.type);
   auto link = db.find<permission_link_object, by_action_name>(link_key);
   SYS_ASSERT(link != nullptr, action_validate_exception, "Attempting to unlink authority, but no link found");

   if (auto dm_logger = context.control.get_deep_mind_logger(context.trx_context.is_transient())) {
      dm_logger->on_ram_trace(RAM_EVENT_ID("${id}", ("id", link->id)), "auth_link", "remove", "unlinkauth");
   }

   context.add_ram_usage(
      link->account,
      -(int64_t)(config::billable_size_v<permission_link_object>)
   );

   db.remove(*link);
}


namespace {
   /// Whether `code` holds any row or secondary index entry in its own tables.
   bool has_table_state( const kv_store& kv, account_name code ) {
      const kv_position first_of_code{ .code = code };
      kv_row row;
      if( kv.open_row_cursor()->seek_lower( first_of_code, row ) && row.code == code )
         return true;
      kv_index_entry entry;
      return kv.open_index_cursor()->seek_lower( first_of_code, entry ) && entry.code == code;
   }
}

void apply_sysio_retireacct(apply_context& context) {
   SYS_ASSERT( !context.trx_context.is_read_only(), action_validate_exception,
               "retireacct not allowed in read-only transaction" );

   auto& db = context.db;
   const retireacct retire = context.get_action().data_as<retireacct>();
   const account_name account = retire.account;

   const std::vector<permission_level>& declared = context.get_action().authorization;
   SYS_ASSERT( declared.size() == 1, action_validate_exception, "retireacct takes exactly one authorization" );
   const account_name authorizer = declared.front().actor;
   context.require_authorization( authorizer ); // only here to mark the single authority on this action as used
   const account_metadata_object* authorizer_metadata = db.find<account_metadata_object, by_name>( authorizer );
   SYS_ASSERT( authorizer_metadata != nullptr && authorizer_metadata->is_privileged(), action_validate_exception,
               "Only a privileged account can retire an account" );

   SYS_ASSERT( context.is_account( account ), action_validate_exception, "Account {} does not exist", account );
   // An action's authorizations are checked when it is scheduled, so a queued action could otherwise run as the
   // account after it is retired. Paying for an action takes authorizing it as `sysio.payer`, so this covers that too.
   for( const action_trace& scheduled : context.trx_context.trace->action_traces ) {
      for( const permission_level& auth : scheduled.act.authorization ) {
         SYS_ASSERT( auth.actor != account, action_validate_exception,
                     "Cannot retire {}, which authorizes an action in this transaction", account );
      }
   }

   resource_limits::resource_limits_manager& rl = context.control.get_mutable_resource_limits_manager();
   authorization_manager& authorization = context.control.get_mutable_authorization_manager();
   const bool transient = context.trx_context.is_transient();
   deep_mind_handler* dm_logger = context.control.get_deep_mind_logger( transient );

   if( const permission_object* owner = authorization.find_permission( {account, config::owner_name} ) ) {
      SYS_ASSERT( !config::is_system_account( account ), action_validate_exception,
                  "Cannot retire system account {}", account );
      const account_metadata_object* metadata = db.find<account_metadata_object, by_name>( account );
      SYS_ASSERT( metadata == nullptr || !metadata->is_privileged(), action_validate_exception,
                  "Cannot retire privileged account {}", account );
      SYS_ASSERT( metadata == nullptr || metadata->code_hash == digest_type(), action_validate_exception,
                  "Cannot retire {}, which has code", account );
      SYS_ASSERT( !has_table_state( context.kv, account ), action_validate_exception,
                  "Cannot retire {}, which has rows in its own tables", account );

      const auto& links = db.get_index<permission_link_index, by_action_name>();
      const auto  link  = links.lower_bound( boost::make_tuple( account ) );
      SYS_ASSERT( link == links.end() || link->account != account, action_validate_exception,
                  "Cannot retire {}, which links {}::{} to a permission", account, link->code, link->message_type );

      const auto& permissions = db.get_index<permission_index, by_owner>();
      for( auto p = permissions.lower_bound( boost::make_tuple( account ) );
           p != permissions.end() && p->owner == account; ++p ) {
         SYS_ASSERT( p->name == config::owner_name || p->name == config::active_name, action_validate_exception,
                     "Cannot retire {}, which has permission {}", account, p->name );
      }

      const permission_object& active = authorization.get_permission( {account, config::active_name} );
      int64_t freed = billable_ram_size( active ) + billable_ram_size( *owner );
      authorization.remove_permission( active, transient );
      authorization.remove_permission( *owner, transient );

      if( metadata != nullptr ) {
         freed += static_cast<int64_t>( config::billable_size_v<account_metadata_object> + metadata->abi.size() );
         db.remove( *metadata );
      }

      // The account record stays, to keep the name taken, and the authorizer takes over its RAM.
      constexpr int64_t record_ram = config::billable_size_v<account_object>;
      if( dm_logger ) {
         dm_logger->on_ram_trace( RAM_EVENT_ID( "${name}", ("name", account) ), "account", "remove", "retireacct" );
      }
      context.add_ram_usage( account, -(freed + record_ram) );
      if( dm_logger ) {
         dm_logger->on_ram_trace( RAM_EVENT_ID( "${name}", ("name", account) ), "account", "add",
                                  "retireacct_authorizer" );
      }
      context.add_ram_usage( authorizer, record_ram );
   } else {
      SYS_ASSERT( rl.has_account_resources( account ), action_validate_exception,
                  "Account {} was already retired", account );
   }

   // Rows the account pays for in other contracts keep its resource row, so their contracts can still bill it.
   const int64_t remaining = rl.get_account_ram_usage( account );
   if( remaining != resource_limits::resource_limits_manager::account_resources_billable_size() )
      return;

   if( dm_logger ) {
      dm_logger->on_ram_trace( RAM_EVENT_ID( "${name}", ("name", account) ), "account", "remove",
                               "retireacct_release" );
   }
   context.add_ram_usage( account, -remaining );
   rl.remove_account( account, transient );
   context.trx_context.validate_ram_usage.erase( account );
}

} // namespace sysio::chain
