#pragma once

#include <sysio/chain/types.hpp>
#include <sysio/chain/permission_object.hpp>
#include <sysio/chain/snapshot.hpp>

#include <utility>
#include <functional>

namespace sysio { namespace chain {

   class controller;
   struct updateauth;
   struct deleteauth;
   struct linkauth;
   struct unlinkauth;

   class authorization_manager {
      public:
         using permission_id_type = permission_object::id_type;

         explicit authorization_manager(controller& c, chainbase::database& d);

         void add_indices();
         void initialize_database();
         size_t expected_snapshot_row_count() const;
         void add_to_snapshot( const snapshot_writer_ptr& snapshot, snapshot_written_row_counter& row_counter ) const;
         void read_from_snapshot( const snapshot_reader_ptr& snapshot, std::atomic_size_t& row_counter, boost::asio::io_context& ctx );

         const permission_object& create_permission( account_name account,
                                                     permission_name name,
                                                     permission_id_type parent,
                                                     const authority& auth,
                                                     bool is_trx_transient,
                                                     time_point initial_creation_time = time_point()
                                                   );

         const permission_object& create_permission( account_name account,
                                                     permission_name name,
                                                     permission_id_type parent,
                                                     authority&& auth,
                                                     bool is_trx_transient,
                                                     time_point initial_creation_time = time_point()
                                                   );

         void modify_permission( const permission_object& permission, const authority& auth, bool is_trx_transient );

         void remove_permission( const permission_object& permission, bool is_trx_transient );

         const permission_object*  find_permission( const permission_level& level )const;
         const permission_object&  get_permission( const permission_level& level )const;

         /**
          * @brief Find the lowest authority level required for @ref authorizer_account to authorize a message of the
          * specified type
          * @param authorizer_account The account authorizing the message
          * @param code_account The account which publishes the contract that handles the message
          * @param type The type of message
          */
         std::optional<permission_name> lookup_minimum_permission( account_name authorizer_account,
                                                                   scope_name code_account,
                                                                   action_name type
                                                                 )const;

         /**
          *  @brief Check authorizations of a vector of actions with provided keys, permission levels, and delay
          *
          *  @param actions - the actions to check authorization across
          *  @param provided_keys - the set of public keys which have authorized the transaction
          *  @param provided_permissions - the set of permissions which have authorized the transaction (empty permission name acts as wildcard)
          *  @param checktime - the function that can be called to track CPU usage and time during the process of checking authorization
          *  @param allow_unused_keys - true if method should not assert on unused keys
          */
         void
         check_authorization( const vector<action>&                actions,
                              const flat_set<public_key_type>&     provided_keys,
                              const flat_set<permission_level>&    provided_permissions = flat_set<permission_level>(),
                              const std::function<void()>&         checktime = std::function<void()>(),
                              bool                                 allow_unused_keys = false,
                              bool                                 check_but_dont_fail = false,
                              const flat_set<permission_level>&    satisfied_authorizations = flat_set<permission_level>()
                            )const;


         /**
          *  @brief Check authorizations of a permission with provided keys, permission levels, and delay
          *
          *  @param account - the account owner of the permission
          *  @param permission - the permission name to check for authorization
          *  @param provided_keys - a set of public keys
          *  @param provided_permissions - the set of permissions which can be considered satisfied (empty permission name acts as wildcard)
          *  @param checktime - the function that can be called to track CPU usage and time during the process of checking authorization
          *  @param allow_unused_keys - true if method does not require all keys to be used
          */
         void
         check_authorization( account_name                         account,
                              permission_name                      permission,
                              const flat_set<public_key_type>&     provided_keys,
                              const flat_set<permission_level>&    provided_permissions = flat_set<permission_level>(),
                              const std::function<void()>&         checktime = std::function<void()>(),
                              bool                                 allow_unused_keys = false
                            )const;

         /**
          *  @brief The keys among `candidate_keys` that satisfy the authorizations `trx` declares
          *
          *  Each distinct declared permission is evaluated once, however many actions declare it. The explicit payer
          *  rules are checked on each action.
          *
          *  @param trx - the transaction whose declared authorizations are evaluated
          *  @param candidate_keys - the keys that may be used
          *  @param checktime - called before each declared authorization is checked, before each permission is
          *                     evaluated, and during each evaluation; it throws to stop the evaluation
          *  @throws irrelevant_auth_exception when an action declares more than one payer or a payer that is not first
          *  @throws unsatisfied_authorization when a payer is not paired with a permission of the same actor on its
          *          action, or `candidate_keys` cannot satisfy a declared permission
          */
         flat_set<public_key_type> get_required_keys( const transaction& trx,
                                                      const flat_set<public_key_type>& candidate_keys,
                                                      const std::function<void()>& checktime = std::function<void()>()
                                                    )const;


         static std::function<void()> _noop_checktime;

      private:
         const controller&    _control;
         chainbase::database& _db;

         void             check_updateauth_authorization( const updateauth& update, const vector<permission_level>& auths )const;
         void             check_deleteauth_authorization( const deleteauth& del, const vector<permission_level>& auths )const;
         void             check_linkauth_authorization( const linkauth& link, const vector<permission_level>& auths )const;
         void             check_unlinkauth_authorization( const unlinkauth& unlink, const vector<permission_level>& auths )const;
         /// `retireacct` takes one authorization that satisfies its actor's `active`, whatever links the actor has.
         void             check_retireacct_authorization( const vector<permission_level>& auths )const;

         std::optional<permission_name> lookup_linked_permission( account_name authorizer_account,
                                                                  scope_name code_account,
                                                                  action_name type
                                                                )const;
   };

} } /// namespace sysio::chain
