#include <sysio.system/auth_sponsor.hpp>
#include <sysio.system/sysio.system.hpp>

#include <sysio/privileged.hpp>
#include <sysio/system.hpp>

#include <algorithm>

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
            if (free_ram < static_cast<int64_t>(bytes) + growth)
               return false;
            if (!config.max_total_bytes)
               return true;
            const uint64_t ceiling = *config.max_total_bytes;
            return state.total_bytes <= ceiling && bytes <= ceiling - state.total_bytes;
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

   void sponsor_permission(name self, name account, name permission, uint32_t gift) {
      if (permission == system_contract::owner_permission || permission == system_contract::active_permission)
         return;
      sponsorship s(self, account);
      auto entry = std::find_if(s.row.permissions.begin(), s.row.permissions.end(),
                                [&](const sponsored_permission& p) { return p.permission == permission; });
      if (entry != s.row.permissions.end()) {
         if (gift == entry->bytes)
            return;
         if (gift < entry->bytes) {
            // The authority shrank, and the chain freed at least the difference in this action.
            s.give_back(entry->bytes - gift);
         } else {
            const uint64_t extra = gift - entry->bytes;
            if (!sponsorable(self, account) || !s.can_fund(extra, 0))
               return; // the account pays the difference
            s.gift(extra);
         }
         entry->bytes = gift;
         s.save();
         return;
      }
      if (!sponsorable(self, account) || s.row.permissions.size() >= s.config.max_permissions)
         return;
      s.row.permissions.push_back(sponsored_permission{.permission = permission, .bytes = gift});
      if (!s.can_fund(gift, s.row_growth()))
         return;
      s.gift(gift);
      s.save();
   }

   void reclaim_permission(name self, name account, name permission) {
      sponsorship s(self, account);
      auto entry = std::find_if(s.row.permissions.begin(), s.row.permissions.end(),
                                [&](const sponsored_permission& p) { return p.permission == permission; });
      if (entry == s.row.permissions.end())
         return;
      const uint32_t bytes = entry->bytes;
      s.row.permissions.erase(entry);
      s.give_back(bytes);
      s.save();
   }

   void sponsor_link(name self, name account, name code, name type) {
      sponsorship s(self, account);
      const bool sponsored = std::any_of(s.row.links.begin(), s.row.links.end(),
                                         [&](const sponsored_link& l) { return l.code == code && l.type == type; });
      if (sponsored || !sponsorable(self, account) || s.row.links.size() >= s.config.max_links)
         return;
      s.row.links.push_back(sponsored_link{.code = code, .type = type});
      if (!s.can_fund(auth_sponsor::link_ram, s.row_growth()))
         return;
      s.gift(auth_sponsor::link_ram);
      s.save();
   }

   void reclaim_link(name self, name account, name code, name type) {
      sponsorship s(self, account);
      auto entry = std::find_if(s.row.links.begin(), s.row.links.end(),
                                [&](const sponsored_link& l) { return l.code == code && l.type == type; });
      if (entry == s.row.links.end())
         return;
      s.row.links.erase(entry);
      s.give_back(auth_sponsor::link_ram);
      s.save();
   }

   void system_contract::setauthspon(uint32_t max_permissions, uint32_t max_links,
                                     const std::optional<uint64_t>& max_total_bytes) {
      require_auth(get_self());
      auth_sponsor_config_global(get_self())
         .set(auth_sponsor_config{.max_permissions = max_permissions,
                                  .max_links       = max_links,
                                  .max_total_bytes = max_total_bytes},
              get_self());
   }

} // namespace sysiosystem
