#include <sysio/action.hpp>
#include <sysio/asset.hpp>
#include <sysio/contract.hpp>
#include <sysio/name.hpp>
#include <sysio/permission.hpp>

#include <sysio.opp.common/wire_asset.hpp>

#include <string>
#include <tuple>

/// WNS-100 eligibility-callback regression helper.
///
/// Deployed onto a `sysio.opreg` operator account. `opreg::deposit` credits the
/// operator, queues its WIRE pull through `sysio.token::transfer` (which notifies
/// the `from` account -- this contract), and then queues the eligibility callback.
/// The handler withdraws the whole deposit from that notification, which runs
/// before the queued callback, so the callback must decide from the live row
/// rather than from the eligibility the deposit saw.
class [[sysio::contract]] reenter_withdraw : public sysio::contract {
public:
   using contract::contract;

   /// On the deposit's outgoing WIRE transfer to `sysio.opreg`, queue a withdrawal of the amount moved.
   [[sysio::on_notify("sysio.token::transfer")]]
   void on_transfer(sysio::name from, sysio::name to, sysio::asset quantity, std::string memo) {
      if (from != get_self() || to != sysio::name("sysio.opreg"))
         return;
      sysio::action(sysio::permission_level{get_self(), sysio::name("active")}, sysio::name("sysio.opreg"),
                    sysio::name("withdraw"),
                    std::make_tuple(get_self(), sysio::opp::wire::token_code, static_cast<uint64_t>(quantity.amount)))
         .send();
   }
};
