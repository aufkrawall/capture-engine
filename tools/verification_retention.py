"""Bounded retention for the per-run folders build.py creates under build/verification.

Every invocation writes ``<YYYYmmdd_HHMMSS>_build_<n>/``. Only folders of exactly that shape are ever removed:
the ``latest_*`` files, the release preflight report and anything put there by hand stay.
"""

import json
import os
import re
import shutil
from typing import Iterable, List, Tuple

_RUN_DIR = re.compile(r"^\d{8}_\d{6}_build_\d+$")

KEEP_RECENT_RUNS = 100
# On top of the recent ones: older runs that did not succeed, which are the ones still worth reading.
KEEP_OLDER_FAILED_RUNS = 30


def _run_succeeded(run_dir: str) -> bool:
    """False for a failed run and for one that never wrote its manifest (killed, crashed)."""
    try:
        with open(os.path.join(run_dir, "verification_manifest.json"), "r", encoding="utf-8") as manifest:
            return json.load(manifest).get("success") is True
    except (OSError, ValueError, AttributeError):
        return False


def _latest_run_name(verification_dir: str) -> str:
    try:
        with open(os.path.join(verification_dir, "latest_run_dir.txt"), "r", encoding="utf-8") as pointer:
            return os.path.basename(pointer.read().strip())
    except (OSError, ValueError):
        return ""


def _is_link(path: str) -> bool:
    return os.path.islink(path) or bool(getattr(os.path, "isjunction", lambda _: False)(path))


def prune_verification_runs(
    verification_dir: str,
    protected: Iterable[str] = (),
    keep_recent: int = KEEP_RECENT_RUNS,
    keep_older_failed: int = KEEP_OLDER_FAILED_RUNS,
) -> Tuple[int, List[str]]:
    """Remove old run folders; returns (removed count, names that could not be removed).

    ``protected`` run folders (the current one) and the run latest_run_dir.txt names are always kept.
    """
    try:
        with os.scandir(verification_dir) as entries:
            names = [entry.name for entry in entries if _RUN_DIR.match(entry.name) and entry.is_dir()]
    except OSError:
        return 0, []

    keep_names = {os.path.basename(os.path.normpath(path)) for path in protected}
    keep_names.add(_latest_run_name(verification_dir))

    removed = 0
    failed_to_remove: List[str] = []
    older_failed_kept = 0
    # The names start with the timestamp, so reverse name order is newest first.
    for index, name in enumerate(sorted(names, reverse=True)):
        if index < keep_recent or name in keep_names:
            continue
        run_dir = os.path.join(verification_dir, name)
        if _is_link(run_dir):
            continue
        if older_failed_kept < keep_older_failed and not _run_succeeded(run_dir):
            older_failed_kept += 1
            continue
        try:
            shutil.rmtree(run_dir)
            removed += 1
        except OSError:
            # Someone else removing the same folder is not a failure.
            if os.path.lexists(run_dir):
                failed_to_remove.append(name)
    return removed, failed_to_remove
