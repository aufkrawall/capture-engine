# build.py executes its fragments via exec, so its module attributes exist only
# at runtime; pyright cannot see them through the facade.
# pyright: reportAttributeAccessIssue=false

import subprocess
import unittest
from pathlib import Path

import build


def split_imports(output: str) -> tuple[list[str], list[str]]:
    """The DLL names the loader binds at startup, and the ones it binds on first use.

    llvm-readobj prints one block per descriptor, either ``Import {`` or ``DelayImport {``; a ``Name:`` line belongs
    to whichever block most recently opened.
    """
    startup: list[str] = []
    delayed: list[str] = []
    current: list[str] | None = None
    for line in output.splitlines():
        stripped = line.strip()
        if stripped.startswith("Import {"):
            current = startup
        elif stripped.startswith("DelayImport {"):
            current = delayed
        elif stripped.startswith("Name:") and current is not None:
            current.append(stripped.split(":", 1)[1].strip())
    return startup, delayed


class FfmpegDelayLoadTest(unittest.TestCase):
    # The FFmpeg runtime lives in the package's ffmpeg folder, which the loader does not search before entry. Every
    # FFmpeg import is therefore delay-loaded, so that WinMain can register the folder first. A static one cannot be
    # satisfied from a subfolder at all: the process dies before main with "swscale-ce-10.dll not found", which is what
    # shipped once when the thumbnail unit added the scaler to the link line without the flag.
    def test_no_ffmpeg_runtime_dll_is_bound_at_startup(self) -> None:
        executable = Path(build.PROJECT_ROOT) / "installed" / "captureengine" / "captureengine.exe"
        if not executable.is_file():
            self.skipTest(f"{executable} has not been built in this checkout")
        readobj = build.get_llvm_readobj_exe()
        if not readobj or not Path(readobj).is_file():
            self.skipTest("llvm-readobj is not available, so the import table cannot be read")
        output = subprocess.check_output([readobj, "--coff-imports", str(executable)], text=True)
        startup, delayed = split_imports(output)
        self.assertTrue(delayed, "the app delay-loads FFmpeg, so at least one delay import is expected")
        marker = build.FFMPEG_BUILD_SUFFIX + "-"  # `swscale-ce-10.dll`: the build names its own runtime DLLs
        bound = [name for name in startup if marker in name.lower()]
        self.assertEqual(
            bound,
            [],
            "these FFmpeg runtime DLLs would have to be found before main runs, and they live in ffmpeg/: "
            + ", ".join(bound),
        )


if __name__ == "__main__":
    unittest.main()
