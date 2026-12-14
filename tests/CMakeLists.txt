# Test targets: the core library is header only, so unit tests are the first
# consumers that link gtest. Dependencies stay isolated behind
# TINYRPC_BUILD_TESTS.
find_package(Threads REQUIRED)

tinyrpc_fetch_googletest()

add_executable(tinyrpc_tests
    expected_test.cpp
    socket_helper_test.cpp
    resolver_test.cpp
    registry_test.cpp
    rpc_discovery_test.cpp
    error_code_test.cpp
    version_test.cpp
    fd_guard_test.cpp
    buffer_view_test.cpp
    buffer_test.cpp
    varint_test.cpp
    frame_test.cpp
    idl_codec_test.cpp
    idl_parser_test.cpp
    idl_generator_test.cpp
    idl_stream_test.cpp
    log_test.cpp
    log_edge_test.cpp
    thread_pool_test.cpp
    memory_pool_test.cpp
    reactor_test.cpp
    connection_test.cpp
    connection_manager_test.cpp
    timer_wheel_test.cpp
    trace_test.cpp
    batch_exporter_test.cpp
    otlp_exporter_test.cpp
    trace_config_test.cpp
    trace_config_bounds_test.cpp
    trace_exporter_label_test.cpp
    ini_test.cpp
    json_test.cpp
    config_limits_test.cpp
    metrics_registry_test.cpp
    util_edge_test.cpp
    load_balancer_test.cpp
    circuit_breaker_test.cpp
    rate_limiter_test.cpp
    rpc_server_test.cpp
    protocol_session_test.cpp
    streaming_test.cpp
    rpc_client_test.cpp
    rpc_client_stream_test.cpp
    rpc_channel_test.cpp
    interceptor_test.cpp
    resilience_test.cpp
    connection_pool_test.cpp
    multi_reactor_test.cpp
    accept_dispatcher_test.cpp
    http_test.cpp
    http_message_test.cpp
    http_client_test.cpp
    admin_server_config_test.cpp
    option_bounds_test.cpp
    examples_config_test.cpp
    graceful_shutdown_test.cpp
    reflection_test.cpp
    authorization_test.cpp
    audit_log_test.cpp
    audit_admin_test.cpp
    peer_limiter_test.cpp
    identity_limiter_test.cpp
    scheduling_test.cpp
    config_apply_test.cpp
    admin_readiness_test.cpp
    dns_registry_test.cpp)

# Payload compression is an optional component, so its tests come with it: a build that
# does not carry zstd would otherwise fail to link a test that exercises it.
if(TARGET tinyrpc_compress)
    target_sources(tinyrpc_tests PRIVATE compression_test.cpp)
endif()

# TLS is an optional component too, and its end to end test is the only thing that proves
# the transport seam carries a real call. It links whichever backends the build carries.
if(TARGET tinyrpc_tls)
    target_sources(tinyrpc_tests PRIVATE tls_test.cpp http_tls_test.cpp)
endif()

tinyrpc_apply_build_options(tinyrpc_tests)
target_compile_definitions(tinyrpc_tests PRIVATE TINYRPC_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
#The tests are the build that carries reflection: the core target keeps the option off,
#so a consumer that does not ask for it never compiles the handler.
target_compile_definitions(tinyrpc_tests PRIVATE TINYRPC_ENABLE_REFLECTION=1)
target_link_libraries(tinyrpc_tests PRIVATE GTest::gmock_main Threads::Threads)
if(TARGET tinyrpc_compress)
    target_link_libraries(tinyrpc_tests PRIVATE tinyrpc_compress)
endif()
if(TARGET tinyrpc_tls)
    target_link_libraries(tinyrpc_tests PRIVATE tinyrpc::tls)
endif()

include(GoogleTest)
gtest_discover_tests(tinyrpc_tests DISCOVERY_TIMEOUT 30)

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
endif()
