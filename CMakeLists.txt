cmake_minimum_required(VERSION 3.20)

project(tinyrpc
    VERSION 0.1.0
    DESCRIPTION "Lightweight header-only C++17 RPC framework"
    LANGUAGES CXX)

# ---------------------------------------------------------------------------
# Build options (see proj.rules section 12)
# ---------------------------------------------------------------------------
option(TINYRPC_BUILD_TESTS "Build unit tests" OFF)
option(TINYRPC_BUILD_BENCHMARK "Build performance benchmarks" OFF)
option(TINYRPC_BUILD_FUZZ "Build libFuzzer targets (clang only)" OFF)
option(TINYRPC_BUILD_IDLC "Build the IDL compiler" ON)
option(TINYRPC_BUILD_EXAMPLES "Build example programs" ON)
option(TINYRPC_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(TINYRPC_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(TINYRPC_ENABLE_DEBUG "Enable debug symbols (-g)" OFF)
option(TINYRPC_ENABLE_WERROR "Treat warnings as errors" ON)
option(TINYRPC_LOG_DISABLE "Disable the async logger globally" OFF)

if(TINYRPC_ENABLE_ASAN AND TINYRPC_ENABLE_TSAN)
    message(FATAL_ERROR "TINYRPC_ENABLE_ASAN and TINYRPC_ENABLE_TSAN are mutually exclusive")
endif()

include(${PROJECT_SOURCE_DIR}/cmake/Dependencies.cmake)

find_package(Threads REQUIRED)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# ---------------------------------------------------------------------------
# Core library: header only
# ---------------------------------------------------------------------------
add_library(tinyrpc INTERFACE)
add_library(tinyrpc::tinyrpc ALIAS tinyrpc)

target_include_directories(tinyrpc
    INTERFACE
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

target_compile_features(tinyrpc INTERFACE cxx_std_17)

# The async logger owns a background thread, so consumers need the thread
# library on every platform where it is a separate link target.
target_link_libraries(tinyrpc INTERFACE Threads::Threads)

if(TINYRPC_LOG_DISABLE)
    target_compile_definitions(tinyrpc INTERFACE TINYRPC_LOG_DISABLE=1)
endif()

# ---------------------------------------------------------------------------
# Build options applied to non-header targets only (examples, tools, tests)
# ---------------------------------------------------------------------------
function(tinyrpc_apply_build_options target)
    if(TINYRPC_ENABLE_WERROR)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
        endif()
    endif()

    if(TINYRPC_ENABLE_DEBUG)
        target_compile_options(${target} PRIVATE -g)
    endif()

    if(TINYRPC_ENABLE_ASAN)
        target_compile_options(${target} PRIVATE -fsanitize=address -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=address)
    elseif(TINYRPC_ENABLE_TSAN)
        target_compile_options(${target} PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=thread)
    endif()

    target_link_libraries(${target} PRIVATE tinyrpc::tinyrpc)
endfunction()

# ---------------------------------------------------------------------------
# Subprojects
# ---------------------------------------------------------------------------
if(TINYRPC_BUILD_IDLC AND EXISTS "${PROJECT_SOURCE_DIR}/tools/idlc/CMakeLists.txt")
    add_subdirectory(tools/idlc)
endif()

if(TINYRPC_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(TINYRPC_BUILD_BENCHMARK)
    add_subdirectory(bench)
endif()

if(TINYRPC_BUILD_FUZZ)
    add_subdirectory(fuzz)
endif()

if(TINYRPC_BUILD_EXAMPLES AND EXISTS "${PROJECT_SOURCE_DIR}/examples/CMakeLists.txt")
    add_subdirectory(examples)
endif()

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
include(GNUInstallDirs)

install(DIRECTORY include/ DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(TARGETS tinyrpc EXPORT tinyrpcTargets)
install(EXPORT tinyrpcTargets
    NAMESPACE tinyrpc::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/tinyrpc)

message(STATUS "tinyrpc ${PROJECT_VERSION} | build type: ${CMAKE_BUILD_TYPE} | ASAN: ${TINYRPC_ENABLE_ASAN} | TSAN: ${TINYRPC_ENABLE_TSAN}")
