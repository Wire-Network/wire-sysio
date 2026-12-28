include_directories( "${CMAKE_SOURCE_DIR}/plugins/wallet_plugin/include" )

# Port-lease wrapper for network tests (see cmake/test-helpers.cmake) and its self-tests. The self-tests use private
# registries (the stress test uses the host registry), so they run unwrapped in the long-running lane.
configure_file(bind_registry.py bind_registry.py COPYONLY)
configure_file(bind_registry_register.py bind_registry_register.py COPYONLY)
configure_file(bind_registry_test.py bind_registry_test.py COPYONLY)
configure_file(bind_registry_stress_test.py bind_registry_stress_test.py COPYONLY)
add_lr_test(NAME bind_registry_test NO_PORT_LEASE COMMAND "${SYSIO_TEST_PYTHON}" tests/bind_registry_test.py -v TIMEOUT 1800)
add_lr_test(NAME bind_registry_stress_test NO_PORT_LEASE COMMAND "${SYSIO_TEST_PYTHON}" tests/bind_registry_stress_test.py TIMEOUT 1800)
set_property(TEST bind_registry_test bind_registry_stress_test APPEND PROPERTY LABELS bind_registry_tests)
# The stress test binds thousands of host-registry ports at once: never alongside another test.
set_tests_properties(bind_registry_stress_test PROPERTIES RUN_SERIAL TRUE)

if( DONT_SKIP_TESTS )
  add_compile_definitions(RUN_FAILING_TESTS=TRUE)
endif()

file(GLOB UNIT_TESTS RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}" CONFIGURE_DEPENDS "*.cpp")
list(REMOVE_ITEM UNIT_TESTS ship_client.cpp)
list(REMOVE_ITEM UNIT_TESTS ship_streamer.cpp)

add_executable( plugin_test ${UNIT_TESTS} )
target_link_libraries( plugin_test sysio_testing sysio_chain_wrap chainbase chain_plugin producer_plugin wallet_plugin fc state_history ${PLATFORM_SPECIFIC_LIBS} )

target_include_directories( plugin_test PUBLIC
                            ${CMAKE_SOURCE_DIR}/plugins/net_plugin/include
                            ${CMAKE_SOURCE_DIR}/plugins/chain_plugin/include
                            ${CMAKE_SOURCE_DIR}/plugins/snapshot_api_plugin/include
                            ${CMAKE_SOURCE_DIR}/unittests
                            ${CMAKE_BINARY_DIR}/unittests/include/ )

configure_file(${CMAKE_CURRENT_SOURCE_DIR}/block_log_util_test.py ${CMAKE_CURRENT_BINARY_DIR}/block_log_util_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/block_log_retain_blocks_test.py ${CMAKE_CURRENT_BINARY_DIR}/block_log_retain_blocks_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/cluster_launcher.py ${CMAKE_CURRENT_BINARY_DIR}/cluster_launcher.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/bootstrap_order_test.py ${CMAKE_CURRENT_BINARY_DIR}/bootstrap_order_test.py COPYONLY)
configure_file(
   ${CMAKE_CURRENT_SOURCE_DIR}/genesis_timestamp_test.py
   ${CMAKE_CURRENT_BINARY_DIR}/genesis_timestamp_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/bootstrap_disconnect_test.py ${CMAKE_CURRENT_BINARY_DIR}/bootstrap_disconnect_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/distributed-transactions-test.py ${CMAKE_CURRENT_BINARY_DIR}/distributed-transactions-test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/sysio_util_bls_test.py ${CMAKE_CURRENT_BINARY_DIR}/sysio_util_bls_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/sysio_util_snapshot_info_test.py ${CMAKE_CURRENT_BINARY_DIR}/sysio_util_snapshot_info_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/sysio_util_block_log_test.py ${CMAKE_CURRENT_BINARY_DIR}/sysio_util_block_log_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/sysio_util_json_output_test.py ${CMAKE_CURRENT_BINARY_DIR}/sysio_util_json_output_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/metamask/push_metamask_trx.py     ${CMAKE_CURRENT_BINARY_DIR}/metamask/push_metamask_trx.py     COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/metamask/metamask-sign.html       ${CMAKE_CURRENT_BINARY_DIR}/metamask/metamask-sign.html       COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/metamask/README.md                ${CMAKE_CURRENT_BINARY_DIR}/metamask/README.md                COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/clio_em_key_test.py ${CMAKE_CURRENT_BINARY_DIR}/clio_em_key_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/clio_system_createlink_test.py ${CMAKE_CURRENT_BINARY_DIR}/clio_system_createlink_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/clio_sign_message_test.py ${CMAKE_CURRENT_BINARY_DIR}/clio_sign_message_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/solana_idl_stub_consistency_test.py ${CMAKE_CURRENT_BINARY_DIR}/solana_idl_stub_consistency_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/sample-cluster-map.json ${CMAKE_CURRENT_BINARY_DIR}/sample-cluster-map.json COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/restart-scenarios-test.py ${CMAKE_CURRENT_BINARY_DIR}/restart-scenarios-test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/terminate-scenarios-test.py ${CMAKE_CURRENT_BINARY_DIR}/terminate-scenarios-test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/terminate_scenarios_test_shape.json ${CMAKE_CURRENT_BINARY_DIR}/terminate_scenarios_test_shape.json COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/liveness_test.py ${CMAKE_CURRENT_BINARY_DIR}/liveness_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_signal_throw_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_signal_throw_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_startup_catchup.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_startup_catchup.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_snapshot_diff_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_snapshot_diff_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_snapshot_forked_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_snapshot_forked_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/bridge_consecutive_shape.json ${CMAKE_CURRENT_BINARY_DIR}/bridge_consecutive_shape.json COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_forked_chain_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_forked_chain_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_short_fork_take_over_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_short_fork_take_over_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_run_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_run_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_lib_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_lib_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_under_min_avail_ram.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_under_min_avail_ram.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_irreversible_mode_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_irreversible_mode_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_irreversible_mode_progress.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_irreversible_mode_progress.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_irreversible_mode_progress_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_irreversible_mode_progress_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_read_terminate_at_block_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_read_terminate_at_block_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_chainbase_allocation_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_chainbase_allocation_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_protocol_feature_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_protocol_feature_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_multiple_version_protocol_feature_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_multiple_version_protocol_feature_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_extra_packed_data_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_extra_packed_data_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_late_block_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_late_block_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_late_block_test_shape.json ${CMAKE_CURRENT_BINARY_DIR}/nodeop_late_block_test_shape.json COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/validate-dirty-db.py ${CMAKE_CURRENT_BINARY_DIR}/validate-dirty-db.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/kiod_auto_launch_test.py ${CMAKE_CURRENT_BINARY_DIR}/kiod_auto_launch_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/db_modes_test.sh ${CMAKE_CURRENT_BINARY_DIR}/db_modes_test.sh COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/release-build.sh ${CMAKE_CURRENT_BINARY_DIR}/release-build.sh COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/separate_prod_fin_test_shape.json ${CMAKE_CURRENT_BINARY_DIR}/separate_prod_fin_test_shape.json COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/separate_prod_fin_test.py ${CMAKE_CURRENT_BINARY_DIR}/separate_prod_fin_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/snapshot_in_svnn_transition_test.py ${CMAKE_CURRENT_BINARY_DIR}/snapshot_in_svnn_transition_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/snapshot_attest_test.py ${CMAKE_CURRENT_BINARY_DIR}/snapshot_attest_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/snapshot_api_test.py ${CMAKE_CURRENT_BINARY_DIR}/snapshot_api_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/version-label.sh ${CMAKE_CURRENT_BINARY_DIR}/version-label.sh COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/full-version-label.sh ${CMAKE_CURRENT_BINARY_DIR}/full-version-label.sh COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_producer_watermark_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_producer_watermark_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/cli_test.py ${CMAKE_CURRENT_BINARY_DIR}/cli_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/ship_reqs_across_svnn_test.py ${CMAKE_CURRENT_BINARY_DIR}/ship_reqs_across_svnn_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/ship_restart_test.py ${CMAKE_CURRENT_BINARY_DIR}/ship_restart_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/ship_log_util_test.py ${CMAKE_CURRENT_BINARY_DIR}/ship_log_util_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/ship_test.py ${CMAKE_CURRENT_BINARY_DIR}/ship_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/ship_kv_delta_test.py ${CMAKE_CURRENT_BINARY_DIR}/ship_kv_delta_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/get_kv_rows_test.py ${CMAKE_CURRENT_BINARY_DIR}/get_kv_rows_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/ship_streamer_test.py ${CMAKE_CURRENT_BINARY_DIR}/ship_streamer_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/ship_kill_client_test.py ${CMAKE_CURRENT_BINARY_DIR}/ship_kill_client_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/bridge_for_fork_test_shape.json ${CMAKE_CURRENT_BINARY_DIR}/bridge_for_fork_test_shape.json COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/lib_advance_test.py ${CMAKE_CURRENT_BINARY_DIR}/lib_advance_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/http_plugin_test.py ${CMAKE_CURRENT_BINARY_DIR}/http_plugin_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_high_latency_test.py ${CMAKE_CURRENT_BINARY_DIR}/p2p_high_latency_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_heartbeat_timeout_test.py ${CMAKE_CURRENT_BINARY_DIR}/p2p_heartbeat_timeout_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_multiple_listen_test.py ${CMAKE_CURRENT_BINARY_DIR}/p2p_multiple_listen_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_no_listen_test.py ${CMAKE_CURRENT_BINARY_DIR}/p2p_no_listen_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_sync_throttle_test.py ${CMAKE_CURRENT_BINARY_DIR}/p2p_sync_throttle_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_sync_throttle_test_shape.json ${CMAKE_CURRENT_BINARY_DIR}/p2p_sync_throttle_test_shape.json COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_no_blocks_test.py ${CMAKE_CURRENT_BINARY_DIR}/p2p_no_blocks_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_no_blocks_test_shape.json ${CMAKE_CURRENT_BINARY_DIR}/p2p_no_blocks_test_shape.json COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_peer_auth_test.py ${CMAKE_CURRENT_BINARY_DIR}/p2p_peer_auth_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_peer_auth_grace_test.py ${CMAKE_CURRENT_BINARY_DIR}/p2p_peer_auth_grace_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_sync_claims_test.py ${CMAKE_CURRENT_BINARY_DIR}/p2p_sync_claims_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_peer_scoring_test.py ${CMAKE_CURRENT_BINARY_DIR}/p2p_peer_scoring_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_max_clients_test.py ${CMAKE_CURRENT_BINARY_DIR}/p2p_max_clients_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_duplicate_node_id_test.py ${CMAKE_CURRENT_BINARY_DIR}/p2p_duplicate_node_id_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/p2p_trx_dedup_test.py ${CMAKE_CURRENT_BINARY_DIR}/p2p_trx_dedup_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/compute_transaction_test.py ${CMAKE_CURRENT_BINARY_DIR}/compute_transaction_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/subjective_billing_test.py ${CMAKE_CURRENT_BINARY_DIR}/subjective_billing_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/get_account_test.py ${CMAKE_CURRENT_BINARY_DIR}/get_account_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_high_transaction_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_high_transaction_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_retry_transaction_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_retry_transaction_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/transition_to_if.py ${CMAKE_CURRENT_BINARY_DIR}/transition_to_if.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/disaster_recovery.py ${CMAKE_CURRENT_BINARY_DIR}/disaster_recovery.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/disaster_recovery_2.py ${CMAKE_CURRENT_BINARY_DIR}/disaster_recovery_2.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/disaster_recovery_2_test_shape.json ${CMAKE_CURRENT_BINARY_DIR}/disaster_recovery_2_test_shape.json COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/disaster_recovery_3.py ${CMAKE_CURRENT_BINARY_DIR}/disaster_recovery_3.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/production_pause_max_rev_blks_test.py ${CMAKE_CURRENT_BINARY_DIR}/production_pause_max_rev_blks_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/production_pause_max_rev_blks_test_shape.json ${CMAKE_CURRENT_BINARY_DIR}/production_pause_max_rev_blks_test_shape.json COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/production_pause_vote_timeout.py ${CMAKE_CURRENT_BINARY_DIR}/production_pause_vote_timeout.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/production_pause_vote_timeout_test_shape.json ${CMAKE_CURRENT_BINARY_DIR}/production_pause_vote_timeout_test_shape.json COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/production_pause_stale_head_test.py ${CMAKE_CURRENT_BINARY_DIR}/production_pause_stale_head_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/production_restart.py ${CMAKE_CURRENT_BINARY_DIR}/production_restart.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/production_restart_test_shape.json ${CMAKE_CURRENT_BINARY_DIR}/production_restart_test_shape.json COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/pause_at_block_test.py ${CMAKE_CURRENT_BINARY_DIR}/pause_at_block_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/trx_finality_status_test.py ${CMAKE_CURRENT_BINARY_DIR}/trx_finality_status_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/trx_finality_status_forked_test.py ${CMAKE_CURRENT_BINARY_DIR}/trx_finality_status_forked_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/plugin_http_api_test.py ${CMAKE_CURRENT_BINARY_DIR}/plugin_http_api_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/plugin_http_api_test_savanna.py ${CMAKE_CURRENT_BINARY_DIR}/plugin_http_api_test_savanna.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeop_contrl_c_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeop_contrl_c_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/read_only_trx_test.py ${CMAKE_CURRENT_BINARY_DIR}/read_only_trx_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/multisig_review_test.py ${CMAKE_CURRENT_BINARY_DIR}/multisig_review_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/interrupt_read_only_trx_test.py ${CMAKE_CURRENT_BINARY_DIR}/interrupt_read_only_trx_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/resource_monitor_plugin_test.py ${CMAKE_CURRENT_BINARY_DIR}/resource_monitor_plugin_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/light_validation_sync_test.py ${CMAKE_CURRENT_BINARY_DIR}/light_validation_sync_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/sync_staged_qc_test.py ${CMAKE_CURRENT_BINARY_DIR}/sync_staged_qc_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/sync_staged_qc_forged_peer_test.py ${CMAKE_CURRENT_BINARY_DIR}/sync_staged_qc_forged_peer_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/proto_abi_test.py ${CMAKE_CURRENT_BINARY_DIR}/proto_abi_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nodeownreg_test.py ${CMAKE_CURRENT_BINARY_DIR}/nodeownreg_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/clio_set_syscode_test.py ${CMAKE_CURRENT_BINARY_DIR}/clio_set_syscode_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/clio_chain_commands_test.py ${CMAKE_CURRENT_BINARY_DIR}/clio_chain_commands_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/interrupt_trx_test.py ${CMAKE_CURRENT_BINARY_DIR}/interrupt_trx_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/trace_plugin_test.py ${CMAKE_CURRENT_BINARY_DIR}/trace_plugin_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/account_watch_plugin_test.py ${CMAKE_CURRENT_BINARY_DIR}/account_watch_plugin_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/nested_container_multi_index_test.py ${CMAKE_CURRENT_BINARY_DIR}/nested_container_multi_index_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/auto_bp_peering_test.py ${CMAKE_CURRENT_BINARY_DIR}/auto_bp_peering_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/auto_bp_peering_test_shape.json ${CMAKE_CURRENT_BINARY_DIR}/auto_bp_peering_test_shape.json COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/auto_bp_gossip_peering_test.py ${CMAKE_CURRENT_BINARY_DIR}/auto_bp_gossip_peering_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/bp_gossip_setup_order_test.py ${CMAKE_CURRENT_BINARY_DIR}/bp_gossip_setup_order_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/producer_rank_test.py ${CMAKE_CURRENT_BINARY_DIR}/producer_rank_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/split_blocklog_replay_test.py ${CMAKE_CURRENT_BINARY_DIR}/split_blocklog_replay_test.py COPYONLY)
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/PerformanceHarnessScenarioRunner.py ${CMAKE_CURRENT_BINARY_DIR}/PerformanceHarnessScenarioRunner.py COPYONLY)

option(SYSIO_ENABLE_RELEASE_BUILD_TEST "Enables a test that verifies nodeop was compiled with compiler options typical for a release build" On)
if(SYSIO_ENABLE_RELEASE_BUILD_TEST)
  add_p_test(NAME release-build-test COMMAND tests/release-build.sh)
endif()

#To run plugin_test with all log from blockchain displayed, put --verbose after --, i.e. plugin_test -- --verbose
add_p_test(NAME plugin_test COMMAND plugin_test --report_level=detailed --color_output)
# Under this ulimit -s (KiB) a thread created without a stack size gets less than a thread that runs contracts needs.
set(SMALL_THREAD_STACK_KIB 2048)
set(READ_ONLY_THREAD_STACK_CASE read_only_trxs/read_only_threads_get_contract_thread_stack)
set(READ_ONLY_THREAD_STACK_COMMAND "ulimit -s ${SMALL_THREAD_STACK_KIB} && exec \"$<TARGET_FILE:plugin_test>\"")
string(APPEND READ_ONLY_THREAD_STACK_COMMAND " --run_test=${READ_ONLY_THREAD_STACK_CASE} --report_level=detailed")
add_p_test(NAME plugin_test_read_only_thread_stack COMMAND sh -c "${READ_ONLY_THREAD_STACK_COMMAND}")
add_p_test(NAME bootstrap_order_test COMMAND tests/bootstrap_order_test.py)
add_p_test(NAME genesis_timestamp_test COMMAND tests/genesis_timestamp_test.py)
add_p_test(NAME nodeop_irreversible_mode_progress_test COMMAND tests/nodeop_irreversible_mode_progress_test.py)
add_np_test(NAME bootstrap_disconnect_test COMMAND tests/bootstrap_disconnect_test.py -v)

add_np_test(NAME nodeop_sanity_test COMMAND tests/nodeop_run_test.py -v --sanity-test)
add_np_test(NAME nodeop_run_test COMMAND tests/nodeop_run_test.py -v)
add_np_test(NAME nodeop_lib_test COMMAND tests/nodeop_lib_test.py -n 4 -p 3 -s ring -v)
add_np_test(NAME block_log_util_test COMMAND tests/block_log_util_test.py -v)
add_np_test(NAME block_log_retain_blocks_test COMMAND tests/block_log_retain_blocks_test.py -v)

add_subdirectory( TestHarness )
add_subdirectory( trx_generator )
add_subdirectory( PerformanceHarness )

find_package(Threads)
add_executable(ship_client ship_client.cpp)
target_link_libraries(ship_client sysio_chain Boost::program_options Boost::system Boost::algorithm Boost::asio Boost::beast Threads::Threads)
add_executable(ship_streamer ship_streamer.cpp)
target_link_libraries(ship_streamer sysio_chain Boost::program_options Boost::system Boost::asio Boost::beast Threads::Threads)

add_np_test(NAME cluster_launcher COMMAND tests/cluster_launcher.py -v)

add_np_test(NAME transition_to_if COMMAND tests/transition_to_if.py -v)

add_np_test(NAME disaster_recovery COMMAND tests/disaster_recovery.py -v)
add_np_test(NAME disaster_recovery_2 COMMAND tests/disaster_recovery_2.py -v)
add_np_test(NAME disaster_recovery_3 COMMAND tests/disaster_recovery_3.py -v)
add_np_test(NAME production_pause_max_rev_blks_test COMMAND tests/production_pause_max_rev_blks_test.py -v)
add_np_test(NAME production_pause_vote_timeout COMMAND tests/production_pause_vote_timeout.py -v)
add_np_test(NAME production_pause_stale_head_test COMMAND tests/production_pause_stale_head_test.py -v)
add_np_test(NAME production_restart COMMAND tests/production_restart.py -v)

add_np_test(NAME ship_reqs_across_svnn_test COMMAND tests/ship_reqs_across_svnn_test.py -v)
add_np_test(NAME ship_restart_test COMMAND tests/ship_restart_test.py -v)
add_np_test(NAME ship_log_util_test COMMAND tests/ship_log_util_test.py -v)
add_np_test(NAME ship_test COMMAND tests/ship_test.py -v --num-clients 10 --num-requests 5000)
add_np_test(NAME ship_test_unix COMMAND tests/ship_test.py -v --num-clients 10 --num-requests 5000 --unix-socket)
add_np_test(NAME ship_kv_delta_test COMMAND tests/ship_kv_delta_test.py -v)
add_np_test(NAME get_kv_rows_test COMMAND tests/get_kv_rows_test.py -v)

add_lr_test(NAME ship_streamer_test COMMAND tests/ship_streamer_test.py -v --num-clients 10)
add_lr_test(NAME ship_streamer_if_fetch_finality_data_test COMMAND tests/ship_streamer_test.py -v --num-clients 10 --finality-data-history)
add_np_test(NAME ship_kill_client_test COMMAND tests/ship_kill_client_test.py -v --num-clients 20)

add_np_test(NAME separate_prod_fin_test COMMAND tests/separate_prod_fin_test.py)
add_np_test(NAME snapshot_in_svnn_transition_test COMMAND tests/snapshot_in_svnn_transition_test.py)
add_np_test(NAME snapshot_attest_test COMMAND tests/snapshot_attest_test.py -v)
add_np_test(NAME snapshot_api_test COMMAND tests/snapshot_api_test.py -v)
add_np_test(NAME nodeop_protocol_feature_test COMMAND tests/nodeop_protocol_feature_test.py -v)
add_np_test(NAME compute_transaction_test COMMAND tests/compute_transaction_test.py -v -p 2 -n 3)
add_np_test(NAME read-only-trx-basic-test COMMAND tests/read_only_trx_test.py -p 2 -n 3 --read-only-threads 1)
add_np_test(NAME read-only-trx-irreversible-test COMMAND tests/read_only_trx_test.py -p 2 -n 3 --read-only-threads 2 --api-node-read-mode irreversible)
add_np_test(NAME read-only-trx-parallel-test COMMAND tests/read_only_trx_test.py -p 2 -n 3 --read-only-threads 16 --num-test-runs 2)
add_np_test(NAME read-only-trx-parallel-if-sys-vm-oc-test COMMAND tests/read_only_trx_test.py -p 2 -n 3 --sys-vm-oc-enable all --read-only-threads 16 --num-test-runs 2 --activate-if)
add_np_test(NAME read-only-trx-parallel-no-oc-if-test COMMAND tests/read_only_trx_test.py -p 2 -n 3 --sys-vm-oc-enable none --read-only-threads 6 --num-test-runs 2 --activate-if)
add_np_test(NAME interrupt-read-only-trx-basic-test COMMAND tests/interrupt_read_only_trx_test.py -p 2 -n 3 --read-only-threads 1)
add_np_test(NAME interrupt-read-only-trx-parallel-test COMMAND tests/interrupt_read_only_trx_test.py -p 2 -n 3 --read-only-threads 16)
add_np_test(NAME interrupt-read-only-trx-parallel-if-sys-vm-oc-test COMMAND tests/interrupt_read_only_trx_test.py -p 2 -n 3 --sys-vm-oc-enable all --read-only-threads 16)

# Serialize read-only transaction integration tests so parallel CTest runs do not start multiple
# read-only thread-heavy clusters at the same time.
set(READ_ONLY_TRX_TESTS
  read-only-trx-basic-test
  read-only-trx-irreversible-test
  read-only-trx-parallel-test
  read-only-trx-parallel-if-sys-vm-oc-test
  read-only-trx-parallel-no-oc-if-test
  interrupt-read-only-trx-basic-test
  interrupt-read-only-trx-parallel-test
  interrupt-read-only-trx-parallel-if-sys-vm-oc-test
)
set_tests_properties(${READ_ONLY_TRX_TESTS} PROPERTIES RESOURCE_LOCK read_only_trx)

add_np_test(NAME subjective_billing_test COMMAND tests/subjective_billing_test.py -v -p 2 -n 6)
add_np_test(NAME get_account_test COMMAND tests/get_account_test.py -v -p 2 -n 3)
add_np_test(NAME multisig_review_test COMMAND tests/multisig_review_test.py -v -p 1 -n 1)
add_np_test(NAME pause_at_block_test COMMAND tests/pause_at_block_test.py -v)

add_np_test(NAME distributed-transactions-test COMMAND tests/distributed-transactions-test.py -d 2 -p 4 -n 6 -v)
add_np_test(NAME restart-scenarios-test-resync COMMAND tests/restart-scenarios-test.py -c resync -p4 -v)
add_np_test(NAME restart-scenarios-test-hard_replay COMMAND tests/restart-scenarios-test.py -c hardReplay -p4 -v)
add_np_test(NAME restart-scenarios-test-none COMMAND tests/restart-scenarios-test.py -c none --kill-sig term -p4 -v)
add_np_test(NAME terminate-scenarios-test-resync COMMAND tests/terminate-scenarios-test.py -c resync --terminate-at-block 10 --kill-sig term)
add_np_test(NAME terminate-scenarios-test-replay COMMAND tests/terminate-scenarios-test.py -c replay --terminate-at-block 10 --kill-sig term)
add_np_test(NAME terminate-scenarios-test-hard_replay COMMAND tests/terminate-scenarios-test.py -c hardReplay --terminate-at-block 10 --kill-sig term)
add_np_test(NAME terminate-scenarios-if-test-replay-pass-transition COMMAND tests/terminate-scenarios-test.py -c replay --terminate-at-block 150 --kill-sig term --activate-if)
add_np_test(NAME terminate-scenarios-if-test-hard_replay-pass-transition COMMAND tests/terminate-scenarios-test.py -c hardReplay --terminate-at-block 150 --kill-sig term --activate-if)
add_np_test(NAME validate_dirty_db_test COMMAND tests/validate-dirty-db.py -v)
add_np_test(NAME kiod_auto_launch_test COMMAND tests/kiod_auto_launch_test.py)
add_np_test(NAME nodeop_snapshot_diff_test COMMAND tests/nodeop_snapshot_diff_test.py -v)
add_np_test(NAME nodeop_snapshot_forked_test COMMAND tests/nodeop_snapshot_forked_test.py -v)
add_np_test(NAME nodeop_late_block_test COMMAND tests/nodeop_late_block_test.py -v)

add_np_test(NAME trx_finality_status_test COMMAND tests/trx_finality_status_test.py -v)

add_np_test(NAME trx_finality_status_forked_test COMMAND tests/trx_finality_status_forked_test.py -v)

add_p_test(NAME db_modes_test COMMAND tests/db_modes_test.sh -v COST 6000)
add_p_test(NAME version-label-test COMMAND tests/version-label.sh "v${VERSION_FULL}")
add_p_test(NAME full-version-label-test COMMAND tests/full-version-label.sh "v${VERSION_FULL}" ${CMAKE_SOURCE_DIR})
add_np_test(NAME nested_container_multi_index_test COMMAND tests/nested_container_multi_index_test.py -n 2)

add_np_test(NAME p2p_multiple_listen_test COMMAND tests/p2p_multiple_listen_test.py -v)
add_np_test(NAME p2p_heartbeat_timeout_test COMMAND tests/p2p_heartbeat_timeout_test.py -v)
add_np_test(NAME p2p_no_listen_test COMMAND tests/p2p_no_listen_test.py -v)
add_lr_test(NAME p2p_sync_throttle_test COMMAND tests/p2p_sync_throttle_test.py -v -d 2)
add_np_test(NAME p2p_no_blocks_if_test COMMAND tests/p2p_no_blocks_test.py -v -d 2)
add_np_test(NAME p2p_peer_auth_test COMMAND tests/p2p_peer_auth_test.py -v)
add_np_test(NAME p2p_peer_auth_grace_test COMMAND tests/p2p_peer_auth_grace_test.py -v)
add_np_test(NAME p2p_sync_claims_test COMMAND tests/p2p_sync_claims_test.py -v)
add_np_test(NAME p2p_peer_scoring_test COMMAND tests/p2p_peer_scoring_test.py -v)
add_np_test(NAME p2p_max_clients_test COMMAND tests/p2p_max_clients_test.py -v)
add_np_test(NAME p2p_duplicate_node_id_test COMMAND tests/p2p_duplicate_node_id_test.py -v)
add_np_test(NAME p2p_trx_dedup_test COMMAND tests/p2p_trx_dedup_test.py -v)

# needs iproute-tc or iproute2 depending on platform
#add_np_test(NAME p2p_high_latency_test COMMAND tests/p2p_high_latency_test.py -v)

# This test is too much for CI/CD machines. We do run it with fewer nodes as a nonparallelizable_tests above
#add_lr_test(NAME distributed_transactions_lr_test COMMAND tests/distributed-transactions-test.py -d 2 -p 21 -n 21 -v)

add_lr_test(NAME nodeop_forked_chain_lr_test COMMAND tests/nodeop_forked_chain_test.py -v)

add_np_test(NAME nodeop_contrl_c_test COMMAND tests/nodeop_contrl_c_test.py -v)

add_lr_test(NAME nodeop_under_min_avail_ram_lr_test COMMAND tests/nodeop_under_min_avail_ram.py -v)

# This 20-node scenario validates 19 relaunch/replay/snapshot combinations and can exceed the default
# CTest timeout when the long-running suite is intentionally run with high parallelism.
add_lr_test(NAME nodeop_irreversible_mode_lr_test COMMAND tests/nodeop_irreversible_mode_test.py -v TIMEOUT 1500)

add_lr_test(NAME nodeop_read_terminate_at_block_lr_test COMMAND tests/nodeop_read_terminate_at_block_test.py -v)

add_np_test(NAME liveness_test COMMAND tests/liveness_test.py -v)

add_np_test(NAME nodeop_chainbase_allocation_test COMMAND tests/nodeop_chainbase_allocation_test.py -v)

add_np_test(NAME nodeop_signal_throw_test COMMAND tests/nodeop_signal_throw_test.py -v)

add_np_test(NAME metamask_trx_signing_test COMMAND tests/metamask/push_metamask_trx.py --simulate -v)

add_lr_test(NAME nodeop_startup_catchup_lr_test COMMAND tests/nodeop_startup_catchup.py -v)

add_np_test(NAME nodeop_short_fork_take_over_test COMMAND tests/nodeop_short_fork_take_over_test.py -v)

add_np_test(NAME nodeop_extra_packed_data_test COMMAND tests/nodeop_extra_packed_data_test.py -v -p 2)

add_lr_test(NAME nodeop_producer_watermark_lr_test COMMAND tests/nodeop_producer_watermark_test.py -v)

add_lr_test(NAME nodeop_high_transaction_lr_test COMMAND tests/nodeop_high_transaction_test.py -p 4 -n 8 --num-transactions 10000 --max-transactions-per-second 500)

add_lr_test(NAME nodeop_retry_transaction_lr_test COMMAND tests/nodeop_retry_transaction_test.py -v --num-transactions 100 --max-transactions-per-second 10 --total-accounts 5)

add_np_test(NAME cli_test COMMAND tests/cli_test.py)

add_np_test(NAME lib_advance_test COMMAND tests/lib_advance_test.py -v)

add_np_test(NAME producer_rank_test COMMAND tests/producer_rank_test.py -v)

add_p_test(NAME sysio_util_bls_test COMMAND tests/sysio_util_bls_test.py)
add_p_test(NAME clio_em_key_test COMMAND tests/clio_em_key_test.py)
add_p_test(NAME clio_sign_message_test COMMAND tests/clio_sign_message_test.py)
add_p_test(NAME sysio_util_snapshot_info_test COMMAND tests/sysio_util_snapshot_info_test.py)
add_p_test(NAME sysio_util_block_log_test COMMAND tests/sysio_util_block_log_test.py)
add_p_test(NAME sysio_util_json_output_test COMMAND tests/sysio_util_json_output_test.py)

# Fast, cluster-free check that the hand-maintained Solana OPP outpost IDL stub
# still matches wire-solana's generated IDL. Skips loudly when the sibling
# repository is absent or its Anchor workspace has not been built.
add_p_test(NAME solana_idl_stub_consistency_test
           COMMAND tests/solana_idl_stub_consistency_test.py
                   --stub ${CMAKE_CURRENT_SOURCE_DIR}/fixtures/solana-idl-opp-outpost-stub.json
                   --solana-path ${CMAKE_SOURCE_DIR}/../wire-solana)

add_np_test(NAME http_plugin_test COMMAND tests/http_plugin_test.py TIMEOUT 200)

# 300 s: ~25 s of test plus a lease that took up to 134 s under ctest -j12 on a slow-bind (WSL2) host.
add_np_test(NAME plugin_http_api_test COMMAND tests/plugin_http_api_test.py TIMEOUT 300)

add_np_test(NAME plugin_http_api_test_savanna COMMAND tests/plugin_http_api_test_savanna.py TIMEOUT 340)

# 300 s: as plugin_http_api_test.
add_np_test(NAME plugin_http_category_api_test COMMAND tests/plugin_http_api_test.py TIMEOUT 300 ENVIRONMENT
            PLUGIN_HTTP_TEST_CATEGORY=ON)

add_np_test(NAME trace_plugin_test COMMAND tests/trace_plugin_test.py -v TIMEOUT 400)
add_np_test(NAME account_watch_plugin_test COMMAND tests/account_watch_plugin_test.py -v TIMEOUT 300)

add_lr_test(NAME resource_monitor_plugin_test COMMAND tests/resource_monitor_plugin_test.py -v)

add_lr_test(NAME nodeop_repeat_transaction_lr_test COMMAND tests/nodeop_high_transaction_test.py -v -p 4 -n 8 --num-transactions 1000 --max-transactions-per-second 500 --send-duplicates)

add_np_test(NAME light_validation_sync_test COMMAND tests/light_validation_sync_test.py -v)
add_np_test(NAME sync_staged_qc_test COMMAND tests/sync_staged_qc_test.py -v)
add_np_test(NAME sync_staged_qc_forged_peer_test COMMAND tests/sync_staged_qc_forged_peer_test.py -v)
add_np_test(NAME sync_staged_qc_handoff_test COMMAND tests/sync_staged_qc_forged_peer_test.py -v --handoff)
add_np_test(NAME sync_staged_qc_third_peer_test COMMAND tests/sync_staged_qc_forged_peer_test.py -v --third-peer)
add_np_test(NAME proto_abi_test COMMAND tests/proto_abi_test.py -v)
add_np_test(NAME nodeownreg_test COMMAND tests/nodeownreg_test.py -v)
add_np_test(NAME clio_system_createlink_test COMMAND tests/clio_system_createlink_test.py -v)
add_np_test(NAME clio_set_syscode_test COMMAND tests/clio_set_syscode_test.py -v)
add_np_test(NAME clio_chain_commands_test COMMAND tests/clio_chain_commands_test.py -v)
add_np_test(NAME interrupt_trx_test COMMAND tests/interrupt_trx_test.py -v)

add_lr_test(NAME auto_bp_peering_test COMMAND tests/auto_bp_peering_test.py -v)
add_lr_test(NAME auto_bp_gossip_peering_test COMMAND tests/auto_bp_gossip_peering_test.py -v)
add_lr_test(NAME bp_gossip_setup_order_test COMMAND tests/bp_gossip_setup_order_test.py -v)

# Fast, cluster-free unit test for the PerformanceHarness post-test trx extraction logic.
add_p_test(NAME performance_test_basic_query_test COMMAND tests/PerformanceHarness/performance_test_basic_query_test.py)

add_lr_test(NAME performance_test_bp COMMAND tests/PerformanceHarnessScenarioRunner.py findMax testBpOpMode --max-tps-to-test 50 --test-iteration-min-step 10 --test-iteration-duration-sec 10 --final-iterations-duration-sec 10 --calc-chain-threads lmax overrideBasicTestConfig -v --tps-limit-per-generator 25 --chain-state-db-size-mb 200)
add_lr_test(NAME performance_test_api COMMAND tests/PerformanceHarnessScenarioRunner.py findMax testApiOpMode --max-tps-to-test 50 --test-iteration-min-step 10 --test-iteration-duration-sec 10 --final-iterations-duration-sec 10 --calc-chain-threads lmax overrideBasicTestConfig -v --tps-limit-per-generator 25 --chain-state-db-size-mb 200)
add_lr_test(NAME performance_test_read_only_trxs COMMAND tests/PerformanceHarnessScenarioRunner.py findMax testApiOpMode --max-tps-to-test 50 --test-iteration-min-step 10 --test-iteration-duration-sec 10 --final-iterations-duration-sec 10 overrideBasicTestConfig -v --tps-limit-per-generator 25 --api-nodes-read-only-threads 2 --read-only-write-window-time-us 1000 --read-only-read-window-time-us 375000 --account-name "payloadless" --abi-file payloadless.abi --wasm-file payloadless.wasm --contract-dir unittests/test-contracts/payloadless --user-trx-data-file tests/PerformanceHarness/readOnlySlowTrxData.json --chain-state-db-size-mb 200)
add_lr_test(NAME performance_test_cpu_trx_spec COMMAND tests/PerformanceHarnessScenarioRunner.py findMax testBpOpMode --max-tps-to-test 50 --test-iteration-min-step 10 --test-iteration-duration-sec 10 --final-iterations-duration-sec 10 overrideBasicTestConfig -v --tps-limit-per-generator 25 --chain-state-db-size-mb 200 --account-name "c" --abi-file sysmechanics.abi --wasm-file sysmechanics.wasm --contract-dir unittests/system-test-contracts/sysio.mechanics --user-trx-data-file tests/PerformanceHarness/cpuTrxData.json)
add_np_test(NAME performance_test_basic_p2p COMMAND tests/PerformanceHarnessScenarioRunner.py singleTest -v --producer-nodes 1 --validation-nodes 1 --target-tps 20 --tps-limit-per-generator 10 --test-duration-sec 5 --chain-state-db-size-mb 200)
add_np_test(NAME performance_test_basic_http COMMAND tests/PerformanceHarnessScenarioRunner.py singleTest -v --endpoint-mode http --producer-nodes 1 --validation-nodes 1 --api-nodes 1 --target-tps 10 --tps-limit-per-generator 10 --test-duration-sec 5 --chain-state-db-size-mb 200)
add_np_test(NAME performance_test_basic_transfer_trx_spec COMMAND tests/PerformanceHarnessScenarioRunner.py singleTest -v --producer-nodes 1 --validation-nodes 1 --target-tps 20 --tps-limit-per-generator 10 --test-duration-sec 5 --chain-state-db-size-mb 200 --user-trx-data-file tests/PerformanceHarness/userTrxDataTransfer.json)
add_np_test(NAME performance_test_basic_new_acct_trx_spec COMMAND tests/PerformanceHarnessScenarioRunner.py singleTest -v --producer-nodes 1 --validation-nodes 1 --target-tps 20 --tps-limit-per-generator 10 --test-duration-sec 5 --chain-state-db-size-mb 200 --account-name "sysio" --abi-file sysio.system.abi --wasm-file sysio.system.wasm --contract-dir contracts/sysio.system --user-trx-data-file tests/PerformanceHarness/userTrxDataNewAccount.json)
add_np_test(NAME performance_test_basic_cpu_trx_spec COMMAND tests/PerformanceHarnessScenarioRunner.py singleTest -v --producer-nodes 1 --validation-nodes 1 --target-tps 20 --tps-limit-per-generator 10 --test-duration-sec 5 --chain-state-db-size-mb 200 --account-name "c" --abi-file sysmechanics.abi --wasm-file sysmechanics.wasm --contract-dir unittests/system-test-contracts/sysio.mechanics --user-trx-data-file tests/PerformanceHarness/cpuTrxData.json)
add_np_test(NAME performance_test_basic_ram_trx_spec COMMAND tests/PerformanceHarnessScenarioRunner.py singleTest -v --producer-nodes 1 --validation-nodes 1 --target-tps 20 --tps-limit-per-generator 10 --test-duration-sec 5 --chain-state-db-size-mb 200 --account-name "r" --abi-file sysmechanics.abi --wasm-file sysmechanics.wasm --contract-dir unittests/system-test-contracts/sysio.mechanics --user-trx-data-file tests/PerformanceHarness/ramTrxData.json)
add_np_test(NAME performance_test_basic_net_trx_spec COMMAND tests/PerformanceHarnessScenarioRunner.py singleTest -v --producer-nodes 1 --validation-nodes 1 --target-tps 20 --tps-limit-per-generator 10 --test-duration-sec 5 --chain-state-db-size-mb 200 --account-name "n" --abi-file sysmechanics.abi --wasm-file sysmechanics.wasm --contract-dir unittests/system-test-contracts/sysio.mechanics --user-trx-data-file tests/PerformanceHarness/netTrxData.json)
add_np_test(NAME performance_test_basic_read_only_trxs COMMAND tests/PerformanceHarnessScenarioRunner.py singleTest -v --endpoint-mode http --producer-nodes 1 --validation-nodes 1 --api-nodes 1 --api-nodes-read-only-threads 2 --read-only-write-window-time-us 1000 --read-only-read-window-time-us 375000 --target-tps 10 --tps-limit-per-generator 5 --test-duration-sec 5 --chain-state-db-size-mb 200 --account-name "payloadless" --abi-file payloadless.abi --wasm-file payloadless.wasm --contract-dir unittests/test-contracts/payloadless --user-trx-data-file tests/PerformanceHarness/readOnlySlowTrxData.json)

if(ENABLE_COVERAGE_TESTING)

  set(Coverage_NAME ${PROJECT_NAME}_coverage)

  if(NOT LCOV_PATH)
    message(FATAL_ERROR "lcov not found! Aborting...")
  endif() # NOT LCOV_PATH

  if(NOT LLVMCOV_PATH)
    message(FATAL_ERROR "llvm-cov not found! Aborting...")
  endif()

  if(NOT GENHTML_PATH)
    message(FATAL_ERROR "genhtml not found! Aborting...")
  endif() # NOT GENHTML_PATH

  # no spaces allowed within tests list
  set(ctest_tests 'plugin_test|p2p_dawn515_test|nodeop_run_test|distributed-transactions-test|restart-scenarios-test_resync')
  set(ctest_exclude_tests 'distributed-transactions-remote-test|restart-scenarios-test_replay')

  # Setup target
  add_custom_target(${Coverage_NAME}

    COMMAND ${LCOV_PATH} --directory . --zerocounters

    COMMAND ctest -R ${ctest_tests} -E ${ctest_exclude_tests}

    COMMENT "Capturing lcov counters and generating report"
    COMMAND ${LCOV_PATH} --directory . --capture --gcov-tool ${CMAKE_SOURCE_DIR}/tools/llvm-gcov.sh --output-file ${Coverage_NAME}.info

    COMMENT "Processing code coverage counters and generating report."
    COMMAND ${GENHTML_PATH} -o ${Coverage_NAME} ${PROJECT_BINARY_DIR}/${Coverage_NAME}.info
    COMMAND ${CMAKE_COMMAND} -E remove ${Coverage_NAME}.base ${Coverage_NAME}.info ${Coverage_NAME}.total ${PROJECT_BINARY_DIR}/${Coverage_NAME}.info.cleaned

    WORKING_DIRECTORY ${PROJECT_BINARY_DIR}
    COMMENT "Resetting code coverage counters to zero. Processing code coverage counters and generating report."
    )

  # Show info where to find the report
  add_custom_command(TARGET ${Coverage_NAME} POST_BUILD
    COMMAND ;
    COMMENT "Open ./${Coverage_NAME}/index.html in your browser to view the coverage report."
    )
endif()
