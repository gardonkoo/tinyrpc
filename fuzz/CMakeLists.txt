# Fuzz targets, driven by Honggfuzz.
#
# Each entry point is a plain C function, tinyrpc_fuzz_one_input, and a small
# file-driven main runs it, so one binary serves three jobs: replay a crash,
# replay a corpus, and be fuzzed by honggfuzz through its file placeholder.
#
# Nothing here links a fuzzing runtime. libFuzzer ships inside the Clang runtime, and
# depending on it made this the one gate that could only run under one compiler;
# honggfuzz drives an ordinary executable and takes its coverage feedback from the
# compiler wrapper the build was configured with (hfuzz-g++ / hfuzz-clang++, which
# scripts/build.sh fuzz accepts through FUZZ_CXX). Configured with a plain compiler
# the same binary still replays files, it just gets no guidance.

function(tinyrpc_add_fuzz_target target source)
    add_executable(${target} ${source} fuzz_driver.cpp)
    tinyrpc_apply_build_options(${target})
    # -O1 keeps the instrumented code small enough for the engine to explore rather
    # than to walk, and the frame pointer is what turns a crash inside a header into
    # a stack instead of an address.
    target_compile_options(${target} PRIVATE -g -O1 -fno-omit-frame-pointer)
endfunction()

foreach(tinyrpc_fuzz_target IN ITEMS varint frame message idl_parser http)
    tinyrpc_add_fuzz_target(fuzz_${tinyrpc_fuzz_target} fuzz_${tinyrpc_fuzz_target}.cpp)
endforeach()
