# compile_project: the full product build pipeline (common, hook DLL, mediaengine,
# captureengine) followed by the finalize phase (FG SDK, test apps, vulkan layer,
# licenses, PE hardening, packaging). See build_project_finalize.py for the tail.


# Project-relative hook sources the product hook DLL must NOT compile. Single source of truth for both
# the hook compile set and the tests-only coverage warning. Empty since 2026-10-02: the never-compiled
# D3D12 device/command-queue COM wrappers (MinGW D3D12 headers use a different vtable layout) were deleted.
HOOK_DLL_EXCLUDED_SOURCES: tuple = ()


def should_warn_tests_only_uncovered_source(src_path: str, product_obj_path: str) -> bool:
    """True when a tests-only build will not recompile a modified product source.

    The tests-only compile set covers tests/, common/, mediaengine/, the hook core
    (hook_test_linked_sources()), hook/hooking/hook_system.cpp, and a small captureengine/runtime subset. Every other product source is
    compiled only by the product build; when such a source is newer than its product object (or has
    no product object yet), the focused tests can pass while the product source no longer compiles.
    """
    if not os.path.exists(src_path):
        return False
    if not os.path.exists(product_obj_path):
        return True
    return os.path.getmtime(src_path) > os.path.getmtime(product_obj_path)


def log_tests_only_uncompiled_product_sources() -> None:
    """Warn once per run when modified product sources are outside the tests-only compile set."""
    product_obj_dir = os.path.join(OBJ_DIR, "x64")
    uncovered = []
    covered_captureengine = set(tests_only_captureengine_sources())
    covered_runtime = set(tests_only_runtime_sources())
    test_linked = set(hook_test_linked_sources())
    candidates = ([src for src in hook_dll_sources() if src not in test_linked] + module_sources("captureengine")
                  + module_sources("runtime") + module_sources("frontend"))
    for src in candidates:
        rel_path = os.path.relpath(src, PROJECT_ROOT).replace("\\", "/")
        if rel_path == "hook/hooking/hook_system.cpp":
            continue
        if rel_path in HOOK_DLL_EXCLUDED_SOURCES:
            continue
        if rel_path.startswith("captureengine/") and os.path.basename(src) in covered_captureengine:
            continue
        if rel_path.startswith("runtime/") and os.path.basename(src) in covered_runtime:
            continue
        if rel_path in RUNTIME_FOUNDATION_TEST_SOURCES or rel_path in FRONTEND_TEST_SOURCES:
            continue
        obj = os.path.join(product_obj_dir, os.path.splitext(rel_path)[0] + ".o").replace("\\", "/")
        if should_warn_tests_only_uncovered_source(src, obj):
            uncovered.append(rel_path)
    if not uncovered:
        return
    shown = ", ".join(uncovered[:3])
    more = f" and {len(uncovered) - 3} more" if len(uncovered) > 3 else ""
    log(
        f"WARN: tests-only build does not compile {len(uncovered)} modified product source(s) "
        f"({shown}{more}); run the incremental/clean build or --verify gate to compile them"
    )


def make_hook_ldflags(arch: str, clang_exe: str, mingw_lib: str, std_lib_path: str, vulkan_lib: str) -> List[str]:
    """Hook DLL link flags for one architecture, without the PDB flag (it names the output)."""
    # Use delay-load for graphics DLLs so the hook can load even in games that don't have them
    # This prevents crash during DLL load when injecting into games that don't use D3D12/D3D11/etc
    ldflags_hook: List[str] = [
        "-shared",
        "-static",
    ]
    if IS_LINUX:
        ldflags_hook.extend(["-static-libgcc", "-static-libstdc++"])

    # Add lib path for non-Linux
    if not IS_LINUX:
        if arch == "x86" and std_lib_path:
            ldflags_hook.append("-L" + std_lib_path)
        elif mingw_lib:
            ldflags_hook.append("-L" + mingw_lib)

    ldflags_hook.extend(
        [
            "-ld3d9",
            "-ld3d10",
            "-ld3d11",
            "-ld3dcompiler",
            "-ldxguid",
            "-lws2_32",
            "-lole32",
            "-luuid",
            "-lwinmm",
            "-luser32",
            "-lgdi32",
            "-lopengl32",
            "-lversion",
            "-ldxgi",
            "-ld3d12",
            "-lpdh",
            "-lpsapi",
            "-lavrt",
            "-ldbghelp",
            "-lbcrypt",
            "-lntdll",
            "-ladvapi32",
        ]
    )
    ldflags_hook.append(vulkan_lib)

    ldflags_hook.extend(LD_OPT_FLAGS)
    if arch == "x86" and IS_LINUX:
        ldflags_hook.append("-Wl,--allow-multiple-definition")
    if arch == "x64":
        ldflags_hook.extend(get_x64_linker_flags(clang_exe))

    # LLD linker - use on Windows MSYS2, fallback to default on Linux
    if not IS_LINUX:
        ldflags_hook.extend(["-fuse-ld=lld", "-Wl,--exclude-all-symbols"])
        if arch == "x86":
            ldflags_hook.extend(
                [
                    "--target=i686-w64-mingw32",
                    "--sysroot=" + os.path.join(MSYS2_DIR, "mingw32"),
                    "-stdlib=libstdc++",
                    "-static-libstdc++",
                    "-rtlib=libgcc",
                    "--unwindlib=libgcc",
                    "-lpthread",
                ]
            )
    return ldflags_hook


def make_hook_cflags(arch: str, clang_exe: str) -> List[str]:
    """Hook DLL compile flags for one architecture (the flow-test build derives its flags from these)."""
    # Hook DLL must use conservative arch flags (injected into game processes
    # with unknown CPU support). Replace curr_cflags march/ffast-math flags.
    if arch == "x64":
        hook_base_cflags = make_cpp_cflags(
            HOOK_OPT_FLAGS_X64,
            compiler_exe=clang_exe,
            suppress_microsoft_exception_spec=True,
        )
    else:
        hook_base_cflags = make_cpp_cflags(
            HOOK_OPT_FLAGS_X86,
            compiler_exe=clang_exe,
            arch_flags=(
                [
                    "--target=i686-w64-mingw32",
                    "--sysroot=" + os.path.join(MSYS2_DIR, "mingw32"),
                    "-mstackrealign",
                    "-stdlib=libstdc++",
                ]
                if not IS_LINUX
                else []
            ),
            suppress_microsoft_exception_spec=True,
            enable_cfg=False,
        )

    hk_cflags = (
        hook_base_cflags
        + ["-DVK_NO_PROTOTYPES", "-DBUILDING_CAPTURE_HOOK"]
        + [  # Vulkan hooks now in layer
            # The Streamline SDK headers, for the generation bridge only.
            #
            # The bridge translates a 1.x game's calls into 2.x ones, which means
            # constructing sl::Constants, sl::ResourceTag, sl::DLSSOptions and friends.
            # Hand-mirroring those in the hook DLL is a claim about somebody else's ABI
            # per struct, and the first such mirror (sl::Preferences) was already wrong
            # on its first write - BaseStructure puts `next` at 0 and `structType` at 8,
            # the reverse of how the declaration reads. Using the real headers removes
            # that entire class of bug instead of re-verifying it eight more times.
            #
            # Isolation-aware via FG_SDK_INCLUDE_DIR, and the SDK is prepared before the
            # hook DLL compiles. CE's own `sl*`-prefixed types live in the global
            # namespace, so they do not collide with the SDK's `sl::` ones.
            "-I" + os.path.join(FG_SDK_INCLUDE_DIR, "streamline", "include"),
        ]
    )

    # Add Vulkan headers include path (from MSYS2 on Linux)
    if IS_LINUX:
        vulkan_include = os.path.join(get_linux_msys2_dir(), "clang64", "include")
        if os.path.exists(vulkan_include):
            hk_cflags.extend(["-idirafter", vulkan_include])
    return hk_cflags


def run_test_phase(
    env, test_exe, flow_test_exe, gtest_filter=None, run_python_tools=True, rerun_flow_tests=False,
    full_flow_post_process=False,
) -> bool:
    """Runs the FG flow scenarios on a second thread while the unit tests and the Python self-tests run on this one.

    They share no binaries or files, and the unit tests occupy one core while the scenarios run as processes of their
    own: one after the other, the unit tests only added their time to every gate (96 s of 506 s on 2026-10-24). Both
    always finish, so a failure in one does not hide the other's result."""
    with ThreadPoolExecutor(max_workers=1) as executor:
        flow = executor.submit(run_flow_tests, env, flow_test_exe, gtest_filter, rerun_flow_tests,
                               full_flow_post_process)
        unit_ok = not test_exe or run_tests(env, test_exe, gtest_filter=gtest_filter, run_python_tools=run_python_tools)
        flow_ok = flow.result()
    return unit_ok and flow_ok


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


def compile_project(
    env,
    clang_bin,
    skip_updates=False,
    should_run_tests=False,
    gtest_filter=None,
    tests_only=False,
    externals_prepared=False,
    run_python_tools=True,
    release_jobs_callback=None,
    rerun_flow_tests=False,
    full_flow_post_process=False,
    sanitizer_regression_child=False,
):
    ensure_dirs()
    remove_obsolete_process_loopback_helper_artifacts()
    # Before anything compiles: the media engine and its tests include the bytecode header.
    generate_precompiled_shaders(env)

    if externals_prepared:
        log("Reusing external dependency and FFmpeg preparation completed before sanitizer validation")
    else:
        external_start = time.time()
        compile_custom_ffmpeg(skip_updates=skip_updates)
        record_verification_step(
            "external_preparation",
            "passed",
            duration_seconds=time.time() - external_start,
            details={"skip_updates": skip_updates},
        )
    clang_exe = get_compiler_exe("x64")
    if clang_exe is None:
        log("ERROR: Compiler for x64 not found")
        sys.exit(1)
    pkg_config = shutil.which("pkg-config") if IS_LINUX else os.path.join(clang_bin, "pkg-config.exe")

    cflags = make_cpp_cflags(
        OPT_FLAGS_X64,
        compiler_exe=clang_exe,
        production_build=env.get("CE_PRODUCTION_BUILD") == "1",
    )
    if not compiler_supports_windows_cfg(clang_exe):
        log(
            "Linux MinGW GCC does not support Windows CFG; retaining CET, stack protection, fortify, "
            "ASLR, NX, high-entropy VA, and W^X verification"
        )

    if tests_only:
        log("Tests-only mode: building only unit test dependencies/executable")
        test_exe = compile_tests(
            env,
            clang_exe,
            cflags,
            pkg_config,
            get_unit_test_object_dir(env),
        )
        log_tests_only_uncompiled_product_sources()
        tests_only_flow_exe = None
        if "--flow-tests" in sys.argv:
            setup_fg_sdk_for_host(skip_updates=skip_updates)
            tests_only_flow_exe = build_flow_tests_standalone(env)
        if should_run_tests and not run_test_phase(env, test_exe, tests_only_flow_exe, gtest_filter, run_python_tools,
                                                   rerun_flow_tests, full_flow_post_process):
            sys.exit(1)
        log("Tests-only mode: stopping after unit test build/run")
        return

    # Ensure FG SDK headers (Streamline, FidelityFX) and native runtime DLLs are
    # prepared before compiling hook DLL and test apps.
    setup_fg_sdk_for_host(skip_updates=skip_updates)

    # --- Architecture Loop ---
    arch_targets = ["x64"]
    if env.get("CE_SANITIZE") == "1":
        # MSYS2 currently ships ASan runtime only for x64 clang target.
        # Building x86 sanitizer binaries fails at link time.
        log("Sanitizer mode: skipping x86 targets (ASan runtime unavailable)")
    elif IS_LINUX and not has_linux_x86_compiler():
        log("Linux host: mingw-w64 x86 compiler not found, skipping x86 targets")
    else:
        arch_targets.append("x86")

    flow_test_exe = None
    for arch in arch_targets:
        curr_env = env
        curr_clang_bin = clang_bin
        mingw_lib = ""
        std_lib_path = ""

        curr_obj_dir = os.path.join(OBJ_DIR, arch)
        os.makedirs(curr_obj_dir, exist_ok=True)

        if arch == "x86":
            curr_env, curr_clang_bin = get_env_x86()
            # Propagate build flags that are set on the main env but not copied
            # by get_env_x86() (which starts from a fresh os.environ.copy()).
            propagate_build_control_environment(env, curr_env)

        curr_clang_exe = get_compiler_exe(arch)
        if curr_clang_exe is None:
            log(f"ERROR: Compiler for {arch} not found")
            continue
        curr_pkg_config = shutil.which("pkg-config") if IS_LINUX else os.path.join(curr_clang_bin, "pkg-config.exe")

        if arch == "x64":
            curr_cflags = make_cpp_cflags(
                OPT_FLAGS_X64,
                compiler_exe=curr_clang_exe,
                suppress_microsoft_exception_spec=True,
            )
        else:  # x86
            x86_arch_flags = []
            if not IS_LINUX:
                x86_arch_flags = [
                    "--target=i686-w64-mingw32",
                    "--sysroot=" + os.path.join(MSYS2_DIR, "mingw32"),
                    "-mstackrealign",
                    "-stdlib=libstdc++",
                ]
            curr_cflags = make_cpp_cflags(
                OPT_FLAGS_X86,
                compiler_exe=curr_clang_exe,
                arch_flags=x86_arch_flags,
                suppress_microsoft_exception_spec=True,
                enable_cfg=False,
            )

        if arch == "x64":
            if not IS_LINUX:
                mingw_lib = os.path.join(MSYS2_DIR, "clang64", "lib")

        if arch == "x86":
            if not IS_LINUX:
                try:
                    # Use curr_clang_exe (the x86 clang++ binary) not clang_bin
                    # (which is the x64 bin directory and cannot be executed).
                    cmd = [
                        curr_clang_exe,
                        "-print-libgcc-file-name",
                        "--target=i686-w64-mingw32",
                    ]
                    res = subprocess.check_output(cmd, encoding="utf-8").strip()
                    std_lib_path = os.path.dirname(res)
                except Exception as e:
                    log(f"Warning: Failed to find 32-bit lib path: {e}")
                    std_lib_path = ""
                if not std_lib_path:
                    # Fallback to the known mingw32 lib directory so the linker
                    # can always find the runtime libraries.
                    std_lib_path = os.path.join(MSYS2_DIR, "mingw32", "lib")

        # 1. Compile Common (ImGui removed - using custom overlay)
        log(f"Compiling Common {arch}...")
        common_src = module_sources("common")
        common_objs: List[str] = []
        src_obj_pairs: List[tuple[str, str]] = []
        for src in common_src:
            rel_path = os.path.relpath(src, PROJECT_ROOT)
            obj = os.path.join(curr_obj_dir, os.path.splitext(rel_path)[0] + ".o").replace("\\", "/")
            src_obj_pairs.append((src, obj))
            common_objs.append(obj)
        parallel_compile(curr_env, curr_clang_exe, curr_cflags, src_obj_pairs)

        # 3. Compile Hook DLL
        log(f"Compiling Hook DLL {arch}...")
        hk_src = hook_dll_sources()

        excluded_files = [os.path.join(PROJECT_ROOT, rel.replace("/", os.sep)) for rel in HOOK_DLL_EXCLUDED_SOURCES]
        hk_src = [f for f in hk_src if f not in excluded_files]

        # Custom hook system (VTable + IAT patching, replaces MinHook)

        hk_dll = os.path.join(BIN_DIR, f"capture_hook_{arch}.dll")

        # Get vulkan lib path (use compiler-resolved import library on Linux)
        vulkan_lib = get_linux_vulkan_import_lib_path(arch)
        if vulkan_lib is None:
            if IS_LINUX and arch == "x86":
                log(f"Linux host: skipping Hook DLL {arch} - Vulkan import library unavailable")
                continue
            raise RuntimeError(f"Vulkan import library unavailable for {arch}")

        ldflags_hook = make_hook_ldflags(arch, curr_clang_exe, mingw_lib, std_lib_path, vulkan_lib)
        append_windows_pdb_linker_flag(ldflags_hook, hk_dll)
        hk_cflags = make_hook_cflags(arch, curr_clang_exe)

        hk_objs: List[str] = []
        src_obj_pairs: List[tuple[str, str]] = []
        for src in hk_src:
            rel_path = os.path.relpath(src, PROJECT_ROOT)
            obj = os.path.join(curr_obj_dir, os.path.splitext(rel_path)[0] + ".o").replace("\\", "/")
            src_obj_pairs.append((src, obj))
            hk_objs.append(obj)

        parallel_compile(curr_env, curr_clang_exe, hk_cflags, src_obj_pairs)

        log(f"Linking Hook DLL {arch}...")

        # Robust handling for locked DLLs (e.g. by DataExchangeHost, explorer, etc.)
        if os.path.exists(hk_dll):
            if not safe_delete_file(hk_dll):
                # Even if we can't delete, we can still build if we renamed it
                if os.path.exists(hk_dll):
                    log(f"[Warning] {os.path.basename(hk_dll)} is still locked, build may fail")
                    if is_file_locked(hk_dll):
                        log("[Info] File is actively locked by another process")
                        locking = find_process_locking_file(hk_dll)
                        if locking:
                            log(f"[Info] Locking process: {locking}")

        cmd: List[str] = [curr_clang_exe] + hk_objs + common_objs + ldflags_hook + ["-o", hk_dll]
        # cmd = [curr_clang_exe] + hk_objs + ldflags_hook + ["-o", hk_dll]
        execute_cmd = prepare_command_with_response_file(
            cmd, os.path.join(curr_obj_dir, f"hook_{arch}_link.rsp")
        )
        run_command(execute_cmd, env=curr_env)

        if arch == "x64" and env.get("CE_SANITIZE") != "1":
            flow_test_exe = build_flow_tests(curr_env, curr_clang_exe, hk_cflags, ldflags_hook, hk_src)

        # Verify the built binary contains the correct version
        if os.path.exists(hk_dll):
            record_verification_artifact(f"hook_dll_{arch}", hk_dll)
            try:
                # Use strings to extract version from binary
                import subprocess as sp

                strings_exe = os.path.join(MSYS2_DIR, "clang64", "bin", "strings.exe")
                if not os.path.exists(strings_exe):
                    strings_exe = "strings"  # fallback
                result = sp.run([strings_exe, hk_dll], capture_output=True, text=True, timeout=10)
                expected_version = f"0.1.{CURRENT_BUILD_NUMBER}"
                if expected_version in result.stdout:
                    log(f"[OK] Hook DLL verified: {expected_version}")
                else:
                    version_match = re.search(r"0\.1\.(\d+)", result.stdout)
                    if version_match:
                        embedded_build = int(version_match.group(1))
                        if embedded_build != CURRENT_BUILD_NUMBER:
                            log(
                                f"[WARNING] Version mismatch! Header: build.{CURRENT_BUILD_NUMBER},"
                                f" DLL: build.{embedded_build}"
                            )
                        else:
                            log(f"[OK] Hook DLL verified: build.{embedded_build}")
                    else:
                        log(
                            f"[WARNING] Could not find version string {expected_version} in "
                            f"{os.path.basename(hk_dll)}"
                        )
            except Exception as e:
                log(f"[Warning] Could not verify DLL version: {e}")

        # generate_hash(hk_dll) # Removed in favor of embedded hash header

        # 4. MediaEngine (x64 only for now as requested)
        if arch == "x64":
            log("Compiling MediaEngine x64...")
            me_src = module_sources("mediaengine")
            if me_src:
                # Get FFmpeg flags
                if IS_LINUX:
                    ffmpeg_flags, ffmpeg_import_libs = get_linux_ffmpeg_build_flags(curr_env, curr_pkg_config)
                else:
                    # Use local FFmpeg on Windows
                    env_ffmpeg = curr_env.copy()
                    env_ffmpeg["PKG_CONFIG_PATH"] = get_windows_ffmpeg_pkg_config_path(
                        env_ffmpeg.get("PKG_CONFIG_PATH", "")
                    )

                    pkgs = ffmpeg_pkg_config_names()
                    # Compile flags only: the link names the import libraries below, and -L/-l on a compile are
                    # unused arguments clang warns about in every unit (clang-tidy reads these commands).
                    pkg_cmd = [curr_pkg_config, "--cflags"] + pkgs

                    ffmpeg_flags_raw = run_command(pkg_cmd, env=env_ffmpeg).strip().split()
                    ffmpeg_flags: List[str] = [f for f in ffmpeg_flags_raw if f not in ["-ldl", "-lshaderc_shared"]]
                    ffmpeg_lib_dir = os.path.join(FFMPEG_DIR, "lib")
                    ffmpeg_import_libs: List[str] = [
                        ffmpeg_import_library(ffmpeg_lib_dir, library)
                        for library in ("avformat", "avcodec", "swresample", "swscale", "avutil")
                    ]

                # For shared build, linking usually requires -Lpath -lavcodec.
                # We need to make sure the DLLs are findable at runtime.
                # FFmpeg shared libraries stay isolated under bin/ffmpeg.
                # captureengine/app/mediaengine_loader.cpp sets SetDllDirectoryA(<exeDir>\ffmpeg)
                # before loading mediaengine.dll, so these delay-loaded imports resolve from there.

                me_dll = os.path.join(BIN_DIR, "mediaengine.dll")
                me_lib = os.path.join(BIN_DIR, "libmediaengine.dll.a")

                me_ldflags: List[str] = [
                    "-shared",
                    "-static",
                    "-static-libgcc",
                    "-static-libstdc++",
                    "-Wl,--gc-sections",
                    "-Wl,--allow-multiple-definition",
                    "-lole32",
                    "-lmfplat",
                    "-lmfuuid",
                    "-lbcrypt",
                    "-lsecur32",
                    "-lshlwapi",
                    "-lpsapi",
                    "-lws2_32",
                    "-luser32",
                    "-ld3d11",
                    "-ldxgi",
                    "-lmmdevapi",
                    "-lversion",
                    "-lwinmm",
                    "-lavrt",
                    "-luuid",
                    "-lsetupapi",
                    "-lcfgmgr32",
                    "-ladvapi32",
                    "-lgdi32",
                ]
                me_ldflags.extend(LD_OPT_FLAGS)
                me_ldflags.extend(get_x64_linker_flags(curr_clang_exe))
                if curr_env.get("CE_DISABLE_LTO") != "1":
                    # LTO disabled for mediaengine: on MinGW/clang, LTO can strip
                    # exception handling tables needed for D3D11 SEH exception catching
                    pass  # me_ldflags.append("-flto") - DISABLED for D3D11 exception safety
                if any(flag.startswith("-fsanitize=") for flag in curr_cflags):
                    me_ldflags.append("-fsanitize=address,undefined")
                # Don't strip sections for mediaengine - needed for exception handling tables
                # --gc-sections strips .eh_frame/.gcc_except_table, preventing catch(...) from working
                me_ldflags.append("-Wl,--no-gc-sections")
                me_ldflags.append(f"-Wl,--out-implib,{me_lib}")
                append_windows_pdb_linker_flag(me_ldflags, me_dll)

                me_cflags = curr_cflags + ["-DMEDIAENGINE_EXPORTS"] + ffmpeg_flags
                # Remove LTO from mediaengine: on MinGW/clang, LTO strips exception handling
                # tables needed to catch D3D11's SEH exceptions (0xE06D7363) from OpenSharedFence
                # and other D3D11 APIs. These functions throw instead of returning HRESULT errors.
                me_cflags = [f for f in me_cflags if not f.startswith("-flto")]
                me_objs: List[str] = []
                src_obj_pairs: List[tuple[str, str]] = []
                strict_fp_src_obj_pairs: List[tuple[str, str]] = []
                for src in me_src:
                    rel_path = os.path.relpath(src, PROJECT_ROOT)
                    obj = os.path.join(curr_obj_dir, os.path.splitext(rel_path)[0] + ".o").replace("\\", "/")
                    if os.path.basename(src) in STRICT_FP_MEDIA_SOURCES:
                        strict_fp_src_obj_pairs.append((src, obj))
                    else:
                        src_obj_pairs.append((src, obj))
                    me_objs.append(obj)
                parallel_compile(curr_env, curr_clang_exe, me_cflags, src_obj_pairs)
                parallel_compile(
                    curr_env,
                    curr_clang_exe,
                    me_cflags + get_strict_fp_flags(curr_clang_exe),
                    strict_fp_src_obj_pairs,
                )

                log("Linking MediaEngine x64...")
                temp_me_dll = os.path.join(curr_obj_dir, "mediaengine.tmp.dll")
                safe_delete_file(temp_me_dll)
                cmd: List[str] = (
                    [curr_clang_exe] + me_objs + common_objs + me_ldflags + ffmpeg_import_libs + ["-o", temp_me_dll]
                )
                execute_cmd = prepare_command_with_response_file(
                    cmd, os.path.join(curr_obj_dir, "mediaengine_link.rsp")
                )
                run_command(execute_cmd, env=curr_env)
                if not safe_copy_file(temp_me_dll, me_dll):
                    log("ERROR: Failed to place mediaengine.dll (destination may be locked)")
                    sys.exit(1)
                safe_delete_file(temp_me_dll)
                record_verification_artifact("mediaengine_dll", me_dll)
                # generate_hash(me_dll) # MediaEngine doesn't need hash check for injection
                # Note: mediaengine.dll is output directly to BIN_DIR (main folder)
                # It acts as a bridge to FFmpeg DLLs in ffmpeg/ subfolder

                # Copy FFmpeg DLLs to bin/ffmpeg/ for runtime (Linux)
                if IS_LINUX:
                    log("Copying FFmpeg DLLs to bin/ffmpeg/...")
                    ffmpeg_bin_src = os.path.join(get_linux_ffmpeg_root(), "bin")
                    ffmpeg_bin_dst = os.path.join(BIN_DIR, "ffmpeg")
                    sync_ffmpeg_runtime_dlls(
                        ffmpeg_bin_src,
                        ffmpeg_bin_dst,
                        LINUX_FFMPEG_RUNTIME_DEPS,
                        [os.path.join(get_linux_msys2_dir(), "clang64", "bin")] + get_linux_mingw_runtime_dirs(arch),
                        ffmpeg_suffix="",
                    )

    # Always compile unit-test sources so compile_commands.json contains
    # authoritative entries for tests even on non-test builds. Execute the test
    # binary only when explicitly requested.
    # The concurrent sanitizer cadence child reserves a share of the worker
    # budget; once it has finished, the remaining stages (tests, captureengine,
    # test apps, vulkan layer) may use the full worker count again.
    if release_jobs_callback is not None:
        release_jobs_callback()
    # The setup program is built before the tests run: the Python self-tests drive the
    # freshly linked stub (tools/tests/test_installer_native.py, test_installer_ui.py), and
    # building it afterwards would test the previous build's binary.
    compile_installer(env, clang_exe, cflags)
    test_exe = compile_tests(
        env,
        clang_exe,
        cflags,
        pkg_config,
        get_unit_test_object_dir(env),
    )
    if should_run_tests and not run_test_phase(env, test_exe, flow_test_exe, gtest_filter, run_python_tools,
                                               rerun_flow_tests, full_flow_post_process):
        # Review round 1: defer only when this run would actually package a setup
        # installer (full product run on Windows); confined runs that produce no setup
        # artifact keep the old immediate abort - with the dedicated exit code for the
        # sanitizer regression child so the parent gate can defer instead of aborting.
        defer_or_abort_test_phase_failure(
            packaging_eligible=should_package_outputs(
                tests_only=tests_only,
                no_build=False,  # compile_project is never invoked for --no-build runs
                sanitize=env.get("CE_SANITIZE") == "1",
                isolated_root=bool(ISOLATED_BUILD_ROOT),
                skip_package=env.get("CE_SKIP_PACKAGE") == "1",
            )
            and IS_WINDOWS,
            sanitizer_regression_child=sanitizer_regression_child,
        )

    # 5. CaptureEngine (x64 only for now)
    log("Compiling CaptureEngine x64...")
    # The product executable is the role host plus the frontend; the runtime reaches it only as cengine.dll.
    ce_src = module_sources("captureengine") + module_sources("frontend")
    if ce_src:
        ce_exe = os.path.join(BIN_DIR, "captureengine.exe")
        me_lib = os.path.join(BIN_DIR, "libmediaengine.dll.a")
        ce_obj_dir = os.path.join(OBJ_DIR, "x64")
        if IS_LINUX:
            ce_ffmpeg_cflags, _ = get_linux_ffmpeg_build_flags(env, pkg_config)
        else:
            env_ffmpeg = env.copy()
            env_ffmpeg["PKG_CONFIG_PATH"] = get_windows_ffmpeg_pkg_config_path(env_ffmpeg.get("PKG_CONFIG_PATH", ""))
            pkgs = ffmpeg_pkg_config_names()
            ce_ffmpeg_cflags: List[str] = run_command([pkg_config, "--cflags"] + pkgs, env=env_ffmpeg).strip().split()

        ce_objs: List[str] = []
        src_obj_pairs: List[tuple[str, str]] = []
        strict_fp_src_obj_pairs: List[tuple[str, str]] = []
        for src in ce_src:
            if "screen_capture.cpp" in src:
                continue
            rel_path = os.path.relpath(src, PROJECT_ROOT)
            obj = os.path.join(ce_obj_dir, os.path.splitext(rel_path)[0] + ".o").replace("\\", "/")
            if os.path.basename(src) in STRICT_FP_SCREENSHOT_SOURCES:
                strict_fp_src_obj_pairs.append((src, obj))
            else:
                src_obj_pairs.append((src, obj))
            ce_objs.append(obj)
        # The frontend imports the C ABI from cengine.dll (include/cengine/ declarations are dllimport).
        parallel_compile(env, clang_exe, cflags + ce_ffmpeg_cflags, src_obj_pairs)
        parallel_compile(
            env,
            clang_exe,
            cflags + ce_ffmpeg_cflags + get_strict_fp_flags(clang_exe),
            strict_fp_src_obj_pairs,
        )
        verify_frontend_uses_only_the_c_api([obj for src, obj in src_obj_pairs if is_frontend_source(src)])

        # Resource file
        rc_file = os.path.join(PROJECT_ROOT, "captureengine", "captureengine.rc")
        rc_obj = os.path.join(ce_obj_dir, "captureengine", "captureengine.res.o").replace("\\", "/")
        if os.path.exists(rc_file):
            windres = get_windres_exe("x64")
            log("Compiling resource file (manifest)...")
            cmd = [windres, rc_file, "-o", rc_obj]
            run_command(cmd, env=env, cwd=os.path.join(PROJECT_ROOT, "captureengine"))
            ce_objs.append(rc_obj)

        log("Linking CaptureEngine x64...")
        ffmpeg_lib_dir = os.path.join(get_linux_ffmpeg_root(), "lib") if IS_LINUX else os.path.join(FFMPEG_DIR, "lib")
        # Libraries, delay-loads and LTO/sanitizer flags: shared with cengine.dll, which links the runtime
        # against exactly the same set.
        ce_link_flags: List[str] = []
        ce_link_flags.extend(
            [
                "-ld3d11",
                "-ldxgi",
                "-luser32",
                "-lshell32",
                "-lshlwapi",
                "-lpsapi",
                "-lwinmm",
                "-lavrt",
                # The app hosts the loopback web UI on its own server thread (frontend/webui/webui_transport_win.cpp).
                "-lws2_32",
                "-lruntimeobject",
                "-lole32",
                "-loleaut32",
                "-luuid",
                "-lwindowscodecs",
                "-ldbghelp",
                "-lwbemuuid",
                "-lbcrypt",
                "-lwintrust",
                "-lpdh",
                "-lversion",
                "-lntdll",
                "-ladvapi32",
                "-ltdh",
                # FFmpeg for HDR screenshot encoding (AVIF via libaom) — delay-loaded so SetDllDirectory works
                ffmpeg_import_library(ffmpeg_lib_dir, "avformat"),
                ffmpeg_import_library(ffmpeg_lib_dir, "avcodec"),
                ffmpeg_import_library(ffmpeg_lib_dir, "avutil"),
                # swscale for the desktop-user agent's thumbnail op: one decoded keyframe is converted from its own pixel
                # format to the BGRA the picture encoder takes (frontend/agent/agent_thumbnail_image.cpp), and it is the
                # only scaler this build has - FFmpeg is built without libavfilter.
                ffmpeg_import_library(ffmpeg_lib_dir, "swscale"),
                # swresample for the agent's media_segment op: the audio of a chosen track is converted to the layout and
                # rate the segment is encoded at, and a mix of every track is summed in one format
                # (frontend/agent/agent_segment_audio.cpp).
                ffmpeg_import_library(ffmpeg_lib_dir, "swresample"),
            ]
        )
        if not IS_LINUX:
            ffmpeg_runtime_names = resolve_ffmpeg_runtime_dll_names(os.path.join(FFMPEG_DIR, "bin"))
            ce_link_flags.extend(
                f"-Wl,--delayload={ffmpeg_runtime_names[prefix]}"
                for prefix in ("avformat", "avcodec", "avutil", "swscale", "swresample")
            )
        if env.get("CE_DISABLE_LTO") != "1":
            ce_link_flags.append("-flto")
        if any(flag.startswith("-fsanitize=") for flag in cflags):
            ce_link_flags.append("-fsanitize=address,undefined")
        # Don't link mediaengine.dll on Linux - load dynamically instead
        if not IS_LINUX:
            ce_link_flags.append(me_lib)
        # Delay-load only works with MSYS2's lld on Windows
        # On Linux, we need to copy FFmpeg DLLs to main folder or use LoadLibrary
        if not IS_LINUX:
            ce_link_flags.append("-Wl,--delayload,mediaengine.dll")
            ce_link_flags.append("-ldelayimp")
        # x64 common objects
        x64_common_objs = [
            os.path.join(OBJ_DIR, "x64", os.path.relpath(s, PROJECT_ROOT).replace(".cpp", ".o"))
            for s in common_sources()
        ]
        # cengine.dll first: the executable links its import library. Delay-loaded, so only the app (controller
        # mode) maps it; the helper roles never load the runtime.
        cengine_import_lib = compile_cengine_dll(env, clang_exe, cflags, ce_ffmpeg_cflags, ce_link_flags,
                                                 x64_common_objs)
        ce_ldflags: List[str] = ["-mwindows", "-static", "-static-libgcc", "-static-libstdc++"]
        ce_ldflags.extend(LD_OPT_FLAGS)
        ce_ldflags.extend(get_x64_linker_flags(clang_exe))
        ce_ldflags.extend(get_executable_dll_search_link_flags(clang_exe))
        ce_ldflags.extend(ce_link_flags)
        ce_ldflags.extend([cengine_import_lib, "-Wl,--delayload,cengine.dll"])
        append_windows_pdb_linker_flag(ce_ldflags, ce_exe)
        temp_ce_exe = os.path.join(ce_obj_dir, "captureengine.tmp.exe")
        safe_delete_file(temp_ce_exe)
        cmd: List[str] = [clang_exe] + ce_objs + x64_common_objs + ce_ldflags + ["-o", temp_ce_exe]
        # Deep checkouts (worktrees) push this object list past the Windows command-line limit.
        run_command(prepare_command_with_response_file(cmd, os.path.join(ce_obj_dir, "captureengine_link.rsp")), env=env)
        if not safe_copy_file(temp_ce_exe, ce_exe):
            log("ERROR: Failed to place captureengine.exe (destination may be locked)")
            sys.exit(1)
        safe_delete_file(temp_ce_exe)
        record_verification_artifact("captureengine_exe", ce_exe)

        stale_layer_register_exe = os.path.join(BIN_DIR, "vulkan_layer_register.exe")
        if os.path.exists(stale_layer_register_exe):
            if safe_delete_file(stale_layer_register_exe):
                log("Removed stale vulkan_layer_register.exe")

    compile_elevation_service(env, clang_exe, cflags)

    # compile_custom_ffmpeg() already synchronized the complete runtime closure
    # before compilation. Re-verify that final bundle here without deleting and
    # recopying the same DLLs a second time.
    if not IS_LINUX:
        ffmpeg_bin_dst = os.path.join(BIN_DIR, "ffmpeg")
        objdump_exe = os.path.join(MSYS2_DIR, "clang64", "bin", "llvm-objdump.exe")
        verify_pe_import_closure(ffmpeg_bin_dst, objdump_exe, logger=log)
        verify_private_ffmpeg_names(ffmpeg_bin_dst, FFMPEG_BUILD_SUFFIX, FFMPEG_LIBRARIES, logger=log)
        remove_redundant_root_runtime_dlls(
            BIN_DIR,
            WINDOWS_FFMPEG_RUNTIME_DEPS + WINDOWS_FFMPEG_OPTIONAL_RUNTIME_DEPS,
        )
        if env.get("CE_SANITIZE") == "1":
            sync_windows_sanitizer_runtime_dlls(BIN_DIR)
        else:
            remove_stale_windows_sanitizer_runtime_dlls(BIN_DIR)

    _finalize_project_build(env, clang_exe, cflags, skip_updates)
