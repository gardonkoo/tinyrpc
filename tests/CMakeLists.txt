# Test targets: the core library is header only, so unit tests are the first
# consumers that link gtest. Dependencies stay isolated behind
# TINYRPC_BUILD_TESTS.
find_package(Threads REQUIRED)

tinyrpc_fetch_googletest()

add_executable(tinyrpc_tests
    expected_test.cpp
    fd_guard_test.cpp
    buffer_view_test.cpp
    varint_test.cpp
    frame_test.cpp
    idl_codec_test.cpp
    idl_parser_test.cpp)

tinyrpc_apply_build_options(tinyrpc_tests)
target_link_libraries(tinyrpc_tests PRIVATE GTest::gtest_main Threads::Threads)

include(GoogleTest)
gtest_discover_tests(tinyrpc_tests DISCOVERY_TIMEOUT 30)
