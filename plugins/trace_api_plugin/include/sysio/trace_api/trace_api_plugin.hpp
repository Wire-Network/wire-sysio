#pragma once
#include <sysio/chain/application.hpp>
#include <sysio/chain_plugin/chain_plugin.hpp>
#include <sysio/http_plugin/http_plugin.hpp>

namespace sysio {
   /**
    * Plugin that captures chain traces and serves them over HTTP.
    */
   class trace_api_plugin : public appbase::plugin<trace_api_plugin> {
   public:
      APPBASE_PLUGIN_REQUIRES((chain_plugin)(http_plugin))

      trace_api_plugin();
      virtual ~trace_api_plugin();

      virtual void set_program_options(appbase::options_description& cli, appbase::options_description& cfg) override;

      void plugin_initialize(const appbase::variables_map& options);
      void plugin_startup();
      void plugin_shutdown();

      void handle_sighup() override;

   private:
      std::shared_ptr<struct trace_api_plugin_impl>     my;
      std::shared_ptr<struct trace_api_rpc_plugin_impl> rpc;
   };
}
