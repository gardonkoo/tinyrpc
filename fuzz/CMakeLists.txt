# libFuzzer targets.
#
# libFuzzer ships with the clang runtime (compiler-rt) and is not a fetched
# package: clang links it through -fsanitize=fuzzer. Availability of the
# fuzzing and address sanitizer runtimes is probed at configure time. When they
# are missing, the same entry points are built with a standalone driver
# (TINYRPC_FUZZ_STANDALONE) so CI can still replay corpus files.

include(CheckCXXSourceCompiles)

function(tinyrpc_probe_compile flag code out_var)
    set(CMAKE_REQUIRED_FLAGS "${flag}")
    check_cxx_source_compiles("${code}" ${out_var})
    unset(CMAKE_REQUIRED_FLAGS)
endfunction()

# The libFuzzer runtime provides main(), so the probe must not define its own.
tinyrpc_probe_compile("-fsanitize=fuzzer"
    "extern \"C\" int LLVMFuzzerTestOneInput(const unsigned char* data, unsigned long size);
     int LLVMFuzzerTestOneInput(const unsigned char*, unsigned long) { return 0; }"
    TINYRPC_HAVE_LIBFUZZER)

tinyrpc_probe_compile("-fsanitize=address" "int main() { return 0; }"
    TINYRPC_HAVE_ADDRESS_SANITIZER)

option(TINYRPC_FUZZ_STANDALONE
       "Build a standalone driver for fuzz entry points when libFuzzer is unavailable" ON)

function(tinyrpc_add_fuzz_target target source)
    add_executable(${target} ${source})
    target_link_libraries(${target} PRIVATE tinyrpc::tinyrpc)
    target_compile_options(${target} PRIVATE -g -O1 -Wall -Wextra -Wpedantic)
    if(TINYRPC_ENABLE_WERROR)
        target_compile_options(${target} PRIVATE -Werror)
    endif()

    if(TINYRPC_HAVE_LIBFUZZER)
        if(TINYRPC_HAVE_ADDRESS_SANITIZER)
            target_compile_options(${target} PRIVATE -fsanitize=fuzzer,address
                                                      -fno-omit-frame-pointer)
            target_link_options(${target} PRIVATE -fsanitize=fuzzer,address)
        else()
            target_compile_options(${target} PRIVATE -fsanitize=fuzzer)
            target_link_options(${target} PRIVATE -fsanitize=fuzzer)
        endif()
    else()
        target_sources(${target} PRIVATE standalone_driver.cpp)
        if(TINYRPC_HAVE_ADDRESS_SANITIZER)
            target_compile_options(${target} PRIVATE -fsanitize=address
                                                      -fno-omit-frame-pointer)
            target_link_options(${target} PRIVATE -fsanitize=address)
        endif()
    endif()
endfunction()

if(TINYRPC_HAVE_LIBFUZZER)
    message(STATUS "libFuzzer runtime detected, building real fuzz targets")
    tinyrpc_add_fuzz_target(fuzz_varint fuzz_varint.cpp)
    tinyrpc_add_fuzz_target(fuzz_frame fuzz_frame.cpp)
    tinyrpc_add_fuzz_target(fuzz_message fuzz_message.cpp)
    tinyrpc_add_fuzz_target(fuzz_idl_parser fuzz_idl_parser.cpp)
    tinyrpc_add_fuzz_target(fuzz_http fuzz_http.cpp)
elseif(TINYRPC_FUZZ_STANDALONE)
    message(WARNING
        "libFuzzer runtime not found (install libfuzzer-18-dev); "
        "building standalone fuzz drivers instead")
    tinyrpc_add_fuzz_target(fuzz_varint fuzz_varint.cpp)
    tinyrpc_add_fuzz_target(fuzz_frame fuzz_frame.cpp)
    tinyrpc_add_fuzz_target(fuzz_message fuzz_message.cpp)
    tinyrpc_add_fuzz_target(fuzz_idl_parser fuzz_idl_parser.cpp)
    tinyrpc_add_fuzz_target(fuzz_http fuzz_http.cpp)
else()
    message(WARNING "libFuzzer runtime not found, fuzz targets are skipped")
endif()
