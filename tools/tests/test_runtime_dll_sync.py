import os
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import build
from tools.test_runtime_dlls import sync_test_runtime_dlls


class RuntimeDllSyncTests(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        self.tests, self.ffmpeg, self.toolchain = root / "tests", root / "ffmpeg", root / "bin"
        for directory in (self.tests, self.ffmpeg, self.toolchain):
            directory.mkdir()
        self.exe = self.write(self.tests, "unit_tests.exe")
        self.imports = {}

    def write(self, directory: Path, name: str, content: str = "x") -> Path:
        path = directory / name
        path.write_text(content, encoding="utf-8")
        return path

    def sync(self, source_built=()):
        return sync_test_runtime_dlls(str(self.exe), str(self.ffmpeg), str(self.toolchain), source_built,
                                      lambda binary: self.imports.get(Path(binary).name.lower(), ()))

    def dlls(self) -> set:
        return {path.name for path in self.tests.glob("*.dll")}

    def test_copies_the_import_closure_and_the_ffmpeg_runtime_only(self) -> None:
        for name in ("libgtest.dll", "libc++.dll", "libz.dll", "libLLVM.dll"):
            self.write(self.toolchain, name)
        self.write(self.ffmpeg, "avcodec-ce-63.dll")
        self.write(self.ffmpeg, "avdevice-ce-63.dll")  # loaded at run time only
        self.imports = {
            "unit_tests.exe": ["LIBGTEST.dll", "avcodec-ce-63.dll", "KERNEL32.dll"],
            "libgtest.dll": ["libc++.dll"],
            "avcodec-ce-63.dll": ["libz.dll"],
        }

        result = self.sync()

        expected = {"libgtest.dll", "libc++.dll", "libz.dll", "avcodec-ce-63.dll", "avdevice-ce-63.dll"}
        self.assertEqual(self.dlls(), expected)
        self.assertEqual(set(result.copied), expected)
        self.assertEqual(self.sync().copied, [], "current copies are left alone")

    def test_removes_stale_dlls_and_nothing_else(self) -> None:
        self.write(self.toolchain, "libgtest.dll")
        self.write(self.toolchain, "unused.dll")
        self.write(self.tests, "unused.dll")
        self.write(self.tests, "avcodec-62.dll")  # no source anywhere any more
        self.write(self.tests, "notes.txt")
        (self.tests / "flow").mkdir()
        self.write(self.tests / "flow", "fake.dll")
        self.imports = {"unit_tests.exe": ["libgtest.dll"]}

        result = self.sync()

        self.assertEqual(self.dlls(), {"libgtest.dll"})
        self.assertEqual(sorted(result.removed), ["avcodec-62.dll", "unused.dll"])
        self.assertTrue((self.tests / "notes.txt").exists())
        self.assertTrue((self.tests / "flow" / "fake.dll").exists())

    def test_replaces_a_copy_whose_source_changed_also_to_an_older_file(self) -> None:
        source = self.write(self.toolchain, "libgtest.dll", "older toolchain")
        os.utime(source, (1_000_000, 1_000_000))
        self.write(self.tests, "libgtest.dll", "newer")
        self.imports = {"unit_tests.exe": ["libgtest.dll"]}

        self.assertEqual(self.sync().copied, ["libgtest.dll"])
        self.assertEqual((self.tests / "libgtest.dll").read_text(encoding="utf-8"), "older toolchain")

    def test_never_takes_a_source_built_name_from_the_toolchain(self) -> None:
        self.write(self.toolchain, "avcodec-ce-63.dll", "toolchain build")
        self.imports = {"unit_tests.exe": ["avcodec-ce-63.dll"]}

        self.assertEqual(self.sync(source_built=["avcodec-ce-63.dll"]).copied, [])
        self.assertEqual(self.dlls(), set())

    def test_keeps_an_imported_dll_that_has_no_source(self) -> None:
        self.write(self.tests, "libgtest.dll")
        self.imports = {"unit_tests.exe": ["libgtest.dll"]}

        self.assertEqual(self.sync().removed, [])
        self.assertEqual(self.dlls(), {"libgtest.dll"})

    def test_leaves_the_directory_alone_without_the_executable(self) -> None:
        self.exe.unlink()
        self.write(self.tests, "keep.dll")

        self.assertEqual(self.sync().removed, [])
        self.assertEqual(self.dlls(), {"keep.dll"})

    def test_reports_a_stale_dll_that_cannot_be_removed(self) -> None:
        self.write(self.tests, "loaded.dll")
        with mock.patch("tools.test_runtime_dlls.os.remove", side_effect=PermissionError):
            self.assertEqual(self.sync().blocked, ["loaded.dll"])

    def test_build_syncs_beside_the_unit_test_executable(self) -> None:
        with mock.patch.multiple(build, sync_test_runtime_dlls=mock.DEFAULT, log=mock.DEFAULT) as mocks:
            mocks["sync_test_runtime_dlls"].return_value = mock.Mock(copied=[], removed=[], blocked=[])
            build.copy_test_runtime_dlls(str(self.tests))

        self.assertEqual(mocks["sync_test_runtime_dlls"].call_args.args[0], str(self.exe))


if __name__ == "__main__":
    unittest.main()
