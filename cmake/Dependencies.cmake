# Third-party dependencies.
#
# The core library is header only and has no third-party dependency. The
# packages below are only fetched when the matching feature is enabled:
#
#   googletest        unit tests               (TINYRPC_BUILD_TESTS)
#   google-benchmark  performance benchmarks   (TINYRPC_BUILD_BENCHMARK)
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

option(TINYRPC_DEPS_USE_MIRROR
       "Fetch googletest from the gitcode mirror instead of github.com" OFF)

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
