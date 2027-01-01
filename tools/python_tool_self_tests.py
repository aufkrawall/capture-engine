"""Parallel execution for build.py's Python tooling regression suites."""

from __future__ import annotations

import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, replace
from typing import List, Mapping, Optional, Sequence


@dataclass(frozen=True)
class ToolSelfTestResult:
    name: str
    command: Sequence[str]
    returncode: Optional[int]
    stdout: str
    stderr: str
    elapsed: float
    launch_errors: tuple[OSError, ...] = ()


def _commands(project_root: str, python_executable: str) -> List[tuple[str, List[str]]]:
    def unittest_command(module: str) -> List[str]:
        return [python_executable, "-m", "unittest", "-v", f"tools.tests.{module}"]

    def self_test_command(*relative_path: str) -> List[str]:
        return [python_executable, os.path.join(project_root, "tools", *relative_path), "--self-test"]

    return [
        ("ffmpeg_patch_utils", unittest_command("test_ffmpeg_patch_utils")),
        ("ffmpeg_dependencies", unittest_command("test_ffmpeg_dependencies")),
        ("ffmpeg_pin_check", unittest_command("test_ffmpeg_pin_check")),
        ("dependency_pgp", unittest_command("test_dependency_pgp")),
        ("build_flag_policy", unittest_command("test_build_flags") + ["tools.tests.test_fuzz_invocation_policy"]),
        ("sharpen_shader_generation", unittest_command("test_sharpen_shader_generation")),
        ("build_gate_composition", unittest_command("test_build_gate_composition")),
        ("python_tool_self_test_launches", unittest_command("test_python_tool_self_tests")),
        ("build_resume_policy", unittest_command("test_build_resume")),
        ("build_tests_only_coverage", unittest_command("test_build_tests_only_coverage")),
        ("life_sign", unittest_command("test_life_sign")),
        ("flow_failure_logs", unittest_command("test_flow_failure_logs")),
        ("verification_retention", unittest_command("test_verification_retention")),
        ("runtime_dll_sync", unittest_command("test_runtime_dll_sync")),
        ("build_gtest_link_inputs", unittest_command("test_build_gtest_link_inputs")),
        # The app delay-loads every FFmpeg runtime DLL so WinMain can register ffmpeg/ first; a static one fails at
        # launch, before any code runs. This reads the built exe's import table to keep that true.
        ("build_ffmpeg_delayload", unittest_command("test_build_ffmpeg_delayload")),
        ("build_testapp_tasks", unittest_command("test_build_testapp_tasks")),
        ("build_precompiled_shaders", unittest_command("test_build_shaders")),
        ("pe_hardening_policy", unittest_command("test_pe_hardening")),
        ("vulkan_layer_exports", unittest_command("test_vulkan_layer_exports")),
        ("cengine_exports_check", unittest_command("test_check_cengine_exports")),
        ("sdk_outside_repo_staging", unittest_command("test_run_sdk_outside_repo")),
        ("integration_helper_modes", unittest_command("test_integration_helper_modes")),
        ("clang_tidy_baseline_scope", unittest_command("test_clang_tidy_baseline")),
        ("clang_tidy_cache", unittest_command("test_clang_tidy_cache")),
        ("verification_parallelism", unittest_command("test_verification_parallelism")),
        ("verification_stage_cache", unittest_command("test_verification_stage_cache")),
        ("file_size_baseline", unittest_command("test_file_size_baseline")),
        ("source_line_length_baseline", unittest_command("test_source_line_length_baseline")),
        ("build_lint_policy", unittest_command("test_build_lint_policy")),
        ("module_boundary_policy", unittest_command("test_module_boundaries")),
        ("module_boundary_gates", unittest_command("test_module_boundary_gates")),
        ("webui_assets", unittest_command("test_webui_assets")),
        ("webui_e2e", unittest_command("test_webui_e2e")),
        ("webui_rules", unittest_command("test_webui_value_formats") +
         ["tools.tests.test_webui_page_rules", "tools.tests.test_webui_encoder_rows",
          "tools.tests.test_webui_audio_devices", "tools.tests.test_webui_sensor_times"]),
        ("module_boundary_tree", [python_executable, os.path.join(project_root, "tools", "check_module_boundaries.py"),
                                  "--json"]),
        ("module_depth", [python_executable, os.path.join(project_root, "tools", "analysis", "module_depth.py")]),
        ("winrt_blocking_wait_policy", unittest_command("test_winrt_blocking_waits")),
        ("winrt_blocking_wait_tree", [python_executable,
                                      os.path.join(project_root, "tools", "check_winrt_blocking_waits.py")]),
        ("git_clean_paths", unittest_command("test_git_clean")),
        ("privacy_paths", unittest_command("test_privacy_paths")),
        ("workflow_security", unittest_command("test_workflow_security")),
        ("source_splitter", unittest_command("test_source_splitter")),
        ("build_packaging", unittest_command("test_packaging")),
        ("installer_payload", unittest_command("test_installer_payload")),
        ("installer_build", unittest_command("test_installer_build")),
        ("installer_native", unittest_command("test_installer_native")),
        ("installer_ui", unittest_command("test_installer_ui")),
        ("changelog_policy", unittest_command("test_changelog")),
        ("machine_lock", unittest_command("test_machine_lock")),
        ("git_mirror", unittest_command("test_git_mirror")),
        ("toolchain_state", unittest_command("test_toolchain_state")),
        ("stable_release", unittest_command("test_stable_release")),
        ("lhm_plugin_acquisition", unittest_command("test_lhm_plugin")),
        ("log_digest", self_test_command("log_digest.py")),
        ("dump_triage", self_test_command("dump_triage.py")),
        ("etl_stall_digest", unittest_command("test_etl_stall_digest")),
        ("dwm_flood_digest", unittest_command("test_dwm_flood_digest")),
        ("analyze_av_sync_stimulus", self_test_command("analysis", "analyze_av_sync_stimulus.py")),
        ("analyze_capture_av", self_test_command("analysis", "analyze_capture_av.py")),
        ("capture_av_self_test_dispatch", unittest_command("test_capture_av_self_test_dispatch")),
        ("run_av_sync_matrix", self_test_command("analysis", "run_av_sync_matrix.py")),
        (
            "vulkan_layer_participation_runner",
            [
                python_executable,
                os.path.join(project_root, "testapp", "run_vulkan_layer_participation.py"),
                "--self-test",
            ],
        ),
    ]


def run_tool_self_tests(
    *,
    project_root: str,
    python_executable: str = sys.executable,
    env: Optional[Mapping[str, str]] = None,
    jobs: int,
    exclude: Sequence[str] = (),
) -> List[ToolSelfTestResult]:
    commands = [item for item in _commands(project_root, python_executable) if item[0] not in exclude]
    child_env = dict(os.environ if env is None else env)
    # A nested sandbox - this repository's own shell sandbox, or a CI container - has Chromium's GPU process
    # killed with STATUS_ACCESS_DENIED, and the browser then aborts before it writes its DevTools port, so the
    # webui_e2e tests could never pass there. That suite loads only the fixture's own loopback page, so inside a
    # sandbox it may start the browser without its own sandbox; outside one the default posture stays. The
    # question is asked of the environment the child actually receives, not of ours: a caller that passes an
    # explicit environment gets exactly that environment.
    if child_env.get("RR_SANDBOXED") == "1":
        child_env.setdefault("CE_WEBUI_BROWSER_NO_SANDBOX", "1")

    def run_one(item: tuple[str, List[str]]) -> ToolSelfTestResult:
        name, command = item
        started = time.monotonic()
        try:
            process = subprocess.Popen(
                command,
                env=child_env,
                cwd=project_root,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                encoding="utf-8",
                errors="replace",
            )
        except OSError as error:
            return ToolSelfTestResult(name, command, None, "", "", time.monotonic() - started,
                                      (error.with_traceback(None),))
        with process:
            stdout, stderr = process.communicate()
        return ToolSelfTestResult(
            name, command, process.returncode, stdout or "", stderr or "", time.monotonic() - started,
        )

    workers = max(1, min(jobs, len(commands)))
    with ThreadPoolExecutor(max_workers=workers) as executor:
        results = list(executor.map(run_one, commands))

    # A denied spawn never entered the suite. Try it once without competing children,
    # with the same permissions and environment. A launched suite's exit code is final.
    if workers > 1:
        for index, result in enumerate(results):
            if result.launch_errors and isinstance(result.launch_errors[0], PermissionError):
                retried = run_one(commands[index])
                results[index] = replace(retried, elapsed=result.elapsed + retried.elapsed,
                                         launch_errors=result.launch_errors + retried.launch_errors)
    return results
