#pragma once

#include <sysio/sysio.hpp>
#include <sysio/kv_table.hpp>
#include <sysio/kv_scoped_table.hpp>
#include <sysio/kv_global.hpp>
#include <sysio/system.hpp> // For current_block_number
#include <sysio/asset.hpp>
#include <sysio/dispatcher.hpp> // For SYSIO_DISPATCH of native action
#include <sysio/privileged.hpp>
#include <sysio/opp/attestations/attestations.pb.hpp>

#include <vector>

namespace sysio {
    class [[sysio::contract("sysio.roa")]] roa : public contract {
        public:
            using contract::contract;

            typedef std::vector<char> bytes;

            /**
             * @brief Initializes sysio.roa, should be called as last step in Bios Boot Sequence, activating the ROA resource management system.
             *
             * Reserves every node-owner tier slot and carves 1/10 of each tier-1 slot's allocation out to
             * `sysio` up front as the account-creation RAM pool; node owners later register against the rest.
             * `sysio` also takes the SYS left over after the tier allocations. `sysio.roa` holds no pool: its
             * RAM quota is set to what it already uses, since its rows bill the issuing node owner or `sysio`.
             *
             * @param total_sys The total starting SYS of the network.
             * @param bytes_per_unit The amount of bytes .0001 SYS is worth, set in roastate table. If SYS precision is different, same concept applies, the single smallest unit of the core token.
             */
            [[sysio::action]]
            void activateroa(const asset& total_sys, const uint64_t& bytes_per_unit);

            /**
             * TODO: Ideally make this on-notify or some automated system on network expansion. Will address this down the line.
             *
             * @brief Updates the amount of bytes .0001 SYS allocates. Requires Node Owner multisig approval, should only be used on network expansion.
             *
             * @param bytes_per_unit The NEW amount of bytes .0001 SYS is worth.
             */
            [[sysio::action]]
            void setbyteprice(const uint64_t& bytes_per_unit);



            /**
             * @brief Adds a row to the policies table scoped to 'issuer' ( Node Owner ) and adds the policy's weights
             * to 'owner's chain resource limits.
             *
             * The row is billed to 'issuer', which needs the spare RAM for it; expand, extend and reduce keep that
             * payer, and a reduce that erases the row refunds it.
             *
             * NOTE: Cannot allocate CPU / NET to system accounts to maintain infinite CPU / NET on these accounts.
             *
             * Fails while 'owner' holds an unlimited RAM limit, or an unlimited NET or CPU limit outside the sysio
             * accounts: the grant would make that limit finite.
             *
             * @param owner The account to issue this policy for.
             * @param issuer The Node Owner issuing the policy.
             * @param net_weight The amount of SYS allocated for NET
             * @param cpu_weight The amount of SYS allocated for CPU
             * @param ram_weight The amount of SYS allocated for RAM.
             * @param time_block A block number, the policy can't be reclaimed or reduced before this block.
             *                   A value at or below the current block issues the grant unlocked (reducible
             *                   immediately); extendpolicy adds or lengthens a lock.
             * @param network_gen Generation of issuer, in cases where you are a Node Owner in multiple,
             *                     specifies which allocation of SYS to pull from. Must not exceed the
             *                     current generation, which is always 0: only the one-shot activateroa
             *                     sets it.
             */
            [[sysio::action]]
            void addpolicy(const name& owner, const name& issuer, const asset& net_weight, const asset& cpu_weight, const asset& ram_weight, const uint32_t& time_block, const uint8_t& network_gen);

            /**
             * @brief Increase the resource limits on an existing policy. Adds new weights, to existing policy values.
             *
             * NOTE: Cannot allocate CPU / NET to system accounts to maintain infinite CPU / NET on these accounts.
             *
             * Fails while 'owner' holds an unlimited limit, as addpolicy does.
             *
             * @param owner The account this policy is issued to.
             * @param issuer The Node Owner who issued this policy.
             * @param net_weight The amount in SYS to increase NET by.
             * @param cpu_weight The amount in SYS to increase CPU by.
             * @param ram_weight The amount in SYS to increase RAM by.
             * @param network_gen Generation of issuer, in cases where you are a Node Owner in multiple,
             *                     specifies which allocation of SYS to pull from. Must not exceed the
             *                     current generation, which is always 0: only the one-shot activateroa
             *                     sets it.
             */
            [[sysio::action]]
            void expandpolicy(const name& owner, const name& issuer, const asset& net_weight, const asset& cpu_weight, const asset& ram_weight, const uint8_t& network_gen);

            /**
             * @brief Increases the policy's time_block extending the policies term.
             *
             * @param owner The account this policy is issued to.
             * @param issuer The Node Owner who issued this policy.
             * @param new_time_block The new block number this policy can't be reduced or reclaimed till.
             */
            [[sysio::action]]
            void extendpolicy(const name& owner, const name& issuer, const uint32_t& new_time_block);

            /**
             * @brief Decrease the resource limits on an existing policy. Subtracts new weights from
             *        existing values. Only callable once the current block reaches the policy's time_block.
             *
             * Note: Will reclaim UPTO ram_weight worth of bytes, limited to the unused bytes of 'owner's chain RAM
             * limit and upper bound by the policy ram_weight.
             *
             * Every weight must be non-negative and no greater than the stored policy weight: the
             * reduction is applied as a subtraction, so a negative weight would ADD quota and break
             * the conservation relationship between policy weights, resource limits, and the
             * issuer's nodeowners accounting.
             *
             * @param owner The account this policy is issued to.
             * @param issuer The Node Owner who issued this policy.
             * @param net_weight The non-negative amount in SYS to decrease NET by.
             * @param cpu_weight The non-negative amount in SYS to decrease CPU by.
             * @param ram_weight The non-negative amount in SYS to attempt decreasing RAM by, returning only
             * @param network_gen Generation of issuer, in cases where you are a Node Owner in multiple,
             *                     specifies which allocation of SYS to adjust. Must not exceed the
             *                     current generation, which is always 0: only the one-shot activateroa
             *                     sets it.
             */
            [[sysio::action]]
            void reducepolicy(const name& owner, const name& issuer, const asset& net_weight, const asset& cpu_weight, const asset& ram_weight, const uint8_t& network_gen);


            /**
             * @brief Directly register an existing account for governance/bootstrap and tests.
             *
             * Requires `sysio.roa` active authority, so it is governance/system-only and never
             * user-callable. It exists to seed node owners where the full OPP machinery is absent or
             * unnecessary: the C++ unit-test base tester (registers `nodedaddy` as the default policy
             * issuer for the suite), emissions tests, the TestHarness bios bootstrap, and dev clusters.
             *
             * Production NFT registration enters through `nodeownreg`, dispatched by sysio.msgch,
             * and allocates through the self-inline `nodeownfin` action. Beyond the tier-range check,
             * `forcereg` performs none of `nodeownreg`'s claim-payload validation (no tier name-rule or new-account
             * check, no sysio.authex link) and writes no `nodeownerreg` audit row -- it simply
             * allocates the tier's SYS via the shared `regnodeowner` helper.
             *
             * @param owner The account to register as a node owner.
             * @param tier  Node owner tier: 1, 2, or 3.
             */
            [[sysio::action]]
            void forcereg(const name& owner, const uint8_t& tier);

            /**
             * @brief Create and register a new node-owner account from an authenticated OPP claim.
             *
             * Requires sysio.roa authority. Existing accounts are rejected even if wire_pub_key
             * matches a public active key. Valid claims queue native account creation, tier allocation
             * through nodeownfin, and the depositor's AuthEx link in one atomic transaction.
             * Claim-payload errors record a terminal rejection without aborting depot dispatch.
             * Tier range, depositor key/address validity and ROA activation remain hard invariants.
             *
             * @param owner        New Wire account name, valid for the claimed tier.
             * @param tier         Node-owner tier 1, 2 or 3.
             * @param eth_pub_key  Depositor EM public key, recorded as the account's Ethereum link.
             * @param wire_pub_key Owner and active key for the newly created account.
             * @param eth_address  Depositor's 20-byte address, used to sweep pre-link DClaim rewards.
             */
            [[sysio::action]]
            void nodeownreg(const name& owner, const uint8_t& tier, const public_key& eth_pub_key,
                            const public_key& wire_pub_key,
                            const bytes& eth_address);

            /// Settle one authenticated BAR commit, idempotent by its source ID.
            [[sysio::action]] void regnodev2(checksum256 commit_id, name owner, uint8_t tier,
                                            const public_key& eth_pub_key, const public_key& wire_pub_key,
                                            const bytes& eth_address);

            /// Record a malformed authenticated V2 commitment so its unit can be returned.
            [[sysio::action]] void rejectnode(checksum256 commit_id, name owner, uint8_t tier);

            /**
             * @brief Allocate a validated claim after its queued native account creation.
             * Requires sysio.roa authority and an inline sender of sysio.roa; top-level calls fail.
             * @param owner Newly created claim account.
             * @param tier  Node-owner tier already validated by nodeownreg.
             */
            [[sysio::action]]
            void nodeownfin(const name& owner, const uint8_t& tier);

            /**
             * @brief Creates a new user account on the network and records the sponsor mapping.
             *
             * @ricardian_contract
             * ### Intent
             * The `newuser` action allows a registered tier-1 node owner to create a new user account on the network.
             *
             * ### Obligations
             * - The `creator` must be a registered tier-1 node owner.
             * - The action will create a new account utilizing a new randomly generated username with the provided `pubkey` as its authority.
             * - The registration count for the `creator` will be incremented.
             * - The sponsor mapping (creator, nonce -> username) will be recorded in the sponsors table.
             * - The action fails if ROA is inactive, the `creator` is not a tier-1 node owner, the
             *   `creator` has already sponsored as many accounts as its account limit allows (see
             *   `raiseacctlim`), the creator name cannot fit a generated suffix, the nonce was already
             *   used by that creator, or no unused generated name is found within the bounded
             *   candidate search.
             *
             * ### Rights Granted
             * - The new user account is granted access to the network with the specified public key.
             *
             * @param creator The account name of the tier-1 node owner creating the user
             * @param nonce A unique nonce to ensure the new account name is unique. This can be a random number or a timestamp.
             * @param pubkey The public key to be associated with the new user account.
             * @return The newly created user account name.
             */
            [[sysio::action]]
            name newuser(const name& creator, const name& nonce, const public_key& pubkey);

            /**
             * @brief Sets the account limit every tier-1 node owner's `newuser` is held to.
             *
             * Governance-only (`sysio.roa` authority). Until it is first called, `newuser` and
             * `raiseacctlim` use DEFAULT_ACCOUNT_LIMIT and DEFAULT_MAX_RAISE_MULTIPLIER_BPS.
             *
             * An owner's limit is the larger of `default_limit` and the limit it last raised itself to,
             * so raising the default lifts every owner below it, and lowering it leaves raised limits in
             * place. An owner whose sponsored count is at or above a lowered limit cannot call `newuser`
             * until it raises its limit past that count.
             *
             * @param default_limit            Accounts each tier-1 owner may sponsor without raising its
             *                                 limit. Must be positive.
             * @param max_raise_multiplier_bps Largest factor one `raiseacctlim` call may multiply an
             *                                 owner's limit by, in basis points (15000 = 1.5x). Must
             *                                 exceed BPS_DENOMINATOR, or no raise could grow a limit.
             */
            [[sysio::action]]
            void setacctlim(uint64_t default_limit, uint32_t max_raise_multiplier_bps);

            /**
             * @brief Raises a tier-1 node owner's own account limit for the current network generation.
             *
             * The limit guards against runaway account creation: a script that calls `newuser` in a loop
             * stops at the limit until the owner raises it. Raising is not gated on usage or time; it
             * only has to be done deliberately, and one call may multiply the current limit by at most
             * the configured `max_raise_multiplier_bps`, rounded up so every raise can add at least one.
             *
             * The raised limit is stored on the owner's `sponsorcount` row, which is billed to the owner
             * like the rest of its sponsorship rows. When `newuser` has not created that row yet, this
             * call creates it, so `{owner, sysio.payer}` must come first in the authorizations, as it
             * does for `newuser`.
             *
             * @param owner     The tier-1 node owner raising its own limit.
             * @param new_limit The new limit: greater than the current limit and at most
             *                  `max_raise_multiplier_bps` / BPS_DENOMINATOR times it, rounded up.
             */
            [[sysio::action]]
            void raiseacctlim(const name& owner, uint64_t new_limit);

            /**
             * @brief Sets the `newuser` rate that pulls the account-creation Andon cord.
             *
             * Governance-only (`sysio.roa` authority). Until it is first called, `newuser` uses
             * DEFAULT_ACCOUNT_RATE_THRESHOLD and DEFAULT_ACCOUNT_RATE_WINDOW_SEC.
             *
             * The rate is every tier-1 owner's `newuser` calls together, counted over a sliding window of
             * ACCOUNT_RATE_BUCKETS equal buckets of `window_sec / ACCOUNT_RATE_BUCKETS` seconds each. The
             * `newuser` that brings the count to `threshold` creates its account and pulls the cord
             * (`sysio.andon::pullacct`, sent with `sysio.andon@active`); every later `newuser` is refused
             * until the cord is cleared. Changing the window restarts the count.
             *
             * @param threshold  Accounts created within the window that pull the cord. Must be positive.
             * @param window_sec Window length in seconds: a positive multiple of ACCOUNT_RATE_BUCKETS.
             */
            [[sysio::action]]
            void setacctrate(uint64_t threshold, uint32_t window_sec);

            /**
             * @brief Create a node-owner account with a user-chosen (vanity) name and the holder's
             * K1 key as owner/active, funded with the fixed newaccount_ram from sysio's pool. The
             * creation helper called internally by nodeownreg before its queued allocation and AuthEx link.
             *
             * Standalone creation is privileged and idempotent. An account created separately is
             * not eligible for a later NFT claim.
             * Tier-based name rules: tier-1 = 2-6 char prefix; tier 2/3 = up to 12 chars; no `.` in any tier.
             * Standalone invalid names and full tiers skip creation without an audit or RAM spend.
             * nodeownreg records those rejections before calling this helper. Capacity comes from
             * the live generation's authoritative owner rows.
             *
             * @param account The user-chosen account name.
             * @param pubkey  The holder's K1 public key (becomes owner and active).
             * @param tier    Node-owner tier 1/2/3 (selects the name-length rule).
             */
            [[sysio::action]]
            void newnameduser(const name& account, const public_key& pubkey, uint8_t tier);

            /**
             * @brief Gifts an account exactly the RAM consumed since `usage_before`.
             *
             * Authorized by `sysio.roa` itself: it gifts `get_ram_usage(account) - usage_before`
             * (drawn from sysio's pool), so a change adds only the RAM it actually used.
             * The reconciliation is bidirectional: `delta > 0` gifts from sysio's pool,
             * `delta < 0` reclaims back to it (e.g. re-deploying a smaller contract). Inline-called
             * by setsyscode/setsysabi twice: before their setcode/setabi with `usage_before` lowered
             * by the most the change can bill, capped at sysio's pool, which gifts that ahead (the
             * chain checks the account's quota when setcode/setabi run), and after it with
             * `usage_before` raised by the same amount, which settles the gift to the exact change
             * (a follow-on PR drives
             * per-contract gifting). createlink no longer calls giftram -- it records the
             * external-chain link only and bills the row to sysio -- so `sysio.authex` is not an
             * authorizer.
             *
             * @param account      The account to reconcile.
             * @param usage_before The account's `get_ram_usage` snapshot before the change.
             */
            [[sysio::action]]
            void giftram(const name& account, int64_t usage_before);

            /**
             * @brief Deploy a system contract's code to `account`, making it privileged, and gift
             * the exact RAM the code consumes out of sysio's pool (via giftram: the most the code
             * can bill, capped at sysio's pool, before the deploy, settled to the measured change
             * after it). Re-callable: a smaller re-deploy reclaims the freed RAM. Callable by `sysio`.
             *
             * @param account   The account to set code on.
             * @param vmtype    VM type (0 for wasm).
             * @param vmversion VM version (0).
             * @param code      The contract wasm bytes.
             */
            [[sysio::action]]
            void setsyscode(const name& account, uint8_t vmtype, uint8_t vmversion, const bytes& code);

            /**
             * @brief Set a system contract's abi on `account` and gift the exact RAM it consumes
             * out of sysio's pool (via giftram: the most the abi can bill, capped at sysio's pool,
             * before setabi, settled to the measured change after it). Re-callable: a smaller/cleared
             * abi reclaims the freed RAM. Callable by `sysio`.
             *
             * @param account The account to set the abi on.
             * @param abi     The serialized abi bytes.
             */
            [[sysio::action]]
            void setsysabi(const name& account, const bytes& abi);

        public:

            // The `roastate` and `nodeowners` tables below are public so sibling system contracts
            // can read them cross-contract. sysio.chalg resolves the active `network_gen` from
            // `roastate` and point-looks-up a voter's Tier in `nodeowners` for the OPP dispute
            // vote. These tables remain writable only by sysio.roa's own actions.

            /**
             * ROA global-state singleton: activation flag, total SYS, bytes-per-unit, and the
             * active network generation. Public so sibling system contracts can read `network_gen`
             * cross-contract (see the access note above); writable only by sysio.roa's own actions.
             */
            struct [[sysio::table("roastate")]] roa_state {
                bool is_active = false;
                asset total_sys = asset(0, symbol("SYS", 4));
                uint64_t bytes_per_unit = 0;
                uint8_t network_gen = 0; // Network Generation

                SYSLIB_SERIALIZE(roa_state, (is_active)(total_sys)(bytes_per_unit)(network_gen))
            };

            using roastate_t = kv::global<"roastate"_n, roa_state>;

            /**
             * Scoped to network_gen
             *
             * Basic table tracking who T1-3 Node Owners are and their available vs allocated SYS.
             */
            struct nodeowner_key {
                uint64_t owner;
                SYSLIB_SERIALIZE(nodeowner_key, (owner))
            };

            struct [[sysio::table("nodeowners")]] nodeowners {
                name owner;          // Node Owners account name.
                uint8_t tier;        // Represents what tier they hold: 1, 2, or 3
                asset total_sys;     // SYS alloted based on tier, net of sysio's tier-1 carve-out.
                asset allocated_sys; // Total SYS allocated via policies they issued.
                asset allocated_bw;  // Total SYS allocated to CPU / NET.
                asset allocated_ram; // Total SYS allocated to RAM.
                uint8_t network_gen; // The generation this Node Owner was registered for.

                uint64_t by_tier() const { return static_cast<uint64_t>(tier); }

                SYSLIB_SERIALIZE(nodeowners, (owner)(tier)(total_sys)(allocated_sys)(allocated_bw)(allocated_ram)(network_gen))
            };

            using nodeowners_t = kv::scoped_table<"nodeowners"_n, nodeowner_key, nodeowners,
                kv::index<"bytier"_n, const_mem_fun<nodeowners, uint64_t, &nodeowners::by_tier>>
            >;

            /**
             * Canonical cross-contract accessor for the active ROA network generation.
             * Sibling system contracts should use this instead of duplicating singleton reads.
             */
            static uint8_t current_network_gen(name roa_account) {
                roastate_t state(roa_account);
                check(state.exists(), "roa state not initialized");
                return state.get().network_gen;
            }

            /**
             * Count the authoritative node-owner rows for `tier` in one ROA generation.
             * Unlike sysio.system's optional emissions counter, this remains correct for owners
             * registered before emissions configuration and across network generations.
             */
            static uint32_t nodeowner_count(name roa_account, uint8_t network_gen, uint8_t tier) {
                nodeowners_t owners(roa_account, network_gen);
                auto by_tier = owners.get_index<"bytier"_n>();
                uint32_t count = 0;
                for (auto it = by_tier.lower_bound(tier); it != by_tier.end() && it->tier == tier; ++it)
                    ++count;
                return count;
            }

            /**
             * List the authoritative node owners of `tier` in one ROA generation, in ascending account
             * order. Bounded by the tier's registration cap.
             */
            static std::vector<name> nodeowners_in_tier(name roa_account, uint8_t network_gen, uint8_t tier) {
                nodeowners_t owners(roa_account, network_gen);
                auto by_tier = owners.get_index<"bytier"_n>();
                std::vector<name> result;
                for (auto it = by_tier.lower_bound(tier); it != by_tier.end() && it->tier == tier; ++it)
                    result.push_back(it->owner);
                return result;
            }

        private:

            /**
             * This table is scoped to Node Owner's account names and is used to track all policies issued by Node Owners.
             */
            struct policy_key {
                uint64_t owner;
                SYSLIB_SERIALIZE(policy_key, (owner))
            };

            /**
             * A row does not record the network generation that funded it; expandpolicy and reducepolicy
             * adjust whichever generation's budget the caller names. A future generation rotation must add
             * that field before those two actions can be generation-safe.
             */
            struct [[sysio::table("policies")]] policies {
                name owner;                 // Account name this policy applies to.
                name issuer;                // Account name of the Node Owner who issued this policy.
                asset net_weight;           // The amount of SYS allocated for NET.
                asset cpu_weight;           // The amount of SYS allocated for CPU.
                asset ram_weight;           // The amount of SYS allocated for RAM.
                uint64_t bytes_per_unit;    // The amount of bytes .0001 SYS was worth when the policy was created.
                uint32_t time_block;        // Block number, this policy can't be deleted or have its values lowered before the networks current block num >= time_block.

                SYSLIB_SERIALIZE(policies, (owner)(issuer)(net_weight)(cpu_weight)(ram_weight)(bytes_per_unit)(time_block))
            };

            using policies_t = kv::scoped_table<"policies"_n, policy_key, policies>;

            /**
             * This table is scoped to Node Owner's account names and is used to track all the node registration actions.
             */
            struct nodeownerreg_key {
                uint64_t owner;
                SYSLIB_SERIALIZE(nodeownerreg_key, (owner))
            };

            // Registration outcome recorded in `nodeownerreg::status`. Create-in-flow nodeownreg
            // resolves a claim in a single action, recording a terminal status directly -- there is
            // no intermediate INTENT/PENDING state (those belonged to the retired multi-step flow).
            enum reg_status : uint8_t { CONFIRMED = 0, REJECTED = 1 };

            using reject_reason = opp::attestations::NodeOwnerRejectReason;

            // Under trust-OPP the OPP envelope is the deposit proof, so this audit row records only
            // the claim outcome -- no Ethereum tx id / signature / block number is stored (those
            // vestigial fields and the by_trxid index they fed were dropped pre-launch).
            struct [[sysio::table("nodeownerreg")]] nodeownerreg {
                name owner;                     // Node Owners account name
                uint8_t status;                 // Registration outcome (reg_status): 0 -> CONFIRMED / 1 -> REJECTED
                uint8_t tier;                   // Tier of Node Owner
                reject_reason reason;           // Rejection reason, or NONE for a confirmed registration

                uint64_t by_tier() const { return static_cast<uint64_t>(tier); }
                uint64_t by_status() const {return static_cast<uint64_t>(status); }

                SYSLIB_SERIALIZE(nodeownerreg, (owner)(status)(tier)(reason))
            };

            using nodeownerreg_t = kv::scoped_table<"nodeownerreg"_n, nodeownerreg_key, nodeownerreg,
                kv::index<"bytier"_n, const_mem_fun<nodeownerreg, uint64_t, &nodeownerreg::by_tier>>,
                kv::index<"bystatus"_n, const_mem_fun<nodeownerreg, uint64_t, &nodeownerreg::by_status>>
            >;


        public:
            struct node_result_key {
                uint64_t sequence;
                SYSLIB_SERIALIZE(node_result_key, (sequence))
            };

            /// A terminal registration outcome keyed by sequence and indexed by Ethereum commitment.
            struct [[sysio::table("noderesults")]] node_result {
                uint64_t sequence;
                checksum256 commit_id;
                name owner;
                uint8_t tier;
                reject_reason reason;

                bool accepted() const { return reason == reject_reason::NODE_OWNER_REJECT_REASON_NONE; }

                checksum256 by_commit() const { return commit_id; }

                SYSLIB_SERIALIZE(node_result, (sequence)(commit_id)(owner)(tier)(reason))
            };

            using node_results_t = kv::table<"noderesults"_n, node_result_key, node_result,
                kv::index<"bycommit"_n, const_mem_fun<node_result, checksum256, &node_result::by_commit>>>;

        private:

            /**
             * @brief Table mapping (scoped by creator) of nonce to the created username.
             */
            struct sponsor_key {
                uint64_t nonce;
                SYSLIB_SERIALIZE(sponsor_key, (nonce))
            };

            struct [[sysio::table("sponsors")]] sponsor {
                name nonce;
                name username;

                SYSLIB_SERIALIZE(sponsor, (nonce)(username))
            };

            // No secondary index on `username`. A reverse lookup is unnecessary: newuser mints
            // "<creator>.<generated>" from a dot-free charmap, so name::prefix() recovers the
            // creator from the username by string arithmetic alone -- cheaper than any index read.
            // The only lookup the contract performs is the point read of the (creator, nonce)
            // replay guard, which the primary key already serves. Dropping the index halves the
            // sponsoring owner's RAM cost per user (~296 -> ~144 bytes), which the owner pays.
            using sponsors_t = kv::scoped_table<"sponsors"_n, sponsor_key, sponsor>;

            /**
             * @brief Table tracking how many new users a node owner has sponsored.
             */
            struct sponsorcount_key {
                uint64_t owner;
                SYSLIB_SERIALIZE(sponsorcount_key, (owner))
            };

            struct [[sysio::table("sponsorcount")]] sponsorcount {
                name owner;
                uint64_t count = 0;        // Accounts the owner has sponsored with newuser.
                uint64_t raised_limit = 0; // Limit the owner last raised itself to with raiseacctlim; 0 until then.

                SYSLIB_SERIALIZE(sponsorcount, (owner)(count)(raised_limit))
            };

            using sponsorcount_t = kv::scoped_table<"sponsorcount"_n, sponsorcount_key, sponsorcount>;

            /// Basis points in 1x.
            static constexpr uint32_t BPS_DENOMINATOR = 10000;
            /// Accounts each tier-1 owner may sponsor until it raises its limit, before `setacctlim` is called.
            static constexpr uint64_t DEFAULT_ACCOUNT_LIMIT = 1000;
            /// Largest factor one `raiseacctlim` call may multiply a limit by (1.5x), before `setacctlim` is called.
            static constexpr uint32_t DEFAULT_MAX_RAISE_MULTIPLIER_BPS = 15000;

            /**
             * @brief Account limit policy for tier-1 `newuser`, set by governance through `setacctlim`.
             *
             * Absent until the first `setacctlim`; readers fall back to the member defaults.
             */
            struct [[sysio::table("acctlimcfg")]] account_limit_config {
                uint64_t default_limit            = DEFAULT_ACCOUNT_LIMIT;
                uint32_t max_raise_multiplier_bps = DEFAULT_MAX_RAISE_MULTIPLIER_BPS;

                SYSLIB_SERIALIZE(account_limit_config, (default_limit)(max_raise_multiplier_bps))
            };

            using acctlimcfg_t = kv::global<"acctlimcfg"_n, account_limit_config>;

            /// Buckets the account-creation rate window is divided into.
            static constexpr uint32_t ACCOUNT_RATE_BUCKETS = 60;
            /// `newuser` calls within the window that pull the account-creation cord, before `setacctrate`.
            static constexpr uint64_t DEFAULT_ACCOUNT_RATE_THRESHOLD = 90000;
            /// Length of the account-creation rate window in seconds (one hour), before `setacctrate`.
            static constexpr uint32_t DEFAULT_ACCOUNT_RATE_WINDOW_SEC = 3600;

            /**
             * @brief Account-creation rate policy, set by governance through `setacctrate`.
             *
             * Absent until the first `setacctrate`; readers fall back to the member defaults.
             */
            struct [[sysio::table("acctratecfg")]] account_rate_config {
                uint64_t threshold  = DEFAULT_ACCOUNT_RATE_THRESHOLD;
                uint32_t window_sec = DEFAULT_ACCOUNT_RATE_WINDOW_SEC;

                SYSLIB_SERIALIZE(account_rate_config, (threshold)(window_sec))
            };

            using acctratecfg_t = kv::global<"acctratecfg"_n, account_rate_config>;

            /**
             * @brief The sliding window `newuser` counts every created account in.
             *
             * A ring of ACCOUNT_RATE_BUCKETS counts: the bucket of time `t` (seconds) is
             * `t / bucket_sec`, stored at that index modulo ACCOUNT_RATE_BUCKETS. Billed to `sysio`.
             */
            struct [[sysio::table("acctrate")]] account_rate_window {
                uint32_t              bucket_sec  = 0; ///< Bucket width the counts were taken at; 0 before any count.
                uint64_t              head_bucket = 0; ///< Bucket of the most recent count.
                uint64_t              clears_seen = 0; ///< The account-creation cord's `clears` the window last restarted at.
                std::vector<uint64_t> counts;          ///< Accounts created per bucket, indexed as above.

                SYSLIB_SERIALIZE(account_rate_window, (bucket_sec)(head_bucket)(clears_seen)(counts))
            };

            using acctrate_t = kv::global<"acctrate"_n, account_rate_window>;

            // ---- Private Functions ----

            /**
             * @brief Registers 'owner' as a Node Owner scoped by network_gen, granting the tier's SYS
             *        allotment (net of sysio's tier-1 share, which activateroa already carved out).
             *
             * Every tier gets a `nodeowners` row (the budget and the membership that gates policy
             * issuance), billed to `sysio`.
             *
             * Only tier 1 additionally gets a personal self-issued policy, billed to the owner. Its RAM pays
             * for the policy rows the owner issues and the `sponsors` / `sponsorcount` rows `newuser` and
             * `raiseacctlim` write. Tiers 2 and 3 get none: before issuing to another account, such an owner
             * funds itself with a self-issued `addpolicy` whose RAM weight covers that policy's own row.
             *
             * NOTE: Can only register for the current generation of the network.
             *
             * @param owner The account name of the Node Owner.
             * @param tier  The tier of Node they are an owner of. 1, 2, 3
             */

            void regnodeowner(const name& owner, const uint8_t& tier);

            /**
             * @brief Return the consensus-defined registration cap for `tier`.
             *
             * Centralizes the economic constants used by the soft-fail OPP claim preflight and the
             * hard invariant retained in `regnodeowner`.
             *
             * @param tier Node-owner tier; must be 1, 2, or 3.
             * @return Maximum registered owners for the tier.
             */
            static uint32_t nodeowner_cap(uint8_t tier);

            reject_reason register_node(const name& owner, uint8_t tier, const public_key& eth_pub_key,
                                        const public_key& wire_pub_key, const bytes& eth_address);
            /// Record one terminal OPP reply per authenticated Ethereum escrow commitment.
            void record_node_result(checksum256 commit_id, name owner, uint8_t tier, reject_reason reason);

            /**
             * @brief Upsert a row in the `nodeownerreg` audit table. Used by `nodeownreg` to
             *        record the outcome of an OPP claim: CONFIRMED on success, or REJECTED with a
             *        `reject_reason` for a claim-payload failure (trust-OPP soft-fail). Reusing the
             *        existing table keeps the claim outcome queryable on Wire without aborting the
             *        dispatching transaction.
             *
             * @param owner       The claimed account name.
             * @param tier        The claimed tier.
             * @param status      reg_status to record (CONFIRMED or REJECTED).
             * @param reason      The OPP reason code, or NONE for a confirmed row.
             * @param network_gen Generation to scope the audit row under (the caller's live roastate
             *                     network_gen; passed in so this helper does not re-read the singleton).
             */
            void record_nodereg(const name& owner, uint8_t tier, uint8_t status, reject_reason reason,
                                uint8_t network_gen);

            /**
             * @brief Whether `account`'s name satisfies the node-owner naming rules for `tier`.
             *        Tier-1 owners take a short 2-6 char prefix (sub-accounts become <prefix>.<random>);
             *        tier 2/3 take a 1-12 char vanity name. No tier may take a name containing a `.`, which
             *        would read as a sub-account of its prefix, or a name under the reserved `sysio.`
             *        prefix. Shared by newnameduser (gates creation) and nodeownreg (records
             *        NAME_INVALID) so the rule lives in one place.
             *
             * @param account The chosen account name.
             * @param tier    Node-owner tier (must already be validated to 1-3).
             * @return true if the name is valid for the tier.
             */
            static bool valid_name_for_tier(const name& account, uint8_t tier);

            /**
             * @brief A node owner's SYS budget for tier 1, 2, or 3: the tier allocation, net of sysio's
             *        carve-out for tier 1. Matches the rounding activateroa uses to size the reserve.
             *
             * @return An asset containing the amount of SYS a node owner of this tier may issue
             */
            asset get_allocation_for_tier(uint8_t tier);

            /**
             * @brief Whether `account` is a registered tier-1 node owner in `network_gen`, the only tier
             *        that sponsors accounts (`newuser`) and so the only one with an account limit.
             */
            bool is_tier1_node_owner(const name& account, uint8_t network_gen) const;

            /// The governance-set account limit policy, or the defaults before the first `setacctlim`.
            account_limit_config get_account_limit_config() const;

            /**
             * @brief `owner`'s row in `sponsorships`, or an empty one (nothing sponsored, never raised)
             *        when the owner has none yet.
             */
            static sponsorcount get_sponsorship(const sponsorcount_t& sponsorships, const name& owner);

            /**
             * @brief How many accounts the owner of `sponsorship` may have sponsored: the configured
             *        default limit, or the limit it raised itself to when that is higher.
             */
            static uint64_t account_limit(const account_limit_config& config, const sponsorcount& sponsorship);

            /**
             * @brief The largest limit one `raiseacctlim` call may move `current_limit` to:
             *        `current_limit * max_raise_multiplier_bps / BPS_DENOMINATOR`, rounded up so it always
             *        exceeds `current_limit`, and saturated at the largest uint64.
             */
            static uint64_t max_raised_limit(const account_limit_config& config, uint64_t current_limit);

            /**
             * @brief Counts one `newuser` account in the account-creation rate window, and pulls the
             *        account-creation Andon cord when the window's count reaches the configured threshold.
             *
             * Before counting, the window drops every bucket older than the configured window, and every
             * bucket once for each clear of the account-creation cord it has not yet restarted for: accounts
             * created before a clear, in its block too, never count toward the next pull, and those created
             * after it, in its block too, all do. A changed bucket width also restarts the window.
             */
            void record_account_creation(uint64_t clears);

            /**
             * @brief RAM setsyscode / setsysabi gift an account ahead of their inline setcode / setabi.
             *
             * The most a new value billed at @p stored_ram_bytes can add to the account (the value plus the metadata
             * row a first deploy creates), capped at what sysio's pool holds: its chain RAM quota. The value being
             * replaced is already funded, so a deploy whose net change fits the pool never needs more than the pool
             * holds.
             */
            int64_t deploy_ram_gift(int64_t stored_ram_bytes);

    }; // namespace roa
} // namespace sysio
