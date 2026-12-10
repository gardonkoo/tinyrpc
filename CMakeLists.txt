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
option(TINYRPC_ENABLE_IWYU "Fail the build on an unused include (include-what-you-use)" OFF)
option(TINYRPC_IWYU_FETCH "Download include-what-you-use when it is not installed" ON)
set(TINYRPC_IWYU_RESOURCE_DIR "" CACHE PATH
    "clang resource directory for include-what-you-use (auto-detected when empty)")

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
# Optional include hygiene pass: include-what-you-use runs inside the compile
# step and fails it when a translation unit includes a header it never uses.
# Off by default: it roughly doubles compile time.
# ---------------------------------------------------------------------------
if(TINYRPC_ENABLE_IWYU)
    # The tool is a build dependency like any other. When it is not installed,
    # scripts/fetch_iwyu.sh downloads the pinned Ubuntu packages, verifies their
    # checksums and unpacks them under the build tree, so no root is needed and
    # nothing leaks into the host. A download or checksum failure is a configure
    # error: the gate never degrades into a silent no-op.
    find_program(TINYRPC_IWYU_EXE NAMES include-what-you-use)
    if(NOT TINYRPC_IWYU_EXE)
        if(NOT TINYRPC_IWYU_FETCH)
            message(FATAL_ERROR
                "TINYRPC_ENABLE_IWYU=ON but include-what-you-use was not found in "
                "PATH and TINYRPC_IWYU_FETCH=OFF")
        endif()
        set(_iwyu_root "${CMAKE_BINARY_DIR}/_deps/iwyu")
        message(STATUS "include-what-you-use not in PATH, fetching into ${_iwyu_root}")
        execute_process(
            COMMAND bash "${PROJECT_SOURCE_DIR}/scripts/fetch_iwyu.sh" --dest "${_iwyu_root}"
            RESULT_VARIABLE _iwyu_fetch_status
            OUTPUT_VARIABLE _iwyu_fetch_stdout
            ERROR_VARIABLE _iwyu_fetch_stderr)
        if(NOT _iwyu_fetch_status EQUAL 0)
            message(FATAL_ERROR
                "cannot fetch include-what-you-use, scripts/fetch_iwyu.sh exited "
                "${_iwyu_fetch_status}:\n${_iwyu_fetch_stderr}")
        endif()
        set(TINYRPC_IWYU_EXE "${_iwyu_root}/usr/bin/include-what-you-use")
        set(TINYRPC_IWYU_MAPPING_DIR "${_iwyu_root}/usr/share/include-what-you-use")
        if(NOT EXISTS "${TINYRPC_IWYU_EXE}")
            message(FATAL_ERROR
                "scripts/fetch_iwyu.sh succeeded but ${TINYRPC_IWYU_EXE} is missing")
        endif()
    endif()

    # IWYU parses with clang, so it needs clang's own headers (stddef.h & co).
    if(NOT TINYRPC_IWYU_RESOURCE_DIR)
        file(GLOB _clang_resource_dirs "/usr/lib/llvm-*/lib/clang/*")
        foreach(_clang_dir IN LISTS _clang_resource_dirs)
            if(EXISTS "${_clang_dir}/include/stddef.h")
                set(TINYRPC_IWYU_RESOURCE_DIR "${_clang_dir}")
            endif()
        endforeach()
    endif()
    if(NOT TINYRPC_IWYU_RESOURCE_DIR
       OR NOT EXISTS "${TINYRPC_IWYU_RESOURCE_DIR}/include/stddef.h")
        message(FATAL_ERROR
            "include-what-you-use needs a clang resource directory holding stddef.h; "
            "install clang or set TINYRPC_IWYU_RESOURCE_DIR")
    endif()

    # The wrapper adds the mapping files, the resource directory and the
    # fail-on-unused-include policy. Applied per target in
    # tinyrpc_apply_build_options(), never globally, so the fetched dependencies
    # (googletest, google-benchmark) are not analysed.
    set(TINYRPC_IWYU_ENV
        "IWYU_BIN=${TINYRPC_IWYU_EXE}"
        "IWYU_RESOURCE_DIR=${TINYRPC_IWYU_RESOURCE_DIR}")
    if(TINYRPC_IWYU_MAPPING_DIR AND EXISTS "${TINYRPC_IWYU_MAPPING_DIR}")
        list(APPEND TINYRPC_IWYU_ENV "IWYU_MAPPING_DIR=${TINYRPC_IWYU_MAPPING_DIR}")
    endif()
    set(TINYRPC_IWYU_CMD
        "${CMAKE_COMMAND}" -E env ${TINYRPC_IWYU_ENV}
        "${PROJECT_SOURCE_DIR}/scripts/iwyu_check.sh")
    message(STATUS "include-what-you-use: ${TINYRPC_IWYU_EXE}")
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

    if(TINYRPC_ENABLE_IWYU)
        # A compiler launcher, not CXX_INCLUDE_WHAT_YOU_USE: CMake's own hook
        # only reports, while this one fails the compile. Link steps pass through.
        set_target_properties(${target} PROPERTIES
            CXX_COMPILER_LAUNCHER "${TINYRPC_IWYU_CMD}")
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

message(STATUS "tinyrpc ${PROJECT_VERSION} | build type: ${CMAKE_BUILD_TYPE} | ASAN: ${TINYRPC_ENABLE_ASAN} | TSAN: ${TINYRPC_ENABLE_TSAN} | iwyu: ${TINYRPC_ENABLE_IWYU}")
