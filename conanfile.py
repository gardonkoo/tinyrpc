"""Conan 2 recipe for tinyrpc.

What is packaged: the `include/` tree, the CMake package files the project installs
(`tinyrpcConfig.cmake`, `tinyrpcConfigVersion.cmake`, `tinyrpcTargets.cmake`,
`tinyrpcVendored.cmake`), `LICENSE` and `THIRD_PARTY_NOTICES.md` under `licenses/`, and
the README and changelog. With `header-only=False` the package also carries
`libtinyrpc.a`; with `header-only=True` it carries only headers and package metadata for
the core. With `compression=True` and/or `tls=True` it carries the component archives and
the third-party statics they were built against, so a Conan consumer gets the same
self-contained package a `cmake --install` produces. What is never packaged: `idlc`, the
tests, the benchmarks and the fuzz targets.

The package exposes all eight combinations of `header-only`, `compression` and `tls`.
Compression and TLS are on by default, matching the CMake build, and the TLS component
always carries both OpenSSL and mbedTLS: callers choose which provider to use at runtime
with `TINYRPC_TLS_PROVIDER`. The header-only option only turns the core into an INTERFACE
package; compression and TLS still remain independently selectable.
"""

import json
import os
import re

from conan import ConanFile
from conan.errors import ConanInvalidConfiguration
from conan.tools.cmake import CMake, CMakeToolchain, cmake_layout
from conan.tools.files import copy, load

required_conan_version = ">=2.0"


class TinyrpcConan(ConanFile):
    name = "tinyrpc"
    description = "Lightweight C++17 RPC framework with a compiled core and a header-only switch"
    license = "MIT"
    url = "https://github.com/gardonkoo/tinyrpc"
    homepage = "https://github.com/gardonkoo/tinyrpc"
    topics = ("rpc", "cpp17", "epoll", "kqueue", "protobuf-free")
    # static-library, not header-library, because the optional components can put archives
    # in the package. package_id() makes a pure header-only package independent of the
    # consumer ABI, while component archives keep their settings.
    package_type = "static-library"
    settings = "os", "arch", "compiler", "build_type"
    options = {
        "header-only": [True, False],
        "compression": [True, False],
        "tls": [True, False],
    }
    default_options = {
        "header-only": False,
        "compression": True,
        "tls": True,
    }

    # The package is the header tree, the optional core archive, the optional component
    # archives and the CMake package files the project already installs. Everything the
    # configure step reads has to be exported, or `conan create` configures a directory
    # that is missing a file and fails with a CMake error that says nothing about
    # packaging. `src/` is exported because the core is compiled when header-only is off,
    # not only because a build with `compression=True` or `tls=True` has something to
    # compile: the two `src/config/` units belong to the default package.
    # validate() runs against the exported recipe folder before source() materializes
    # exports_sources, so the support matrix must also be exported with the recipe itself.
    exports = "cmake/support_matrix.json"
    exports_sources = (
        "CMakeLists.txt",
        "cmake/*",
        "include/*",
        "src/*",
        "src/config/*",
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
            match = re.search(rf"^#define TINYRPC_VERSION_{part} ([0-9]+)[ \t]*\r?$", text, re.MULTILINE)
            if not match:
                raise ConanInvalidConfiguration(
                    f"{header} does not define TINYRPC_VERSION_{part} as a plain number"
                )
            parts[part] = match.group(1)
        self.version = f"{parts['MAJOR']}.{parts['MINOR']}.{parts['PATCH']}"

    def validate(self):
        # cmake/support_matrix.json is the single declaration of platform and feature
        # support used by CMake, this recipe and the metadata check script.  Keeping the
        # recipe on that table prevents a Conan binary that disagrees with what the CMake
        # build would accept for the same target.
        candidates = (
            os.path.join(self.recipe_folder, "cmake", "support_matrix.json"),
            os.path.join(self.recipe_folder, "support_matrix.json"),
        )
        matrix_path = next((path for path in candidates if os.path.isfile(path)), candidates[0])
        matrix = json.loads(load(self, matrix_path))
        platform = str(self.settings.os)
        # Conan spells two platforms differently from cmake/support_matrix.json.
        platform = {"Macos": "Darwin", "Cygwin": "CYGWIN"}.get(platform, platform)
        rules = matrix.get("platforms", {}).get(platform)
        if not rules or not rules.get("core", False):
            raise ConanInvalidConfiguration(
                f"tinyrpc does not support platform {self.settings.os}; "
                "see cmake/support_matrix.json"
            )
        for option, feature in (("compression", "compression"), ("tls", "tls")):
            if getattr(self.options, option) and not rules.get(feature, False):
                raise ConanInvalidConfiguration(
                    f"the {feature} component is not supported on {self.settings.os}; "
                    "disable it for this platform (see cmake/support_matrix.json)"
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
        toolchain.variables["TINYRPC_HEADER_ONLY"] = bool(
            self.options.get_safe("header-only")
        )
        toolchain.variables["TINYRPC_ENABLE_COMPRESSION"] = bool(self.options.compression)
        toolchain.variables["TINYRPC_ENABLE_TLS"] = bool(self.options.tls)
        # Pinned so the installed CMake config lands in `lib/cmake/tinyrpc` on every
        # distribution. GNUInstallDirs picks `lib64` on some of them, and a package whose
        # layout depends on the host is a package a consumer has to guess at.
        toolchain.variables["CMAKE_INSTALL_LIBDIR"] = "lib"
        toolchain.generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        # Unconditional, and now it builds the core archive even with every component off:
        # the default package carries `libtinyrpc.a`, so a recipe that skipped this would
        # install a package whose target names an archive that was never compiled.
        cmake.build()

    def package(self):
        licenses = os.path.join(self.package_folder, "licenses")
        copy(self, "LICENSE", src=self.source_folder, dst=licenses)
        copy(self, "THIRD_PARTY_NOTICES.md", src=self.source_folder, dst=licenses)
        cmake = CMake(self)
        # The project's own install rules produce the header tree, the CMake package files
        # and the share/doc/tinyrpc copies of LICENSE and THIRD_PARTY_NOTICES.md. Using them
        # instead of a copy(self, "include/*") keeps a CMake consumer and a Conan consumer of
        # the same release on the same files.
        cmake.install()
        copy(self, "README.md", src=self.source_folder, dst=self.package_folder)
        copy(self, "CHANGELOG.md", src=self.source_folder, dst=self.package_folder)

    def package_id(self):
        # A pure header-only package has no compiled archive at all, so compiler, build
        # type and platform settings cannot change its bytes and must not split the cache.
        # The options stay part of the id: a header-only build is still a different package
        # from one that ships libtinyrpc.a, and enabling compression or TLS adds component
        # archives that remain ABI-sensitive.
        header_only = bool(self.info.options.get_safe("header-only"))
        if header_only and not self.info.options.compression and not self.info.options.tls:
            self.info.settings.clear()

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
        # Without the archive line CMakeDeps produces an imported target that names no
        # library, and the consumer's link fails on the first `tinyrpc::` symbol. A pure
        # header-only core has no archive; its imported target must carry the same inline
        # definition the installed CMake INTERFACE target exports.
        if self.options.get_safe("header-only"):
            core.libs = []
            core.defines = ["TINYRPC_HEADER_ONLY=1"]
        else:
            core.libs = ["tinyrpc"]
        # The compiled core still needs a thread: the async logger, the thread pool and
        # the reactor wakeup all create one, and the imported CMake target in the project
        # links Threads::Threads for the same reason. CMakeDeps expresses that with
        # find_dependency, and a plain -pthread is what a consumer outside CMake needs.
        # Windows threads are part of the CRT, while Winsock needs ws2_32 linked.
        if self.settings.os == "Windows":
            core.system_libs = ["ws2_32"]
        else:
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
            tls.libs = [
                "tinyrpc_tls",
                "tinyrpc_tls_openssl",
                "ssl",
                "crypto",
                "tinyrpc_tls_mbedtls",
                "mbedtls",
                "mbedx509",
                "mbedcrypto",
            ]
            # These mirror the bundled link interface in tinyrpcVendored.cmake.in.
            # CMakeDeps builds its imported targets from package_info(), not from the
            # installed CMake export files, so static OpenSSL/mbedTLS dependencies must be
            # repeated here or consumers fail at link time.
            if self.settings.os == "Windows":
                tls.system_libs = [
                    "ws2_32",
                    "crypt32",
                    "bcrypt",
                    "advapi32",
                    "user32",
                    "gdi32",
                ]
            elif str(self.settings.os) == "Cygwin":
                tls.system_libs = ["ws2_32", "crypt32", "bcrypt"]
            elif self.settings.os == "Linux":
                tls.system_libs = ["dl"]
            elif str(self.settings.os) == "SunOS":
                tls.system_libs = ["dl", "socket", "nsl"]
