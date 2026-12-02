#include "retire_account_test.hpp"

#include <sysio/action.hpp>
#include <sysio/privileged.hpp>
#include <sysio/system.hpp>

#include <tuple>

using namespace sysio;

int64_t retire_account_test::retire(name account, name payer) {
   return sysio::retire_account(account, payer);
}

int64_t retire_account_test::retiremany(const std::vector<name>& accounts, name payer) {
   int64_t remaining = 0;
   for (const name account : accounts)
      remaining += sysio::retire_account(account, payer);
   return remaining;
}

void retire_account_test::retthenlim(name account, name payer) {
   sysio::retire_account(account, payer);
   sysio::set_resource_limits(account, 0, 0, 0);
}

int64_t retire_account_test::limthenret(name account, name payer) {
   sysio::set_resource_limits(account, 0, 0, 0);
   return sysio::retire_account(account, payer);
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

void retire_account_test::retireself(name payer) {
   sysio::retire_account(get_self(), payer);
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

void retire_account_test::onping(name) {
   sysio::retire_account(get_first_receiver(), get_self());
}
