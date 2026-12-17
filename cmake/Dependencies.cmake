# Third-party dependencies.
#
# The core library is header only and has no third-party dependency. The
# packages below are only fetched when the matching feature is enabled:
#
#   googletest        unit tests               (TINYRPC_BUILD_TESTS)
#   google-benchmark  performance benchmarks   (TINYRPC_BUILD_BENCHMARK)
#   zstd              payload compression      (TINYRPC_ENABLE_COMPRESSION)
#   zlib              gzip payload compression (TINYRPC_ENABLE_COMPRESSION)
#   lz4               lz4 payload compression  (TINYRPC_ENABLE_COMPRESSION)
#   openssl           TLS backend              (TINYRPC_ENABLE_TLS)
#   mbedtls           TLS backend              (TINYRPC_ENABLE_TLS)
#
# The fuzz targets (TINYRPC_BUILD_FUZZ) fetch nothing either: honggfuzz is the
# engine, it drives the compiled executables from the outside, and the targets
# build without it.
#
# Every download pins an exact upstream tag and archive checksum, so builds are
# reproducible and a corrupted archive is rejected at configure time.
include(FetchContent)

set(TINYRPC_GOOGLETEST_VERSION "1.14.0" CACHE STRING "googletest version to fetch")
set(TINYRPC_BENCHMARK_VERSION "1.9.0" CACHE STRING "google-benchmark version to fetch")

set(TINYRPC_GOOGLETEST_SHA256
    "8ad598c73ad796e0d8280b082cebd82a630d73e73cd3c70057938a6501bba5d7"
    CACHE STRING "googletest archive checksum")
set(TINYRPC_BENCHMARK_SHA256
    "35a77f46cc782b16fac8d3b107fbfbb37dcd645f7c28eee19f3b8e0758b48994"
    CACHE STRING "google-benchmark archive checksum")

set(TINYRPC_ZSTD_VERSION "1.5.6" CACHE STRING "zstd version to fetch")
set(TINYRPC_ZSTD_SHA256
    "30f35f71c1203369dc979ecde0400ffea93c27391bfd2ac5a9715d2173d92ff7"
    CACHE STRING "zstd archive checksum")

set(TINYRPC_ZLIB_VERSION "1.3.1" CACHE STRING "zlib version to fetch")
set(TINYRPC_ZLIB_SHA256
    "17e88863f3600672ab49182f217281b6fc4d3c762bde361935e436a95214d05c"
    CACHE STRING "zlib archive checksum")

set(TINYRPC_LZ4_VERSION "1.9.4" CACHE STRING "lz4 version to fetch")
set(TINYRPC_LZ4_SHA256
    "0b0e3aa07c8c063ddf40b082bdf7e37a1562bda40a0ff5272957f3e987e0e54b"
    CACHE STRING "lz4 archive checksum")

option(TINYRPC_DEPS_USE_MIRROR
       "Fetch googletest from the gitcode mirror instead of github.com" OFF)

# TINYRPC_DEPS_USE_SYSTEM: take the optional components' third-party libraries from the
# environment instead of fetching pinned sources.
#
# This is the packager's switch, not a consumer convenience. A distribution package, a
# Conan or vcpkg port and an air-gapped build all need the same three things: no network
# at configure time, the dependency versions the packaging system already decided on, and
# a link line that names libraries the runtime already has. Fetching is right for a
# developer and wrong for every one of those, so the choice is a switch rather than a
# rewrite of this file.
#
# Fallbacks rather than hard failures on `find_package(... CONFIG)`: Ubuntu 24.04's
# libzstd-dev ships no CMake config at all, and a packager should not have to know which
# of its dependencies happen to export one. Each resolver therefore tries the config
# package first and then falls back to header + archive lookup.
option(TINYRPC_DEPS_USE_SYSTEM
       "Resolve zlib/zstd/lz4/OpenSSL/mbedTLS with find_package instead of fetching them" OFF)

# Records the archive a fetched library produced, so the install rules can bundle it.
# Empty in system mode: those archives belong to the packaging system, not to this build.
#
# A cache entry rather than only PARENT_SCOPE: the recorder is called from inside the fetch
# functions, so its parent is that function and not the top-level CMakeLists that installs
# from this value. Reaching up a fixed number of frames would break the next time one is
# added; cache scope is where "the configure phase decided this" already lives.
function(tinyrpc_record_vendor_archive variable path)
    set(${variable} "${path}" CACHE INTERNAL "Vendored archive recorded during configure" FORCE)
    set(${variable} "${path}" PARENT_SCOPE)
endfunction()

# Wraps an already-resolved library in a target this tree owns, so every call site links
# one name (`tinyrpc::zstd_static` and friends) whether it came from a fetch or from the
# environment. An imported target cannot be aliased directly on every CMake version this
# project supports, and a wrapper costs one interface target.
function(tinyrpc_wrap_system_library our_name system_target)
    # The namespaced spelling cannot be a target name, so `tinyrpc::openssl_static` wraps
    # `tinyrpc_openssl_static_imported`: the `::` is what makes a name an alias for CMake,
    # and a real target that merely looks like one is an error at add_library.
    string(REPLACE "::" "_" _wrapper "${our_name}_imported")
    add_library(${_wrapper} INTERFACE)
    target_link_libraries(${_wrapper} INTERFACE ${system_target})
    add_library(${our_name} ALIAS ${_wrapper})
endfunction()

# Adds a fetched subproject without letting its install rules reach our prefix.
#
# zstd, zlib and mbedTLS ship `install(...)` of their own, and a subproject added with
# FetchContent_MakeAvailable inherits this build's CMAKE_INSTALL_PREFIX: a plain
# `cmake --install` of tinyrpc would then drop zstd.h into the consumer's include/ and a
# zstdConfig.cmake into its lib/cmake/. That is somebody else's package leaking out of
# ours, and it stays silent until it shadows the consumer's own copy.
# CMAKE_SKIP_INSTALL_RULES is not the answer: CMake still emits the
# `include(.../cmake_install.cmake)` line for the subdirectory, and the install step then
# fails on the file it did not generate.
#
# So the destinations are redirected, and the variables are directory scoped: the
# subproject inherits these values, the root CMakeLists — where they still hold `include`
# and `lib` — installs the real package. Archives and data go to a staging directory inside
# the build tree. Headers stay *relative* on purpose: zstd passes the include destination to
# `install(TARGETS ... INCLUDES DESTINATION ...)`, and an absolute path there is a build-tree
# path in an exported interface, which CMake rejects at generate time. They land in
# `lib/tinyrpc/vendor/include` instead — inside the package, and nowhere a consumer's
# include path reaches. The archives this tree actually links are installed by absolute name
# further down, not through these rules.
#
# This only reaches dependencies that use the GNUInstallDirs variables. zlib has install
# variables of its own (redirected in its fetch), lz4 has no install rules because its
# sources are compiled here, and mbedTLS hardcodes `include/mbedtls` — that one is switched
# off with the library's own `INSTALL_MBEDTLS_HEADERS`.
function(tinyrpc_fetch_dependency name)
    set(_staging "${CMAKE_CURRENT_BINARY_DIR}/${name}-staging")
    set(CMAKE_INSTALL_BINDIR "${_staging}/bin")
    set(CMAKE_INSTALL_LIBDIR "${_staging}/lib")
    set(CMAKE_INSTALL_INCLUDEDIR "lib/tinyrpc/vendor/include")
    set(CMAKE_INSTALL_DATADIR "${_staging}/share")
    set(CMAKE_INSTALL_DOCDIR "${_staging}/share/doc")
    FetchContent_MakeAvailable(${name})
endfunction()

# Fetches googletest and exposes GTest::gtest_main and GTest::gmock_main.
function(tinyrpc_fetch_googletest)
    if(TARGET GTest::gtest_main AND TARGET GTest::gmock_main)
        return()
    endif()

    if(TINYRPC_DEPS_USE_MIRROR)
        # github.com is not reachable from some build hosts; the mirror carries
        # the same release tags.
        FetchContent_Declare(
            googletest
            GIT_REPOSITORY https://gitcode.com/gh_mirrors/go/googletest.git
            GIT_TAG v${TINYRPC_GOOGLETEST_VERSION}
            GIT_SHALLOW TRUE)
    else()
        FetchContent_Declare(
            googletest
            URL https://codeload.github.com/google/googletest/tar.gz/refs/tags/v${TINYRPC_GOOGLETEST_VERSION}
            URL_HASH SHA256=${TINYRPC_GOOGLETEST_SHA256})
    endif()

    # gmock is built from the same archive: the tests need it to assert on a
    # collaborator instead of inferring its behaviour from a side effect.
    set(BUILD_GMOCK ON CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
endfunction()

# Fetches google-benchmark and exposes benchmark::benchmark.
function(tinyrpc_fetch_google_benchmark)
    if(TARGET benchmark::benchmark)
        return()
    endif()

    FetchContent_Declare(
        google_benchmark
        URL https://codeload.github.com/google/benchmark/tar.gz/refs/tags/v${TINYRPC_BENCHMARK_VERSION}
        URL_HASH SHA256=${TINYRPC_BENCHMARK_SHA256})

    set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_GTEST_TESTS OFF CACHE BOOL "" FORCE)
    set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(google_benchmark)
endfunction()

# Fetches zstd and exposes libzstd_static.#
# Static only, and that is a requirement rather than a preference: the point of this
# component is that a process linking tinyrpc does not need libzstd installed on the host,
# which a shared libzstd would give back. The programs, tests and shared library upstream
# also builds are switched off so the fetch costs one archive and one object set.
#
# The target name is upstream's (`libzstd_static`); the alias below is what the rest of
# this tree links, so a future second provider can be added without the call sites
# learning zstd's naming.
function(tinyrpc_fetch_zstd)
    if(TARGET tinyrpc::zstd_static)
        return()
    endif()

    if(TINYRPC_DEPS_USE_SYSTEM)
        find_package(zstd CONFIG QUIET)
        foreach(_zstd_candidate zstd::libzstd_static zstd::libzstd_shared zstd::libzstd)
            if(TARGET ${_zstd_candidate})
                tinyrpc_wrap_system_library(tinyrpc::zstd_static ${_zstd_candidate})
                return()
            endif()
        endforeach()
        find_path(TINYRPC_ZSTD_INCLUDE_DIR NAMES zstd.h)
        find_library(TINYRPC_ZSTD_LIBRARY NAMES zstd libzstd)
        if(NOT TINYRPC_ZSTD_INCLUDE_DIR OR NOT TINYRPC_ZSTD_LIBRARY)
            message(FATAL_ERROR
                "TINYRPC_DEPS_USE_SYSTEM=ON could not find zstd. Install the development "
                "package (Debian/Ubuntu: libzstd-dev) or turn the switch off to fetch it.")
        endif()
        add_library(tinyrpc_zstd_system STATIC IMPORTED GLOBAL)
        set_target_properties(tinyrpc_zstd_system PROPERTIES
            IMPORTED_LOCATION "${TINYRPC_ZSTD_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${TINYRPC_ZSTD_INCLUDE_DIR}")
        tinyrpc_wrap_system_library(tinyrpc::zstd_static tinyrpc_zstd_system)
        return()
    endif()

    set(ZSTD_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(ZSTD_BUILD_COMPRESSION ON CACHE BOOL "" FORCE)
    # No legacy formats: this is a new protocol, and the readers for zstd v0.1..v0.7 are
    # both dead weight and the noisiest code in the dependency.
    set(ZSTD_LEGACY_SUPPORT 0 CACHE STRING "" FORCE)
    # One thread per call: the compressor is used on a reactor thread whose whole job is to
    # stay responsive, and handing a 1 KiB payload to a thread pool costs more than it saves.
    set(ZSTD_MULTITHREAD_SUPPORT OFF CACHE BOOL "" FORCE)

    if(TINYRPC_DEPS_USE_MIRROR)
        FetchContent_Declare(
            zstd
            GIT_REPOSITORY https://gitcode.com/gh_mirrors/zs/zstd.git
            GIT_TAG v${TINYRPC_ZSTD_VERSION}
            GIT_SHALLOW TRUE
            SOURCE_SUBDIR build/cmake)
    else()
        FetchContent_Declare(
            zstd
            URL https://codeload.github.com/facebook/zstd/tar.gz/refs/tags/v${TINYRPC_ZSTD_VERSION}
            URL_HASH SHA256=${TINYRPC_ZSTD_SHA256}
            SOURCE_SUBDIR build/cmake)
    endif()

    tinyrpc_fetch_dependency(zstd)

    # A configure that silently got the shared library would ship a binary that needs
    # libzstd.so at run time, which is exactly the deployment surprise this component
    # exists to avoid. Fail instead of guessing.
    if(NOT TARGET libzstd_static)
        message(FATAL_ERROR
            "zstd was fetched but libzstd_static is missing: TINYRPC_ENABLE_COMPRESSION "
            "requires the static build (ZSTD_BUILD_STATIC=ON, ZSTD_BUILD_SHARED=OFF).")
    endif()
    add_library(tinyrpc::zstd_static ALIAS libzstd_static)
    set_target_properties(libzstd_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
    tinyrpc_record_vendor_archive(TINYRPC_ZSTD_ARCHIVE "$<TARGET_FILE:libzstd_static>")
endfunction()

# Fetches zlib and exposes tinyrpc::zlib_static.
#
# Upstream's CMakeLists always builds a shared `zlib` alongside `zlibstatic`, and installs
# both into whatever prefix the consumer configures. Neither is acceptable here: a static
# only component must not put a libz.so into the installed package, and the shared target
# would be built for nothing. There is no upstream switch for it, so the install
# destinations are redirected into this build tree and only the static archive is linked.
# The dynamic-both behaviour stays upstream's business; this function's contract is the
# archive.
function(tinyrpc_fetch_zlib)
    if(TARGET tinyrpc::zlib_static)
        return()
    endif()

    if(TINYRPC_DEPS_USE_SYSTEM)
        find_package(ZLIB REQUIRED)
        tinyrpc_wrap_system_library(tinyrpc::zlib_static ZLIB::ZLIB)
        return()
    endif()

    set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(INSTALL_BIN_DIR "${CMAKE_CURRENT_BINARY_DIR}/zlib-staging/bin" CACHE PATH "" FORCE)
    set(INSTALL_LIB_DIR "${CMAKE_CURRENT_BINARY_DIR}/zlib-staging/lib" CACHE PATH "" FORCE)
    set(INSTALL_INC_DIR "${CMAKE_CURRENT_BINARY_DIR}/zlib-staging/include" CACHE PATH "" FORCE)
    set(INSTALL_MAN_DIR "${CMAKE_CURRENT_BINARY_DIR}/zlib-staging/share/man" CACHE PATH "" FORCE)
    set(INSTALL_PKGCONFIG_DIR "${CMAKE_CURRENT_BINARY_DIR}/zlib-staging/share/pkgconfig"
        CACHE PATH "" FORCE)

    if(TINYRPC_DEPS_USE_MIRROR)
        FetchContent_Declare(
            zlib
            GIT_REPOSITORY https://gitcode.com/gh_mirrors/zl/zlib.git
            GIT_TAG v${TINYRPC_ZLIB_VERSION}
            GIT_SHALLOW TRUE)
    else()
        FetchContent_Declare(
            zlib
            URL https://codeload.github.com/madler/zlib/tar.gz/refs/tags/v${TINYRPC_ZLIB_VERSION}
            URL_HASH SHA256=${TINYRPC_ZLIB_SHA256})
    endif()

    tinyrpc_fetch_dependency(zlib)

    if(NOT TARGET zlibstatic)
        message(FATAL_ERROR
            "zlib was fetched but zlibstatic is missing: TINYRPC_ENABLE_COMPRESSION requires "
            "the static archive to link the gzip provider.")
    endif()
    add_library(tinyrpc::zlib_static ALIAS zlibstatic)
    set_target_properties(zlibstatic PROPERTIES POSITION_INDEPENDENT_CODE ON)
    tinyrpc_record_vendor_archive(TINYRPC_ZLIB_ARCHIVE "$<TARGET_FILE:zlibstatic>")
endfunction()

# Fetches lz4 and exposes tinyrpc::lz4_static.
#
# Upstream's CMakeLists builds and installs both a shared and a static library, with no
# switch for either, and installs its export into the consumer's prefix. The library itself
# is four C files with no generated header, so this compiles them directly: an artifact that
# owns the target cannot accidentally ship a liblz4.so, and there is no install rule to
# neutralise. `lib/` on the include path is all lz4 needs to be built.
function(tinyrpc_fetch_lz4)
    if(TARGET tinyrpc::lz4_static)
        return()
    endif()

    if(TINYRPC_DEPS_USE_SYSTEM)
        find_package(lz4 CONFIG QUIET)
        foreach(_lz4_candidate lz4::lz4_static lz4::lz4)
            if(TARGET ${_lz4_candidate})
                tinyrpc_wrap_system_library(tinyrpc::lz4_static ${_lz4_candidate})
                return()
            endif()
        endforeach()
        find_path(TINYRPC_LZ4_INCLUDE_DIR NAMES lz4frame.h)
        find_library(TINYRPC_LZ4_LIBRARY NAMES lz4 liblz4)
        if(NOT TINYRPC_LZ4_INCLUDE_DIR OR NOT TINYRPC_LZ4_LIBRARY)
            message(FATAL_ERROR
                "TINYRPC_DEPS_USE_SYSTEM=ON could not find lz4. Install the development "
                "package (Debian/Ubuntu: liblz4-dev) or turn the switch off to fetch it.")
        endif()
        add_library(tinyrpc_lz4_system STATIC IMPORTED GLOBAL)
        set_target_properties(tinyrpc_lz4_system PROPERTIES
            IMPORTED_LOCATION "${TINYRPC_LZ4_LIBRARY}"
            INTERFACE_INCLUDE_DIRECTORIES "${TINYRPC_LZ4_INCLUDE_DIR}")
        tinyrpc_wrap_system_library(tinyrpc::lz4_static tinyrpc_lz4_system)
        return()
    endif()

    if(TINYRPC_DEPS_USE_MIRROR)
        FetchContent_Declare(
            lz4
            GIT_REPOSITORY https://gitcode.com/gh_mirrors/lz/lz4.git
            GIT_TAG v${TINYRPC_LZ4_VERSION}
            GIT_SHALLOW TRUE)
    else()
        FetchContent_Declare(
            lz4
            URL https://codeload.github.com/lz4/lz4/tar.gz/refs/tags/v${TINYRPC_LZ4_VERSION}
            URL_HASH SHA256=${TINYRPC_LZ4_SHA256})
    endif()
    # The archive has no CMakeLists.txt at its root, so this populates without adding a
    # subdirectory: our target is the only one built from these sources.
    FetchContent_MakeAvailable(lz4)

    add_library(tinyrpc_lz4_static STATIC
        ${lz4_SOURCE_DIR}/lib/lz4.c
        ${lz4_SOURCE_DIR}/lib/lz4frame.c
        ${lz4_SOURCE_DIR}/lib/lz4hc.c
        ${lz4_SOURCE_DIR}/lib/xxhash.c)
    target_include_directories(tinyrpc_lz4_static PUBLIC ${lz4_SOURCE_DIR}/lib)
    set_target_properties(tinyrpc_lz4_static PROPERTIES POSITION_INDEPENDENT_CODE ON)
    add_library(tinyrpc::lz4_static ALIAS tinyrpc_lz4_static)
    tinyrpc_record_vendor_archive(TINYRPC_LZ4_ARCHIVE "$<TARGET_FILE:tinyrpc_lz4_static>")
endfunction()

#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
#TLS backends
#-- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- -- --
#Both are built from source into static archives, for the same reason the compressors are:
#a binary that links tinyrpc must not require libssl.so or libmbedtls.so on the host.Source
#builds also pin the version, which the distribution's packages do not: Ubuntu 22.04 ships
#mbedTLS 2.28, which has no TLS 1.3, and a backend whose capabilities change with the CI
#image is a backend whose capability table cannot be trusted.
set(TINYRPC_OPENSSL_VERSION "3.5.4" CACHE STRING "OpenSSL version to build from source")
set(TINYRPC_OPENSSL_SHA256
    "967311f84955316969bdb1d8d4b983718ef42338639c621ec4c34fddef355e99"
    CACHE STRING "OpenSSL source archive checksum")
# 3.5 rather than 3.6, deliberately: 3.6 moved its test framework and the PSA crypto provider
# into git submodules, so a plain source tarball cannot be configured at all ("framework/
# CMakeLists.txt not found"), and FetchContent has no way to pull submodules. 3.5 is the last
# line that builds from an archive alone, and it is also the first with TLS 1.3, which is the
# capability the second backend exists to prove.
set(TINYRPC_MBEDTLS_VERSION "3.5.2" CACHE STRING "mbedTLS version to fetch")
set(TINYRPC_MBEDTLS_SHA256
    "35890edf1a2c7a7e29eac3118d43302c3e1173e0df0ebaf5db56126dabe5bb05"
    CACHE STRING "mbedTLS archive checksum")

option(TINYRPC_TLS_USE_SYSTEM
       "Link the distribution's static TLS archives instead of building them from source" OFF)

#Builds OpenSSL into a static libssl.a/libcrypto.a and exposes tinyrpc::openssl_static.
#
#OpenSSL has no CMake build of its own, so this is an ExternalProject around `perl Configure`
#rather than a FetchContent_MakeAvailable: `no-shared` is the flag that decides the whole
#question, and the apps, docs and test suites are switched off so the build costs two
#archives instead of a tree of programs.
function(tinyrpc_fetch_openssl)
    if(TARGET tinyrpc::openssl_static)
        return()
    endif()

    if(TINYRPC_DEPS_USE_SYSTEM)
        # A packager has already decided which OpenSSL the platform ships; second-guessing
        # it with the archive-only rule below would make this switch useless on any
        # distribution that builds OpenSSL as a shared object.
        find_package(OpenSSL REQUIRED)
        tinyrpc_wrap_system_library(tinyrpc::openssl_static OpenSSL::SSL)
        return()
    endif()

    if(TINYRPC_TLS_USE_SYSTEM)
        # Escape hatch for a consumer that already has static archives. The .a is required,
        # not preferred: linking the shared one would put libssl.so back on the host.
        # find_package finds the shared object first on a normal Linux install, so the
        # archive sitting next to it is the one to look for.
        find_package(OpenSSL REQUIRED)
        get_filename_component(_openssl_libdir "${OPENSSL_SSL_LIBRARY}" DIRECTORY)
        set(_openssl_ssl "${_openssl_libdir}/libssl${CMAKE_STATIC_LIBRARY_SUFFIX}")
        set(_openssl_crypto "${_openssl_libdir}/libcrypto${CMAKE_STATIC_LIBRARY_SUFFIX}")
        if(OPENSSL_SSL_LIBRARY MATCHES "\\${CMAKE_STATIC_LIBRARY_SUFFIX}$")
            set(_openssl_ssl "${OPENSSL_SSL_LIBRARY}")
        endif()
        if(OPENSSL_CRYPTO_LIBRARY MATCHES "\\${CMAKE_STATIC_LIBRARY_SUFFIX}$")
            set(_openssl_crypto "${OPENSSL_CRYPTO_LIBRARY}")
        endif()
        if(NOT EXISTS "${_openssl_ssl}" OR NOT EXISTS "${_openssl_crypto}")
            message(FATAL_ERROR
                "TINYRPC_TLS_USE_SYSTEM needs static OpenSSL archives and found "
                "${OPENSSL_SSL_LIBRARY}; looked for ${_openssl_ssl} and ${_openssl_crypto}.")
        endif()
        add_library(tinyrpc_openssl_static STATIC IMPORTED GLOBAL)
        set(_openssl_system_link_libs "${_openssl_crypto}")
        if(CMAKE_DL_LIBS)
            list(APPEND _openssl_system_link_libs "${CMAKE_DL_LIBS}")
        endif()
        set_target_properties(tinyrpc_openssl_static PROPERTIES
            IMPORTED_LOCATION "${_openssl_ssl}"
            INTERFACE_INCLUDE_DIRECTORIES "${OPENSSL_INCLUDE_DIR}"
            INTERFACE_LINK_LIBRARIES "${_openssl_system_link_libs}")
        add_library(tinyrpc::openssl_static ALIAS tinyrpc_openssl_static)
        tinyrpc_record_vendor_archive(TINYRPC_OPENSSL_SSL_ARCHIVE "${_openssl_ssl}")
        tinyrpc_record_vendor_archive(TINYRPC_OPENSSL_CRYPTO_ARCHIVE "${_openssl_crypto}")
        return()
    endif()

    if(TINYRPC_OPENSSL_SHA256 STREQUAL "")
        message(FATAL_ERROR "TINYRPC_OPENSSL_SHA256 must be non-empty for reproducible builds")
    endif()

    # OpenSSL's Configure takes its platform target explicitly instead of probing a host
    # the way a build for a different architecture must not do. Map only the combinations
    # declared in cmake/support_matrix.json; everything else fails here with the platform
    # and processor that were rejected rather than half-way through an ExternalProject.
    set(_openssl_target "")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|X86_64|AMD64|amd64)$")
            set(_openssl_target "linux-x86_64")
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|AARCH64|arm64|ARM64)$")
            set(_openssl_target "linux-aarch64")
        else()
            message(FATAL_ERROR
                "the bundled OpenSSL build does not support Linux processor "
                "'${CMAKE_SYSTEM_PROCESSOR}'; use TINYRPC_DEPS_USE_SYSTEM=ON or "
                "TINYRPC_TLS_USE_SYSTEM=ON with a distribution OpenSSL")
        endif()
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|X86_64|AMD64|amd64)$")
            set(_openssl_target "darwin64-x86_64-cc")
        elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|AARCH64|arm64|ARM64)$")
            set(_openssl_target "darwin64-arm64-cc")
        else()
            message(FATAL_ERROR
                "the bundled OpenSSL build does not support macOS processor "
                "'${CMAKE_SYSTEM_PROCESSOR}'")
        endif()
    elseif(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
        if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|X86_64|AMD64|amd64)$")
            set(_openssl_target "BSD-x86_64")
        else()
            message(FATAL_ERROR
                "the bundled OpenSSL build does not support FreeBSD processor "
                "'${CMAKE_SYSTEM_PROCESSOR}'")
        endif()
    else()
        message(FATAL_ERROR
            "the bundled OpenSSL build does not support platform '${CMAKE_SYSTEM_NAME}'; "
            "use TINYRPC_DEPS_USE_SYSTEM=ON or TINYRPC_TLS_USE_SYSTEM=ON")
    endif()

    include(ExternalProject)
    set(_openssl_prefix "${CMAKE_CURRENT_BINARY_DIR}/openssl-install")
    # The include directory is declared on an imported target before it exists, which CMake
    # rejects at configure time; creating it now keeps the target honest.
    file(MAKE_DIRECTORY "${_openssl_prefix}/include")

    set(_openssl_configure_command
        ${CMAKE_COMMAND} -E chdir <SOURCE_DIR>
        perl Configure no-shared no-tests no-docs no-apps no-legacy
        --prefix=${_openssl_prefix} --libdir=lib ${_openssl_target})
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
        list(APPEND _openssl_configure_command -fPIC)
    endif()

    ExternalProject_Add(tinyrpc_openssl_build
        URL "https://github.com/openssl/openssl/releases/download/openssl-${TINYRPC_OPENSSL_VERSION}/openssl-${TINYRPC_OPENSSL_VERSION}.tar.gz"
        URL_HASH SHA256=${TINYRPC_OPENSSL_SHA256}
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        CONFIGURE_COMMAND ${_openssl_configure_command}
        BUILD_COMMAND ${CMAKE_COMMAND} -E chdir <SOURCE_DIR> make -j 8
        INSTALL_COMMAND ${CMAKE_COMMAND} -E chdir <SOURCE_DIR> make install_sw
        BUILD_BYPRODUCTS "${_openssl_prefix}/lib/libssl.a" "${_openssl_prefix}/lib/libcrypto.a"
        UPDATE_COMMAND "")

    add_library(tinyrpc_openssl_static STATIC IMPORTED GLOBAL)
    set(_openssl_vendor_link_libs "${_openssl_prefix}/lib/libcrypto.a")
    if(CMAKE_DL_LIBS)
        list(APPEND _openssl_vendor_link_libs "${CMAKE_DL_LIBS}")
    endif()
    set_target_properties(tinyrpc_openssl_static PROPERTIES
        IMPORTED_LOCATION "${_openssl_prefix}/lib/libssl.a"
        INTERFACE_INCLUDE_DIRECTORIES "${_openssl_prefix}/include"
        INTERFACE_LINK_LIBRARIES "${_openssl_vendor_link_libs}")
    add_dependencies(tinyrpc_openssl_static tinyrpc_openssl_build)
    add_library(tinyrpc::openssl_static ALIAS tinyrpc_openssl_static)
    tinyrpc_record_vendor_archive(TINYRPC_OPENSSL_SSL_ARCHIVE "${_openssl_prefix}/lib/libssl.a")
    tinyrpc_record_vendor_archive(TINYRPC_OPENSSL_CRYPTO_ARCHIVE "${_openssl_prefix}/lib/libcrypto.a")
endfunction()

#Fetches mbedTLS and exposes tinyrpc::mbedtls_static.
#
#Upstream does have a CMake build, so this one is a normal fetch; only the shared library,
#the programs and the test suite are switched off. mbedTLS 3.x is pinned because 2.x cannot
#do TLS 1.3 at all, and a backend whose protocol floor depends on the host is exactly what
#the capability table exists to prevent.
function(tinyrpc_fetch_mbedtls)
    if(TARGET tinyrpc::mbedtls_static)
        return()
    endif()

    if(TINYRPC_DEPS_USE_SYSTEM)
        # `mbedtls/build_info.h` is a 3.x file and the one this backend includes, so asking
        # for it is both the lookup and the version check. It matters: distributions still
        # ship mbedTLS 2.28, whose headers would satisfy a plain `mbedtls/ssl.h` lookup and
        # then fail at compile time with a missing include nobody can trace back to the
        # dependency. 2.x cannot do TLS 1.3 at all, which is the same reason the fetch below
        # pins 3.x.
        find_path(TINYRPC_MBEDTLS_INCLUDE_DIR NAMES mbedtls/build_info.h)
        if(NOT TINYRPC_MBEDTLS_INCLUDE_DIR)
            message(FATAL_ERROR
                "TINYRPC_DEPS_USE_SYSTEM=ON found no mbedTLS 3.x headers (mbedtls/"
                "build_info.h). The backend needs 3.x for TLS 1.3; install a 3.x "
                "development package, build with -DTINYRPC_TLS_BACKENDS=openssl, or turn "
                "the switch off to fetch a pinned mbedTLS.")
        endif()

        find_package(MbedTLS CONFIG QUIET)
        if(TARGET MbedTLS::mbedtls AND TARGET MbedTLS::mbedx509 AND TARGET MbedTLS::mbedcrypto)
            # Three archives, one logical provider: the registry links a single name.
            add_library(tinyrpc_mbedtls_system INTERFACE)
            target_include_directories(tinyrpc_mbedtls_system INTERFACE
                "${TINYRPC_MBEDTLS_INCLUDE_DIR}")
            target_link_libraries(tinyrpc_mbedtls_system INTERFACE
                MbedTLS::mbedtls MbedTLS::mbedx509 MbedTLS::mbedcrypto)
            add_library(tinyrpc::mbedtls_static ALIAS tinyrpc_mbedtls_system)
            return()
        endif()
        find_library(TINYRPC_MBEDTLS_LIBRARY NAMES mbedtls)
        find_library(TINYRPC_MBEDX509_LIBRARY NAMES mbedx509)
        find_library(TINYRPC_MBEDCRYPTO_LIBRARY NAMES mbedcrypto)
        if(NOT TINYRPC_MBEDTLS_LIBRARY OR NOT TINYRPC_MBEDX509_LIBRARY
           OR NOT TINYRPC_MBEDCRYPTO_LIBRARY)
            message(FATAL_ERROR
                "TINYRPC_DEPS_USE_SYSTEM=ON could not find mbedTLS. Install the development "
                "package (Debian/Ubuntu: libmbedtls-dev) or turn the switch off to fetch it.")
        endif()
        add_library(tinyrpc_mbedtls_system INTERFACE)
        target_include_directories(tinyrpc_mbedtls_system INTERFACE "${TINYRPC_MBEDTLS_INCLUDE_DIR}")
        target_link_libraries(tinyrpc_mbedtls_system INTERFACE
            "${TINYRPC_MBEDTLS_LIBRARY}" "${TINYRPC_MBEDX509_LIBRARY}" "${TINYRPC_MBEDCRYPTO_LIBRARY}")
        add_library(tinyrpc::mbedtls_static ALIAS tinyrpc_mbedtls_system)
        return()
    endif()

    set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
    set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
    set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
    # mbedTLS installs its headers into a hardcoded `include/mbedtls` and `include/psa`, so
    # redirecting CMAKE_INSTALL_INCLUDEDIR — which is what keeps zstd out of a consumer's
    # include path — does nothing here. The two switches are the library's own answer: no
    # headers, and no package config or target export (that one already defaults to off
    # because this is a subproject). The archives are installed by absolute name below.
    set(INSTALL_MBEDTLS_HEADERS OFF CACHE BOOL "" FORCE)
    set(DISABLE_PACKAGE_CONFIG_AND_INSTALL ON CACHE BOOL "" FORCE)

    if(TINYRPC_MBEDTLS_SHA256 STREQUAL "")
        message(FATAL_ERROR "TINYRPC_MBEDTLS_SHA256 must be non-empty for reproducible builds")
    endif()
    FetchContent_Declare(
        mbedtls
        URL https://codeload.github.com/Mbed-TLS/mbedtls/tar.gz/refs/tags/v${TINYRPC_MBEDTLS_VERSION}
        URL_HASH SHA256=${TINYRPC_MBEDTLS_SHA256})
    tinyrpc_fetch_dependency(mbedtls)

    if(NOT TARGET mbedtls)
        message(FATAL_ERROR
            "mbedTLS was fetched but the static `mbedtls` target is missing: the TLS "
            "component needs USE_STATIC_MBEDTLS_LIBRARY=ON and USE_SHARED_MBEDTLS_LIBRARY=OFF.")
    endif()
    add_library(tinyrpc::mbedtls_static ALIAS mbedtls)
    tinyrpc_record_vendor_archive(TINYRPC_MBEDTLS_ARCHIVE "$<TARGET_FILE:mbedtls>")
    tinyrpc_record_vendor_archive(TINYRPC_MBEDX509_ARCHIVE "$<TARGET_FILE:mbedx509>")
    tinyrpc_record_vendor_archive(TINYRPC_MBEDCRYPTO_ARCHIVE "$<TARGET_FILE:mbedcrypto>")
endfunction()
