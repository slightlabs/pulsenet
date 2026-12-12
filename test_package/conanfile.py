"""Builds a small Make-based consumer to prove the package links (BP-09).
Works with Conan 1.x (1.60 or later) and Conan 2."""
import os

from conan import ConanFile
from conan.tools.build import can_run
from conan.tools.gnu import Autotools, AutotoolsDeps, AutotoolsToolchain
from conan.tools.layout import basic_layout


class PulseTestConan(ConanFile):
    settings = "os", "arch", "compiler", "build_type"
    test_type = "explicit"

    @property
    def _settings_build(self):
        return getattr(self, "settings_build", self.settings)

    def requirements(self):
        self.requires(self.tested_reference_str)

    def build_requirements(self):
        if self._settings_build.os == "Windows":
            self.win_bash = True
            if not self.conf.get("tools.microsoft.bash:path", check_type=str):
                self.tool_requires("msys2/cci.latest")

    def layout(self):
        basic_layout(self)

    def generate(self):
        AutotoolsToolchain(self).generate()
        AutotoolsDeps(self).generate()

    def build(self):
        compiler = str(self.settings.compiler)
        toolchain = "msvc" if compiler in ("msvc", "Visual Studio") else "gnu"
        src = self.source_folder.replace("\\", "/")
        Autotools(self).make(args=["-f", src + "/Makefile", "SRCDIR=" + src, "TOOLCHAIN=" + toolchain])

    def test(self):
        if can_run(self):
            self.run(os.path.join(self.build_folder, "test_package"), env="conanrun")
