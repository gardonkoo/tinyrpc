# Test targets: the core library is header only, so unit tests are the first
# consumers that link gtest. Dependencies stay isolated behind
# TINYRPC_BUILD_TESTS.
find_package(Threads REQUIRED)

tinyrpc_fetch_googletest()

# The frame fuzz corpus is generated, not committed: a seed is a binary file, and a binary
# file in a diff cannot be reviewed, while the script that writes every byte can be. One
# target turns fuzz/corpus/generate_frame_seeds.py into the files the corpus test and the
# fuzzer read, so there is a single copy of the truth and it is the script.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(TINYRPC_FUZZ_CORPUS_DIR "${CMAKE_CURRENT_BINARY_DIR}/fuzz-corpus")
add_custom_target(tinyrpc_fuzz_corpus
    COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_SOURCE_DIR}/fuzz/corpus/generate_frame_seeds.py"
            --output "${TINYRPC_FUZZ_CORPUS_DIR}"
    COMMENT "Generating the frame fuzz corpus"
    VERBATIM)

add_executable(tinyrpc_tests
    expected_test.cpp
    socket_helper_test.cpp
    ipv6_round_trip_test.cpp
    resolver_test.cpp
    registry_test.cpp
    rpc_discovery_test.cpp
    error_code_test.cpp
    version_test.cpp
    fd_guard_test.cpp
    buffer_view_test.cpp
    buffer_test.cpp
    base64_test.cpp
    constant_time_test.cpp
    lru_key_table_test.cpp
    net_admission_test.cpp
    rpc_edge_policy_test.cpp
    varint_test.cpp
    frame_test.cpp
    idl_codec_test.cpp
    idl_parser_test.cpp
    idl_proto_gap_test.cpp
    idl_reserved_test.cpp
    idl_import_test.cpp
    idl_generator_test.cpp
    idl_stream_test.cpp
    log_rotating_file_test.cpp
    log_test.cpp
    log_edge_test.cpp
    interval_log_gate_test.cpp
    thread_pool_test.cpp
    reactor_test.cpp
    event_loop_test.cpp
    io_driver_test.cpp
    async_dial_test.cpp
    async_lookup_test.cpp
    client_connection_test.cpp
    client_endpoint_test.cpp
    client_loop_test.cpp
    socket_platform_test.cpp
    iocp_event_loop_test.cpp
    connection_test.cpp
    connection_manager_test.cpp
    timer_wheel_test.cpp
    trace_test.cpp
    batch_exporter_test.cpp
    otlp_exporter_test.cpp
    trace_config_test.cpp
    trace_w3c_test.cpp
    trace_config_bounds_test.cpp
    trace_exporter_label_test.cpp
    ini_test.cpp
    tls_config_test.cpp
    json_test.cpp
    config_limits_test.cpp
    metrics_registry_test.cpp
    metrics_exemplar_test.cpp
    otlp_metrics_test.cpp
    util_edge_test.cpp
    load_balancer_test.cpp
    load_balancer_concurrency_test.cpp
    circuit_breaker_test.cpp
    rate_limiter_test.cpp
    rpc_server_test.cpp
    protocol_session_test.cpp
    fuzz_corpus_test.cpp
    streaming_test.cpp
    rpc_client_test.cpp
    rpc_client_idempotency_test.cpp
    rpc_client_retry_test.cpp
    grpc_client_test.cpp
    rpc_client_stream_test.cpp
    rpc_channel_test.cpp
    interceptor_test.cpp
    retry_budget_test.cpp
    resilience_test.cpp
    connection_pool_test.cpp
    multi_reactor_test.cpp
    accept_dispatcher_test.cpp
    http_test.cpp
    http_message_test.cpp
    http_method_test.cpp
    http_client_test.cpp
    http_response_reader_test.cpp
    http_server_route_test.cpp
    http_body_test.cpp
    http_content_coding_test.cpp
    http_content_coding_server_test.cpp
    http_client_content_coding_test.cpp
    http_chunked_request_test.cpp
    http_stream_response_test.cpp
    http_upgrade_test.cpp
    http_bodyless_test.cpp
    http_edge_policy_test.cpp
    admin_server_config_test.cpp
    admin_runtime_binder_test.cpp
    admin_live_config_test.cpp
    server_limits_wiring_test.cpp
    admin_server_lifecycle_test.cpp
    admin_identity_test.cpp
    admin_auth_throttle_test.cpp
    admin_audit_record_test.cpp
    admin_token_lifecycle_test.cpp
    admin_csrf_test.cpp
    http2_frame_test.cpp
    http2_grpc_test.cpp
    http2_hpack_test.cpp
    http2_server_test.cpp
    http2_conformance_test.cpp
    http2_client_test.cpp
    http2_keepalive_probe_test.cpp
    http2_handler_pool_test.cpp
    http2_call_deadline_test.cpp
    http2_grpc_stream_test.cpp
    http2_grpc_server_stream_test.cpp
    http2_grpc_client_stream_test.cpp
    http2_grpc_bidi_stream_test.cpp
    http2_grpc_cancel_test.cpp
    http2_grpc_method_kind_test.cpp
    rpc_invoke_stream_test.cpp
    grpc_bridge_stream_test.cpp
    grpc_metadata_test.cpp
    grpc_compression_test.cpp
    grpc_status_details_test.cpp
    grpc_wellknown_test.cpp
    grpc_reflection_test.cpp
    tls_transport_test.cpp
    http_tls_status_test.cpp
    tls_alpn_test.cpp
    option_bounds_test.cpp
    examples_config_test.cpp
    graceful_shutdown_test.cpp
    reflection_test.cpp
    authorization_test.cpp
    audit_log_test.cpp
    audit_file_sink_test.cpp
    rotating_file_test.cpp
    audit_admin_test.cpp
    edge_policy_test.cpp
    peer_limiter_test.cpp
    identity_limiter_test.cpp
    scheduling_test.cpp
    config_apply_test.cpp
    runtime_config_binder_test.cpp
    admin_readiness_test.cpp
    dns_registry_test.cpp
    fault_injection_test.cpp)

# Payload compression is an optional component, so its tests come with it: a build that
# does not carry zstd would otherwise fail to link a test that exercises it.
if(TARGET tinyrpc_compress)
    target_sources(tinyrpc_tests PRIVATE compression_test.cpp grpc_encoding_test.cpp)
    target_compile_definitions(tinyrpc_tests PRIVATE TINYRPC_TEST_COMPRESSION=1)
endif()

# TLS is an optional component too, and its end to end test is the only thing that proves
# the transport seam carries a real call. It links whichever backends the build carries.
# The protocol mux belongs here as well: its plaintext cases could stand alone, but the
# decision it exists for is ALPN, which is only provable with a real handshake.
if(TARGET tinyrpc_tls)
    target_sources(tinyrpc_tests PRIVATE tls_test.cpp http_tls_test.cpp http_protocol_mux_test.cpp
                                      tls_assembly_test.cpp tls_reload_test.cpp tls_reloader_test.cpp
                                      tls_resolve_test.cpp http_tls_wiring_test.cpp
                                      mux_tls_wiring_test.cpp
                                      tls_rpc_wiring_test.cpp
                                      admin_tls_reload_test.cpp
                                     
                                      http_client_tls_wiring_test.cpp tls_ipv6_test.cpp
                                      tls_session_store_test.cpp tls_resumption_test.cpp
                                      tls_ticket_key_test.cpp tls_cross_provider_test.cpp)
endif()

tinyrpc_apply_build_options(tinyrpc_tests)
target_compile_definitions(tinyrpc_tests PRIVATE TINYRPC_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_compile_definitions(tinyrpc_tests PRIVATE TINYRPC_FUZZ_CORPUS_DIR="${TINYRPC_FUZZ_CORPUS_DIR}")
#The tests pin reflection on rather than inherit the option, which defaults to on: the handler
#is the only thing -DTINYRPC_ENABLE_REFLECTION=OFF removes, and a test build that turned it off
#would take the coverage of a file the default build ships down with it.
target_compile_definitions(tinyrpc_tests PRIVATE TINYRPC_ENABLE_REFLECTION=1)
target_link_libraries(tinyrpc_tests PRIVATE GTest::gmock_main Threads::Threads)
if(TARGET tinyrpc_compress)
    target_link_libraries(tinyrpc_tests PRIVATE tinyrpc_compress)
endif()
if(TARGET tinyrpc_tls)
    target_link_libraries(tinyrpc_tests PRIVATE tinyrpc::tls)
endif()
if(_tinyrpc_io_winsock_abi)
    target_link_libraries(tinyrpc_tests PRIVATE ws2_32)
endif()

include(GoogleTest)
gtest_discover_tests(tinyrpc_tests DISCOVERY_TIMEOUT 30)
add_dependencies(tinyrpc_tests tinyrpc_fuzz_corpus)

# The conformance target: the wire contract an external implementation has to reproduce.
# Its translation unit includes only the public headers, so it sees exactly what a
# consumer that installed the package sees, and it is built as its own binary so the
# contract is checked under every test mode without widening the unit test binary.
add_executable(tinyrpc_conformance conformance_test.cpp conformance_fixture_test.cpp)
tinyrpc_apply_build_options(tinyrpc_conformance)
target_compile_definitions(tinyrpc_conformance PRIVATE
    TINYRPC_CONFORMANCE_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/conformance/fixtures")
target_link_libraries(tinyrpc_conformance PRIVATE GTest::gmock_main Threads::Threads)
gtest_discover_tests(tinyrpc_conformance DISCOVERY_TIMEOUT 30)

# A consumer that includes only the installed umbrella header. Building and running it
# catches missing includes and unlinked core definitions in both delivery modes.
add_executable(tinyrpc_umbrella_consumer umbrella_consumer_test.cpp)
tinyrpc_apply_build_options(tinyrpc_umbrella_consumer)
add_test(NAME tinyrpc_umbrella_consumer COMMAND tinyrpc_umbrella_consumer)

# The other delivery mode, and the reason it is two translation units rather than one.
#
# Header-only means every consumer that includes a header gets the definition. A body that
# lost its `inline` on the way into a detail header still compiles and still links inside a
# single unit -- the duplicate only appears when a second unit defines it too. Both units
# below include the same implementation headers and are linked into one executable, so that
# mistake is a link error here instead of a mystery in a consumer's build.
if(TINYRPC_HEADER_ONLY)
    add_executable(tinyrpc_header_only_link
        header_only_link_first.cpp
        header_only_link_second.cpp)
    tinyrpc_apply_build_options(tinyrpc_header_only_link)
    target_link_libraries(tinyrpc_header_only_link PRIVATE GTest::gmock_main Threads::Threads)
    gtest_discover_tests(tinyrpc_header_only_link DISCOVERY_TIMEOUT 30)
endif()

# End to end check for the IDL compiler: idlc turns tests/data/echo.idl into a
# typed header at build time, and the test below compiles and exercises it.
if(TARGET idlc)
    set(TINYRPC_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
    set(TINYRPC_ECHO_IDL "${CMAKE_CURRENT_SOURCE_DIR}/data/echo.idl")
    set(TINYRPC_ECHO_HEADER "${TINYRPC_GENERATED_DIR}/echo.idl.hpp")
    set(TINYRPC_ECHO_CLIENT_HEADER "${TINYRPC_GENERATED_DIR}/echo.idl.client.hpp")
    set(TINYRPC_ECHO_SERVER_HEADER "${TINYRPC_GENERATED_DIR}/echo.idl.server.hpp")

    add_custom_command(
        OUTPUT "${TINYRPC_ECHO_HEADER}" "${TINYRPC_ECHO_CLIENT_HEADER}"
               "${TINYRPC_ECHO_SERVER_HEADER}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${TINYRPC_GENERATED_DIR}"
        COMMAND $<TARGET_FILE:idlc>
                --input "${TINYRPC_ECHO_IDL}"
                --output "${TINYRPC_ECHO_HEADER}"
                --client-output "${TINYRPC_ECHO_CLIENT_HEADER}"
                --server-output "${TINYRPC_ECHO_SERVER_HEADER}"
                --namespace demo::echo
                --guard TINYRPC_GENERATED_ECHO_IDL_HPP_
        DEPENDS idlc "${TINYRPC_ECHO_IDL}"
        COMMENT "Generating typed, client and server headers from echo.idl"
        VERBATIM)

    add_executable(tinyrpc_idlc_generated_tests
        idl_generated_compile_test.cpp
        "${TINYRPC_ECHO_HEADER}"
        "${TINYRPC_ECHO_CLIENT_HEADER}"
        "${TINYRPC_ECHO_SERVER_HEADER}")
    tinyrpc_apply_build_options(tinyrpc_idlc_generated_tests)
    target_include_directories(tinyrpc_idlc_generated_tests PRIVATE "${TINYRPC_GENERATED_DIR}")
    target_compile_definitions(tinyrpc_idlc_generated_tests
        PRIVATE TINYRPC_TEST_IDL_PATH="${TINYRPC_ECHO_IDL}")
    target_link_libraries(tinyrpc_idlc_generated_tests
        PRIVATE GTest::gmock_main Threads::Threads)

    gtest_discover_tests(tinyrpc_idlc_generated_tests DISCOVERY_TIMEOUT 30)

    # End to end check for map / oneof support: idlc turns tests/data/map_oneof.idl
    # into typed headers, and the test below compiles and exercises them.
    set(TINYRPC_FEATURES_IDL "${CMAKE_CURRENT_SOURCE_DIR}/data/map_oneof.idl")
    set(TINYRPC_FEATURES_HEADER "${TINYRPC_GENERATED_DIR}/map_oneof.idl.hpp")
    set(TINYRPC_FEATURES_CLIENT_HEADER "${TINYRPC_GENERATED_DIR}/map_oneof.idl.client.hpp")
    set(TINYRPC_FEATURES_SERVER_HEADER "${TINYRPC_GENERATED_DIR}/map_oneof.idl.server.hpp")

    add_custom_command(
        OUTPUT "${TINYRPC_FEATURES_HEADER}" "${TINYRPC_FEATURES_CLIENT_HEADER}"
               "${TINYRPC_FEATURES_SERVER_HEADER}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${TINYRPC_GENERATED_DIR}"
        COMMAND $<TARGET_FILE:idlc>
                --input "${TINYRPC_FEATURES_IDL}"
                --output "${TINYRPC_FEATURES_HEADER}"
                --client-output "${TINYRPC_FEATURES_CLIENT_HEADER}"
                --server-output "${TINYRPC_FEATURES_SERVER_HEADER}"
                --namespace demo::features
                --guard TINYRPC_GENERATED_MAP_ONEOF_IDL_HPP_
        DEPENDS idlc "${TINYRPC_FEATURES_IDL}"
        COMMENT "Generating typed, client and server headers from map_oneof.idl"
        VERBATIM)

    add_executable(tinyrpc_idlc_features_generated_tests
        idl_map_oneof_test.cpp
        "${TINYRPC_FEATURES_HEADER}"
        "${TINYRPC_FEATURES_CLIENT_HEADER}"
        "${TINYRPC_FEATURES_SERVER_HEADER}")
    tinyrpc_apply_build_options(tinyrpc_idlc_features_generated_tests)
    target_include_directories(tinyrpc_idlc_features_generated_tests
        PRIVATE "${TINYRPC_GENERATED_DIR}")
    target_compile_definitions(tinyrpc_idlc_features_generated_tests
        PRIVATE TINYRPC_TEST_FEATURES_IDL_PATH="${TINYRPC_FEATURES_IDL}")
    target_link_libraries(tinyrpc_idlc_features_generated_tests
        PRIVATE GTest::gmock_main Threads::Threads)

    gtest_discover_tests(tinyrpc_idlc_features_generated_tests DISCOVERY_TIMEOUT 30)

    # End to end check for borrowed fields: borrowed.idl asks two string-ish fields to decode
    # as views into the request bytes, and the test below compiles that header and round-trips
    # it through the typed encode/decode pair and the in-place dispatcher.
    set(TINYRPC_BORROWED_IDL "${CMAKE_CURRENT_SOURCE_DIR}/data/borrowed.idl")
    set(TINYRPC_BORROWED_HEADER "${TINYRPC_GENERATED_DIR}/borrowed.idl.hpp")
    set(TINYRPC_BORROWED_CLIENT_HEADER "${TINYRPC_GENERATED_DIR}/borrowed.idl.client.hpp")
    set(TINYRPC_BORROWED_SERVER_HEADER "${TINYRPC_GENERATED_DIR}/borrowed.idl.server.hpp")

    add_custom_command(
        OUTPUT "${TINYRPC_BORROWED_HEADER}" "${TINYRPC_BORROWED_CLIENT_HEADER}"
               "${TINYRPC_BORROWED_SERVER_HEADER}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${TINYRPC_GENERATED_DIR}"
        COMMAND $<TARGET_FILE:idlc>
                --input "${TINYRPC_BORROWED_IDL}"
                --output "${TINYRPC_BORROWED_HEADER}"
                --client-output "${TINYRPC_BORROWED_CLIENT_HEADER}"
                --server-output "${TINYRPC_BORROWED_SERVER_HEADER}"
                --namespace demo::borrowed
                --guard TINYRPC_GENERATED_BORROWED_IDL_HPP_
        DEPENDS idlc "${TINYRPC_BORROWED_IDL}"
        COMMENT "Generating typed, client and server headers from borrowed.idl"
        VERBATIM)

    add_executable(tinyrpc_idlc_borrowed_generated_tests
        idl_borrowed_test.cpp
        "${TINYRPC_BORROWED_HEADER}"
        "${TINYRPC_BORROWED_CLIENT_HEADER}"
        "${TINYRPC_BORROWED_SERVER_HEADER}")
    tinyrpc_apply_build_options(tinyrpc_idlc_borrowed_generated_tests)
    target_include_directories(tinyrpc_idlc_borrowed_generated_tests
        PRIVATE "${TINYRPC_GENERATED_DIR}")
    target_compile_definitions(tinyrpc_idlc_borrowed_generated_tests
        PRIVATE TINYRPC_TEST_BORROWED_IDL_PATH="${TINYRPC_BORROWED_IDL}")
    target_link_libraries(tinyrpc_idlc_borrowed_generated_tests
        PRIVATE GTest::gmock_main Threads::Threads)

    gtest_discover_tests(tinyrpc_idlc_borrowed_generated_tests DISCOVERY_TIMEOUT 30)

    # End to end check for streaming stubs: chat.idl declares one method of each kind, so
    # the generated client and dispatcher are exercised against a real server.
    set(TINYRPC_CHAT_IDL "${CMAKE_CURRENT_SOURCE_DIR}/data/chat.idl")
    set(TINYRPC_CHAT_HEADER "${TINYRPC_GENERATED_DIR}/chat.idl.hpp")
    set(TINYRPC_CHAT_CLIENT_HEADER "${TINYRPC_GENERATED_DIR}/chat.idl.client.hpp")
    set(TINYRPC_CHAT_SERVER_HEADER "${TINYRPC_GENERATED_DIR}/chat.idl.server.hpp")

    add_custom_command(
        OUTPUT "${TINYRPC_CHAT_HEADER}" "${TINYRPC_CHAT_CLIENT_HEADER}"
               "${TINYRPC_CHAT_SERVER_HEADER}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${TINYRPC_GENERATED_DIR}"
        COMMAND $<TARGET_FILE:idlc>
                --input "${TINYRPC_CHAT_IDL}"
                --output "${TINYRPC_CHAT_HEADER}"
                --client-output "${TINYRPC_CHAT_CLIENT_HEADER}"
                --server-output "${TINYRPC_CHAT_SERVER_HEADER}"
                --namespace demo::chat
                --guard TINYRPC_GENERATED_CHAT_IDL_HPP_
        DEPENDS idlc "${TINYRPC_CHAT_IDL}"
        COMMENT "Generating typed, client and server headers from chat.idl"
        VERBATIM)

    add_executable(tinyrpc_idlc_stream_generated_tests
        idl_stream_generated_test.cpp
        "${TINYRPC_CHAT_HEADER}"
        "${TINYRPC_CHAT_CLIENT_HEADER}"
        "${TINYRPC_CHAT_SERVER_HEADER}")
    tinyrpc_apply_build_options(tinyrpc_idlc_stream_generated_tests)
    target_include_directories(tinyrpc_idlc_stream_generated_tests
        PRIVATE "${TINYRPC_GENERATED_DIR}")
    target_compile_definitions(tinyrpc_idlc_stream_generated_tests
        PRIVATE TINYRPC_TEST_CHAT_IDL_PATH="${TINYRPC_CHAT_IDL}")
    target_link_libraries(tinyrpc_idlc_stream_generated_tests
        PRIVATE GTest::gmock_main Threads::Threads)

    gtest_discover_tests(tinyrpc_idlc_stream_generated_tests DISCOVERY_TIMEOUT 30)

    # End to end check for a schema split across files: echo_split.idl imports base.idl, so
    # idlc has to resolve the tree before it can emit anything, and the test below reads the
    # same tree back through parse_idl_file.
    set(TINYRPC_SPLIT_ROOT_IDL "${CMAKE_CURRENT_SOURCE_DIR}/data/echo_split.idl")
    set(TINYRPC_SPLIT_IMPORTED_IDL "${CMAKE_CURRENT_SOURCE_DIR}/data/base.idl")
    set(TINYRPC_SPLIT_HEADER "${TINYRPC_GENERATED_DIR}/echo_split.idl.hpp")

    add_custom_command(
        OUTPUT "${TINYRPC_SPLIT_HEADER}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${TINYRPC_GENERATED_DIR}"
        COMMAND $<TARGET_FILE:idlc>
                --input "${TINYRPC_SPLIT_ROOT_IDL}"
                --output "${TINYRPC_SPLIT_HEADER}"
                --namespace demo::split
                --guard TINYRPC_GENERATED_ECHO_SPLIT_IDL_HPP_
        DEPENDS idlc "${TINYRPC_SPLIT_ROOT_IDL}" "${TINYRPC_SPLIT_IMPORTED_IDL}"
        COMMENT "Generating typed headers from a schema split across two files"
        VERBATIM)

    add_executable(tinyrpc_idlc_split_generated_tests
        idl_split_generated_test.cpp
        "${TINYRPC_SPLIT_HEADER}")
    tinyrpc_apply_build_options(tinyrpc_idlc_split_generated_tests)
    target_include_directories(tinyrpc_idlc_split_generated_tests
        PRIVATE "${TINYRPC_GENERATED_DIR}")
    target_compile_definitions(tinyrpc_idlc_split_generated_tests
        PRIVATE TINYRPC_TEST_SPLIT_IDL_PATH="${TINYRPC_SPLIT_ROOT_IDL}")
    target_link_libraries(tinyrpc_idlc_split_generated_tests
        PRIVATE GTest::gmock_main Threads::Threads)

    gtest_discover_tests(tinyrpc_idlc_split_generated_tests DISCOVERY_TIMEOUT 30)

    # The generated headers on their own, without the test binaries that consume them.
    # scripts/tidy.sh builds this target and nothing else: the analyser needs the
    # headers to exist (one missing include turns into a screen of cascade diagnostics)
    # but has no use for a compiled tree, and compiling all of it was the largest single
    # cost in each analyser job. Any new generated header belongs in this list.
    add_custom_target(tinyrpc_idl_generated
        DEPENDS
            "${TINYRPC_ECHO_HEADER}" "${TINYRPC_ECHO_CLIENT_HEADER}" "${TINYRPC_ECHO_SERVER_HEADER}"
            "${TINYRPC_FEATURES_HEADER}" "${TINYRPC_FEATURES_CLIENT_HEADER}"
            "${TINYRPC_FEATURES_SERVER_HEADER}"
            "${TINYRPC_CHAT_HEADER}" "${TINYRPC_CHAT_CLIENT_HEADER}" "${TINYRPC_CHAT_SERVER_HEADER}"
            "${TINYRPC_BORROWED_HEADER}" "${TINYRPC_BORROWED_CLIENT_HEADER}"
            "${TINYRPC_BORROWED_SERVER_HEADER}"
            "${TINYRPC_SPLIT_HEADER}")
endif()

if(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "CYGWIN")
    # Windows platform-layer tests: SocketHandle, winsock, socket error mapping,
    # event loop facade and (on IOCP backend builds) the IOCP driver. The full
    # gtest suite is built separately as tinyrpc_tests; see docs/cross_platform.md.
    add_executable(tinyrpc_platform_tests
        event_loop_test.cpp
        socket_platform_test.cpp
        iocp_event_loop_test.cpp)
    tinyrpc_apply_compile_options(tinyrpc_platform_tests)
    target_include_directories(tinyrpc_platform_tests PRIVATE ${PROJECT_SOURCE_DIR}/include)
    target_compile_definitions(tinyrpc_platform_tests PRIVATE ${_tinyrpc_io_compile_definitions})
    target_link_libraries(tinyrpc_platform_tests PRIVATE GTest::gmock_main Threads::Threads)
    if(_tinyrpc_io_winsock_abi)
        target_link_libraries(tinyrpc_platform_tests PRIVATE ws2_32)
    endif()
    gtest_discover_tests(tinyrpc_platform_tests)

    # End-to-end smoke test for the native Windows upper network layer: builds the
    # compiled core archive, runs RpcServer over the readiness reactor/driver seam
    # and performs one RpcChannel call. It has no gtest dependency so the same
    # binary validates MSVC, MinGW and Cygwin jobs.
    add_executable(tinyrpc_windows_smoke windows_smoke.cpp)
    tinyrpc_apply_compile_options(tinyrpc_windows_smoke)
    target_link_libraries(tinyrpc_windows_smoke PRIVATE tinyrpc Threads::Threads)
    add_test(NAME tinyrpc_windows_smoke COMMAND tinyrpc_windows_smoke)
endif()
