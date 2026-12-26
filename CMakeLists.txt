cmake_minimum_required(VERSION 3.20)

#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
#Toolchain selection
#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
#The library is header - only, so what it has to compile under is the consumer's
#choice, not ours : GCC and Clang both have to accept every header.One configure
#builds with one compiler — mixing them inside a tree is how a translation unit
#ends up with one toolchain 's standard headers and the other' s intrinsics.
#
#TINYRPC_CXX_COMPILER gcc | clang | a compiler path; empty keeps the default
#TINYRPC_TOOLCHAIN the short name derived from the compiler actually used,
#which is what names the build tree and the CI job
set(TINYRPC_CXX_COMPILER "" CACHE STRING
    "C++ compiler for this configure (gcc | clang | path; empty keeps the default)")

if(TINYRPC_CXX_COMPILER)
    if(TINYRPC_CXX_COMPILER STREQUAL "gcc")
        set(_tinyrpc_cxx_compiler g++)
    elseif(TINYRPC_CXX_COMPILER STREQUAL "clang")
        set(_tinyrpc_cxx_compiler clang++)
    else()
        set(_tinyrpc_cxx_compiler "${TINYRPC_CXX_COMPILER}")
    endif()
    set(CMAKE_CXX_COMPILER "${_tinyrpc_cxx_compiler}" CACHE FILEPATH "C++ compiler" FORCE)
endif()

# C is enabled for the optional compression component only: zlib and lz4 are C, and the
# archive built from their sources cannot be declared before the language is on. The core
# stays header-only C++, so a build that leaves compression off never compiles a C file.
#The version is written down once, in the header a consumer can read at compile
#time, and this file reads it back out. A package that reports one version in
#tinyrpcConfigVersion.cmake and another in version.hpp is a packaging bug nobody
#notices until an install is consumed, so the two are kept in step by construction
#instead of by a note in a document.scripts/check_version.sh holds the changelog and
#the release tag to the same numbers.
set(_tinyrpc_version_header "${CMAKE_CURRENT_SOURCE_DIR}/include/tinyrpc/version.hpp")
if(NOT EXISTS "${_tinyrpc_version_header}")
    message(FATAL_ERROR "missing ${_tinyrpc_version_header}")
endif()
file(STRINGS "${_tinyrpc_version_header}" _tinyrpc_version_lines
    REGEX "^#define TINYRPC_VERSION_(MAJOR|MINOR|PATCH) ")
foreach(_part MAJOR MINOR PATCH)
    set(_tinyrpc_version_${_part} "")
endforeach()
foreach(_line IN LISTS _tinyrpc_version_lines)
    if(_line MATCHES "^#define TINYRPC_VERSION_(MAJOR|MINOR|PATCH) ([0-9]+)$")
        set(_tinyrpc_version_${CMAKE_MATCH_1} "${CMAKE_MATCH_2}")
    endif()
endforeach()
foreach(_part MAJOR MINOR PATCH)
    #A "0" is false in CMake, so the empty check has to be explicit or a 0 major
    #version would look like a missing one.
    if("${_tinyrpc_version_${_part}}" STREQUAL "")
        message(FATAL_ERROR
            "${_tinyrpc_version_header} must define TINYRPC_VERSION_${_part} as a plain number on its own line")
    endif()
endforeach()
set(_tinyrpc_version
    "${_tinyrpc_version_MAJOR}.${_tinyrpc_version_MINOR}.${_tinyrpc_version_PATCH}")

project(tinyrpc
    VERSION "${_tinyrpc_version}"
    DESCRIPTION "Lightweight C++17 RPC framework with a compiled core and a header-only switch"
    LANGUAGES C CXX)

if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    set(_tinyrpc_toolchain gcc)
elseif(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(_tinyrpc_toolchain clang)
else()
    set(_tinyrpc_toolchain "${CMAKE_CXX_COMPILER_ID}")
endif()
set(TINYRPC_TOOLCHAIN "${_tinyrpc_toolchain}" CACHE STRING
    "Toolchain name used by the build scripts (gcc | clang)")

#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
#Build options(see proj.rules section 12)
#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
option(TINYRPC_BUILD_TESTS "Build unit tests" OFF)
option(TINYRPC_BUILD_BENCHMARK "Build performance benchmarks" OFF)
option(TINYRPC_BUILD_FUZZ "Build the honggfuzz targets (either compiler)" OFF)
option(TINYRPC_BUILD_EXAMPLES "Build the sample programs under examples/" OFF)
option(TINYRPC_BUILD_IDLC "Build the IDL compiler" ON)
#Builds the gRPC interop fixture under tools/grpc_interop: an endpoint real clients call, driven by
#`scripts/grpc_interop.sh`. OFF by default -- a consumer of the installed package has no use for a
#test corpus, and the Go half of the harness needs a toolchain CMake should not require.
option(TINYRPC_BUILD_INTEROP "Build the gRPC interop fixture under tools/grpc_interop" OFF)
option(TINYRPC_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(TINYRPC_ENABLE_TSAN "Enable ThreadSanitizer" OFF)
option(TINYRPC_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(TINYRPC_ENABLE_COVERAGE "Instrument for gcov coverage (gcc/clang --coverage)" OFF)
option(TINYRPC_ENABLE_DEBUG "Enable debug symbols (-g)" OFF)
option(TINYRPC_ENABLE_WERROR "Treat warnings as errors" ON)
option(TINYRPC_LOG_DISABLE "Disable the async logger globally" OFF)
option(TINYRPC_ENABLE_IWYU "Fail the build on an unused include (include-what-you-use)" OFF)
option(TINYRPC_ENABLE_COMPRESSION "Build the optional payload compression component" ON)
option(TINYRPC_ENABLE_TLS "Link TLS support into the build" ON)
#Reflection is on by default because it is the one thing a new server is asked for first --
#"what can I call, and with what" -- and a service that cannot answer that is discovered only
#by reading the caller's source. It is a header only handler that registers one more service,
#so the cost of having it is the code of a handler nobody calls; a build that wants it gone
#sets -DTINYRPC_ENABLE_REFLECTION=OFF and gets the older behavior, where the service simply
#does not exist.
option(TINYRPC_ENABLE_REFLECTION "Build the built-in reflection service" ON)
#The core has two delivery modes and one source. Off (the default) compiles the
#non-template implementation into libtinyrpc.a, so a consumer parses declarations
#instead of 32k lines of header per translation unit; on keeps the original
#zero-link include tree. tinyrpc/detail/core_inline.hpp is what makes one body serve
#both, and docs/compiled_core.md records why the default moved.
option(TINYRPC_HEADER_ONLY "Inline every implementation instead of building libtinyrpc.a" OFF)
set(TINYRPC_IO_BACKEND "auto" CACHE STRING
    "I/O backend: auto | epoll | kqueue | poll | winpoll | iocp")
set_property(CACHE TINYRPC_IO_BACKEND PROPERTY STRINGS auto epoll kqueue poll winpoll iocp)
set(TINYRPC_IWYU_RESOURCE_DIR "" CACHE PATH
    "clang resource directory for include-what-you-use (auto-detected when empty)")
set(TINYRPC_IWYU_MAPPING_DIR "" CACHE PATH
    "include-what-you-use mapping directory (auto-detected when empty)")

if(TINYRPC_ENABLE_ASAN AND TINYRPC_ENABLE_TSAN)
    message(FATAL_ERROR "TINYRPC_ENABLE_ASAN and TINYRPC_ENABLE_TSAN are mutually exclusive")
endif()

# Select the runtime backend once here so the headers and the archive see the
# same definitions. Cygwin defaults to the POSIX poll backend even though it is
# hosted on Windows; selecting iocp there is an explicit opt-in.
if(TINYRPC_IO_BACKEND STREQUAL "auto")
    if(CMAKE_SYSTEM_NAME STREQUAL "CYGWIN")
        set(_tinyrpc_io_backend "poll")
    elseif(APPLE OR CMAKE_SYSTEM_NAME MATCHES "^(FreeBSD|NetBSD|OpenBSD|DragonFly)$")
        set(_tinyrpc_io_backend "kqueue")
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        set(_tinyrpc_io_backend "epoll")
    elseif(WIN32)
        set(_tinyrpc_io_backend "iocp")
    else()
        set(_tinyrpc_io_backend "poll")
    endif()
else()
    set(_tinyrpc_io_backend "${TINYRPC_IO_BACKEND}")
endif()

if(NOT _tinyrpc_io_backend MATCHES "^(epoll|kqueue|poll|winpoll|iocp)$")
    message(FATAL_ERROR
        "TINYRPC_IO_BACKEND must be auto, epoll, kqueue, poll, winpoll, or iocp (got '${TINYRPC_IO_BACKEND}')")
endif()
if(_tinyrpc_io_backend STREQUAL "epoll" AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "TINYRPC_IO_BACKEND=epoll requires Linux")
endif()
if(_tinyrpc_io_backend STREQUAL "kqueue"
   AND NOT (APPLE OR CMAKE_SYSTEM_NAME MATCHES "^(FreeBSD|NetBSD|OpenBSD|DragonFly)$"))
    message(FATAL_ERROR "TINYRPC_IO_BACKEND=kqueue requires macOS or a BSD system")
endif()
if(_tinyrpc_io_backend MATCHES "^(iocp|winpoll)$"
   AND NOT (WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "CYGWIN"))
    message(FATAL_ERROR
        "TINYRPC_IO_BACKEND=${_tinyrpc_io_backend} requires native Windows or Cygwin")
endif()

if(_tinyrpc_io_backend STREQUAL "iocp")
    set(_tinyrpc_io_compile_definitions TINYRPC_IO_IOCP=1)
else()
    set(_tinyrpc_io_compile_definitions)
    if(_tinyrpc_io_backend STREQUAL "epoll")
        list(APPEND _tinyrpc_io_compile_definitions TINYRPC_REACTOR_EPOLL=1)
    elseif(_tinyrpc_io_backend STREQUAL "kqueue")
        list(APPEND _tinyrpc_io_compile_definitions TINYRPC_REACTOR_KQUEUE=1)
    elseif(_tinyrpc_io_backend STREQUAL "winpoll")
        list(APPEND _tinyrpc_io_compile_definitions TINYRPC_REACTOR_WINPOLL=1)
    else()
        list(APPEND _tinyrpc_io_compile_definitions TINYRPC_REACTOR_POLL=1)
    endif()
endif()

# The socket ABI follows the backend, not the platform: iocp and winpoll speak
# Winsock, every other backend speaks POSIX file descriptors. It is emitted
# explicitly so a consumer can switch on the ABI without re-deriving it from the
# event model, which is exactly the coupling this split removes. The same choice
# is kept in a variable because link dependencies follow the ABI as well: the
# Winsock import library is needed by every backend that speaks SOCKET, not only
# by iocp.
if(_tinyrpc_io_backend MATCHES "^(iocp|winpoll)$")
    list(APPEND _tinyrpc_io_compile_definitions TINYRPC_IO_WINSOCK=1)
    set(_tinyrpc_io_winsock_abi TRUE)
else()
    list(APPEND _tinyrpc_io_compile_definitions TINYRPC_IO_POSIX=1)
    set(_tinyrpc_io_winsock_abi FALSE)
endif()
message(STATUS "tinyrpc I/O backend: ${_tinyrpc_io_backend}")

# Platform/feature support is declared once in cmake/support_matrix.json and read by
# CMake, conanfile.py and scripts/check_packaging_metadata.sh.  Refuse an unsupported
# combination before any dependency is fetched so a Windows configure without the
# optional components disabled fails immediately instead of halfway through a build.
if(CMAKE_SYSTEM_NAME STREQUAL "CYGWIN")
    set(_tinyrpc_platform "CYGWIN")
elseif(WIN32)
    set(_tinyrpc_platform "Windows")
else()
    set(_tinyrpc_platform "${CMAKE_SYSTEM_NAME}")
endif()

set(_tinyrpc_support_matrix "${PROJECT_SOURCE_DIR}/cmake/support_matrix.json")
if(NOT EXISTS "${_tinyrpc_support_matrix}")
    message(FATAL_ERROR "missing ${_tinyrpc_support_matrix}")
endif()
file(READ "${_tinyrpc_support_matrix}" _tinyrpc_support_json)
string(JSON _tinyrpc_core_supported ERROR_VARIABLE _tinyrpc_json_error
    GET "${_tinyrpc_support_json}" "platforms" "${_tinyrpc_platform}" "core")
if(_tinyrpc_json_error)
    message(FATAL_ERROR
        "tinyrpc does not support platform '${_tinyrpc_platform}'; see cmake/support_matrix.json")
endif()
if(NOT _tinyrpc_core_supported)
    message(FATAL_ERROR "tinyrpc core is not supported on platform '${_tinyrpc_platform}'")
endif()

foreach(_feature TINYRPC_ENABLE_COMPRESSION TINYRPC_ENABLE_TLS)
    if(${_feature})
        if("${_feature}" STREQUAL "TINYRPC_ENABLE_COMPRESSION")
            set(_matrix_feature "compression")
        else()
            set(_matrix_feature "tls")
        endif()
        string(JSON _feature_supported GET "${_tinyrpc_support_json}"
            "platforms" "${_tinyrpc_platform}" "${_matrix_feature}")
        if(NOT _feature_supported)
            message(FATAL_ERROR
                "${_feature}=ON is not supported on platform '${_tinyrpc_platform}' "
                "(cmake/support_matrix.json). Disable ${_feature} for this platform.")
        endif()
    endif()
endforeach()

include(${PROJECT_SOURCE_DIR}/cmake/Dependencies.cmake)

find_package(Threads REQUIRED)

if(WIN32)
    add_compile_definitions(_WIN32_WINNT=0x0601 NOMINMAX WIN32_LEAN_AND_MEAN)
elseif(CMAKE_SYSTEM_NAME STREQUAL "CYGWIN")
    # Cygwin hides POSIX.1-2008 helpers (mkstemp, fdopen, fileno) under -std=c++17
    # unless a feature level is requested; googletest and the platform layer need them.
    # The Windows definitions are needed by the opt-in IOCP backend, which includes
    # Winsock/w32api headers through Cygwin's toolchain.
    add_compile_definitions(_POSIX_C_SOURCE=200809L _WIN32_WINNT=0x0601 NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

#The install directories have to be known before the targets are declared:
# `$<INSTALL_INTERFACE : ${CMAKE_INSTALL_INCLUDEDIR }>` is evaluated when the target
#is defined, and with GNUInstallDirs included further down it expanded to an
#empty path, so an installed copy propagated no include directory at all.
include(GNUInstallDirs)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
#Optional include hygiene pass : include - what - you - use runs inside the compile
#step and fails it when a translation unit includes a header it never uses.
#Off by default : it roughly doubles compile time.
#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
if(TINYRPC_ENABLE_IWYU)
#The tool comes from the platform, the way clang - format does : apt, dnf, pacman
# or brew install it, and CMake never downloads it.That keeps the version the
#gate judges with a property of the machine instead of a pinned artifact of one
#distribution, which is what lets the same checkout be checked anywhere — and
#the release is what upstream builds against, rather than a repackaged name.
# `- DTINYRPC_IWYU_EXE = / path` points at a private prefix, and a missing tool is a
#configure error : the gate never degrades into a silent no - op.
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

#IWYU parses with clang, so it needs clang's own headers (stddef.h & co). Ask
#clang for its resource directory rather than guessing a distribution layout;
#the glob stays as the fallback for a box where only LLVM packages are present.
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

#The gcc mapping set is what makes a clang based tool judge a libstdc++ build
#correctly, and pinning it is also what keeps the verdict identical across IWYU
#releases.Without it the launcher refuses to run, so configure checks it here
#rather than letting the first compile fail after a long build.
    if(NOT TINYRPC_IWYU_MAPPING_DIR)
        set(TINYRPC_IWYU_MAPPING_DIR "/usr/share/include-what-you-use")
    endif()
    foreach(_iwyu_mapping gcc.stl.headers.imp gcc.symbols.imp gcc.libc.imp stl.c.headers.imp)
        if(NOT EXISTS "${TINYRPC_IWYU_MAPPING_DIR}/${_iwyu_mapping}")
            message(FATAL_ERROR
                "include-what-you-use mapping file ${TINYRPC_IWYU_MAPPING_DIR}/"
                "${_iwyu_mapping} is missing. This gate needs the mapping set shipped "
                "by include-what-you-use 0.21 (clang 17); install that release or point "
                "-DTINYRPC_IWYU_MAPPING_DIR at its share/include-what-you-use directory.")
        endif()
    endforeach()

#The wrapper adds the mapping files, the resource directory and the
#fail - on - unused - include policy.Applied per target in
#tinyrpc_apply_build_options(), never globally, so the fetched dependencies
#(googletest, google - benchmark) are not analysed.
    set(TINYRPC_IWYU_ENV
        "IWYU_BIN=${TINYRPC_IWYU_EXE}"
        "IWYU_RESOURCE_DIR=${TINYRPC_IWYU_RESOURCE_DIR}"
        "IWYU_MAPPING_DIR=${TINYRPC_IWYU_MAPPING_DIR}")
    set(TINYRPC_IWYU_CMD
        "${CMAKE_COMMAND}" -E env ${TINYRPC_IWYU_ENV}
        "${PROJECT_SOURCE_DIR}/scripts/iwyu_check.sh")
    message(STATUS "include-what-you-use: ${TINYRPC_IWYU_EXE}")
endif()

#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
#Core library : compiled archive, or header only
#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
#Every entry is a non-template implementation that used to sit in a public header. It
#grows as more of them move; the list itself is the definition of what the archive is,
#so it can never disagree with what is compiled.
set(TINYRPC_CORE_SOURCES
    src/config/ini.cpp
    src/config/json.cpp
    src/idl/loader.cpp
    src/idl/parser.cpp
    src/rpc/rpc_channel.cpp
    src/rpc/rpc_client.cpp
    src/rpc/rpc_server.cpp)

if(TINYRPC_HEADER_ONLY)
    add_library(tinyrpc INTERFACE)
    #An INTERFACE library only accepts the INTERFACE keyword, and the compiled target
    #takes PUBLIC for the same three calls: its own units need the include path and the
    #definitions too, which is what PUBLIC means.
    set(_tinyrpc_core_scope INTERFACE)
else()
    add_library(tinyrpc STATIC ${TINYRPC_CORE_SOURCES})
    set(_tinyrpc_core_scope PUBLIC)
endif()
add_library(tinyrpc::tinyrpc ALIAS tinyrpc)

target_include_directories(tinyrpc
    ${_tinyrpc_core_scope}
        $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

target_compile_features(tinyrpc ${_tinyrpc_core_scope} cxx_std_17)

#The async logger owns a background thread, so consumers need the thread
#library on every platform where it is a separate link target.
target_link_libraries(tinyrpc ${_tinyrpc_core_scope} Threads::Threads)
target_compile_definitions(tinyrpc ${_tinyrpc_core_scope} ${_tinyrpc_io_compile_definitions})
#The Winsock import library is an ABI dependency, not an event-model one: winpoll
#resolves the same error-mapping imports as iocp, so keying this on the driver
#would link iocp and leave winpoll with undefined `__imp_WSAGetLastError`.
if(_tinyrpc_io_winsock_abi)
    target_link_libraries(tinyrpc ${_tinyrpc_core_scope} ws2_32)
endif()

#The delivery mode is a build-wide decision, not a per-target one: a consumer that set
#TINYRPC_HEADER_ONLY and also linked the archive would define every body twice.
if(TINYRPC_HEADER_ONLY)
    target_compile_definitions(tinyrpc ${_tinyrpc_core_scope} TINYRPC_HEADER_ONLY=1)
else()
    target_compile_definitions(tinyrpc ${_tinyrpc_core_scope} TINYRPC_COMPILED_LIBRARY=1)
endif()

#These two have to reach the archive's own units, which is why they are on the scope
#above rather than on INTERFACE alone. With the core in a header they were a consumer
#setting by construction -- the same headers compiled in the consumer's unit. Now the
#bodies that read them are compiled here, so an INTERFACE-only define would leave the
#archive built with the switch on and the consumer compiling its headers with it off:
#`make_reflection_handler()` would return a handler in one and nothing in the other,
#and the failure would be a SERVICE_NOT_FOUND nobody attributes to the build.
if(TINYRPC_LOG_DISABLE)
    target_compile_definitions(tinyrpc ${_tinyrpc_core_scope} TINYRPC_LOG_DISABLE=1)
endif()

#The switch is the presence of the define, and the handler is what reads it: with the macro
#undefined `make_reflection_handler()` returns a null handler, nothing is registered, and a
#caller sees the same SERVICE_NOT_FOUND a server that predates reflection answers. The define
#goes on the same scope as the include path so the archive's own units and every consumer of
#them agree on which handler exists.
if(TINYRPC_ENABLE_REFLECTION)
    target_compile_definitions(tinyrpc ${_tinyrpc_core_scope} TINYRPC_ENABLE_REFLECTION=1)
endif()
unset(_tinyrpc_core_scope)

#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
#Build options applied to targets this tree compiles(examples, tools, tests, and the core archive)
#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
function(tinyrpc_apply_compile_options target)
    if(TINYRPC_ENABLE_WERROR)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
        endif()
    endif()

    if(TINYRPC_ENABLE_DEBUG)
        target_compile_options(${target} PRIVATE -g)
    endif()

#ASAN and TSAN own the whole address space and stay exclusive(enforced at the
#top).UBSan only instruments individual operations, so it stacks on either and
#also runs on its own. `- fno - sanitize - recover` turns a report into a failure:
#the runtime's default is to print and continue, which in a test process means
#a UB report that still counts as a pass.
    if(TINYRPC_ENABLE_ASAN)
        target_compile_options(${target} PRIVATE -fsanitize=address -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=address)
    elseif(TINYRPC_ENABLE_TSAN)
        target_compile_options(${target} PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=thread)
    endif()

    if(TINYRPC_ENABLE_UBSAN)
        target_compile_options(${target} PRIVATE
            -fsanitize=undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer)
        target_link_options(${target} PRIVATE -fsanitize=undefined)
    endif()

#Coverage is a property of the test executables : the headers are compiled
#into them, so instrumenting a target is enough for the report to see the
#library.The link flag is what pulls in the gcov runtime.
    if(TINYRPC_ENABLE_COVERAGE)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(${target} PRIVATE --coverage -O0 -g)
            target_link_options(${target} PRIVATE --coverage)
        else()
            message(WARNING "TINYRPC_ENABLE_COVERAGE is only implemented for GCC and Clang")
        endif()
    endif()

    if(TINYRPC_ENABLE_IWYU)
#A compiler launcher, not CXX_INCLUDE_WHAT_YOU_USE : CMake's own hook
#only reports, while this one fails the compile.Link steps pass through.
        set_target_properties(${target} PROPERTIES
            CXX_COMPILER_LAUNCHER "${TINYRPC_IWYU_CMD}")
    endif()

    endfunction()

#Everything a target in this tree compiles with, plus the core it links. The two halves
#are separate functions because the core archive is itself one of those targets and
#cannot link itself: its units still need the warning set, the sanitizer flags and the
#coverage instrumentation, or a sanitizer run would leave every line that moved out of a
#header uninstrumented, and coverage would stop counting it.
function(tinyrpc_apply_build_options target)
    tinyrpc_apply_compile_options(${target})
    target_link_libraries(${target} PRIVATE tinyrpc::tinyrpc)
endfunction()

#The core is declared above the functions, so its options are applied at the first point
#where they exist. Header-only mode has no archive to build and nothing to apply them to.
if(NOT TINYRPC_HEADER_ONLY)
    tinyrpc_apply_compile_options(tinyrpc)
endif()

#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
#Optional payload compression component
#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
#Kept out of `tinyrpc` on purpose.The core stays header only and dependency free, and a
#consumer that never compresses never obtains zstd.This is the same seam a TLS component
#would use, which is why the factory returns an interface rather than a zstd type.
#
#Two link interfaces per dependency, and both are load bearing. In the build tree the
#archive links the fetched (or system) target, because that is where it is. In an installed
#package that target does not exist — somebody else's build tree is not ours to export — so
#the interface names `tinyrpc::vendor_*`, which the package config defines: either as
#imported archives bundled next to this one, or, in `TINYRPC_DEPS_USE_SYSTEM` builds, as
#find_dependency results. `$<INSTALL_INTERFACE:...>` contents are copied into the export
#file verbatim, so the name only has to resolve when a consumer links.
if(TINYRPC_ENABLE_COMPRESSION)
#Both providers, always."Compression is enabled" is one decision : a build that offered
#only one algorithm would make the feature bit depend on how the tree happened to be
#configured, and a deployment could not choose the other without a rebuild.Which one
#runs is the runtime configuration 's business, not the build' s.
    tinyrpc_fetch_zstd()
    tinyrpc_fetch_zlib()
    tinyrpc_fetch_lz4()
    add_library(tinyrpc_compress STATIC
        src/compressor_registry.cpp
        src/gzip_compressor.cpp
        src/lz4_compressor.cpp
        src/zstd_compressor.cpp)
    add_library(tinyrpc::compress ALIAS tinyrpc_compress)
    tinyrpc_apply_build_options(tinyrpc_compress)
    target_link_libraries(tinyrpc_compress PRIVATE
        $<BUILD_INTERFACE:tinyrpc::zstd_static>
        $<BUILD_INTERFACE:tinyrpc::zlib_static>
        $<BUILD_INTERFACE:tinyrpc::lz4_static>
        $<INSTALL_INTERFACE:tinyrpc::vendor_zstd>
        $<INSTALL_INTERFACE:tinyrpc::vendor_zlib>
        $<INSTALL_INTERFACE:tinyrpc::vendor_lz4>)
    # The installed package calls this `tinyrpc::compress`: the export namespace is
    # `tinyrpc::`, and without the rename a consumer would have to write
    # `tinyrpc::tinyrpc_compress` — the build-tree spelling leaking into the contract.
    set_target_properties(tinyrpc_compress PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        EXPORT_NAME compress)
endif()

#----------------------------------------------------------------------------
#Optional TLS component
#----------------------------------------------------------------------------
#Same seam as compression, one step further: each backend is its own archive exporting one
#C entry symbol, and `tinyrpc_tls` is the small archive that discovers them. Hiding the
#library behind that ABI is what keeps OpenSSL's headers out of the public include tree —
#a consumer of tinyrpc::tls never sees an SSL_CTX, and moving to a different library is a
#matter of linking another archive with the same entry point.
if(TINYRPC_ENABLE_TLS)
#Every backend that this build compiles gets a strong declaration in the registry, so the
#linker extracts its archive member and the provider is present in the binary. TLS is one
#capability rather than a backend menu: enabling it always builds both OpenSSL and mbedTLS,
#and which one runs is decided at run time by the `provider` key of the `[tls]` section
#(docs/config_spec.md), not by a compile-time selector.
    add_library(tinyrpc_tls STATIC src/tls_registry.cpp)
    add_library(tinyrpc::tls ALIAS tinyrpc_tls)
    tinyrpc_apply_build_options(tinyrpc_tls)
    target_link_libraries(tinyrpc_tls PUBLIC tinyrpc::tinyrpc)
    set_target_properties(tinyrpc_tls PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        EXPORT_NAME tls)

    tinyrpc_fetch_openssl()
    add_library(tinyrpc_tls_openssl STATIC src/tls_openssl.cpp)
    tinyrpc_apply_build_options(tinyrpc_tls_openssl)
    target_link_libraries(tinyrpc_tls_openssl PRIVATE
        $<BUILD_INTERFACE:tinyrpc::openssl_static>
        $<INSTALL_INTERFACE:tinyrpc::vendor_openssl>)
    set_target_properties(tinyrpc_tls_openssl PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        EXPORT_NAME tls_openssl)
    target_compile_definitions(tinyrpc_tls PRIVATE TINYRPC_TLS_CARRIES_OPENSSL)
    target_link_libraries(tinyrpc_tls PUBLIC tinyrpc_tls_openssl)

    tinyrpc_fetch_mbedtls()
    add_library(tinyrpc_tls_mbedtls STATIC src/tls_mbedtls.cpp)
    tinyrpc_apply_build_options(tinyrpc_tls_mbedtls)
    target_link_libraries(tinyrpc_tls_mbedtls PRIVATE
        $<BUILD_INTERFACE:tinyrpc::mbedtls_static>
        $<INSTALL_INTERFACE:tinyrpc::vendor_mbedtls>)
    set_target_properties(tinyrpc_tls_mbedtls PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        EXPORT_NAME tls_mbedtls)
    target_compile_definitions(tinyrpc_tls PRIVATE TINYRPC_TLS_CARRIES_MBEDTLS)
    target_link_libraries(tinyrpc_tls PUBLIC tinyrpc_tls_mbedtls)
endif()

#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
#Subprojects
#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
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

if(TINYRPC_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(TINYRPC_BUILD_INTEROP AND EXISTS "${PROJECT_SOURCE_DIR}/tools/grpc_interop/CMakeLists.txt")
    add_subdirectory(tools/grpc_interop)
endif()

#examples / holds the sample configuration files and the two programs that read them.
#The switch is OFF by default: the samples are documentation that compiles, a consumer of
#the installed package has no use for them, and building them by default would make every
#`cmake -S .` pay for a demonstration .They need TLS: the samples assemble a `[tls]` section,
#and `examples/CMakeLists.txt` refuses the combination `TINYRPC_BUILD_EXAMPLES=ON` with
#`TINYRPC_ENABLE_TLS=OFF` at configure time .examples_config_test still pins the shipped
#files against docs/config_spec.md, so the samples stay loadable even when nothing builds
#them.

#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
#Install
#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -
include(CMakePackageConfigHelpers)

# Headers are installed from the manifest in cmake/headers.txt, not by globbing include/.
# The manifest is also the public/internal boundary: public headers are the advertised
# surface and must not live under internal/ or detail/; internal headers live under a
# module internal/ or detail/ directory, are installed only because public templates and
# header-only mode need them, and are documented as unstable.
set(_tinyrpc_headers_manifest "${PROJECT_SOURCE_DIR}/cmake/headers.txt")
if(NOT EXISTS "${_tinyrpc_headers_manifest}")
    message(FATAL_ERROR "missing ${_tinyrpc_headers_manifest}")
endif()
file(STRINGS "${_tinyrpc_headers_manifest}" _tinyrpc_header_manifest_lines)
set(_tinyrpc_public_headers "")
set(_tinyrpc_internal_headers "")
set(_tinyrpc_manifest_headers "")
foreach(_line IN LISTS _tinyrpc_header_manifest_lines)
    string(STRIP "${_line}" _line)
    if(_line STREQUAL "" OR _line MATCHES "^#")
        continue()
    endif()
    if(_line MATCHES "^public[ \t]+(.+)$")
        set(_visibility "public")
        set(_header "${CMAKE_MATCH_1}")
    elseif(_line MATCHES "^internal[ \t]+(.+)$")
        set(_visibility "internal")
        set(_header "${CMAKE_MATCH_1}")
    else()
        message(FATAL_ERROR "${_tinyrpc_headers_manifest}: malformed line '${_line}'")
    endif()
    if(NOT _header MATCHES "^tinyrpc/.+")
        message(FATAL_ERROR
            "${_tinyrpc_headers_manifest} header '${_header}' must be relative to include/ under tinyrpc/")
    endif()
    if(NOT EXISTS "${PROJECT_SOURCE_DIR}/include/${_header}")
        message(FATAL_ERROR
            "${_tinyrpc_headers_manifest} lists '${_header}' but include/${_header} does not exist")
    endif()
    if(_visibility STREQUAL "public")
        if(_header MATCHES "(^|/)(internal|detail)/")
            message(FATAL_ERROR
                "${_tinyrpc_headers_manifest} marks public header '${_header}' under internal/ or detail/")
        endif()
    elseif(NOT _header MATCHES "(^|/)(internal|detail)/")
        message(FATAL_ERROR
            "${_tinyrpc_headers_manifest} marks internal header '${_header}', which is not under internal/ or detail/")
    endif()
    if(_header IN_LIST _tinyrpc_manifest_headers)
        message(FATAL_ERROR "${_tinyrpc_headers_manifest} lists '${_header}' more than once")
    endif()
    list(APPEND _tinyrpc_manifest_headers "${_header}")
    if(_visibility STREQUAL "public")
        list(APPEND _tinyrpc_public_headers "${_header}")
    else()
        list(APPEND _tinyrpc_internal_headers "${_header}")
    endif()
endforeach()

if(NOT "tinyrpc/tinyrpc.hpp" IN_LIST _tinyrpc_public_headers)
    message(FATAL_ERROR "cmake/headers.txt must list the public umbrella tinyrpc/tinyrpc.hpp")
endif()

# The umbrella is the advertised entry point, so it must include every public header and no
# internal header.  Public headers may include internal headers transitively; that does not
# make those implementation headers part of the advertised surface.
file(STRINGS "${PROJECT_SOURCE_DIR}/include/tinyrpc/tinyrpc.hpp" _tinyrpc_umbrella_lines
    REGEX "^[ \t]*#include[ \t]+\"tinyrpc/[^\"]+\"")
set(_tinyrpc_umbrella_headers "")
foreach(_line IN LISTS _tinyrpc_umbrella_lines)
    string(REGEX MATCH "\"(tinyrpc/[^\"]+)\"" _match "${_line}")
    list(APPEND _tinyrpc_umbrella_headers "${CMAKE_MATCH_1}")
endforeach()
foreach(_header IN LISTS _tinyrpc_umbrella_headers)
    if(NOT _header IN_LIST _tinyrpc_manifest_headers)
        message(FATAL_ERROR
            "tinyrpc/tinyrpc.hpp includes ${_header}, which is missing from cmake/headers.txt")
    endif()
endforeach()
foreach(_header IN LISTS _tinyrpc_public_headers)
    if(_header STREQUAL "tinyrpc/tinyrpc.hpp")
        continue()
    endif()
    if(NOT _header IN_LIST _tinyrpc_umbrella_headers)
        message(FATAL_ERROR "tinyrpc/tinyrpc.hpp must include public header ${_header}")
    endif()
endforeach()
foreach(_header IN LISTS _tinyrpc_internal_headers)
    if(_header IN_LIST _tinyrpc_umbrella_headers)
        message(FATAL_ERROR "tinyrpc/tinyrpc.hpp must not include internal header ${_header}")
    endif()
endforeach()

# A header present in include/ but absent from the manifest would silently disappear from
# every package, so completeness is a configure-time invariant rather than a review habit.
file(GLOB_RECURSE _tinyrpc_disk_headers RELATIVE "${PROJECT_SOURCE_DIR}/include"
    "${PROJECT_SOURCE_DIR}/include/tinyrpc/*.hpp"
    "${PROJECT_SOURCE_DIR}/include/tinyrpc/*.h")
foreach(_disk_header IN LISTS _tinyrpc_disk_headers)
    if(NOT _disk_header IN_LIST _tinyrpc_manifest_headers)
        message(FATAL_ERROR
            "include/${_disk_header} is missing from cmake/headers.txt; add it as public or internal")
    endif()
endforeach()

foreach(_header IN LISTS _tinyrpc_manifest_headers)
    get_filename_component(_header_dir "${_header}" DIRECTORY)
    install(FILES "${PROJECT_SOURCE_DIR}/include/${_header}"
        DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/${_header_dir}")
endforeach()

# The license and the complete third-party notices travel with every install shape:
# a package that ships headers and archives without them is not redistributable.
install(FILES
    "${PROJECT_SOURCE_DIR}/LICENSE"
    "${PROJECT_SOURCE_DIR}/THIRD_PARTY_NOTICES.md"
    DESTINATION "${CMAKE_INSTALL_DOCDIR}")

# Every archive this build produced is exported, not just the header core: an installed
# package that answers `find_package` with a target set smaller than the build's is the
# packaging bug this whole section exists to avoid. The list is built from what was
# configured, so a core-only install stays core-only instead of exporting a target whose
# source was never compiled.
set(TINYRPC_EXPORT_TARGETS tinyrpc)
foreach(_component_target tinyrpc_compress tinyrpc_tls tinyrpc_tls_openssl tinyrpc_tls_mbedtls)
    if(TARGET ${_component_target})
        list(APPEND TINYRPC_EXPORT_TARGETS ${_component_target})
    endif()
endforeach()
install(TARGETS ${TINYRPC_EXPORT_TARGETS}
    EXPORT tinyrpcTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR})

# The third-party statics the components were linked against, when this build fetched them.
#
# Bundling is what lets the installed component keep the promise the header core makes: a
# program that links tinyrpc needs nothing else installed on the host. It is also the only
# way the exported link interface can name anything at all — a fetched target belongs to
# this build tree, and exporting somebody else's build tree is not on the table. A build
# with TINYRPC_DEPS_USE_SYSTEM=ON has no archives to bundle: those libraries are the
# packaging system's, and the package config resolves them with find_dependency instead.
set(TINYRPC_VENDOR_DIR "${CMAKE_INSTALL_LIBDIR}/tinyrpc/vendor")
set(TINYRPC_VENDOR_ARCHIVE_SUFFIX "${CMAKE_STATIC_LIBRARY_SUFFIX}")

# Platform libraries a consumer must link when the bundled OpenSSL/mbedTLS archives are
# linked statically. The system-dependency mode gets these from the imported package
# targets; the bundled mode ships raw archives, so their dependencies have to be spelled
# out in the generated config.
set(TINYRPC_VENDOR_OPENSSL_LIBS "")
if(CMAKE_SYSTEM_NAME STREQUAL "CYGWIN")
    list(APPEND TINYRPC_VENDOR_OPENSSL_LIBS crypt32)
elseif(WIN32)
    list(APPEND TINYRPC_VENDOR_OPENSSL_LIBS ws2_32 crypt32 bcrypt advapi32 user32 gdi32)
elseif(CMAKE_SYSTEM_NAME STREQUAL "SunOS")
    list(APPEND TINYRPC_VENDOR_OPENSSL_LIBS socket nsl)
endif()
set(TINYRPC_VENDOR_MBEDTLS_LIBS "")
if(WIN32)
    list(APPEND TINYRPC_VENDOR_MBEDTLS_LIBS ws2_32 bcrypt)
endif()

if(TARGET tinyrpc_compress AND TINYRPC_ZSTD_ARCHIVE)
    install(FILES "${TINYRPC_ZSTD_ARCHIVE}" DESTINATION "${TINYRPC_VENDOR_DIR}"
        RENAME "libzstd${CMAKE_STATIC_LIBRARY_SUFFIX}")
    install(FILES "${TINYRPC_ZLIB_ARCHIVE}" DESTINATION "${TINYRPC_VENDOR_DIR}"
        RENAME "libz${CMAKE_STATIC_LIBRARY_SUFFIX}")
    install(FILES "${TINYRPC_LZ4_ARCHIVE}" DESTINATION "${TINYRPC_VENDOR_DIR}"
        RENAME "liblz4${CMAKE_STATIC_LIBRARY_SUFFIX}")
endif()
if(TARGET tinyrpc_tls_openssl AND TINYRPC_OPENSSL_SSL_ARCHIVE)
    install(FILES "${TINYRPC_OPENSSL_SSL_ARCHIVE}" DESTINATION "${TINYRPC_VENDOR_DIR}"
        RENAME "libssl${CMAKE_STATIC_LIBRARY_SUFFIX}")
    install(FILES "${TINYRPC_OPENSSL_CRYPTO_ARCHIVE}" DESTINATION "${TINYRPC_VENDOR_DIR}"
        RENAME "libcrypto${CMAKE_STATIC_LIBRARY_SUFFIX}")
endif()
if(TARGET tinyrpc_tls_mbedtls AND TINYRPC_MBEDTLS_ARCHIVE)
    install(FILES "${TINYRPC_MBEDTLS_ARCHIVE}" DESTINATION "${TINYRPC_VENDOR_DIR}"
        RENAME "libmbedtls${CMAKE_STATIC_LIBRARY_SUFFIX}")
    install(FILES "${TINYRPC_MBEDX509_ARCHIVE}" DESTINATION "${TINYRPC_VENDOR_DIR}"
        RENAME "libmbedx509${CMAKE_STATIC_LIBRARY_SUFFIX}")
    install(FILES "${TINYRPC_MBEDCRYPTO_ARCHIVE}" DESTINATION "${TINYRPC_VENDOR_DIR}"
        RENAME "libmbedcrypto${CMAKE_STATIC_LIBRARY_SUFFIX}")
endif()

# What the config file reports about the optional components and their backends. It has to
# be decided before the config file is generated: `configure_package_config_file` expands
# these at configure time, and a config that expands them to nothing reports every
# component as absent — which is a package whose `find_package(... COMPONENTS compression)`
# fails on a build that plainly has the component.
if(TARGET tinyrpc_compress)
    set(TINYRPC_COMPONENT_COMPRESSION TRUE)
else()
    set(TINYRPC_COMPONENT_COMPRESSION FALSE)
endif()
if(TARGET tinyrpc_tls)
    set(TINYRPC_COMPONENT_TLS TRUE)
else()
    set(TINYRPC_COMPONENT_TLS FALSE)
endif()
if(TARGET tinyrpc_tls_openssl)
    set(TINYRPC_BACKEND_OPENSSL TRUE)
else()
    set(TINYRPC_BACKEND_OPENSSL FALSE)
endif()
if(TARGET tinyrpc_tls_mbedtls)
    set(TINYRPC_BACKEND_MBEDTLS TRUE)
else()
    set(TINYRPC_BACKEND_MBEDTLS FALSE)
endif()

if(TINYRPC_DEPS_USE_SYSTEM)
    set(TINYRPC_VENDOR_MODE "system")
else()
    set(TINYRPC_VENDOR_MODE "bundled")
endif()

# The targets file alone is not consumable : `find_package(tinyrpc)` looks for a
# config file next to it, and the version file is what makes
# `find_package(tinyrpc 0.1 REQUIRED)` mean something.The config file re - finds
#Threads, because the exported target links it and a targets file cannot declare
#a dependency it does not own.
set(TINYRPC_CMAKE_DIR "${CMAKE_INSTALL_LIBDIR}/cmake/tinyrpc")
configure_package_config_file(
    "${PROJECT_SOURCE_DIR}/cmake/tinyrpcConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/tinyrpcConfig.cmake"
    INSTALL_DESTINATION "${TINYRPC_CMAKE_DIR}")
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/tinyrpcConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)

configure_package_config_file(
    "${PROJECT_SOURCE_DIR}/cmake/tinyrpcVendored.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/tinyrpcVendored.cmake"
    INSTALL_DESTINATION "${TINYRPC_CMAKE_DIR}")

install(EXPORT tinyrpcTargets
    NAMESPACE tinyrpc::
    DESTINATION "${TINYRPC_CMAKE_DIR}")
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/tinyrpcConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/tinyrpcConfigVersion.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/tinyrpcVendored.cmake"
    DESTINATION "${TINYRPC_CMAKE_DIR}")

# CPack archive is a delivery channel of its own: the archive is produced from the same
# install rules, so LICENSE, THIRD_PARTY_NOTICES.md, the public umbrella and every manifest
# header travel with it instead of being an afterthought in a release script.
set(CPACK_PACKAGE_NAME "tinyrpc")
set(CPACK_PACKAGE_VENDOR "tinyrpc")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "${PROJECT_DESCRIPTION}")
set(CPACK_PACKAGE_FILE_NAME "tinyrpc-${PROJECT_VERSION}-${CMAKE_SYSTEM_NAME}")
set(CPACK_RESOURCE_FILE_LICENSE "${PROJECT_SOURCE_DIR}/LICENSE")
set(CPACK_GENERATOR "TGZ")
include(CPack)

message(STATUS "tinyrpc ${PROJECT_VERSION} | build type: ${CMAKE_BUILD_TYPE} | ASAN: ${TINYRPC_ENABLE_ASAN} | TSAN: ${TINYRPC_ENABLE_TSAN} | UBSAN: ${TINYRPC_ENABLE_UBSAN} | iwyu: ${TINYRPC_ENABLE_IWYU}")
