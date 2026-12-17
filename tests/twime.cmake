set(MOEX_TOOLS_BUILD_DIR "${MOEX_BUILD_ROOT}/tools")
add_library(twime_test_support STATIC
    ${MOEX_SOURCE_ROOT}/tests/twime_sbe/twime_test_support.cpp)
target_link_libraries(twime_test_support
    PUBLIC
        moex_twime_sbe)
target_include_directories(twime_test_support
    PUBLIC
        "${MOEX_SOURCE_ROOT}/tests/twime_sbe")
target_compile_features(twime_test_support PUBLIC cxx_std_20)
target_compile_definitions(twime_test_support
    PRIVATE
        MOEX_SOURCE_ROOT="${MOEX_SOURCE_ROOT}")

add_library(local_tcp_server_support STATIC
    ${MOEX_SOURCE_ROOT}/tests/support/local_tcp_server.cpp)
target_compile_features(local_tcp_server_support PUBLIC cxx_std_20)
target_include_directories(local_tcp_server_support
    PUBLIC
        "${MOEX_SOURCE_ROOT}/tests/support")

add_executable(local_tcp_server_stop_test
    ${MOEX_SOURCE_ROOT}/tests/support/local_tcp_server_stop_test.cpp)
target_link_libraries(local_tcp_server_stop_test
    PRIVATE
        local_tcp_server_support)
target_compile_features(local_tcp_server_stop_test PRIVATE cxx_std_20)
set_property(TARGET local_tcp_server_stop_test PROPERTY RUNTIME_OUTPUT_DIRECTORY "${MOEX_BUILD_ROOT}/tests")
add_test(
    NAME local_tcp_server_stop_test
    COMMAND "${MOEX_BUILD_ROOT}/tests/local_tcp_server_stop_test")

include("${MOEX_SOURCE_ROOT}/cmake/MoexTestCases.cmake")

moex_add_noarg_case_runner(twime_sbe_tests
    SOURCE_DIR tests/twime_sbe
    CASES
        twime_schema_inventory_test twime_header_codec_test twime_primitive_types_test
        twime_message_roundtrip_test twime_frame_assembler_test twime_decode_error_test
        twime_cert_log_formatter_test twime_enum_set_validation_test twime_optional_string_policy_test
    INCLUDE_DIRECTORIES
        "${MOEX_SOURCE_ROOT}/tests/support"
        "${MOEX_SOURCE_ROOT}/tests/twime_trade"
        "${MOEX_SOURCE_ROOT}/tests/twime_sbe"
    LIBRARIES
        twime_test_support
    LABELS unit twime sanitizer)

function(moex_add_twime_case_runner target_name source_dir)
    moex_add_noarg_case_runner(${target_name}
        SOURCE_DIR ${source_dir}
        CASES ${ARGN}
        INCLUDE_DIRECTORIES
        "${MOEX_SOURCE_ROOT}/tests/support"
        "${MOEX_SOURCE_ROOT}/tests/twime_trade"
        "${MOEX_SOURCE_ROOT}/tests/twime_sbe"
        LIBRARIES moex_twime_trade local_tcp_server_support twime_test_support
        LABELS unit twime sanitizer)
endfunction()

moex_add_twime_case_runner(twime_session_tests tests/twime_trade
    twime_session_establish_test twime_session_reject_test twime_keepalive_ack_test
    twime_heartbeat_fake_clock_test twime_heartbeat_rate_limit_test twime_reconnect_timing_test
    twime_terminate_test twime_sequence_gap_test twime_message_layer_rules_test
    twime_retransmit_request_test twime_retransmit_limit_test twime_retransmission_test
    twime_flood_reject_test twime_business_reject_test twime_cert_scenario_runner_test)

moex_add_twime_case_runner(twime_order_flow_tests tests/twime_trade
    twime_order_flow_new_order_test twime_order_flow_cancel_replace_test
    twime_order_flow_reject_test twime_order_flow_uncertain_test twime_inbound_silence_timeout_test
    twime_order_flow_review_test twime_review_session_test twime_order_flow_limits_test
    twime_order_flow_extended_test)

moex_add_twime_case_runner(twime_byte_transport_tests tests/twime_trade
    twime_loopback_transport_test=tests/twime_trade/transport/twime_loopback_transport_test.cpp
    twime_transport_partial_read_test=tests/twime_trade/transport/twime_transport_partial_read_test.cpp
    twime_transport_partial_write_test=tests/twime_trade/transport/twime_transport_partial_write_test.cpp
    twime_transport_remote_close_test=tests/twime_trade/transport/twime_transport_remote_close_test.cpp
    twime_transport_fault_injection_test=tests/twime_trade/transport/twime_transport_fault_injection_test.cpp
    twime_session_byte_stream_establish_test twime_session_byte_stream_fragmentation_test
    twime_session_byte_stream_batched_frames_test twime_session_reconnect_backlog_test
    twime_recovery_backlog_test)

moex_add_twime_case_runner(twime_tcp_transport_tests tests/twime_trade/transport
    twime_tcp_transport_connect_test twime_tcp_transport_partial_read_test
    twime_tcp_transport_partial_write_test twime_tcp_transport_remote_close_test
    twime_tcp_transport_fault_test twime_tcp_transport_reconnect_policy_test
    twime_tcp_transport_loopback_server_test)

moex_add_twime_case_runner(twime_tcp_session_tests tests/twime_trade
    twime_session_tcp_establish_test twime_session_tcp_fragmentation_test
    twime_session_tcp_batched_frames_test twime_session_tcp_remote_close_test
    twime_session_tcp_terminate_flow_test)

moex_add_twime_case_runner(twime_endpoint_gate_tests tests/twime_trade
    twime_endpoint_resolver_test=tests/twime_trade/transport/twime_endpoint_resolver_test.cpp
    twime_test_network_gate_test=tests/twime_trade/transport/twime_test_network_gate_test.cpp
    twime_credential_provider_test=tests/twime_trade/transport/twime_credential_provider_test.cpp
    twime_external_profile_validation_test=tests/twime_trade/transport/twime_external_profile_validation_test.cpp
    twime_external_endpoint_blocking_test=tests/twime_trade/transport/twime_external_endpoint_blocking_test.cpp
    twime_external_endpoint_allow_test=tests/twime_trade/transport/twime_external_endpoint_allow_test.cpp
    twime_session_tcp_external_establish_test twime_manual_operator_gate_test
    twime_external_session_validation_test)

moex_add_twime_case_runner(twime_live_runner_tests tests/twime_trade
    twime_session_health_test twime_session_persistence_test twime_live_session_runner_test
    twime_live_session_reject_test twime_live_session_establish_timeout_test
    twime_live_session_reconnect_disabled_test twime_live_session_reconnect_enabled_test
    twime_live_order_check_test twime_live_order_script_test twime_live_session_clock_test
    twime_heartbeat_gaps_test)

add_custom_target(twime_codegen_check
    COMMAND "${Python3_EXECUTABLE}" "${MOEX_SOURCE_ROOT}/tools/twime_codegen.py"
        --schema "${MOEX_SOURCE_ROOT}/protocols/twime_sbe/schema/twime_spectra-7.7.xml"
        --out "${MOEX_SOURCE_ROOT}/protocols/twime_sbe/generated"
        --check
    COMMENT "Verify deterministic TWIME generated metadata")

add_executable(twime_fixture_check_tool
    ${MOEX_SOURCE_ROOT}/tools/twime_fixture_check.cpp)
target_link_libraries(twime_fixture_check_tool
    PRIVATE
        twime_test_support)
target_compile_features(twime_fixture_check_tool PRIVATE cxx_std_20)
set_property(TARGET twime_fixture_check_tool PROPERTY RUNTIME_OUTPUT_DIRECTORY "${MOEX_TOOLS_BUILD_DIR}")
set_target_properties(twime_fixture_check_tool PROPERTIES OUTPUT_NAME "twime_fixture_check")

add_test(
    NAME twime_codegen_check
    COMMAND "${Python3_EXECUTABLE}" "${MOEX_SOURCE_ROOT}/tests/assert_twime_codegen_deterministic.py"
        "${MOEX_SOURCE_ROOT}")

add_test(
    NAME twime_schema_manifest_check
    COMMAND "${Python3_EXECUTABLE}" "${MOEX_SOURCE_ROOT}/tests/assert_twime_schema_manifest.py"
        "${MOEX_SOURCE_ROOT}")

add_test(
    NAME twime_metadata_invariants_check
    COMMAND "${Python3_EXECUTABLE}" "${MOEX_SOURCE_ROOT}/tests/assert_twime_metadata_invariants.py"
        "${MOEX_SOURCE_ROOT}")

add_test(
    NAME twime_reviewed_fixtures_check
    COMMAND "${Python3_EXECUTABLE}" "${MOEX_SOURCE_ROOT}/tests/assert_twime_reviewed_fixtures.py"
        "${MOEX_SOURCE_ROOT}")

add_test(
    NAME twime_fixture_golden_check
    COMMAND "${MOEX_TOOLS_BUILD_DIR}/twime_fixture_check"
        --fixtures "${MOEX_SOURCE_ROOT}/tests/fixtures/twime_sbe"
        --check)

if(NOT TARGET moex_twime_cert_runner)
    return()
endif()

function(add_cert_scenario_test test_name scenario_path output_name)
    add_test(
        NAME ${test_name}
        COMMAND "${MOEX_APPS_BUILD_DIR}/moex_cert_runner"
            --scenario "${MOEX_SOURCE_ROOT}/${scenario_path}"
            --output-dir "${MOEX_TEST_OUTPUT_DIR}/${output_name}")
endfunction()

add_cert_scenario_test(twime_cert_runner_session_establish cert/scenarios/twime/session_establish.yaml twime-cert-runner)
add_cert_scenario_test(twime_cert_runner_client_sequence_heartbeat cert/scenarios/twime/client_sequence_heartbeat_null_nextseqno.yaml twime-cert-runner)
add_cert_scenario_test(twime_cert_runner_terminate_requires_inbound cert/scenarios/twime/terminate_requires_inbound_terminate.yaml twime-cert-runner)
add_cert_scenario_test(twime_cert_runner_message_counter_reset cert/scenarios/twime/message_counter_reset.yaml twime-cert-runner)
add_cert_scenario_test(twime_cert_runner_order_new_accept_fill cert/scenarios/twime/order_new_accept_fill.yaml twime-cert-runner)
add_cert_scenario_test(twime_cert_runner_order_cancel cert/scenarios/twime/order_cancel.yaml twime-cert-runner)

add_test(
    NAME twime_cert_runner_requires_test_network_arm_for_external_endpoint
    COMMAND "${MOEX_APPS_BUILD_DIR}/moex_cert_runner"
        --profile "${MOEX_SOURCE_ROOT}/tests/fixtures/profiles/twime_external_nonloopback_fixture.yaml"
        --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-external-runner"
        --validate-only)
set_tests_properties(twime_cert_runner_requires_test_network_arm_for_external_endpoint PROPERTIES WILL_FAIL TRUE)

add_test(
    NAME twime_cert_runner_requires_credentials_for_external_endpoint
    COMMAND "${MOEX_APPS_BUILD_DIR}/moex_cert_runner"
        --profile "${MOEX_SOURCE_ROOT}/tests/fixtures/profiles/twime_external_nonloopback_fixture.yaml"
        --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-external-runner"
        --armed-test-network
        --validate-only)
set_tests_properties(twime_cert_runner_requires_credentials_for_external_endpoint PROPERTIES WILL_FAIL TRUE)

add_test(
    NAME twime_cert_runner_redacts_credentials_in_output
    COMMAND "${Python3_EXECUTABLE}" "${MOEX_SOURCE_ROOT}/tests/assert_twime_cert_runner_redaction.py"
        "${MOEX_APPS_BUILD_DIR}/moex_cert_runner"
        "${MOEX_SOURCE_ROOT}/tests/fixtures/profiles/twime_external_nonloopback_fixture.yaml"
        "${MOEX_TEST_OUTPUT_DIR}/twime-external-runner-redaction"
        "MOEX_TWIME_TEST_CREDENTIALS")
add_test(
    NAME twime_cert_runner_requires_test_session_arm_for_external_endpoint
    COMMAND "${MOEX_APPS_BUILD_DIR}/moex_cert_runner"
        --profile "${MOEX_SOURCE_ROOT}/tests/fixtures/profiles/twime_live_session_nonloopback_fixture.yaml"
        --scenario "${MOEX_SOURCE_ROOT}/cert/scenarios/twime/live_test_session_establish.yaml"
        --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-live-session-runner"
        --armed-test-network)
set_tests_properties(twime_cert_runner_requires_test_session_arm_for_external_endpoint PROPERTIES WILL_FAIL TRUE)
add_test(
    NAME twime_cert_runner_requires_credentials_for_live_external_endpoint
    COMMAND "${MOEX_APPS_BUILD_DIR}/moex_cert_runner"
        --profile "${MOEX_SOURCE_ROOT}/tests/fixtures/profiles/twime_live_session_nonloopback_fixture.yaml"
        --scenario "${MOEX_SOURCE_ROOT}/cert/scenarios/twime/live_test_session_establish.yaml"
        --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-live-session-runner"
        --armed-test-network
        --armed-test-session)
set_tests_properties(twime_cert_runner_requires_credentials_for_live_external_endpoint PROPERTIES WILL_FAIL TRUE)

# The live order check: validate-only runs on a loopback endpoint, so nothing is sent anywhere.
set(MOEX_TWIME_ORDER_CHECK_ARGS
    --cl-ord-id-file "${MOEX_TEST_OUTPUT_DIR}/twime-cl-ord-id-moex_twime_order_check_args.mark"
    --cl-ord-id-file-create
    --profile-id twime_order_check_cli
    --endpoint-host 127.0.0.1
    --endpoint-port 9
    --scenario-id twime_live_test_order_place_cancel
    --order-security-id 347990
    --order-side buy
    --order-price 101.5
    --order-account TST0001
    --validate-only)
add_test(
    NAME twime_cert_runner_order_check_requires_order_arm
    COMMAND "${MOEX_APPS_BUILD_DIR}/moex_twime_cert_runner"
        ${MOEX_TWIME_ORDER_CHECK_ARGS}
        --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-order-check-unarmed")
set_tests_properties(twime_cert_runner_order_check_requires_order_arm PROPERTIES WILL_FAIL TRUE)
add_test(
    NAME twime_cert_runner_order_check_validates_plan
    COMMAND "${MOEX_APPS_BUILD_DIR}/moex_twime_cert_runner"
        ${MOEX_TWIME_ORDER_CHECK_ARGS}
        --armed-test-order-send
        --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-order-check-armed")
add_test(
    NAME twime_cert_runner_order_check_refuses_bad_price
    COMMAND "${MOEX_APPS_BUILD_DIR}/moex_twime_cert_runner"
        ${MOEX_TWIME_ORDER_CHECK_ARGS}
        --armed-test-order-send
        --order-price 101.123456
        --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-order-check-bad-price")
set_tests_properties(twime_cert_runner_order_check_refuses_bad_price PROPERTIES WILL_FAIL TRUE)
add_test(
    NAME twime_cert_runner_order_flags_need_order_scenario
    COMMAND "${MOEX_APPS_BUILD_DIR}/moex_twime_cert_runner"
        --profile-id twime_order_flags_cli
        --endpoint-host 127.0.0.1
        --endpoint-port 9
        --scenario-id twime_live_test_session_establish
        --armed-test-order-send
        --validate-only
        --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-order-flags-session")
set_tests_properties(twime_cert_runner_order_flags_need_order_scenario PROPERTIES WILL_FAIL TRUE)
set(MOEX_TWIME_ORDER_SCRIPT_ARGS
    --cl-ord-id-file "${MOEX_TEST_OUTPUT_DIR}/twime-cl-ord-id-moex_twime_order_script_args.mark"
    --cl-ord-id-file-create
    --profile-id twime_order_script_cli
    --endpoint-host 127.0.0.1
    --endpoint-port 9
    --scenario-id twime_live_test_order_script
    --order-script "${MOEX_SOURCE_ROOT}/tests/fixtures/twime/order_script_example.txt"
    --order-security-id 347990
    --order-account TST0001
    --validate-only)
add_test(
    NAME twime_cert_runner_order_script_requires_order_arm
    COMMAND "${MOEX_APPS_BUILD_DIR}/moex_twime_cert_runner"
        ${MOEX_TWIME_ORDER_SCRIPT_ARGS}
        --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-order-script-unarmed")
set_tests_properties(twime_cert_runner_order_script_requires_order_arm PROPERTIES WILL_FAIL TRUE)
add_test(
    NAME twime_cert_runner_order_script_validates
    COMMAND "${MOEX_APPS_BUILD_DIR}/moex_twime_cert_runner"
        ${MOEX_TWIME_ORDER_SCRIPT_ARGS}
        --armed-test-order-send
        --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-order-script-armed")
# The operator scripts (seal, pre-flight, run) refuse every difference from a sealed deployment; nothing is sent.
add_test(
    NAME twime_live_replay_requires_complete_window
    COMMAND "${Python3_EXECUTABLE}" "${MOEX_SOURCE_ROOT}/tests/twime_trade/twime_live_replay_test.py"
        "${MOEX_APPS_BUILD_DIR}/moex_twime_cert_runner")
add_test(
    NAME twime_pair_export_test
    COMMAND "${Python3_EXECUTABLE}" -B "${MOEX_SOURCE_ROOT}/tests/twime_trade/twime_pair_export_test.py")
add_test(
    NAME twime_operator_scripts_refuse_unsealed_changes
    COMMAND "${Python3_EXECUTABLE}" "${MOEX_SOURCE_ROOT}/tests/twime_trade/twime_operator_scripts_test.py"
        "${MOEX_SOURCE_ROOT}/scripts/twime")
# Every operator order script parses as a sealed run would read it (validate-only on loopback: nothing is sent).
file(GLOB MOEX_TWIME_OPERATOR_ORDER_SCRIPTS CONFIGURE_DEPENDS "${MOEX_SOURCE_ROOT}/scripts/twime/order-scripts/*.txt")
foreach(script IN LISTS MOEX_TWIME_OPERATOR_ORDER_SCRIPTS)
    get_filename_component(script_name "${script}" NAME_WE)
    add_test(
        NAME twime_operator_order_script_parses_${script_name}
        COMMAND "${MOEX_APPS_BUILD_DIR}/moex_twime_cert_runner"
            --cl-ord-id-file "${MOEX_TEST_OUTPUT_DIR}/twime-cl-ord-id-operator-${script_name}.mark"
            --cl-ord-id-file-create
            --profile-id twime_operator_script_cli
            --endpoint-host 127.0.0.1
            --endpoint-port 9
            --scenario-id twime_live_test_order_script
            --order-script "${script}"
            --order-security-id 4519450
            --order-account TST0001
            --order-max-quantity 1
            --armed-test-order-send
            --validate-only
            --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-operator-order-script-${script_name}")
endforeach()
# A missing ClOrdID mark file stops the run unless --cl-ord-id-file-create says it is the login's first.
add_test(
    NAME twime_cert_runner_order_script_refuses_missing_mark
    COMMAND "${MOEX_APPS_BUILD_DIR}/moex_twime_cert_runner"
        --cl-ord-id-file "${MOEX_TEST_OUTPUT_DIR}/twime-cl-ord-id-never-created.mark"
        --profile-id twime_order_script_cli
        --endpoint-host 127.0.0.1
        --endpoint-port 9
        --scenario-id twime_live_test_order_script
        --order-script "${MOEX_SOURCE_ROOT}/tests/fixtures/twime/order_script_example.txt"
        --order-security-id 347990
        --order-account TST0001
        --validate-only
        --armed-test-order-send
        --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-order-script-missing-mark")
set_tests_properties(twime_cert_runner_order_script_refuses_missing_mark PROPERTIES
    PASS_REGULAR_EXPRESSION "does not exist; a lost, restored or alternate mark file could repeat ClOrdIDs")
add_test(
    NAME twime_cert_runner_order_script_refuses_single_order_flags
    COMMAND "${MOEX_APPS_BUILD_DIR}/moex_twime_cert_runner"
        ${MOEX_TWIME_ORDER_SCRIPT_ARGS}
        --armed-test-order-send
        --order-side buy
        --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-order-script-side")
set_tests_properties(twime_cert_runner_order_script_refuses_single_order_flags PROPERTIES WILL_FAIL TRUE)
add_test(
    NAME twime_cert_runner_hold_needs_heartbeat_scenario
    COMMAND "${MOEX_APPS_BUILD_DIR}/moex_twime_cert_runner"
        --profile-id twime_hold_cli
        --endpoint-host 127.0.0.1
        --endpoint-port 9
        --scenario-id twime_live_test_session_establish
        --hold-ms 1000
        --validate-only
        --output-dir "${MOEX_TEST_OUTPUT_DIR}/twime-hold-establish")
set_tests_properties(twime_cert_runner_hold_needs_heartbeat_scenario PROPERTIES WILL_FAIL TRUE)
