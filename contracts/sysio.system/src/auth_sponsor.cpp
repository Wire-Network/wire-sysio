#include <sysio.system/auth_sponsor.hpp>
#include <sysio.system/sysio.system.hpp>

#include <sysio/privileged.hpp>
#include <sysio/system.hpp>

#include <algorithm>
#include <array>
#include <optional>
#include <variant>

namespace sysiosystem {

   namespace {

      /// Both sponsorship tables key their rows by one `uint64_t`.
      constexpr uint64_t row_key_bytes = sizeof(uint64_t);

      /// Whether sysio sponsors `account` at all: not sysio or an account under its prefix (`name::prefix()`, the
      /// rule the chain uses for sysio.* privileges), not privileged, and not unlimited. Moving bytes onto an unlimited
      /// limit would leave a small finite one.
      bool sponsorable(name self, name account) {
         return account.prefix() != self && !sysio::is_privileged(account) && ram_limit(account) >= 0;
      }

      /// What the chain bills sysio for a sponsorship row holding `value`.
      template <typename T>
      int64_t row_ram(const T& value) {
         return static_cast<int64_t>(row_key_bytes + sysio::pack_size(value) + auth_sponsor::kv_row_overhead_ram);
      }

      /// The chain's `heap_size` for a key: what it holds outside the key's element. Fixed-size keys (K1, R1, EM,
      /// Ed25519) live inside it. WebAuthn keeps its packed form in a chainbase string, and a `shared_bytes` key
      /// (BLS) its bytes without the presence flag CDT packs. A new key type fails to compile here until it is mapped.
      struct key_heap_ram {
         template <std::size_t Size>
         uint64_t operator()(const std::array<uint8_t, Size>&) const {
            return 0;
         }

         uint64_t operator()(const sysio::webauthn_public_key& key) const {
            return auth_sponsor::heap_key_ram(sysio::pack_size(key));
         }

         template <std::size_t Size>
         uint64_t operator()(const sysio::shared_bytes<Size>&) const {
            return auth_sponsor::heap_key_ram(Size);
         }
      };

      /// What the chain bills a permission holding `auth` (`billable_ram_size`).
      uint64_t billed_ram(const authority& auth) {
         uint64_t heap_bytes = 0;
         for (const key_weight& k : auth.keys)
            heap_bytes += std::visit(key_heap_ram{}, k.key);
         return auth_sponsor::permission_ram(auth.keys.size(), heap_bytes, auth.accounts.size());
      }

      /// What sysio sponsors for `permission` billed at `billed`: all of it, except owner and active, which the
      /// account holds a one-key authority of from creation.
      uint64_t sponsorable_ram(name permission, uint64_t billed) {
         if (permission != system_contract::owner_permission && permission != system_contract::active_permission)
            return billed;
         return billed > auth_sponsor::creation_baseline_ram ? billed - auth_sponsor::creation_baseline_ram : 0;
      }

      /// The rows one hook reads and writes for one account.
      struct sponsorship {
         name                            self;         ///< the sysio.system account, which pays
         name                            account;      ///< the sponsored account
         auth_sponsorship_table          table;        ///< ledger of every sponsored account
         std::optional<auth_sponsorship> stored;       ///< `account`'s row as stored, if any
         auth_sponsorship                row;          ///< `account`'s row as this hook leaves it
         auth_sponsor_state_global       state_global; ///< totals singleton
         auth_sponsor_state              state;        ///< totals as this hook leaves them
         auth_sponsor_config             config;       ///< governance settings

         sponsorship(name self_account, name sponsored_account)
            : self(self_account)
            , account(sponsored_account)
            , table(self_account)
            , stored(table.try_get(authspons_key{sponsored_account.value}))
            , row(stored.value_or(auth_sponsorship{.account = sponsored_account}))
            , state_global(self_account)
            , state(state_global.get_or_default(auth_sponsor_state{}))
            , config(auth_sponsor_config_global(self_account).get_or_default(auth_sponsor_config{})) {}

         /// `permission`'s entry in `row`, or `row.permissions.end()`.
         std::vector<sponsored_permission>::iterator find_permission(name permission) {
            return std::find_if(row.permissions.begin(), row.permissions.end(),
                                [&](const sponsored_permission& p) { return p.permission == permission; });
         }

         /// The link for `code::type` in `row`, or `row.links.end()`.
         std::vector<sponsored_link>::iterator find_link(name code, name type) {
            return std::find_if(row.links.begin(), row.links.end(),
                                [&](const sponsored_link& l) { return l.code == code && l.type == type; });
         }

         /// Bytes sponsored for the account in `row`, permissions and links together.
         uint64_t sponsored_bytes() const {
            uint64_t bytes = row.links.size() * uint64_t{auth_sponsor::link_ram};
            for (const sponsored_permission& p : row.permissions)
               bytes += p.bytes;
            return bytes;
         }

         /// What the allowance leaves for an entry holding `held` of the account's sponsored bytes.
         uint64_t room_for(uint64_t held) const {
            const uint64_t others = sponsored_bytes() - held;
            return others < config.max_account_bytes ? config.max_account_bytes - others : 0;
         }

         /// How much sysio's own RAM grows when `row` and the totals are written.
         int64_t row_growth() const {
            const int64_t stored_ram = stored ? row_ram(*stored) : 0;
            const int64_t state_ram  = state_global.exists() ? 0 : row_ram(state);
            return row_ram(row) - stored_ram + state_ram;
         }

         /// Whether sysio can move `bytes` more to the account while its own rows grow by `growth`.
         bool can_fund(uint64_t bytes, int64_t growth) const {
            const int64_t limit = ram_limit(self);
            if (limit < 0)
               return false;
            // sysio's usage decides only whether to sponsor, never how much. A transaction can move it for a while,
            // and then at worst that transaction fails at its end, or its account pays as without sponsorship.
            const int64_t free_ram = limit - get_ram_usage(self);
            return free_ram >= static_cast<int64_t>(bytes) + growth;
         }

         /// Move `bytes` of sysio's RAM quota to the account.
         void gift(uint64_t bytes) {
            transfer_ram(self, account, bytes);
            state.total_bytes += bytes;
         }

         /// Move `bytes` back to sysio. An account or sysio that has since become unlimited keeps its limit: moving
         /// bytes onto -1 would make it finite.
         void give_back(uint64_t bytes) {
            if (ram_limit(account) >= 0 && ram_limit(self) >= 0)
               transfer_ram(account, self, bytes);
            state.total_bytes -= std::min(state.total_bytes, bytes);
         }

         /// Record `bytes` for `permission` in `row`, dropping its entry at zero.
         void record(name permission, uint32_t bytes) {
            auto entry = find_permission(permission);
            if (entry == row.permissions.end())
               row.permissions.push_back(sponsored_permission{.permission = permission, .bytes = bytes});
            else if (bytes == 0)
               row.permissions.erase(entry);
            else
               entry->bytes = bytes;
         }

         /// Write the account's row, erasing it once empty, and the totals.
         void save() {
            const authspons_key key{account.value};
            if (row.permissions.empty() && row.links.empty()) {
               if (stored)
                  table.erase(key);
            } else {
               table.set(self, key, row);
            }
            state_global.set(state, self);
         }
      };

   } // namespace

   void sponsor_permission(name self, name account, name permission, const authority& auth) {
      const uint64_t target = sponsorable_ram(permission, billed_ram(auth));
      sponsorship s(self, account);
      const auto     entry    = s.find_permission(permission);
      const uint32_t recorded = entry == s.row.permissions.end() ? 0 : entry->bytes;
      // Growth stops at the allowance, but a lowered allowance never takes back what is recorded. The result is at
      // most max(recorded, max_account_bytes), so it fits the record.
      const auto bytes = static_cast<uint32_t>(std::min(target, std::max<uint64_t>(recorded, s.room_for(recorded))));
      if (bytes == recorded)
         return;
      if (bytes < recorded) {
         // The authority shrank, and the chain freed at least the difference in this action.
         s.give_back(recorded - bytes);
         s.record(permission, bytes);
         s.save();
         return;
      }
      if (!sponsorable(self, account))
         return;
      s.record(permission, bytes);
      if (!s.can_fund(bytes - recorded, s.row_growth()))
         return; // the account pays the difference
      s.gift(bytes - recorded);
      s.save();
   }

   void reclaim_permission(name self, name account, name permission) {
      sponsorship s(self, account);
      auto entry = s.find_permission(permission);
      if (entry == s.row.permissions.end())
         return;
      const uint32_t bytes = entry->bytes;
      s.row.permissions.erase(entry);
      s.give_back(bytes);
      s.save();
   }

   void sponsor_link(name self, name account, name code, name type) {
      sponsorship s(self, account);
      const bool sponsored = s.find_link(code, type) != s.row.links.end();
      if (sponsored || !sponsorable(self, account) || s.room_for(0) < auth_sponsor::link_ram)
         return;
      s.row.links.push_back(sponsored_link{.code = code, .type = type});
      if (!s.can_fund(auth_sponsor::link_ram, s.row_growth()))
         return;
      s.gift(auth_sponsor::link_ram);
      s.save();
   }

   void reclaim_link(name self, name account, name code, name type) {
      sponsorship s(self, account);
      auto entry = s.find_link(code, type);
      if (entry == s.row.links.end())
         return;
      s.row.links.erase(entry);
      s.give_back(auth_sponsor::link_ram);
      s.save();
   }

   void system_contract::setauthspon(uint32_t max_account_bytes) {
      require_auth(get_self());
      auth_sponsor_config_global(get_self())
         .set(auth_sponsor_config{.max_account_bytes = max_account_bytes}, get_self());
   }

} // namespace sysiosystem
