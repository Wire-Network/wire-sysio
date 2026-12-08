set(TARGET_LIB_NAME outpost_ethereum_client_plugin)

plugin_target(
        ${TARGET_LIB_NAME}
        LIBRARIES
        chain_plugin
        opp_client_config
        outpost_client_plugin
        signature_provider_manager_plugin
)
