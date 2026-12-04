"""Asset lint for the web UI (llm-wiki/webui.md, invariant 6 and section 12).

The browser assets are the one part of the web UI that no C++ test can inspect, so the rules that make them
safe are enforced here, on the files themselves, on every gate:

* no ``innerHTML``/``outerHTML``/``insertAdjacentHTML``/``document.write``, no ``eval``/``new Function``, no
  ``javascript:`` URL and no inline event handler - DOM text goes through ``textContent``;
* no reference to a network origin, no CDN, no external font or image;
* the shell has no inline ``<script>`` or ``<style>``, because the page is served with a CSP that forbids them;
* every stylesheet and script the shell references exists, and every asset is referenced (no orphans);
* every asset stays under the 800-line ceiling the C++ tree uses;
* the committed bundle matches the assets, so the executable cannot ship a page that no longer matches its
  sources (``tools/build/pack_webui_assets.py --check``).
"""

from __future__ import annotations

import os
import re
import sys
import unittest

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
ASSETS = os.path.join(ROOT, "frontend", "webui", "assets")

FORBIDDEN = {
    "innerHTML": "DOM text must go through textContent",
    "outerHTML": "DOM text must go through textContent",
    "insertAdjacentHTML": "DOM text must go through textContent",
    "document.write": "no document.write",
    "eval(": "no eval",
    "new Function": "no new Function",
    "javascript:": "no javascript: URL",
}
INLINE_HANDLER = re.compile(r"<[^>]*\son[a-z]+\s*=", re.IGNORECASE)
EXTERNAL_URL = re.compile(r"""(?:src|href)\s*=\s*["']?(?:https?:)?//""", re.IGNORECASE)
CSS_EXTERNAL = re.compile(r"url\(\s*['\"]?(?:https?:)?//", re.IGNORECASE)
SCRIPT_TAG = re.compile(r"<script\b([^>]*)>", re.IGNORECASE)
STYLE_TAG = re.compile(r"<style\b", re.IGNORECASE)
REFERENCE = re.compile(r"""(?:src|href)\s*=\s*["']([^"']+)["']""", re.IGNORECASE)
# A script may name another asset in a string (js/api.js hands the worker path to `new SharedWorker`).
QUOTED_ASSET = re.compile(r"""['"]([A-Za-z0-9._/-]+\.(?:js|css|svg|png|ico))['"]""")
HTML_COMMENT = re.compile(r"<!--.*?-->", re.DOTALL)
MAX_LINES = 800


def asset_files() -> list[str]:
    collected: list[str] = []
    for current, _dirs, files in os.walk(ASSETS):
        for name in sorted(files):
            collected.append(os.path.join(current, name))
    return sorted(collected)


def read(path: str) -> str:
    with open(path, encoding="utf-8") as handle:
        return handle.read()


def relative(path: str) -> str:
    return os.path.relpath(path, ASSETS).replace("\\", "/")


class WebUiAssetTest(unittest.TestCase):
    def setUp(self) -> None:
        self.files = asset_files()

    def test_assets_exist(self) -> None:
        self.assertTrue(os.path.isdir(ASSETS), f"{ASSETS} is missing")
        self.assertTrue(self.files, "the web UI has no assets")
        self.assertIn("index.html", [relative(path) for path in self.files])

    def test_no_forbidden_dom_apis(self) -> None:
        for path in self.files:
            if not path.endswith((".js", ".html")):
                continue
            text = read(path)
            for token, reason in FORBIDDEN.items():
                self.assertNotIn(token, text, f"{relative(path)}: {reason} ({token})")

    def test_no_inline_event_handlers(self) -> None:
        for path in self.files:
            if not path.endswith(".html"):
                continue
            self.assertIsNone(INLINE_HANDLER.search(read(path)), f"{relative(path)}: inline event handler")

    def test_no_external_origins(self) -> None:
        for path in self.files:
            if not path.endswith((".js", ".html", ".css")):
                continue
            text = read(path)
            self.assertIsNone(EXTERNAL_URL.search(text), f"{relative(path)}: external URL")
            self.assertIsNone(CSS_EXTERNAL.search(text), f"{relative(path)}: external url() in CSS")

    def test_shell_has_no_inline_script_or_style(self) -> None:
        # Comments explain the rule and must not trip it, so they are stripped before scanning.
        index = HTML_COMMENT.sub("", read(os.path.join(ASSETS, "index.html")))
        self.assertIsNone(STYLE_TAG.search(index), "index.html: inline <style> violates the CSP")
        for attributes in SCRIPT_TAG.findall(index):
            self.assertIn("src=", attributes, "index.html: inline <script> violates the CSP")

    def test_every_reference_exists(self) -> None:
        index = read(os.path.join(ASSETS, "index.html"))
        for reference in REFERENCE.findall(index):
            if reference.startswith(("#", "data:", "blob:")):
                continue
            target = os.path.normpath(os.path.join(ASSETS, reference))
            self.assertTrue(os.path.isfile(target), f"index.html references {reference}, which does not exist")

    def test_no_orphan_assets(self) -> None:
        referenced = set()
        for path in self.files:
            if not path.endswith((".html", ".css", ".js")):
                continue
            text = read(path)
            for reference in REFERENCE.findall(text) + QUOTED_ASSET.findall(text):
                referenced.add(os.path.basename(reference))
                referenced.add(reference.replace("\\", "/"))
        for path in self.files:
            name = relative(path)
            if name == "index.html" or name.endswith("README.md"):
                continue
            self.assertTrue(name in referenced or os.path.basename(name) in referenced,
                            f"{name} is not referenced by the shell")

    def test_assets_stay_under_the_line_ceiling(self) -> None:
        for path in self.files:
            if not path.endswith((".js", ".css", ".html")):
                continue
            lines = read(path).count("\n") + 1
            self.assertLessEqual(lines, MAX_LINES, f"{relative(path)} has {lines} lines (ceiling {MAX_LINES})")

    def test_committed_bundle_is_current(self) -> None:
        sys.path.insert(0, os.path.join(ROOT, "tools", "build"))
        try:
            import pack_webui_assets
        finally:
            sys.path.pop(0)
        blob, _manifest = pack_webui_assets.build_bundle(ROOT)
        committed = pack_webui_assets.read_committed(ROOT)
        self.assertEqual(len(committed), len(blob),
                         "the committed bundle is stale; run python tools/build/pack_webui_assets.py --write")
        self.assertEqual(committed, blob, "the committed bundle is stale; run tools/build/pack_webui_assets.py --write")


if __name__ == "__main__":
    unittest.main()
