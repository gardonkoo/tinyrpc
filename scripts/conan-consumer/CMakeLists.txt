# Consumer project for scripts/check_conan.sh, scripts/check_vcpkg.sh and
# scripts/check_package.sh.
#
# It exists to prove a package, not to be useful on its own: it finds the package the
# way a consumer would, asserts the targets for the expected feature combination exist
# (and disabled component targets do not), and builds the source next to it.
#
# `0.9` is deliberate. The release policy promises SameMajorVersion compatibility, so a
# consumer asks for the minor line it was written against and expects a later patch to
# satisfy it. Asking for an exact version here would test something the policy does not
# claim.
cmake_minimum_required(VERSION 3.20)
project(tinyrpc_conan_consumer LANGUAGES CXX)

if(NOT DEFINED TINYRPC_EXPECTED_VERSION)
    message(FATAL_ERROR "TINYRPC_EXPECTED_VERSION must be set; check_conan.sh fills it from "
                        "include/tinyrpc/version.hpp")
endif()

foreach(_option TINYRPC_EXPECT_HEADER_ONLY TINYRPC_EXPECT_COMPRESSION TINYRPC_EXPECT_TLS)
    if(NOT DEFINED ${_option})
        set(${_option} OFF)
    endif()
endforeach()

set(_expect_header_only 0)
if(TINYRPC_EXPECT_HEADER_ONLY)
    set(_expect_header_only 1)
endif()
set(_expect_compression 0)
if(TINYRPC_EXPECT_COMPRESSION)
    set(_expect_compression 1)
endif()
set(_expect_tls 0)
if(TINYRPC_EXPECT_TLS)
    set(_expect_tls 1)
endif()

# The package is found through the CMakeDeps files Conan generated, the vcpkg toolchain
# or the installed package's own config files; this line asserts the right package shape
# is visible in every case.
find_package(tinyrpc 0.9 CONFIG REQUIRED)

if(_expect_compression)
    if(NOT TARGET tinyrpc::compress)
        message(FATAL_ERROR "the package should export tinyrpc::compress")
    endif()
else()
    if(TARGET tinyrpc::compress)
        message(FATAL_ERROR "the package unexpectedly exports tinyrpc::compress")
    endif()
endif()
if(_expect_tls)
    if(NOT TARGET tinyrpc::tls)
        message(FATAL_ERROR "the package should export tinyrpc::tls")
    endif()
else()
    if(TARGET tinyrpc::tls)
        message(FATAL_ERROR "the package unexpectedly exports tinyrpc::tls")
    endif()
endif()

add_executable(consumer main.cpp)
target_compile_features(consumer PRIVATE cxx_std_17)
target_compile_definitions(consumer PRIVATE
    TINYRPC_EXPECTED_VERSION="${TINYRPC_EXPECTED_VERSION}"
    TINYRPC_EXPECT_HEADER_ONLY=${_expect_header_only}
    TINYRPC_EXPECT_COMPRESSION=${_expect_compression}
    TINYRPC_EXPECT_TLS=${_expect_tls}
)
target_link_libraries(consumer PRIVATE tinyrpc::tinyrpc)
if(_expect_compression)
    target_link_libraries(consumer PRIVATE tinyrpc::compress)
endif()
if(_expect_tls)
    target_link_libraries(consumer PRIVATE tinyrpc::tls)
endif()