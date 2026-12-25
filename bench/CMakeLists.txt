# Performance benchmarks (google-benchmark). Benchmarks never block a commit;
# they are used to collect a baseline for codec and RPC hot paths.
tinyrpc_fetch_google_benchmark()
find_package(Threads REQUIRED)

add_executable(tinyrpc_bench codec_benchmark.cpp)

tinyrpc_apply_build_options(tinyrpc_bench)
target_link_libraries(tinyrpc_bench PRIVATE benchmark::benchmark)

# End to end unary RPC benchmarks: loopback server plus synchronous clients, so
# QPS, payload scaling and concurrency scaling are measured over real sockets.
# The RPC benchmark counts what one reply allocates, which means taking over the process
# allocator for that executable (allocation_counter.cpp). The codec benchmark has no reply path
# to measure and keeps the library one.
add_executable(tinyrpc_rpc_bench rpc_benchmark.cpp allocation_counter.cpp)

tinyrpc_apply_build_options(tinyrpc_rpc_bench)
target_link_libraries(tinyrpc_rpc_bench PRIVATE benchmark::benchmark Threads::Threads)

# What a generated stub allocates to answer, measured for the same service with and without
# `[borrowed = true]` on the field it answers with. The stub is generated, so this case exists
# only when idlc is part of the build; without it the rest of the benchmarks still build.
if(TARGET idlc)
    set(TINYRPC_BENCH_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
    set(TINYRPC_BENCH_ECHO_IDL "${PROJECT_SOURCE_DIR}/tests/data/echo.idl")
    set(TINYRPC_BENCH_ECHO_HEADER "${TINYRPC_BENCH_GENERATED_DIR}/echo.idl.hpp")
    set(TINYRPC_BENCH_ECHO_SERVER_HEADER "${TINYRPC_BENCH_GENERATED_DIR}/echo.idl.server.hpp")
    set(TINYRPC_BENCH_BORROWED_IDL "${PROJECT_SOURCE_DIR}/tests/data/borrowed.idl")
    set(TINYRPC_BENCH_BORROWED_HEADER "${TINYRPC_BENCH_GENERATED_DIR}/borrowed.idl.hpp")
    set(TINYRPC_BENCH_BORROWED_SERVER_HEADER
        "${TINYRPC_BENCH_GENERATED_DIR}/borrowed.idl.server.hpp")

    add_custom_command(
        OUTPUT "${TINYRPC_BENCH_ECHO_HEADER}" "${TINYRPC_BENCH_ECHO_SERVER_HEADER}"
               "${TINYRPC_BENCH_BORROWED_HEADER}" "${TINYRPC_BENCH_BORROWED_SERVER_HEADER}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${TINYRPC_BENCH_GENERATED_DIR}"
        COMMAND $<TARGET_FILE:idlc>
                --input "${TINYRPC_BENCH_ECHO_IDL}"
                --output "${TINYRPC_BENCH_ECHO_HEADER}"
                --server-output "${TINYRPC_BENCH_ECHO_SERVER_HEADER}"
                --namespace demo::echo
                --guard TINYRPC_GENERATED_ECHO_IDL_HPP_
        COMMAND $<TARGET_FILE:idlc>
                --input "${TINYRPC_BENCH_BORROWED_IDL}"
                --output "${TINYRPC_BENCH_BORROWED_HEADER}"
                --server-output "${TINYRPC_BENCH_BORROWED_SERVER_HEADER}"
                --namespace demo::borrowed
                --guard TINYRPC_GENERATED_BORROWED_IDL_HPP_
        DEPENDS idlc "${TINYRPC_BENCH_ECHO_IDL}" "${TINYRPC_BENCH_BORROWED_IDL}"
        COMMENT "Generating typed and server headers for the IDL reply benchmarks"
        VERBATIM)

    target_sources(tinyrpc_rpc_bench PRIVATE
        idl_reply_benchmark.cpp
        "${TINYRPC_BENCH_ECHO_HEADER}"
        "${TINYRPC_BENCH_ECHO_SERVER_HEADER}"
        "${TINYRPC_BENCH_BORROWED_HEADER}"
        "${TINYRPC_BENCH_BORROWED_SERVER_HEADER}")
    target_include_directories(tinyrpc_rpc_bench PRIVATE "${TINYRPC_BENCH_GENERATED_DIR}")
    target_compile_definitions(tinyrpc_rpc_bench PRIVATE
        TINYRPC_BENCH_ECHO_IDL_PATH="${TINYRPC_BENCH_ECHO_IDL}"
        TINYRPC_BENCH_BORROWED_IDL_PATH="${TINYRPC_BENCH_BORROWED_IDL}")
endif()
