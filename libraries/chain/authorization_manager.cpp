#include <sysio/chain/authorization_manager.hpp>
#include <sysio/chain/exceptions.hpp>
#include <sysio/chain/permission_object.hpp>
#include <sysio/chain/permission_link_object.hpp>
#include <sysio/chain/authority_checker.hpp>
#include <sysio/chain/controller.hpp>
#include <sysio/chain/global_property_object.hpp>
#include <sysio/chain/contract_types.hpp>
#include <sysio/chain/database_utils.hpp>
#include <sysio/chain/protocol_state_object.hpp>
#include <sysio/chain/deep_mind.hpp>
#include <fc/io/json.hpp>
#include <ranges>


namespace sysio { namespace chain {

   using authorization_index_set = index_set<
      permission_index,
      permission_link_index
   >;

   authorization_manager::authorization_manager(controller& c, database& d)
   :_control(c),_db(d){}

   void authorization_manager::add_indices() {
      authorization_index_set::add_indices(_db);
   }

   void authorization_manager::initialize_database() {
      _db.create<permission_object>([](auto&){}); /// reserve perm 0 (used else where)
   }

   namespace detail {
      template<>
      struct snapshot_row_traits<permission_object> {
         using value_type = permission_object;
         using snapshot_type = snapshot_permission_object;

         static snapshot_permission_object to_snapshot_row(const permission_object& value, const chainbase::database& db) {
            snapshot_permission_object res;
            res.name = value.name;
            res.owner = value.owner;
            res.last_updated = value.last_updated;
            res.auth = value.auth.to_authority();

            // lookup parent name
            const auto& parent = db.get(value.parent);
            res.parent = parent.name;

            return res;
         };

         static void from_snapshot_row(snapshot_permission_object&& row, permission_object& value, chainbase::database& db) {
            value.name = row.name;
            value.owner = row.owner;
            value.last_updated = row.last_updated;
            value.auth = row.auth;

            value.parent = 0;
            if (value.id == 0) {
               SYS_ASSERT(row.parent == permission_name(), snapshot_exception, "Unexpected parent name on reserved permission 0");
               SYS_ASSERT(row.name == permission_name(), snapshot_exception, "Unexpected permission name on reserved permission 0");
               SYS_ASSERT(row.owner == name(), snapshot_exception, "Unexpected owner name on reserved permission 0");
               SYS_ASSERT(row.auth.accounts.size() == 0,  snapshot_exception, "Unexpected auth accounts on reserved permission 0");
               SYS_ASSERT(row.auth.keys.size() == 0,  snapshot_exception, "Unexpected auth keys on reserved permission 0");
               SYS_ASSERT(row.auth.threshold == 0,  snapshot_exception, "Unexpected auth threshold on reserved permission 0");
               SYS_ASSERT(row.last_updated == time_point(),  snapshot_exception, "Unexpected auth last updated on reserved permission 0");
               value.parent = 0;
            } else {
               // Validate authority threshold > 0 for non-reserved permissions
               SYS_ASSERT(row.auth.threshold > 0, snapshot_exception,
                          "Permission {}@{} has threshold 0, which allows unauthorized transactions",
                          row.owner, row.name);

               // Validate key types
               using key_type = fc::crypto::public_key::key_type;
               for (const key_weight& k : row.auth.keys) {
                  SYS_ASSERT(k.key.contains_type(key_type::k1, key_type::r1, key_type::wa, key_type::em, key_type::ed),
                             snapshot_exception,
                             "Permission {}@{} contains unactivated key type", row.owner, row.name);
               }

               // Reject structurally invalid authorities: unsorted or duplicate keys/accounts, or a
               // threshold no weight combination can satisfy. newaccount and updateauth enforce the
               // same predicate at creation, so any row failing it is corrupt or hand-crafted --
               // except the three permissions genesis deliberately creates permanently unsatisfiable:
               // sysio.null@owner, sysio.null@active, and sysio.prods@owner, each holding exactly
               // genesis_empty_authority(), which validate() rejects as threshold-unreachable. Their
               // unsatisfiability means updateauth can never have altered them, so the exemption is
               // scoped to exactly those rows with exactly that value; an empty authority anywhere
               // else (or any other invalid value on these rows) fails the check like the corrupt
               // row it is.
               const bool deliberately_empty =
                  row.auth == genesis_empty_authority() &&
                  ((row.owner == config::null_account_name &&
                    (row.name == config::owner_name || row.name == config::active_name)) ||
                   (row.owner == config::producers_account_name && row.name == config::owner_name));
               SYS_ASSERT(deliberately_empty || validate(row.auth), snapshot_exception,
                          "Permission {}@{} has invalid authority", row.owner, row.name);

               if (row.parent != permission_name()) {
                  // Parents resolve by (owner, name) against rows already inserted, so a row whose
                  // parent is not yet present is corrupt: either it references a permission that
                  // exists nowhere (dangling), or the rows form a parent cycle (in a valid snapshot
                  // ids strictly decrease toward the root, so every ancestor precedes its children;
                  // a cycle necessarily places some parent after its child). This is O(1) per row --
                  // a previous per-row ancestry walk made snapshot load quadratic in an account's
                  // permission-chain depth. Chain depth itself is intentionally NOT capped: nothing
                  // limits it at creation (updateauth builds arbitrarily deep trees), so a load-time
                  // depth cap would reject snapshots of honest chains. config::default_max_auth_depth
                  // seeds max_authority_depth, which bounds authority *satisfaction* recursion -- a
                  // different axis -- and must not be reused here.
                  const auto* parent = db.find<permission_object, by_owner>(boost::make_tuple(row.owner, row.parent));
                  SYS_ASSERT(parent != nullptr, snapshot_exception,
                             "Permission {}@{} references parent {} not loaded earlier in the snapshot"
                             " -- dangling parent or parent cycle",
                             row.owner, row.name, row.parent);
                  SYS_ASSERT(parent->id != 0, snapshot_exception, "Unexpected mapping to reserved permission 0");
                  // Rows insert in id order, so a resolved parent always carries a lower id than the
                  // row being loaded. Guards the ordering assumption above against future loader changes.
                  SYS_ASSERT(parent->id < value.id, snapshot_exception,
                             "Permission {}@{} resolved a parent with a higher id -- snapshot rows are"
                             " not in creation order", row.owner, row.name);
                  value.parent = parent->id;
               }
            }
         }
      };
   }

   size_t authorization_manager::expected_snapshot_row_count() const {
      size_t ret = 0;
      authorization_index_set::walk_indices([this, &ret]( auto utils ) {
         using index_t = typename decltype(utils)::index_t;
         ret += _db.get_index<index_t>().size();
      });
      return ret;
   }

   void authorization_manager::add_to_snapshot( const snapshot_writer_ptr& snapshot, snapshot_written_row_counter& row_counter ) const {
      authorization_index_set::walk_indices([this, &snapshot, &row_counter]( auto utils ){
         using section_t = typename decltype(utils)::index_t::value_type;

         snapshot->write_section<section_t>([this, &row_counter]( auto& section ){
            decltype(utils)::walk(_db, [this, &section, &row_counter]( const auto &row ) {
               section.add_row(row, _db);
               row_counter.progress();
            });
         });
      });
   }

   void authorization_manager::read_from_snapshot( const snapshot_reader_ptr& snapshot, std::atomic_size_t& read_row_count, boost::asio::io_context& ctx ) {
      authorization_index_set::walk_indices_via_post(ctx, [this, &snapshot, &read_row_count]( auto utils ){
         using section_t = typename decltype(utils)::index_t::value_type;

         snapshot->read_section<section_t>([this, &read_row_count]( auto& section ) {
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

   const permission_object& authorization_manager::create_permission( account_name account,
                                                                      permission_name name,
                                                                      permission_id_type parent,
                                                                      const authority& auth,
                                                                      bool is_trx_transient,
                                                                      time_point initial_creation_time
                                                                    )
   {
      for(const key_weight& k: auth.keys) {
         using key_type = fc::crypto::public_key::key_type;
         SYS_ASSERT(k.key.contains_type(key_type::k1, key_type::r1, key_type::wa, key_type::em, key_type::ed), unactivated_key_type,
                    "Unactivated key type used when creating permission");
      }

      auto creation_time = initial_creation_time;
      if( creation_time == time_point() ) {
         creation_time = _control.pending_block_time();
      }

      const auto& perm = _db.create<permission_object>([&](auto& p) {
         p.parent       = parent;
         p.owner        = account;
         p.name         = name;
         p.last_updated = creation_time;
         p.auth         = auth;

         if (auto dm_logger = _control.get_deep_mind_logger(is_trx_transient)) {
            dm_logger->on_create_permission(p);
         }
      });
      return perm;
   }

   const permission_object& authorization_manager::create_permission( account_name account,
                                                                      permission_name name,
                                                                      permission_id_type parent,
                                                                      authority&& auth,
                                                                      bool is_trx_transient,
                                                                      time_point initial_creation_time
                                                                    )
   {
      for(const key_weight& k: auth.keys) {
         using key_type = fc::crypto::public_key::key_type;
         SYS_ASSERT(k.key.contains_type(key_type::k1, key_type::r1, key_type::wa, key_type::em, key_type::ed), unactivated_key_type,
                    "Unactivated key type used when creating permission");
      }

      auto creation_time = initial_creation_time;
      if( creation_time == time_point() ) {
         creation_time = _control.pending_block_time();
      }

      const auto& perm = _db.create<permission_object>([&](auto& p) {
         p.parent       = parent;
         p.owner        = account;
         p.name         = name;
         p.last_updated = creation_time;
         p.auth         = std::move(auth);

         if (auto dm_logger = _control.get_deep_mind_logger(is_trx_transient)) {
            dm_logger->on_create_permission(p);
         }
      });
      return perm;
   }

   void authorization_manager::modify_permission( const permission_object& permission, const authority& auth, bool is_trx_transient ) {
      for(const key_weight& k: auth.keys) {
         using key_type = fc::crypto::public_key::key_type;
         SYS_ASSERT(k.key.contains_type(key_type::k1, key_type::r1, key_type::wa, key_type::em, key_type::ed), unactivated_key_type,
                    "Unactivated key type used when modifying permission");
      }

      _db.modify( permission, [&](permission_object& po) {
         auto dm_logger = _control.get_deep_mind_logger(is_trx_transient);

         std::optional<permission_object> old_permission;
         if (dm_logger) {
            old_permission = po;
         }

         po.auth = auth;
         po.last_updated = _control.pending_block_time();

         if (auto dm_logger = _control.get_deep_mind_logger(is_trx_transient)) {
            dm_logger->on_modify_permission(*old_permission, po);
         }
      });
   }

   void authorization_manager::remove_permission( const permission_object& permission, bool is_trx_transient ) {
      const auto& index = _db.template get_index<permission_index, by_parent>();
      auto range = index.equal_range(permission.id);
      SYS_ASSERT( range.first == range.second, action_validate_exception,
                  "Cannot remove a permission which has children. Remove the children first.");

      if (auto dm_logger = _control.get_deep_mind_logger(is_trx_transient)) {
         dm_logger->on_remove_permission(permission);
      }

      _db.remove( permission );
   }

   const permission_object*  authorization_manager::find_permission( const permission_level& level )const
   { try {
      SYS_ASSERT( !level.actor.empty() && !level.permission.empty(), invalid_permission, "Invalid permission" );
      return _db.find<permission_object, by_owner>( boost::make_tuple(level.actor,level.permission) );
   } SYS_RETHROW_EXCEPTIONS( chain::permission_query_exception, "Failed to retrieve permission: {}", level ) }

   const permission_object&  authorization_manager::get_permission( const permission_level& level )const
   { try {
      SYS_ASSERT( !level.actor.empty() && !level.permission.empty(), invalid_permission, "Invalid permission" );
      return _db.get<permission_object, by_owner>( boost::make_tuple(level.actor,level.permission) );
   } SYS_RETHROW_EXCEPTIONS( chain::permission_query_exception, "Failed to retrieve permission: {}", level ) }

   std::optional<permission_name> authorization_manager::lookup_linked_permission( account_name authorizer_account,
                                                                                   account_name scope,
                                                                                   action_name act_name
                                                                                 )const
   {
      try {
         // First look up a specific link for this message act_name
         auto key = boost::make_tuple(authorizer_account, scope, act_name);
         auto link = _db.find<permission_link_object, by_action_name>(key);
         // If no specific link found, check for a contract-wide default
         if (link == nullptr) {
            boost::get<2>(key) = {};
            link = _db.find<permission_link_object, by_action_name>(key);
         }

         // If no specific or default link found, use active permission
         if (link != nullptr) {
            return link->required_permission;
         }
         return std::optional<permission_name>();
      } FC_CAPTURE_AND_RETHROW("authorizer_account {}, scope {}, act_name {} ", authorizer_account, scope, act_name)
   }

   std::optional<permission_name> authorization_manager::lookup_minimum_permission( account_name authorizer_account,
                                                                                    account_name scope,
                                                                                    action_name act_name
                                                                                  )const
   {
      // Special case native actions cannot be linked to a minimum permission, so there is no need to check.
      if( scope == sysio::chain::config::system_account_name ) {
          SYS_ASSERT( act_name != updateauth::get_name() &&
                     act_name != deleteauth::get_name() &&
                     act_name != linkauth::get_name() &&
                     act_name != unlinkauth::get_name() &&
                     act_name != retireacct::get_name(),
                     unlinkable_min_permission_action,
                     "cannot call lookup_minimum_permission on native actions that are not allowed to be linked to minimum permissions" );
      }


      try {
         std::optional<permission_name> linked_permission = lookup_linked_permission(authorizer_account, scope, act_name);
         if( !linked_permission )
            return sysio::chain::config::active_name;

         if( *linked_permission == config::sysio_any_name )
            return std::optional<permission_name>();

         return linked_permission;
      } FC_CAPTURE_AND_RETHROW("authorizer_account {}, scope {}, act_name {} ", authorizer_account, scope, act_name)
   }

   void authorization_manager::check_updateauth_authorization( const updateauth& update,
                                                               const vector<permission_level>& auths
                                                             )const
   {
      SYS_ASSERT( auths.size() == 1, irrelevant_auth_exception,
                  "updateauth action should only have one declared authorization" );
      const auto& auth = auths[0];


      SYS_ASSERT( (auth.actor == update.account), irrelevant_auth_exception,
                  "the owner of the affected permission needs to be the actor of the declared authorization" );

      const auto* min_permission = find_permission({update.account, update.permission});
      if( !min_permission ) { // creating a new permission
         min_permission = &get_permission({update.account, update.parent});
      }

      SYS_ASSERT( get_permission(auth).satisfies( *min_permission,
                                                  _db.get_index<permission_index>().indices() ),
                  irrelevant_auth_exception,
                  "updateauth action declares irrelevant authority '{}'; minimum authority is {}",
                  auth, permission_level{update.account, min_permission->name} );
   }

   void authorization_manager::check_deleteauth_authorization( const deleteauth& del,
                                                               const vector<permission_level>& auths
                                                             )const
   {
      SYS_ASSERT( auths.size() == 1, irrelevant_auth_exception,
                  "deleteauth action should only have one declared authorization" );
      const auto& auth = auths[0];
      SYS_ASSERT( auth.actor == del.account, irrelevant_auth_exception,
                  "the owner of the permission to delete needs to be the actor of the declared authorization" );

      const auto& min_permission = get_permission({del.account, del.permission});

      SYS_ASSERT( get_permission(auth).satisfies( min_permission,
                                                  _db.get_index<permission_index>().indices() ),
                  irrelevant_auth_exception,
                  "deleteauth action declares irrelevant authority '{}'; minimum authority is {}",
                  auth, permission_level{min_permission.owner, min_permission.name} );
   }

   void authorization_manager::check_linkauth_authorization( const linkauth& link,
                                                             const vector<permission_level>& auths
                                                           )const
   {
      SYS_ASSERT( auths.size() == 1, irrelevant_auth_exception,
                  "link action should only have one declared authorization" );
      const auto& auth = auths[0];
      SYS_ASSERT( auth.actor == link.account, irrelevant_auth_exception,
                  "the owner of the linked permission needs to be the actor of the declared authorization" );

      if( link.code == sysio::chain::config::system_account_name)
      {
         SYS_ASSERT( link.type != updateauth::get_name(),  action_validate_exception,
                     "Cannot link sysio::updateauth to a minimum permission" );
         SYS_ASSERT( link.type != deleteauth::get_name(),  action_validate_exception,
                     "Cannot link sysio::deleteauth to a minimum permission" );
         SYS_ASSERT( link.type != linkauth::get_name(),    action_validate_exception,
                     "Cannot link sysio::linkauth to a minimum permission" );
         SYS_ASSERT( link.type != unlinkauth::get_name(),  action_validate_exception,
                     "Cannot link sysio::unlinkauth to a minimum permission" );
         SYS_ASSERT( link.type != retireacct::get_name(),  action_validate_exception,
                     "Cannot link sysio::retireacct to a minimum permission" );
      }

      const auto linked_permission_name = lookup_minimum_permission(link.account, link.code, link.type);

      if( !linked_permission_name ) // if action is linked to sysio.any permission
         return;

      SYS_ASSERT( get_permission(auth).satisfies( get_permission({link.account, *linked_permission_name}),
                                                  _db.get_index<permission_index>().indices()              ),
                  irrelevant_auth_exception,
                  "link action declares irrelevant authority '{}'; minimum authority is {}",
                  auth, permission_level{link.account, *linked_permission_name} );
   }

   void authorization_manager::check_unlinkauth_authorization( const unlinkauth& unlink,
                                                               const vector<permission_level>& auths
                                                             )const
   {
      SYS_ASSERT( auths.size() == 1, irrelevant_auth_exception,
                  "unlink action should only have one declared authorization" );
      const auto& auth = auths[0];
      SYS_ASSERT( auth.actor == unlink.account, irrelevant_auth_exception,
                  "the owner of the linked permission needs to be the actor of the declared authorization" );

      const auto unlinked_permission_name = lookup_linked_permission(unlink.account, unlink.code, unlink.type);
      SYS_ASSERT( unlinked_permission_name, transaction_exception,
                  "cannot unlink non-existent permission link of account '{}' for actions matching '{}::{}'",
                  unlink.account, unlink.code, unlink.type );

      if( *unlinked_permission_name == config::sysio_any_name )
         return;

      SYS_ASSERT( get_permission(auth).satisfies( get_permission({unlink.account, *unlinked_permission_name}),
                                                  _db.get_index<permission_index>().indices()                  ),
                  irrelevant_auth_exception,
                  "unlink action declares irrelevant authority '{}'; minimum authority is {}",
                  auth, permission_level{unlink.account, *unlinked_permission_name} );
   }

   void authorization_manager::check_retireacct_authorization( const vector<permission_level>& auths )const
   {
      SYS_ASSERT( auths.size() == 1, irrelevant_auth_exception,
                  "retireacct action should only have one declared authorization" );
      const auto& auth = auths[0];
      const permission_level active{auth.actor, config::active_name};
      SYS_ASSERT( get_permission(auth).satisfies( get_permission(active), _db.get_index<permission_index>().indices() ),
                  irrelevant_auth_exception,
                  "retireacct action declares irrelevant authority '{}'; minimum authority is {}", auth, active );
   }

   /// Permission levels for error messages, limited as to_limited_log_string does.
   static std::string to_limited_string( const flat_set<permission_level>& permissions ) {
      const auto to_text = []( const permission_level& level ) { return fmt::format( "{}", level ); };
      return fc::json::to_limited_log_string( permissions | std::views::transform( to_text ) );
   }

   void noop_checktime() {}

   std::function<void()> authorization_manager::_noop_checktime{&noop_checktime};

   void
   authorization_manager::check_authorization( const vector<action>&                actions,
                                               const flat_set<public_key_type>&     provided_keys,
                                               const flat_set<permission_level>&    provided_permissions,
                                               const std::function<void()>&         _checktime,
                                               bool                                 allow_unused_keys,
                                               bool                                 check_but_dont_fail,
                                               const flat_set<permission_level>&    satisfied_authorizations
                                             )const
   {
      const auto& checktime = ( static_cast<bool>(_checktime) ? _checktime : _noop_checktime );

      auto checker = make_auth_checker( [&](const permission_level& p) -> const shared_authority* {
                                          if(const permission_object* po = find_permission(p))
                                             return &po->auth;
                                          else
                                             return nullptr;
                                        },
                                        _control.get_global_properties().configuration.max_authority_depth,
                                        provided_keys,
                                        provided_permissions,
                                        checktime
                                      );

      flat_set<permission_level> permissions_to_satisfy;

      for( const auto& act : actions ) {
         bool special_case = false;

         if( act.account == sysio::chain::config::system_account_name ) {
            special_case = true;

            if( act.name == updateauth::get_name() ) {
               check_updateauth_authorization( act.data_as<updateauth>(), act.authorization );
            } else if( act.name == deleteauth::get_name() ) {
               check_deleteauth_authorization( act.data_as<deleteauth>(), act.authorization );
            } else if( act.name == linkauth::get_name() ) {
               check_linkauth_authorization( act.data_as<linkauth>(), act.authorization );
            } else if( act.name == unlinkauth::get_name() ) {
               check_unlinkauth_authorization( act.data_as<unlinkauth>(), act.authorization );
            } else if( act.name == retireacct::get_name() ) {
               check_retireacct_authorization( act.authorization );
            } else {
               special_case = false;
            }
         }

         account_name payer;
         for( size_t i = 0; i < act.authorization.size(); ++i ) {
            const auto& declared_auth = act.authorization[i];

            checktime();

            // Special case for explicit payer
            if ( declared_auth.permission == config::sysio_payer_name ) {
               SYS_ASSERT(payer.empty(), irrelevant_auth_exception, "Multiple payers specified for action");
               SYS_ASSERT(i == 0, irrelevant_auth_exception, "Explicit payer must be the first declared authorization");
               payer = declared_auth.actor;
               continue;
            }

            if( !special_case ) {
               auto min_permission_name = lookup_minimum_permission(declared_auth.actor, act.account, act.name);
               if( min_permission_name ) { // since special cases were already handled, it should only be false if the permission is sysio.any
                  // If the declared permission matches the minimum, it trivially satisfies — skip DB lookups and hierarchy walk
                  if( declared_auth.permission != *min_permission_name ) {
                     const auto& min_permission = get_permission({declared_auth.actor, *min_permission_name});
                     SYS_ASSERT( get_permission(declared_auth).satisfies( min_permission,
                                                                          _db.get_index<permission_index>().indices() ),
                                 irrelevant_auth_exception,
                                 "action declares irrelevant authority '{}'; minimum authority is {}",
                                 declared_auth, permission_level{min_permission.owner, min_permission.name} );
                  }
               }
            }

            if( satisfied_authorizations.find( declared_auth ) == satisfied_authorizations.end() ) {
               permissions_to_satisfy.emplace( declared_auth );
            }
         }
         if (!payer.empty()) {
            bool foundPayer = false;
            // verify payer is in satisfied_authorizations list by iterating over each entry and checking actor
            for (const auto& auth : act.authorization) {
               if (auth.actor == payer && auth.permission != config::sysio_payer_name) {
                  // found a match, break out of loop
                  foundPayer = true;
                  break;
               }
            }
            SYS_ASSERT( foundPayer, unsatisfied_authorization, "Payer authorization for {} not paired with matching auth", payer);
         }
      }

      // Now verify that all the declared authorizations are satisfied:

      // Although this can be made parallel (especially for input transactions) with the optimistic assumption that the
      // CPU limit is not reached, because of the CPU limit the protocol must officially specify a sequential algorithm
      // for checking the set of declared authorizations.
      // The permission_levels are traversed in ascending order, which is:
      // ascending order of the actor name with ties broken by ascending order of the permission name.
      for( const auto& p : permissions_to_satisfy ) {
         checktime();
         SYS_ASSERT( checker.satisfied( p ) || check_but_dont_fail, unsatisfied_authorization,
                     "transaction declares authority '{}', "
                     "but does not have signatures for it, "
                     "provided permissions {}, provided keys {}",
                     p,
                     to_limited_string(provided_permissions),
                     fc::json::to_limited_log_string(provided_keys)
                   );

      }

      if( !allow_unused_keys ) {
         SYS_ASSERT( checker.all_keys_used() || check_but_dont_fail, tx_irrelevant_sig,
                     "transaction bears irrelevant signatures from these keys: {}",
                     fc::json::to_limited_log_string(checker.unused_keys_view()) );
      }
   }

   void
   authorization_manager::check_authorization( account_name                         account,
                                               permission_name                      permission,
                                               const flat_set<public_key_type>&     provided_keys,
                                               const flat_set<permission_level>&    provided_permissions,
                                               const std::function<void()>&         _checktime,
                                               bool                                 allow_unused_keys
                                             )const
   {
      const auto& checktime = ( static_cast<bool>(_checktime) ? _checktime : _noop_checktime );

      auto checker = make_auth_checker( [&](const permission_level& p) -> const shared_authority* {
                                          if(const permission_object* po = find_permission(p))
                                             return &po->auth;
                                          else
                                             return nullptr;
                                        },
                                        _control.get_global_properties().configuration.max_authority_depth,
                                        provided_keys,
                                        provided_permissions,
                                        checktime
                                      );

      SYS_ASSERT( checker.satisfied({account, permission}), unsatisfied_authorization,
                  "permission '{}' was not satisfied, "
                  "provided permissions {}, provided keys {}",
                  permission_level{account, permission},
                  to_limited_string(provided_permissions),
                  fc::json::to_limited_log_string(provided_keys)
                );

      if( !allow_unused_keys ) {
         SYS_ASSERT( checker.all_keys_used(), tx_irrelevant_sig,
                     "irrelevant keys provided: {}",
                     fc::json::to_limited_log_string(checker.unused_keys_view()) );
      }
   }

   flat_set<public_key_type> authorization_manager::get_required_keys( const transaction& trx,
                                                                       const flat_set<public_key_type>& candidate_keys,
                                                                       const std::function<void()>& _checktime
                                                                     )const
   {
      const auto& checktime = ( static_cast<bool>(_checktime) ? _checktime : _noop_checktime );

      auto checker = make_auth_checker( [&](const permission_level& p) -> const shared_authority* {
                                          if(const permission_object* po = find_permission(p))
                                             return &po->auth;
                                          else
                                             return nullptr;
                                        },
                                        _control.get_global_properties().configuration.max_authority_depth,
                                        candidate_keys,
                                        {},
                                        checktime
                                      );

      // As in check_authorization, each distinct declared permission is evaluated once. The keys an evaluation marks
      // used depend only on the permission, so neither the order nor the other evaluations change the result.
      std::vector<permission_level> permissions_to_satisfy;

      // Only `trn.actions` is walked, matching consensus: transaction_context rejects a transaction that carries
      // context-free actions, and controller passes only `trn.actions` to check_authorization.
      for (const auto& act : trx.actions ) {
         // `sysio.payer` is a virtual marker, not a permission: no `permission_object` exists for
         // it and it carries no keys of its own. The key that authorizes a payer is the one on the
         // REAL permission the same actor must also declare on that action, which is collected on its
         // own iteration below.
         //
         // Checking `<payer>@active` instead, as this once did, diverges from consensus the moment
         // the paired permission is not `active`: a transaction the chain accepts under `owner` or a
         // linked custom permission was rejected here, so the signing tools that discover keys
         // through /v1/chain/get_required_keys could not sign it. It was masked whenever owner and
         // active shared a key.
         //
         // Skipping the marker outright, however, would let discovery succeed for pairings consensus
         // rejects -- `{alice, sysio.payer}, {bob, active}` would return bob's key for a transaction
         // no signature set can authorize, and a payer-only action would return an empty set that
         // reads as "nothing to sign". So the structural rules that give the marker meaning are
         // re-checked here, mirroring check_authorization's: position 0, at most one, and paired
         // with a real permission from the same actor ON THE SAME ACTION. They are deliberately
         // duplicated rather than shared with the consensus validators -- this function is not on
         // the apply path, and refactoring the consensus copies to serve it would put a
         // non-consensus caller in a position to change consensus behaviour.
         // Marker presence is tracked separately from the actor rather than using an empty
         // account_name as the sentinel. An empty actor is valid JSON and decodes to
         // account_name{}, so a `{"": sysio.payer}` entry would leave the sentinel looking unset
         // and skip the pairing check below. Consensus is not exposed to that -- it rejects the
         // empty actor earlier, in validate_referenced_accounts ("action's paying actor '' does
         // not exist") -- but this function never runs that pass.
         bool         has_payer = false;
         account_name payer;
         for (size_t i = 0; i < act.authorization.size(); ++i) {
            const auto& declared_auth = act.authorization[i];

            checktime();

            if (declared_auth.permission == config::sysio_payer_name) {
               SYS_ASSERT( !has_payer, irrelevant_auth_exception,
                           "Multiple payers specified for action" );
               SYS_ASSERT( i == 0, irrelevant_auth_exception,
                           "Explicit payer must be the first declared authorization" );
               has_payer = true;
               payer     = declared_auth.actor;
               continue;
            }

            permissions_to_satisfy.push_back(declared_auth);
         }

         if (has_payer) {
            const bool paired = std::ranges::any_of(act.authorization, [&](const auto& auth) {
               return auth.actor == payer && auth.permission != config::sysio_payer_name;
            });
            SYS_ASSERT( paired, unsatisfied_authorization,
                        "Payer authorization for {} not paired with matching auth", payer );
         }
      }

      std::ranges::sort(permissions_to_satisfy);
      permissions_to_satisfy.erase(std::ranges::unique(permissions_to_satisfy).begin(), permissions_to_satisfy.end());
      for (const permission_level& p : permissions_to_satisfy) {
         checktime();
         SYS_ASSERT( checker.satisfied(p), unsatisfied_authorization,
                     "transaction declares authority '{}', but does not have signatures for it.", p );
      }

      return checker.used_keys();
   }

} } /// namespace sysio::chain
