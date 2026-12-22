"""The DLLs next to unit_tests.exe, so that it runs straight from its directory.

That directory holds exactly what the executable needs: the closure of its PE imports, plus the FFmpeg runtime
(loaded at run time as well as imported). Every other ``*.dll`` directly in it is removed, so copies from older
toolchains and FFmpeg versions do not stay behind.
"""

import os
import shutil
import subprocess
from dataclasses import dataclass, field
from typing import Callable, Dict, Iterable, List, Set

from tools.verify_pe_hardening import parse_llvm_readobj_imports

ImportReader = Callable[[str], Iterable[str]]


@dataclass
class SyncResult:
    copied: List[str] = field(default_factory=list)
    removed: List[str] = field(default_factory=list)
    # Stale or outdated DLLs that could not be replaced, e.g. loaded by a running test.
    blocked: List[str] = field(default_factory=list)


def llvm_readobj_import_reader(readobj: str) -> ImportReader:
    def read(binary: str) -> Set[str]:
        completed = subprocess.run([readobj, "--coff-imports", binary], capture_output=True, text=True, check=True)
        return parse_llvm_readobj_imports(completed.stdout)

    return read


def _dlls(directory: str) -> Dict[str, str]:
    """lower-case name -> path for the DLLs directly in ``directory``."""
    try:
        with os.scandir(directory) as entries:
            return {entry.name.lower(): entry.path for entry in entries
                    if entry.name.lower().endswith(".dll") and entry.is_file()}
    except OSError:
        return {}


def _outdated(source: str, destination: str) -> bool:
    try:
        have = os.stat(destination)
    except FileNotFoundError:
        return True
    want = os.stat(source)
    return have.st_size != want.st_size or int(have.st_mtime) != int(want.st_mtime)


def sync_test_runtime_dlls(
    executable: str,
    ffmpeg_dir: str,
    toolchain_dir: str,
    source_built_names: Iterable[str],
    read_imports: ImportReader,
) -> SyncResult:
    """Make the DLLs beside ``executable`` match what it needs.

    ``source_built_names`` are never taken from ``toolchain_dir``: CE ships its own build of those.
    Nothing is touched while the executable does not exist, since its needs are unknown then.
    """
    result = SyncResult()
    if not os.path.isfile(executable):
        return result
    target_dir = os.path.dirname(os.path.abspath(executable))

    excluded = {name.lower() for name in source_built_names}
    available = {name: path for name, path in _dlls(toolchain_dir).items() if name not in excluded}
    ffmpeg = _dlls(ffmpeg_dir)
    available.update(ffmpeg)

    # Every imported name is kept, also one with no source here: deleting a DLL the executable names is never right.
    needed: Set[str] = set(ffmpeg)
    pending = [executable, *ffmpeg.values()]
    while pending:
        for imported in read_imports(pending.pop()):
            name = imported.lower()
            if name in needed:
                continue
            needed.add(name)
            if name in available:
                pending.append(available[name])

    for name in sorted(needed & set(available)):
        source = available[name]
        destination = os.path.join(target_dir, os.path.basename(source))
        if not _outdated(source, destination):
            continue
        try:
            shutil.copy2(source, destination)
            result.copied.append(os.path.basename(source))
        except OSError:
            result.blocked.append(os.path.basename(source))

    for name, path in sorted(_dlls(target_dir).items()):
        if name in needed:
            continue
        try:
            os.remove(path)
            result.removed.append(os.path.basename(path))
        except OSError:
            result.blocked.append(os.path.basename(path))
    return result
