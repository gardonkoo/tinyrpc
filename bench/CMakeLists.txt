# Performance benchmarks (google-benchmark). Benchmarks never block a commit;
# they are used to collect a baseline for codec and RPC hot paths.
tinyrpc_fetch_google_benchmark()

add_executable(tinyrpc_bench codec_benchmark.cpp)

tinyrpc_apply_build_options(tinyrpc_bench)
target_link_libraries(tinyrpc_bench PRIVATE benchmark::benchmark)
