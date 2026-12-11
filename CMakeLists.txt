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
set(TINYRPC_IWYU_RESOURCE_DIR "" CACHE PATH
    "clang resource directory for include-what-you-use (auto-detected when empty)")
set(TINYRPC_IWYU_MAPPING_DIR "" CACHE PATH
    "include-what-you-use mapping directory (auto-detected when empty)")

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
    # The tool comes from the platform, the way clang-format does: apt, dnf, pacman
    # or brew install it, and CMake never downloads it. That keeps the version the
    # gate judges with a property of the machine instead of a pinned artifact of one
    # distribution, which is what lets the same checkout be checked anywhere — and
    # the release is what upstream builds against, rather than a repackaged name.
    # `-DTINYRPC_IWYU_EXE=/path` points at a private prefix, and a missing tool is a
    # configure error: the gate never degrades into a silent no-op.
    find_program(TINYRPC_IWYU_EXE NAMES include-what-you-use)
    if(NOT TINYRPC_IWYU_EXE)
        message(FATAL_ERROR
            "TINYRPC_ENABLE_IWYU=ON but include-what-you-use is not on PATH. Install it "
            "with the platform package manager:\n"
            "  Debian/Ubuntu: sudo apt install iwyu clang\n"
            "  Fedora:        sudo dnf install include-what-you-use clang\n"
            "  Arch:          sudo pacman -S include-what-you-use clang\n"
            "  macOS:         brew install include-what-you-use\n"
            "or configure with -DTINYRPC_IWYU_EXE=/path/to/include-what-you-use. The "
            "tool is built against clang 17 upstream (0.21), which is what CI uses.")
    endif()

    # IWYU parses with clang, so it needs clang's own headers (stddef.h & co). Ask
    # clang for its resource directory rather than guessing a distribution layout;
    # the glob stays as the fallback for a box where only LLVM packages are present.
    if(NOT TINYRPC_IWYU_RESOURCE_DIR)
        find_program(TINYRPC_CLANG_EXE NAMES clang clang-18 clang-17)
        if(TINYRPC_CLANG_EXE)
            execute_process(
                COMMAND "${TINYRPC_CLANG_EXE}" -print-resource-dir
                RESULT_VARIABLE _clang_resource_status
                OUTPUT_VARIABLE _clang_resource_stdout
                OUTPUT_STRIP_TRAILING_WHITESPACE)
            if(_clang_resource_status EQUAL 0)
                set(TINYRPC_IWYU_RESOURCE_DIR "${_clang_resource_stdout}")
            endif()
        endif()
    endif()
    if(NOT TINYRPC_IWYU_RESOURCE_DIR)
        file(GLOB _clang_resource_dirs "/usr/lib/llvm-*/lib/clang/*"
             "/usr/lib/clang/*" "/usr/local/opt/llvm/lib/clang/*")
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

    # The gcc mapping set is what makes a clang based tool judge a libstdc++ build
    # correctly, and pinning it is also what keeps the verdict identical across IWYU
    # releases. Without it the launcher refuses to run, so configure checks it here
    # rather than letting the first compile fail after a long build.
    if(NOT TINYRPC_IWYU_MAPPING_DIR)
        set(TINYRPC_IWYU_MAPPING_DIR "/usr/share/include-what-you-use")
    endif()
    foreach(_iwyu_mapping gcc.stl.headers.imp gcc.symbols.imp)
        if(NOT EXISTS "${TINYRPC_IWYU_MAPPING_DIR}/${_iwyu_mapping}")
            message(FATAL_ERROR
                "include-what-you-use mapping file ${TINYRPC_IWYU_MAPPING_DIR}/"
                "${_iwyu_mapping} is missing. This gate needs the mapping set shipped "
                "by include-what-you-use 0.21 (clang 17); install that release or point "
                "-DTINYRPC_IWYU_MAPPING_DIR at its share/include-what-you-use directory.")
        endif()
    endforeach()

    # The wrapper adds the mapping files, the resource directory and the
    # fail-on-unused-include policy. Applied per target in
    # tinyrpc_apply_build_options(), never globally, so the fetched dependencies
    # (googletest, google-benchmark) are not analysed.
    set(TINYRPC_IWYU_ENV
        "IWYU_BIN=${TINYRPC_IWYU_EXE}"
        "IWYU_RESOURCE_DIR=${TINYRPC_IWYU_RESOURCE_DIR}"
        "IWYU_MAPPING_DIR=${TINYRPC_IWYU_MAPPING_DIR}")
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
