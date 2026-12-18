# Consumer project for scripts/check_conan.sh.
#
# It exists to prove the recipe, not to be useful on its own: it finds the package the
# way a consumer would, links the exported target, and builds the source next to it.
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

# The package is found through the CMakeDeps files Conan generated, so this line also
# asserts that the recipe declared the right file name and target name.
find_package(tinyrpc 0.9 CONFIG REQUIRED)

add_executable(consumer main.cpp)
target_link_libraries(consumer PRIVATE tinyrpc::tinyrpc)
target_compile_features(consumer PRIVATE cxx_std_17)
target_compile_definitions(consumer PRIVATE TINYRPC_EXPECTED_VERSION="${TINYRPC_EXPECTED_VERSION}")
if(TINYRPC_EXPECT_HEADER_ONLY)
    target_compile_definitions(consumer PRIVATE TINYRPC_EXPECT_HEADER_ONLY)
endif()
