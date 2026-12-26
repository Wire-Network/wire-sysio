#include <sysio/action.hpp>
#include <sysio/asset.hpp>
#include <sysio/contract.hpp>

#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

/// Runs sysio.synd's permissionless queue step from inside the holder's own payment to sysio.synd.
class [[sysio::contract]] reenter_crank : public sysio::contract {
public:
   using contract::contract;

   /// The step needs no authority, so the holder grants its code none.
   [[sysio::on_notify("sysio.liq::transfer")]]
   void on_transfer(sysio::name from, sysio::name to, sysio::asset quantity, std::string memo) {
      constexpr sysio::name synd_account{"sysio.synd"};
      constexpr uint32_t    limit = 16;
      if (from != get_self() || to != synd_account) return;
      sysio::action(std::vector<sysio::permission_level>{}, synd_account, sysio::name{"crank"}, std::make_tuple(limit))
         .send();
   }
};
