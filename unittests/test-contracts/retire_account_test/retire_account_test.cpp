#include "retire_account_test.hpp"

#include <sysio/action.hpp>
#include <sysio/crypto.hpp>
#include <sysio/privileged.hpp>
#include <sysio/system.hpp>

#include <tuple>

using namespace sysio;

namespace {
/// The chain's `key_weight`, `permission_level_weight` and `authority`, as `sysio::newaccount` reads them.
struct key_weight {
   public_key key;
   uint16_t   weight;
   SYSLIB_SERIALIZE(key_weight, (key)(weight))
};
struct permission_level_weight {
   permission_level permission;
   uint16_t         weight;
   SYSLIB_SERIALIZE(permission_level_weight, (permission)(weight))
};
struct authority {
   uint32_t                             threshold;
   std::vector<key_weight>              keys;
   std::vector<permission_level_weight> accounts;
   SYSLIB_SERIALIZE(authority, (threshold)(keys)(accounts))
};

/// Queues `sysio::retireacct` for `account`, authorized by the privileged contract `self`.
void send_retire(name self, name account) {
   action(permission_level{self, "active"_n}, "sysio"_n, "retireacct"_n, std::make_tuple(account)).send();
}
} // namespace

void retire_account_test::retire(name account) {
   send_retire(get_self(), account);
}

void retire_account_test::retiremany(const std::vector<name>& accounts) {
   for (const name account : accounts)
      send_retire(get_self(), account);
}

void retire_account_test::retirethen(name account) {
   send_retire(get_self(), account);
   action(permission_level{account, "active"_n}, get_self(), "ping"_n, std::make_tuple(account)).send();
}

void retire_account_test::mkaccount(name account) {
   const authority auth{1, {}, {{permission_level{get_self(), "active"_n}, 1}}};
   action(permission_level{get_self(), "active"_n}, "sysio"_n, "newaccount"_n,
          std::make_tuple(get_self(), account, auth, auth))
      .send();
}

void retire_account_test::setlimits(name account, int64_t ram_bytes, int64_t net_weight, int64_t cpu_weight) {
   sysio::set_resource_limits(account, ram_bytes, net_weight, cpu_weight);
}

void retire_account_test::checkres(name account, int64_t ram_usage, int64_t ram_bytes, int64_t net_weight,
                                   int64_t cpu_weight) {
   check(sysio::get_ram_usage(account) == ram_usage, "unexpected RAM usage");
   int64_t ram = 0;
   int64_t net = 0;
   int64_t cpu = 0;
   sysio::get_resource_limits(account, ram, net, cpu);
   check(ram == ram_bytes && net == net_weight && cpu == cpu_weight, "unexpected resource limits");
}

void retire_account_test::store(uint64_t id, name payer) {
   rows_table rows(get_self(), get_self().value);
   rows.emplace(payer, [&](row& r) { r.id = id; });
}

void retire_account_test::erase(uint64_t id) {
   rows_table rows(get_self(), get_self().value);
   rows.erase(rows.require_find(id, "no such row"));
}

void retire_account_test::setabiof(name account) {
   action(permission_level{account, "active"_n}, "sysio"_n, "setabi"_n,
          std::make_tuple(account, std::vector<char>{}))
      .send();
}

void retire_account_test::ping(name account) {
   require_recipient(account);
}
