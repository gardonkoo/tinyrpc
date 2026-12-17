"""Conan 2 recipe for tinyrpc.

What is packaged: the `include/` tree, `libtinyrpc.a` (the compiled core), the CMake package
files the project installs (`tinyrpcConfig.cmake`, `tinyrpcConfigVersion.cmake`,
`tinyrpcTargets.cmake`, `tinyrpcVendored.cmake`), `LICENSE` and `THIRD_PARTY_NOTICES.md`
under `licenses/`, and the README and changelog. With `compression=True` and/or `tls=True`
it also carries the component archives and the third-party statics they were built
against, so a Conan consumer gets the same self-contained package a `cmake --install`
produces. What is never packaged: `idlc`, the tests, the benchmarks and the fuzz targets.

The header-only delivery mode is a build-from-source choice (`-DTINYRPC_HEADER_ONLY=ON`),
not a package shape: a package carries one binary, and which mode produced it would be a
second thing a consumer has to match against the rest of its build.

The components are off by default because they are what makes this package slow to build
(OpenSSL alone is a full configure-and-make) and because a consumer that only wants the
protocol should not pay for a TLS stack it never loads. `tls_backends` chooses how many
backends that build carries; both is the same default the CMake project uses.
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

    # The package is the header tree, the core archive and the CMake package files the
    # project already installs. Everything the configure step reads has to be exported, or
    # `conan create` configures a directory that is missing a file and fails with a CMake
    # error that says nothing about packaging. `src/` is exported because the core is
    # compiled now, not only because a build with `compression=True` or `tls=True` has
    # something to compile: the two `src/config/` units belong to the default package.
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
            match = re.search(rf"^#define TINYRPC_VERSION_{part} ([0-9]+)$", text, re.MULTILINE)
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
        if platform == "Macos":
            platform = "Darwin"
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
        # Nothing is collapsed any more. The package used to carry only headers when the
        # components were off, and a header has no ABI, so its id could collapse to the
        # version. The core is a compiled archive now, and an archive is exactly the kind of
        # binary a consumer must not mix across compilers or build types: an id without the
        # settings would hand a Debug GCC build to a Release Clang consumer and call it a
        # match.
        #
        # `self.info.options`, not `self.options`: Conan 2 forbids touching the recipe's own
        # options inside package_id(), because the id describes a binary that another
        # configuration may build. The options themselves are still part of the id, which is
        # what keeps a compression build from answering a request for the plain one.
        pass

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
        # The archive itself. Without this line CMakeDeps produces an imported target that
        # names no library, and the consumer's link fails on the first `tinyrpc::` symbol
        # while the recipe still looks correct.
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
            libs = ["tinyrpc_tls"]
            if self.options.tls_backends in ("both", "openssl"):
                libs += ["tinyrpc_tls_openssl", "ssl", "crypto"]
                if self.settings.os == "Linux":
                    tls.system_libs = ["dl"]
            if self.options.tls_backends in ("both", "mbedtls"):
                libs += ["tinyrpc_tls_mbedtls", "mbedtls", "mbedx509", "mbedcrypto"]
            tls.libs = libs
