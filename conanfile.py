import os
import re

from conan import ConanFile
from conan.tools.cmake import CMake, CMakeToolchain, cmake_layout
from conan.tools.files import load


class RapidprotoConan(ConanFile):
    name = "rapidproto"
    # A code-generator tool and nothing else: generated code is self-contained, since rapidprotoc
    # writes its own copy of the std-only runtime headers beside its output. A consumer never links
    # or `requires` a runtime package; it only `tool_requires` the generator and calls
    # rapidproto_generate() at build time. That holds when cross-compiling too: the tool runs on the
    # build host, and its output is portable.
    package_type = "application"
    license = "Apache-2.0"
    homepage = "https://github.com/VeaaC/rapidproto"
    url = "https://github.com/VeaaC/rapidproto"
    description = (
        "Generates fast Protobuf decoders for C++ from .proto schemas. The generated code needs "
        "only the standard library and RapidProto's header-only runtime."
    )
    topics = ("protobuf", "protocol-buffers", "code-generator", "decoder", "cpp17", "header-only")

    settings = "os", "arch", "compiler", "build_type"
    # No options: the runtime is header-only and the generator is a standalone executable, so there
    # is nothing to build shared and no fPIC to set.

    # The generator's build inputs only; tests/, examples/ and docs/ aren't needed to build and
    # install rapidprotoc with RAPIDPROTO_BUILD_TESTS=OFF. The vendored wellknown/*.proto sources
    # aren't exported either: the build compiles their committed embedded form,
    # src/wellknown_generated.cpp, and nothing in the build runs embed_wellknown.py.
    exports_sources = (
        "CMakeLists.txt",
        "cmake/*",
        "src/*",
        "include/*",
        "LICENSE",
        "NOTICE",
        "THIRD_PARTY_NOTICES.md",
    )

    def set_version(self):
        # The version comes from project(rapidproto VERSION x.y.z) in CMakeLists.txt, so the recipe
        # can't drift from the library.
        text = load(self, os.path.join(self.recipe_folder, "CMakeLists.txt"))
        match = re.search(r"project\(rapidproto\s+VERSION\s+([0-9]+\.[0-9]+\.[0-9]+)", text)
        if not match:
            raise Exception("conanfile: could not read project(VERSION) from CMakeLists.txt")
        self.version = match.group(1)

    def layout(self):
        cmake_layout(self)

    def generate(self):
        tc = CMakeToolchain(self)
        tc.cache_variables["RAPIDPROTO_INSTALL"] = True
        tc.cache_variables["RAPIDPROTO_BUILD_TESTS"] = False
        tc.generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build(target="rapidprotoc")

    def package(self):
        cmake = CMake(self)
        cmake.install()

    def package_info(self):
        # Use the library's own installed CMake package (rapidprotoConfig.cmake, the imported
        # rapidproto::rapidprotoc target and the rapidproto_generate() helper). A config that
        # CMakeDeps generated would define neither the executable target nor the helper;
        # cmake_find_mode=none turns it off, and the config directory on the build path makes the
        # consumer's find_package(rapidproto) find the installed one.
        self.cpp_info.set_property("cmake_find_mode", "none")
        self.cpp_info.builddirs = [os.path.join("lib", "cmake", "rapidproto")]
        self.cpp_info.includedirs = ["include"]
        self.cpp_info.bindirs = ["bin"]
        self.cpp_info.libdirs = []  # header-only runtime; the executable is the only binary
