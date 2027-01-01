# SPDX-License-Identifier: MIT
# Copyright (c) 2026 aufkrawall

# build.py executes its fragments via exec, so its module attributes exist only
# at runtime; pyright cannot see them through the facade.
# pyright: reportAttributeAccessIssue=false

import os
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import build


class PackagingTests(unittest.TestCase):
    def test_corresponding_source_stages_patched_ffmpeg_and_verified_libiconv_inputs(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "ffmpeg-repo"
            downloads = root / "downloads"
            destination = root / "stage" / "ffmpeg-corresponding-source"
            resolved_commit = "a" * 40
            (source / ".git").mkdir(parents=True)
            downloads.mkdir()
            (source / "configure").write_text("synthetic source", encoding="utf-8")
            (source / ".git" / "private").write_text("not packaged", encoding="utf-8")
            libiconv = next(
                item for item in build.FFMPEG_DEPENDENCY_MANIFEST_DATA["dependencies"] if item["name"] == "libiconv"
            )
            upstream_name = os.path.basename(libiconv["upstream_source_url"])
            for name in (upstream_name, libiconv["source_package"], libiconv["source_package"] + ".sig"):
                (downloads / name).write_bytes(name.encode("utf-8"))

            hashes = {
                upstream_name: libiconv["upstream_source_sha256"],
                libiconv["source_package"]: libiconv["source_package_sha256"],
            }
            command_results = [resolved_commit, resolved_commit, "", ""] + [
                "" for _ in (Path(build.PROJECT_ROOT) / "tools" / "patches" / "ffmpeg").glob("*.patch")
            ]
            with patch.object(build.shutil, "which", return_value="git"), patch.object(
                build, "run_command", side_effect=command_results
            ), patch.object(build, "normalize_custom_patch_targets", return_value=[]), patch.object(
                build, "sha256_file", side_effect=lambda path: hashes[Path(path).name]
            ):
                copied = build._stage_ffmpeg_corresponding_source(
                    str(source), str(downloads), str(destination)
                )

            self.assertIn("ffmpeg/configure", copied)
            self.assertIn("SOURCE_MANIFEST.txt", copied)
            self.assertTrue((destination / "captureengine-build-inputs" / "build.py").is_file())
            self.assertTrue((destination / "libiconv-source" / upstream_name).is_file())
            self.assertFalse((destination / "ffmpeg" / ".git").exists())
            manifest = (destination / "SOURCE_MANIFEST.txt").read_text(encoding="utf-8")
            self.assertIn(f"FFmpeg source ref: {build.FFMPEG_SOURCE_REF}", manifest)
            self.assertIn(f"FFmpeg commit: {resolved_commit}", manifest)

    def test_corresponding_source_refuses_a_dirty_ffmpeg_checkout(self) -> None:
        resolved_commit = "b" * 40
        with tempfile.TemporaryDirectory() as temporary, patch.object(
            build.shutil, "which", return_value="git"
        ), patch.object(
            build, "run_command", side_effect=[resolved_commit, resolved_commit, " M libavcodec/example.c"]
        ):
            with self.assertRaisesRegex(RuntimeError, "checkout is dirty"):
                build._stage_ffmpeg_corresponding_source(temporary, temporary, os.path.join(temporary, "stage"))

    def test_corresponding_source_resolves_annotated_tag_to_peeled_commit(self) -> None:
        peeled = "c" * 40
        with patch.object(build, "run_command", return_value=peeled + "\n") as run_command:
            self.assertEqual(build.resolve_ffmpeg_source_commit("git", "repo"), peeled)
        self.assertEqual(
            run_command.call_args.args[0],
            ["git", "-C", "repo", "rev-parse", "--verify", f"{build.FFMPEG_SOURCE_REF}^0"],
        )

    def test_captureengine_staging_excludes_local_state_and_uses_clean_config(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "installed" / "captureengine"
            destination = root / "stage" / "captureengine"
            clean_config = root / "config.ini.template"
            (source / "ffmpeg").mkdir(parents=True)
            (source / "licenses").mkdir(parents=True)
            (source / "plugins" / "LibreHardwareMonitor").mkdir(parents=True)
            (source / "logs" / "session").mkdir(parents=True)
            (source / "bak").mkdir()
            (source / "captureengine.exe").write_bytes(b"exe")
            (source / "captureengine.pdb").write_bytes(b"pdb")
            (source / "ffmpeg" / "avcodec.dll").write_bytes(b"dll")
            (source / "licenses" / "LibreHardwareMonitor_NOTICE.txt").write_text(
                "first-party integration notice", encoding="utf-8"
            )
            (source / "plugins" / "LibreHardwareMonitor" / "CaptureEngine.LibreHardwareMonitor.ps1").write_text(
                "retired bridge script", encoding="utf-8"
            )
            (source / "plugins" / "LibreHardwareMonitor" / "README.txt").write_text(
                "setup", encoding="utf-8"
            )
            (source / "plugins" / "LibreHardwareMonitor" / "LibreHardwareMonitorLib.dll").write_bytes(
                b"pinned third-party runtime"
            )
            (source / "plugins" / "LibreHardwareMonitor" / "System.Memory.dll").write_bytes(
                b"pinned third-party runtime"
            )
            (source / "plugins" / "LibreHardwareMonitor" / "LibreHardwareMonitor.exe").write_bytes(
                b"user-supplied"
            )
            (source / "plugins" / "LibreHardwareMonitor" / "LICENSE.txt").write_text(
                "user-supplied", encoding="utf-8"
            )
            (source / "plugins" / "LibreHardwareMonitor" / "installed-files.json").write_text(
                "{}", encoding="utf-8"
            )
            (source / "logs" / "session" / "captureengine.log").write_text("private", encoding="utf-8")
            (source / "bak" / "config.ini").write_text("private", encoding="utf-8")
            (source / "config.ini").write_text("user-specific", encoding="utf-8")
            (source / "captureengine.exe.old.123").write_bytes(b"stale")
            (source / "nul").write_text("stale", encoding="utf-8")
            clean_config.write_text("clean-default", encoding="utf-8")

            copied = build._stage_captureengine_package(str(source), str(destination), str(clean_config))

            self.assertIn("captureengine.exe", copied)
            self.assertIn("ffmpeg/avcodec.dll", copied)
            self.assertIn("licenses/LibreHardwareMonitor_NOTICE.txt", copied)
            self.assertIn("plugins/LibreHardwareMonitor/README.txt", copied)
            # The bridge is compiled into captureengine.exe. A leftover copy of
            # the retired script in a user's installation must not be packaged.
            self.assertNotIn("plugins/LibreHardwareMonitor/CaptureEngine.LibreHardwareMonitor.ps1", copied)
            self.assertFalse(
                (destination / "plugins" / "LibreHardwareMonitor" / "CaptureEngine.LibreHardwareMonitor.ps1").exists()
            )
            self.assertEqual((destination / "config.ini").read_text(encoding="utf-8"), "clean-default")
            self.assertFalse((destination / "logs").exists())
            self.assertFalse((destination / "bak").exists())
            self.assertFalse((destination / "captureengine.exe.old.123").exists())
            # The pinned runtime files are installed by the build and do ship.
            self.assertIn("plugins/LibreHardwareMonitor/LibreHardwareMonitorLib.dll", copied)
            self.assertIn("plugins/LibreHardwareMonitor/System.Memory.dll", copied)
            # Anything else in that directory does not, including build state and
            # whatever a user dropped in beside it.
            self.assertFalse((destination / "plugins" / "LibreHardwareMonitor" / "LICENSE.txt").exists())
            self.assertFalse(
                (destination / "plugins" / "LibreHardwareMonitor" / "LibreHardwareMonitor.exe").exists()
            )
            self.assertFalse(
                (destination / "plugins" / "LibreHardwareMonitor" / "installed-files.json").exists()
            )
            self.assertNotIn("nul", copied)
            self.assertNotIn("nul", [path.name.lower() for path in destination.iterdir()])

    def test_testapp_staging_is_first_party_only_and_keeps_x86_separate(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "installed" / "testapp"
            destination = root / "stage" / "testapps"
            note = root / "THIRD_PARTY_RUNTIME_REQUIREMENTS.txt"
            config = root / "testappconfig.ini"
            (source / "x86").mkdir(parents=True)
            for relative in (
                "sample.exe",
                "sample.pdb",
                "x86/sample.exe",
                "x86/sample.pdb",
                "sl.interposer.dll",
                "sample.log",
                "sample.exe.link-cache.json",
            ):
                path = source / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(relative.encode("utf-8"))
            note.write_text("requirements", encoding="utf-8")
            config.write_text("default-config", encoding="utf-8")

            with patch.object(build, "PACKAGED_X64_TEST_APPS", ("sample",)), patch.object(
                build, "PACKAGED_X86_TEST_APPS", ("sample",)
            ), patch.object(build, "IS_WINDOWS", False):
                copied = build._stage_testapps_package(
                    str(source), str(destination), str(note), str(config)
                )

            self.assertEqual(
                copied,
                [
                    "THIRD_PARTY_RUNTIME_REQUIREMENTS.txt",
                    "sample.exe",
                    "sample.pdb",
                    "testappconfig.ini",
                    "x86/sample.exe",
                    "x86/sample.pdb",
                    "x86/testappconfig.ini",
                ],
            )
            self.assertEqual((destination / "testappconfig.ini").read_text(encoding="utf-8"), "default-config")
            self.assertEqual(
                (destination / "x86" / "testappconfig.ini").read_text(encoding="utf-8"), "default-config"
            )
            self.assertFalse(any(path.suffix.lower() == ".dll" for path in destination.rglob("*")))
            self.assertFalse((destination / "sample.log").exists())
            self.assertFalse((destination / "sample.exe.link-cache.json").exists())

    def test_testapp_staging_ships_default_config_only_for_staged_architectures(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "installed" / "testapp"
            destination = root / "stage" / "testapps"
            note = root / "THIRD_PARTY_RUNTIME_REQUIREMENTS.txt"
            config = root / "testappconfig.ini"
            (source / "x86").mkdir(parents=True)
            (source / "sample.exe").write_bytes(b"exe")
            (source / "x86" / "sample.exe").write_bytes(b"exe-x86")
            note.write_text("requirements", encoding="utf-8")
            config.write_text("default-config", encoding="utf-8")

            with patch.object(build, "PACKAGED_X64_TEST_APPS", ("sample",)), patch.object(
                build, "PACKAGED_X86_TEST_APPS", ()
            ), patch.object(build, "IS_WINDOWS", False):
                copied = build._stage_testapps_package(
                    str(source), str(destination), str(note), str(config)
                )

            self.assertIn("testappconfig.ini", copied)
            self.assertNotIn("x86/testappconfig.ini", copied)
            self.assertEqual((destination / "testappconfig.ini").read_text(encoding="utf-8"), "default-config")
            self.assertFalse((destination / "x86").exists())

    def test_testapp_staging_fails_closed_without_default_config(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "installed" / "testapp"
            destination = root / "stage" / "testapps"
            note = root / "THIRD_PARTY_RUNTIME_REQUIREMENTS.txt"
            missing_config = root / "missing" / "testappconfig.ini"
            source.mkdir(parents=True)
            (source / "sample.exe").write_bytes(b"exe")
            note.write_text("requirements", encoding="utf-8")

            with patch.object(build, "PACKAGED_X64_TEST_APPS", ("sample",)), patch.object(
                build, "PACKAGED_X86_TEST_APPS", ()
            ), patch.object(build, "IS_WINDOWS", False):
                with self.assertRaisesRegex(RuntimeError, "default config template is missing"):
                    build._stage_testapps_package(
                        str(source), str(destination), str(note), str(missing_config)
                    )

    def test_cmake_creates_a_verified_7z_with_one_root_folder(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            stage = root / "stage"
            package_root = stage / "captureengine"
            package_root.mkdir(parents=True)
            (package_root / "captureengine.exe").write_bytes(b"exe")
            archive = root / "captureengine.7z"

            members = build._create_7z_archive(
                build._get_cmake_archiver(),
                str(stage),
                "captureengine",
                str(archive),
            )

            self.assertTrue(archive.is_file())
            self.assertIn("captureengine/captureengine.exe", members)
            self.assertTrue(all(member == "captureengine" or member.startswith("captureengine/") for member in members))

    def test_testapps_archive_ships_default_config_in_both_folders(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "installed" / "testapp"
            stage = root / "stage"
            note = root / "THIRD_PARTY_RUNTIME_REQUIREMENTS.txt"
            config = root / "testappconfig.ini"
            archive = root / "testapps.7z"
            (source / "x86").mkdir(parents=True)
            for relative in ("sample.exe", "x86/sample.exe"):
                path = source / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(relative.encode("utf-8"))
            note.write_text("requirements", encoding="utf-8")
            config.write_text("default-config", encoding="utf-8")

            with patch.object(build, "PACKAGED_X64_TEST_APPS", ("sample",)), patch.object(
                build, "PACKAGED_X86_TEST_APPS", ("sample",)
            ), patch.object(build, "IS_WINDOWS", False):
                build._stage_testapps_package(
                    str(source), str(stage / "testapps"), str(note), str(config)
                )
                members = build._create_7z_archive(
                    build._get_cmake_archiver(), str(stage), "testapps", str(archive)
                )

            self.assertIn("testapps/testappconfig.ini", members)
            self.assertIn("testapps/x86/testappconfig.ini", members)

    def test_runtime_note_maps_every_requested_feature_to_root_dlls(self) -> None:
        note = Path(build.TESTAPP_RUNTIME_NOTE).read_text(encoding="utf-8")
        for required in (
            "Put every DLL listed below directly in this testapps folder",
            "amd_fidelityfx_framegeneration_dx12.dll",
            "amd_fidelityfx_upscaler_dx12.dll",
            "amd_fidelityfx_vk.dll",
            "sl.interposer.dll",
            "sl.dlss.dll",
            "sl.dlss_g.dll",
            "sl.reflex.dll",
            "nvngx_dlss.dll",
            "nvngx_dlssg.dll",
            "_nvngx.dll",
        ):
            self.assertIn(required, note)

    def test_product_build_packages_only_after_binary_verification(self) -> None:
        source = build.read_source_text()
        verify_index = source.index(
            'log("Verified PE mitigations, architecture, section permissions, effective CFG, imports, and PDBs")'
        )
        complete_index = source.index('log("Build Complete.")', verify_index)
        # The finalize tail no longer serializes packaging: privacy scrub and
        # PE verification stay in the finalize phase, while build_cli schedules
        # the archives only after the build step recorded and runs them
        # concurrently with the advisory lint pass.
        self.assertNotIn("package_build_outputs()", source[verify_index:complete_index])
        self.assertIn(
            'env.get("CE_SANITIZE") == "1" or ISOLATED_BUILD_ROOT', source[verify_index:complete_index]
        )
        build_step = source.index('record_verification_step(\n        "build",')
        submit_index = source.index(
            "package_future = package_executor.submit(package_build_outputs, portable_archives_flag)", build_step
        )
        lint_call = source.index("run_lint(env, advisory=True)", submit_index)
        self.assertLess(submit_index, lint_call)
        self.assertIn("should_package_outputs(", source)

    def test_fatal_lint_exit_waits_for_concurrent_packaging(self) -> None:
        source = build.read_source_text()
        submit_index = source.index(
            "package_future = package_executor.submit(package_build_outputs, portable_archives_flag)"
        )
        lint_index = source.index("if lint_flag:", submit_index)
        package_wait_index = source.index("if package_future is not None:", lint_index)
        lint_block = source[lint_index:package_wait_index]
        self.assertIn("except SystemExit as error:", lint_block)
        self.assertIn("lint_exit = error", lint_block)
        self.assertIn("raise lint_exit", source[package_wait_index:])

    def test_output_packaging_policy_excludes_non_shippable_runs(self) -> None:
        self.assertTrue(
            build.should_package_outputs(
                tests_only=False,
                no_build=False,
                sanitize=False,
                isolated_root=False,
                skip_package=False,
            )
        )
        for excluded in (
            {"tests_only": True},
            {"no_build": True},
            {"sanitize": True},
            {"isolated_root": True},
            {"skip_package": True},
        ):
            kwargs = {
                "tests_only": False,
                "no_build": False,
                "sanitize": False,
                "isolated_root": False,
                "skip_package": False,
            }
            kwargs.update(excluded)
            self.assertFalse(build.should_package_outputs(**kwargs))

    def test_package_names_carry_the_build_number_and_supersede_older_builds(self) -> None:
        self.assertEqual(build.versioned_package_name("captureengine.7z", 6900), "captureengine-0.1.6900.7z")
        self.assertEqual(
            build.versioned_package_name("captureengine-setup.exe", 6900), "captureengine-setup-0.1.6900.exe"
        )
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            names = (
                "captureengine.7z",
                "captureengine-0.1.6800.7z",
                "captureengine-0.1.6900.7z",
                "captureengine-setup-0.1.6800.exe",
                "testapps-0.1.6800.7z",
            )
            for name in names:
                (root / name).write_bytes(b"x")
            build._remove_superseded_packages("captureengine.7z", str(root / "captureengine-0.1.6900.7z"))
            self.assertEqual(
                sorted(entry.name for entry in root.iterdir()),
                ["captureengine-0.1.6900.7z", "captureengine-setup-0.1.6800.exe", "testapps-0.1.6800.7z"],
            )

    def test_package_cleanup_is_scoped_to_workspace_temp(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            workspace_temp = Path(temporary) / "workspace-temp"
            inside = workspace_temp / "package-staging"
            outside = Path(temporary) / "outside"
            with patch.object(build, "WORKSPACE_TEMP_DIR", str(workspace_temp)):
                self.assertEqual(build._validate_workspace_cleanup_target(str(inside)), os.path.abspath(inside))
                with self.assertRaisesRegex(RuntimeError, "outside the workspace temp"):
                    build._validate_workspace_cleanup_target(str(outside))
                with self.assertRaisesRegex(RuntimeError, "outside the workspace temp"):
                    build._validate_workspace_cleanup_target(str(workspace_temp))

    # The license sources of the libraries linked statically into the FFmpeg DLLs (libcengine 11 part 4).
    STATIC_LICENSE_SOURCES = (
        "libiconv/COPYING.LIB", "libiconv/libcharset/COPYING.LIB", "libvpl/LICENSE", "opus/COPYING",
        "libc++/LICENSE", "libunwind/LICENSE", "libva/COPYING", "svt-av1/LICENSE", "svt-av1/PATENTS.md",
        "aom/LICENSE", "aom/PATENTS", "libwinpthread/COPYING",
    )

    def write_static_dependency_licenses(self, license_root: Path) -> None:
        for relative in self.STATIC_LICENSE_SOURCES:
            path = license_root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(f"{relative}\n", encoding="utf-8")

    def test_amf_header_license_is_packaged_without_a_runtime_dll(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            licenses = root / "licenses"
            ffmpeg = root / "ffmpeg"
            amf_license = root / "msys64/clang64/share/licenses/amf-headers/LICENSE"
            licenses.mkdir()
            ffmpeg.mkdir()
            amf_license.parent.mkdir(parents=True)
            amf_license.write_text("AMF license and standards notice\n", encoding="utf-8")
            (ffmpeg / "avcodec-ce-63.dll").write_bytes(b"test")
            self.write_static_dependency_licenses(root / "runtime-licenses")

            with patch.object(build, "get_host_msys2_dir", return_value=str(root / "msys64")), patch.object(
                build, "get_msys_license_root", return_value=str(root / "runtime-licenses")
            ):
                build.copy_bundled_runtime_licenses(str(licenses), str(ffmpeg))

            self.assertEqual(
                (licenses / "MIT_AMF-Headers.txt").read_text(encoding="utf-8"),
                "AMF license and standards notice\n",
            )

    def test_statically_linked_dependency_licenses_ship_with_ffmpeg_without_their_dlls(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            licenses = root / "licenses"
            ffmpeg = root / "ffmpeg"
            amf_license = root / "msys64/clang64/share/licenses/amf-headers/LICENSE"
            licenses.mkdir()
            ffmpeg.mkdir()
            amf_license.parent.mkdir(parents=True)
            amf_license.write_text("AMF\n", encoding="utf-8")
            (ffmpeg / "avcodec-ce-63.dll").write_bytes(b"test")
            self.write_static_dependency_licenses(root / "runtime-licenses")

            with patch.object(build, "get_host_msys2_dir", return_value=str(root / "msys64")), patch.object(
                build, "get_msys_license_root", return_value=str(root / "runtime-licenses")
            ):
                build.copy_bundled_runtime_licenses(str(licenses), str(ffmpeg))

            for shipped in ("BSD-3-Clause_libopus.txt", "LGPLv2.1_libiconv.txt", "MIT_libvpl.txt",
                            "BSD-2-Clause_libaom.txt", "BSD-3-Clause-Clear_svt-av1.txt",
                            "Apache-2.0_with_LLVM-exception_llvm-runtime.txt", "MIT_libva.txt",
                            "Mingw-w64-runtime_libwinpthread.txt"):
                self.assertTrue((licenses / shipped).is_file(), shipped)

    def test_missing_amf_header_license_fails_packaging_closed(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            licenses = root / "licenses"
            ffmpeg = root / "ffmpeg"
            licenses.mkdir()
            ffmpeg.mkdir()
            (ffmpeg / "avcodec-63.dll").write_bytes(b"test")

            with patch.object(build, "get_host_msys2_dir", return_value=str(root / "missing-msys64")), patch.object(
                build, "get_msys_license_root", return_value=str(root / "runtime-licenses")
            ):
                with self.assertRaisesRegex(RuntimeError, "Missing bundled build-time license source"):
                    build.copy_bundled_runtime_licenses(str(licenses), str(ffmpeg))


class ConfinedDeferralTests(unittest.TestCase):
    """Review round 1 findings 1-3: confined test-phase failures defer only when a setup
    installer would actually be produced, the sanitizer child signals them with a dedicated
    exit code, and the gate never claims an installer that does not exist."""

    def setUp(self) -> None:
        log_patcher = patch.object(build, "log")
        log_patcher.start()
        self.addCleanup(log_patcher.stop)
        self.addCleanup(setattr, build, "DEFERRED_TEST_FAILURE", build.DEFERRED_TEST_FAILURE)
        self.addCleanup(setattr, build, "VERIFICATION_FINAL_EXIT_CODE", build.VERIFICATION_FINAL_EXIT_CODE)
        build.DEFERRED_TEST_FAILURE = False

    def test_confinement_markers(self) -> None:
        with patch.dict(os.environ, {}, clear=True):
            self.assertFalse(build.is_confined_environment())
        with patch.dict(os.environ, {"RR_SANDBOXED": "1"}, clear=True):
            self.assertTrue(build.is_confined_environment())
        with patch.dict(os.environ, {"RR_SANDBOXED": "0"}, clear=True):
            self.assertFalse(build.is_confined_environment())
        with patch.dict(os.environ, {"RR_SANDBOXED": "false"}, clear=True):
            self.assertFalse(build.is_confined_environment())
        with patch.dict(os.environ, {"CE_CONFINED": "1"}, clear=True):
            self.assertTrue(build.is_confined_environment())

    def test_confined_failure_defers_only_when_packaging_eligible(self) -> None:
        # Finding 3a: confined + packaging eligible defers (flag set, no SystemExit).
        with patch.dict(os.environ, {"RR_SANDBOXED": "1"}, clear=True):
            build.defer_or_abort_test_phase_failure(packaging_eligible=True, sanitizer_regression_child=False)
            self.assertTrue(build.DEFERRED_TEST_FAILURE)
        build.DEFERRED_TEST_FAILURE = False
        # Finding 3b: every packaging exclusion keeps the immediate exit-1 abort.
        for excluded_kwargs in (
            {"tests_only": True},
            {"no_build": True},
            {"sanitize": True},
            {"isolated_root": True},
            {"skip_package": True},
        ):
            kwargs = {
                "tests_only": False,
                "no_build": False,
                "sanitize": False,
                "isolated_root": False,
                "skip_package": False,
            }
            kwargs.update(excluded_kwargs)
            self.assertFalse(build.should_package_outputs(**kwargs), excluded_kwargs)
            with patch.dict(os.environ, {"RR_SANDBOXED": "1"}, clear=True):
                with self.assertRaises(SystemExit) as raised:
                    build.defer_or_abort_test_phase_failure(
                        packaging_eligible=build.should_package_outputs(**kwargs) and build.IS_WINDOWS,
                        sanitizer_regression_child=False,
                    )
                self.assertEqual(raised.exception.code, 1, excluded_kwargs)
                self.assertFalse(build.DEFERRED_TEST_FAILURE, excluded_kwargs)

    def test_unconfined_failure_still_exits_1(self) -> None:
        with patch.dict(os.environ, {}, clear=True):
            with self.assertRaises(SystemExit) as raised:
                build.defer_or_abort_test_phase_failure(packaging_eligible=True, sanitizer_regression_child=False)
            self.assertEqual(raised.exception.code, 1)
            self.assertFalse(build.DEFERRED_TEST_FAILURE)

    def test_sanitizer_child_exits_with_the_dedicated_code(self) -> None:
        # Finding 1: the isolated child packages nothing, so it aborts immediately -
        # but with the dedicated code so the parent can defer instead of aborting.
        with patch.dict(os.environ, {"RR_SANDBOXED": "1"}, clear=True):
            with self.assertRaises(SystemExit) as raised:
                build.defer_or_abort_test_phase_failure(packaging_eligible=False, sanitizer_regression_child=True)
            self.assertEqual(raised.exception.code, build.DEFERRED_TEST_FAILURE_EXIT_CODE)
            self.assertNotEqual(raised.exception.code, 1)
            self.assertFalse(build.DEFERRED_TEST_FAILURE)

    def _fake_subprocess_result(self, returncode: int):
        class _Result:
            pass

        result = _Result()
        result.returncode = returncode
        return result

    def _run_sanitizer_pass_with_returncode(self, returncode: int):
        with patch.object(build, "sanitizer_regression_command", return_value=["build.py", "--sanitize"]), patch.object(
            build, "verification_artifact_path", return_value=None
        ), patch.object(
            build, "run_logged_subprocess", return_value=self._fake_subprocess_result(returncode)
        ), patch.object(
            build, "record_verification_step"
        ) as record, patch.object(build, "record_sanitizer_stage_success"), patch.object(
            build, "record_verification_artifact"
        ):
            status = build.run_sanitizer_regression_pass(ccache_flag=False)
        return status, record

    def test_sanitizer_child_exit_code_mapping(self) -> None:
        # Finding 3c: the deferred code maps to "deferred" (no raise), any other
        # nonzero code still aborts with RuntimeError, 0 passes.
        status, record = self._run_sanitizer_pass_with_returncode(build.DEFERRED_TEST_FAILURE_EXIT_CODE)
        self.assertEqual(status, "deferred")
        record.assert_any_call(
            "sanitize_regression",
            "deferred",
            duration_seconds=unittest.mock.ANY,
            details={"exit_code": build.DEFERRED_TEST_FAILURE_EXIT_CODE, "confined_test_failure": True},
        )
        with self.assertRaises(RuntimeError):
            self._run_sanitizer_pass_with_returncode(1)
        with self.assertRaises(RuntimeError):
            self._run_sanitizer_pass_with_returncode(2)
        status, _record = self._run_sanitizer_pass_with_returncode(0)
        self.assertEqual(status, "passed")

    def test_parent_maps_the_deferred_status(self) -> None:
        # Finding 3c, both parent paths share this mapping helper.
        build.handle_sanitizer_pass_status("deferred", packaging_eligible=True)
        self.assertTrue(build.DEFERRED_TEST_FAILURE)
        build.DEFERRED_TEST_FAILURE = False
        with self.assertRaises(SystemExit) as raised:
            build.handle_sanitizer_pass_status("deferred", packaging_eligible=False)
        self.assertEqual(raised.exception.code, 1)
        self.assertFalse(build.DEFERRED_TEST_FAILURE)
        build.handle_sanitizer_pass_status("passed", packaging_eligible=False)  # no-op, no exit
        self.assertFalse(build.DEFERRED_TEST_FAILURE)

    def test_deferred_gate_result_reports_the_artifact_honestly(self) -> None:
        # Finding 3d: deferred + artifact present -> exit 1 with the installer message;
        # deferred + artifact missing -> exit 1 with the no-installer message.
        with tempfile.TemporaryDirectory() as temporary:
            with patch.object(build, "PACKAGE_OUTPUT_DIR", temporary), patch.object(
                build, "CURRENT_BUILD_NUMBER", 7904
            ):
                artifact = Path(temporary) / build.versioned_package_name(build.SETUP_PACKAGE_NAME)
                self.assertEqual(artifact.name, "captureengine-setup-0.1.7904.exe")
                with self.assertRaises(SystemExit) as raised:
                    build.finalize_deferred_gate_result()
                self.assertEqual(raised.exception.code, 1)
                logged = "\n".join(str(call.args[0]) for call in build.log.call_args_list)
                self.assertIn("No setup installer was", logged)
                self.assertEqual(build.VERIFICATION_FINAL_EXIT_CODE, 1)

                build.log.reset_mock()
                artifact.write_bytes(b"setup")
                with self.assertRaises(SystemExit) as raised:
                    build.finalize_deferred_gate_result()
                self.assertEqual(raised.exception.code, 1)
                logged = "\n".join(str(call.args[0]) for call in build.log.call_args_list)
                self.assertIn("installer was", logged)
                self.assertIn("still produced at", logged)
                self.assertNotIn("No setup installer was", logged)

    def test_deferral_wiring_source_pins(self) -> None:
        # Both parent paths map the deferred status; compile_project gates the deferral
        # on packaging eligibility; end-of-main checks the artifact before claiming one.
        source = build.read_source_text()
        self.assertGreaterEqual(source.count("handle_sanitizer_pass_status("), 3)  # def + 2 parent paths
        self.assertIn("DEFERRED_TEST_FAILURE_EXIT_CODE", source)
        compile_start = source.index("def compile_project(")
        # Main-path test phase (the tests-only branch uses tests_only_flow_exe and keeps
        # the strict abort); the eligibility expression lives in the defer call arguments,
        # so the pinned region runs through the defer call up to the next build stage.
        phase_call = source.index("run_test_phase(env, test_exe, flow_test_exe", compile_start)
        helper_call = source.index("defer_or_abort_test_phase_failure(", phase_call)
        self.assertLess(phase_call, helper_call)
        between = source[phase_call : source.index("# 5. CaptureEngine", phase_call)]
        self.assertIn("should_package_outputs(", between)
        self.assertIn("IS_WINDOWS", between)
        self.assertIn("sanitizer_regression_child=sanitizer_regression_child", between)
        end_of_main = source[source.index("if DEFERRED_TEST_FAILURE:") :]
        self.assertIn("finalize_deferred_gate_result()", end_of_main)
        self.assertIn("os.path.isfile(setup_artifact)", source)


if __name__ == "__main__":
    unittest.main()
