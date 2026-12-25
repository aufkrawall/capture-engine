import json
import shutil
import tempfile
import unittest
from pathlib import Path
from typing import Optional
from unittest import mock

import build
from tools.verification_retention import prune_verification_runs


def make_run(root: Path, minute: int, success: Optional[bool] = True) -> str:
    """One run folder; success=None stands for a killed run that never wrote a manifest."""
    name = f"20261201_{minute // 60:02d}{minute % 60:02d}00_build_{1000 + minute}"
    run = root / name
    (run / "flow_logs").mkdir(parents=True)
    (run / "flow_logs" / "hook_debug.log").write_text("evidence", encoding="utf-8")
    if success is not None:
        (run / "verification_manifest.json").write_text(json.dumps({"success": success}), encoding="utf-8")
    return name


def names(root: Path) -> set:
    return {entry.name for entry in root.iterdir()}


class VerificationRetentionTests(unittest.TestCase):
    def setUp(self) -> None:
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)

    def test_keeps_recent_runs_and_older_failed_ones_up_to_their_bound(self) -> None:
        oldest_failed = make_run(self.root, 0, success=False)
        killed = make_run(self.root, 1, success=None)
        failed = make_run(self.root, 2, success=False)
        old_success = [make_run(self.root, minute) for minute in range(3, 6)]
        recent = [make_run(self.root, minute) for minute in range(6, 9)]

        removed, leftovers = prune_verification_runs(str(self.root), keep_recent=3, keep_older_failed=2)

        self.assertEqual((removed, leftovers), (4, []))
        self.assertEqual(names(self.root), {killed, failed, *recent})
        self.assertNotIn(oldest_failed, names(self.root))
        self.assertTrue(all(name not in names(self.root) for name in old_success))

    def test_never_removes_anything_but_run_folders(self) -> None:
        for name in ("latest_summary.txt", "latest_manifest.json", "latest_run_dir.txt", "release_preflight.json",
                     "20261201_000000_build_1.patch"):
            (self.root / name).write_text("", encoding="utf-8")
        for name in ("audio-runtime-audit", "release-7162-product-dll", "20261201_000000_build_x"):
            (self.root / name).mkdir()
        before = names(self.root)

        self.assertEqual(prune_verification_runs(str(self.root), keep_recent=0, keep_older_failed=0), (0, []))
        self.assertEqual(names(self.root), before)

    def test_keeps_the_current_run_and_the_one_latest_points_at(self) -> None:
        pointed_at = make_run(self.root, 0)
        current = make_run(self.root, 1)
        make_run(self.root, 2)
        (self.root / "latest_run_dir.txt").write_text(str(self.root / pointed_at) + "\n", encoding="utf-8")

        prune_verification_runs(str(self.root), protected=[str(self.root / current)],
                                keep_recent=0, keep_older_failed=0)

        self.assertEqual(names(self.root), {pointed_at, current, "latest_run_dir.txt"})

    def test_a_run_removed_by_someone_else_meanwhile_is_not_reported(self) -> None:
        stuck = make_run(self.root, 0)
        make_run(self.root, 1)
        real_rmtree = shutil.rmtree

        def rmtree(path):
            if path.endswith(stuck):
                raise PermissionError(path)
            real_rmtree(path)
            raise FileNotFoundError(path)

        with mock.patch("tools.verification_retention.shutil.rmtree", rmtree):
            removed, leftovers = prune_verification_runs(str(self.root), keep_recent=0, keep_older_failed=0)

        self.assertEqual((removed, leftovers), (0, [stuck]))

    def test_missing_directory_is_not_an_error(self) -> None:
        self.assertEqual(prune_verification_runs(str(self.root / "absent")), (0, []))

    def test_every_build_invocation_prunes(self) -> None:
        with mock.patch.multiple(build, VERIFICATION_DIR=str(self.root), LOG_FILE=str(self.root / "build.log"),
                                 DETAIL_LOG_FILE="", VERIFICATION_CONTEXT={}, VERIFICATION_FINAL_EXIT_CODE=1,
                                 VERIFICATION_ATEXIT_REGISTERED=True, log=mock.DEFAULT,
                                 prune_verification_runs=mock.DEFAULT) as mocks:
            mocks["prune_verification_runs"].return_value = (0, [])
            build.init_verification_context([], 7, False, False)
            run_dir = build.VERIFICATION_CONTEXT["run_dir"]

        prune = mocks["prune_verification_runs"]
        prune.assert_called_once()
        self.assertEqual(prune.call_args.args, (str(self.root),))
        self.assertEqual([Path(path).resolve() for path in prune.call_args.kwargs["protected"]],
                         [Path(run_dir).resolve()])


if __name__ == "__main__":
    unittest.main()
