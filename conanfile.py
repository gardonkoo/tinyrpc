"""Conan 2 recipe for tinyrpc.

What is packaged: the `include/` tree, the CMake package files the project installs
(`tinyrpcConfig.cmake`, `tinyrpcConfigVersion.cmake`, `tinyrpcTargets.cmake`,
`tinyrpcVendored.cmake`), the license and the changelog. With `compression=True` and/or
`tls=True` it also carries the component archives and the third-party statics they were
built against, so a Conan consumer gets the same self-contained package a `cmake --install`
produces. What is never packaged: `idlc`, the tests, the benchmarks and the fuzz targets.

The components are off by default because they are what makes this package slow to build
(OpenSSL alone is a full configure-and-make) and because a consumer that only wants the
protocol should not pay for a TLS stack it never loads. `tls_backends` chooses how many
backends that build carries; both is the same default the CMake project uses.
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
    # static-library, not header-library, because the optional components put archives in
    # the package. The package_id below is what makes the header-only configuration collapse
    # back to a settings-free id, so the default package stays one package per version.
    package_type = "static-library"
    settings = "os", "arch", "compiler", "build_type"
    options = {
        "compression": [True, False],
        "tls": [True, False],
        "tls_backends": ["both", "openssl", "mbedtls"],
    }
    default_options = {
        "compression": False,
        "tls": False,
        "tls_backends": "both",
    }

    # The package is the header tree plus the CMake package files the project already
    # installs. Everything the configure step reads has to be exported, or `conan create`
    # configures a directory that is missing a file and fails with a CMake error that
    # says nothing about packaging. `src/` is not here on purpose: every translation unit
    # in it belongs to TLS or compression, and both are switched off two methods below.
    exports_sources = (
        "CMakeLists.txt",
        "cmake/*",
        "include/*",
        # Only the components compile these; `src/` is exported because a build with
        # `compression=True` or `tls=True` has nothing to compile without it.
        "src/*",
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
        # The components are options rather than fixed choices: a consumer that wants them
        # asks for them, and the recipe then builds and packages the archives the same way
        # a `cmake --install` would.
        toolchain.variables["TINYRPC_ENABLE_COMPRESSION"] = bool(self.options.compression)
        toolchain.variables["TINYRPC_ENABLE_TLS"] = bool(self.options.tls)
        toolchain.variables["TINYRPC_TLS_BACKENDS"] = str(self.options.tls_backends)
        # Pinned so the installed CMake config lands in `lib/cmake/tinyrpc` on every
        # distribution. GNUInstallDirs picks `lib64` on some of them, and a package whose
        # layout depends on the host is a package a consumer has to guess at.
        toolchain.variables["CMAKE_INSTALL_LIBDIR"] = "lib"
        toolchain.generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        # With the components off the core is an INTERFACE target, so this builds nothing;
        # with either on it compiles those archives. It stays unconditional because
        # `conan create` should exercise the same configure step a consumer's CMake will.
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
        # A package that carries only headers has no binary whose ABI could depend on the
        # settings, so its id collapses to the version (plus the options, which are part of
        # the id anyway). With a component on there really are archives, and then the
        # compiler and build type are exactly what a consumer must not mix.
        #
        # `self.info.options`, not `self.options`: Conan 2 forbids touching the recipe's own
        # options inside package_id(), because the id describes a binary that another
        # configuration may build.
        if str(self.info.options.compression) == "False" and str(self.info.options.tls) == "False":
            self.info.clear()

    def package_info(self):
        self.cpp_info.set_property("cmake_file_name", "tinyrpc")
        self.cpp_info.set_property("pkg_config_name", "tinyrpc")
        self.cpp_info.bindirs = []
        # Components, not one lumped target: a consumer that links tinyrpc::tinyrpc must not
        # silently inherit a TLS stack, and one that links tinyrpc::tls must get the archives
        # it asked for. CMakeDeps turns these into the same names the project's own
        # tinyrpcConfig.cmake defines.
        core = self.cpp_info.components["core"]
        core.set_property("cmake_target_name", "tinyrpc::tinyrpc")
        # The header-only core still needs a thread: the async logger, the thread pool and
        # the reactor wakeup all create one, and the imported CMake target in the project
        # links Threads::Threads for the same reason. CMakeDeps expresses that with
        # find_dependency, and a plain -pthread is what a consumer outside CMake needs.
        core.system_libs = ["pthread"]

        if self.options.compression:
            compress = self.cpp_info.components["compress"]
            compress.set_property("cmake_target_name", "tinyrpc::compress")
            compress.requires = ["core"]
            # The vendored archives travel inside the package, next to the component's own
            # archive rather than in `lib/`: they are named `libzstd.a` and friends, and a
            # package that put them in the default libdir would hand a `-lzstd` to every
            # consumer of the prefix. `libdirs` therefore has to name both directories.
            compress.libdirs = ["lib", "lib/tinyrpc/vendor"]
            compress.libs = ["tinyrpc_compress", "zstd", "z", "lz4"]

        if self.options.tls:
            tls = self.cpp_info.components["tls"]
            tls.set_property("cmake_target_name", "tinyrpc::tls")
            tls.requires = ["core"]
            tls.libdirs = ["lib", "lib/tinyrpc/vendor"]
            libs = ["tinyrpc_tls"]
            if self.options.tls_backends in ("both", "openssl"):
                libs += ["tinyrpc_tls_openssl", "ssl", "crypto"]
                tls.system_libs = ["dl"]
            if self.options.tls_backends in ("both", "mbedtls"):
                libs += ["tinyrpc_tls_mbedtls", "mbedtls", "mbedx509", "mbedcrypto"]
            tls.libs = libs
