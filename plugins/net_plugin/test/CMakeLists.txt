add_executable( test_net_plugin
        abandoned_dial_unittest.cpp
        abandoned_sync_peers_unittest.cpp
        auto_bp_peering_unittest.cpp
        block_from_the_future_unittest.cpp
        block_nack_default_unittest.cpp
        block_sync_rate_limiter_unittest.cpp
        block_notice_unittest.cpp
        connection_type_unittest.cpp
        handshake_repeat_unittest.cpp
        highest_reachable_block_unittest.cpp
        local_txn_cache_unittest.cpp
        message_rate_limiter_unittest.cpp
        rate_limit_parse_unittest.cpp
        net_msg_wire_unittest.cpp
        p2p_connection_counts_unittest.cpp
        peer_auth_unittest.cpp
        peer_scoring_unittest.cpp
        queued_buffer_unittest.cpp
        subnet_mask_unittest.cpp
        sync_ahead_unittest.cpp
        main.cpp
)
target_link_libraries( test_net_plugin net_plugin sysio_testing sysio_chain_wrap ${CMAKE_DL_LIBS} )
target_include_directories( test_net_plugin PRIVATE ${CMAKE_SOURCE_DIR}/tests )
add_p_test(NAME test_net_plugin PORT_LEASE COMMAND plugins/net_plugin/test/test_net_plugin)
