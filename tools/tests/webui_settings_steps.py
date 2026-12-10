"""Browser steps for the overlay preview's scope, the Audio routing matrix, the Games page's find tabs, the Backup and logs tab and hotkey capture.

A mixin for ``tools/tests/test_webui_e2e.py``'s browser class, like ``webui_library_steps.py``: the class owns the page,
the fixture server and the CDP session, and this module owns the steps so the suite stays under the 800-line ceiling.

What it pins: the matrix draws the fixture's routing with its same-track warning and turns a tick into an unsaved
change; Recently detected and Running now list the runtime's and the agent's games and fill the Add game form; the
diagnostic summary arrives without the machine's name; and a hotkey row's capture ends with the chord the runtime
reported, as an unsaved change.
"""

from __future__ import annotations

import json
import os
from typing import Any

try:  # the self-test runner imports these modules as `tools.tests.<name>`
    from tools.tests.webui_cdp import STEP_TIMEOUT_S, wait_until
except ModuleNotFoundError:  # a direct run puts this file's own directory on sys.path instead
    from webui_cdp import STEP_TIMEOUT_S, wait_until  # type: ignore[no-redef]

TAB_JS = "(text => [...document.querySelectorAll('.tabs__tab, .games__tabs button')].find(b => b.textContent === text))"
BUTTON_JS = "(text => [...document.querySelectorAll('button')].find(b => b.textContent === text))"


class SettingsPageSteps:
    """Browser steps. Mixed into the class that owns the page and the fixture; deliberately not a TestCase, so
    unittest's loader does not run them a second time with no page (see LibraryPageSteps)."""

    page: Any
    send: Any
    assertTrue: Any
    assertFalse: Any
    assertEqual: Any
    assertIn: Any
    assertNotIn: Any

    def _press(self, text: str) -> None:
        pressed = self.page.evaluate(
            f"(() => {{ const b = {BUTTON_JS}({json.dumps(text)}); if (!b) return false; b.click(); return true; }})()")
        self.assertTrue(pressed, f"the page offers a {text!r} button")

    def _tab(self, text: str) -> None:
        pressed = self.page.evaluate(
            f"(() => {{ const b = {TAB_JS}({json.dumps(text)}); if (!b) return false; b.click(); return true; }})()")
        self.assertTrue(pressed, f"the page offers a {text!r} tab")

    def test_7d2_the_overlay_preview_shows_the_profile_on_screen(self) -> None:
        # The renderer reads the saved global settings, so everything a profile says differently travels with the request:
        # here the fixture profile's stored layout, then a change on top of it, and a reset that falls back to the
        # global value instead of a default.
        self.page.evaluate("ce.store.setScope('Racing Game'); location.hash = '#overlay'")
        self.page.wait_for("Boolean(document.querySelector('.preview__canvas'))", "the preview pane")

        def draft(expected: str) -> None:
            wait_until(lambda: self.send("preview").split()[5] == expected, STEP_TIMEOUT_S, f"the draft {expected}")

        try:
            draft("Overlay.layout=list")
            self.page.evaluate("ce.store.set('Overlay.position', 'TopRight'); ce.store.set('HardwareSensors.enabled', 'off')")
            wait_until(lambda: sorted(self.send("preview").split()[5].split(",")) == [
                "HardwareSensors.enabled=off", "Overlay.layout=list", "Overlay.position=TopRight"],
                STEP_TIMEOUT_S, "the changes over the profile's own values")
            self.page.evaluate("ce.store.resetAll(); ce.store.reset('Overlay.layout')")
            draft("-")
        finally:
            self.page.evaluate("ce.store.resetAll(); ce.store.setScope('global')")
        # The pane is nearly half the column and the window around the overlay only a little wider than the pane.
        width = self.page.evaluate("document.querySelector('.preview__frame').clientWidth")
        self.assertTrue(width > 450, f"the preview is {width} px wide")
        self.page.evaluate("location.hash = '#home'")
        self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")

    def test_8i_the_audio_routing_matrix_draws_and_edits_the_routing(self) -> None:
        self.page.evaluate("location.hash = '#audio'")
        self.page.wait_for("Boolean(document.querySelector('.routing__table tbody tr'))", "the routing matrix")
        self.page.screenshot("8i_routing")
        rows = self.page.evaluate(
            "[...document.querySelectorAll('.routing__table tbody .routing__name')].map(n => n.textContent)")
        self.assertEqual(rows, ["System audio", "Microphone", "Racing Game (game audio)"])
        heads = self.page.evaluate("[...document.querySelectorAll('.routing__table thead th')].map(n => n.textContent)")
        self.assertEqual(heads, ["Source", "Track 1", "Track 2", "New track 3"])
        warning = self.page.evaluate("document.querySelector('.routing__warning')?.textContent || ''")
        self.assertIn("Track 1", warning)
        self.assertIn("Racing Game", warning)
        # The game's own audio is edited in its profile, so its cells are read-only here; a device's are not.
        self.assertTrue(self.page.evaluate(
            "document.querySelector('input[data-section=\"Profile.Racing Game\"][data-track=\"1\"]').disabled"))
        self.assertTrue(self.page.evaluate(
            "document.querySelector('input[data-section=\"SystemAudio\"][data-track=\"1\"]').disabled"),
            "the last track of a source is never taken away")
        self.page.evaluate("document.querySelector('input[data-section=\"Microphone\"][data-track=\"3\"]').click()")
        self.page.wait_for("ce.store.value('Microphone.track') === '2,3'", "the tick became the draft")
        self.page.wait_for("[...document.querySelectorAll('.routing__table thead th')].some("
                           "n => n.textContent === 'Track 3')", "the new track as a column")
        self._press("Add output device")
        self.page.wait_for("[...document.querySelectorAll('.routing__member-title')].some("
                           "n => n.textContent === 'Output device 1')", "the added device and its own rows")
        self.assertEqual(self.page.evaluate("ce.store.value('SystemAudio.1.track')"), "11")
        self.assertEqual(self.page.evaluate("ce.store.value('SystemAudio.enabled')"), "true",
                         "the first extra output writes the main output's switch so it keeps recording")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error in the matrix")
        self.page.evaluate("ce.store.resetAll()")
        self.page.wait_for("ce.store.dirtyCount() === 0", "the draft discarded")

    def test_8j_the_games_page_finds_recent_and_running_games(self) -> None:
        self.page.evaluate("location.hash = '#games'")
        self.page.wait_for("Boolean(document.querySelector('.games__tabs'))", "the find tabs")
        self._tab("Recently detected")
        self.page.wait_for("[...document.querySelectorAll('.games__panel:not([hidden]) .games__name')].some("
                           "n => n.textContent === 'Recent.exe')", "the runtime's recently hooked game")
        self._tab("Running now")
        self.page.wait_for("[...document.querySelectorAll('.games__panel:not([hidden]) .games__name')].some("
                           "n => n.textContent === 'Running Game')", "the agent's running programs")
        self.page.screenshot("8j_running")
        self.assertIn("Safe to capture", self.page.evaluate(
            "document.querySelector('.games__panel:not([hidden]) .games__row').textContent"))
        self.page.evaluate("document.querySelector('.games__panel:not([hidden]) .games__row button').click()")
        self.assertEqual(self.page.evaluate("document.getElementById('game-program').value"),
                         "C:\\Games\\Running Game\\run.exe", "Use filled the one Add game form")
        self.assertEqual(self.page.evaluate("document.getElementById('game-name').value"), "Running Game")
        self._tab("Installed")
        self.page.wait_for("document.querySelectorAll('.games__list:not([hidden]) .games__row').length >= 2",
                           "the installed list again")
        self.page.evaluate("document.getElementById('game-program').value = ''")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the find tabs")

    def test_8k_the_backup_tab_shows_a_redacted_summary(self) -> None:
        self.page.evaluate("location.hash = '#settings'")
        self.page.wait_for("Boolean(document.querySelector('.tabs__tab'))", "the Settings tabs")
        self._tab("Backup and logs")
        self.page.wait_for("Boolean([...document.querySelectorAll('button')].find("
                           "b => b.textContent === 'Show the summary'))", "the summary card")
        self._press("Show the summary")
        self.page.wait_for("[...document.querySelectorAll('.diagnostics__text')].some("
                           "n => n.textContent.startsWith('Capture Engine diagnostic summary'))", "the summary text")
        summary = self.page.evaluate("[...document.querySelectorAll('.diagnostics__text')].find("
                                     "n => n.textContent.startsWith('Capture Engine')).textContent")
        self.assertIn("Video.encoder = auto", summary)
        # The fixture's summary is built over this machine's own identity, so its names must not appear in it.
        for name in (os.environ.get("COMPUTERNAME", ""), os.environ.get("USERNAME", "")):
            if len(name) >= 3:
                self.assertNotIn(name.lower(), summary.lower())
        for label in ("Show the settings file", "Show session logs"):
            self.assertTrue(self.page.evaluate(f"Boolean({BUTTON_JS}({json.dumps(label)}))"), label)
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the Backup and logs tab")

    def test_8l_a_hotkey_row_records_the_chord_the_runtime_reports(self) -> None:
        self.page.evaluate("location.hash = '#settings'")
        self._tab("Hotkeys and startup")
        self.page.wait_for("Boolean(document.querySelector('[data-key=\"Hotkeys.screenshot\"] .hotkey__record'))",
                           "the screenshot hotkey row")
        self.page.evaluate("document.querySelector('[data-key=\"Hotkeys.screenshot\"] .hotkey__record').click()")
        self.page.wait_for("document.querySelector('[data-key=\"Hotkeys.screenshot\"] .hotkey__record').textContent"
                           " !== 'Record a combination'", "the row armed")
        self.send("hotkey CTRL+SHIFT+F11")
        self.page.wait_for("ce.store.value('Hotkeys.screenshot') === 'CTRL+SHIFT+F11'", "the chord as the row's draft")
        self.page.wait_for("document.querySelector('[data-key=\"Hotkeys.screenshot\"] .hotkey__record').textContent"
                           " === 'Record a combination'", "the row disarmed")
        self.page.screenshot("8l_hotkey")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the hotkey capture")
        self.page.evaluate("ce.store.resetAll()")
        self.page.evaluate("location.hash = '#home'")
