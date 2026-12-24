"""build.py's life sign: when it speaks, what it says, and what it remembers."""

from __future__ import annotations

import os
import tempfile
import unittest
from unittest import mock

from tools.life_sign import LifeSign, spoken_duration, step_key


class LifeSignTest(unittest.TestCase):
    def setUp(self) -> None:
        self.now = 1000.0
        self.said: list[str] = []
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.times = os.path.join(folder.name, "sub", "step_times.json")
        self.sign = self.new_sign()

    def new_sign(self) -> LifeSign:
        return LifeSign(self.said.append, self.times, lambda: self.now)

    def wait(self, seconds: int) -> None:
        for _ in range(seconds):
            self.now += 1.0
            self.sign.tick()

    def test_short_steps_stay_silent_and_a_long_one_speaks_once_a_minute(self) -> None:
        for step in range(10):
            self.sign.console_line(f"step {step}")
            self.wait(29)
        self.assertEqual(self.said, [])
        self.sign.console_line("Building FFmpeg 8.1")
        self.wait(18 * 60)
        self.assertEqual(self.said[:2], ["[still running, 30 s] Building FFmpeg 8.1",
                                         "[still running, 1 min 30 s] Building FFmpeg 8.1"])
        self.assertEqual(len(self.said), 18, "few tokens for whoever pays for them")

    def test_it_knows_the_last_time_across_builds_and_versions(self) -> None:
        self.sign.console_line("Compiling 812 units for 0.1.7816")
        self.wait(200)
        self.sign.console_line("Linking")
        self.sign = self.new_sign()
        self.said.clear()
        self.sign.console_line("Compiling 14 units for 0.1.7817")
        self.wait(30)
        self.assertEqual(self.said,
                         ["[still running, 30 s, took 3 min 20 s last time] Compiling 14 units for 0.1.7817"])

    def test_a_failed_or_stopped_step_is_no_measure(self) -> None:
        self.sign.console_line("Building")
        self.wait(40)
        self.sign.console_line("ERROR: Command failed with code 1")
        self.sign.console_line("Building")
        self.wait(40)  # and the build is stopped here
        self.sign = self.new_sign()
        self.said.clear()
        self.sign.console_line("Building")
        self.wait(30)
        self.assertEqual(self.said, ["[still running, 30 s] Building"])

    def test_detail_lines_show_that_something_moves(self) -> None:
        self.sign.console_line("Running tests")
        for _ in range(412):
            self.sign.detail_line()
        self.wait(30)
        self.wait(60)
        self.assertEqual(self.said, ["[still running, 30 s, 412 new detail lines] Running tests",
                                     "[still running, 1 min 30 s] Running tests"])

    def test_a_broken_memory_is_ignored(self) -> None:
        os.makedirs(os.path.dirname(self.times))
        for text in ("", "[1, 2]", '{"a": "b"}', "{"):
            with open(self.times, "w", encoding="utf-8") as file:
                file.write(text)
            self.sign = self.new_sign()
            self.sign.console_line("Building")
            self.wait(30)
        self.assertEqual(self.said, ["[still running, 30 s] Building"] * 4)

    def test_a_locked_memory_leaves_no_temporary_file_behind(self) -> None:
        self.sign.console_line("Building")
        self.wait(40)
        with mock.patch("os.replace", side_effect=PermissionError("in use")):
            self.sign.console_line("Linking")
        self.assertEqual(os.listdir(os.path.dirname(self.times)), [])

    def test_words(self) -> None:
        self.assertEqual(spoken_duration(59.6), "1 min 00 s")
        self.assertEqual(step_key("  312 scenario(s), 8 at a time, 181.0s"), "# scenario(s), # at a time, #s")


if __name__ == "__main__":
    unittest.main()
