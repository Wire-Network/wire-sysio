#pragma once

#include <sysio/sysio.hpp>
#include <sysio/asset.hpp>
#include <sysio/system.hpp>
#include <sysio/print.hpp>
#include <sysio/kv_table.hpp>
#include <sysio/kv_scoped_table.hpp>
#include <sysio/kv_global.hpp>
#include <sysio.opp.common/amm_math.hpp>
#include <sysio.opp.common/swap_state.hpp>
#include <sysio.swap/swap_order.hpp>
#include <sysio.opp.common/shadow_yield.hpp>
#include <sysio.andon/sysio.andon.hpp>
#include <algorithm>
#include <cmath>
#include <optional>

using namespace sysio;
using namespace std;

namespace sysio {

   /// The depot AMM. Emergency stop: while the `sysio.andon` cord is pulled every action that moves
   /// tokens is refused -- deposits (`ontransfer`), `withdraw`, `closeext` of a non-empty balance,
   /// `addliquidity`, `remliquidity`, `exchange`, `inittoken`, the pair-token `transfer`, a `tickyield`
   /// that would sell and an accrual that would claim yield -- and everything else runs.
   class [[sysio::contract("sysio.swap")]] swap : public contract {
      public:
         const int64_t MAX = sysio::asset::max_amount;
         const int64_t INIT_MAX = 1000000000000000;  // 10^15
         const int ADD_LIQUIDITY_FEE = 1;
         /// Fees are expressed in units of 1/FEE_DENOMINATOR of the traded amount.
         static constexpr int FEE_DENOMINATOR = 10000;
         /// Upper bound accepted by changefee: strictly below 100%, so a positive quote
         /// always nets at least one unit (amm::split_wire_fee reports net 0 at 100%).
         static constexpr int MAX_FEE = FEE_DENOMINATOR - 1;
         /// Both pool sides carry the same weight: every pair is a plain constant-product
         /// (x*y=k) pool, which is the exact-integer path of amm::out_given_in.
         static constexpr uint64_t CP_WEIGHT_BPS = sysio::opp::amm::WEIGHT_TOTAL_BPS / 2;
         /// The pair fee stays in the pool; no underwriter takes a share of it.
         static constexpr uint32_t NO_UNDERWRITER_SHARE_BPS = 0;
         /// Least fee, in units of the output token, a nonzero fee rate collects on a
         /// nonzero quote. Without it the floored fee is zero on any quote below
         /// FEE_DENOMINATOR/fee units, a window that is a thousand whole tokens for a
         /// zero-precision symbol.
         static constexpr uint64_t MIN_SWAP_FEE = 1;
         /// The account billed for this contract's rows. `sysio.swap` holds only the RAM
         /// its code needs, so its rows are billed to `sysio`, as `sysio.token`'s are.
         static constexpr name RAM_PAYER = "sysio"_n;

         using contract::contract;
         using orders = opp::swap_order::orders;
         using keeper_grants = opp::swap_order::keeper_grants;

         /// Permit one dapp to declare orders for the holder. A zero keeper revokes the grant.
         [[sysio::action]] void allowswap(name holder, name keeper);
         /// The dapp declares the terms and pays RAM. The proposal cannot spend before OPP approval.
         [[sysio::action]] void proposeord(name holder, name keeper, uint64_t id, asset input, asset min_return,
                                          uint64_t max_fee, opp::swap_order::order_settlement destination);
         /// Apply a finalized origin approval forwarded by the message channel.
         [[sysio::action]] void onsrcorder(name holder, uint64_t id, uint64_t chain_code,
                                          std::vector<char> terms_id, uint64_t credited, uint64_t token_code,
                                          std::vector<char> source_key);
         /// Apply authenticated, additive minimum reductions once in the committed source stream.
         [[sysio::action]] void onsrcupdate(name holder, uint64_t id, uint64_t chain_code,
                                           std::vector<char> terms_id, std::vector<char> source_key,
                                           uint64_t revision, uint64_t min_return_delta, uint64_t min_native_delta,
                                           bool cancelled);
         /// Queue the current conversion revision independently of the return.
         [[sysio::action]] void emitconv(name holder, uint64_t id);
         /// Apply additive reductions under holder@active without consuming an origin replay revision.
         [[sysio::action]] void updateorder(name holder, uint64_t id, uint64_t min_return_delta,
                                           uint64_t min_native_delta);

         /// Approve immutable terms for a swap of the holder's available shadow LIQ.
         [[sysio::action]] void authorder(name holder, uint64_t id, asset input, asset min_return,
                                         uint64_t max_fee, opp::swap_order::order_settlement destination);
         /// Cancel a pending order or an executed order's remaining conversion as its holder.
         /// Anyone can erase an expired order.
         [[sysio::action]] void cancelorder(name holder, uint64_t id);
         /// Execute an approved order with holder authority or, for an origin-approved order, keeper authority.
         [[sysio::action]] void execorder(name holder, uint64_t id);
         /// Finish the second AMM leg after the first leg's yield claim has run.
         [[sysio::action]] void finishorder(name holder, uint64_t id, extended_asset bridge);
         /// Record the net output of the authorized LIQ return.
         [[sysio::action]] void doneorder(name holder, uint64_t id, int64_t amount);
         /// Deployment configuration, required before anything else works. The fee
         /// authority is the account whose signature `changefee` requires for every
         /// pair that did not name its own at creation; governance executes approved
         /// proposals as `sysio`, so deployment sets it to `sysio`. The system token
         /// (WIRE) is the second leg of every pair, which is what lets a transfer be
         /// recognised without an index: a token is accepted if it is the system token
         /// or the first leg of the one pair it can form with it. Requires the
         /// contract's own authority.
         [[sysio::action]] void setconfig(name fee_authority, extended_symbol system_token);
         /// Create a pair, minting sqrt(pool1 * pool2) LP shares. `initial_pool2` must
         /// be in the system token; `initial_pool1` is the pair's own token, and since
         /// pairs are unique there is exactly one pair per such token. `initial_fee`
         /// may be anything in [0, MAX_FEE]. An empty `fee_authority` adopts the
         /// configured one; a name overrides it for this pair. `locked_shares` (in the
         /// new symbol, below the minted amount) are held by no account and can never
         /// be redeemed: they keep the pool from ever being emptied and bound how far
         /// the value of one share can be pushed. Seed-time attacks victimise the
         /// creator, so the size of the lock is the creator's call; zero is allowed.
         /// `yield_leg`, when set, must be the first leg and names it as a shadow
         /// token, making the pair a yield pool: the pool absorbs the WIRE yield
         /// distributed on the shadow it holds, and sells queued yield shadow through
         /// itself. Empty makes a plain pool. The pair's rows are billed to `sysio`.
         /// Both seeds must already be on deposit.
         /// The system token's always can be; the first leg has no pair yet, so its
         /// seed transfer must also carry this contract's authority.
         [[sysio::action]] void inittoken(name user, symbol new_symbol,
           extended_asset initial_pool1, extended_asset initial_pool2,
           int initial_fee, name fee_authority, asset locked_shares,
           std::optional<extended_symbol> yield_leg);
         /// Set a yield pool's tick parameters (fee authority): the horizon over which
         /// its queued yield is meant to sell, the hard ceiling on one clip as basis
         /// points of the pool's shadow side, and the least a clip may be. All three
         /// must be nonzero before tickyield runs.
         ///
         /// `clip_floor` is the sale GRANULARITY, in units of the shadow: how large a
         /// clip has to get before it is worth selling at all. Erring high costs
         /// nothing, because the clip scales with elapsed time and a higher floor only
         /// makes sales larger and rarer at the same average rate. It is not what
         /// guarantees a clip pays the pair's rate rather than MIN_SWAP_FEE -- that is
         /// `min_fee_bearing_output`, which `tickyield` enforces on the OUTPUT, where
         /// the condition does not move with the price. Sizing this one against that
         /// condition is still worth doing, since a floor below it just means ticks
         /// that quote and decline; at a 0.1% fee and a shadow near parity with the
         /// system token that is around 1000 units.
         ///
         /// It must stay under the depth cap, though: a floor above the cap caps every
         /// clip below the floor and the pair stops selling entirely.
         ///
         /// `depth_cap_bps` may not exceed the pair's fee, and `changefee` will not lower
         /// the fee below it. A sandwich around one tick pays only when the clip moves the
         /// price by more than the attacker's two fees, and a clip is at most
         /// `depth_cap_bps` of the shadow side it sells into, so none pays beyond a unit
         /// of rounding. `tickyield` holds the stored cap to the fee as well, so a
         /// zero-fee yield pool never sells.
         ///
         /// That bounds one tick, not the sale. A position held across several ticks pays
         /// the two fees once and collects every clip's move, so it gains once what sells
         /// during the hold exceeds about the fee's share of the shadow side. It carries
         /// the hold's price risk, and the lowered price is open to arbitrage. A longer
         /// horizon or a higher fee lengthens the hold.
         [[sysio::action]] void setyield(symbol_code pair_token,
           uint32_t conversion_horizon_sec, uint32_t depth_cap_bps, int64_t clip_floor);
         /// Settle the WIRE yield a yield pool is owed on the shadow it holds into the
         /// pool's other leg, minting nothing: the pool is credited now and the token's
         /// `claim` delivers the same amount in the same transaction (a mismatch fails
         /// it). Runs implicitly before every exchange, mint and burn, which are priced
         /// against the settled pool, so a client quoting `min_expected`, `max_asset*`
         /// or `min_asset*` adds the owed yield (see `owed_yield`) to the other leg
         /// first. This call lets anyone settle between them. No authorization is
         /// required.
         [[sysio::action]] void accrueyield(symbol_code pair_token);
         /// Announce that `from` is about to transfer exactly `quantity` of the pair's
         /// shadow to this contract as queued yield for the pool: the transfer, when it
         /// lands, fills the pair's reservoir instead of `from`'s deposit. One
         /// announcement per account is pending at a time; a new one replaces it, and
         /// while one is pending any other transfer from `from` is refused. Typed and
         /// memo-free, so a contract can do both steps inline in one transaction.
         /// Requires `from`'s authority. The row is billed to `sysio`.
         [[sysio::action]] void fundyield(name from, symbol_code pair_token, asset quantity);
         /// Drop `from`'s pending announcement and erase its row. Their transfers go
         /// back to being ordinary deposits. Announcing again replaces a pending row,
         /// so this is for leaving none at all. Requires `from`'s authority.
         [[sysio::action]] void cancelyield(name from);
         /// Sell one clip of a yield pool's reservoir through the pool and hand the
         /// proceeds to the shadow token's holders. The clip is the reservoir's share
         /// of the horizon elapsed since the last tick, floored, capped by
         /// `depth_cap_bps`, or the pair's fee if that is lower, of `last_tick_depth`
         /// or the current shadow side, whichever is smaller, and by what is queued; it is sold
         /// at the pool's own curve and fee, after the pool's owed yield has been
         /// settled, and the proceeds go out through the token's `addyield`, so the
         /// pool takes its own share back on the next accrual.
         ///
         /// A no-op when nothing is queued, when no time has elapsed, when the clip has
         /// not reached `min(clip_floor, queued)` yet, or when what the clip would
         /// fetch is under `min_fee_bearing_output`. Those last two are what make
         /// cranking every block harmless: a clip that does not clear them sells
         /// nothing AND leaves the clock alone, so the next tick measures a longer
         /// window and offers a proportionally larger clip. They no-op rather than
         /// fail on purpose -- a tick that asserted every block would accrue
         /// subjective CPU against the crank until the node stopped accepting the
         /// ticks that DO clear. A pair that has stopped selling is visible as a
         /// non-empty reservoir whose `last_tick` is not advancing, which is the same
         /// signal a depth cap under the clip floor gives.
         ///
         /// Requires `setyield` to have run. No authorization is required.
         [[sysio::action]] void tickyield(symbol_code pair_token);
         [[sysio::on_notify("*::transfer")]] void ontransfer(name from, name to, asset quantity, string memo);
         /// Erase `user`'s deposit row for `ext_symbol`, sending any balance to `to`.
         /// Deposit rows are billed to `sysio` and created by the first credit.
         [[sysio::action]] void closeext ( const name& user, const name& to, const extended_symbol& ext_symbol, string memo);
         [[sysio::action]] void withdraw(name user, name to, extended_asset to_withdraw, string memo);
         [[sysio::action]] void addliquidity(name user, asset to_buy, asset max_asset1, asset max_asset2);
         [[sysio::action]] void remliquidity(name user, asset to_sell, asset min_asset1, asset min_asset2);
         [[sysio::action]] void exchange( name user, symbol_code pair_token, extended_asset ext_asset_in, asset min_expected );
         /// Set the pair's fee to `newfee`, in [0, MAX_FEE] (fee authority). A yield
         /// pool's fee may not go below its `depth_cap_bps`; see `setyield`.
         [[sysio::action]] void changefee(symbol_code pair_token, int newfee);
         /// Bring the pair's cumulative-price accumulators up to the current block
         /// time without trading, so a reader can take an up-to-date snapshot. No
         /// authorization is required; the caller pays only the CPU.
         [[sysio::action]] void sync(symbol_code pair_token);

         [[sysio::action]] void transfer(const name& from, const name& to,
           const asset& quantity, const string&  memo );
         /// Erase `owner`'s empty pair-token balance row for `symbol`. Balance rows are billed to
         /// `sysio` and created by the first credit.
         [[sysio::action]] void close( const name& owner, const symbol& symbol );

      private:

         /// Refuse while the `sysio.andon` cord is pulled: the gate of every action that moves tokens.
         static void require_clear() { andon::check_clear(andon::ANDON_ACCOUNT); }

         // --- Keys ---

         /// Shared primary key, serialized identically for writers and readers.
         using pair_key = opp::swap_state::pair_key;

         /// An LP-token balance row, scoped by its owner: keyed by the symbol code.
         struct account_key {
            uint64_t symbol_code;
            SYSLIB_SERIALIZE(account_key, (symbol_code))
         };

         /// A deposit row, scoped by its owner: keyed by the deposited token's extended
         /// symbol, so a balance is one primary lookup and needs no surrogate id.
         struct extended_symbol_key {
            name     contract;
            uint64_t symbol;
            SYSLIB_SERIALIZE(extended_symbol_key, (contract)(symbol))
         };

         /// A pair's uniqueness row: keyed by its two legs, the lower (contract, symbol)
         /// first, so the same two tokens in either order resolve to one key.
         struct pair_identity_key {
            name     contract1;
            uint64_t symbol1;
            name     contract2;
            uint64_t symbol2;
            SYSLIB_SERIALIZE(pair_identity_key, (contract1)(symbol1)(contract2)(symbol2))
         };

         /// A pending yield payout: keyed by the shadow contract that owes it, which is
         /// the `from` of the transfer that will settle it.
         struct contract_key {
            name contract;
            SYSLIB_SERIALIZE(contract_key, (contract))
         };

         /// A pending yield funding: keyed by the account that announced it, which is
         /// the `from` of the transfer that will fill it.
         struct funder_key {
            name funder;
            SYSLIB_SERIALIZE(funder_key, (funder))
         };

         // --- Rows ---

         /// Contract-wide configuration, set on deployment by `setconfig`.
         struct [[sysio::table("swapconfig")]] swap_config {
            name            fee_authority;
            extended_symbol system_token;   ///< the second leg of every pair
            SYSLIB_SERIALIZE(swap_config, (fee_authority)(system_token))
         };

         struct [[sysio::table("accounts")]] account {
            asset balance;
            SYSLIB_SERIALIZE(account, (balance))
         };

         struct [[sysio::table("evodexacnts")]] evodex_account {
            extended_asset balance;
            SYSLIB_SERIALIZE(evodex_account, (balance))
         };

         /// Shared AMM pair row; alias declares the table owned by this contract.
         using currency_stats = opp::swap_state::currency_stats;

         /// A yield payout the contract has claimed and credited to `pair` but not yet
         /// received. `quantity` is what the shadow contract's `claim` must deliver,
         /// computed from the token's public state before the call; the transfer that
         /// delivers it is matched against this row and the row erased. A row that
         /// outlives its transaction means the token paid something else, and blocks
         /// every further accrual through that contract until it is understood.
         struct [[sysio::table("yieldpayouts")]] payout_receipt {
            symbol_code    pair;
            extended_asset quantity;
            SYSLIB_SERIALIZE(payout_receipt, (pair)(quantity))
         };

         /// A yield funding announced by `fundyield` and not yet delivered: the
         /// transfer from the funder that matches `quantity` fills `pair`'s reservoir
         /// and erases the row.
         struct [[sysio::table("yieldfunds")]] fund_receipt {
            symbol_code    pair;
            extended_asset quantity;
            SYSLIB_SERIALIZE(fund_receipt, (pair)(quantity))
         };

         /// A yield pool's reservoir: the shadow queued to be sold through the pool,
         /// held by the contract but in no pool and no deposit. Its own row rather
         /// than a deposit row under a synthetic owner, so no account name can ever
         /// alias it. Exists for yield pools only, from creation.
         struct [[sysio::table("reservoirs")]] reservoir {
            extended_asset balance;
            SYSLIB_SERIALIZE(reservoir, (balance))
         };

         struct [[sysio::table("evoindex")]] pair_index {
            symbol evo_symbol;
            SYSLIB_SERIALIZE(pair_index, (evo_symbol))
         };

         /// Shared cumulative-price row.
         using price_accumulator = opp::swap_state::price_accumulator;

         // --- Tables ---

         using swapconfig_t = kv::global<"swapconfig"_n, swap_config>;
         using accounts    = kv::scoped_table<"accounts"_n,    account_key,         account>;
         using evodexacnts = kv::scoped_table<"evodexacnts"_n, extended_symbol_key, evodex_account>;
         using stats       = opp::swap_state::stats;
         using evoindexes  = kv::table<"evoindex"_n,   pair_identity_key, pair_index>;
         using priceaccums = opp::swap_state::priceaccums;
         using yieldpayouts = kv::table<"yieldpayouts"_n, contract_key, payout_receipt>;
         using yieldfunds   = kv::table<"yieldfunds"_n,   funder_key,   fund_receipt>;
         using reservoirs   = kv::table<"reservoirs"_n,   pair_key,     reservoir>;
         // (The shadow token's own tables are read through aliases local to the
         // implementation file: an alias declared here would make the ABI generator
         // list them as this contract's.)

         /// The deployment configuration, or a check failure before `setconfig` has run.
         swap_config configured() const;
         /// Refuse a transfer of anything this contract does not trade: `token` must be
         /// the system token or the first leg of the pair it forms with the system
         /// token (one lookup in the pair index, no table of its own). A first leg's
         /// seed lands before its pair exists, so a transfer carrying this contract's
         /// authority, the authority that creates pairs, is accepted regardless.
         void require_deposit_token(const extended_symbol& token) const;
         /// The deposit-row key of an extended symbol.
         static extended_symbol_key key_of(const extended_symbol& ext_symbol);
         /// The uniqueness-row key of a pair, in canonical leg order.
         static pair_identity_key identity_of(const extended_symbol& a, const extended_symbol& b);
         /// The pair's shadow leg, or a check failure on a plain pool: every yield path starts here.
         static const extended_symbol& require_yield_leg(const currency_stats& token);
         /// The pool holding `leg`; `leg` must be one of the pair's legs.
         static const extended_asset& pool_of(const currency_stats& token, const extended_symbol& leg);
         /// The pool holding the leg that is NOT `leg`; `leg` must be one of the pair's legs.
         static const extended_asset& other_pool(const currency_stats& token, const extended_symbol& leg);
         /// Restart the horizon clock of the pair at `key`: the next clip is measured
         /// from now.
         void restart_tick_clock(const pair_key& key);
         /// The WIRE this contract is owed right now on the shadow it holds, from the
         /// token's public state: `shadow::owed` over the contract's row and the current
         /// index. Zero when the token has no index row or a zero index (it has never
         /// distributed, so a plain token in a yield leg owes nothing), or when the
         /// contract has no row in it.
         uint64_t owed_yield(const extended_symbol& shadow) const;
         /// Settle the owed yield of a yield pool into its other leg without minting:
         /// credit the pool, record the receipt keyed by the shadow contract, and call
         /// the token's `claim` inline; the transfer it sends lands in `ontransfer`
         /// against the receipt. A plain pool, or nothing owed, changes nothing.
         /// Returns the pair row as it now stands, for a caller that goes on to price.
         ///
         /// At most ONCE per action. The inline `claim` settles the token's row only
         /// after this returns, so a second call inside the same action reads the same
         /// owed amount and collides with the receipt the first one left.
         currency_stats accrue(const pair_key& key, const currency_stats& token);

         /// Credit (positive) or debit (negative) `value` to `owner`'s deposit of its token.
         /// The first credit creates the row, billed to `sysio`; a debit needs the balance.
         void add_signed_ext_balance( const name& owner, const extended_asset& value );
         void add_signed_liq(name user, asset to_buy, bool is_buying, asset max_asset1, asset max_asset2);
         void memoexchange(name user, extended_asset ext_asset_in, string_view details);
         /// What paying `amount_in` into a pool holding `pool_in` of the paid leg and
         /// `pool_out` of the other fetches, at `fee` in 1/FEE_DENOMINATOR units: the
         /// constant-product quote floored (amm::out_given_in at equal weights), less
         /// the pair's fee. Pure and side-effect free, so `tickyield` can ask what a
         /// clip would fetch without moving anything. Returns 0 on degenerate input.
         static int64_t quote_out(int64_t pool_in, int64_t pool_out, int64_t amount_in, int fee);
         /// Least output at which the pair's own rate is the fee a trade pays. The fee
         /// decomposition floors, so below FEE_DENOMINATOR/fee units the proportional
         /// fee is zero and MIN_SWAP_FEE binds instead: an output of 2 pays half of
         /// itself. Stated in output units, which is the only place the condition is
         /// price-independent.
         static int64_t min_fee_bearing_output(int fee);
         /// Whether a clip ceiling of `depth_cap_bps` is within `fee`, the bound
         /// `setyield` and `changefee` hold on a yield pool (see `setyield`). Both are
         /// in ten-thousandths, so they compare directly.
         static bool cap_within_fee(uint32_t depth_cap_bps, int fee);
         static_assert( uint32_t(FEE_DENOMINATOR) == opp::amm::BPS_TOTAL,
                        "cap_within_fee compares a fee and a depth cap in the same unit" );
         /// Settle an exact-input swap of `paying` through the pair `evo_token`: the
         /// output is the constant-product quote (amm::out_given_in at equal weights)
         /// net of the pair's fee (amm::split_wire_fee, at least MIN_SWAP_FEE when the
         /// rate and the quote are both nonzero), and must reach `min_expected`.
         /// Moves the pools and returns the extended asset the user receives.
         extended_asset process_exch(symbol_code evo_token, extended_asset paying, asset min_expected);
         /// Liquidity pricing for one leg: what `x` shares are worth of a pool side
         /// holding `y` against a supply of `z`, signed the way `add_signed_liq` reads
         /// it -- positive is a leg the user pays, negative one they receive. The
         /// proportional slice itself is amm::in_given_shares / amm::out_given_shares,
         /// which round the pool's way; this adds the sign, the bounds that keep the
         /// result inside an asset, and `fee` (in 1/FEE_DENOMINATOR units) of that
         /// amount, rounded up.
         int64_t compute(int64_t x, int64_t y, int64_t z, int fee);
         /// The liquidity fee: `fee`/FEE_DENOMINATOR of `amount`, rounded up so a
         /// non-zero amount never pays a zero fee. `amount` must be nonnegative.
         static int128_t ceil_fee(int128_t amount, int fee);
         /// Advance the pair's accumulators by `token`'s current spot prices times
         /// the time since the last update. Must run BEFORE the pools change, so the
         /// interval is weighted at the price that actually held during it.
         void update_price_accumulators(const currency_stats& token);
         /// Index the pair `evo_symbol` by its two legs, billed to `sysio`. Fails if those two legs, in
         /// either order, already form a pair.
         void placeindex(symbol evo_symbol, const extended_asset& pool1, const extended_asset& pool2);
         /// Credit `value` to `owner`'s pair-token balance, creating the row; billed to `sysio`.
         void add_balance( const name& owner, const asset& value );
         /// Debit `value` from `owner`'s pair-token balance; billed to `sysio`.
         void sub_balance( const name& owner, const asset& value );
   };
}
