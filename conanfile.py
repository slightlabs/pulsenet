"""Conan recipe for Pulse (BP-08 .. BP-10).

One recipe for Conan 1.x (1.60 or later) and Conan 2: it uses only the
`conan.tools` API that both versions share. The build itself is the
project Makefile; Conan supplies compiler flags and dependency paths
through the standard CXXFLAGS / CPPFLAGS / LDFLAGS / LIBS variables.
"""
import os
import re

from conan import ConanFile
from conan.errors import ConanInvalidConfiguration
from conan.tools.build import can_run, check_min_cppstd
from conan.tools.files import copy, load
from conan.tools.gnu import Autotools, AutotoolsDeps, AutotoolsToolchain
from conan.tools.layout import basic_layout

required_conan_version = ">=1.60.0"


class PulseConan(ConanFile):
    name = "pulsenet"
    description = "High-performance cross-platform C++ networking library"
    license = "MIT"
    topics = ("networking", "tcp", "udp", "multicast", "event-loop")
    package_type = "library"
    settings = "os", "arch", "compiler", "build_type"
    options = {"shared": [True, False], "fPIC": [True, False]}
    default_options = {"shared": False, "fPIC": True}
    exports_sources = (
        "Makefile", "mk/*", "include/*", "src/*", "tests/*", "examples/*", "bench/*", "pulsenet.pc.in",
    )

    @property
    def _settings_build(self):
        return getattr(self, "settings_build", self.settings)

    @property
    def _toolchain(self):
        compiler = str(self.settings.compiler)
        if compiler in ("msvc", "Visual Studio"):
            return "msvc"
        if compiler in ("clang", "apple-clang"):
            return "clang"
        if compiler == "gcc":
            return "gcc"
        raise ConanInvalidConfiguration("Unsupported compiler: {}".format(compiler))

    @property
    def _cxxstd(self):
        cppstd = str(self.settings.get_safe("compiler.cppstd") or "11")
        gnu = cppstd.startswith("gnu")
        number = cppstd[3:] if gnu else cppstd
        number = {"98": "11", "0x": "11", "1y": "14", "1z": "17", "2a": "20", "23": "20", "2b": "20"}.get(number, number)
        return "{}{}".format("gnu++" if gnu else "c++", number)

    @property
    def _build_dir(self):
        return os.path.join(self.build_folder, "out").replace("\\", "/")

    def set_version(self):
        header = load(self, os.path.join(self.recipe_folder, "include", "pulsenet", "version.h"))
        self.version = re.search(r'PULSE_VERSION_STRING "([^"]+)"', header).group(1)

    def config_options(self):
        if self.settings.os == "Windows":
            del self.options.fPIC

    def configure(self):
        if self.options.shared:
            self.options.rm_safe("fPIC")

    def layout(self):
        basic_layout(self, src_folder=".")

    def validate(self):
        if self.settings.get_safe("compiler.cppstd"):
            check_min_cppstd(self, 11)

    def build_requirements(self):
        self.test_requires("doctest/2.4.11")
        if self._settings_build.os == "Windows":
            self.win_bash = True
            if not self.conf.get("tools.microsoft.bash:path", check_type=str):
                self.tool_requires("msys2/cci.latest")

    def generate(self):
        tc = AutotoolsToolchain(self)
        env = tc.environment()
        # AutotoolsDeps covers host requirements only, so hand the test
        # framework's header folder to the Makefile directly.
        for require, dep in self.dependencies.items():
            if dep.ref.name == "doctest":
                env.define("DOCTEST_INCLUDE", dep.cpp_info.includedirs[0].replace("\\", "/"))
        tc.generate(env)
        AutotoolsDeps(self).generate()

    def _make(self, target):
        build = "debug" if str(self.settings.build_type) == "Debug" else "release"
        fpic = "1" if self.options.get_safe("fPIC", False) else "0"
        args = [
            "-C", self.source_folder.replace("\\", "/"),
            "TOOLCHAIN=" + self._toolchain,
            "CXXSTD=" + self._cxxstd,
            "BUILD=" + build,
            "FPIC=" + fpic,
            "BUILDDIR=" + self._build_dir,
        ]
        Autotools(self).make(target=target, args=args)

    def build(self):
        self._make("shared" if self.options.shared else "static")
        if can_run(self) and not self.conf.get("tools.build:skip_test", default=False):
            self._make("test")

    def package(self):
        copy(self, "*.h", src=os.path.join(self.source_folder, "include"),
             dst=os.path.join(self.package_folder, "include"))
        libdir = os.path.join(self._build_dir, "lib")
        dst_lib = os.path.join(self.package_folder, "lib")
        if self.options.shared:
            for pattern in ("*.so*", "*.dylib", "*.dll.a", "pulsenet.lib"):
                copy(self, pattern, src=libdir, dst=dst_lib)
            copy(self, "*.dll", src=libdir, dst=os.path.join(self.package_folder, "bin"))
        else:
            for pattern in ("libpulsenet.a", "pulsenet_static.lib"):
                copy(self, pattern, src=libdir, dst=dst_lib)

    def package_info(self):
        self.cpp_info.set_property("pkg_config_name", "pulsenet")
        if self._toolchain == "msvc" and not self.options.shared:
            self.cpp_info.libs = ["pulsenet_static"]
        else:
            self.cpp_info.libs = ["pulsenet"]
        if not self.options.shared:
            self.cpp_info.defines = ["PULSE_STATIC"]
        if self.settings.os in ("Linux", "FreeBSD"):
            self.cpp_info.system_libs = ["pthread"]
        elif self.settings.os == "Windows":
            self.cpp_info.system_libs = ["ws2_32", "ntdll", "iphlpapi"]
