# This port lives inside the project it packages: `vcpkg install tinyrpc --overlay-ports=vcpkg/ports`
# builds the checkout it is in, not a release archive.
#
# A vcpkg_from_github() call would need a tag and a SHA512 that only exist once a release is
# cut, and a portfile pinned to an unpublished tag cannot be installed at all. When the first
# tag lands, swapping this block for vcpkg_from_github() plus the archive's SHA512 is the
# whole change.
set(SOURCE_PATH "${CURRENT_PORT_DIR}/../../..")

# No VCPKG_BUILD_TYPE trimming and no dynamic/static split: the components are static
# archives by design (each hides its library behind an internal C entry point), so the
# triplet's linkage decides only what vcpkg expects to find, not what this builds.
if("header-only" IN_LIST FEATURES)
    set(TINYRPC_HEADER_ONLY ON)
else()
    set(TINYRPC_HEADER_ONLY OFF)
endif()

if("compression" IN_LIST FEATURES)
    set(TINYRPC_ENABLE_COMPRESSION ON)
else()
    set(TINYRPC_ENABLE_COMPRESSION OFF)
endif()

if("tls" IN_LIST FEATURES)
    set(TINYRPC_ENABLE_TLS ON)
else()
    set(TINYRPC_ENABLE_TLS OFF)
endif()

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
    OPTIONS
        -DTINYRPC_BUILD_TESTS=OFF
        -DTINYRPC_BUILD_BENCHMARK=OFF
        -DTINYRPC_BUILD_FUZZ=OFF
        -DTINYRPC_BUILD_IDLC=OFF
        # The switch that makes this a vcpkg package rather than a source build: the
        # features bring zlib/zstd/lz4/openssl/mbedtls as dependencies, and the project
        # links those instead of fetching its own copies.
        -DTINYRPC_DEPS_USE_SYSTEM=ON
        -DTINYRPC_HEADER_ONLY=${TINYRPC_HEADER_ONLY}
        -DTINYRPC_ENABLE_COMPRESSION=${TINYRPC_ENABLE_COMPRESSION}
        -DTINYRPC_ENABLE_TLS=${TINYRPC_ENABLE_TLS}
    MAYBE_UNUSED_VARIABLES
        TINYRPC_BUILD_TESTS
)

vcpkg_cmake_install()
vcpkg_cmake_config_fixup(PACKAGE_NAME tinyrpc CONFIG_PATH lib/cmake/tinyrpc)

# Headers are shared between configurations, and the package installs no docs or manuals.
file(REMOVE_RECURSE
    "${CURRENT_PACKAGES_DIR}/debug/include"
    "${CURRENT_PACKAGES_DIR}/debug/share"
)

# Keep the project license and the complete third-party notices together in vcpkg's
# readable copyright file.
vcpkg_install_copyright(FILE_LIST
    "${SOURCE_PATH}/LICENSE"
    "${SOURCE_PATH}/THIRD_PARTY_NOTICES.md"
)
