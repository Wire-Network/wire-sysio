#pragma once

#include <sysio/asset.hpp>
#include <sysio/sysio.hpp>
#include <sysio/kv_table.hpp>
#include <sysio/kv_global.hpp>
#include <sysio/binary_extension.hpp>
#include <sysio/crypto.hpp>
#include <sysio/privileged.hpp>
#include <sysio/slug_name.hpp>
#include <sysio/producer_schedule.hpp>
#include <sysio/system.hpp>
#include <sysio/time.hpp>
#include <sysio/instant_finality.hpp>

#include <sysio.system/emissions.hpp>
#include <sysio.system/native.hpp>
#include <sysio.system/producer_rank.hpp>
#include <sysio.system/snapshot_attest.hpp>

#include <limits>
#include <optional>
#include <string>
#include <type_traits>

namespace sysiosystem {

   using sysio::asset;
   using sysio::binary_extension;
   using sysio::block_timestamp;
   using sysio::check;
   using sysio::const_mem_fun;
   using sysio::datastream;
   using sysio::name;
   using sysio::kv::same_payer;
   using sysio::symbol;
   using sysio::symbol_code;
   using sysio::time_point;
   using sysio::time_point_sec;
   using sysio::unsigned_int;

   template<typename E, typename F>
   static inline auto has_field( F flags, E field )
   -> std::enable_if_t< std::is_integral_v<F> && std::is_unsigned_v<F> &&
                        std::is_enum_v<E> && std::is_same_v< F, std::underlying_type_t<E> >, bool>
   {
      return ( (flags & static_cast<F>(field)) != 0 );
   }

   template<typename E, typename F>
   static inline auto set_field( F flags, E field, bool value = true )
   -> std::enable_if_t< std::is_integral_v<F> && std::is_unsigned_v<F> &&
                        std::is_enum_v<E> && std::is_same_v< F, std::underlying_type_t<E> >, F >
   {
      if( value )
         return ( flags | static_cast<F>(field) );
      else
         return ( flags & ~static_cast<F>(field) );
   }


   static constexpr size_t   max_producers         = 21;
   /// Minimum number of producers -- and, in lock-step, finalizers -- that
   /// update_ranked_producers will ever publish. Savanna's finality threshold
   /// is (N*2)/3 + 1, so remaining live with at least one faulty finalizer
   /// requires N >= 4 (N=4 -> threshold 3 tolerates 1 fault; N=3 -> threshold 3
   /// tolerates 0). When fewer producers than this are collateral-eligible the
   /// last good schedule is retained rather than concentrating consensus onto
   /// too few nodes. Raising it trades more aggressive removal of ineligible
   /// producers for a stronger anti-concentration floor.
   static constexpr size_t   min_schedule_size     = 4;
   /// Ceiling on rows a rank walk may EXAMINE before giving up on finding more.
   ///
   /// The demoted tier already bounds these walks: a row that cannot be scheduled scores into it
   /// and sorts last. This is the belt to that pair of braces -- producer admission is collateral
   /// gated, but historical rows remain, so a walk that runs inline in `onblock` or in the epoch
   /// payout should never depend for its CPU cost on a predicate holding. Generous enough that it
   /// binds only when something has already gone wrong: the schedule needs `max_producers` matches
   /// and the payout `standby_end_rank`, both far below it.
   ///
   /// Stopping early is SAFE for pay because of the no-forfeiture rule: a row the walk never
   /// reaches is neither paid nor reset, exactly like an unpayable one, so its blocks carry to the
   /// next payout rather than being lost.
   static constexpr uint32_t max_rank_walk_rows     = 500;
   /// RAM moved from sysio's pool to a collateral-backed producer when `regproducer` first creates its row.
   /// sysio sponsors a few permissions and links per account (auth_sponsor.hpp); this covers what producers add
   /// beyond that: extra `owner`/`active` keys, the `regpeerkey` and `limitauthchg` rows, links past the cap and
   /// WebAuthn or BLS key bytes. Granted once: producer rows are never erased. A multiple of `newaccount_ram`, so
   /// it is exact at every sysio.roa byte price.
   static constexpr uint64_t regproducer_ram        = 4 * newaccount_ram;

   static constexpr uint32_t seconds_per_year      = 52 * 7 * 24 * 3600;
   static constexpr uint32_t seconds_per_day       = 24 * 3600;
   static constexpr uint32_t seconds_per_hour      = 3600;
   static constexpr int64_t  useconds_per_year     = int64_t(seconds_per_year) * 1000'000ll;
   static constexpr int64_t  useconds_per_day      = int64_t(seconds_per_day) * 1000'000ll;
   static constexpr int64_t  useconds_per_hour     = int64_t(seconds_per_hour) * 1000'000ll;
   static constexpr uint32_t blocks_per_day        = 2 * seconds_per_day; // half seconds per day
   static constexpr uint32_t blocks_per_round      = 12; // sysio::chain::config::producer_repetitions

   // All fields (including max_action_return_value_size, KV limits) are now
   // in the base sysio::blockchain_parameters struct.
   using blockchain_parameters_t = sysio::blockchain_parameters;

   /// Chain-wide RAM supply on top of the blockchain parameters. Only `setram` and `setparams` write it.
   struct [[sysio::table("global"), sysio::contract("sysio.system")]] sysio_global_state : sysio::blockchain_parameters {
      uint64_t free_ram()const { return max_ram_size - total_ram_bytes_reserved; }

      /// RAM supply; `setram` only increases it.
      uint64_t             max_ram_size = 64ll*1024 * 1024 * 1024;
      /// RAM reserved against `max_ram_size`.
      uint64_t             total_ram_bytes_reserved = 0;

      // explicit serialization macro is not necessary, used here only to improve compilation time
      SYSLIB_SERIALIZE_DERIVED( sysio_global_state, sysio::blockchain_parameters,
                                (max_ram_size)(total_ram_bytes_reserved) )
   };

   /// Producer round and ranking state that `onblock` and the producer actions maintain, kept out
   /// of `global` so a round boundary or a schedule rebuild never rewrites the blockchain
   /// parameters.
   struct [[sysio::table("prodstate"), sysio::contract("sysio.system")]] producer_runtime_state {
      /// Block time of the last schedule rebuild; `onblock` rebuilds at most once per 120 slots.
      block_timestamp      last_producer_schedule_update{};
      /// Size of the schedule the last successful proposal carried.
      uint16_t             last_producer_schedule_size = 0;

      /// Producer of the previous block -- the cursor `onblock` walks to attribute a MISSED round:
      /// the producers sitting between this one and the current block's producer in the active
      /// schedule produced nothing in their slot. Whether that walk is meaningful is decided by
      /// comparing the live schedule against the `prodsched` snapshot, since CDT exposes no
      /// schedule version.
      name                 last_producer;

      /// Rescore cursor. A weight change (`setscorecfg`) or a `req_prod_collat` change
      /// invalidates every stored `rank_score`, and the producers table can retain a large number
      /// of historical rows. Rather than a mass rewrite, `rescore_pending` is set and `onblock`
      /// drains `rescore_cursor` a bounded number of rows per schedule-rebuild tick.
      /// The cursor walks PRIMARY-key order: rescoring mutates the secondary key, so walking
      /// `prodrank` would revisit or skip rows.
      uint64_t             rescore_cursor = 0;
      /// True while a rescore sweep is in progress. A change landing mid-sweep restarts the
      /// cursor from 0 under the same flag; there is nothing to count.
      bool                 rescore_pending = false;

      /// Block height at which `last_producer`'s current round began.
      ///
      /// Every block between that height and the height of the next producer's first block belongs
      /// to `last_producer` by construction -- a round is a contiguous run of slots held by one
      /// producer -- so the difference IS the block count it delivered, with no per-block counter
      /// and no work on the 11-of-12 blocks that do not change producer.
      uint32_t             round_start_block = 0;

      /// The last `producer_info::registration_seq` assigned, 0 before the first. Only increases.
      ///
      /// DECLARED LAST, matching the tail of SYSLIB_SERIALIZE below. The ABI is generated from the
      /// declarations while the wasm serializes in macro order, so a field inserted anywhere but
      /// the end makes the two disagree silently.
      uint64_t             last_registration_seq = 0;

      SYSLIB_SERIALIZE( producer_runtime_state,
                        (last_producer_schedule_update)(last_producer_schedule_size)
                        (last_producer)
                        (rescore_cursor)(rescore_pending)
                        (round_start_block)
                        (last_registration_seq) )
   };

   inline sysio::block_signing_authority convert_to_block_signing_authority( const sysio::public_key& producer_key ) {
      return sysio::block_signing_authority_v0{ .threshold = 1, .keys = {{producer_key, 1}} };
   }

   struct producer_key_t {
      uint64_t owner;
      SYSLIB_SERIALIZE(producer_key_t, (owner))
   };

   // Defines `producer_info` structure to be stored in `producer_info` table, added after version 1.0
   struct [[sysio::table("producers"), sysio::contract("sysio.system")]] producer_info {
      name                                                     owner;
      sysio::public_key                                        producer_key; /// a packed public key object
      /// Packed ordering key: producer_tier in the high bits, inverted composite score, then
      /// registration order; see `producer_rank::pack`. NOT a rank -- `rank` is position in the
      /// "prodrank" index among schedulable producers, derived by iteration. Defaults to the demoted
      /// tier's worst score so a registered but never-scored row can never outrank a scored one.
      uint64_t                                                 rank_score = producer_rank::unscored();
      bool                                                     is_active = true;
      std::string                                              url;
      /// Blocks counted and not yet paid -- the ONE pay input. `payepoch` credits every block at
      /// the period's per-block rate and zeroes the count of every producer it pays; a block the
      /// producer's slot did not deliver is simply never counted, so its pay stays in the treasury.
      /// At most one round per rotation is counted; see `last_paid_round`.
      /// The count SURVIVES a park, a demotion, a lost key, or a termination: a producer that is not
      /// schedulable at a payepoch is neither paid nor reset, and whatever was counted is paid at the
      /// first payepoch where it is schedulable again (never, for a slashed one).
      uint32_t                                                 unpaid_blocks = 0;
      time_point                                               last_claim_time;
      /// Schedule-order key: `update_ranked_producers` sorts a new set of scheduled producers by
      /// ascending location, then name, and leaves a running set's order alone. Rank, not location,
      /// selects who is scheduled.
      uint16_t                                                 location = 0;
      sysio::block_signing_authority                           producer_authority; // added in version 1.9.0
      /// Rounds this producer was scheduled for and did not SERVE, consecutively -- a round is
      /// served at prodscorecfg's `min_blocks_per_round` or better, so a round that delivered some
      /// but too few blocks counts here exactly as an empty one does. Reset to 0 by serving a
      /// round. At max_consecutive_missed_rounds it sets `is_demoted`; see producer_rank.hpp.
      uint32_t                                                 consecutive_missed_rounds = 0;
      /// Demoted to standby for unserved rounds. Categorical -- no score overcomes it. Cleared by
      /// serving a round while still scheduled, or by `regproducer` ONCE the schedule has dropped
      /// the producer -- `regproducer` is refused as a pardon while it still holds a slot.
      bool                                                     is_demoted = false;
      /// Snapshot attestations credited this pay period; reset alongside the block counters.
      uint32_t                                                 snapshot_attestations = 0;
      /// The pay period `snapshot_attestations` was earned in; `compute` ignores the count when
      /// this is not the current one. Staleness decided at READ time, so no exit from the pay walk
      /// has to consume the credit.
      ///
      /// Inert until T5 is initialised: `current_pay_period` is 0 before then, so every stamp
      /// matches. Bounded -- there is no pay pre-T5, and the snapshot factor saturates.
      uint32_t                                                 snapshot_period = 0;
      /// The round (block slot / 12) whose blocks `onblock` last counted toward `unpaid_blocks`, 0
      /// for never. It counts one round per rotation (round / schedule size), so a schedule switch
      /// that hands a producer a second round in one rotation does not pay it twice. Rotations use
      /// the current size, so a size change, rare once the schedule reaches 21, can count a round
      /// more or less.
      uint32_t                                                 last_paid_round = 0;
      /// Seniority in seconds. Each round `onblock` counts toward pay credits the scheduled time
      /// since the previously counted one (`last_paid_round`), at most one rotation (schedule size
      /// times one round): a day in the schedule is a day of seniority at any size, no rotation is
      /// credited twice, and the round index comes from this producer's own block, so a late
      /// successor costs nothing. An unserved round still subtracts prodscorecfg's
      /// `miss_penalty_sec`, floored at 0, on top of the credit it took when pay counted it. Kept
      /// through park, standby and demotion; accrues only while `registration_seq` is assigned;
      /// reset to 0 when the operator is terminated or slashed. Scored in whole hours.
      uint64_t                                                 service_sec = 0;
      /// Registration order, from `producer_runtime_state::last_registration_seq`: assigned when the
      /// row is created, or on the next `regproducer` after a termination or slash cleared it.
      /// 0 is unassigned. Equal composites rank by ascending order, so the earlier registration
      /// ranks first.
      ///
      /// DECLARED LAST, matching the tail of SYSLIB_SERIALIZE below.
      uint64_t                                                 registration_seq = 0;

      uint64_t by_rank_score()const { return rank_score; }
      bool     active()const      { return is_active;                               }
      void     deactivate()       { producer_key = public_key(); producer_authority = sysio::block_signing_authority{}; is_active = false; }

      /// The block-signing authority this producer is scheduled with.
      const sysio::block_signing_authority& get_producer_authority()const {
         return producer_authority;
      }

      SYSLIB_SERIALIZE( producer_info, (owner)(producer_key)(rank_score)(is_active)(url)(unpaid_blocks)(last_claim_time)(location)(producer_authority)
                         (consecutive_missed_rounds)(is_demoted)(snapshot_attestations)
                         (snapshot_period)(last_paid_round)(service_sec)(registration_seq) )
   };

   using producers_table = sysio::kv::table< "producers"_n, producer_key_t, producer_info,
                              sysio::kv::index<"prodrank"_n, const_mem_fun<producer_info, uint64_t, &producer_info::by_rank_score>>
                           >;

   struct finkey_key_t {
      uint64_t id;
      SYSLIB_SERIALIZE(finkey_key_t, (id))
   };

   // finalizer_key_info stores information about a finalizer key.
   struct [[sysio::table("finkeys"), sysio::contract("sysio.system")]] finalizer_key_info {
      uint64_t          id;                   // automatically generated ID for the key in the table
      name              finalizer_name;       // name of the finalizer owning the key
      std::string       finalizer_key;        // finalizer key in base64url format
      std::vector<char> finalizer_key_binary; // finalizer key in binary format in Affine little endian non-montgomery g1

      uint64_t    by_fin_name() const { return finalizer_name.value; }
      // Use binary format to hash. It is more robust and less likely to change
      // than the base64url text encoding of it.
      checksum256 by_fin_key()  const { return sysio::sha256(finalizer_key_binary.data(), finalizer_key_binary.size()); }

      bool is_active(uint64_t finalizer_active_key_id) const { return id == finalizer_active_key_id ; }

      SYSLIB_SERIALIZE( finalizer_key_info, (id)(finalizer_name)(finalizer_key)(finalizer_key_binary) )
   };
   using finalizer_keys_table = sysio::kv::table<
      "finkeys"_n, finkey_key_t, finalizer_key_info,
      sysio::kv::index<"byfinname"_n, const_mem_fun<finalizer_key_info, uint64_t, &finalizer_key_info::by_fin_name>>,
      sysio::kv::index<"byfinkey"_n, const_mem_fun<finalizer_key_info, checksum256, &finalizer_key_info::by_fin_key>>
   >;

   struct finalizer_key_t {
      uint64_t finalizer_name;
      SYSLIB_SERIALIZE(finalizer_key_t, (finalizer_name))
   };

   /// Maximum BLS keys one producer may retain for finalizer-key rotation.
   constexpr uint32_t max_finalizer_keys = 5;

   // finalizer_info stores information about a finalizer.
   struct [[sysio::table("finalizers"), sysio::contract("sysio.system")]] finalizer_info {
      name              finalizer_name;           // finalizer's name
      uint64_t          active_key_id;            // finalizer's active finalizer key's id in finalizer_keys_table, for fast finding key information
      std::vector<char> active_key_binary;        // finalizer's active finalizer key's binary format in Affine little endian non-montgomery g1
      uint32_t          finalizer_key_count = 0;  // number of finalizer keys registered by this finalizer

      SYSLIB_SERIALIZE( finalizer_info, (finalizer_name)(active_key_id)(active_key_binary)(finalizer_key_count) )
   };
   using finalizers_table = sysio::kv::table< "finalizers"_n, finalizer_key_t, finalizer_info >;

   // finalizer_auth_info stores a finalizer's key id and its finalizer authority
   struct finalizer_auth_info {
      finalizer_auth_info() = default;
      explicit finalizer_auth_info(const finalizer_info& finalizer);

      uint64_t                   key_id;        // A finalizer's key ID in finalizer_keys_table
      sysio::finalizer_authority fin_authority; // The finalizer's finalizer_authority

      bool operator==(const finalizer_auth_info& other) const {
         // Weight and description can never be changed by a user.
         // They are not considered here.
         return key_id == other.key_id &&
                fin_authority.public_key == other.fin_authority.public_key;
      };

      SYSLIB_SERIALIZE( finalizer_auth_info, (key_id)(fin_authority) )
   };

   // A single entry storing information about last proposed finalizers.
   struct [[sysio::table("lastpropfins"), sysio::contract("sysio.system")]] last_prop_finalizers_info {
      std::vector<finalizer_auth_info> last_proposed_finalizers; // sorted by ascending finalizer key id

      SYSLIB_SERIALIZE( last_prop_finalizers_info, (last_proposed_finalizers) )
   };

   using last_prop_fins_global = sysio::kv::global< "lastpropfins"_n, last_prop_finalizers_info >;

   // A single entry storing next available finalizer key_id to make sure
   // key_id in finalizers_table will never be reused.
   struct [[sysio::table("finkeyidgen"), sysio::contract("sysio.system")]] fin_key_id_generator_info {
      uint64_t next_finalizer_key_id = 0;

      SYSLIB_SERIALIZE( fin_key_id_generator_info, (next_finalizer_key_id) )
   };

   using fin_key_id_gen_global = sysio::kv::global< "finkeyidgen"_n, fin_key_id_generator_info >;

   /**
    * What the `global` singleton reads as on a chain where the row has never been written.
    *
    * A free function rather than a member because global_state_singleton names it as a template
    * argument, and that alias has to exist before system_contract is declared.
    */
   sysio_global_state default_global_state();

   // cached_global, not global: a plain global forced an unconditional write from
   // ~system_contract(), which made EVERY action -- including the read-only view actions -- fail
   // inside a read-only transaction with "cannot store a KV record when executing a readonly
   // transaction". The defaults ride on the type, so an action that only reads the row owes no
   // write.
   using global_state_singleton =
      sysio::kv::cached_global< "global"_n, sysio_global_state, &default_global_state >;

   /// What the `prodstate` singleton reads as before its first write: the declared defaults.
   inline producer_runtime_state default_producer_runtime_state() { return producer_runtime_state{}; }

   // cached_global for the same reasons as `global`: onblock reads and writes this row several
   // times per block, and caching collapses one action's traffic into a single kv_get and kv_set.
   using producer_state_singleton =
      sysio::kv::cached_global< "prodstate"_n, producer_runtime_state, &default_producer_runtime_state >;

   /**
    * The `sysio.system` smart contract is provided by `Wire.Network` as a sample system contract, and it defines the
    * structures and actions needed for blockchain's core functionality.
    *
    * Just like in the `sysio.bios` sample contract implementation, there are a few actions which are not implemented
    * at the contract level (`newaccount`, `updateauth`, `deleteauth`, `linkauth`, `unlinkauth`, `setabi`, `setcode`),
    * they are just declared in the contract so they will show in the contract's ABI and users will be able to push
    * those actions to the chain via the account holding the `sysio.system` contract, but the implementation is at the
    * SYSIO core level. They are referred to as SYSIO native actions.
    *
    */
   class [[sysio::contract("sysio.system")]] system_contract : public native {

      private:
         producers_table          _producers;
         finalizer_keys_table     _finalizer_keys;
         finalizers_table         _finalizers;
         last_prop_fins_global    _last_prop_finalizers;
         std::optional<std::vector<finalizer_auth_info>> _last_prop_finalizers_cached;
         fin_key_id_gen_global    _fin_key_id_generator;
         global_state_singleton   _global;
         producer_state_singleton _prodstate;

      public:
         static constexpr sysio::name owner_permission{"owner"_n};
         static constexpr sysio::name active_permission{"active"_n};
         static constexpr sysio::name token_account{"sysio.token"_n};
         static constexpr sysio::name null_account{"sysio.null"_n};

         system_contract( name s, name code, datastream<const char*> ds );

         // Actions:
         /**
          * The Init action initializes the system contract for a version and a symbol.
          * Only succeeds when:
          * - version is 0 and
          * - symbol is found and
          * - system token supply is greater than 0,
          * - and system contract wasn’t already been initialized.
          *
          * @param version - the version, has to be 0,
          * @param core - the system symbol.
          */
         [[sysio::action]]
         void init( unsigned_int version, const symbol& core );

         /**
          * On block action. This special action is triggered when a block is applied by the given producer
          * and cannot be generated from any other source. It is used to pay producers and calculate
          * missed blocks of other producers. Producer pay is deposited into the producer's stake
          * balance and can be withdrawn over time. The action also populates the blockinfo table.
          *
          * @param header - the block header produced.
          */
         [[sysio::action]]
         void onblock( ignore<block_header> header );

         /**
          * Set account limits action sets the resource limits of an account
          *
          * @param account - name of the account whose resource limit to be set,
          * @param ram_bytes - ram limit in absolute bytes,
          * @param net_weight - fractionally proportionate net limit of available resources based on (weight / total_weight_of_all_accounts),
          * @param cpu_weight - fractionally proportionate cpu limit of available resources based on (weight / total_weight_of_all_accounts).
          */
         [[sysio::action]]
         void setalimits( const name& account, int64_t ram_bytes, int64_t net_weight, int64_t cpu_weight );

         /**
          * Set producers action, sets a new list of active producers, by proposing a schedule change, once the block that
          * contains the proposal becomes irreversible, the schedule is promoted to "pending"
          * automatically. Once the block that promotes the schedule is irreversible, the schedule will
          * become "active".
          *
          * @param schedule - New list of active producers to set
          */
         [[sysio::action]]
         void setprods( const std::vector<sysio::producer_authority>& schedule );

         /**
          * Set producers action, sets a new list of active producers, by proposing a schedule change, once the block that
          * contains the proposal becomes irreversible, the schedule is promoted to "pending"
          * automatically. Once the block that promotes the schedule is irreversible, the schedule will
          * become "active".
          *
          * @param schedule - New list of active producers to set
          */
         [[sysio::action]]
         void setprodkeys( const std::vector<sysio::producer_key>& schedule );

         /**
          * Set account RAM limits action, which sets the RAM limits of an account
          *
          * @param account - name of the account whose resource limit to be set,
          * @param ram_bytes - ram limit in absolute bytes.
          */
         [[sysio::action]]
         void setacctram( const name& account, const std::optional<int64_t>& ram_bytes );

         /**
          * Set account NET limits action, which sets the NET limits of an account
          *
          * @param account - name of the account whose resource limit to be set,
          * @param net_weight - fractionally proportionate net limit of available resources based on (weight / total_weight_of_all_accounts).
          */
         [[sysio::action]]
         void setacctnet( const name& account, const std::optional<int64_t>& net_weight );

         /**
          * Set account CPU limits action, which sets the CPU limits of an account
          *
          * @param account - name of the account whose resource limit to be set,
          * @param cpu_weight - fractionally proportionate cpu limit of available resources based on (weight / total_weight_of_all_accounts).
          */
         [[sysio::action]]
         void setacctcpu( const name& account, const std::optional<int64_t>& cpu_weight );


         /**
          * The activate action, activates a protocol feature
          *
          * @param feature_digest - hash of the protocol feature to activate.
          */
         [[sysio::action]]
         void activate( const sysio::checksum256& feature_digest );

         /**
          * Register producer action, indicates that a particular account wishes to become a producer,
          * this action will create a `producer_config` and a `producer_info` object for `producer` scope
          * in producers tables.
          *
          * @param producer - account registering to be a producer candidate,
          * @param producer_key - the public key of the block producer, this is the key used by block producer to sign blocks,
          * @param url - the url of the block producer, normally the url of the block producer presentation website,
          * @param location - the producer's position in the round-robin: a new schedule runs in ascending
          *        `location` order, account name breaking ties. A change applies when the set of scheduled
          *        producers next changes. It does not affect rank or pay.
          *
          * @note Creating a producer row, or reactivating one parked by `unregprod`, requires an
          *       ACTIVE OPERATOR_TYPE_PRODUCER operator in sysio.opreg. For ordinary operators,
          *       collateral credited in sysio.opreg must satisfy every configured producer
          *       minimum; bootstrapped genesis operators are the explicit exception. An existing
          *       active row may update its key or metadata without allocating new storage, but
          *       live eligibility is checked again when the schedule is built. Producer keys must
          *       be valid K1/R1 keys; `regproducer2` accepts at most five authority keys.
          *
          * @pre Producer to register is an account
          * @pre Authority of producer to register
          */
         [[sysio::action]]
         void regproducer( const name& producer, const public_key& producer_key, const std::string& url, uint16_t location );

         /**
          * Register producer action, indicates that a particular account wishes to become a producer,
          * this action will create a `producer_config` and a `producer_info` object for `producer` scope
          * in producers tables.
          *
          * @param producer - account registering to be a producer candidate,
          * @param producer_authority - the weighted threshold multisig block signing authority of the block producer used to sign blocks,
          * @param url - the url of the block producer, normally the url of the block producer presentation website,
          * @param location - the producer's position in the round-robin: a new schedule runs in ascending
          *        `location` order, account name breaking ties. A change applies when the set of scheduled
          *        producers next changes. It does not affect rank or pay.
          *
          * @note Creating a producer row, or reactivating one parked by `unregprod`, requires an
          *       ACTIVE OPERATOR_TYPE_PRODUCER operator in sysio.opreg. For ordinary operators,
          *       collateral credited in sysio.opreg must satisfy every configured producer
          *       minimum; bootstrapped genesis operators are the explicit exception. An existing
          *       active row may update its authority or metadata without allocating new storage,
          *       but live eligibility is checked again when the schedule is built. Every authority
          *       key must be a valid K1/R1 key, and at most five keys may be supplied.
          *
          * @pre Producer to register is an account
          * @pre Authority of producer to register
          */
         [[sysio::action]]
         void regproducer2( const name& producer, const sysio::block_signing_authority& producer_authority, const std::string& url, uint16_t location );

         /**
          * Unregister producer action, deactivates the block producer with account name `producer`.
          *
          * Deactivate the block producer with account name `producer`.
          * @param producer - the block producer account to unregister.
          */
         [[sysio::action]]
         void unregprod( const name& producer );
         /**
          * Install the producer-score configuration.
          *
          * The composite that orders the `prodrank` index is the collateral multiple times seniority
          * plus snapshot credit plus `seniority_base_sec`. Each weight is the seconds of seniority its
          * factor is worth at full credit, and a weight of 0 removes that factor's influence
          * entirely, which is how `relay` / `api` / `benchmark` ship until an attestation path
          * exists for them. Weights, the miss penalty and the seniority base are not bounded; every
          * score term saturates instead. Changing the configuration invalidates every stored
          * `rank_score`, so this flags a rescore sweep on `prodstate` and `onblock` drains the cursor.
          *
          * @param weights - the weights, the demotion threshold, the miss penalty and the seniority base.
          *
          * @pre Require the authority of the contract itself
          */
         [[sysio::action]]
         void setscorecfg( const producer_rank::producer_score_config& weights );

         /**
          * Action to register a finalizer key by a registered producer.
          * If this was registered before (and still exists) even
          * by other block producers, the registration will fail.
          * If this is the first registered finalizer key of the producer,
          * it will also implicitly be marked active.
          * A registered producer can retain at most five finalizer keys. The bounded finalizer
          * and key rows are billed to the system contract rather than to the producer.
          *
          * @param finalizer_name - account registering `finalizer_key`,
          * @param finalizer_key - key to be registered. The key is in base64url format.
          * @param proof_of_possession - a valid Proof of Possession signature to show the producer owns the private key of the finalizer_key. The signature is in base64url format.
          *
          * @pre `finalizer_name` must be an active producer with active producer-operator standing
          * @pre `finalizer_key` must be in base64url format
          * @pre `proof_of_possession` must be a valid of proof of possession signature
          * @pre Authority of `finalizer_name` to register. `linkauth` may be used to allow a lower authrity to exectute this action.
          */
         [[sysio::action]]
         void regfinkey( const name& finalizer_name, const std::string& finalizer_key, const std::string& proof_of_possession);

         /**
          * Action to activate a finalizer key. If the finalizer is currently an
          * active block producer (in top 21), then immediately change Finalizer Policy.
          * A finalizer may only have one active finalizer key. Activating a
          * finalizer key implicitly deactivates the previously active finalizer
          * key of that finalizer.
          *
          * @param finalizer_name - account activating `finalizer_key`,
          * @param finalizer_key - key to be activated.
          *
          * @pre `finalizer_key` must be a registered finalizer key in base64url format
          * @pre Authority of `finalizer_name`
          */
         [[sysio::action]]
         void actfinkey( const name& finalizer_name, const std::string& finalizer_key );

         /**
          * Action to delete a finalizer key. An active finalizer key may not be deleted
          * unless it is the last registered finalizer key. If it is the last one,
          * it will be deleted.
          *
          * @param finalizer_name - account deleting `finalizer_key`,
          * @param finalizer_key - key to be deleted.
          *
          * @pre `finalizer_key` must be a registered finalizer key in base64url format
          * @pre `finalizer_key` must not be active, unless it is the last registered finalizer key
          * @pre Authority of `finalizer_name`
          */
         [[sysio::action]]
         void delfinkey( const name& finalizer_name, const std::string& finalizer_key );

         /**
          * Set ram action sets the ram supply.
          * @param max_ram_size - the amount of ram supply to set.
          */
         [[sysio::action]]
         void setram( uint64_t max_ram_size );

         /**
          * Set the blockchain parameters. By tunning these parameters a degree of
          * customization can be achieved.
          * @param params - New blockchain parameters to set.
          */
         [[sysio::action]]
         void setparams( const blockchain_parameters_t& params );

         /**
          * Sets the WebAssembly limits.  Valid parameters are "low",
          * "default" (equivalent to low), and "high".  A value of "high"
          * allows larger contracts to be deployed.
          */
         [[sysio::action]]
         void wasmcfg( const name& settings );

         /**
          * Set privilege status for an account. Allows to set privilege status for an account (turn it on/off).
          * @param account - the account to set the privileged status for.
          * @param is_priv - 0 for false, > 0 for true.
          */
         [[sysio::action]]
         void setpriv( const name& account, uint8_t is_priv );

         /**
          * Remove producer action, deactivates a producer by name, if not found asserts.
          * @param producer - the producer account to deactivate.
          */
         [[sysio::action]]
         void rmvproducer( const name& producer );

         /**
          * limitauthchg opts into or out of restrictions on updateauth, deleteauth, linkauth, and unlinkauth.
          *
          * If either allow_perms or disallow_perms is non-empty, then opts into restrictions. If
          * allow_perms is non-empty, then the authorized_by argument of the restricted actions must be in
          * the vector, or the actions will abort. If disallow_perms is non-empty, then the authorized_by
          * argument of the restricted actions must not be in the vector, or the actions will abort.
          *
          * If both allow_perms and disallow_perms are empty, then opts out of the restrictions. limitauthchg
          * aborts if both allow_perms and disallow_perms are non-empty.
          *
          * The row is billed to `account`.
          *
          * @param account - account to change
          * @param allow_perms - permissions which may use the restricted actions
          * @param disallow_perms - permissions which may not use the restricted actions
          */
         [[sysio::action]]
         void limitauthchg( const name& account, const std::vector<name>& allow_perms, const std::vector<name>& disallow_perms );

         /**
          * Set how many permissions and action links sysio sponsors per account (auth_sponsor.hpp), and an optional
          * ceiling on the bytes moved to accounts across all of them. A lower limit stops new sponsorship only: what
          * is already sponsored stays until its permission or link is removed.
          *
          * @param max_permissions - sponsored permissions per account
          * @param max_links - sponsored action links per account
          * @param max_total_bytes - ceiling on the bytes moved to accounts, not counting sysio's own sponsorship rows;
          *                          none when absent
          */
         [[sysio::action]]
         void setauthspon( uint32_t max_permissions, uint32_t max_links,
                           const std::optional<uint64_t>& max_total_bytes );

         /**
          * Rescore a producer whose collateral standing just changed on sysio.opreg.
          *
          * `sysio.opreg::processprod` notifies this contract on every producer balance change --
          * not only on an eligibility transition -- because the collateral minimum gates the score
          * and the posted bond multiplies it. Slash and termination notify on the same channel;
          * an operator found SLASHED or TERMINATED also loses its seniority and registration order.
          * The handler recomputes from authoritative tables, so it needs no argument beyond the
          * account and asserts no authority of its own: `require_recipient` delivers it only from
          * sysio.opreg, and its sole effect is to bring derived values back in step.
          */
         [[sysio::on_notify("sysio.opreg::processprod")]]
         void onprocessprod( name account, bool was_eligible, bool is_eligible );

         /**
          * Open a rescore sweep when sysio.opreg's producer collateral minimums change.
          *
          * The collateral factor is a RATIO against those minimums, so `sysio.opreg::setconfig`
          * invalidates every stored score at once. opreg notifies this contract from that action
          * on the same channel as `processprod`. The handler declares none of the action's fields
          * -- the dispatcher unpacks only what a handler declares -- because the sweep re-reads
          * the live config per row; the notification is the trigger, not the payload.
          */
         [[sysio::on_notify("sysio.opreg::setconfig")]]
         void onsetconfig();

         // ---- Emissions actions (defined in emissions.cpp) ----

         /**
          * Set or update emission configuration parameters.
          * Must be called before any other emissions actions.
          */
         [[sysio::action]]
         void setemitcfg(const emissions::emission_config& cfg);

         /**
          * Sets the starting time for Node Owner distributions.
          */
         [[sysio::action]]
         void setinittime(const sysio::time_point_sec& no_reward_init_time);

         /**
          * Called inline by sysio.roa when a Node Owner is registered.
          */
         [[sysio::action]]
         void addnodeowner(const sysio::name& account_name, uint8_t tier);

         /**
          * Claim vested Node Owner distribution.
          */
         [[sysio::action]]
         void claimnodedis(const sysio::name& account_name);

         /**
          * Claim epoch pay credited by payepoch — a producer, standby or batch-operator share.
          * Drains the caller's `payclaims` row and transfers the whole balance out.
          *
          * payepoch credits rather than transfers because it runs inline from
          * sysio.epoch::tickeconomy: `sysio.token::transfer` notifies the recipient, and a recipient
          * whose notify handler aborts (or burns CPU) would abort the tick and stall the economic
          * clock chain-wide. Moving the transfer here puts it under the claimant's own
          * authority, so a hostile recipient can only block its own payout.
          *
          * The T5 category buckets (`sysio.ops` capex, `sysio.gov` governance) are NOT credited
          * here — payepoch transfers to them directly. A claim needs `require_auth(account_name)`
          * and neither can ever produce it: `sysio.roa` forces `net_weight`/`cpu_weight` to zero
          * for every `sysio`-prefixed account, so they cannot pay for a transaction. They also
          * carry no contract that could emit the claim inline. They are
          * protocol-owned holding accounts with no code, so the notify-handler threat the pull
          * model defends against does not exist for them. See the note at the push site in
          * emissions.cpp for the standing constraint that keeps it that way.
          *
          * Auth: the claiming account.
          */
         [[sysio::action]]
         void claimpay(const sysio::name& account_name);

         /**
          * Read-only: view claimable Node Owner distributions.
          */
         [[sysio::action, sysio::read_only]]
         emissions::node_claim_result viewnodedist(const sysio::name& account_name);

         /**
          * Initialize the T5 treasury emissions system. Its start time is the economic clock's
          * (sysio.epoch::economycfg), which must be configured first.
          */
         [[sysio::action]]
         void initt5();

         /**
          * Pay the emissions accrued over the pay period ending at economic epoch `epoch_index`.
          * Called inline by sysio.epoch::tickeconomy on a pay epoch (the period boundary defined by
          * emit_cfg.pay_cadence_epochs, or the tick that reaches the economic grid, which closes the
          * open period off cadence too) whose spendable balance covers the period and, once the economic
          * clock has caught up to the grid, that no later boundary has passed, right after that epoch's
          * accrueepoch: a late crank pays every overdue period in one payout, split over all the work
          * counted since the last one. Auth: require_auth("sysio.epoch").
          *
          * `period_emission` is the gate-computed period total; payepoch asserts it equals the
          * accrued `pending_emission_amount` and distributes it across producer / batch / capex /
          * gov pools. The batch pool is not credited here in full: it opens a duty settlement that
          * splits it pro rata to the period's seat-seconds (see rcrdduty), paid in bounded steps.
          *
          * While an earlier settlement is still open the payout waits: the step here advances that
          * settlement and, if it is still not done, returns with the period still pending, so the
          * next economic epoch's gate offers the payout again.
          *
          * `spend` is whether the economic clock had caught up to its grid before this payout's tick
          * (sysio.epoch::economystate.caught_up as the tick found it). A payout with `spend` false,
          * including the one on the tick that reaches the grid, spends nothing, and the gate never
          * holds it for balance: it credits and pushes no category, clears no block count and leaves
          * the duty period open, so the whole period stays in the treasury and the blocks and duty
          * counted meanwhile carry to the first payout that spends, paid from that period's own pools.
          */
         [[sysio::action]]
         void payepoch(uint32_t epoch_index, int64_t period_emission, bool spend);

         /**
          * Accrue economic epoch `epoch_index`'s emission share onto t5state, without paying.
          * Called inline by sysio.epoch::tickeconomy whenever the gate lets the epoch accrue --
          * including a pay epoch, where it runs first so payepoch observes the post-accrue state.
          * Auth: require_auth("sysio.epoch"). `epoch_index` must exceed the last accrued epoch and
          * not exceed the economic epoch sysio.epoch has opened.
          *
          * Adds `per_epoch_emission` to t5state.pending_emission_amount, and to pending_nominal_slots
          * the block slots of `closed_epoch_duration_sec`: the economic epoch this tick closes, from
          * the previous boundary to this epoch's (one epoch of the duration in force on the first
          * tick). The share is sized on that length too; a positive one becomes `last_epoch_emission`
          * (the decay base) with the length in `last_epoch_duration_sec`. A zero share is valid: the
          * gate passes one to an open pay period with emission pending once the rest of the T5
          * budget is committed or the curve is zero, and the decay base keeps the last positive share.
          *
          * No transfers happen here. Treasury / balance gating is the gate's responsibility upstream.
          */
         [[sysio::action]]
         void accrueepoch(uint32_t epoch_index, int64_t per_epoch_emission, uint32_t closed_epoch_duration_sec);

         /**
          * Credit `duty_seconds` seat-seconds to each of `members`, the batch-operator group that
          * served consensus epoch `epoch_index` of outpost chain `chain_code`, on the member's row for
          * that chain; `duty_seconds` is the chain's minimum duration as configured when the epoch's books
          * close, however long the epoch ran. Every chain's duty accrues to the one pay period open when it
          * is recorded. A member whose sysio.opreg membership of the chain is EVICTED is credited nothing. A
          * member still holding seat-seconds of the settling period on the chain is settled first. A zero
          * `duty_seconds` credits nothing. Called inline by sysio.epoch::advance when the epoch after
          * `epoch_index` closes; never throws. Auth: require_auth("sysio.epoch").
          */
         [[sysio::action]]
         void rcrdduty(sysio::slug_name chain_code, uint32_t epoch_index, std::vector<sysio::name> members,
                       uint32_t duty_seconds);

         /**
          * Forfeit `account`'s unsettled duty on outpost chain `chain_code`: erase its `batchduty` row
          * for the chain, whether it belongs to the open or the settling period. The period totals keep
          * the seat-seconds, so no operator is credited the share and its settlement leaves it in the
          * treasury. The operator's duty on its other chains is untouched. Called inline by
          * sysio.opreg::termcheck when it evicts the operator from the chain, and by
          * sysio.opreg::regoperator for each chain the account still holds duty on from an earlier
          * registration; never throws. Auth: require_auth("sysio.opreg").
          */
         [[sysio::action]]
         void forfeitduty(sysio::name account, sysio::slug_name chain_code);

         /**
          * Advance the open batch-duty settlement by one bounded step (MAX_DUTY_SETTLEMENT_ROWS
          * rows); a no-op when none is open. Called inline by sysio.epoch::tickeconomy every
          * economic epoch. Auth: require_auth("sysio.epoch").
          */
         [[sysio::action]]
         void settleduty();

         /**
          * Read-only: current T5 treasury emission state.
          */
         [[sysio::action, sysio::read_only]]
         emissions::epoch_info_result viewepoch();

         /**
          * Read-only: all emission configuration values.
          */
         [[sysio::action, sysio::read_only]]
         emissions::emission_config viewemitcfg();

         using init_action = sysio::action_wrapper<"init"_n, &system_contract::init>;
         using setacctram_action = sysio::action_wrapper<"setacctram"_n, &system_contract::setacctram>;
         using setacctnet_action = sysio::action_wrapper<"setacctnet"_n, &system_contract::setacctnet>;
         using setacctcpu_action = sysio::action_wrapper<"setacctcpu"_n, &system_contract::setacctcpu>;
         using activate_action = sysio::action_wrapper<"activate"_n, &system_contract::activate>;
         using regproducer_action = sysio::action_wrapper<"regproducer"_n, &system_contract::regproducer>;
         using regproducer2_action = sysio::action_wrapper<"regproducer2"_n, &system_contract::regproducer2>;
         using unregprod_action = sysio::action_wrapper<"unregprod"_n, &system_contract::unregprod>;
         using setram_action = sysio::action_wrapper<"setram"_n, &system_contract::setram>;
         using rmvproducer_action = sysio::action_wrapper<"rmvproducer"_n, &system_contract::rmvproducer>;
         using setpriv_action = sysio::action_wrapper<"setpriv"_n, &system_contract::setpriv>;
         using setalimits_action = sysio::action_wrapper<"setalimits"_n, &system_contract::setalimits>;
         using setparams_action = sysio::action_wrapper<"setparams"_n, &system_contract::setparams>;

      private:
         // Implementation details:

         //defined in sysio.system.cpp

         // defined in voting.cpp
         void register_producer( const name& producer, const sysio::block_signing_authority& producer_authority, const std::string& url, uint16_t location );
         void update_ranked_producers( const block_timestamp& timestamp );

         /// Recompute and store one producer's packed `rank_score`. Called from every path that can
         /// move a scoring input: regproducer (tier clear, registration order), the opreg
         /// notification (collateral, termination, slash), onblock (miss streak, seniority), and the
         /// rescore sweep.
         void rescore_producer( const name& producer );

         /// Attribute missed rounds to the producers the active schedule skipped, and demote any
         /// that crossed the threshold. Runs on every block; see producer_pay.cpp.
         ///
         /// @param current_producer the producer of the block being processed.
         /// @param block_height     that block's height, used to measure the OUTGOING producer's
         ///                         round length. Derived from the block header already in hand.
         void record_round_participation( const name& current_producer, uint32_t block_height );

         /**
          * Record one scheduled round for `producer`, scored by how much of it was delivered.
          *
          * A round counts as SERVED at `min_blocks_per_round` blocks or more and clears the miss
          * streak and the demotion. Anything less -- including nothing at all -- increments the
          * streak and subtracts `miss_penalty_sec` of seniority, floored at 0, and the streak
          * reaching `max_consecutive_missed_rounds` demotes. ONE threshold, applied ONCE per round,
          * at the transition where the block count is finally known. Seniority is credited when pay
          * counts the round, in `onblock`, not here.
          *
          * @param producer         the producer whose round this was.
          * @param blocks_delivered blocks it produced in that round.
          * @param weights          the live score configuration.
          */
         void record_round_outcome( const name& producer, uint32_t blocks_delivered,
                                    const producer_rank::producer_score_config& weights );

         /// Take the next registration order from `producer_runtime_state::last_registration_seq`.
         ///
         /// @return the assigned order, never 0.
         uint64_t next_registration_seq();

         /// Clear `producer`'s seniority and registration order, the reset a termination or slash
         /// applies; pay state, including `last_paid_round`, is untouched. A name with no producers row is ignored.
         ///
         /// @param producer the producer whose operator was terminated or slashed.
         void reset_seniority( const name& producer );

         /// Restart the rescore cursor from row 0 and flag the sweep pending -- every stored
         /// score is stale after a weight change (`setscorecfg`) or a collateral-minimum change
         /// (`onsetconfig`).
         void open_rescore_sweep();

         /// Drain a bounded slice of the rescore cursor when weights or collateral minimums changed.
         void drain_rescore_cursor();

         // defined in sysio.system.cpp

         // defined in block_info.cpp
         void add_to_blockinfo_table(const sysio::checksum256& previous_block_id, const sysio::block_timestamp timestamp) const;

         // defined in finalizer_key.cpp
         bool is_savanna_consensus();
         void set_proposed_finalizers( std::vector<finalizer_auth_info> finalizers );
         const std::vector<finalizer_auth_info>& get_last_proposed_finalizers();
         uint64_t get_next_finalizer_key_id();
         finalizer_info get_finalizer( const name& finalizer_name ) const;
   };

}
