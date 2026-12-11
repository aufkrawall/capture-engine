"""Browser steps for the overlay preview's scope, the Audio page, the find tabs, Backup and logs, and hotkey capture.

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
        # The renderer reads the saved global settings, so everything a profile says differently travels with the
        # request: here the fixture profile's stored layout, then a change on top of it, and a reset that falls back to
        # the global value instead of a default.
        self.page.evaluate("ce.store.setScope('Racing Game'); location.hash = '#overlay'")
        self.page.wait_for("Boolean(document.querySelector('.preview__canvas'))", "the preview pane")

        def draft(expected: str) -> None:
            wait_until(lambda: self.send("preview").split()[5] == expected, STEP_TIMEOUT_S, f"the draft {expected}")

        try:
            draft("Overlay.layout=list")
            self.page.evaluate("ce.store.set('Overlay.position', 'TopRight'); "
                               "ce.store.set('HardwareSensors.enabled', 'off')")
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

    def test_8i_every_audio_source_has_its_own_tracks(self) -> None:
        def texts(selector: str) -> list[str]:
            return self.page.evaluate(f"[...document.querySelectorAll({json.dumps(selector)})].map(n => n.textContent)")

        def track(owner: str, number: int) -> str:
            return f"document.querySelector('{owner} .tracks [data-track=\"{number}\"]')"

        microphone = "[data-key=\"Microphone.track\"]"
        game = "[data-section=\"Profile.Racing Game\"]"
        self.page.evaluate("location.hash = '#audio'")
        self.page.wait_for("Boolean(document.querySelector('.audio-tracks__row'))", "the track overview")
        self.page.screenshot("8i_audio")
        self.assertEqual(texts(".settings__content .card__title")[:5] or texts(".card__title")[:5],
                         ["System audio", "Microphone", "Application audio", "What ends up on each track",
                          "More devices"])
        # Every source offers the same tracks: the ones in use, and one more.
        self.assertEqual(texts(f"{microphone} .tracks__option"), ["Track 1", "Track 2", "+ Track 3"])
        self.assertEqual(texts(f"{game} .tracks__option"), ["Track 1", "Track 2", "+ Track 3"])
        self.assertEqual(texts(".audio-tracks__row .audio-tracks__source"), ["System audio", "Racing Game"])
        self.assertIn("Racing Game would be heard twice", "".join(texts(".audio-tracks__warning")))
        # The last track of a source does not let go.
        self.page.evaluate(track(game, 1) + ".click()")
        self.assertEqual(self.page.evaluate("ce.store.dirtyScopes()"), [])
        # Off and on again is no change at all: the page knows what the profile's own section stores.
        for expected in (["Racing Game"], []):
            self.page.evaluate(f"document.querySelector('{game} .switch__input').click()")
            self.assertEqual(self.page.evaluate("ce.store.dirtyScopes()"), expected)

        # A game's own audio is moved to a new track from the global page; the edit is its profile's, and the bar says
        # so.
        self.page.evaluate(track(game, 3) + ".click()")
        self.page.evaluate(track(game, 1) + ".click()")
        self.assertEqual(self.page.evaluate("ce.store.at('Racing Game').value('audio_track')"), "3")
        self.page.wait_for("document.querySelectorAll('.audio-tracks__warning').length === 0", "nothing is heard twice")
        self.page.wait_for("document.querySelector('.applybar').textContent.includes("
                           "'1 unsaved change in Racing Game.')",
                           "the bar names the profile that holds the edit")
        self.page.evaluate(track(microphone, 3) + ".click()")
        self.page.wait_for("ce.store.value('Microphone.track') === '2,3'", "the press became the draft")
        self.assertEqual(texts(f"{microphone} .tracks__option"), ["Track 1", "Track 2", "Track 3", "+ Track 4"])

        self._press("Add output device")
        self.page.wait_for("document.querySelector('.audio-devices__title')?.textContent === 'Output device 1'",
                           "the added device and its own rows")
        self.assertEqual(self.page.evaluate("ce.store.value('SystemAudio.1.track')"), "11")
        self.assertEqual(self.page.evaluate("ce.store.value('SystemAudio.enabled')"), "true",
                         "the first extra output writes the main output's switch so it keeps recording")
        self.page.screenshot("8i_audio_edited")

        # The game's own page of the same tab: its audio alone, and no adding or removing of devices.
        self.page.evaluate("ce.store.setScope('Racing Game')")
        self.page.wait_for(f"{track(game, 3)}?.getAttribute('aria-pressed') === 'true'",
                           "the same edit in its own scope")
        self.assertFalse(self.page.evaluate(
            "[...document.querySelectorAll('button')].some("
            "b => b.textContent === 'Add output device' && b.offsetParent)"))
        self.page.evaluate("ce.store.setScope('global')")

        # One press applies every scope that holds an edit, the one on screen first.
        self.page.evaluate("ce.store.resetAll(); ce.store.set('Microphone.track', '3')")
        self.page.wait_for("document.querySelector('.applybar').textContent.includes("
                           "'2 unsaved changes, 1 of them in Racing Game.')", "both scopes counted")
        self._press("Apply changes")
        self.page.wait_for("ce.store.dirtyScopes().length === 0", "both scopes applied")
        self.assertEqual(self.send("change").split(" ", 2)[2], "Racing Game 1 audio_track=3")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the Audio page")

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
