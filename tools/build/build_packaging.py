

PACKAGED_X64_TEST_APPS = (
    "directdraw7_test",
    "dx6_test",
    "dx7_test",
    "dx8_test",
    "dx9_test",
    "dx9ex_test",
    "dx10_test",
    "dx11_test",
    "dx12_test",
    "dx12_av_sync_test",
    "dx12_fsr_fg_test",
    "dx12_dlss_fg_test",
    "dx12_fg_switch_test",
    "opengl_test",
    "opengl_legacy_test",
    "vulkan_test",
    "vulkan_fg_switch_test",
)
# The FG test apps ship x64 only: their SDK runtime DLLs are x64-only.
X64_ONLY_TEST_APPS = ("dx12_fsr_fg_test", "dx12_dlss_fg_test", "dx12_fg_switch_test", "vulkan_fg_switch_test")
PACKAGED_X86_TEST_APPS = tuple(name for name in PACKAGED_X64_TEST_APPS if name not in X64_ONLY_TEST_APPS)
CAPTURE_PACKAGE_EXCLUDED_DIRECTORIES = {"bak", "captures", "logs", "screenshots"}
CAPTURE_PACKAGE_EXCLUDED_SUFFIXES = (".csv", ".dmp", ".link-cache.json", ".log", ".tmp")
CAPTURE_PACKAGE_INCLUDED_DIRECTORIES = {"ffmpeg", "licenses", "plugins", "sdk"}
CAPTURE_PACKAGE_ROOT_SUFFIXES = (".dll", ".exe", ".json", ".pdb")
# Everything CaptureEngine is entitled to ship from the plugins directory: its
# own setup notes plus the pinned LibreHardwareMonitor runtime files installed by
# tools/build/build_lhm_plugin.py. Anything else a user drops in there - the GUI
# executable, PDBs, storage/SMBus helpers - is still excluded.
CAPTURE_PACKAGE_PLUGIN_FILES = {
    "plugins/librehardwaremonitor/readme.txt",
    "plugins/librehardwaremonitor/pawnio_setup.exe",
    "plugins/librehardwaremonitor/nvidia.bin",
    "plugins/librehardwaremonitor/librehardwaremonitorlib.dll",
    "plugins/librehardwaremonitor/system.memory.dll",
    "plugins/librehardwaremonitor/system.numerics.vectors.dll",
    "plugins/librehardwaremonitor/system.runtime.compilerservices.unsafe.dll",
}


def versioned_package_name(name: str, build_number: Optional[int] = None) -> str:
    """`captureengine.7z` -> `captureengine-0.1.<build>.7z`, matching the release tag."""
    stem, extension = os.path.splitext(name)
    number = CURRENT_BUILD_NUMBER if build_number is None else build_number
    return f"{stem}-0.1.{number}{extension}"


def _remove_superseded_packages(name: str, keep_path: str) -> None:
    """Drop packages of the same kind from older builds (and the pre-versioning name)."""
    stem, extension = os.path.splitext(name)
    pattern = re.compile(rf"^{re.escape(stem)}(-0\.1\.\d+)?{re.escape(extension)}$")
    keep = os.path.abspath(keep_path)
    for entry in os.listdir(os.path.dirname(keep)):
        candidate = os.path.join(os.path.dirname(keep), entry)
        if pattern.match(entry) and os.path.abspath(candidate) != keep and os.path.isfile(candidate):
            os.remove(candidate)
            log(f"Removed superseded package {entry}")


def _validate_workspace_cleanup_target(path: str) -> str:
    target = os.path.abspath(path)
    workspace_temp = os.path.abspath(WORKSPACE_TEMP_DIR)
    try:
        inside_workspace_temp = os.path.commonpath([target, workspace_temp]) == workspace_temp
    except ValueError:
        inside_workspace_temp = False
    if not inside_workspace_temp or target == workspace_temp:
        raise RuntimeError(f"Refusing package cleanup outside the workspace temp directory: {target}")
    return target


def _reset_package_staging_directory(path: str) -> None:
    target = _validate_workspace_cleanup_target(path)
    if os.path.exists(target):
        shutil.rmtree(target)
    os.makedirs(target, exist_ok=True)


def _capture_package_file_allowed(relative_path: str) -> bool:
    normalized = relative_path.replace("\\", "/")
    parts = normalized.split("/")
    if any(part.lower() in CAPTURE_PACKAGE_EXCLUDED_DIRECTORIES for part in parts[:-1]):
        return False
    filename = parts[-1].lower()
    if filename in {"config.ini", "nul"} or ".old." in filename:
        return False
    if parts[0].lower() == "plugins":
        # Optional third-party files are user-supplied and must never leak into
        # a CaptureEngine archive assembled from a local installation.
        return normalized.lower() in CAPTURE_PACKAGE_PLUGIN_FILES
    if len(parts) == 1 and not filename.endswith(CAPTURE_PACKAGE_ROOT_SUFFIXES):
        return False
    return not filename.endswith(CAPTURE_PACKAGE_EXCLUDED_SUFFIXES)


def _stage_captureengine_package(source_root: str, destination_root: str, clean_config: str) -> List[str]:
    if not os.path.isfile(os.path.join(source_root, "captureengine.exe")):
        raise RuntimeError("Cannot package CaptureEngine: captureengine.exe is missing")
    copied: List[str] = []
    for current_root, directories, filenames in os.walk(source_root, topdown=True):
        relative_directory = os.path.relpath(current_root, source_root)
        kept_directories = []
        for directory in directories:
            source_directory = os.path.join(current_root, directory)
            if directory.lower() in CAPTURE_PACKAGE_EXCLUDED_DIRECTORIES:
                continue
            if relative_directory == "." and directory.lower() not in CAPTURE_PACKAGE_INCLUDED_DIRECTORIES:
                continue
            if os.path.islink(source_directory):
                raise RuntimeError(f"Refusing to package directory symlink: {source_directory}")
            kept_directories.append(directory)
        directories[:] = kept_directories

        for filename in filenames:
            relative = filename if relative_directory == "." else os.path.join(relative_directory, filename)
            if not _capture_package_file_allowed(relative):
                continue
            source = os.path.join(current_root, filename)
            if os.path.islink(source):
                raise RuntimeError(f"Refusing to package file symlink: {source}")
            destination = os.path.join(destination_root, relative)
            os.makedirs(os.path.dirname(destination), exist_ok=True)
            shutil.copy2(source, destination)
            copied.append(relative.replace("\\", "/"))

    if not os.path.isfile(clean_config):
        raise RuntimeError(f"Cannot package CaptureEngine: default config template is missing: {clean_config}")
    config_destination = os.path.join(destination_root, "config.ini")
    os.makedirs(destination_root, exist_ok=True)
    shutil.copy2(clean_config, config_destination)
    copied.append("config.ini")
    return sorted(copied)


def _stage_testapps_package(
    source_root: str, destination_root: str, runtime_note: str, testapp_config: str
) -> List[str]:
    copied: List[str] = []
    staged_x86 = False
    for relative_directory, app_names, required in (
        ("", PACKAGED_X64_TEST_APPS, True),
        ("x86", PACKAGED_X86_TEST_APPS, False),
    ):
        source_directory = os.path.join(source_root, relative_directory)
        destination_directory = os.path.join(destination_root, relative_directory)
        for app_name in app_names:
            executable_name = app_name + ".exe"
            executable = os.path.join(source_directory, executable_name)
            if not os.path.isfile(executable):
                if required:
                    raise RuntimeError(f"Cannot package test apps: required executable is missing: {executable}")
                continue
            os.makedirs(destination_directory, exist_ok=True)
            destination = os.path.join(destination_directory, executable_name)
            shutil.copy2(executable, destination)
            relative_executable = os.path.join(relative_directory, executable_name).replace("\\", "/")
            copied.append(relative_executable)
            if relative_directory:
                staged_x86 = True

            pdb = os.path.join(source_directory, app_name + ".pdb")
            if os.path.isfile(pdb):
                pdb_name = app_name + ".pdb"
                shutil.copy2(pdb, os.path.join(destination_directory, pdb_name))
                copied.append(os.path.join(relative_directory, pdb_name).replace("\\", "/"))
            elif IS_WINDOWS:
                raise RuntimeError(f"Cannot package test apps: required PDB is missing: {pdb}")

    if not os.path.isfile(runtime_note):
        raise RuntimeError(f"Cannot package test apps: runtime requirements note is missing: {runtime_note}")
    note_name = os.path.basename(runtime_note)
    shutil.copy2(runtime_note, os.path.join(destination_root, note_name))
    copied.append(note_name)
    if not os.path.isfile(testapp_config):
        raise RuntimeError(f"Cannot package test apps: default config template is missing: {testapp_config}")
    config_name = os.path.basename(testapp_config)
    config_destination = os.path.join(destination_root, config_name)
    shutil.copy2(testapp_config, config_destination)
    copied.append(config_name)
    if staged_x86:
        x86_config_destination = os.path.join(destination_root, "x86", config_name)
        os.makedirs(os.path.dirname(x86_config_destination), exist_ok=True)
        shutil.copy2(testapp_config, x86_config_destination)
        copied.append("x86/" + config_name)
    return sorted(copied)


def _get_cmake_archiver() -> str:
    candidates = [
        os.path.join(MSYS2_DIR, "clang64", "bin", "cmake.exe"),
        shutil.which("cmake"),
    ]
    for candidate in candidates:
        if candidate and os.path.isfile(candidate):
            return candidate
    raise RuntimeError("CMake is required to create the automatic .7z packages")


def _create_7z_archive(cmake_exe: str, staging_root: str, root_name: str, archive_path: str) -> List[str]:
    os.makedirs(os.path.dirname(archive_path), exist_ok=True)
    temporary_archive = archive_path + ".tmp"
    if os.path.exists(temporary_archive):
        os.remove(temporary_archive)
    try:
        run_command(
            [cmake_exe, "-E", "tar", "cf", temporary_archive, "--format=7zip", root_name],
            cwd=staging_root,
        )
        listing = run_command([cmake_exe, "-E", "tar", "tf", temporary_archive], cwd=staging_root)
        members = sorted(
            line.strip().replace("\\", "/")
            for line in listing.splitlines()
            if line.strip()
        )
        expected_prefix = root_name + "/"
        if not members or any(member != root_name and not member.startswith(expected_prefix) for member in members):
            raise RuntimeError(f"Archive {archive_path} contains an invalid root layout")
        os.replace(temporary_archive, archive_path)
        return members
    finally:
        if os.path.exists(temporary_archive):
            os.remove(temporary_archive)


def package_build_outputs(portable_archives: bool = False) -> Tuple[str, ...]:
    """Create the setup executable after a successful product build.

    The portable 7z archives (CaptureEngine, test apps, FFmpeg corresponding
    source) are only produced with `portable_archives` (`--portable-archives`);
    they cost about a minute per gate and only releases publish them.
    """
    package_start = time.time()
    staging_root = os.path.join(WORKSPACE_TEMP_DIR, "package-staging")
    _reset_package_staging_directory(staging_root)
    capture_stage = os.path.join(staging_root, "captureengine")
    testapps_stage = os.path.join(staging_root, "testapps")
    source_stage = os.path.join(staging_root, "ffmpeg-corresponding-source")
    try:
        capture_files = _stage_captureengine_package(
            CAPTURE_BIN_DIR,
            capture_stage,
            os.path.join(PROJECT_ROOT, "captureengine", "config.ini.template"),
        )
        if "captureengine.exe" not in capture_files:
            raise RuntimeError("Automatic package verification failed: staged captureengine.exe is missing")

        archives: List[str] = []
        details = {"captureengine_files": len(capture_files)}
        capture_archive = os.path.join(PACKAGE_OUTPUT_DIR, versioned_package_name(CAPTUREENGINE_PACKAGE_NAME))
        testapps_archive = os.path.join(PACKAGE_OUTPUT_DIR, versioned_package_name(TESTAPPS_PACKAGE_NAME))
        source_archive = os.path.join(PACKAGE_OUTPUT_DIR, versioned_package_name(FFMPEG_SOURCE_PACKAGE_NAME))
        if portable_archives:
            testapp_files = _stage_testapps_package(
                TESTAPP_BIN_DIR, testapps_stage, TESTAPP_RUNTIME_NOTE, TESTAPP_CONFIG_TEMPLATE
            )
            source_files = []
            if IS_WINDOWS:
                source_files = _stage_ffmpeg_corresponding_source(
                    os.path.join(PROJECT_ROOT, "ffmpeg_build", "repos", "ffmpeg"),
                    source_archive_dir(PROJECT_ROOT, MSYS2_DIR),
                    source_stage,
                )

            cmake_exe = _get_cmake_archiver()
            capture_members = _create_7z_archive(cmake_exe, staging_root, "captureengine", capture_archive)
            testapp_members = _create_7z_archive(cmake_exe, staging_root, "testapps", testapps_archive)
            source_members = []
            if IS_WINDOWS:
                source_members = _create_7z_archive(
                    cmake_exe, staging_root, "ffmpeg-corresponding-source", source_archive
                )

            required_capture_member = "captureengine/captureengine.exe"
            required_note_member = "testapps/" + os.path.basename(TESTAPP_RUNTIME_NOTE)
            required_config_member = "testapps/" + os.path.basename(TESTAPP_CONFIG_TEMPLATE)
            if (
                required_capture_member not in capture_members
                or required_note_member not in testapp_members
                or required_config_member not in testapp_members
            ):
                raise RuntimeError("Automatic package verification failed: required archive member is missing")
            if any(member.startswith("testapps/x86/") for member in testapp_members):
                x86_config_member = "testapps/x86/" + os.path.basename(TESTAPP_CONFIG_TEMPLATE)
                if x86_config_member not in testapp_members:
                    raise RuntimeError("Automatic package verification failed: x86 test-app config is missing")
            if any(member.lower().endswith(".dll") for member in testapp_members):
                raise RuntimeError("Automatic package verification failed: test-app archive contains a vendor DLL")
            if IS_WINDOWS and not {
                "ffmpeg-corresponding-source/SOURCE_MANIFEST.txt",
                "ffmpeg-corresponding-source/ffmpeg/configure",
            }.issubset(source_members):
                raise RuntimeError(
                    "Automatic package verification failed: corresponding-source archive is incomplete"
                )
            for name, path in (
                (CAPTUREENGINE_PACKAGE_NAME, capture_archive),
                (TESTAPPS_PACKAGE_NAME, testapps_archive),
                *(((FFMPEG_SOURCE_PACKAGE_NAME, source_archive),) if IS_WINDOWS else ()),
            ):
                _remove_superseded_packages(name, path)
            details["testapp_files"] = len(testapp_files)
            details["ffmpeg_source_files"] = len(source_files)
            details["captureengine_archive"] = capture_archive
            details["testapps_archive"] = testapps_archive
            details["ffmpeg_source_archive"] = source_archive if IS_WINDOWS else "not produced on this host"
            record_verification_artifact("captureengine_package", capture_archive)
            record_verification_artifact("testapps_package", testapps_archive)
            if IS_WINDOWS:
                record_verification_artifact("ffmpeg_source_package", source_archive)
            log(f"Packaged CaptureEngine: {capture_archive} ({os.path.getsize(capture_archive)} bytes)")
            log(f"Packaged test apps: {testapps_archive} ({os.path.getsize(testapps_archive)} bytes)")
            archives.extend([capture_archive, testapps_archive])
            if IS_WINDOWS:
                log(
                    f"Packaged FFmpeg corresponding source: {source_archive} "
                    f"({os.path.getsize(source_archive)} bytes)"
                )
                archives.append(source_archive)
        else:
            details["portable_archives"] = "skipped (pass --portable-archives to create them)"
            log("Portable 7z archives skipped (pass --portable-archives to create them)")

        setup_archive = None
        if IS_WINDOWS:
            setup_archive = assemble_setup_executable(
                os.path.join(staging_root, "captureengine"),
                os.path.join(PACKAGE_OUTPUT_DIR, versioned_package_name(SETUP_PACKAGE_NAME)),
            )
            _remove_superseded_packages(SETUP_PACKAGE_NAME, setup_archive)
            record_verification_artifact("captureengine_setup_package", setup_archive)
            archives.append(setup_archive)
        details["captureengine_setup"] = setup_archive or "not produced on this host"
        record_verification_step(
            "package_archives",
            "passed",
            duration_seconds=time.time() - package_start,
            details=details,
        )
        return tuple(archives)
    except Exception as error:
        record_verification_step(
            "package_archives",
            "failed",
            duration_seconds=time.time() - package_start,
            details={"error": str(error)},
        )
        log(f"ERROR: Automatic package creation failed: {error}")
        raise
    finally:
        target = _validate_workspace_cleanup_target(staging_root)
        if os.path.exists(target):
            shutil.rmtree(target)


def ensure_debug_logging():
    """Ensure at least log_level=debug in bin/config.ini."""
    config_path = os.path.join(BIN_DIR, "config.ini")
    if not os.path.exists(config_path):
        log("config.ini missing, skipping debug_logging check.")
        return

    try:
        with open(config_path, "r") as f:
            lines = f.readlines()

        changed = False
        new_lines = []
        saw_log_level = False
        for line in lines:
            stripped = line.strip()
            if stripped.startswith("log_level="):
                saw_log_level = True
                level = stripped.split("=", 1)[1].strip().lower()
                if level in {"off", "error", "warn", "info"}:
                    new_lines.append("log_level=debug\n")
                    changed = True
                else:
                    new_lines.append(line)
            elif stripped.startswith("debug_logging="):
                if "true" not in stripped.lower():
                    new_lines.append("debug_logging=true\n")
                    changed = True
                else:
                    new_lines.append(line)
            else:
                new_lines.append(line)

        if not saw_log_level:
            inserted = False
            for i, line in enumerate(new_lines):
                if line.strip().lower() == "[logging]":
                    new_lines.insert(i + 1, "log_level=debug\n")
                    inserted = True
                    changed = True
                    break
            if not inserted:
                new_lines = [
                    "[Logging]\n",
                    "log_level=debug\n",
                    "\n",
                    *new_lines,
                ]
                changed = True

        if changed:
            with open(config_path, "w") as f:
                f.writelines(new_lines)
            log("Forced log_level=debug in config.ini for testing.")
    except Exception as e:
        log(f"Warning: Failed to update config.ini: {e}")


def verification_parallel_job_counts(total_jobs: int) -> Tuple[int, int]:
    """Reserve most workers for the larger product build and the rest for sanitizer validation."""
    if total_jobs < 2:
        return total_jobs, 0
    sanitizer_jobs = max(1, (total_jobs + 2) // 3)
    return total_jobs - sanitizer_jobs, sanitizer_jobs


def should_package_outputs(
    *,
    tests_only: bool,
    no_build: bool,
    sanitize: bool,
    isolated_root: bool,
    skip_package: bool,
) -> bool:
    """Decide whether this top-level run produces the release archives.

    The finalize phase intentionally never packages: build_cli schedules the
    archive creation concurrently with the advisory lint pass so the fixed
    per-gate packaging cost overlaps lint instead of adding to it. Isolated
    sanitizer children, sanitizer-mode builds, tests-only runs, and
    `--no-build` runs produce no shippable closure and stay unpackaged.
    """
    return not tests_only and not no_build and not sanitize and not isolated_root and not skip_package


# --- Confined-run deferral support -----------------------------------------------------------------
# Review round 2 (lint ceiling): moved here from build_common.py / build_project.py /
# build_cli.py to keep every fragment under the 800-line ceiling. build.py execs all
# fragments in ONE shared namespace before main() runs, so the textual location is
# irrelevant at runtime; the call sites stay in build_project.py (compile_project) and
# build_cli.py (both sanitizer parent paths, end of main).

# Confinement markers set by agent harnesses and other sandboxes. Confined runs cannot
# complete environment-dependent checks (registry writes etc.), so a failed test phase
# defers instead of aborting when the run would package a setup installer: the build
# continues, an installer is still produced in build/packages, and the gate still exits
# nonzero. Runs that produce no setup artifact keep the immediate failure exit.
CONFINED_ENV_MARKERS = ("RR_SANDBOXED", "CE_CONFINED")
DEFERRED_TEST_FAILURE = False
# Dedicated exit code for a sanitizer regression child whose only failure was a
# confined test phase. The child's isolated stage packages nothing, so it aborts
# immediately with this code instead of 1; the parent gate maps it to deferral
# (handle_sanitizer_pass_status below) instead of aborting before packaging.
# 75 = EX_TEMPFAIL (temporary failure - re-run unconfined). Top-level deferred gates
# still exit 1 (build_cli end of main).
DEFERRED_TEST_FAILURE_EXIT_CODE = 75


def is_confined_environment() -> bool:
    for marker in CONFINED_ENV_MARKERS:
        value = os.environ.get(marker, "")
        if value and value.lower() not in ("0", "false", "no"):
            return True
    return False


def defer_or_abort_test_phase_failure(*, packaging_eligible: bool, sanitizer_regression_child: bool) -> None:
    """Handle a failed test phase; returns only when the failure is deferred.

    Unconfined runs abort with exit 1 exactly like before. Confined runs defer (set
    DEFERRED_TEST_FAILURE and keep building) only when the run would actually package
    a setup installer; confined runs that produce no setup artifact keep the old
    immediate abort - exit 1 for direct runs, or the dedicated
    DEFERRED_TEST_FAILURE_EXIT_CODE for the sanitizer regression child so the parent
    gate can tell a confined test-phase failure apart from a compilation failure and
    defer instead of aborting before packaging (review round 1, findings 1+2).
    """
    if not is_confined_environment():
        sys.exit(1)
    if packaging_eligible:
        global DEFERRED_TEST_FAILURE
        DEFERRED_TEST_FAILURE = True
        log("WARNING: test phase failed in a confined environment; continuing the build so an")
        log("installer is still produced in build/packages. The gate still exits nonzero;")
        log("validate with a full unconfined gate run before shipping the installer.")
        return
    if sanitizer_regression_child:
        global VERIFICATION_FINAL_EXIT_CODE
        VERIFICATION_FINAL_EXIT_CODE = DEFERRED_TEST_FAILURE_EXIT_CODE
        sys.exit(DEFERRED_TEST_FAILURE_EXIT_CODE)
    sys.exit(1)


def handle_sanitizer_pass_status(status: str, packaging_eligible: bool) -> None:
    """Map a sanitizer regression pass status onto the gate's deferral decision.

    Called from both parent paths (sequential and concurrent) in build_cli. "deferred"
    means the isolated child's only failure was a confined test phase (it exited with
    DEFERRED_TEST_FAILURE_EXIT_CODE): defer like a parent-side confined test failure
    when this run would package a setup installer, otherwise abort like any other
    sanitizer failure (nothing would be produced anyway). Any other status needs no
    action here - real failures raise inside run_sanitizer_regression_pass.
    (Review round 1, finding 1.)
    """
    if status != "deferred":
        return
    global DEFERRED_TEST_FAILURE
    if packaging_eligible:
        DEFERRED_TEST_FAILURE = True
        log("WARNING: sanitizer validation deferred (confined test phase in the isolated child);")
        log("continuing to packaging. The gate still exits nonzero; validate with a full unconfined gate run.")
        return
    log("ERROR: sanitizer validation failed in a confined environment and this run produces no setup installer.")
    sys.exit(1)


def finalize_deferred_gate_result() -> None:
    """Log the deferred gate result honestly and exit 1 (build_cli end of main, review round 1 finding 2).

    The installer claim is conditional on the actual setup artifact existing - a
    deferred run whose packaging was excluded or produced no setup executable must
    not claim one. The gate exits 1 in all deferred cases.
    """
    global VERIFICATION_FINAL_EXIT_CODE
    setup_artifact = os.path.join(PACKAGE_OUTPUT_DIR, versioned_package_name(SETUP_PACKAGE_NAME))
    if os.path.isfile(setup_artifact):
        log("Gate result: FAILED (test phase failed in a confined environment). An installer was")
        log(f"still produced at {setup_artifact} for testing; run a full unconfined gate before shipping.")
    else:
        log("Gate result: FAILED (test phase failed in a confined environment). No setup installer was")
        log("produced (packaging did not run or produced no setup artifact); run a full unconfined gate run.")
    VERIFICATION_FINAL_EXIT_CODE = 1
    sys.exit(VERIFICATION_FINAL_EXIT_CODE)


def sanitizer_stage_outputs() -> List[str]:
    capture_dir = os.path.join(SANITIZER_STAGE_ROOT, "installed", "captureengine")
    return [
        os.path.join(SANITIZER_STAGE_ROOT, "tests", "unit_tests.exe"),
        os.path.join(capture_dir, "captureengine.exe"),
        os.path.join(capture_dir, "captureengine_elevation_service.exe"),
        os.path.join(capture_dir, "mediaengine.dll"),
        os.path.join(capture_dir, "capture_hook_x64.dll"),
        os.path.join(capture_dir, "VK_LAYER_CE_overlay.dll"),
        os.path.join(capture_dir, "VK_LAYER_CE_gate.dll"),
    ]


def sanitizer_stage_discovered_inputs() -> List[str]:
    return discover_project_inputs(PROJECT_ROOT)


def sanitizer_stage_cache_hit() -> bool:
    return success_manifest_matches(
        SANITIZER_STAGE_MANIFEST,
        discovered_inputs=sanitizer_stage_discovered_inputs(),
    )


def sanitizer_stage_link_inputs() -> List[str]:
    """Recover the exact linker/object/library closure recorded by stage link manifests."""
    return collect_link_manifest_inputs(
        SANITIZER_STAGE_ROOT,
        lambda command, cwd: collect_link_dependency_paths(command, command[0], cwd or PROJECT_ROOT),
    )


def record_sanitizer_stage_success() -> None:
    glslang, spirv_val = get_vulkan_fg_shader_tools()
    discovered, inputs = collect_stage_inputs(
        project_root=PROJECT_ROOT,
        stage_root=SANITIZER_STAGE_ROOT,
        extra_files=[
            get_compiler_exe("x64") or "",
            get_windres_exe("x64"),
            get_llvm_readobj_exe(),
            glslang,
            spirv_val,
            *sanitizer_stage_link_inputs(),
        ],
        extra_roots=[
            os.path.join(FFMPEG_DIR, "lib"),
            os.path.join(FFMPEG_DIR, "bin"),
            os.path.join(MSYS2_DIR, "var", "lib", "pacman", "local"),
        ],
    )
    write_success_manifest(
        SANITIZER_STAGE_MANIFEST,
        discovered_inputs=discovered,
        all_inputs=inputs,
        outputs=sanitizer_stage_outputs(),
    )


def sanitizer_regression_command(ccache_flag: bool, jobs: Optional[int] = None) -> List[str]:
    """Build the isolated sanitizer command; external inputs are already prepared by the parent."""
    cmd = [
        sys.executable,
        os.path.abspath(__file__),
        "--run-tests",
        "--sanitize",
        "--incremental",
        "--sanitize-regression-child",
        "--skip-updates",
        "--concise",
    ]
    if ccache_flag:
        cmd.append("--ccache")
    if jobs:
        cmd.append(f"--jobs={jobs}")
    return cmd


def run_sanitizer_regression_pass(ccache_flag: bool, jobs: Optional[int] = None) -> str:
    """Run a second validation pass with ASan/UBSan + unit tests.

    Returns "passed" on success and "deferred" when the child's only failure was a
    confined test phase (the child aborts with DEFERRED_TEST_FAILURE_EXIT_CODE because
    its isolated stage packages nothing); the caller maps "deferred" onto the gate's
    deferral decision (handle_sanitizer_pass_status below, called from build_cli).
    Raises RuntimeError for any other child failure, exactly like before (review round 1, finding 1).
    """
    cmd = sanitizer_regression_command(ccache_flag, jobs)

    log("=== Running sanitizer regression cadence pass ===")
    sanitizer_start = time.time()
    sanitizer_log = verification_artifact_path("sanitize_regression.log")
    sanitizer_detail_log = verification_artifact_path("sanitize_regression.details.log")
    if sanitizer_log:
        cmd.append(f"--log-file={sanitizer_log}")
    if sanitizer_detail_log:
        cmd.append(f"--detail-log={sanitizer_detail_log}")
    child_env = os.environ.copy()
    child_env["CE_ISOLATED_BUILD_ROOT"] = SANITIZER_STAGE_ROOT
    result = run_logged_subprocess(cmd, cwd=PROJECT_ROOT, env=child_env)
    elapsed = time.time() - sanitizer_start
    if result.returncode == DEFERRED_TEST_FAILURE_EXIT_CODE:
        # The child's only failure was a confined test phase: it aborted immediately
        # with the dedicated code because its isolated stage packages nothing. Report
        # it as deferred (the failure stays recorded) and let the parent gate map it
        # onto its own deferral decision instead of aborting before packaging.
        log(
            "WARNING: sanitizer child test phase failed in a confined environment "
            f"(exit code {result.returncode}); reporting it as deferred so the parent gate can continue."
        )
        record_verification_step(
            "sanitize_regression",
            "deferred",
            duration_seconds=elapsed,
            details={"exit_code": result.returncode, "confined_test_failure": True},
        )
        return "deferred"
    if result.returncode != 0:
        log(f"ERROR: Sanitizer regression pass failed (exit code {result.returncode})")
        record_verification_step(
            "sanitize_regression",
            "failed",
            duration_seconds=elapsed,
            details={"exit_code": result.returncode},
        )
        raise RuntimeError(f"sanitizer regression failed with exit code {result.returncode}")
    log("=== Sanitizer regression cadence pass: OK ===")
    if sanitizer_log:
        record_verification_artifact("sanitize_regression_log", sanitizer_log)
    if sanitizer_detail_log:
        record_verification_artifact("sanitize_regression_detail_log", sanitizer_detail_log)
    record_sanitizer_stage_success()
    record_verification_step("sanitize_regression", "passed", duration_seconds=elapsed)
    return "passed"
