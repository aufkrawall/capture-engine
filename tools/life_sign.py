"""A life sign for the long steps of build.py.

The console gets a line when a step begins, and some steps take minutes: an FFmpeg build 4, the tests 6. A person or an agent
who sees only the console cannot tell that from a hang, and may stop a healthy build. After 30 quiet seconds, and then
once a minute, one short line says what is running, for how long, and how long it took the last time. Every console line
counts as a step, so nothing has to be announced.
"""

from __future__ import annotations

import contextlib
import json
import os
import re
import tempfile
import threading
import time
from collections.abc import Callable

FIRST_SIGN_SECONDS = 30.0
NEXT_SIGN_SECONDS = 60.0
MAX_REMEMBERED_STEPS = 200
MAX_STEP_LENGTH = 90


def spoken_duration(seconds: float) -> str:
    total = int(seconds + 0.5)
    return f"{total // 60} min {total % 60:02d} s" if total >= 60 else f"{total} s"


def step_key(line: str) -> str:
    """The same step in another build: its numbers (versions, counts, seconds) differ."""
    return re.sub(r"\d+(?:[.,]\d+)*", "#", line).strip()[:MAX_STEP_LENGTH]


class LifeSign:
    def __init__(self, emit: Callable[[str], None], times_path: str,
                 clock: Callable[[], float] = time.monotonic) -> None:
        self._emit = emit
        self._times_path = times_path
        self._clock = clock
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._step = ""
        self._shown_step = ""
        self._began = clock()
        self._next_sign = FIRST_SIGN_SECONDS
        self._hidden_lines = 0
        self._times = self._read_times()

    def start(self) -> None:
        threading.Thread(target=self._run, name="life-sign", daemon=True).start()

    def stop(self) -> None:
        self._stop.set()

    def console_line(self, line: str) -> None:
        """The console shows `line`: the step before it is over."""
        with self._lock:
            now = self._clock()
            took = now - self._began
            # A step that failed says nothing about how long it takes.
            if self._step and took >= FIRST_SIGN_SECONDS and not line.lstrip().startswith("ERROR"):
                self._times.pop(self._step, None)
                self._times[self._step] = round(took, 1)
                self._write_times()
            self._step = step_key(line)
            self._shown_step = line.strip()[:MAX_STEP_LENGTH]
            self._began = now
            self._next_sign = FIRST_SIGN_SECONDS
            self._hidden_lines = 0

    def detail_line(self) -> None:
        """A line went to the detail log only."""
        with self._lock:
            self._hidden_lines += 1

    def tick(self) -> None:
        with self._lock:
            quiet = self._clock() - self._began
            if not self._step or quiet < self._next_sign:
                return
            self._next_sign = quiet + NEXT_SIGN_SECONDS
            last = self._times.get(self._step)
            parts = [f"[still running, {spoken_duration(quiet)}"]
            if last is not None:
                parts.append(f", took {spoken_duration(last)} last time")
            if self._hidden_lines:
                parts.append(f", {self._hidden_lines} new detail lines")
            self._hidden_lines = 0
            text = "".join(parts) + f"] {self._shown_step}"
        self._emit(text)

    def _run(self) -> None:
        while not self._stop.wait(1.0):
            self.tick()

    def _read_times(self) -> dict[str, float]:
        try:
            with open(self._times_path, encoding="utf-8") as file:
                stored = json.load(file)
            return {str(key): float(value) for key, value in stored.items()}
        except (OSError, ValueError, TypeError, AttributeError):
            return {}

    def _write_times(self) -> None:
        for key in list(self._times)[: max(0, len(self._times) - MAX_REMEMBERED_STEPS)]:
            del self._times[key]
        directory = os.path.dirname(self._times_path)
        try:
            os.makedirs(directory, exist_ok=True)
            handle, temporary = tempfile.mkstemp(dir=directory, suffix=".tmp")
        except OSError:
            return  # only the "last time" is lost
        try:
            with os.fdopen(handle, "w", encoding="utf-8") as file:
                json.dump(self._times, file, indent=1)
            os.replace(temporary, self._times_path)
        except OSError:
            with contextlib.suppress(OSError):
                os.unlink(temporary)
