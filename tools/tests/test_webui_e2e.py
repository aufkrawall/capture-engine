"""The web UI in a real browser (llm-wiki/webui-plan.md section 12 "Browser E2E", Slice 1A item 11).

Drives a Chromium-family browser found on this machine (Chrome, Brave or Edge; CE_WEBUI_BROWSER overrides) in headless
mode with a throwaway profile, over the DevTools protocol through a minimal RFC 6455 client, against the fixture
server in unit_tests.exe (tests/test_webui_fixture_server.cpp: the real server, transport and committed bundle over a
scripted runtime). Waits only on DOM state. With no browser or no unit_tests.exe the tests are skipped with the reason.

What it pins: the shell's geometry (top bar on top, footer at the bottom, content beside the sidebar, the page centred),
a live event stream, unmeasured values shown as an em dash instead of zero, telemetry and a hooked game once the runtime
reports them, Start/Stop recording through the API, a theme that survives a reload, a toast, the sidebar rail on a
narrow window, and the closed page after CaptureEngine stops. Security behaviour is covered by the C++ tests.
CE_WEBUI_E2E_SCREENSHOTS=<folder> saves a PNG at each step for a human look.
"""

from __future__ import annotations

import base64
import json
import os
import shutil
import socket
import struct
import subprocess
import tempfile
import time
import unittest
import urllib.parse
import urllib.request
from typing import Any, Dict, List, Optional

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
UNIT_TESTS = os.path.join(ROOT, "tests", "unit_tests.exe")
DASH = "—"
CLOSED_MESSAGE = "CaptureEngine closed this page. Click the tray icon to open it again."
STEP_TIMEOUT_S = 15.0


def find_browser() -> Optional[str]:
    override = os.environ.get("CE_WEBUI_BROWSER")
    if override:
        return override if os.path.isfile(override) else None
    roots = [os.environ.get(name, "") for name in ("ProgramFiles", "ProgramFiles(x86)", "LOCALAPPDATA")]
    relative = [
        ("Google", "Chrome", "Application", "chrome.exe"),
        ("BraveSoftware", "Brave-Browser", "Application", "brave.exe"),
        ("Microsoft", "Edge", "Application", "msedge.exe"),
    ]
    for parts in relative:
        for root in roots:
            candidate = os.path.join(root, *parts) if root else ""
            if candidate and os.path.isfile(candidate):
                return candidate
    return None


def wait_until(predicate, timeout_s: float, what: str):
    """Polls a readiness condition (a file, a DOM state) until it holds; never a fixed delay."""
    deadline = time.monotonic() + timeout_s
    while True:
        value = predicate()
        if value:
            return value
        if time.monotonic() > deadline:
            raise AssertionError(f"timed out after {timeout_s:.0f} s waiting for {what}")
        time.sleep(0.05)


class WebSocket:
    """Just enough RFC 6455 for one DevTools connection: text frames, masking, continuation, ping."""

    def __init__(self, url: str) -> None:
        parsed = urllib.parse.urlparse(url)
        if parsed.port is None:
            raise ConnectionError(f"no port in the DevTools address {url}")
        self.sock = socket.create_connection((parsed.hostname, parsed.port), timeout=STEP_TIMEOUT_S)
        key = base64.b64encode(os.urandom(16)).decode("ascii")
        request = (f"GET {parsed.path} HTTP/1.1\r\nHost: {parsed.hostname}:{parsed.port}\r\nUpgrade: websocket\r\n"
                   f"Connection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n")
        self.sock.sendall(request.encode("ascii"))
        head = b""
        while b"\r\n\r\n" not in head:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError("the browser closed the DevTools handshake")
            head += chunk
        if b" 101 " not in head.split(b"\r\n", 1)[0]:
            raise ConnectionError(head.split(b"\r\n", 1)[0].decode("latin-1"))
        self.buffer = head.split(b"\r\n\r\n", 1)[1]

    def _read(self, count: int) -> bytes:
        while len(self.buffer) < count:
            chunk = self.sock.recv(65536)
            if not chunk:
                raise ConnectionError("the DevTools connection closed")
            self.buffer += chunk
        data, self.buffer = self.buffer[:count], self.buffer[count:]
        return data

    def _send_frame(self, opcode: int, payload: bytes) -> None:
        header = bytes([0x80 | opcode])
        length = len(payload)
        if length < 126:
            header += bytes([0x80 | length])
        elif length < 65536:
            header += bytes([0x80 | 126]) + struct.pack(">H", length)
        else:
            header += bytes([0x80 | 127]) + struct.pack(">Q", length)
        mask = os.urandom(4)
        self.sock.sendall(header + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))

    def send(self, text: str) -> None:
        self._send_frame(0x1, text.encode("utf-8"))

    def receive(self) -> str:
        message = b""
        while True:
            first, second = self._read(2)
            opcode = first & 0x0F
            length = second & 0x7F
            if length == 126:
                length = struct.unpack(">H", self._read(2))[0]
            elif length == 127:
                length = struct.unpack(">Q", self._read(8))[0]
            payload = self._read(length)
            if opcode == 0x9:
                self._send_frame(0xA, payload)
                continue
            if opcode == 0x8:
                raise ConnectionError("the browser closed the DevTools connection")
            message += payload
            if first & 0x80:
                return message.decode("utf-8")

    def close(self) -> None:
        try:
            self.sock.close()
        except OSError:
            pass


class Page:
    """One browser tab over CDP."""

    def __init__(self, ws_url: str) -> None:
        self.ws = WebSocket(ws_url)
        self.next_id = 0

    def call(self, method: str, **params: Any) -> Dict[str, Any]:
        self.next_id += 1
        self.ws.send(json.dumps({"id": self.next_id, "method": method, "params": params}))
        while True:
            reply = json.loads(self.ws.receive())
            if reply.get("id") == self.next_id:
                if "error" in reply:
                    raise AssertionError(f"{method}: {reply['error']}")
                return reply.get("result", {})

    def evaluate(self, expression: str) -> Any:
        result = self.call("Runtime.evaluate", expression=expression, returnByValue=True, awaitPromise=True)
        if "exceptionDetails" in result:
            raise AssertionError(f"{expression}: {result['exceptionDetails'].get('text')}")
        return result.get("result", {}).get("value")

    def wait_for(self, expression: str, what: str) -> Any:
        return wait_until(lambda: self.evaluate(expression), STEP_TIMEOUT_S, what)

    def resize(self, width: int, height: int) -> None:
        self.call("Emulation.setDeviceMetricsOverride", width=width, height=height, deviceScaleFactor=1, mobile=False)

    def screenshot(self, name: str) -> None:
        folder = os.environ.get("CE_WEBUI_E2E_SCREENSHOTS")
        if not folder:
            return
        os.makedirs(folder, exist_ok=True)
        data = self.call("Page.captureScreenshot", format="png")["data"]
        with open(os.path.join(folder, name + ".png"), "wb") as handle:
            handle.write(base64.b64decode(data))


# The texts the Home page shows for one stat, looked up by its label.
STAT_JS = ("(label => { for (const s of document.querySelectorAll('.stat')) {"
           " if (s.querySelector('.stat__label').textContent === label)"
           " return s.querySelector('.stat__value').textContent;"
           " } return null; })")
ERROR_COLLECTOR_JS = """window.__ceErrors = [];
addEventListener('error', e => window.__ceErrors.push(String(e.message)));
addEventListener('unhandledrejection', e => window.__ceErrors.push(String(e.reason)));"""
# The page ids of the navigation and the sentence each unbuilt page starts with.
UNBUILT_PAGES = {
    "games": "Game profiles cannot be edited here yet.",
    "recording": "These settings cannot be changed here yet.",
    "audio": "These settings cannot be changed here yet.",
    "overlay": "These settings cannot be changed here yet.",
    "enhancements": "These settings cannot be changed here yet.",
    "library": "Recordings, replays and screenshots are not listed here yet.",
    "benchmarks": "Benchmark results cannot be compared here yet.",
    "settings": "Theme and sidebar are at the bottom of the sidebar.",
}
BUTTON_JS = "(text => [...document.querySelectorAll('button')].find(b => b.textContent === text))"
THEME_BUTTON_JS = "[...document.querySelectorAll('button')].find(b => b.textContent.startsWith('Theme:'))"
GEOMETRY_JS = """(() => {
  const box = s => { const r = document.querySelector(s).getBoundingClientRect();
    return {left: r.left, top: r.top, right: r.right, bottom: r.bottom, width: r.width, height: r.height}; };
  const content = document.querySelector('.content');
  return {vw: innerWidth, vh: innerHeight, sidebar: box('.sidebar'), topbar: box('.topbar'), content: box('.content'),
          footer: box('.footer'), page: box('.page'), contentClient: content.clientWidth};
})()"""


@unittest.skipUnless(os.name == "nt", "the fixture server is a Windows test binary")
class WebUiInTheBrowser(unittest.TestCase):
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
        cls.browser = subprocess.Popen(
            [browser, "--headless=new", f"--user-data-dir={cls.profile}", "--remote-debugging-port=0",
             "--no-first-run", "--no-default-browser-check", "--disable-extensions", "--disable-sync",
             "--disable-component-update", "about:blank"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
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

    def stat(self, label: str) -> Optional[str]:
        return self.page.evaluate(f"{STAT_JS}({json.dumps(label)})")

    def wait_stat(self, label: str, value: str) -> None:
        self.page.wait_for(f"{STAT_JS}({json.dumps(label)}) === {json.dumps(value)}", f"{label} = {value}")

    # The tests run in name order and share one page; test_9 closes the session.

    def test_1_the_shell_fills_the_window(self) -> None:
        self.page.screenshot("1_home")
        g = self.page.evaluate(GEOMETRY_JS)
        self.assertEqual(g["topbar"]["top"], 0, "the top bar starts the content column")
        self.assertAlmostEqual(g["footer"]["bottom"], g["vh"], delta=1, msg="the footer sits at the bottom")
        self.assertLess(g["footer"]["height"], 60, "the footer is one line, not the rest of the window")
        self.assertAlmostEqual(g["content"]["top"], g["topbar"]["bottom"], delta=1)
        self.assertAlmostEqual(g["content"]["bottom"], g["footer"]["top"], delta=1, msg="content fills to the footer")
        self.assertAlmostEqual(g["sidebar"]["width"], 220, delta=1, msg="the full sidebar from 1280 px up")
        self.assertAlmostEqual(g["content"]["left"], g["sidebar"]["right"], delta=1)
        left_gap = g["page"]["left"] - g["content"]["left"]
        right_gap = g["content"]["left"] + g["contentClient"] - g["page"]["right"]
        self.assertAlmostEqual(left_gap, right_gap, delta=2, msg="the page is centred in its column")

    def test_2_unmeasured_values_are_a_dash_not_zero(self) -> None:
        self.assertEqual(self.stat("State"), "Ready")
        self.assertEqual(self.stat("Recording"), "Idle")
        for label in ("Elapsed", "File size", "Bitrate", "Output free space", "Dropped / repeated"):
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

    def test_6_the_theme_survives_a_reload(self) -> None:
        before = self.page.evaluate("document.documentElement.dataset.theme")
        self.page.evaluate(f"{THEME_BUTTON_JS}.click()")
        label = self.page.wait_for(
            "(() => { const b = [...document.querySelectorAll('button')].find(b => b.textContent.startsWith('Theme:'));"
            " return b && b.textContent !== 'Theme: System' ? b.textContent : null; })()", "a new theme label")
        self.page.call("Page.reload")
        self.page.wait_for(f"[...document.querySelectorAll('button')].some(b => b.textContent === {json.dumps(label)})",
                           "the stored theme after a reload")
        self.page.wait_for("document.getElementById('connection-text')?.textContent === 'Live'", "a live stream")
        self.assertIsNotNone(before)

    def test_7_a_narrow_window_uses_the_rail(self) -> None:
        self.page.resize(900, 800)
        try:
            self.page.wait_for("document.querySelector('.sidebar').getBoundingClientRect().width === 56", "the rail")
            self.page.screenshot("7_rail")
            self.assertEqual(self.page.evaluate("getComputedStyle(document.querySelector('.nav__label')).display"),
                             "none", "the rail shows icons only")
        finally:
            self.page.resize(1600, 1000)

    def test_8_every_page_renders_and_says_what_is_not_built(self) -> None:
        opens_before = int(self.send("opens").split()[-1])
        offered = 0
        for page_id, sentence in UNBUILT_PAGES.items():
            self.page.evaluate(f"location.hash = {json.dumps('#' + page_id)}")
            self.page.wait_for(
                f"document.querySelector('.content .empty')?.textContent.startsWith({json.dumps(sentence)})",
                f"the {page_id} page")
            if self.page.evaluate(f"Boolean({BUTTON_JS}('Open settings file'))"):
                self.click("Open settings file")
                offered += 1
                self.page.wait_for(f"{BUTTON_JS}('Open settings file')?.disabled === false", "the open request")
        self.page.screenshot("8_settings_page")
        self.assertEqual(offered, 6, "every settings-backed page offers the settings file")
        self.assertEqual(int(self.send("opens").split()[-1]) - opens_before, offered)
        self.page.evaluate("location.hash = '#home'")
        self.page.wait_for("document.querySelector('.card__title')?.textContent === 'Recording'", "Home again")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on any page")

    def test_9_the_page_says_when_capture_engine_closed_it(self) -> None:
        self.send("stop")
        self.page.wait_for(f"document.getElementById('connection-text').textContent === {json.dumps(CLOSED_MESSAGE)}",
                           "the closed message")
        self.page.screenshot("9_closed")


if __name__ == "__main__":
    unittest.main()
