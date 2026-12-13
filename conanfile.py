"""Conan 2 recipe for the header-only core.

What is packaged: the `include/` tree, the CMake package files the project installs
(`tinyrpcConfig.cmake`, `tinyrpcConfigVersion.cmake`, `tinyrpcTargets.cmake`), the
license and the changelog. What is not packaged: payload compression (zstd, zlib, lz4),
TLS (OpenSSL, mbedTLS), `idlc`, the tests, the benchmarks and the fuzz targets.

That is a deliberate boundary, not an oversight. Compression and TLS pull static
archives the project builds from pinned upstream sources through its own CMake
(FetchContent and an ExternalProject around `perl Configure`), and there is no CMake
path that would let a Conan-provided zlib or OpenSSL take their place — well, TLS has
one (`TINYRPC_TLS_USE_SYSTEM`, static archives only), but a package that depends on
where libssl.a happens to sit on the host is not a package. Until those options are
wired to a saner dependency story, a consumer that wants them builds from the tag,
which docs/release_policy.md says out loud. `tinyrpc/0.9.0` on Conan is the core.
"""

import os
import re

from conan import ConanFile
from conan.errors import ConanInvalidConfiguration
from conan.tools.cmake import CMake, CMakeToolchain, cmake_layout
from conan.tools.files import copy, load

required_conan_version = ">=2.0"


class TinyrpcConan(ConanFile):
    name = "tinyrpc"
    description = "Lightweight header-only C++17 RPC framework"
    license = "MIT"
    url = "https://github.com/gardonkoo/tinyrpc"
    homepage = "https://github.com/gardonkoo/tinyrpc"
    topics = ("rpc", "header-only", "cpp17", "epoll", "protobuf-free")
    package_type = "header-library"
    settings = "os", "arch", "compiler", "build_type"

    # The package is the header tree plus the CMake package files the project already
    # installs. Everything the configure step reads has to be exported, or `conan create`
    # configures a directory that is missing a file and fails with a CMake error that
    # says nothing about packaging. `src/` is not here on purpose: every translation unit
    # in it belongs to TLS or compression, and both are switched off two methods below.
    exports_sources = (
        "CMakeLists.txt",
        "cmake/*",
        "include/*",
        "LICENSE",
        "README.md",
        "CHANGELOG.md",
        "THIRD_PARTY_NOTICES.md",
        "proj.rules",
        "docs/*",
    )
    no_copy_source = True

    def set_version(self):
        # The version is written once, in the header, and this reads it from there. A
        # recipe with its own copy of the number is a second place to forget.
        header = os.path.join(self.recipe_folder, "include", "tinyrpc", "version.hpp")
        text = load(self, header)
        parts = {}
        for part in ("MAJOR", "MINOR", "PATCH"):
            match = re.search(rf"^#define TINYRPC_VERSION_{part} ([0-9]+)$", text, re.MULTILINE)
            if not match:
                raise ConanInvalidConfiguration(
                    f"{header} does not define TINYRPC_VERSION_{part} as a plain number"
                )
            parts[part] = match.group(1)
        self.version = f"{parts['MAJOR']}.{parts['MINOR']}.{parts['PATCH']}"

    def validate(self):
        # The reactor is epoll and the sockets are POSIX. Shipping a package for a
        # platform it cannot build on would only move the failure to the consumer.
        if self.settings.os != "Linux":
            raise ConanInvalidConfiguration(
                "tinyrpc targets Linux (epoll, POSIX sockets); there is no build for "
                f"{self.settings.os}"
            )

    def layout(self):
        cmake_layout(self)

    def generate(self):
        toolchain = CMakeToolchain(self)
        # Tests, benchmarks, fuzz targets and the IDL compiler are not part of a package:
        # they pull gtest, google-benchmark, honggfuzz and a code generator into a consumer's
        # build graph, and none of them is a header.
        toolchain.variables["TINYRPC_BUILD_TESTS"] = False
        toolchain.variables["TINYRPC_BUILD_BENCHMARK"] = False
        toolchain.variables["TINYRPC_BUILD_FUZZ"] = False
        toolchain.variables["TINYRPC_BUILD_IDLC"] = False
        # Compression and TLS are not packaged, and the reason is in the recipe docstring.
        # Turning them off here is what keeps `conan create` from reaching for zstd, zlib,
        # lz4, OpenSSL and mbedTLS sources over the network.
        toolchain.variables["TINYRPC_ENABLE_COMPRESSION"] = False
        toolchain.variables["TINYRPC_ENABLE_TLS"] = False
        # Pinned so the installed CMake config lands in `lib/cmake/tinyrpc` on every
        # distribution. GNUInstallDirs picks `lib64` on some of them, and a package whose
        # layout depends on the host is a package a consumer has to guess at.
        toolchain.variables["CMAKE_INSTALL_LIBDIR"] = "lib"
        toolchain.generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        # The core library is an INTERFACE target, so this builds nothing. It stays
        # because `conan create` should exercise the same configure step a consumer's
        # CMake will, and a configure failure is worth catching here rather than there.
        cmake.build()

    def package(self):
        copy(
            self,
            "LICENSE",
            src=self.source_folder,
            dst=os.path.join(self.package_folder, "licenses"),
        )
        cmake = CMake(self)
        # The project's own install rules produce the header tree, tinyrpcConfig.cmake and
        # tinyrpcConfigVersion.cmake. Using them instead of a copy(self, "include/*") keeps
        # a CMake consumer and a Conan consumer of the same release on the same files.
        cmake.install()
        copy(self, "README.md", src=self.source_folder, dst=self.package_folder)
        copy(self, "CHANGELOG.md", src=self.source_folder, dst=self.package_folder)
        copy(self, "THIRD_PARTY_NOTICES.md", src=self.source_folder, dst=self.package_folder)

    def package_id(self):
        # Header-only: there is no binary whose ABI could depend on the settings. The
        # platform check in validate() is the only setting that matters, and it fails the
        # build rather than producing a package.
        self.info.clear()

    def package_info(self):
        self.cpp_info.set_property("cmake_file_name", "tinyrpc")
        self.cpp_info.set_property("cmake_target_name", "tinyrpc::tinyrpc")
        self.cpp_info.set_property("pkg_config_name", "tinyrpc")
        self.cpp_info.bindirs = []
        self.cpp_info.libdirs = []
        # The header-only core still needs a thread: the async logger, the thread pool and
        # the reactor wakeup all create one, and the imported CMake target in the project
        # links Threads::Threads for the same reason. CMakeDeps expresses that with
        # find_dependency, and a plain -pthread is what a consumer outside CMake needs.
        self.cpp_info.system_libs = ["pthread"]
