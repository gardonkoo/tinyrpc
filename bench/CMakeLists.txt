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
