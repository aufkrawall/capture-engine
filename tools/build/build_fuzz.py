
# The fuzz stage (`--run-fuzz`, llm-wiki/fuzzing.md): the harness registry, the libFuzzer build and the
# bounded run of every registered target. Split out of build_packaging.py, which it shares a namespace with.

# Each harness must declare its seed corpus. A missing entry fails the stage rather
# than fuzzing from an empty corpus, which is how the original harnesses rotted
# unnoticed: they were never built, never run, and their corpora were empty.
FUZZ_TARGET_CORPUS = {
    "fuzz_elevation_protocol.cpp": "elevation_protocol",
    "fuzz_config_parser.cpp": "config",
    "fuzz_hardware_sensor_protocol.cpp": "hardware_sensor_protocol",
    "fuzz_ipc_deserialize.cpp": "ipc",
    "fuzz_runtime_config_argument.cpp": "runtime_config_argument",
    "fuzz_startup_imports.cpp": "startup_imports",
    "fuzz_pe_file_exports.cpp": "pe_file_exports",
    "fuzz_settings_edit.cpp": "settings_edit",
    # The web UI's two parsers: the JSON reader (request bodies, prefs, agent frames) and the HTTP request parser.
    "fuzz_webui_json.cpp": "webui_json",
    "fuzz_webui_http.cpp": "webui_http",
    # The desktop-user agent's frame codec: the bytes the tray and the agent exchange over their pipe.
    "fuzz_webui_agent_protocol.cpp": "webui_agent_protocol",
    # The game-manifest parsers the discovery agent calls: Steam's VDF, Epic's .item JSON, the launcher XML subset and
    # Battle.net's product.db. One corpus, because the harness drives all four with the same bytes.
    "fuzz_game_manifests.cpp": "game_manifests",
}

# A harness that targets a frontend unit links that unit itself: the common/ tree it gets by default is the
# runtime's, and the web UI's parsers are deliberately not part of it (llm-wiki/webui.md, invariant 1).
FUZZ_TARGET_EXTRA_SOURCES = {
    "fuzz_webui_json": ("frontend/webui/webui_json_read.cpp", "frontend/webui/webui_json_write.cpp"),
    "fuzz_webui_http": ("frontend/webui/webui_http_parse.cpp", "frontend/webui/webui_http_response.cpp"),
    # The codec is one translation unit with no Win32 dependency, so the harness links exactly it and nothing else.
    "fuzz_webui_agent_protocol": ("frontend/agent/agent_protocol.cpp",),
    # The Epic manifest reader reuses the web UI's JSON reader, so that source comes along with the four parsers.
    "fuzz_game_manifests": (
        "frontend/agent/discovery_vdf.cpp",
        "frontend/agent/discovery_epic.cpp",
        "frontend/agent/discovery_xml.cpp",
        "frontend/agent/discovery_battlenet.cpp",
        "frontend/webui/webui_json_read.cpp",
    ),
}

# libFuzzer instrumentation must be requested manually: the clang driver rejects
# -fsanitize=fuzzer for the x86_64-w64-windows-gnu target even though the runtime
# archive ships with the toolchain.
FUZZ_COVERAGE_FLAGS = [
    "-fsanitize-coverage=inline-8bit-counters,trace-cmp,trace-div,trace-gep,pc-table",
]

# Two narrowly-scoped ASan relaxations, both for reports that arise entirely outside
# project code on this MinGW toolchain and were verified to contain no project frames:
#   detect_container_overflow=0  MSYS2 ships a non-instrumented libc++, so mixing it
#                                with instrumented TUs reports false container
#                                overflows inside libFuzzer's own corpus reader.
#   intercept_strlen=0           ASan's strlen interceptor fires on ucrtbase/ntdll
#                                internal buffers during libFuzzer driver start-up.
# Heap use-after-free, double-free, and out-of-bounds detection stay fully enabled.
FUZZ_ASAN_OPTIONS = "detect_container_overflow=0:intercept_strlen=0"


def find_libfuzzer_archive() -> Optional[str]:
    """Locate libclang_rt.fuzzer for the host clang; None when unavailable."""
    pattern = os.path.join(MSYS2_DIR, "clang64", "lib", "clang", "*", "lib", "windows", "libclang_rt.fuzzer-x86_64.a")
    matches = sorted(glob.glob(pattern))
    return matches[-1] if matches else None


def run_fuzz_targets(env, max_total_time: int) -> None:
    """Build and run every libFuzzer harness in tests/fuzz against its seed corpus."""
    fuzz_src_dir = os.path.join(PROJECT_ROOT, "tests", "fuzz")
    harnesses = sorted(glob.glob(os.path.join(fuzz_src_dir, "*.cpp")))
    if not harnesses:
        log("ERROR: --run-fuzz was requested but tests/fuzz contains no harness")
        record_verification_step("fuzz", "failed", details={"reason": "no_harness"})
        sys.exit(2)

    if IS_LINUX:
        log("ERROR: fuzz targets require the native Windows Clang toolchain")
        record_verification_step("fuzz", "failed", details={"reason": "unsupported_host"})
        sys.exit(2)

    clang_exe = get_compiler_exe("x64")
    if clang_exe is None:
        log("ERROR: x64 compiler discovery failed; cannot build fuzz targets")
        record_verification_step("fuzz", "failed", details={"reason": "missing_compiler"})
        sys.exit(2)

    fuzzer_archive = find_libfuzzer_archive()
    if not fuzzer_archive:
        # Fail closed. A silently skipped fuzz stage is the exact failure this
        # infrastructure exists to prevent.
        log("ERROR: libclang_rt.fuzzer-x86_64.a not found in the MSYS2 Clang toolchain")
        record_verification_step("fuzz", "failed", details={"reason": "missing_libfuzzer"})
        sys.exit(2)

    log(f"=== Building fuzz targets ({len(harnesses)}) ===")
    fuzz_start = time.time()
    obj_dir = os.path.join(OBJ_DIR, "x64-fuzz")
    out_dir = os.path.join(BUILD_DIR, "fuzz")
    os.makedirs(out_dir, exist_ok=True)

    base_cflags = [
        "-std=c++20",
        "-g",
        "-O1",
        "-fno-omit-frame-pointer",
        "-fsanitize=address",
        "-DCE_FUZZING",
        "-I" + PROJECT_ROOT,
    ] + FUZZ_COVERAGE_FLAGS

    # Link the whole common/ tree rather than a hand-maintained per-harness source
    # list. A curated list silently rots when the code under test grows a new
    # dependency, which is precisely how the previous harnesses stopped linking.
    compile_tasks = []
    common_objs = []
    for src in common_sources():
        rel_path = os.path.relpath(src, PROJECT_ROOT)
        obj = os.path.join(obj_dir, os.path.splitext(rel_path)[0] + ".o").replace("\\", "/")
        compile_tasks.append((base_cflags, src, obj))
        common_objs.append(obj)

    harness_objs = {}
    for src in harnesses:
        name = os.path.splitext(os.path.basename(src))[0]
        obj = os.path.join(obj_dir, "tests", "fuzz", name + ".o").replace("\\", "/")
        compile_tasks.append((base_cflags, src, obj))
        harness_objs[src] = obj

    # The frontend units a harness names are compiled from the same source the product build uses.
    extra_objs_by_harness = {}
    extra_objs = set()
    for name, sources in FUZZ_TARGET_EXTRA_SOURCES.items():
        objs = []
        for rel_path in sources:
            obj = os.path.join(obj_dir, os.path.splitext(rel_path)[0] + ".fuzz.o").replace("\\", "/")
            # Two harnesses may name one unit (the JSON reader): it is compiled once and linked into both.
            if obj not in extra_objs:
                extra_objs.add(obj)
                compile_tasks.append((base_cflags, os.path.join(PROJECT_ROOT, rel_path), obj))
            objs.append(obj)
        extra_objs_by_harness[name] = objs

    # ParseBridgeMessage is intentionally owned by the controller-side plugin
    # implementation rather than the common/ tree linked into every product.
    sensor_plugin_obj = os.path.join(obj_dir, "captureengine", "sensor_plugin.fuzz.o").replace("\\", "/")
    compile_tasks.append(
        (base_cflags + ["-DCE_ELEVATION_SERVICE=1"], os.path.join(PROJECT_ROOT, "captureengine", "sensors", "sensor_plugin.cpp"), sensor_plugin_obj)
    )
    hotspot_obj = os.path.join(obj_dir, "captureengine", "gpu_hotspot.fuzz.o").replace("\\", "/")
    compile_tasks.append(
        (base_cflags, os.path.join(PROJECT_ROOT, "captureengine", "sensors", "gpu_hotspot.cpp"), hotspot_obj)
    )

    # These sanitizer/coverage compilations must not reach compile_commands.json:
    # they cover the same common/*.cpp files as the product build and would replace
    # the real product flags in the LSP and clang-tidy view of those sources.
    compile_commands_snapshot = list(COMPILE_COMMANDS)
    try:
        parallel_compile_varied(env, clang_exe, compile_tasks)
    finally:
        COMPILE_COMMANDS[:] = compile_commands_snapshot

    fuzz_ldflags = [
        "-fsanitize=address",
        "-lshlwapi",
        "-lbcrypt",
        "-ladvapi32",
        "-lole32",
        "-luser32",
        "-lshell32",
        "-lversion",
        "-lpsapi",
        "-ldxgi",
        "-ld3d11",
        "-ldxguid",
        "-lgdi32",
        "-lwinmm",
        "-ldbghelp",
        "-lshcore",
        "-luuid",
        "-lpdh",
    ]

    executables = {}
    for src, obj in harness_objs.items():
        name = os.path.splitext(os.path.basename(src))[0]
        exe = os.path.join(out_dir, name + ".exe")
        support_objs = [sensor_plugin_obj, hotspot_obj] if name == "fuzz_hardware_sensor_protocol" else []
        support_objs = support_objs + extra_objs_by_harness.get(name, [])
        run_command(
            [clang_exe, obj] + support_objs + common_objs + [fuzzer_archive] + fuzz_ldflags + ["-o", exe], env=env
        )
        executables[src] = exe
    log(f"Fuzz targets built: {len(executables)}")

    # libFuzzer binaries resolve libc++/ASan from the toolchain, not the product bundle.
    fuzz_env = env.copy()
    clang_bin = os.path.join(MSYS2_DIR, "clang64", "bin")
    fuzz_env["PATH"] = clang_bin + os.pathsep + fuzz_env.get("PATH", "")
    fuzz_env["ASAN_OPTIONS"] = FUZZ_ASAN_OPTIONS

    results = {}
    for src, exe in sorted(executables.items()):
        harness_name = os.path.basename(src)
        corpus_name = FUZZ_TARGET_CORPUS.get(harness_name)
        if not corpus_name:
            log(f"ERROR: fuzz harness {harness_name} has no seed corpus registered in FUZZ_TARGET_CORPUS")
            record_verification_step(
                "fuzz",
                "failed",
                details={"reason": "unregistered_harness", "harness": harness_name},
            )
            sys.exit(2)
        corpus_dir = os.path.join(fuzz_src_dir, "corpus", corpus_name)
        seeds = [f for f in glob.glob(os.path.join(corpus_dir, "*")) if os.path.isfile(f)]
        if not seeds:
            log(f"ERROR: fuzz corpus {corpus_dir} is empty; refusing to fuzz without seeds")
            record_verification_step("fuzz", "failed", details={"reason": "empty_corpus", "corpus": corpus_name})
            sys.exit(2)

        target_name = os.path.splitext(harness_name)[0]
        log(f"Fuzzing {target_name} for {max_total_time}s ({len(seeds)} seed(s))...")
        artifact_dir = verification_artifact_path(f"fuzz_{corpus_name}") or os.path.join(
            out_dir, f"artifacts_{corpus_name}"
        )
        os.makedirs(artifact_dir, exist_ok=True)
        # libFuzzer writes newly discovered units into the FIRST corpus directory and
        # treats later ones as read-only seeds. Keep generated units in a scratch dir
        # so the committed seed corpus stays a curated, reviewable test asset.
        scratch_corpus = os.path.join(out_dir, f"corpus_{corpus_name}")
        os.makedirs(scratch_corpus, exist_ok=True)
        cmd = [
            exe,
            f"-max_total_time={max_total_time}",
            "-print_final_stats=1",
            f"-artifact_prefix={os.path.join(artifact_dir, '')}",
            scratch_corpus,
            corpus_dir,
        ]
        result = run_logged_subprocess(cmd, cwd=out_dir, env=fuzz_env)
        write_process_diagnostics_artifact(f"fuzz_{corpus_name}_diagnostics", f"fuzz_{corpus_name}.log", cmd, result)
        executed = 0
        match = re.search(r"stat::number_of_executed_units:\s*(\d+)", result.stdout or "")
        if match:
            executed = int(match.group(1))
        results[target_name] = {"exit_code": result.returncode, "executed_units": executed}

        if result.returncode != 0:
            log(f"ERROR: fuzz target {target_name} failed (exit code {result.returncode})")
            log(f"Reproducer and complete output: {artifact_dir}")
            record_verification_step(
                "fuzz",
                "failed",
                duration_seconds=time.time() - fuzz_start,
                details={"target": target_name, "results": results},
            )
            record_verification_coverage("fuzz", "failed")
            sys.exit(result.returncode)

        # A target that links and starts but never reaches the harness body would
        # pass silently and rebuild the original blind spot; require real execution.
        if executed <= 0:
            log(f"ERROR: fuzz target {target_name} executed no units; it never reached LLVMFuzzerTestOneInput")
            record_verification_step(
                "fuzz",
                "failed",
                duration_seconds=time.time() - fuzz_start,
                details={"target": target_name, "reason": "no_units_executed", "results": results},
            )
            record_verification_coverage("fuzz", "failed")
            sys.exit(2)
        log(f"Fuzz target {target_name}: OK ({executed} units executed)")

    elapsed = time.time() - fuzz_start
    log("=== Fuzz targets passed ===")
    record_verification_step("fuzz", "passed", duration_seconds=elapsed, details={"results": results})
    record_verification_coverage("fuzz", f"x64_libfuzzer_asan_{max_total_time}s")
