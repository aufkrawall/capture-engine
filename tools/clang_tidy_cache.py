"""Content-addressed per-translation-unit clang-tidy execution.

The cache is deliberately stricter than a timestamp cache.  A result is reused
only when the clang-tidy binary, project configuration, compile command, source,
and every dependency recorded by the compiler's depfile have identical bytes.
Unreadable or incomplete inputs fail closed to a fresh, non-cacheable run.
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import subprocess
import tempfile
import threading
from collections import Counter
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, Iterable, List, Mapping, Optional, Sequence, Set, Tuple


CACHE_SCHEMA = 5
# Compile-database snapshots keep their own version: schemas 3 and 4 only changed how
# cache entries are keyed, and that must not invalidate a snapshot.
SNAPSHOT_SCHEMA = 2
ROOT_TOKEN = "{ROOT}"
# Compiler diagnostics are deliberately NOT suppressed here.
#
# This used to pass "-extra-arg=-w", which switched every compiler warning off for the
# clang-tidy run. Combined with the build having no -Werror and no warning ratchet of its
# own, that left the project's own -Wall/-Wextra/-Wshadow/-Wformat=2 output completely
# ungated: 231 unique first-party warning sites accumulated, including a shift past the
# width of a type that silently disabled a whole feature in the 32-bit build, three goto
# labels orphaned by a refactor, and several always-true pointer guards.
#
# Without -w, clang-tidy reports those diagnostics as `clang-diagnostic-<name>` checks.
# analyze_warning_output() already buckets on the trailing "[check]" token, so they flow
# into the existing check counts and therefore into evaluate_clang_tidy_baseline() with no
# other change - reusing a ratchet that is already scope-aware and refuses to fold in
# counts measured over a partial compilation database.
#
# CACHE_SCHEMA was bumped because the recorded output for every translation unit changes.
RUN_FLAGS = ("-quiet",)
_ATOMIC_REPLACE_LOCK = threading.Lock()
# What may follow a root in compile commands and diagnostics: a separator, or the end of
# the path token. Anything else means a longer sibling name (`captureproject2`).
_PATH_END = r"(?=[\\/\s\"':;,)\]]|$)"


def _path_pattern(path: str) -> "re.Pattern[str]":
    """`path` in either separator style, case-insensitively, ending at a component boundary."""
    components = [component for component in re.split(r"[\\/]+", path) if component]
    return re.compile(r"[\\/]+".join(re.escape(component) for component in components) + _PATH_END, re.IGNORECASE)


class PathAliases:
    """Rewrites this checkout's roots to a token so results are portable between checkouts.

    Schema 3 (2026-11-01). Keys and stored output used to embed absolute paths, so the
    release runner's workspace could never reuse a result the developer tree had just
    computed for byte-identical inputs: every release whose build.py differed from the
    previous one re-ran clang-tidy over ~1,400 translation units after the build (18-22
    minutes in runs 38141479599, 39952143025, 40216849487). The fingerprint still hashes
    every input's content; only the spelling of where the checkout lives is removed.

    Junctioned trees (`build/msys64`, `external`) resolve to the developer tree's real
    path from every workspace, so their resolved targets map back to their in-root names.
    """

    def __init__(self, project_root: Path) -> None:
        root = Path(project_root)
        aliases: Dict[str, str] = {}
        for relative in (("build", "msys64"), ("external",)):
            linked = root.joinpath(*relative)
            if linked.exists():
                aliases[os.path.normcase(os.path.realpath(linked))] = os.sep.join((ROOT_TOKEN, *relative))
        for spelling in (os.path.realpath(root), os.path.abspath(root)):
            aliases.setdefault(os.path.normcase(spelling), ROOT_TOKEN)
        # Longest first, so a junction target is not first consumed by a shorter root.
        self._patterns = [(_path_pattern(path), token)
                          for path, token in sorted(aliases.items(), key=lambda item: -len(item[0]))]
        self._root = os.path.abspath(root)

    def normalize(self, text: str) -> str:
        for pattern, token in self._patterns:
            text = pattern.sub(lambda _match, replacement=token: replacement, text)
        return text

    def restore(self, text: str) -> str:
        return text.replace(ROOT_TOKEN, self._root)


def _portable(text: str) -> str:
    """Fingerprint text without separator style (schema 4).

    In the developer tree the junction-target alias rewrites `.../build/msys64/clang64/...`
    to `{ROOT}\\build\\msys64/clang64/...`; in the runner workspace the root alias rewrites
    the same argument to `{ROOT}/build/msys64/clang64/...`. Release run 41335417448 therefore
    missed all 1,484 entries the developer tree had just computed. Windows treats both
    separators alike, so the fingerprint does too.
    """
    return text.replace("\\", "/")


@dataclass(frozen=True)
class ClangTidyCacheResult:
    stdout: str
    stderr: str
    returncode: int
    hits: int
    misses: int
    uncacheable: int
    entries: int


@dataclass(frozen=True)
class SnapshotClangTidyRun:
    result: ClangTidyCacheResult
    compile_database: Sequence[Mapping[str, Any]]
    command: Sequence[str]


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _destination_identity(path: Path) -> Optional[Tuple[int, int, int, int, int]]:
    try:
        status = path.stat()
    except FileNotFoundError:
        return None
    return (status.st_dev, status.st_ino, status.st_size, status.st_mtime_ns, status.st_ctime_ns)


def _atomic_write_json(path: Path, payload: Any) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    starting_identity = _destination_identity(path)
    descriptor, temporary_name = tempfile.mkstemp(
        dir=path.parent,
        prefix=f"{path.name}.tmp.{os.getpid()}.",
    )
    os.close(descriptor)
    temporary = Path(temporary_name)
    try:
        temporary.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        # Cache misses finish on worker threads. Each writer owns its staging
        # file, while the destination generation check makes overlapping writes
        # first-publisher-wins. Later writers discard their now-stale staging
        # file instead of repeatedly replacing a just-published Windows file;
        # a sequential writer observes the new generation and can replace it.
        with _ATOMIC_REPLACE_LOCK:
            if _destination_identity(path) == starting_identity:
                try:
                    os.replace(temporary, path)
                except PermissionError:
                    # The cache is machine-wide: another process may be reading the
                    # destination. Its entry is equivalent; drop ours.
                    pass
    finally:
        try:
            temporary.unlink(missing_ok=True)
        except OSError:
            pass


def _entry_arguments(entry: Mapping[str, Any]) -> Optional[List[str]]:
    arguments = entry.get("arguments")
    if isinstance(arguments, list) and all(isinstance(argument, str) for argument in arguments):
        return list(arguments)
    return None


def _dependency_file(arguments: Sequence[str], directory: Path) -> Optional[Path]:
    for index, argument in enumerate(arguments):
        candidate: Optional[str] = None
        if argument == "-MF" and index + 1 < len(arguments):
            candidate = arguments[index + 1]
        elif argument.startswith("-MF") and len(argument) > 3:
            candidate = argument[3:]
        if candidate:
            path = Path(candidate)
            return path if path.is_absolute() else directory / path
    return None


def _parse_depfile(path: Path, directory: Path) -> Optional[List[Path]]:
    try:
        content = path.read_text(encoding="utf-8", errors="surrogateescape")
    except OSError:
        return None
    content = content.replace("\\\n", " ").replace("\r", " ").strip()
    split_match = re.search(r":\s", content)
    if not split_match:
        return None
    dependency_text = content[split_match.end() :].strip()
    placeholder = "__CE_CLANG_TIDY_ESCAPED_SPACE__"
    tokens = dependency_text.replace("\\ ", placeholder).split()
    dependencies: List[Path] = []
    for token in tokens:
        candidate = Path(token.replace(placeholder, " "))
        dependencies.append(candidate if candidate.is_absolute() else directory / candidate)
    return dependencies


def _config_files(source: Path, project_root: Path) -> List[Path]:
    """Return clang-tidy configuration files that can affect this source."""
    config = project_root.resolve() / "tools" / "config" / ".clang-tidy"
    return [config] if config.is_file() else []


def _entry_fingerprint(
    entry: Mapping[str, Any],
    *,
    project_root: Path,
    tool_sha256: str,
    content_hashes: Dict[str, str],
    aliases: Optional[PathAliases] = None,
) -> Optional[str]:
    aliases = aliases or PathAliases(project_root)
    arguments = _entry_arguments(entry)
    source_value = entry.get("file")
    directory_value = entry.get("directory")
    if not arguments or not isinstance(source_value, str) or not isinstance(directory_value, str):
        return None
    directory = Path(directory_value).resolve()
    source = Path(source_value)
    source = source.resolve() if source.is_absolute() else (directory / source).resolve()
    depfile = _dependency_file(arguments, directory)
    dependencies = _parse_depfile(depfile, directory) if depfile else None
    if dependencies is None:
        return None
    dependencies.append(source)
    dependencies.extend(_config_files(source, project_root))

    inputs_map: Dict[str, str] = {}
    for dependency in {path.resolve() for path in dependencies}:
        if not dependency.is_file():
            return None
        cache_key = os.path.normcase(str(dependency))
        try:
            digest = content_hashes.get(cache_key)
            if digest is None:
                digest = _sha256_file(dependency)
                content_hashes[cache_key] = digest
        except OSError:
            return None
        inputs_map[_portable(aliases.normalize(cache_key))] = digest

    payload = {
        "schema": CACHE_SCHEMA,
        "tool_sha256": tool_sha256,
        "run_flags": RUN_FLAGS,
        "directory": _portable(aliases.normalize(os.path.normcase(str(directory)))),
        "file": _portable(aliases.normalize(os.path.normcase(str(source)))),
        "arguments": [_portable(aliases.normalize(argument)) for argument in arguments],
        "inputs": sorted(inputs_map.items()),
    }
    return hashlib.sha256(
        json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8", errors="surrogatepass")
    ).hexdigest()


def _cache_path(cache_dir: Path, source: Path, aliases: PathAliases) -> Path:
    source_key = hashlib.sha256(aliases.normalize(os.path.normcase(str(source.resolve()))).encode("utf-8")).hexdigest()
    return cache_dir / f"{source_key}.json"


def _read_cache(path: Path, fingerprint: str) -> Optional[Dict[str, Any]]:
    try:
        payload = json.loads(path.read_text(encoding="utf-8"))
        if (
            payload.get("schema") == CACHE_SCHEMA
            and payload.get("fingerprint") == fingerprint
            and payload.get("returncode") == 0
            and isinstance(payload.get("stdout"), str)
            and isinstance(payload.get("stderr"), str)
        ):
            return payload
    except (OSError, json.JSONDecodeError, TypeError, AttributeError):
        pass
    return None


def run_cached_clang_tidy(
    *,
    clang_tidy: str,
    compile_database: Sequence[Mapping[str, Any]],
    compile_database_dir: str,
    project_root: str,
    cache_dir: str,
    jobs: int,
    env: Optional[Mapping[str, str]] = None,
) -> ClangTidyCacheResult:
    """Run clang-tidy only for entries whose complete input fingerprint changed."""
    root = Path(project_root).resolve()
    aliases = PathAliases(Path(project_root))
    database_dir = Path(compile_database_dir).resolve()
    cache_root = Path(cache_dir)
    tool_sha256 = _sha256_file(Path(clang_tidy))
    content_hashes: Dict[str, str] = {}
    prepared = []
    hits = 0
    uncacheable = 0
    outputs: Dict[str, Dict[str, Any]] = {}

    for entry in sorted(compile_database, key=lambda item: os.path.normcase(str(item.get("file", "")))):
        source_value = entry.get("file")
        directory_value = entry.get("directory")
        if not isinstance(source_value, str) or not isinstance(directory_value, str):
            uncacheable += 1
            continue
        directory = Path(directory_value)
        source = Path(source_value)
        source = source.resolve() if source.is_absolute() else (directory / source).resolve()
        fingerprint = _entry_fingerprint(
            entry,
            project_root=root,
            tool_sha256=tool_sha256,
            content_hashes=content_hashes,
            aliases=aliases,
        )
        cache_path = _cache_path(cache_root, source, aliases)
        cached = _read_cache(cache_path, fingerprint) if fingerprint else None
        key = os.path.normcase(str(source))
        if cached:
            outputs[key] = {**cached, "stdout": aliases.restore(cached["stdout"]),
                            "stderr": aliases.restore(cached["stderr"])}
            hits += 1
            continue
        if fingerprint is None:
            uncacheable += 1
        prepared.append((key, source, cache_path, fingerprint))

    def run_one(item: tuple[str, Path, Path, Optional[str]]) -> tuple[str, Dict[str, Any]]:
        key, source, cache_path, fingerprint = item
        command = [
            clang_tidy,
            *RUN_FLAGS,
            f"--config-file={root / 'tools' / 'config' / '.clang-tidy'}",
            f"-p={database_dir}",
            str(source),
        ]
        result = subprocess.run(
            command,
            cwd=root,
            env=dict(env) if env is not None else None,
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="replace",
        )
        payload = {
            "schema": CACHE_SCHEMA,
            "fingerprint": fingerprint,
            "source": str(source),
            "command": command,
            "returncode": result.returncode,
            "stdout": result.stdout or "",
            "stderr": result.stderr or "",
        }
        if fingerprint and result.returncode == 0:
            _atomic_write_json(cache_path, {
                **payload,
                "source": aliases.normalize(str(source)),
                "command": [aliases.normalize(part) for part in command],
                "stdout": aliases.normalize(payload["stdout"]),
                "stderr": aliases.normalize(payload["stderr"]),
            })
        return key, payload

    with ThreadPoolExecutor(max_workers=max(1, min(jobs, len(prepared) or 1))) as executor:
        futures = [executor.submit(run_one, item) for item in prepared]
        for future in as_completed(futures):
            key, payload = future.result()
            outputs[key] = payload

    ordered = [outputs[key] for key in sorted(outputs)]
    return_codes = [int(payload["returncode"]) for payload in ordered]
    return ClangTidyCacheResult(
        stdout="\n".join(str(payload["stdout"]).rstrip() for payload in ordered if payload["stdout"]).rstrip(),
        stderr="\n".join(str(payload["stderr"]).rstrip() for payload in ordered if payload["stderr"]).rstrip(),
        returncode=next((code for code in return_codes if code != 0), 0),
        hits=hits,
        misses=len(prepared),
        uncacheable=uncacheable,
        entries=len(compile_database),
    )


def write_compile_database_snapshot(
    *,
    compile_database: Sequence[Mapping[str, Any]],
    snapshot_dir: str,
    build_script_sha256: str,
) -> None:
    destination = Path(snapshot_dir)
    _atomic_write_json(destination / "compile_commands.json", list(compile_database))
    _atomic_write_json(
        destination / "metadata.json",
        {
            "schema": SNAPSHOT_SCHEMA,
            "build_script_sha256": build_script_sha256,
            "entries": len(compile_database),
        },
    )


def load_compile_database_snapshot(
    *, snapshot_dir: str, build_script_sha256: str
) -> Optional[List[Mapping[str, Any]]]:
    directory = Path(snapshot_dir)
    try:
        metadata = json.loads((directory / "metadata.json").read_text(encoding="utf-8"))
        entries = json.loads((directory / "compile_commands.json").read_text(encoding="utf-8"))
        if (
            metadata.get("schema") != SNAPSHOT_SCHEMA
            or metadata.get("build_script_sha256") != build_script_sha256
            or not isinstance(entries, list)
            or metadata.get("entries") != len(entries)
        ):
            return None
        # A compiler update removes the old version's own headers. Linting against them would
        # analyze half-parsed code and report thousands of findings that are not there.
        if not all(Path(directory).is_dir() for directory in _resource_dirs(entries)):
            return None
        return [entry for entry in entries if Path(str(entry.get("directory", "")), str(entry["file"])).is_file()]
    except (OSError, json.JSONDecodeError, KeyError, TypeError, AttributeError):
        return None


def _resource_dirs(entries: Sequence[Mapping[str, Any]]) -> Set[str]:
    flag = "-resource-dir="
    return {
        argument[len(flag):]
        for entry in entries
        for argument in _entry_arguments(entry) or ()
        if argument.startswith(flag)
    }


def run_snapshot_preflight(
    *,
    clang_tidy: str,
    snapshot_dir: str,
    build_script_sha256: str,
    project_root: str,
    cache_dir: str,
    jobs: int,
    env: Optional[Mapping[str, str]] = None,
) -> Optional[SnapshotClangTidyRun]:
    compile_database = load_compile_database_snapshot(
        snapshot_dir=snapshot_dir,
        build_script_sha256=build_script_sha256,
    )
    if not compile_database or not Path(clang_tidy).is_file():
        return None
    result = run_cached_clang_tidy(
        clang_tidy=clang_tidy,
        compile_database=compile_database,
        compile_database_dir=snapshot_dir,
        project_root=project_root,
        cache_dir=cache_dir,
        jobs=jobs,
        env=env,
    )
    command = (
        clang_tidy,
        *RUN_FLAGS,
        f"--config-file={Path(project_root).resolve() / 'tools' / 'config' / '.clang-tidy'}",
        f"-p={snapshot_dir}",
        "<content-addressed preflight translation units>",
    )
    return SnapshotClangTidyRun(result, compile_database, command)


def warning_lines(output: str) -> Iterable[str]:
    return (line for line in output.splitlines() if "warning:" in line)


class ClangTidyParseError(RuntimeError):
    """clang-tidy could not compile a translation unit, so its findings mean nothing."""


def analyze_warning_output(output: str, project_root: str) -> Tuple[List[str], Counter, Counter]:
    errors = sorted({line.strip() for line in output.splitlines() if line.endswith("[clang-diagnostic-error]")})
    if errors:
        raise ClangTidyParseError(f"{len(errors)} compile error(s) while linting, first: " + "; ".join(errors[:3]))
    warnings = list(warning_lines(output))
    checks = Counter()
    subsystems = Counter()
    for line in warnings:
        check_match = re.search(r"\[([^\]]+)\]\s*$", line)
        if check_match:
            checks[check_match.group(1)] += 1
        path_match = re.match(r"^(.+?):\d+:\d+:\s+warning:", line)
        if path_match:
            try:
                relative = os.path.relpath(path_match.group(1), project_root)
            except ValueError:
                relative = path_match.group(1)
            subsystems[relative.replace("\\", "/").split("/", 1)[0]] += 1
    return warnings, checks, subsystems
