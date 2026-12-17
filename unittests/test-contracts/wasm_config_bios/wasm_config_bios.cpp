#include <sysio/contract.hpp>
#include <sysio/privileged.hpp>

/// Sets the limits on contract WebAssembly modules, deployed on the system account by wasm_config_tests.
class [[sysio::contract]] wasm_config_bios : public sysio::contract {
 public:
   using contract::contract;

   /// Sets the limits to `cfg`.
   [[sysio::action]] void setwparams(const sysio::wasm_parameters& cfg) {
      sysio::set_wasm_parameters(cfg);
   }
};
