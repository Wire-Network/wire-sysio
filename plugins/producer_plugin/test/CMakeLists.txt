add_executable( test_producer_plugin
        test_production_pause_vote_tracker.cpp
        test_trx_full.cpp
        test_trx_queue_full.cpp
        test_block_metrics.cpp
        test_options.cpp
        test_block_timing_util.cpp
        test_disallow_delayed_trx.cpp
        test_incoming_trx_limits.cpp
        test_mockable_timers.cpp
        test_received_block.cpp
        test_round_block_status.cpp
        test_subjective_bills.cpp
        main.cpp
        )
target_link_libraries( test_producer_plugin producer_plugin sysio_testing sysio_chain_wrap )
add_p_test(NAME test_producer_plugin COMMAND plugins/producer_plugin/test/test_producer_plugin)
