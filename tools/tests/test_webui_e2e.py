"""The web UI in a real browser (the web UI plan, section 12 "Browser E2E", Slice 1A item 11).

Drives a Chromium-family browser (Chrome, Brave or Edge; CE_WEBUI_BROWSER overrides) headless with a throwaway profile
over DevTools (`tools/tests/webui_cdp.py`) against `unit_tests.exe` (`tests/test_webui_fixture_server.cpp`). Waits only
on DOM state; skips cleanly when no browser or `unit_tests.exe` is present.

Pins: shell geometry, live SSE stream, unmeasured em-dash readouts, telemetry/time-left/hooked game, Start/Stop
recording, persistent theme, toast and screenshot action toasts, narrow-window rail, Overlay preview and reset draft,
command palette focus, first-run wizard, Games scan/add, Benchmarks compare, Library grid/actions/real-segment player
(`tools/tests/webui_library_steps.py`), and closed-session notice. Security behaviour is covered by C++ tests.
CE_WEBUI_E2E_SCREENSHOTS=<folder> saves step PNGs; CE_WEBUI_BROWSER_NO_SANDBOX=1 disables nested-sandbox GPU abort.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import tempfile
import unittest
import urllib.request
from typing import Any, Dict, List, Optional

try:  # the self-test runner imports this module as `tools.tests.test_webui_e2e`
    from tools.tests.webui_cdp import Page, STEP_TIMEOUT_S, find_browser, wait_until
    from tools.tests.webui_library_steps import LibraryPageSteps
    from tools.tests.webui_settings_steps import SettingsPageSteps
except ModuleNotFoundError:  # a direct run puts this file's own directory on sys.path instead
    from webui_cdp import Page, STEP_TIMEOUT_S, find_browser, wait_until  # type: ignore[no-redef]
    from webui_library_steps import LibraryPageSteps  # type: ignore[no-redef]
    from webui_settings_steps import SettingsPageSteps  # type: ignore[no-redef]

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
UNIT_TESTS = os.path.join(ROOT, "tests", "unit_tests.exe")
DASH = "—"
CLOSED_MESSAGE = "Capture Engine closed this page. Click the tray icon to open it again."


# The texts the Home page shows for one stat, looked up by its label.
STAT_JS = ("(label => { for (const s of document.querySelectorAll('.stat')) {"
           " if (s.querySelector('.stat__label').textContent === label)"
           " return s.querySelector('.stat__value').textContent;"
           " } return null; })")
ERROR_COLLECTOR_JS = """window.__ceErrors = [];
addEventListener('error', e => window.__ceErrors.push(String(e.message)));
addEventListener('unhandledrejection', e => window.__ceErrors.push(String(e.reason)));"""
# Every page of the navigation is a module of its own (boot.js PAGES and its mount branches), and each builds one
# element nothing else does. A page whose branch is missing falls back to the shell's placeholder, which carries none.
PAGE_SELECTORS = {
    "home": ".stat",
    "games": ".games__list",
    "library": ".library__days",
    "benchmarks": ".benchmarks__table",
}
BUTTON_JS = "(text => [...document.querySelectorAll('button')].find(b => b.textContent === text))"
# The first-run wizard's own buttons, scoped to the dialog: the page behind a modal dialog is inert, so a button of the
# same words elsewhere would be found first and never receive the click.
WIZARD_BUTTON_JS = "(text => [...document.querySelectorAll('.wizard button')].find(b => b.textContent === text))"
THEME_BUTTON_JS = "[...document.querySelectorAll('button')].find(b => b.textContent.startsWith('Theme:'))"
# The Overlay page's preview: the canvas size the runtime answered and the middle pixel as ImageData holds it. The
# fixture paints one flat colour per sample, so the four numbers pin both the answer and the red/blue swap the page
# has to do on the way in.
PREVIEW_PIXEL_JS = """(() => {
  const canvas = document.querySelector('.preview__canvas');
  if (!canvas || !canvas.width || !canvas.height) return null;
  const context = canvas.getContext('2d');
  const data = context.getImageData(Math.floor(canvas.width / 2), Math.floor(canvas.height / 2), 1, 1).data;
  return [canvas.width, canvas.height, data[0], data[1], data[2], data[3]].join(',');
})()"""
# The Face camera tab's frame: the canvas size the route answered and its first pixel as ImageData holds it. The fixture
# answers 48 x 40 in one colour that the pane asks for at 640 x 360, so these numbers pin the answer's own size and the
# red/blue swap at the same time.
CAMERA_PIXEL_JS = """(() => {
  const canvas = document.querySelector('.camera__canvas');
  if (!canvas || !canvas.width || !canvas.height) return null;
  const data = canvas.getContext('2d').getImageData(0, 0, 1, 1).data;
  return [canvas.width, canvas.height, data[0], data[1], data[2], data[3]].join(',');
})()"""
# The Benchmarks page's KPI table, one "|"-joined row per statistic: the label, then a cell per picked run. A cell holds
# the value and, for a run after the baseline, the change on a second line.
BENCHMARK_KPI_JS = """(() => [...document.querySelectorAll('.benchmarks__kpi tbody tr')].map(row =>
  [...row.querySelectorAll('th, td')].map(cell => cell.textContent).join('|')))()"""
BENCHMARK_MODE_JS = "(text => [...document.querySelectorAll('.benchmarks__mode')].find(b => b.textContent === text))"
GEOMETRY_JS = """(() => {
  const box = s => { const r = document.querySelector(s).getBoundingClientRect();
    return {left: r.left, top: r.top, right: r.right, bottom: r.bottom, width: r.width, height: r.height}; };
  const content = document.querySelector('.content');
  return {vw: innerWidth, vh: innerHeight, sidebar: box('.sidebar'), topbar: box('.topbar'), content: box('.content'),
          connection: box('#connection'), page: box('.page'), contentClient: content.clientWidth};
})()"""


@unittest.skipUnless(os.name == "nt", "the fixture server is a Windows test binary")
class WebUiInTheBrowser(LibraryPageSteps, SettingsPageSteps, unittest.TestCase):
    fixture: subprocess.Popen
    browser: subprocess.Popen
    profile: str
    page: Page
    url: str

    @classmethod
    def setUpClass(cls) -> None:
        browser = find_browser()
        if not browser:
            raise unittest.SkipTest("no Chromium-family browser (Chrome, Brave, Edge) found; set CE_WEBUI_BROWSER")
        if not os.path.isfile(UNIT_TESTS):
            raise unittest.SkipTest(f"{UNIT_TESTS} not built; run the tests build first")
        cls.fixture = subprocess.Popen(
            [UNIT_TESTS, "--gtest_filter=WebUiFixtureServer.Serve"], cwd=os.path.dirname(UNIT_TESTS),
            env=dict(os.environ, CE_WEBUI_FIXTURE="1"), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL, text=True, bufsize=1)
        cls.url = cls._read_ready()
        cls.profile = tempfile.mkdtemp(prefix="ce_webui_e2e_")
        # A nested sandbox - a CI container, or this repository's own shell sandbox - has Chromium's GPU
        # process killed with STATUS_ACCESS_DENIED, and the browser then aborts with "GPU process isn't
        # usable. Goodbye.", resetting the DevTools socket before the first command. The page under test is
        # our own loopback document, so letting the browser start without its own sandbox is safe there;
        # it stays opt-in so an ordinary desktop keeps the default posture.
        flags = [browser, "--headless=new", f"--user-data-dir={cls.profile}", "--remote-debugging-port=0",
                 "--no-first-run", "--no-default-browser-check", "--disable-extensions", "--disable-sync",
                 "--disable-component-update", "--disable-gpu",
                 # A canvas readback is colour-managed against the monitor profile otherwise, and a wide-gamut
                 # display shifts every channel by one, so a pixel assertion would fail on one machine and pass
                 # on the next. Pin sRGB.
                 "--force-color-profile=srgb"]
        if os.environ.get("CE_WEBUI_BROWSER_NO_SANDBOX") == "1":
            flags.append("--no-sandbox")
        flags.append("about:blank")
        cls.browser = subprocess.Popen(flags, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        port_file = os.path.join(cls.profile, "DevToolsActivePort")
        wait_until(lambda: os.path.isfile(port_file) and os.path.getsize(port_file) > 0, 30, "the DevTools port")
        with open(port_file, "r", encoding="ascii") as handle:
            port = int(handle.readline().strip())
        targets = wait_until(lambda: [t for t in cls._json(port, "/json/list") if t.get("type") == "page"], 15,
                             "a page target")
        cls.page = Page(targets[0]["webSocketDebuggerUrl"])
        cls.page.call("Page.enable")
        # Installed before any page script, so an error during the first paint is caught too.
        cls.page.call("Page.addScriptToEvaluateOnNewDocument", source=ERROR_COLLECTOR_JS)
        cls.page.resize(1600, 1000)
        cls.page.call("Page.navigate", url=cls.url)
        cls.page.wait_for("document.getElementById('connection-text')?.textContent === 'Live'", "a live stream")

    @classmethod
    def tearDownClass(cls) -> None:
        page = getattr(cls, "page", None)
        if page:
            try:
                page.call("Browser.close")
            except (AssertionError, ConnectionError, OSError):
                pass
            page.ws.close()
        for name in ("browser", "fixture"):
            process = getattr(cls, name, None)
            if process is None:
                continue
            if name == "fixture" and process.stdin:
                try:
                    process.stdin.close()
                except OSError:
                    pass
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=10)
        if getattr(cls, "profile", None):
            shutil.rmtree(cls.profile, ignore_errors=True)

    @staticmethod
    def _json(port: int, path: str) -> List[Dict[str, Any]]:
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{port}{path}", timeout=5) as response:
                return json.loads(response.read().decode("utf-8"))
        except OSError:
            return []

    @classmethod
    def _read_ready(cls) -> str:
        assert cls.fixture.stdout is not None
        for line in cls.fixture.stdout:
            if line.startswith("READY url="):
                return line[len("READY url="):].strip()
        raise AssertionError("the fixture server ended before it was ready")

    @classmethod
    def send(cls, command: str) -> str:
        assert cls.fixture.stdin is not None and cls.fixture.stdout is not None
        cls.fixture.stdin.write(command + "\n")
        cls.fixture.stdin.flush()
        for line in cls.fixture.stdout:
            if line.startswith("OK ") or line.startswith("ERROR "):
                if line.startswith("ERROR "):
                    raise AssertionError(line.strip())
                return line.strip()
        raise AssertionError("the fixture server ended")

    def click(self, text: str) -> None:
        self.page.evaluate(f"{BUTTON_JS}({json.dumps(text)}).click()")

    def wizard_click(self, text: str) -> None:
        clicked = self.page.evaluate(
            f"(() => {{ const b = {WIZARD_BUTTON_JS}({json.dumps(text)}); if (!b) return false; b.click();"
            " return true; })()")
        self.assertTrue(clicked, f"the wizard offers a {text!r} button")

    def stat(self, label: str) -> Optional[str]:
        return self.page.evaluate(f"{STAT_JS}({json.dumps(label)})")

    def wait_stat(self, label: str, value: str) -> None:
        self.page.wait_for(f"{STAT_JS}({json.dumps(label)}) === {json.dumps(value)}", f"{label} = {value}")

    # The tests run in name order and share one page; test_9 closes the session.

    def test_1_the_shell_fills_the_window(self) -> None:
        self.page.screenshot("1_home")
        g = self.page.evaluate(GEOMETRY_JS)
        self.assertEqual(g["topbar"]["top"], 0, "the top bar starts the content column")
        self.assertAlmostEqual(g["content"]["top"], g["topbar"]["bottom"], delta=1)
        self.assertAlmostEqual(g["content"]["bottom"], g["vh"], delta=1, msg="the content scrolls inside the window")
        self.assertAlmostEqual(g["sidebar"]["width"], 248, delta=1, msg="the full sidebar from 1280 px up")
        # The connection state is one line at the foot of the sidebar, not a footer of the content column.
        self.assertLess(g["connection"]["right"], g["sidebar"]["right"] + 1, "the connection state is in the sidebar")
        self.assertGreater(g["connection"]["top"], g["vh"] - 80, "the connection state sits at the sidebar's foot")
        self.assertLess(g["connection"]["height"], 40, "the connection state is one line")
        self.assertAlmostEqual(g["content"]["left"], g["sidebar"]["right"], delta=1)
        left_gap = g["page"]["left"] - g["content"]["left"]
        right_gap = g["content"]["left"] + g["contentClient"] - g["page"]["right"]
        self.assertAlmostEqual(left_gap, right_gap, delta=2, msg="the page is centred in its column")

    def test_2_unmeasured_values_are_a_dash_not_zero(self) -> None:
        self.assertEqual(self.stat("State"), "Ready")
        self.assertEqual(self.stat("Recording"), "Idle")
        for label in ("Elapsed", "File size", "Bitrate", "Output free space", "Time left", "Dropped / repeated"):
            self.assertEqual(self.stat(label), DASH, f"{label} shows a value nobody measured")
        self.assertTrue(self.page.evaluate("document.querySelector('.meter-row').hidden"),
                        "no replay meter without a replay buffer")
        tops = self.page.evaluate(
            "[...document.querySelectorAll('.stat__value')].map(v => v.getBoundingClientRect().top)")
        self.assertLessEqual(len(set(round(t) for t in tops)), 2, "stat values sit on at most two lines")
        self.assertEqual(self.page.evaluate("document.querySelector('.health__label').textContent"), "Capture ready")

    def test_3_telemetry_and_a_hooked_game_appear_when_reported(self) -> None:
        self.send("telemetry on")
        self.send("target on")
        self.wait_stat("Output free space", "512 GB")
        self.page.wait_for("document.querySelector('.rows__value')?.textContent === 'Game-Win64-Shipping.exe'",
                           "the hooked game")
        self.page.screenshot("3_telemetry_target")
        self.assertEqual(self.stat("File size"), "700 MB")
        self.assertEqual(self.stat("Time left"), "23h 42m")
        self.assertIn("Direct3D 12", self.page.evaluate("document.querySelector('.rows').textContent"))

    def test_4_start_and_stop_recording(self) -> None:
        self.click("Start recording")
        self.wait_stat("Recording", "Live")
        self.page.wait_for("[...document.querySelectorAll('button')].some(b => b.textContent === 'Stop recording')",
                           "the stop button")
        self.page.screenshot("4_recording")
        self.click("Stop recording")
        self.wait_stat("Recording", "Idle")
        self.send("recording live replay")
        self.page.wait_for("!document.querySelector('.meter-row').hidden && "
                           "document.querySelector('.meter__value').textContent === '38%'", "the replay meter")
        self.page.wait_for(f"{BUTTON_JS}('Save replay')?.hidden === false", "the save replay button")
        self.page.screenshot("4_replay")
        self.send("recording idle")
        self.wait_stat("Recording", "Idle")

    def test_5_a_toast_reaches_the_page(self) -> None:
        self.send("toast Replay saved: clip.mp4")
        self.page.wait_for("document.querySelector('.toast')?.textContent === 'Replay saved: clip.mp4'", "the toast")

    def test_5b_a_screenshot_event_reaches_the_page(self) -> None:
        # The fixture hands the server a runtime event (tests/test_webui_fixture_server.cpp); the loop thread drains it
        # and publishes the `screenshot` event, and the page words the toast from the payload (js/boot.js), so this
        # covers the whole path from a runtime event to the DOM.
        self.send("screenshot shot-01.png")
        self.page.wait_for(
            "[...document.querySelectorAll('.toast .toast__text')]"
            ".some(t => t.textContent === 'Screenshot saved: shot-01.png')",
            "the screenshot toast")
        actions = self.page.evaluate(
            "[...document.querySelectorAll('.toast .toast__action')].map(b => b.textContent)")
        self.assertIn("Open", actions, "screenshot toast offers Open")
        self.assertIn("Show in folder", actions, "screenshot toast offers Show in folder")

    def test_6_the_theme_survives_a_reload(self) -> None:
        before = self.page.evaluate("document.documentElement.dataset.theme")
        self.page.evaluate(f"{THEME_BUTTON_JS}.click()")
        label = self.page.wait_for(
            "(() => { const b = [...document.querySelectorAll('button')].find(b => b.textContent.startsWith('Theme:'));"
            " return b && b.textContent !== 'Theme: System' ? b.textContent : null; })()", "a new theme label")
        self.page.reload()
        self.page.wait_for(f"[...document.querySelectorAll('button')].some(b => b.textContent === {json.dumps(label)})",
                           "the stored theme after a reload")
        self.page.wait_for("document.getElementById('connection-text')?.textContent === 'Live'", "a live stream")
        self.assertIsNotNone(before)

    def test_7_a_narrow_window_uses_the_rail(self) -> None:
        self.page.resize(900, 800)
        try:
            self.page.wait_for("document.querySelector('.sidebar').getBoundingClientRect().width === 64", "the rail")
            self.page.screenshot("7_rail")
            self.assertEqual(self.page.evaluate("getComputedStyle(document.querySelector('.nav__label')).display"),
                             "none", "the rail shows icons only")
        finally:
            self.page.resize(1600, 1000)

    def wait_for_pane_pixel(self, expression: str, what: str, width: int, height: int,
                            red: int, green: int, blue: int) -> None:
        """Waits for a pane canvas's pixel, within the readback's step-or-two colour shift.

        The canvas is filled with putImageData from the route's exact bytes, but a browser that colour-manages
        the canvas against the display profile reads a channel back one or two steps off (Brave does, even with
        --force-color-profile=srgb). The red/blue swap these panes guard moves a channel by twenty at least, so two
        steps of tolerance still fails a page that forgot it, while an exact comparison fails on a wide-gamut machine
        and passes on the next. The canvas size and alpha are held exactly: a pane sized from its own request or a
        transparent one fails however close its colour is.
        """
        seen = [""]

        def matches() -> bool:
            value = self.page.evaluate(expression)
            seen[0] = value or "no canvas"
            if not value:
                return False
            parts = [int(part) for part in value.split(",")]
            return (parts[0] == width and parts[1] == height and parts[5] == 255
                    and abs(parts[2] - red) <= 2 and abs(parts[3] - green) <= 2 and abs(parts[4] - blue) <= 2)

        # A timeout that says only "waiting for the pixel" cannot separate an absent canvas from a swapped one,
        # which is exactly the failure these rows exist to report.
        try:
            wait_until(matches, STEP_TIMEOUT_S, what)
        except AssertionError as error:
            suffix = f"; last seen {seen[0]}" if seen[0] else ""
            raise AssertionError(f"{error}{suffix}") from error

    def wait_for_preview_pixel(self, red: int, green: int, blue: int) -> None:
        self.wait_for_pane_pixel(PREVIEW_PIXEL_JS, "the preview pixel", 64, 36, red, green, blue)

    def wait_for_camera_pixel(self, red: int, green: int, blue: int) -> None:
        self.wait_for_pane_pixel(CAMERA_PIXEL_JS, "the camera pixel", 48, 40, red, green, blue)

    def test_7b_the_overlay_preview_paints_the_runtime_pixels(self) -> None:
        self.page.evaluate("location.hash = '#overlay'")
        self.page.wait_for("Boolean(document.querySelector('.preview__canvas'))", "the preview pane")
        # Sample 0 is the fixture's red pixel written as BGRA: a page that skipped the swap would read it blue.
        self.wait_for_preview_pixel(200, 40, 20)
        self.page.screenshot("7b_overlay_preview")
        self.click("Encoder overload")
        self.wait_for_preview_pixel(40, 200, 20)
        self.click("Bright")
        self.page.wait_for("document.querySelector('.preview__frame').dataset.backdrop === 'bright'",
                           "the chosen backdrop")
        # A pane that rendered is a pane that did not block a row: every control beside it stays enabled.
        self.assertTrue(
            self.page.evaluate("[...document.querySelectorAll('.content .setting input, .content .setting select, "
                               ".content .setting button')].every(e => !e.disabled)"),
            "the preview disabled a row while it rendered")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the preview")
        self.page.evaluate("location.hash = '#home'")
        self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")

    def test_7c_the_palette_focuses_a_row_inside_a_built_view(self) -> None:
        self.page.evaluate("location.hash = '#enhancements'")
        self.page.wait_for("Boolean(document.querySelector('.tabs__tab'))", "the Enhancements tabs")
        # The palette lists every row of the page, including the two cards a page module builds; choosing one opens
        # its tab and puts the focus on that row's control. `ce.palette.open()` is the entry point the Ctrl+K handler
        # calls, so this drives the palette itself rather than a copy of it.
        for label, card, key, tab in (
                ("Quality preset", ".preset-matrix", "DLSS.dlss_preset_quality", "DLSS and Streamline"),
                ("Special K", ".load-order", "ThirdParty.specialk_dll_path", "Third-party tools")):
            self.page.evaluate("ce.palette.open()")
            self.page.evaluate(f"""(() => {{
                const input = document.querySelector('.palette__input');
                input.value = {json.dumps(label)};
                input.dispatchEvent(new Event('input'));
            }})()""")
            chosen = self.page.evaluate(f"""(() => {{
                const option = [...document.querySelectorAll('.palette__item')].find(
                    item => item.querySelector('.palette__label').textContent === {json.dumps(label)});
                if (!option) return false;
                option.click();
                return true;
            }})()""")
            self.assertTrue(chosen, f"the palette offers the row {label!r}")
            self.page.wait_for(
                f"Boolean(document.activeElement && document.activeElement.closest('{card}'))",
                f"the focus on the {label} row")
            self.assertEqual(self.page.evaluate("document.activeElement.closest('.setting').dataset.key"), key,
                             "the palette focused the row it named")
            self.assertEqual(
                self.page.evaluate("document.querySelector('.tabs__tab[aria-selected=\"true\"]').textContent"), tab,
                "the row's tab is the one that opened")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the palette focus")
        self.page.evaluate("location.hash = '#home'")
        self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")

    def test_7d_a_reset_overlay_key_travels_as_its_default(self) -> None:
        self.page.evaluate("location.hash = '#overlay'")
        self.page.wait_for("Boolean(document.querySelector('.preview__canvas'))", "the preview pane")
        # The pane's first answer is the saved settings: waiting for its painted pixels (not the blank 960x540
        # initial canvas) guarantees render #1 finished on the worker before we snapshot the render counter.
        self.wait_for_preview_pixel(200, 40, 20)
        # The fixture stores Overlay.enabled=false and Overlay.show_fps=false and describes only the first of the two,
        # with the default "true". Both reset buttons are offered only because the snapshot stores both keys.
        ready = ("(() => { const a = document.querySelector('.setting[data-key=\"Overlay.enabled\"] .setting__reset');"
                 " const b = document.querySelector('.setting[data-key=\"Overlay.show_fps\"] .setting__reset');"
                 " return Boolean(a) && Boolean(b) && !a.hidden && !b.hidden; })()")
        self.page.wait_for(ready, "the reset buttons of the two stored overlay keys")

        def report() -> List[str]:
            return self.send("preview").split()

        before = int(report()[2])
        self.page.evaluate("""(() => {
            document.querySelector('.setting[data-key="Overlay.enabled"] .setting__reset').click();
            document.querySelector('.setting[data-key="Overlay.show_fps"] .setting__reset').click();
        })()""")
        fields = wait_until(lambda: (lambda r: r if int(r[2]) > before else None)(report()), STEP_TIMEOUT_S,
                            "the pane to ask the route for the reset keys")
        # The wire has no removal: the reset key the schema describes travels as its default text, and the one it does
        # not describe is left out. A draft that carried the stored text would read "false" twice here.
        self.assertEqual(fields[4], "1", "the draft carries exactly the described key")
        self.assertEqual(fields[5], "Overlay.enabled=true",
                         "a reset key travels as the schema's default text, not as the value it reset")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the reset preview")
        self.page.evaluate("location.hash = '#home'")
        self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")

    def test_7e_the_camera_preview_paints_the_runtime_frame(self) -> None:
        self.page.evaluate("location.hash = '#recording'")
        self.page.wait_for("Boolean(document.querySelector('.tabs__tab'))", "the Recording tabs")
        self.click("Face camera")
        self.page.wait_for("Boolean(document.querySelector('.camera__canvas'))", "the camera pane")

        def report() -> List[str]:
            # "OK camera <renders> <width> <height> <device>"
            return self.send("camera").split()

        # The pane names the camera the Camera row holds and asks for one frame at its own canvas: 48 x 40 and
        # 180,90,10,255 are the fixture's answer - a size the request never named and the BGRA colour (10, 90, 180)
        # after the swap. A page that skipped the swap reads 10,90,180; one that sized its canvas from its own request
        # reads 640,360.
        first = wait_until(lambda: (lambda f: f if len(f) > 5 and int(f[2]) > 0 else None)(report()), STEP_TIMEOUT_S,
                           "the pane to ask the camera route")
        self.wait_for_camera_pixel(180, 90, 10)
        self.page.screenshot("7e_camera_preview")
        self.assertEqual(first[5], "TestCamera", "the device the Camera row holds is the one the pane asks for")
        self.assertEqual(first[3] + "x" + first[4], "640x360", "the pane asks for its own canvas, the answer sizes it")
        # The preview is a read beside the editor: every placement control stays enabled while it paints.
        self.assertTrue(
            self.page.evaluate("[...document.querySelectorAll('.content .setting input, "
                               ".content .setting select, .content .setting button')].every(e => !e.disabled)"),
            "the camera preview disabled a row while it rendered")
        # One request per device change: the next camera is asked for exactly once and named above the picture. A pane
        # that polled would show a larger count here than the change it was told about.
        before = int(first[2])
        self.page.evaluate("""(() => {
            const input = document.querySelector('.setting[data-key="FaceCamera.device"] input');
            input.value = 'cam-two';
            input.dispatchEvent(new Event('input'));
        })()""")
        changed = wait_until(lambda: (lambda f: f if int(f[2]) > before else None)(report()), STEP_TIMEOUT_S,
                             "the pane to ask for the new camera")
        self.assertEqual(changed[5], "cam-two", "the changed row is the camera the pane asks for")
        self.assertEqual(int(changed[2]), before + 1, "one request per device change, not one per keystroke or a poll")
        self.page.wait_for("document.querySelector('.camera__device').textContent === 'Camera: cam-two'",
                           "the camera named above the picture")
        # Refresh is the second request a tab can make, and it makes exactly one.
        self.click("Refresh")
        refreshed = wait_until(lambda: (lambda f: f if int(f[2]) > int(changed[2]) else None)(report()),
                               STEP_TIMEOUT_S, "the explicit refresh")
        self.assertEqual(int(refreshed[2]), int(changed[2]) + 1, "Refresh asks once")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the camera preview")
        self.page.evaluate("location.hash = '#home'")
        self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")

    def test_7f_a_bare_profile_key_is_classified_by_its_setting(self) -> None:
        # A profile may spell a setting without its section ("enabled=" for Overlay.enabled), which the loader accepts.
        # The export's secret rule used to find no schema entry for such a key and fail closed, so the Backup card
        # listed ordinary settings (a profile's cpu_prerender_limit) as secrets and left them out of every export.
        flags = self.page.evaluate("""[ce.store.flags('Profile.Scripted Game.enabled'),
            ce.store.flags('Profile.Scripted Game.Overlay.enabled'),
            ce.store.flags('Profile.Scripted Game.no_such_setting')]""")
        self.assertEqual(flags[0], [], "a bare key carries the flags of the setting it names")
        self.assertEqual(flags[1], [], "a qualified key is found as before")
        self.assertEqual(flags[2], ["secret"], "a key the schema does not know still fails closed")

    def test_8_every_page_of_the_navigation_mounts_its_own_module(self) -> None:
        opens_before = int(self.send("opens").split()[-1])
        for page_id, selector in PAGE_SELECTORS.items():
            self.page.evaluate(f"location.hash = {json.dumps('#' + page_id)}")
            self.page.wait_for(f"Boolean(document.querySelector('.content {selector}'))", f"the {page_id} module")
            # The placeholder is what a page without a module shows, and it names the page it could not build.
            self.assertIsNone(
                self.page.evaluate(
                    "(id => { const empty = document.querySelector('.content .empty');"
                    " return empty && empty.textContent.indexOf('is not built') >= 0 ? empty.textContent : null; })"
                    f"({json.dumps(page_id)})"),
                f"the {page_id} page fell back to the shell's placeholder")
        self.page.screenshot("8_every_page")
        self.assertEqual(int(self.send("opens").split()[-1]) - opens_before, 0,
                         "a page opened the settings file by itself")
        self.page.evaluate("location.hash = '#home'")
        self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on any page")

    def test_8b_the_first_run_wizard_asks_once_and_writes_its_marker(self) -> None:
        # The fixture seeds the marker as written, so no earlier step meets the wizard: clearing it and reloading is
        # the first start this step tests.
        self.assertEqual(self.send("firstrun off"), "OK firstrun false")
        self.page.reload()
        self.page.wait_for("document.getElementById('connection-text')?.textContent === 'Live'", "a live stream")
        self.page.wait_for("Boolean(document.querySelector('.wizard'))", "the first-run wizard")
        self.page.screenshot("8b_wizard_folder")
        self.assertEqual(self.page.evaluate("document.querySelector('.wizard__step').textContent"), "Step 1 of 4")
        # The folder is typed: a folder window needs the desktop-user agent, so the step is the path row of the
        # Recording page - the same field, the same validation, and its empty value meaning the documented default.
        self.assertEqual(
            self.page.evaluate("document.querySelector('.wizard [data-key=\"Output.output_dir\"] input').placeholder"),
            "Default folder", "the folder is a typed field, not a picker")

        self.wizard_click("Next")
        self.assertEqual(
            self.page.evaluate("""(() => {
                const select = document.querySelector('.wizard [data-key="Video.encoder"] select');
                return select ? select.value + '|' + select.options[0].textContent : 'none';
            })()"""),
            "auto|Automatic", "Automatic is the encoder the wizard preselects, in the layout's own words")
        # The rail lists the four steps: the folder step is done, the encoder step is the current one, and a rail
        # step is a way back to it.
        rail = self.page.evaluate("""[...document.querySelectorAll('.wizard__progress-step')].map(
            b => b.dataset.step + ':' + b.dataset.state + ':' + (b.getAttribute('aria-current') || ''))""")
        self.assertEqual(rail, ["output:done:", "encoder:current:step", "hotkeys:todo:", "setup:todo:"])
        self.page.evaluate("document.querySelector('.wizard__progress-step[data-step=\"output\"]').click()")
        self.assertEqual(self.page.evaluate("document.querySelector('.wizard__step').textContent"), "Step 1 of 4")
        self.wizard_click("Next")

        self.wizard_click("Next")
        keys = self.page.evaluate("""(() => [...document.querySelectorAll('.wizard__key')].map(
            row => row.querySelector('.wizard__key-label').textContent + '='
                 + row.querySelector('.wizard__key-value').textContent))()""")
        self.assertIn("Start and stop recording=F9", keys, "the configured start and stop key")
        self.assertIn("Save the replay buffer=Ctrl + 5", keys, "a stored chord reads as a keyboard spells it")
        self.assertEqual(self.page.evaluate("document.querySelectorAll('.wizard__keys input').length"), 0,
                         "the hotkey overview is read-only")
        # The keys are registered with the system and the keyboard hook covers a game that suppresses them, so the step
        # must not tell a first-run user that a game has to be running and in front.
        intro = self.page.evaluate(
            "document.querySelector('.wizard__body[data-step=\"hotkeys\"] .wizard__intro').textContent") or ""
        self.assertIn("while Capture Engine runs", intro, "the hotkey step says when the keys work")
        self.assertNotIn("game has the focus", intro,
                         "the hotkey step asked for a focused game the runtime does not need")

        self.wizard_click("Next")
        self.page.wait_for(
            "document.querySelector('.wizard__setup-state')?.textContent === 'Elevation service running'",
            "the elevation service state")
        offers = self.page.evaluate("""(() => [...document.querySelectorAll('.wizard__setup-item')].map(
            item => item.querySelector('.wizard__setup-title').textContent + '|'
                 + item.querySelector('.wizard__setup-state').textContent))()""")
        self.assertIn("Elevation service|Elevation service running", offers,
                      "a present extra is shown in the runtime's own words")
        self.assertIn("PawnIO sensor driver|Not installed", offers, "an absent extra is still on the list")
        self.assertEqual(self.page.evaluate(
            "[...document.querySelectorAll('.wizard__setup-item')].filter("
            "i => i.querySelector('.health__check')).length"), 1,
            "the present extra carries the one check the setup list uses")
        self.page.screenshot("8b_wizard_setup")

        # The one action the wizard has for the rest of the setup is the settings file the pages already offer.
        opens_before = int(self.send("opens").split()[-1])
        self.wizard_click("Open the settings file")
        wait_until(lambda: int(self.send("opens").split()[-1]) == opens_before + 1, STEP_TIMEOUT_S,
                   "the settings file offer to reach the runtime")

        self.wizard_click("Done")
        self.page.wait_for("document.querySelector('.wizard') === null", "the wizard to close")
        self.assertEqual(self.page.evaluate(
            "[...document.querySelectorAll('.toast--error')].map(t => t.textContent)"), [], "no failure toast")
        # Done writes [UI] first_run_done through the editor's own apply, so the fixture itself has to hold it.
        self.assertEqual(self.send("firstrun"), "OK firstrun true", "Done wrote the marker")

        # A second load reads the marker and does not ask again, and the wizard raised no script error on the way.
        self.page.reload()
        self.page.wait_for("document.getElementById('connection-text')?.textContent === 'Live'", "a live stream")
        self.page.wait_for("Boolean(document.querySelector('.card__title'))", "the page behind the wizard")
        self.page.wait_for("ce.store.ready() === true && ce.store.value('UI.first_run_done') === 'true'",
                           "the marker the wizard wrote, read back by the page")
        self.assertFalse(self.page.evaluate("ce.wizard.shouldShow()"), "there is nothing left to ask")
        self.assertIsNone(self.page.evaluate("document.querySelector('.wizard')"),
                          "the wizard came back although the marker is written")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error in the wizard")

        # Closing the window writes nothing, so the next start asks again; Skip writes the marker Done does.
        self.send("firstrun off")
        self.page.reload()
        self.page.wait_for("Boolean(document.querySelector('.wizard'))", "the wizard once more")
        self.page.evaluate("document.querySelector('.wizard').close()")
        self.page.wait_for("document.querySelector('.wizard') === null", "the closed wizard")
        self.assertEqual(self.send("firstrun"), "OK firstrun false", "closing without Done wrote nothing")

        self.page.reload()
        self.page.wait_for("Boolean(document.querySelector('.wizard'))", "the wizard after closing it")
        self.wizard_click("Skip setup")
        self.page.wait_for("document.querySelector('.wizard') === null", "the skipped wizard")
        self.assertEqual(self.send("firstrun"), "OK firstrun true", "Skip wrote the same marker")
        self.page.wait_for("document.getElementById('connection-text')?.textContent === 'Live'", "a live stream")

    def test_8c_a_refused_marker_leaves_no_unsaved_change(self) -> None:
        # The marker is the wizard's only write, and a refusal writes nothing - so the draft must not keep it. A
        # leftover
        # would show an INI address in "Review changes" (no row is placed for the key, so the popover names the key
        # itself) and would hold boot.js's anyDirty() guard up, which is what stops a settings page from following
        # another tab's save. The fixture refuses every apply while `refuse on` holds.
        self.send("firstrun off")
        self.assertEqual(self.send("refuse on"), "OK refuse on")
        self.page.reload()
        self.page.wait_for("Boolean(document.querySelector('.wizard'))", "the first-run wizard")
        self.page.screenshot("8c_wizard_refused")
        # Done and Skip are one write (complete), and the wizard opens on step one: Skip reaches it without walking.
        self.wizard_click("Skip setup")
        self.page.wait_for("document.querySelector('.wizard') === null", "the wizard to close")
        self.assertEqual(self.send("firstrun"), "OK firstrun false", "a refused write saved nothing")
        # What the person is told: the failure is named, with the runtime's own sentence for it.
        failure = self.page.wait_for(
            "(() => { const t = document.querySelector('.toast--error'); return t ? t.textContent : ''; })()",
            "the refusal toast")
        self.assertEqual(
            failure,
            "Capture Engine did not save the setup marker. The settings file is read-only right now.",
            "the refusal names what failed and why",
        )
        # The write was the wizard's own, so it goes back out: no unsaved change is left, the whole global draft that a
        # later apply would send carries no marker, and the value on screen is still the one the file holds.
        self.assertEqual(self.page.evaluate("ce.store.dirtyKeys().join(',')"), "",
                         "the refused marker was left in the draft")
        self.assertEqual(self.page.evaluate("ce.store.anyDirty()"), False,
                         "the guard boot.js asks before a settings-event reload")
        self.assertEqual(self.page.evaluate("ce.store.value('UI.first_run_done')"), "false",
                         "the demonstrated value is still what the file holds")
        # The address itself must not reach a person: the apply bar's review names settings, never keys.
        self.page.evaluate("location.hash = '#settings'")
        self.page.wait_for("Boolean(document.querySelector('.applybar__summary'))", "the settings page's apply bar")
        self.assertEqual(self.page.evaluate("document.querySelector('.applybar__summary').textContent"),
                         "No unsaved changes.", "the refused marker left an unsaved change behind")
        self.click("Review changes")
        self.page.wait_for("Boolean(document.querySelector('.diff__body'))", "the review popover")
        self.assertNotIn("UI.first_run_done", self.page.evaluate("document.querySelector('.diff').textContent"),
                         "the review names no settings-file key")
        self.page.evaluate("document.querySelector('.diff').close()")
        self.assertEqual(self.send("refuse off"), "OK refuse off")
        self.page.evaluate("location.hash = '#home'")
        self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")

    def test_8d_an_unknown_marker_does_not_open_the_wizard(self) -> None:
        # A marker nobody could read is not an absent one. `ready()` is true even when the reads failed (store.js
        # sets it
        # after the attempt) and the marker then reads "" - the page of a session that has closed, where a reload would
        # put "Set up CaptureEngine" over the closed-page state with a Done that can only fail. The store's own load
        # failure is the second fact the gate asks, and `settings off` is how the fixture answers nothing at all.
        self.send("firstrun off")
        self.assertEqual(self.send("settings off"), "OK settings off")
        self.page.reload()
        self.page.wait_for("ce.store.ready() === true && ce.store.loadMessage() !== ''",
                           "a page whose settings could not be read")
        self.assertEqual(self.page.evaluate("ce.store.value('UI.first_run_done')"), "",
                         "the marker the gate reads is unknown, not absent")
        self.assertEqual(self.page.evaluate("ce.wizard.shouldShow()"), False,
                         "an unknown marker is not a missing one")
        self.assertIsNone(self.page.evaluate("document.querySelector('.wizard')"),
                          "the wizard opened over a failed load")
        self.page.screenshot("8d_failed_load")
        # The load failure is the condition and not the marker: with the settings answering again, the same page asks -
        # and closing that one writes nothing, so the next start asks too.
        self.assertEqual(self.send("settings on"), "OK settings on")
        self.page.reload()
        self.page.wait_for("Boolean(document.querySelector('.wizard'))", "the wizard once the settings answer")
        self.page.evaluate("document.querySelector('.wizard').close()")
        self.page.wait_for("document.querySelector('.wizard') === null", "the closed wizard")
        self.assertEqual(self.send("firstrun"), "OK firstrun false", "closing without Done wrote nothing")
        self.page.wait_for("document.getElementById('connection-text')?.textContent === 'Live'", "a live stream")

    def test_8e_the_games_page_lists_the_scan_and_adds_a_profile(self) -> None:
        # The fixture's scripted agent answers the installed-game scan, the folder picker and the ranking, so the whole
        # Games page - including Add game, whose real folder dialog cannot be driven from a browser - is reachable here.
        self.page.evaluate("location.hash = '#games'")
        self.page.wait_for("document.querySelectorAll('.games__row').length === 2", "the two installed games")
        self.page.screenshot("8e_games")
        rows = self.page.evaluate("""(() => {
            const rows = [];
            for (const row of document.querySelectorAll('.games__row')) {
                rows.push({
                    name: row.querySelector('.games__name').textContent,
                    meta: [...row.querySelectorAll('.games__meta')].map(item => item.textContent).join('|'),
                    sentence: (row.querySelector('.games__sentence') || {}).textContent || '',
                    action: row.querySelector('.games__actions button').textContent
                });
            }
            return rows;
        })()""")
        self.assertEqual([row["name"] for row in rows], ["Scripted Game", "Other Game"],
                         "the scan's list, in the order the route answers it")
        self.assertIn("C:\\Games\\Scripted Game\\game.exe", rows[0]["meta"], "the program the scan named")
        self.assertIn("Matches: game.exe", rows[0]["meta"], "the selector a profile would take")
        # The posture sentence is the scan's own: the route rebuilds it from the marker table the agent used, so
        # the page
        # shows the vendor's file and what the suggestion means rather than a word the page made up.
        self.assertIn("Easy Anti-Cheat", rows[0]["sentence"], "the anti-cheat posture of the marked game")
        self.assertEqual(rows[1]["sentence"], "The scan found no anti-cheat marker in this game's folder.",
                         "a game without a marker says exactly that")
        self.assertEqual([row["action"] for row in rows], ["Add", "Add"], "neither game has a profile yet")

        # Add game: the picker answers a folder and the ranking names its program, so the form shows the program, the
        # suggested name and the posture before anybody commits.
        self.click("Choose a folder")
        self.page.wait_for("document.getElementById('game-program').value !== ''", "the ranked program")
        self.assertEqual(self.page.evaluate("document.getElementById('game-program').value"),
                         "C:\\Games\\Scripted Game\\game.exe", "the executable the ranking named")
        self.assertEqual(self.page.evaluate("document.getElementById('game-name').value"), "Scripted Game",
                         "the profile name the route suggested")
        self.assertEqual(self.page.evaluate("document.querySelector('.games__folder').textContent"),
                         "Folder: C:\\Games\\Scripted Game", "the folder the person chose")
        self.assertIn("Easy Anti-Cheat", self.page.evaluate("document.querySelector('.games__posture').textContent"),
                      "the posture the ranking reported")

        # The commit is one apply through the settings editor's own write path, and the fixture reports exactly what it
        # carried: the selector, the quoted program and the conservative capture route when the ranking suggested one.
        self.click("Add game")
        self.page.wait_for(
            "[...document.querySelectorAll('.toast')].some(t => "
            "t.textContent === 'Added the profile \"Scripted Game\".')",
            "the added toast")
        self.page.screenshot("8e_games_added")
        self.assertEqual(
            self.send("change"),
            'OK change Scripted Game 4 process=game.exe;launch="C:\\Games\\Scripted Game\\game.exe";'
            "video_capture=wgc;dll_injection=never",
            "the change set Add game wrote")
        # Nothing was left in the editor's draft: the add is its own apply, not an unsaved change of the page.
        self.assertEqual(self.page.evaluate("ce.store.anyDirty()"), False, "the add left an unsaved change behind")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the Games page")
        self.page.evaluate("location.hash = '#home'")
        self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")

    def test_8f_the_benchmarks_page_compares_two_runs(self) -> None:
        # The fixture writes two reports into a temporary folder it names in the settings - one with the meta element,
        # one written before it existed - and a note that is not a report, which the route leaves out. The page sorts
        # newest first, so the older run, the baseline here, is the second row.
        self.page.evaluate("location.hash = '#benchmarks'")
        self.page.wait_for("document.querySelectorAll('.benchmarks__row').length === 2", "the two benchmark reports")
        self.assertEqual(
            self.page.evaluate(
                "[...document.querySelectorAll('.benchmarks__row .benchmarks__run')].map(n => n.textContent)"),
            ["Benchmark_B", "Benchmark_A"], "the newest report first, and no note among them")

        # The baseline: the older, current report, whose header the page reads out of its meta element.
        self.page.evaluate("document.querySelectorAll('.benchmarks__row input')[1].click()")
        self.page.wait_for("document.querySelectorAll('.benchmarks__row')[1].textContent.indexOf('DX12') >= 0",
                           "the current report's header")
        facts = self.page.evaluate("document.querySelectorAll('.benchmarks__row')[1].textContent")
        self.assertIn("DLSS_FG x3", facts, "the frame generation the report was recorded with")
        self.assertIn("2560x1440", facts, "the resolution the report was recorded at")

        # The run beside it: a report written before the meta element existed, read through the `const DATA` fallback.
        self.page.evaluate("document.querySelectorAll('.benchmarks__row input')[0].click()")
        self.page.wait_for("document.querySelectorAll('.benchmarks__kpi tbody tr').length === 6", "the KPI table")
        self.assertIn("Recorded before reports carried their details.",
                      self.page.evaluate("document.querySelectorAll('.benchmarks__row')[0].textContent"))
        rows = self.page.evaluate(BENCHMARK_KPI_JS)
        self.assertTrue(rows[0].startswith("Average|"), rows[0])
        self.assertIn("60.5 fps", rows[0], "the baseline's average")
        self.assertIn("64.5 fps", rows[0], "the second run's average, from its legacy literal")
        self.assertIn("+4.0", rows[0], "the change to the baseline, and +6.6% of it")
        self.assertIn("+6.6%", rows[0], "the same change as a percentage")
        self.assertTrue(rows[2].startswith("1% low|" + DASH), rows[2])
        self.page.screenshot("8f_benchmarks_compare")

        # One chart per picked run, each a canvas the page sized itself.
        canvases = self.page.evaluate(
            "[...document.querySelectorAll('.benchmarks__chart')].map(c => c.width + 'x' + c.height)")
        self.assertEqual(len(canvases), 2, "one chart per picked run")
        for size in canvases:
            self.assertGreater(min(int(part) for part in size.split("x")), 100, "a chart drawn at its card's size")

        # The mode switch is the report's own second reading: the display's cadence instead of the presented frame.
        self.page.evaluate(BENCHMARK_MODE_JS + "('Display cadence').click()")
        self.page.wait_for("document.querySelector('.benchmarks__kpi tbody tr')"
                           ".textContent.indexOf('59.5 fps') >= 0", "the display cadence statistics")
        self.assertIn("63.5 fps", self.page.evaluate(BENCHMARK_KPI_JS)[0], "the second run in the same mode")

        # The original file is the page's own link, named by the file's name and never by a path.
        links = self.page.evaluate("[...document.querySelectorAll('.benchmarks__open')]"
                                   ".map(a => a.getAttribute('download') + '|' + a.href)")
        self.assertIn("Benchmark_A_2026-12-01_10-00-00.html|", links[1], "the file is saved under its own name")
        self.assertIn("api/v1/benchmarks/report?name=Benchmark_A_2026-12-01_10-00-00.html", links[1])
        exports = self.page.evaluate("[...document.querySelectorAll('.benchmarks .card__actions .button')]"
                                     ".map(b => b.textContent + ':' + b.disabled)")
        self.assertIn("Export CSV:false", exports, "the export is offered once a run is read")
        self.assertIn("Export JSON:false", exports, "both formats are offered")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the Benchmarks page")

    def test_9_the_page_says_when_capture_engine_closed_it(self) -> None:
        self.send("stop")
        self.page.wait_for(f"document.getElementById('connection-text').textContent === {json.dumps(CLOSED_MESSAGE)}",
                           "the closed message")
        # Home's last status is history once the session ended: no "Ready", and no Start button that cannot work.
        self.page.wait_for("document.querySelector('.hero__title')?.textContent === 'This page was closed'",
                           "the closed headline")
        self.assertTrue(self.page.evaluate(f"{BUTTON_JS}('Start recording').disabled"),
                        "Start recording is disabled on a closed page")
        self.page.screenshot("9_closed")


if __name__ == "__main__":
    unittest.main()
