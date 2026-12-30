"""The DevTools client the browser test drives.

`tools/tests/test_webui_e2e.py` uses these four pieces and nothing else: the browser lookup, the poll-until-ready helper
and one CDP tab over a minimal RFC 6455 client. They live here because the steps that use them filled the test module to
past the 800-line ceiling the tree keeps (tools/build/build_tests.py, FILE_SIZE_LIMIT); nothing in this module
knows about
CaptureEngine, and it is not a self-test of its own.

Every wait is on an observable state of the page or the file system - a DOM predicate, the DevTools port file - never on
a fixed delay.
"""

from __future__ import annotations

import base64
import json
import os
import socket
import struct
import time
import urllib.parse
from typing import Any, Dict, List, Optional

try:
    from tools.tests.hang_limit import HANG_LIMIT_S
except ImportError:
    from hang_limit import HANG_LIMIT_S  # type: ignore[no-redef]

STEP_TIMEOUT_S = float(HANG_LIMIT_S)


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
        self.watched: Optional[str] = None  # the one event kept while waiting for replies
        self.events: List[Dict[str, Any]] = []

    def wait_event(self) -> Dict[str, Any]:
        """The next `watched` event, with its parameters."""
        while not self.events:
            message = json.loads(self.ws.receive())
            if message.get("method") == self.watched:
                self.events.append(message)
        return self.events.pop(0)["params"]

    def call(self, method: str, **params: Any) -> Dict[str, Any]:
        self.next_id += 1
        self.ws.send(json.dumps({"id": self.next_id, "method": method, "params": params}))
        while True:
            reply = json.loads(self.ws.receive())
            if self.watched and reply.get("method") == self.watched:
                self.events.append(reply)
            if reply.get("id") == self.next_id:
                if "error" in reply:
                    raise AssertionError(f"{method}: {reply['error']}")
                return reply.get("result", {})

    def evaluate(self, expression: str) -> Any:
        result = self.call("Runtime.evaluate", expression=expression, returnByValue=True, awaitPromise=True)
        if "exceptionDetails" in result:
            # The exception's own description, because "Uncaught" alone names neither the value nor the line a
            # step died on.
            details = result["exceptionDetails"]
            description = (details.get("exception") or {}).get("description") or details.get("text")
            raise AssertionError(f"{expression}: {description}")
        return result.get("result", {}).get("value")

    def wait_for(self, expression: str, what: str) -> Any:
        return wait_until(lambda: self.evaluate(expression), STEP_TIMEOUT_S, what)

    def reload(self) -> None:
        """Reloads the page and waits until the previous document has been replaced."""
        self.evaluate("window.__ceBeforeReload = true")
        self.call("Page.reload")
        self.wait_for("window.__ceBeforeReload === undefined && document.readyState === 'complete'",
                      "the reloaded document")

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
