"""Browser steps for the overlay preview's scope, the Audio page, Backup and logs, and hotkey capture.

A mixin for ``tools/tests/test_webui_e2e.py``'s browser class, like ``webui_library_steps.py``: the class owns the page,
the fixture server and the CDP session, and this module owns the steps so the suite stays under the 800-line ceiling.

What it pins: the matrix draws the fixture's routing with its same-track warning and turns a tick into an unsaved
change; the diagnostic summary arrives without the machine's name; a hotkey row's capture ends with the chord the
runtime reported, as an unsaved change; and a running capture keeps the shell's shortcuts and the section tabs out of
a chord that still reaches the page.
"""

from __future__ import annotations

import json
import os
from typing import Any

try:  # the self-test runner imports these modules as `tools.tests.<name>`
    from tools.tests.webui_cdp import STEP_TIMEOUT_S, wait_until
except ModuleNotFoundError:  # a direct run puts this file's own directory on sys.path instead
    from webui_cdp import STEP_TIMEOUT_S, wait_until  # type: ignore[no-redef]

TAB_JS = "(text => [...document.querySelectorAll('.tabs__tab')].find(b => b.textContent === text))"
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

    def _choose(self, row: str, value: str) -> None:
        self.page.evaluate(f"(s => {{ s.value = {json.dumps(value)}; s.dispatchEvent(new Event('change')); }})"
                           f"(document.querySelector({json.dumps(row)} + ' select'))")

    def _type(self, row: str, text: str) -> None:
        self.page.evaluate(f"(i => {{ i.focus(); i.value = {json.dumps(text)}; i.dispatchEvent(new Event('input')); }})"
                           f"(document.querySelector({json.dumps(row)} + ' input'))")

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
                         ["Connected devices", "System audio", "Microphone", "Application audio",
                          "What ends up on each track"])
        # Every source offers the same tracks: the ones in use, the gaps below them, and one more.
        self.assertEqual(texts(f"{microphone} .tracks__option"), ["Track 1", "Track 2", "+ Track 3"])
        self.assertEqual(texts(f"{game} .tracks__option"), ["Track 1", "Track 2", "+ Track 3"])
        self.assertEqual(texts(".audio-tracks__row .audio-tracks__source"), ["System audio", "Racing Game"])
        self.assertIn("Racing Game would be heard twice", "".join(texts(".audio-tracks__warning")))
        # A device is picked by its name, two of one name by their ids, and one that is gone is called that.
        output = "[data-key=\"SystemAudio.device\"]"
        self.assertEqual(texts(f"{output} option"), [
            "Default output device", "Default communications device", "Speakers (Card) (Default)",
            "TV (HDMI) (1 of 2)", "TV (HDMI) (2 of 2)"])
        self._choose(output, "{0.0.0.00000000}.{00000003-aaaa-bbbb-cccc-000000000000}")
        self.assertEqual(self.page.evaluate("ce.store.value('SystemAudio.device')"),
                         "{0.0.0.00000000}.{00000003-aaaa-bbbb-cccc-000000000000}")
        self.assertTrue(self.page.evaluate(f"document.querySelector('{output} .setting__note').hidden"))
        self.page.evaluate("ce.store.set('SystemAudio.device', 'Old Headset')")
        self.assertEqual(texts(f"{output} option:checked"), ["Old Headset (not connected)"])
        self.assertIn("not connected", "".join(texts(f"{output} .setting__note")))
        self.page.evaluate("ce.store.reset('SystemAudio.device')")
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

        # System audio moved off track 1 leaves track 1 to the others: the game alone there, the rest mixed on track 2.
        system = "[data-key=\"SystemAudio.track\"]"
        self.page.evaluate(track(system, 2) + ".click()")
        self.page.evaluate(track(system, 1) + ".click()")
        self.page.wait_for("ce.store.value('SystemAudio.track') === '2'", "system audio on track 2 alone")
        for owner in (system, microphone, game):
            self.assertEqual(texts(f"{owner} .tracks__option"), ["+ Track 1", "Track 2", "Track 3", "+ Track 4"])
        self.page.evaluate(track(game, 1) + ".click()")
        self.page.evaluate(track(game, 3) + ".click()")
        self.assertEqual(self.page.evaluate("ce.store.at('Racing Game').value('audio_track')"), "1")
        self.page.evaluate("ce.store.reset('SystemAudio.track'); "
                           "ce.store.at('Racing Game').set('audio_track', '3')")

        self._press("Add output device")
        self.page.wait_for("document.querySelector('.audio-devices__title')?.textContent === 'Output device 1'",
                           "the added device and its own rows")
        self.assertEqual(self.page.evaluate("ce.store.value('SystemAudio.1.track')"), "4", "a track of its own")
        self.assertEqual(texts("[data-key=\"SystemAudio.1.device\"] option:checked"), ["TV (HDMI) (1 of 2)"],
                         "the first output nobody records yet")
        self.assertIn("TV (HDMI) (1 of 2)", texts(".audio-tracks__row .audio-tracks__source"))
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

    def test_8j_the_connected_devices_show_their_levels(self) -> None:
        def line(number: int) -> str:
            return f".audio-levels__row[data-device*=\"0000000{number}-\"]"

        def text(number: int) -> str:
            return self.page.evaluate(f"document.querySelector('{line(number)}')?.textContent || ''")

        self.page.evaluate("location.hash = '#audio'")
        self.page.wait_for("document.querySelectorAll('.audio-levels__row').length === 4", "one line per device")
        self.assertIn("Speakers (Card)Default", text(1))
        self.assertIn("Track 1", text(1))
        self.assertEqual(self.page.evaluate(
            f"document.querySelector('{line(1)} .meter').getAttribute('aria-valuenow')"), "40")
        self.assertIn("Not recorded", text(3))
        self.assertTrue(self.page.evaluate(f"document.querySelector('{line(3)} .audio-levels__warning').hidden"))

        # A TV nobody records starts to play: the page says so and adds that very device.
        self.send("audio tv on")
        self.page.wait_for(f"!document.querySelector('{line(3)} .audio-levels__warning').hidden", "the unheard sound")
        self.page.screenshot("8j_levels")
        self.page.evaluate(f"document.querySelector('{line(3)} button').click()")
        self.assertIn("00000003-", self.page.evaluate("ce.store.value('SystemAudio.1.device')"))
        self.page.wait_for(f"document.querySelector('{line(3)} .audio-levels__warning').hidden", "it is recorded now")
        self.page.evaluate("ce.store.resetAll()")

        # The microphone has a level only while it is tested, and leaving the page closes it.
        self.assertEqual(self.send("audio tv off"), "OK audio closed")
        press = f"document.querySelector('{line(4)} button')"
        self.page.evaluate(f"{press}.click()")
        self.page.wait_for(f"{press}.textContent === 'Stop' && "
                           f"document.querySelector('{line(4)} .meter').getAttribute('aria-valuenow') === '70'",
                           "the microphone's level")

        # A headset plugged in meanwhile is a line here and a choice in every device row, without a reload.
        self.assertEqual(self.send("audio headset on"), "OK audio listening")
        self.page.wait_for(f"Boolean(document.querySelector('{line(5)}'))", "the headset")
        self.page.wait_for("[...document.querySelectorAll('[data-key=\"SystemAudio.device\"] option')]"
                           ".some(o => o.textContent === 'Headset (BT)')", "the headset in the picker")
        self.send("audio headset off")
        self.page.wait_for(f"!document.querySelector('{line(5)}')", "the headset is gone again")
        self.page.evaluate("location.hash = '#home'")
        self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")
        wait_until(lambda: self.send("audio headset off") == "OK audio closed", STEP_TIMEOUT_S, "the closed microphone")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the Audio page")

    def test_8j2_the_sensor_read_times_are_shown_on_request(self) -> None:
        self.page.evaluate("location.hash = '#overlay/sensors'")
        button = f"{BUTTON_JS}('Show read times')"
        self.page.wait_for(f"Boolean({button})", "the sensor times card")
        self.assertTrue(self.page.evaluate("document.querySelector('.sensor-times').hidden"),
                        "nothing is read before it is asked for")
        self.click("Show read times")
        self.page.wait_for("document.querySelectorAll('.sensor-times tbody tr').length === 2", "the times")
        rows = self.page.evaluate("[...document.querySelectorAll('.sensor-times tbody tr')]"
                                  ".map(r => [...r.children].map(c => c.textContent).join('|'))")
        self.assertEqual(rows, ["CPU temperature, CPU package power|LibreHardwareMonitor|12.4 ms|31.0 ms",
                                "GPU fan|NVIDIA driver (NVAPI)|0.31 ms|0.90 ms"], "the slowest first")
        self.page.evaluate("document.querySelector('.sensor-times').scrollIntoView({block: 'end'})")
        self.page.screenshot("8j2_sensor_times")
        self.click("Stop")
        self.page.wait_for(f"Boolean({button})", "the readings stopped")

    def test_8j3_a_sensor_offers_its_sources(self) -> None:
        self.page.evaluate("location.hash = '#overlay/sensors'")
        row = "[data-key=\"HardwareSensors.gpu_package_power\"]"
        self.page.wait_for(f"Boolean(document.querySelector('{row} select'))", "the GPU power row")
        self.assertEqual(self.page.evaluate(f"[...document.querySelectorAll('{row} option')].map(o => o.textContent)"),
                         ["Automatic", "NVIDIA driver (NVML)", "NVIDIA driver (NVAPI)", "LibreHardwareMonitor (LHM)",
                          "Off", "Custom"])
        self.assertEqual(self.page.evaluate(f"document.querySelector('{row} select').value"), "auto")
        switch = "document.querySelector('.detail-switch')"
        # An earlier step may have left the advanced rows showing.
        was_on = self.page.evaluate(f"{switch}.getAttribute('aria-pressed') === 'true'")
        if not was_on:
            self.page.evaluate(f"{switch}.click()")
        try:
            self.assertTrue(self.page.evaluate(f"document.querySelector('{row}').offsetParent !== null"),
                            "the advanced rows show")
            self.page.evaluate(f"(() => {{ const s = document.querySelector('{row} select'); s.value = 'nvapi';"
                               " s.dispatchEvent(new Event('change', {bubbles: true})); })()")
            self.assertEqual(self.page.evaluate("ce.store.value('HardwareSensors.gpu_package_power')"), "nvapi")
            self.page.evaluate(f"document.querySelector('{row}').scrollIntoView({{block: 'center'}})")
            self.assertTrue(self.page.evaluate(f"document.querySelector('{row} .own-value__field').hidden"),
                            "a source is a word of the list, not a custom identifier")
            self.page.screenshot("8j3_sensor_source")
        finally:
            self.page.evaluate("ce.store.resetAll()")
            if not was_on:
                self.page.evaluate(f"{switch}.click()")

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
                           " !== 'Set hotkey'", "the row armed")
        self.send("hotkey CTRL+SHIFT+F11")
        self.page.wait_for("ce.store.value('Hotkeys.screenshot') === 'CTRL+SHIFT+F11'", "the chord as the row's draft")
        self.page.wait_for("document.querySelector('[data-key=\"Hotkeys.screenshot\"] .hotkey__record').textContent"
                           " === 'Set hotkey'", "the row disarmed")
        self.page.screenshot("8l_hotkey")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the hotkey capture")
        self.page.evaluate("ce.store.resetAll()")
        self.page.evaluate("location.hash = '#home'")

    def test_8m_a_capture_keeps_the_shell_and_the_tabs_out_of_the_chord(self) -> None:
        def press(key: str, ctrl: bool) -> None:
            # The document's own listener is what the shell answers with: the key a runtime did not swallow.
            self.page.evaluate(
                "document.dispatchEvent(new KeyboardEvent('keydown', {key: " + json.dumps(key) +
                ", ctrlKey: " + ("true" if ctrl else "false") + ", bubbles: true, cancelable: true}))")

        row = '[data-key="Hotkeys.start_stop"]'
        record = f"document.querySelector('{row} .hotkey__record')"
        state = f"document.querySelector('{row} .hotkey__state')"
        selected = ("[...document.querySelectorAll('.tabs__tab')]"
                    ".find(b => b.getAttribute('aria-selected') === 'true')")
        self.page.evaluate("location.hash = '#settings'")
        self._tab("Hotkeys and startup")
        self.page.wait_for(f"Boolean({record})", "the start/stop hotkey row")
        self.assertEqual(self.page.evaluate(f"{record}.textContent"), "Set hotkey", "the row is idle")

        # The shortcut the capture has to keep out, proven while nothing is armed: Ctrl+K is the palette's.
        press("k", True)
        self.page.wait_for("ce.palette.isOpen()", "the palette from an idle Ctrl+K")
        self.page.evaluate("ce.palette.close()")
        self.page.wait_for("!ce.palette.isOpen()", "the palette closed again")

        self.page.evaluate(f"{record}.click()")
        self.page.wait_for(f"{state}.textContent.startsWith('Press the keys, Esc cancels')", "the armed capture")
        self.assertIn(" s left", self.page.evaluate(f"{state}.textContent"), "the armed state counts the seconds")
        self.assertTrue(self.page.evaluate("ce.hotkeyCapture.active()"), "the page knows a capture runs")
        self.assertEqual(self.page.evaluate(f"{record}.textContent"), "Cancel", "the armed row offers the cancel")

        # Ctrl+K is a combination somebody may record, so it must not open the palette behind the capture.
        press("k", True)
        self.assertEqual(self.page.evaluate("ce.palette.isOpen()"), False, "a recorded Ctrl+K is not the palette")

        # Nor may the section tabs take an arrow key as their own while the capture waits for a chord.
        self.assertEqual(self.page.evaluate(f"{selected}.textContent"), "Hotkeys and startup",
                         "the section the capture sits in")
        self.page.evaluate(f"(() => {{ const tab = {selected}; tab.focus(); tab.dispatchEvent("
                           "new KeyboardEvent('keydown', {key: 'ArrowRight', bubbles: true, cancelable: true})); })()")
        self.assertEqual(self.page.evaluate(f"{selected}.textContent"), "Hotkeys and startup",
                         "an arrow key during a capture is the chord's, not the tab strip's")

        # A capture the runtime ends with no chord is a cancel: the row says so and keeps the combination it had.
        self.assertEqual(self.page.evaluate("ce.store.value('Hotkeys.start_stop')"), "F9", "the fixture's chord")
        self.send("hotkey")
        self.page.wait_for(f"{state}.textContent === 'No key pressed; hotkey unchanged.'",
                           "the empty chord's sentence")
        self.assertEqual(self.page.evaluate("ce.store.value('Hotkeys.start_stop')"), "F9",
                         "the draft keeps the combination it had")
        self.assertEqual(self.page.evaluate(f"{record}.textContent"), "Set hotkey", "the row is idle again")
        self.assertFalse(self.page.evaluate("ce.hotkeyCapture.active()"), "nothing is left armed")
        self.page.screenshot("8m_hotkey_capture")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the hotkey capture")
        self.page.evaluate("ce.store.resetAll()")
        self.page.evaluate("location.hash = '#home'")

    def test_8n_number_stepper_uses_dot_decimals_and_custom_opens_one(self) -> None:
        self.page.evaluate("location.hash = '#enhancements'")
        try:
            self.page.wait_for(
                "Boolean(document.querySelector('[data-key=\"Graphics.sharpen_contrast\"] .number__input'))",
                "the sharpening contrast input")
            row = '[data-key="Graphics.sharpen_contrast"]'
            self.assertEqual(self.page.evaluate(f"document.querySelector('{row} .number__input').type"), "text",
                             "numeric inputs use dot-decimal text fields rather than locale-dependent type=number")
            self.assertEqual(self.page.evaluate(f"document.querySelector('{row} .number__input').value"), "0.5")
            self.page.evaluate(f"document.querySelector('{row} .number__step--up').click()")
            self.assertEqual(self.page.evaluate("ce.store.value('Graphics.sharpen_contrast')"), "0.6")
            self.page.evaluate(f"document.querySelector('{row} .number__step--down').click()")
            self.assertEqual(self.page.evaluate("ce.store.value('Graphics.sharpen_contrast')"), "0.5")
            self.page.evaluate(f"(i => {{ i.value = '0,75'; i.dispatchEvent(new Event('input')); }})"
                               f"(document.querySelector('{row} .number__input'))")
            self.assertEqual(self.page.evaluate(f"document.querySelector('{row} .number__input').value"), "0.75")
            self.assertEqual(self.page.evaluate("ce.store.value('Graphics.sharpen_contrast')"), "0.75")

            self.page.evaluate("ce.store.resetAll()")
            self._tab("Unreal Engine 5")
            self.page.wait_for(
                "Boolean(document.querySelector('[data-key=\"UE5.tonemapper_sharpen\"] .own-value'))",
                "the UE5 tonemapper sharpen choice")
            ue5_row = '[data-key="UE5.tonemapper_sharpen"]'
            field = f"document.querySelector('{ue5_row} .own-value__field')"
            self.assertTrue(self.page.evaluate(f"{field}.hidden"), "a word needs no number beside it")
            self._choose(ue5_row, "#custom")
            self.assertFalse(self.page.evaluate(f"{field}.hidden"), "Custom opens the number")
            self.assertEqual(self.page.evaluate("ce.store.value('UE5.tonemapper_sharpen')"), "0.5",
                             "Custom starts from a value that can be applied")
            self.page.call("Page.bringToFront")
            self.page.evaluate(f"document.querySelector('{ue5_row} .number__input').select()")
            self.page.call("Input.insertText", text="0.05")
            self.page.evaluate(f"document.querySelector('{ue5_row} .number__step--up').click()")
            self.assertEqual(self.page.evaluate("ce.store.value('UE5.tonemapper_sharpen')"), "0.06")
            self.page.evaluate(f"document.querySelector('{ue5_row} .number__step--down').click()")
            self.assertEqual(self.page.evaluate("ce.store.value('UE5.tonemapper_sharpen')"), "0.05")

            ue5_gamma = '[data-key="UE5.display_gamma"] select'
            gamma_opts = self.page.evaluate(f"[...document.querySelectorAll('{ue5_gamma} option')].map(o => o.value)")
            self.assertEqual(gamma_opts, ["default", "2.2", "2.4", "srgb"],
                             "UE5 display gamma offers the same preset dropdown as Graphics display gamma")
            self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the Enhancements page")
        finally:
            self.page.evaluate("ce.store.resetAll()")
            self.page.evaluate("location.hash = '#home'")

    def test_8o_path_pickers_color_swatches_and_optional_hotkey_clear(self) -> None:
        try:
            # Path rows rely on the single row Reset icon instead of a redundant Clear/Default button beside Browse.
            self.page.evaluate("location.hash = '#recording'")
            self.page.wait_for("Boolean(document.querySelector('[data-key=\"Output.output_dir\"] .path__browse'))",
                               "the recordings folder row")
            self.assertEqual(self.page.evaluate("document.querySelectorAll('.path__clear').length"), 0,
                             "no redundant path Clear/Default button beside Browse")
            # The folder of the local cache stays while the cache is off: a drive that disconnects still uses it.
            self.page.evaluate("ce.store.set('Output.local_cache', 'false')")
            self.assertTrue(self.page.evaluate(
                "document.querySelector('[data-key=\"Output.local_cache_dir\"] .path__browse').offsetParent !== null"),
                "the cache folder can be chosen")
            self.page.evaluate("ce.store.resetAll()")
            # Encoder dropdown omits redundant *_auto aliases by default while preserving one if stored in config.ini.
            enc_vals = self.page.evaluate(
                "[...document.querySelectorAll('[data-key=\"Video.encoder\"] option')].map(o => o.value)")
            for omitted in ("av1_auto", "hevc_auto", "h264_auto"):
                self.assertNotIn(omitted, enc_vals)
            self.assertIn("av1_nvenc", enc_vals)
            self.page.evaluate("ce.store.set('Video.encoder', 'hevc_auto')")
            self.assertEqual(
                self.page.evaluate("(() => { const s = document.querySelector('[data-key=\"Video.encoder\"] select');"
                                   " return s.value + '|' + s.selectedOptions[0].textContent; })()"),
                "hevc_auto|HEVC (Auto)")
            self.page.evaluate("ce.store.resetAll()")

            # Optional hotkeys expose Clear to unbind them; Hotkeys.start_stop never does.
            self.page.evaluate("location.hash = '#settings'")
            self.page.wait_for("Boolean(document.querySelector('.tabs__tab'))", "the Settings tabs")
            self._tab("Hotkeys and startup")
            self.page.wait_for("Boolean(document.querySelector('[data-key=\"Hotkeys.save_replay\"] .hotkey__clear'))",
                               "the Clear button on an optional hotkey")
            self.assertFalse(
                self.page.evaluate(
                    "Boolean(document.querySelector('[data-key=\"Hotkeys.start_stop\"] .hotkey__clear'))"),
                "start/stop cannot be unbound")
            self.page.evaluate("document.querySelector('[data-key=\"Hotkeys.save_replay\"] .hotkey__clear').click()")
            self.page.wait_for("ce.store.value('Hotkeys.save_replay') === ''", "clicking Clear unbinds the hotkey")
            self.assertTrue(
                self.page.evaluate(
                    "document.querySelector('[data-key=\"Hotkeys.save_replay\"] .hotkey__clear').hidden"),
                "Clear hides once the hotkey is already empty")
            self.page.evaluate("ce.store.resetAll()")

            # DLL-or-folder rows offer both DLL and Folder pickers; folder-only rows keep a single Browse button.
            self.page.evaluate("location.hash = '#enhancements'")
            self.page.wait_for("Boolean(document.querySelector('.tabs__tab'))", "the Enhancements tabs")
            self._tab("DLSS and Streamline")
            self.page.wait_for(
                "Boolean(document.querySelector('[data-key=\"DLSS.dlss_sr_dll_path\"] .path__browse--file'))",
                "the DLSS SR DLL file picker button")
            self.assertTrue(
                self.page.evaluate(
                    "Boolean(document.querySelector('[data-key=\"DLSS.dlss_sr_dll_path\"] .path__browse--folder'))"),
                "DLSS SR DLL also keeps a Folder picker button")
            self.assertEqual(
                self.page.evaluate(
                    "document.querySelectorAll('[data-key=\"DLSS.streamline_dll_path\"] .path__browse').length"),
                1, "Streamline folder stays folder-only with a single Browse button")
            self._tab("Third-party tools")
            self.page.wait_for(
                "Boolean(document.querySelector('[data-key=\"ThirdParty.reshade_dll_path\"] .path__browse--file'))",
                "the ReShade DLL picker button")
            self.page.evaluate(
                "document.querySelector('[data-key=\"ThirdParty.reshade_dll_path\"] .path__browse--file').click()")
            self.page.wait_for("ce.store.value('ThirdParty.reshade_dll_path') === 'C:\\\\Tools\\\\ReShade64.dll'",
                               "DLL button picks a .dll file via kPickDll")
            self.page.evaluate(
                "document.querySelector('[data-key=\"ThirdParty.reshade_dll_path\"] .path__browse--folder').click()")
            self.page.wait_for("ce.store.value('ThirdParty.reshade_dll_path') === 'C:\\\\Games\\\\Scripted Game'",
                               "Folder button picks a folder via folder picker")
            self.page.evaluate("ce.store.resetAll()")

            # Hex color inputs render a live swatch that updates as the value changes.
            self.page.evaluate("location.hash = '#overlay'")
            self.page.wait_for(
                "Boolean(document.querySelector('[data-key=\"Overlay.text_color\"] .color-field__swatch'))",
                "the text color swatch")
            color_input = "[data-key='Overlay.text_color'] .color-field input"
            swatch = "[data-key='Overlay.text_color'] .color-field__swatch"
            self.page.evaluate(f"(i => {{ i.value = 'ff5500'; i.dispatchEvent(new Event('input')); }})"
                               f"(document.querySelector({json.dumps(color_input)}))")
            self.assertEqual(
                self.page.evaluate(f"document.querySelector({json.dumps(swatch)}).style.getPropertyValue('--swatch')"),
                "#ff5500")
            self.assertTrue(
                self.page.evaluate(
                    f"document.querySelector({json.dumps(swatch)}).classList.contains('color-field__swatch--set')"))
            self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error during polish checks")
        finally:
            self.page.evaluate("ce.store.resetAll()")
            self.page.evaluate("location.hash = '#home'")

    def test_8o2_the_tray_menus_setup_is_on_the_settings_page(self) -> None:
        def row(item: str) -> str:
            return f"document.querySelector('.card [data-setup=\"{item}\"]')"

        def ended(item: str, text: str) -> None:
            end = f"{row(item)}.querySelector('.platform-setup__end').textContent"
            self.page.wait_for(f"{end}.includes({json.dumps(text)})", f"{item}: {text}")
            self.page.wait_for(f"!{row(item)}.querySelector('input, button').disabled", f"{item} unlocks")

        def shows(item: str, text: str) -> None:
            state = f"{row(item)}.querySelector('.platform-setup__state').textContent"
            self.page.wait_for(f"{state} === {json.dumps(text)}", f"{item}: {text}")

        try:
            # The search finds a row that no settings key stands for, and lands on it.
            self.page.evaluate("ce.platformSetup.paletteItems()[0].run()")
            self.page.wait_for(f"Boolean({row('autostart')})", "the setup card")
            self.page.wait_for(f"document.activeElement === {row('autostart')}.querySelector('input')", "the focus")
            self.assertEqual(self.page.evaluate(
                "[...document.querySelectorAll('.card [data-setup]')].map(n => n.dataset.setup)"),
                ["autostart", "elevation_service", "launch_elevated", "sensor_driver"])
            shows("elevation_service", "Running")

            # A press acts at once: nothing waits for Apply, and the switch shows what was read back.
            self.page.evaluate(f"{row('autostart')}.querySelector('input').click()")
            self.page.wait_for(f"{row('autostart')}.querySelector('.switch__word').textContent === 'On' && "
                               f"!{row('autostart')}.querySelector('input').disabled", "autostart is on")
            self.assertFalse(self.page.evaluate("ce.store.anyDirty()"), "it is no unsaved setting")

            # Declining is an answer, a Windows error a failure, and neither leaves the switch where the press put it.
            self.page.evaluate(f"{row('elevation_service')}.querySelector('input').click()")
            ended("elevation_service", "Permission was not given")
            self.assertTrue(self.page.evaluate(f"{row('elevation_service')}.querySelector('input').checked"))
            self.page.evaluate(f"{row('launch_elevated')}.querySelector('input').click()")
            ended("launch_elevated", "(Windows error 5)")
            self.assertFalse(self.page.evaluate(f"{row('launch_elevated')}.querySelector('input').checked"))
            self.page.screenshot("8o2_platform_setup")

            # The driver installs with one press; removing it asks once more, and "Keep it" is the way out.
            self._press("Install")
            shows("sensor_driver", "Installed")
            self.page.wait_for(f"!{row('sensor_driver')}.querySelector('button').disabled", "the driver row unlocks")
            self._press("Uninstall")
            warning = f"{row('sensor_driver')}.querySelector('.setting__load')"
            self.assertIn("FanControl", self.page.evaluate(f"{warning}.textContent"))
            self.page.screenshot("8o2_driver_warning")
            self._press("Keep it")
            self.assertTrue(self.page.evaluate(f"{warning}.hidden"))
            shows("sensor_driver", "Installed")
            self._press("Uninstall")
            self._press("Uninstall anyway")
            shows("sensor_driver", "Not installed")
            self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error in the setup card")

            # Even an error in the page itself must not leave every row locked until the page is loaded again.
            self.page.evaluate("window.__realWait = ce.commands.wait;"
                               " ce.commands.wait = () => { ce.commands.wait = window.__realWait;"
                               " window.__waitFailed = true; throw new Error('test'); }")
            self.page.evaluate(f"{row('autostart')}.querySelector('input').click()")
            self.page.wait_for(f"window.__waitFailed && !{row('autostart')}.querySelector('input').disabled",
                               "the rows unlock after an error")
            self.page.evaluate("window.__ceErrors.length = 0")
        finally:
            self.page.evaluate("location.hash = '#home'")

    def test_8p_a_field_takes_both_spellings_and_apply_waits_for_a_correction(self) -> None:
        bitrate = '[data-key="Video.bitrate"]'
        depth = '[data-key="Audio.bit_depth"]'
        lookahead = '[data-key="NVENC.lookahead"]'
        apply = f"{BUTTON_JS}('Apply changes')"
        try:
            self.page.evaluate("location.hash = '#recording'")
            self.page.wait_for(f"Boolean(document.querySelector('{bitrate} .number__input'))", "the bitrate number")
            self.assertEqual(self.page.evaluate(f"document.querySelector('{bitrate} .number__unit').textContent"),
                             "Mbps")
            for typed in ("130", "130Mbps", "130000 kbps"):
                self._type(bitrate, typed)
                self.assertEqual(self.page.evaluate("ce.store.value('Video.bitrate')"), "130Mbps", typed)
            self.page.evaluate("document.activeElement.blur()")
            self.assertEqual(self.page.evaluate(f"document.querySelector('{bitrate} input').value"), "130",
                             "the field keeps the number alone")
            self.page.screenshot("8p_bitrate")

            self._type(bitrate, "fast")
            self.assertEqual(self.page.evaluate(f"document.querySelector('{bitrate} .setting__note').textContent"),
                             "Enter a number of Mbps.")
            self.assertTrue(self.page.evaluate(f"{apply}.disabled"), "an edit nobody understands is not sent")
            self.assertIn("Bitrate: Enter a number of Mbps.",
                          self.page.evaluate("document.querySelector('.applybar').textContent"))
            self._type(bitrate, "130")
            self.assertFalse(self.page.evaluate(f"{apply}.disabled"))
            self.page.evaluate("ce.store.resetAll()")

            # A word is picked and a number typed, and typing through a word ("0" is Off) keeps the field open.
            self.page.evaluate("ce.store.set('Video.encoder', 'av1_nvenc')")
            self._choose(lookahead, "#custom")
            self.assertEqual(self.page.evaluate("ce.store.value('NVENC.lookahead')"), "20")
            self.assertEqual(self.page.evaluate("document.activeElement.className"), "input number__input")
            self._choose(lookahead, "off")
            self.page.evaluate("document.activeElement.blur()")
            self.page.wait_for(f"document.querySelector('{lookahead} .own-value__field').hidden",
                               "Off closes the field")
            self.page.evaluate("ce.store.resetAll()")

            self.page.evaluate("location.hash = '#audio'")
            self._tab("Format")
            self.page.wait_for(f"Boolean(document.querySelector('{depth} select'))", "the bit depth list")
            self.page.evaluate("ce.store.set('Audio.codec', 'aac')")
            self.assertTrue(self.page.evaluate(f"document.querySelector('{depth}').hidden"), "AAC has no bit depth")
            self.page.evaluate("ce.store.set('Audio.codec', 'flac')")
            self.assertFalse(self.page.evaluate(f"document.querySelector('{depth}').hidden"))
            self.assertEqual(
                self.page.evaluate(f"[...document.querySelectorAll('{depth} option')].map(o => o.textContent)"),
                ["Automatic", "16-bit", "24-bit", "32-bit"])
            self.page.screenshot("8p_bit_depth")
            self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error while typing")
        finally:
            self.page.evaluate("ce.store.resetAll()")
            self.page.evaluate("location.hash = '#home'")

    def test_8p2_an_option_that_loads_the_gpu_says_so_while_it_is_on(self) -> None:
        maximum = '[data-key="Video.max_bitrate"]'
        note = "document.querySelector('[data-key=\"AMF.temporal_aq\"] .setting__load')"
        try:
            self.page.evaluate("location.hash = '#recording'")
            self.page.wait_for(f"Boolean(document.querySelector('{maximum} .number__input'))", "the maximum bitrate")
            self.assertFalse(self.page.evaluate(f"Boolean(document.querySelector('{maximum} .setting__tag'))"),
                             "it is no advanced setting")
            self.assertGreater(
                self.page.evaluate(f"document.querySelector('{maximum}').getBoundingClientRect().height"), 0)
            self.page.evaluate("ce.store.set('Video.rate_control', 'CBR')")
            self.assertTrue(self.page.evaluate(f"document.querySelector('{maximum}').hidden"), "CBR has no maximum")
            self.page.evaluate("ce.store.resetAll()")

            self.page.evaluate("ce.store.set('Video.encoder', 'av1_amf')")
            self.assertTrue(self.page.evaluate(f"{note}.hidden"), "nothing is said about an option that is off")
            for value, shown in (("true", True), ("false", False), ("true", True)):
                self.page.evaluate(f"ce.store.set('AMF.temporal_aq', '{value}')")
                self.assertEqual(self.page.evaluate(f"!{note}.hidden"), shown, value)
            self.assertIn("compute units", self.page.evaluate(f"{note}.textContent"))
            self.assertEqual(self.page.evaluate(f"{note}.querySelectorAll('.icon').length"), 1)
            self.page.evaluate("ce.store.set('AMF.lookahead', 'auto')")
            self.page.evaluate(f"{note}.scrollIntoView({{ block: 'center' }})")
            self.page.screenshot("8p2_load_notes")
            self.page.evaluate(f"document.querySelector('{maximum}').scrollIntoView({{ block: 'center' }})")
            self.page.screenshot("8p2_max_bitrate")
            self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error")
        finally:
            self.page.evaluate("ce.store.resetAll()")
            self.page.evaluate("location.hash = '#home'")

    def test_8p3_the_rate_control_list_follows_the_encoder(self) -> None:
        row = '[data-key="Video.rate_control"]'
        offered = f"[...document.querySelectorAll('{row} option')].filter(o => !o.hidden).map(o => o.value)"
        note = f"document.querySelector('{row} .setting__note').textContent"
        try:
            self.page.evaluate("location.hash = '#recording'")
            self.page.wait_for(f"Boolean(document.querySelector('{row} select'))", "the rate control list")
            self.page.evaluate("ce.store.set('Video.encoder', 'hevc_qsv')")
            self.assertEqual(self.page.evaluate(offered), ["VBR", "CBR", "CQ", "CQP", "QVBR", "ICQ"])
            self.page.evaluate("ce.store.set('Video.rate_control', 'ICQ')")
            self.assertEqual(self.page.evaluate(note), "")
            self.page.evaluate("ce.store.set('Video.encoder', 'hevc_nvenc')")
            self.assertEqual(self.page.evaluate(offered), ["VBR", "CBR", "CQ", "CQP", "ICQ"],
                             "the mode in use stays readable until another one is chosen")
            self.assertIn("NVENC cannot use ICQ", self.page.evaluate(note))
            self.page.evaluate(f"document.querySelector('{row}').scrollIntoView({{ block: 'center' }})")
            self.page.screenshot("8p3_rate_control")
            self.page.evaluate("ce.store.set('Video.rate_control', 'CBR')")
            self.assertEqual(self.page.evaluate(offered), ["VBR", "CBR", "CQ", "CQP"])
            self.page.evaluate("ce.store.set('Video.encoder', 'hevc_mf')")
            self.assertTrue(self.page.evaluate(f"document.querySelector('{row}').hidden"), "WMF has a row of its own")
            self.assertFalse(self.page.evaluate("document.querySelector('[data-key=\"Video.max_bitrate\"]').hidden"))
            self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error")
        finally:
            self.page.evaluate("ce.store.resetAll()")
            self.page.evaluate("location.hash = '#home'")

    def test_8p4_bit_depth_and_hdr_follow_the_encoder(self) -> None:
        depth, color = '[data-key="Video.bit_depth"]', '[data-key="Video.color_space"]'

        def offered(row: str) -> list[str]:
            return self.page.evaluate(
                f"[...document.querySelectorAll('{row} [role=radio]')].filter(b => !b.hidden).map(b => b.textContent)")

        try:
            self.page.evaluate("location.hash = '#recording'")
            self.page.wait_for(f"Boolean(document.querySelector('{depth} [role=radio]'))", "the bit depth buttons")
            self.page.evaluate("ce.store.set('Video.bit_depth', '10')")
            self.page.evaluate("ce.store.set('Video.color_space', 'auto')")
            self.page.evaluate("ce.store.set('Video.encoder', 'hevc_nvenc')")
            self.assertEqual(offered(depth), ["Automatic", "8-bit", "10-bit"])
            self.assertEqual(offered(color), ["Match the source", "SDR (BT.709)", "HDR (BT.2020)"])
            self.page.evaluate("ce.store.set('Video.encoder', 'hevc_mf')")
            self.assertEqual(offered(depth), ["Automatic", "8-bit", "10-bit"], "the chosen value stays readable")
            self.assertIn("no 10-bit mode", self.page.evaluate(
                f"document.querySelector('{depth} .setting__note').textContent"))
            self.assertEqual(offered(color), ["Match the source", "SDR (BT.709)"])
            self.assertIn("HDR games", self.page.evaluate(
                f"document.querySelector('{color} .setting__load').textContent"))
            self.page.evaluate(f"document.querySelector('{depth}').scrollIntoView({{ block: 'center' }})")
            self.page.screenshot("8p4_bit_depth_and_hdr")
            # The arrow keys pass over the button that is not there: from the last one back to the first.
            self.page.evaluate("ce.store.set('Video.bit_depth', '8')")
            self.assertEqual(offered(depth), ["Automatic", "8-bit"])
            self.page.evaluate(f"document.querySelector('{depth} [aria-checked=true]').focus()")
            self.page.evaluate("document.activeElement.dispatchEvent("
                               "new KeyboardEvent('keydown', { key: 'ArrowRight', bubbles: true }))")
            self.assertEqual(self.page.evaluate("ce.store.value('Video.bit_depth')"), "auto")
            self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error")
        finally:
            self.page.evaluate("ce.store.resetAll()")
            self.page.evaluate("location.hash = '#home'")

    def test_8q_the_bit_depth_list_follows_the_codec(self) -> None:
        """A codec is not offered a depth it cannot write: ALAC stores 16 or 24 bits per sample and records 24 whatever
        it is asked for, so its list leaves 32-bit out, and a settings file that already says 32 keeps its value with
        the sentence that says what is written instead."""
        depth = '[data-key="Audio.bit_depth"]'
        offered = f"[...document.querySelectorAll('{depth} option')].filter(o => !o.hidden).map(o => o.textContent)"
        try:
            self.page.evaluate("location.hash = '#audio'")
            self._tab("Format")
            self.page.wait_for(f"Boolean(document.querySelector('{depth} select'))", "the bit depth list")
            self.page.evaluate("ce.store.set('Audio.codec', 'flac')")
            self.assertFalse(self.page.evaluate(f"document.querySelector('{depth}').hidden"))
            self.assertEqual(self.page.evaluate(offered), ["Automatic", "16-bit", "24-bit", "32-bit"],
                             "FLAC writes 32 bits per sample")
            self.page.evaluate("ce.store.set('Audio.codec', 'alac')")
            self.assertEqual(self.page.evaluate(offered), ["Automatic", "16-bit", "24-bit"],
                             "ALAC is not offered a 32-bit mode")
            self.page.evaluate("ce.store.set('Audio.bit_depth', '32')")
            self.assertEqual(self.page.evaluate(f"document.querySelector('{depth} select').value"), "32",
                             "a value the settings file already holds stays read, never silently dropped")
            self.assertIn("24-bit", self.page.evaluate(
                f"document.querySelector('{depth} .setting__note').textContent"),
                "the row says what ALAC writes instead")
            self.page.screenshot("8q_bit_depth_alac")
            self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error while switching codecs")
            self.page.evaluate("ce.store.set('Audio.bit_depth', 'default')")
            self.page.evaluate("ce.store.set('Audio.codec', 'pcm')")
            self.assertEqual(self.page.evaluate(offered), ["Automatic", "16-bit", "24-bit", "32-bit"],
                             "the 32-bit option is back for a codec that writes it")
            self.assertEqual(self.page.evaluate(f"document.querySelector('{depth} .setting__note').hidden"), True,
                             "a value the row offers carries no sentence")
        finally:
            self.page.evaluate("ce.store.resetAll()")
            self.page.evaluate("location.hash = '#home'")

    def test_8r_a_row_beside_a_preview_keeps_its_words_readable(self) -> None:
        """The Overlay page's split gives the card beside the preview 46% of the page, and a card is not a window: at
        1280 px it is 493 px wide, where a row's 360 px control used to leave the words 67 px. A row narrower than 600
        px stacks its control under the words, at whatever window it sits in."""
        row = '[data-key="Overlay.position"]'
        measure = f"""
            (() => {{
                const box = document.querySelector({json.dumps(row)});
                const words = box.querySelector('.setting__words').getBoundingClientRect();
                const control = box.querySelector('.setting__control').getBoundingClientRect();
                return [Math.round(words.width), control.top >= words.bottom - 1,
                        Math.round(control.left) >= Math.round(words.right) - 1];
            }})()"""
        try:
            seen = {}
            for width in (1181, 1280, 1600):
                self.page.resize(width, 1000)
                self.page.evaluate("location.hash = '#overlay'")
                self.page.wait_for(f"Boolean(document.querySelector({json.dumps(row)}))", "the position row")
                seen[width] = self.page.evaluate(measure)
            for width in (1181, 1280):
                words, stacked, _beside = seen[width]
                self.assertGreaterEqual(words, 300, f"{width} px: the words keep their room")
                self.assertTrue(stacked, f"{width} px: the control sits under the words")
            words, stacked, beside = seen[1600]
            self.assertFalse(stacked, "a wide window keeps one row")
            self.assertTrue(beside, "and the control stays to the right of the words")
            self.page.screenshot("8r_narrow_card")
        finally:
            self.page.resize(1600, 1000)
            self.page.evaluate("ce.store.resetAll()")
            self.page.evaluate("location.hash = '#home'")
