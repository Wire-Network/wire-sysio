#pragma once

#include <sysio/chain/types.hpp>
#include <sysio/chain/webassembly/common.hpp>
#include <sysio/chain/webassembly/return_codes.hpp>
#include <fc/crypto/sha1.hpp>
#include <boost/hana/string.hpp>

namespace sysio { namespace chain {
class apply_context;
namespace webassembly {

   class interface {
      public:
         interface(apply_context& ctx) : context(ctx) {}

         inline apply_context& get_context() { return context; }
         inline const apply_context& get_context() const { return context; }

         /**
          * Allows a privileged smart contract, e.g. the system contract, to pre-activate a consensus protocol upgrade feature.
          *
          * @ingroup privileged
          * @param feature_digest - 256-bit digest representing the feature to pre-activate. Must be 32 bytes.
         */
         void preactivate_feature(span<const char> feature_digest);

         /**
          * Set the resource limits of an account.
          *
          * @ingroup privileged
          *
          * @param account - name of the account whose resource limit to be set.
          * @param ram_bytes - ram limit in absolute bytes.
          * @param net_weight - fractionally proportionate net limit of available resources based on (weight / total_weight_of_all_accounts).
          * @param cpu_weight - fractionally proportionate cpu limit of available resources based on (weight / total_weight_of_all_accounts).
         */
         void set_resource_limits(account_name account, int64_t ram_bytes, int64_t net_weight, int64_t cpu_weight);

         /**
          * Get the resource limits of an account. They are all zero for a retired account whose resources the
          * retireacct action released. Any contract may call it.
          *
          * @ingroup privileged
          *
          * @param account - name of the account whose resource limit to get.
          * @param[out] ram_bytes - output to hold retrieved ram limit in absolute bytes.
          * @param[out] net_weight - output to hold net weight.
          * @param[out] cpu_weight - output to hold cpu weight.
         */
         void get_resource_limits(account_name account, value_ptr<int64_t> ram_bytes, value_ptr<int64_t> net_weight,
                                  value_ptr<int64_t> cpu_weight) const;

          /**
           * Get the current wasm limits configuration.
           *
           * The structure of the parameters is as follows:
           *
           * - max_mutable_global_bytes
           * The maximum total size (in bytes) used for mutable globals.
           * i32 and f32 consume 4 bytes and i64 and f64 consume 8 bytes.
           * Const globals are not included in this count.
           *
           * - max_table_elements
           * The maximum number of elements of a table.
           *
           * - max_section_elements
           * The maximum number of elements in each section.
           *
           * - max_linear_memory_init
           * The size (in bytes) of the range of memory that may be initialized.
           * Data segments may use the range [0, max_linear_memory_init).
           *
           * - max_func_local_bytes
           * The maximum total size (in bytes) used by parameters and local variables in a function.
           *
           * - max_nested_structures
           * The maximum nesting depth of structured control instructions.
           * The function itself is included in this count.
           *
           * - max_symbol_bytes
           * The maximum size (in bytes) of names used for import and export.
           *
           * - max_module_bytes
           * The maximum total size (in bytes) of a wasm module.
           *
           * - max_code_bytes
           * The maximum size (in bytes) of each function body.
           *
           * - max_pages
           * The maximum number of 64 KiB pages of linear memory that a contract can use.
           * Enforced when an action is executed. The initial size of linear memory is also checked at setcode.
           *
           * - max_call_depth
           * The maximum number of functions that may be on the stack. Enforced when an action is executed.
           *
           * Any contract may call it.
           *
           * @ingroup privileged
           *
           * @param[out] packed_parameters the output for the parameters: the version, then the parameters. A short
           *    buffer receives the prefix.
           * @param max_version must be 0. Any other value aborts with wasm_config_unknown_version.
           *
           * @return the full size of the packed parameters.
         */
         uint32_t get_wasm_parameters_packed( span<char> packed_parameters, uint32_t max_version ) const;

         /**
           * Set the configuration for wasm limits.
           *
           * See get_wasm_parameters_packed documentation for more details on the structure of the packed_parameters.
           *
           * @ingroup privileged
           *
           * @param packed_parameters - a span containing the packed configuration to set. Trailing bytes abort.
         */
         void set_wasm_parameters_packed( span<const char> packed_parameters );

         /**
          * Proposes a producer schedule. An invalid schedule aborts.
          *
          * @ingroup privileged
          *
          * @param packed_producer_schedule - a packed vector of producer_authority. Trailing bytes abort.
         */
         void set_proposed_producers(span<const char> packed_producer_schedule);

         /**
          * Submits a finalizer set change.
          *
          *  // V0 format for packed finalizer_policy
          *  struct finalizer_authority {
          *     std::string              description;
          *     uint64_t                 weight = 0; // weight that this finalizer's vote has for meeting fthreshold
          *     std::vector<uint8_t>     public_key; // Affine little endian non-montgomery g1, cdt/abi_serializer has issues with std::array, size 96
          *  };
          *  struct finalizer_policy {
          *     uint64_t                          threshold = 0;
          *     std::vector<finalizer_authority>  finalizers;
          *  };
          *
          * Valid formats:
          * 0 : serialized finalizer_policy
          *
          * @ingroup privileged
          *
          * @param packed_finalizer_format - format of the finalizer_policy data blob. Any other value aborts.
          * @param packed_finalizer_policy - a serialized finalizer_policy object. Trailing bytes abort.
         */
         void set_finalizers(uint64_t packed_finalizer_format, span<const char> packed_finalizer_policy);

         /**
          * Retrieve the blockchain config parameters.
          * The input buffer is a packed sequence of parameter ids:
          * |varuint32:sequence_length | varuint32:parameter_id | ...
          * The output buffer is a packed sequence of parameter_id:parameter_value pairs, one for each id of the input
          * and in the same order:
          * |varuint32:sequence_length | varuint32:parameter_id | <various>:parameter_value | ...
          * Each parameter_value is packed as the type of its chain_config field. The output is valid input for
          * set_parameters_packed. Any contract may call it.
          *
          * @brief Retrieve the blockchain config parameters.
          * @ingroup privileged
          *
          * @param packed_parameter_ids - the input buffer with the format as described above. An unknown or repeated id
          *    and trailing bytes abort.
          * @param[out] packed_parameters - the output buffer with the format as described above. A short buffer
          *    receives the prefix.
          *
          * @return the full size of the packed parameters.
         */
         uint32_t get_parameters_packed( span<const char> packed_parameter_ids, span<char> packed_parameters) const;

         /**
          * Set the blockchain parameters.
          * It allows a system contract the ability to set parameters in a flexible manner.
          * The input buffer is a packed data stream which represents an encoded sequence of parameter_id:paramter_value pairs with the following format:
          * |varuint32:sequence_length | varuint32:parameter_id | <various>:parameter_value | ...
          * The encoding of parameter_values should be specific to the parameter being set.
          * Having duplicate parameter_ids encoded in the sequence should result in aborting the transaction context.
          * The presence of a parameter_id which is unknown OR which is known but tied to an unactivated consensus protocol
          * should result in aborting the transaction context.
          * There are no requirement for the ordering of items in the sequence.
          *
          * @brief Set the blockchain parameters in a flexible manner.
          * @ingroup privileged
          *
          * @param packed_parameters - buffer to hold the packed data with the format described above. Trailing bytes
          *                            abort.
         */
         void set_parameters_packed( span<const char> packed_parameters );

         /**
          * Check if an account is privileged. Any contract may call it.
          *
          * @ingroup privileged
          * @param account - name of the account to be checked.
          *
          * @retval true if the account is privileged
          * @retval false otherwise
         */
         bool is_privileged(account_name account) const;

         /**
          * Set the privileged status of an account.
          *
          * @ingroup privileged
          * @param account - name of the account that we want to give the privileged status.
          * @param is_priv - privileged status: 1 or 0. Any other value aborts.
         */
         void set_privileged(account_name account, bool is_priv);

         // softfloat api
         float _sysio_f32_add(float, float) const;
         float _sysio_f32_sub(float, float) const;
         float _sysio_f32_div(float, float) const;
         float _sysio_f32_mul(float, float) const;
         float _sysio_f32_min(float, float) const;
         float _sysio_f32_max(float, float) const;
         float _sysio_f32_copysign(float, float) const;
         float _sysio_f32_abs(float) const;
         float _sysio_f32_neg(float) const;
         float _sysio_f32_sqrt(float) const;
         float _sysio_f32_ceil(float) const;
         float _sysio_f32_floor(float) const;
         float _sysio_f32_trunc(float) const;
         float _sysio_f32_nearest(float) const;
         bool _sysio_f32_eq(float, float) const;
         bool _sysio_f32_ne(float, float) const;
         bool _sysio_f32_lt(float, float) const;
         bool _sysio_f32_le(float, float) const;
         bool _sysio_f32_gt(float, float) const;
         bool _sysio_f32_ge(float, float) const;
         double _sysio_f64_add(double, double) const;
         double _sysio_f64_sub(double, double) const;
         double _sysio_f64_div(double, double) const;
         double _sysio_f64_mul(double, double) const;
         double _sysio_f64_min(double, double) const;
         double _sysio_f64_max(double, double) const;
         double _sysio_f64_copysign(double, double) const;
         double _sysio_f64_abs(double) const;
         double _sysio_f64_neg(double) const;
         double _sysio_f64_sqrt(double) const;
         double _sysio_f64_ceil(double) const;
         double _sysio_f64_floor(double) const;
         double _sysio_f64_trunc(double) const;
         double _sysio_f64_nearest(double) const;
         bool _sysio_f64_eq(double, double) const;
         bool _sysio_f64_ne(double, double) const;
         bool _sysio_f64_lt(double, double) const;
         bool _sysio_f64_le(double, double) const;
         bool _sysio_f64_gt(double, double) const;
         bool _sysio_f64_ge(double, double) const;
         double _sysio_f32_promote(float) const;
         float _sysio_f64_demote(double) const;
         int32_t _sysio_f32_trunc_i32s(float) const;
         int32_t _sysio_f64_trunc_i32s(double) const;
         uint32_t _sysio_f32_trunc_i32u(float) const;
         uint32_t _sysio_f64_trunc_i32u(double) const;
         int64_t _sysio_f32_trunc_i64s(float) const;
         int64_t _sysio_f64_trunc_i64s(double) const;
         uint64_t _sysio_f32_trunc_i64u(float) const;
         uint64_t _sysio_f64_trunc_i64u(double) const;
         float _sysio_i32_to_f32(int32_t) const;
         float _sysio_i64_to_f32(int64_t) const;
         float _sysio_ui32_to_f32(uint32_t) const;
         float _sysio_ui64_to_f32(uint64_t) const;
         double _sysio_i32_to_f64(int32_t) const;
         double _sysio_i64_to_f64(int64_t) const;
         double _sysio_ui32_to_f64(uint32_t) const;
         double _sysio_ui64_to_f64(uint64_t) const;

         /**
          * Get the list of active producer names.
          *
          * @ingroup producer
          * @param[out] producers - output byte buffer receiving the 8-byte names of the current active producers. A
          *    short buffer receives the prefix.
          *
          * @return the bytes copied, `min(producers.size(), full size)`, or the full size of the names in bytes when
          *    the buffer is empty.
         */
         uint32_t get_active_producers(span<char> producers) const;

         /**
          * Tests a given public key with the recovered public key from digest and signature.
          *
          * @ingroup crypto
          * @param digest - digest of the message that was signed. Must be 32 bytes.
          * @param sig - signature. Trailing bytes abort, as does a variable-size component larger than
          *    config::max_signature_variable_size (sig_variable_size_limit_exception), or a signature larger than
          *    any whose variable-size component is within it (sig_variable_size_limit_exception, before unpacking).
          * @param pub - public key. Trailing bytes abort, as does a key larger than any that can equal a key
          *    recovered from such a signature (sig_variable_size_limit_exception, before unpacking).
         */
         void assert_recover_key(span<const char> digest, span<const char> sig, span<const char> pub) const;

         /**
          * Calculates the public key used for a given signature on a given digest.
          *
          * @ingroup crypto
          * @param digest - digest of the message that was signed. Must be 32 bytes.
          * @param sig - signature. Trailing bytes are a malformed signature and return -1, as does a variable-size
          *    component larger than config::max_signature_variable_size, or a signature larger than any whose
          *    variable-size component is within it, which is not unpacked.
          * @param[out] pub - output buffer for the packed public key. A short buffer receives the prefix.
          *
          * @return the full packed size of the public key, or -1 if no key could be recovered.
         */
         int32_t recover_key(span<const char> digest, span<const char> sig, span<char> pub) const;

         /**
          * Verify one detached Ed25519 signature over unchanged message bytes.
          * @param msg Raw message, at most config::max_ed25519_message_size bytes; may be empty. A longer message
          *        aborts.
          * @param sig Signature: must be 64 bytes, without an embedded public key.
          * @param pub Public key: must be 32 bytes.
          * @return return_code::success (0) for a valid signature, return_code::failure (-1) for an invalid signature
          *         or key.
          * @note A single size-limited verification bounds uninterrupted host work. The runtime enforces
          *       deadlines when WASM resumes; callers perform independent verifications in a WASM loop.
          * @ingroup crypto
          */
         int32_t ed25519_verify(span<const char> msg, span<const char> sig, span<const char> pub) const;

         /**
          * Tests if the sha256 hash generated from data matches the provided digest.
          *
          * @ingroup crypto
          * @param data - a span containing the data you want to hash.
          * @param hash_val - digest to compare to. Must be 32 bytes.
         */
         void assert_sha256(span<const char> data, span<const char> hash_val) const;

         /**
          * Tests if the sha1 hash generated from data matches the provided digest.
          *
          * @ingroup crypto
          * @param data - a span containing the data you want to hash.
          * @param hash_val - digest to compare to. Must be 20 bytes.
         */
         void assert_sha1(span<const char> data, span<const char> hash_val) const;

         /**
          * Tests if the sha512 hash generated from data matches the provided digest.
          *
          * @ingroup crypto
          * @param data - a span containing the data you want to hash.
          * @param hash_val - digest to compare to. Must be 64 bytes.
         */
         void assert_sha512(span<const char> data, span<const char> hash_val) const;

         /**
          * Tests if the ripemd160 hash generated from data matches the provided digest.
          *
          * @ingroup crypto
          * @param data - a span containing the data you want to hash.
          * @param hash_val - digest to compare to. Must be 20 bytes.
         */
         void assert_ripemd160(span<const char> data, span<const char> hash_val) const;

         /**
          * Hashes data using SHA256.
          *
          * @ingroup crypto
          * @param data - a span containing the data.
          * @param[out] hash_val - the resulting digest. Must be 32 bytes.
         */
         void sha256(span<const char> data, span<char> hash_val) const;

         /**
          * Hashes data using SHA1.
          *
          * @ingroup crypto
          * @param data - a span containing the data.
          * @param[out] hash_val - the resulting digest. Must be 20 bytes.
         */
         void sha1(span<const char> data, span<char> hash_val) const;

         /**
          * Hashes data using SHA512.
          *
          * @ingroup crypto
          * @param data - a span containing the data.
          * @param[out] hash_val - the resulting digest. Must be 64 bytes.
         */
         void sha512(span<const char> data, span<char> hash_val) const;

         /**
          * Hashes data using RIPEMD160.
          *
          * @ingroup crypto
          * @param data - a span containing the data.
          * @param[out] hash_val - the resulting digest. Must be 20 bytes.
         */
         void ripemd160(span<const char> data, span<char> hash_val) const;

         /**
          * Checks if a transaction is authorized by a provided set of keys and permissions.
          *
          * @ingroup permission
          * @param trx_data - serialized transaction. Trailing bytes, transaction extensions and context-free actions
          *                   abort. A delay is accepted: sysio.msig proposes delayed transactions.
          * @param pubkeys_data - serialized vector of provided public keys. Trailing bytes abort.
          * @param perms_data - serialized vector of provided permissions (empty permission name acts as wildcard).
          *                     Trailing bytes abort.
          *
          * @retval true if transaction is authorized.
          * @retval false otherwise, including when an action names a permission that does not exist.
         */
         bool check_transaction_authorization(span<const char> trx_data, span<const char> pubkeys_data, span<const char> perms_data) const;

         /**
          * Checks if a permission is authorized by a provided set of keys and permissions.
          *
          * @ingroup permission
          * @param account - the account owner of the permission.
          * @param permission - the name of the permission to check for authorization.
          * @param pubkeys_data - serialized vector of provided public keys. Trailing bytes abort.
          * @param perms_data - serialized vector of provided permissions (empty permission name acts as wildcard).
          *                     Trailing bytes abort.
          *
          * @retval true if permission is authorized.
          * @retval false otherwise.
         */
         bool check_permission_authorization(account_name account, permission_name permission, span<const char> pubkeys_data, span<const char> perms_data) const;

         /**
          * Look up the permission of an account with the smallest name >= the given permission name.
          *
          * @ingroup permission
          * @param account - the account to search.
          * @param permission - the lower bound permission name.
          * @param[out] buffer - output buffer for serialized permission_record
          *   (perm_name, parent_name, last_updated, authority).
          *
          * @retval -1 if no permission found for the given account.
          * @retval size of serialized data otherwise. Copies min(buffer.size(), data_size) bytes into buffer.
          */
         int32_t get_permission_lower_bound(account_name account, permission_name permission, span<char> buffer);

         /**
          * Verifies that an account exists in the set of provided auths on an action. Fails if not found.
          *
          * @ingroup authorization
          * @param account - the name of the account to be verified.
         */
         void require_auth(account_name account) const;

         /**
          * Verifies that an account with a specific permission exists in the set of provided auths on an action,
          *
          * @ingroup authorization
          * @param account - the name of the account to be verified.
          * @param permission - the name of the permission to be verified.
         */
         void require_auth2(account_name account, permission_name permission) const;

         /**
          * Test whether an account exists in the set of provided auths on an action.
          *
          * @ingroup authorization
          * @param account - name of the account to be tested.
          *
          * @retval true if the action has an auth with the account name.
          * @retval false otherwise.
         */
         bool has_auth(account_name account) const;

         /**
          * Add the specified account to set of accounts to be notified.
          *
          * @ingroup authorization
          * @param recipient - account to be notified. An account that does not exist aborts with
          *    action_validate_exception.
         */
         void require_recipient(account_name recipient);

         /**
          * Verifies that n is an existing account.
          *
          * @ingroup authorization
          * @param account - name of the account to check.
          *
          * @return true if the account exists.
          * @return false otherwise.
         */
         bool is_account(account_name account) const;

         /**
          * Retrieves the code hash for an account, if any.
          *
          * The result is the packed version of this struct:
          *
          * struct {
          *    varuint32 struct_version;
          *    uint64_t code_sequence;
          *    fc::sha256 code_hash;
          *    uint8_t vm_type;
          *    uint8_t vm_version;
          * } result;
          *
          * @ingroup authorization
          * @param account - name of the account to check.
          * @param struct_version - must be 0. Any other value aborts.
          * @param packed_result - receives the packed result. A short buffer receives the prefix.
          *
          * @return the full size of the packed result.
         */
         uint32_t get_code_hash(
            account_name account,
            uint32_t struct_version,
            vm::span<char> packed_result) const;

         /**
          * Returns the time in microseconds from 1970 of the current block.
          *
          * @ingroup system
          *
          * @return time in microseconds from 1970 of the current block.
         */
         uint64_t current_time() const;

         /**
          * Returns the current block number.
          *
          * @ingroup system
          *
          * @return current block number.
         */
         uint32_t get_block_num() const;

         /**
          * Check if specified protocol feature has been activated.
          *
          * @ingroup system
          * @param feature_digest - digest of the protocol feature. Must be 32 bytes.
          *
          * @retval true if the specified protocol feature has been activated.
          * @retval false otherwise.
         */
         bool is_feature_activated(span<const char> feature_digest) const;

         /**
          * Return the name of the account that sent the current inline action.
          *
          * @ingroup system
          * @return name of account that sent the current inline action (empty name if not called from inline action).
         */
         name get_sender() const;

        /**
         * Get the ram usage of an account
         *
         * @param account - name of the account whose ram usage to get.
         * @return number of bytes currently used by the account; 0 for a retired account whose resources the
         *         retireacct action released.
        */
        int64_t get_ram_usage(account_name account) const;

         /**
          * Aborts processing of this action with a message and unwinds all pending changes. The contract tests its own
          * condition first.
          *
          * @ingroup system
          * @param msg - string explaining the reason for failure, truncated to 1024 bytes.
          */
         void sysio_assert_message(span<const char> msg) const;

         /**
          * Aborts processing of this action with an error code and unwinds all pending changes. The code is made
          * available through the exception.
          *
          * @ingroup system
          * @param error_code - the error code. A reserved code aborts with restricted_error_code_exception instead.
         */
         void sysio_assert_code(uint64_t error_code) const;

         /**
          * This method will abort execution of wasm without failing the contract.
          *
          * @ingroup system
          * @param code - must be 0. Any other value aborts the action. The host gives the code no meaning.
         */
         void sysio_exit(int32_t code) const;

         /**
          * Copy up to length bytes of the current action data to the specified location.
          *
          * @ingroup action
          * @param memory - receives the action data. A short buffer receives the prefix.
          *
          * @return the bytes copied, `min(memory.size(), full size)`, or the full size of the action data when the
          *    buffer is empty.
         */
         uint32_t read_action_data(span<char> memory) const;

         /**
          * Get the length of the current action's data field. This method is useful for dynamically sized actions.
          *
          * @ingroup action
          * @return the length of the current action's data field
         */
         uint32_t action_data_size() const;

         /**
          * Get the current receiver of the action.
          *
          * @ingroup action
          * @return the name of the receiver
         */
         name current_receiver() const;

         /**
          * Sets a value (packed blob char array) to be included in the action receipt.
          *
          * @ingroup action
          * @param packed_blob - the packed blob
         */
         void set_action_return_value(span<const char> packed_blob);

         /**
          * Prints a std::format-style format string with packed arguments to the console. Nothing is parsed or
          * formatted unless the node runs with contracts_console; malformed content never aborts, it prints a marker.
          * The limits per call are in print_args.hpp.
          *
          * @ingroup console
          * @param fmt - the format string, in std::format syntax.
          * @param args - the arguments, each a one-byte print_arg_type tag followed by its value.
          */
         void print_fmt(span<const char> fmt, span<const char> args);

         // ---- KV Database API ----
         //
         // A state miss is returned and misuse throws. Calls that return a status return a kv_status: 0 ok, 1 end,
         // 2 no_row, 3 exists. Calls that return a size or a handle use -1 for none. Bad arguments, size limits and
         // the iterator limit throw.
         //
         // table_id is a table's namespace: the low 16 bits of DJB2 over the 8 big-endian bytes of name::raw. A
         // secondary index has its own table_id, from two chained passes over the table's name::raw and then the
         // index's (position + 1 for multi_index). The chain does not enforce uniqueness; CDT codegen checks within one
         // ABI. A value above 65535 throws kv_invalid_table_id.
         //
         // Keys are arbitrary non-empty byte sequences, compared as unsigned bytes with a shorter prefix first. An empty
         // key throws kv_empty_key on every call that takes a key, since no row can have one. A prefix or a seek is not
         // a key and may be empty. Index entries sort by sec_key, then pri_key. max_kv_key_size and
         // max_kv_secondary_key_size default to 256 bytes and max_kv_value_size to 256 KiB. Governance can raise the key
         // sizes to 512 bytes and the value size to 1 MiB. A key a call only looks up has no size limit.
         //
         // Reads copy into caller buffers. A zero-size buffer skips the copy and a short buffer truncates it. When a
         // row is found, the size reported is the field's full size either way, so a contract can size a buffer from
         // it. Offsets exist on value reads only: an offset at or past the end copies nothing.
         //
         // An output, a buffer or a size, may not overlap any other argument: the call aborts with wasm_exception
         // "pointers not allowed to alias". Inputs may overlap each other. Address 0 is an ordinary address.
         //
         // Writes apply to the executing contract's (`receiver`) tables. The RAM check is per action, for unprivileged
         // receivers, and a payer other than the receiver must authorize with sysio.payer. Payer 0 (the CDT
         // `same_payer` sentinel, name{}) keeps the current payer when the row exists and throws `invalid_table_payer`
         // when the call would create one. A payer change refunds the old payer in full and charges the new one in full.

         // ---- KV Database API -- Rows ----

         /**
          * Write a row in the executing contract's KV table.
          *
          * @param table_id - table namespace
          * @param payer - account to bill for RAM, or 0 to keep the current payer
          * @param key - the key bytes
          * @param value - the value bytes
          * @param mode - 0 upsert, 1 insert, 2 update
          * @return kv_status: ok; exists if mode is insert and the key is taken; no_row if mode is update and the key
          *   is free
          * @throws kv_invalid_mode if mode is not 0, 1 or 2
          */
         int32_t  kv_set(uint32_t table_id, uint64_t payer, span<const char> key, span<const char> value, uint32_t mode);

         /**
          * Erase a row from the executing contract's KV table. Its RAM is refunded to the row's current payer.
          *
          * @param table_id - table namespace
          * @param key - the key bytes to erase
          * @return kv_status: ok, or no_row if the key is free
          */
         int32_t  kv_erase(uint32_t table_id, span<const char> key);

         /**
          * Read a row's value by key from any contract's KV table.
          *
          * @param table_id - table namespace
          * @param code - account whose KV table to read from
          * @param key - the key bytes to look up
          * @param offset - byte offset within the value to start reading
          * @param value - destination buffer
          * @return the value's full size in bytes, or -1 if the key is free
          * @throws kv_empty_key if key is empty
          */
         int32_t  kv_get(uint32_t table_id, uint64_t code, span<const char> key, uint32_t offset, span<char> value);

         // ---- KV Database API -- Index Entries ----
         //
         // A secondary index holds (sec_key, pri_key) entries in a table namespace of its own. The executing contract
         // manages entries explicitly; the CDT table wrappers automate this.

         /**
          * Insert a secondary index entry mapping a secondary key to a primary key. Both keys must be non-empty.
          *
          * @param table_id - secondary index identifier
          * @param payer - account to bill for RAM
          * @param pri_key - primary key bytes this entry points to
          * @param sec_key - secondary key bytes (order-preserving encoded)
          * @return kv_status: ok, or exists if the (sec_key, pri_key) pair is taken
          */
         int32_t  kv_idx_store(uint32_t table_id, uint64_t payer, span<const char> pri_key, span<const char> sec_key);

         /**
          * Change a secondary index entry's key in place. All three keys must be non-empty.
          *
          * @param table_id - secondary index identifier
          * @param payer - account to bill for RAM, or 0 to keep the current payer
          * @param pri_key - primary key (unchanged)
          * @param old_sec_key - current secondary key to replace
          * @param new_sec_key - new secondary key value
          * @return kv_status: ok; no_row if the entry does not exist; exists if (new_sec_key, pri_key) is taken
          */
         int32_t  kv_idx_update(uint32_t table_id, uint64_t payer, span<const char> pri_key,
                                span<const char> old_sec_key, span<const char> new_sec_key);

         /**
          * Erase a secondary index entry. Its RAM is refunded to the entry's current payer. Both keys must be non-empty.
          *
          * @param table_id - secondary index identifier
          * @param pri_key - primary key associated with the entry
          * @param sec_key - secondary key to erase
          * @return kv_status: ok, or no_row if the entry does not exist
          */
         int32_t  kv_idx_erase(uint32_t table_id, span<const char> pri_key, span<const char> sec_key);

         // ---- KV Database API -- Primary Iterators ----
         //
         // An iterator's position is a key. Moves land on a row or at end, and return ok or end. Reads return the row
         // stored at the current key now, or no_row if there is none, so a row erased and stored again at that key
         // reads back. A move from a position with no row goes strictly past that key.
         //
         // A prefix bounds an iterator: moves past either edge of the prefix reach end. A seek below the prefix starts
         // from the prefix, and an empty seek is the first row. Moving back from end lands on the last row in the
         // prefix. Moving back from the first row goes to end.
         //
         // Up to config::max_kv_iterators (1024) live iterator handles are available per pool. A handle lasts for one
         // contract's execution: every open handle is released before the next notified contract runs, and inline
         // actions start with empty pools. Destroy handles with kv_it_destroy when no longer needed.

         /**
          * Create an iterator over keys matching a prefix and seek it. Allocates a handle whatever it lands on.
          *
          * @param table_id - table namespace
          * @param code - account whose KV table to iterate
          * @param prefix - key prefix bounding the iteration (may be empty for all keys)
          * @param seek - first key to land at or above (may be empty for the first row)
          * @return iterator handle
          * @throws kv_iterator_limit_exceeded if the iterator pool is exhausted
          */
         int32_t  kv_it_create(uint32_t table_id, uint64_t code, span<const char> prefix, span<const char> seek);

         /**
          * Move to the next key and read the row there.
          *
          * @param handle - iterator handle
          * @param key - destination for the key
          * @param value - destination for the value
          * @param key_size - [out] full key size, 0 at end
          * @param value_size - [out] full value size, 0 at end
          * @return kv_status: ok or end
          */
         int32_t  kv_it_next(int32_t handle, span<char> key, span<char> value,
                             value_ptr<uint32_t> key_size, value_ptr<uint32_t> value_size);

         /**
          * Move to the previous key and read the row there.
          *
          * @param handle - iterator handle
          * @param key - destination for the key
          * @param value - destination for the value
          * @param key_size - [out] full key size, 0 at end
          * @param value_size - [out] full value size, 0 at end
          * @return kv_status: ok or end
          */
         int32_t  kv_it_prev(int32_t handle, span<char> key, span<char> value,
                             value_ptr<uint32_t> key_size, value_ptr<uint32_t> value_size);

         /**
          * Move to the first key at or above `seek` and read the row there.
          *
          * @param handle - iterator handle
          * @param seek - key to seek to
          * @param key - destination for the key
          * @param value - destination for the value
          * @param key_size - [out] full key size, 0 at end
          * @param value_size - [out] full value size, 0 at end
          * @return kv_status: ok or end
          */
         int32_t  kv_it_lower_bound(int32_t handle, span<const char> seek, span<char> key, span<char> value,
                                    value_ptr<uint32_t> key_size, value_ptr<uint32_t> value_size);

         /**
          * Read the row stored at the iterator's current key.
          *
          * @param handle - iterator handle
          * @param offset - byte offset within the value to start reading
          * @param key - destination for the key
          * @param value - destination for the value
          * @param key_size - [out] full key size, 0 unless the status is ok
          * @param value_size - [out] full value size, 0 unless the status is ok
          * @return kv_status: ok; end; no_row if no row is stored at the current key
          */
         int32_t  kv_it_read(int32_t handle, uint32_t offset, span<char> key, span<char> value,
                             value_ptr<uint32_t> key_size, value_ptr<uint32_t> value_size);

         /**
          * Release an iterator handle back to the pool. -1 is not a handle and throws kv_invalid_iterator.
          *
          * @param handle - iterator handle from kv_it_create
          */
         void     kv_it_destroy(int32_t handle);

         // ---- KV Database API -- Secondary Iterators ----
         //
         // These work as the primary iterators do, over index entries in (sec_key, pri_key) order. Prefix and seek apply
         // to sec_key. A position is the (sec_key, pri_key) pair.

         /**
          * Create an iterator over index entries whose secondary key matches a prefix, and seek it. Allocates a handle
          * whatever it lands on.
          *
          * @param table_id - secondary index identifier
          * @param code - account whose indices to iterate
          * @param prefix - secondary key prefix bounding the iteration (may be empty for all entries)
          * @param seek - first secondary key to land at or above (may be empty for the first entry)
          * @return secondary iterator handle
          * @throws kv_iterator_limit_exceeded if the iterator pool is exhausted
          */
         int32_t  kv_idx_create(uint32_t table_id, uint64_t code, span<const char> prefix, span<const char> seek);

         /**
          * Move to the next entry and read it.
          *
          * @param handle - secondary iterator handle
          * @param sec_key - destination for the secondary key
          * @param pri_key - destination for the primary key
          * @param sec_size - [out] full secondary key size, 0 at end
          * @param pri_size - [out] full primary key size, 0 at end
          * @return kv_status: ok or end
          */
         int32_t  kv_idx_next(int32_t handle, span<char> sec_key, span<char> pri_key,
                              value_ptr<uint32_t> sec_size, value_ptr<uint32_t> pri_size);

         /**
          * Move to the previous entry and read it.
          *
          * @param handle - secondary iterator handle
          * @param sec_key - destination for the secondary key
          * @param pri_key - destination for the primary key
          * @param sec_size - [out] full secondary key size, 0 at end
          * @param pri_size - [out] full primary key size, 0 at end
          * @return kv_status: ok or end
          */
         int32_t  kv_idx_prev(int32_t handle, span<char> sec_key, span<char> pri_key,
                              value_ptr<uint32_t> sec_size, value_ptr<uint32_t> pri_size);

         /**
          * Move to the first entry whose secondary key is at or above `seek`, and read it.
          *
          * @param handle - secondary iterator handle
          * @param seek - secondary key to seek to
          * @param sec_key - destination for the secondary key
          * @param pri_key - destination for the primary key
          * @param sec_size - [out] full secondary key size, 0 at end
          * @param pri_size - [out] full primary key size, 0 at end
          * @return kv_status: ok or end
          */
         int32_t  kv_idx_lower_bound(int32_t handle, span<const char> seek, span<char> sec_key, span<char> pri_key,
                                     value_ptr<uint32_t> sec_size, value_ptr<uint32_t> pri_size);

         /**
          * Read the entry stored at the iterator's current position.
          *
          * @param handle - secondary iterator handle
          * @param sec_key - destination for the secondary key
          * @param pri_key - destination for the primary key
          * @param sec_size - [out] full secondary key size, 0 unless the status is ok
          * @param pri_size - [out] full primary key size, 0 unless the status is ok
          * @return kv_status: ok; end; no_row if no entry is stored at the current position
          */
         int32_t  kv_idx_read(int32_t handle, span<char> sec_key, span<char> pri_key,
                              value_ptr<uint32_t> sec_size, value_ptr<uint32_t> pri_size);

         /**
          * Release a secondary iterator handle back to the pool. -1 is not a handle and throws kv_invalid_iterator.
          *
          * @param handle - secondary iterator handle from kv_idx_create or kv_idx_find
          */
         void     kv_idx_destroy(int32_t handle);

         /**
          * Find an exact secondary key match and return an iterator on the first entry with that key.
          *
          * @param table_id - secondary index identifier
          * @param code - account whose indices to search
          * @param prefix - secondary key prefix bounding the iterator's later moves
          * @param sec_key - secondary key to find, prefix included
          * @return secondary iterator handle, or -1 with no handle allocated if no entry has that key
          * @throws kv_empty_key if sec_key is empty
          * @throws kv_key_outside_prefix if sec_key does not start with prefix
          */
         int32_t  kv_idx_find(uint32_t table_id, uint64_t code, span<const char> prefix, span<const char> sec_key);

         // memory api
         void* memcpy(memcpy_params) const;
         void* memmove(memcpy_params) const;
         void* memset(memset_params) const;

         /**
          * Send an inline action in the context of the parent transaction of this operation.
          *
          * @ingroup transaction
          * @param data - the inline action to be sent, at most max_inline_action_size bytes. Trailing bytes abort.
         */
         void send_inline(span<const char> data);

         /**
          * Access a copy of the currently executing transaction.
          *
          * @ingroup transaction
          * @param[out] data - receives the packed transaction. A short buffer receives the prefix.
          *
          * @return the bytes copied, `min(data.size(), full size)`, or the full packed size of the transaction when the
          *    buffer is empty.
         */
         uint32_t read_transaction(span<char> data) const;

         /**
          * Retrieve the indicated action from the active transaction.
          *
          * @ingroup transaction
          *
          * @param index - the index of the requested action.
          * @param[out] buffer - receives the packed action. A short buffer receives the prefix.
          *
          * @return the full packed size of the action, or -1 if the transaction has no action at index.
         */
         int32_t get_action(uint32_t index, span<char> buffer) const;

         /**
          * Host function for addition on the elliptic curve alt_bn128
          *
          * @ingroup crypto
          * @param op1 - the first operand G1 point. Must be 64 bytes.
          * @param op2 - the second operand G1 point. Must be 64 bytes.
          * @param[out] result - the result op1 + op2. Must be 64 bytes.
          * @return -1 if an operand is not a valid point, 0 otherwise
         */
         int32_t alt_bn128_add(span<const char> op1, span<const char> op2, span<char> result) const;

         /**
          * Host function for scalar multiplication on the elliptic curve alt_bn128
          *
          * @ingroup crypto
          * @param g1_point - the G1 point. Must be 64 bytes.
          * @param scalar   - the scalar. Must be 32 bytes.
          * @param[out] result - g1 * scalar. Must be 64 bytes.
          * @return -1 if the point is not valid, 0 otherwise
         */
         int32_t alt_bn128_mul(span<const char> g1_point, span<const char> scalar, span<char> result) const;

         /**
          * Host function for optimal ate pairing check on the elliptic curve alt_bn128
          *
          * @ingroup crypto
          * @param g1_g2_pairs - pairs of G1,G2 points, (2 * 32 bytes) + (2 * 64 bytes) each. The size must be a
          *    multiple of 192 bytes.
          * @return 0 if the product of the pairings is one, which it is for no pairs; 1 if it is not; -1 if a point is
          *    not valid
         */
         int32_t alt_bn128_pair(span<const char> g1_g2_pairs) const;

         /**
          * Big integer modular exponentiation
          *
          * <BASE> <EXPONENT> <MODULUS>
          * returns an output (BASE**EXPONENT) % MODULUS as a byte array with the same length as the modulus
          *
          * @ingroup crypto
          * @param base        - BASE, at most config::max_mod_exp_operand_size bytes; larger aborts.
          * @param exp         - EXPONENT.
          * @param modulus     - MODULUS, at most config::max_mod_exp_operand_size bytes; larger aborts.
          * @param[out] out    - the result (BASE**EXPONENT) % MODULUS. A size other than the size of modulus aborts.
          * @return              -1 for an empty modulus, 0 otherwise
          * @note The computation calls checktime between steps, so the transaction deadline bounds the exponent.
         */
         int32_t mod_exp(span<const char> base, span<const char> exp, span<const char> modulus, span<char> out) const;

         /**
          * BLAKE2 compression function `F`
          * https://eips.ethereum.org/EIPS/eip-152
          * Precompiled contract which implements the compression function F used in the BLAKE2 cryptographic hashing algorithm.
          *
          * @ingroup crypto
          * @param rounds        - the number of rounds
          * @param state         - the state vector - 8 unsigned 64-bit little-endian words. Must be 64 bytes.
          * @param message       - the message block vector - 16 unsigned 64-bit little-endian words. Must be 128 bytes.
          * @param t0_offset     - offset counter - unsigned 64-bit little-endian word. Must be 8 bytes.
          * @param t1_offset     - offset counter - unsigned 64-bit little-endian word. Must be 8 bytes.
          * @param final         - the final block indicator flag: 1 or 0. Any other value aborts.
          * @param[out] result   - the result. Must be 64 bytes.
         */
         void blake2_f( uint32_t rounds, span<const char> state, span<const char> message, span<const char> t0_offset, span<const char> t1_offset, bool final, span<char> result) const;

         /**
          * BLAKE2b-256 hash
          *
          * @ingroup crypto
          * @param data    - the input bytes to hash
          * @param result  - the digest. Must be 32 bytes.
          */
         void blake2b_256( span<const char> data, span<char> result ) const;

         /**
          * Hashes data using SHA3.
          *
          * @ingroup crypto
          * @param data - the data.
          * @param[out] hash_val - the resulting digest. Must be 32 bytes.
          * @param keccak - use keccak version: 1 or 0. Any other value aborts.
         */
         void sha3( span<const char> data, span<char> hash_val, bool keccak) const;

         /**
          * Calculates the uncompressed public key used for a given signature on a given digest.
          *
          * @ingroup crypto
          * @param digest - digest of the message that was signed. Must be 32 bytes.
          * @param signature - the recovery byte, 27 to 30 or the same plus 4, then r and s, 32 bytes big-endian each.
          *    Must be 65 bytes.
          * @param[out] pub - the uncompressed public key: 0x04, then x and y. Must be 65 bytes.
          *
          * @return -1 if no key could be recovered, 0 otherwise.
         */
         int32_t k1_recover( span<const char> digest, span<const char> signature, span<char> pub) const;

         // ---- BLS12-381 ----
         //
         // A point is valid if its coordinates are canonical (below the field prime) and it lies on its curve. All
         // zeros is the point at infinity. Only bls_pairing also requires a point to be in the prime-order subgroup.

         /**
          * Host function for G1 addition on the elliptic curve bls12-381
          *
          * @ingroup crypto
          * @param op1 - a span containing the affine coordinates of the first operand G1 point - 96 bytes little-endian.
          * @param op2 - a span containing the affine coordinates of the second operand G1 point - 96 bytes little-endian.
          * @param[out] result - the result op1 + op2 - affine coordinates 96 bytes little-endian.
          * @return -1 if an operand is not a valid point, 0 otherwise. Wrong sizes abort.
         */
         int32_t bls_g1_add(span<const char> op1, span<const char> op2, span<char> result) const;

         /**
          * Host function for G2 addition on the elliptic curve bls12-381
          *
          * @ingroup crypto
          * @param op1 - a span containing the affine coordinates of the first operand G2 point - 192 bytes little-endian.
          * @param op2 - a span containing the affine coordinates of the second operand G2 point - 192 bytes little-endian.
          * @param[out] result - the result op1 + op2 - affine coordinates 192 bytes little-endian.
          * @return -1 if an operand is not a valid point, 0 otherwise. Wrong sizes abort.
         */
         int32_t bls_g2_add(span<const char> op1, span<const char> op2, span<char> result) const;

         /**
          * Host function for G1 weighted sum on the elliptic curve bls12-381
          *
          * @ingroup crypto
          * @param points - a list of n >= 1 G1 points (P0, P1, P2... Pn) - affine coordinates 96*n bytes little-endian.
          * @param scalars - a list of n 32 byte scalars (s0, s1, s2... sn) - 32*n bytes little-endian.
          * @param[out] result - the result s0 * P0 + s1 * P1 + ... + sn * Pn. - affine coordinates 96 bytes little-endian.
          * @return -1 if a point is not valid, 0 otherwise. Sizes that do not describe n >= 1 elements abort.
         */
         int32_t bls_g1_weighted_sum(span<const char> points, span<const char> scalars, span<char> result) const;

         /**
          * Host function for G2 weighted sum on the elliptic curve bls12-381
          *
          * @ingroup crypto
          * @param points - a list of n >= 1 G2 points (P0, P1, P2... Pn) - affine coordinates 192*n bytes little-endian.
          * @param scalars - a list of n 32 byte scalars (s0, s1, s2... sn) - 32*n bytes little-endian.
          * @param[out] result - the result s0 * P0 + s1 * P1 + ... + sn * Pn - affine coordinates 192 bytes little-endian.
          * @return -1 if a point is not valid, 0 otherwise. Sizes that do not describe n >= 1 elements abort.
         */
         int32_t bls_g2_weighted_sum(span<const char> points, span<const char> scalars, span<char> result) const;

         /**
          * Host function to calculate the pairing of (G1, G2) pairs on the elliptic curve bls12-381
          *
          * @ingroup crypto
          * @param g1_points - a list of n >= 1 G1 points (P0, P1, P2... Pn) - affine coordinates 96*n bytes little-endian.
          * @param g2_points - a list of n G2 points (P0, P1, P2... Pn) - affine coordinates 192*n bytes little-endian.
          * @param[out] result - the result e(g1_0, g2_0) * e(g1_1, g2_1) * ... * e(g1_n, g2_n) - 576 bytes little-endian.
          * @return -1 if a point is not valid or not in its prime-order subgroup, 0 otherwise. Sizes that do not
          *    describe n >= 1 pairs abort.
         */
         int32_t bls_pairing(span<const char> g1_points, span<const char> g2_points, span<char> result) const;

         /**
          * Host function for mapping fp to G1 on the elliptic curve bls12-381
          *
          * @ingroup crypto
          * @param e - a span containing the field element fp to be mapped - 48 bytes little-endian.
          * @param[out] result - the resulting element in G1 - affine coordinates 96 bytes little-endian.
          * @return -1 if an input is not a valid field element, 0 otherwise. Wrong sizes abort.
         */
         int32_t bls_g1_map(span<const char> e, span<char> result) const;

         /**
          * Host function for mapping fp2 to G2 on the elliptic curve bls12-381
          *
          * @ingroup crypto
          * @param e - a span containing the field element fp2 to be mapped - 96 bytes little-endian.
          * @param[out] result - the resulting element in G2 - affine coordinates 192 bytes little-endian.
          * @return -1 if an input is not a valid field element, 0 otherwise. Wrong sizes abort.
         */
         int32_t bls_g2_map(span<const char> e, span<char> result) const;

         /**
          * Host function for modular reduction of 64 bytes wide scalar to a field element (fp, 48 bytes) of the elliptic curve bls12-381
          *
          * @ingroup crypto
          * @param s - the 64 bytes little-endian wide scalar to be reduced. Must be 64 bytes.
          * @param[out] result - the resulting field element fp - 48 bytes little-endian. Must be 48 bytes.
         */
         void bls_fp_mod(span<const char> s, span<char> result) const;

         /**
          * Host function for multiplication of field elements (fp, 48 bytes) of the elliptic curve bls12-381
          *
          * @ingroup crypto
          * @param op1 - a span containing the first operand fp point - 48 bytes little-endian.
          * @param op2 - a span containing the second operand fp point - 48 bytes little-endian.
          * @param[out] result - the result op1 * op2 - 48 bytes little-endian.
          * @return -1 if an input is not a valid field element, 0 otherwise. Wrong sizes abort.
         */
         int32_t bls_fp_mul(span<const char> op1, span<const char> op2, span<char> result) const;

         /**
          * Host function for exponentiation of field elements (fp, 48 bytes) of the elliptic curve bls12-381
          *
          * @ingroup crypto
          * @param base - a span containing the base fp point - 48 bytes little-endian.
          * @param exp - a span containing the 64 bytes little-endian wide scalar as exponent.
          * @param[out] result - the result of base to the power of exp - 48 bytes little-endian.
          * @return -1 if an input is not a valid field element, 0 otherwise. Wrong sizes abort.
         */
         int32_t bls_fp_exp(span<const char> base, span<const char> exp, span<char> result) const;

      private:
         apply_context& context;
   };

}}} // ns sysio::chain::webassembly
