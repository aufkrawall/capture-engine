#!/usr/bin/env python3
"""Pack the web UI assets into the binary bundle captureengine.exe serves (llm-wiki/webui.md, slice 1A).

The page is compiled into the executable as RCDATA, so the app can never run with half a UI and no asset is
read from disk at runtime. This script owns the bundle format, which ``frontend/webui/webui_asset_bundle.cpp``
parses:

    "CEWA1\\n"
    u32 count
    count x { u32 path_len, path, u32 type_len, content_type, u32 etag_len, etag, u32 size, bytes }

Names are content-hashed (``styles/tokens.css`` -> ``styles/tokens.<16 hex>.css``) and every reference inside
``index.html`` is rewritten to the hashed name, which is what lets the server mark an asset immutable for a
year while the page itself is never cached.

    python tools/build/pack_webui_assets.py --write      # regenerate the bundle
    python tools/build/pack_webui_assets.py --check      # fail when the committed bundle is stale

Exit status: 0 current, 1 stale or unreadable, 2 usage.
"""

from __future__ import annotations

import argparse
import hashlib
import os
import re
import struct
import sys

ASSETS_DIR = os.path.join("frontend", "webui", "assets")
BUNDLE_PATH = os.path.join("frontend", "webui", "generated", "webui_bundle.bin")
MAGIC = b"CEWA1\n"
MAX_ASSET_BYTES = 512 * 1024
HASH_HEX = 16

CONTENT_TYPES = {
    ".html": "text/html; charset=utf-8",
    ".css": "text/css; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".json": "application/json; charset=utf-8",
    ".svg": "image/svg+xml",
    ".png": "image/png",
    ".ico": "image/x-icon",
    ".woff2": "font/woff2",
    ".txt": "text/plain; charset=utf-8",
}

# ``href="styles/x.css"`` and ``src="js/y.js"``: the only two forms the shell uses, deliberately, because a
# general URL rewrite is a bug factory and the assets are ours. ``json`` is the settings layout (llm-wiki/webui.md,
# slice 1B): a data document the editor fetches by name and the server validates, which is content-hashed like every
# other asset and therefore has to have its references rewritten with it.
REFERENCE = re.compile(r'(?P<attr>\b(?:href|src)=")(?P<path>[A-Za-z0-9._/-]+\.(?:css|js|json|svg|png|ico))(?=")')
# A script naming another asset in a string literal (``const WORKER_PATH = 'js/sse_worker.js'``), which has to be
# rewritten too: the bundle only carries the content-hashed name, so an unrewritten path is a 404 in the browser.
QUOTED_ASSET = re.compile(r"""(?P<quote>['"])(?P<path>[A-Za-z0-9._/-]+\.(?:css|js|json|svg|png|ico))(?P=quote)""")


def project_root() -> str:
    return os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))


def relative_files(root: str) -> list[str]:
    assets = os.path.join(root, ASSETS_DIR)
    if not os.path.isdir(assets):
        return []
    collected: list[str] = []
    for current, _dirs, files in os.walk(assets):
        for name in sorted(files):
            # Documentation stays documentation: only what a page can request is packed.
            if name.lower().endswith(".md"):
                continue
            absolute = os.path.join(current, name)
            collected.append(os.path.relpath(absolute, assets).replace("\\", "/"))
    return sorted(collected)


def content_type(path: str) -> str:
    return CONTENT_TYPES.get(os.path.splitext(path)[1].lower(), "application/octet-stream")


def hashed_name(path: str, content: bytes) -> str:
    digest = hashlib.sha256(content).hexdigest()[:HASH_HEX]
    stem, extension = os.path.splitext(path)
    return f"{stem}.{digest}{extension}"


def build_bundle(root: str) -> tuple[bytes, list[tuple[str, str, str, int]]]:
    """Returns the packed bytes and a manifest of (hashed name, type, etag, size) for the report."""
    assets = os.path.join(root, ASSETS_DIR)
    contents: dict[str, bytes] = {}
    for relative in relative_files(root):
        with open(os.path.join(assets, relative), "rb") as handle:
            data = handle.read()
        if len(data) > MAX_ASSET_BYTES:
            raise ValueError(f"{relative} is {len(data)} bytes; the bundle cap is {MAX_ASSET_BYTES}")
        contents[relative] = data

    hashed: dict[str, str] = {name: hashed_name(name, data) for name, data in contents.items()}

    def rewrite_references(text: str, owner: str, pattern: re.Pattern[str], group: str) -> str:
        def replace(match: re.Match[str]) -> str:
            target = match.group(group)
            if target in hashed.values():
                return match.group(0)  # already rewritten by an earlier pass of this run
            replacement = hashed.get(target)
            if replacement is None:
                # A reference to a file the bundle does not carry would be a 404 in the browser, so the packer
                # refuses to build one instead of shipping it.
                raise ValueError(f"{owner} references {target}, which is not part of the bundle")
            return match.group(0).replace(target, replacement)

        return pattern.sub(replace, text)

    # A script may name another script in a string (api.js hands the worker path to SharedWorker), so the quoted
    # form is rewritten as well. The referenced file is a leaf, so rewriting it moves no other name; the loop runs
    # until the names stop moving, so a future chain of references cannot leave a stale hash behind.
    for _ in range(4):
        changed = False
        for name in sorted(contents):
            if not name.endswith(".js"):
                continue
            text = contents[name].decode("utf-8")
            updated = rewrite_references(text, name, QUOTED_ASSET, "path")
            if updated != text:
                contents[name] = updated.encode("utf-8")
                hashed[name] = hashed_name(name, contents[name])
                changed = True
        if not changed:
            break

    index = contents.get("index.html")
    if index is not None:
        rewritten = rewrite_references(index.decode("utf-8"), "index.html", REFERENCE, "path")
        contents["index.html"] = rewritten.encode("utf-8")
        hashed["index.html"] = "index.html"

    entries: list[tuple[str, str, str, bytes]] = []
    for original, data in sorted(contents.items()):
        name = hashed[original]
        etag = hashlib.sha256(data).hexdigest()[:32]
        entries.append((name, content_type(name), etag, data))

    blob = bytearray(MAGIC)
    blob += struct.pack("<I", len(entries))
    for name, kind, etag, data in entries:
        for field in (name.encode("utf-8"), kind.encode("utf-8"), etag.encode("utf-8")):
            blob += struct.pack("<I", len(field)) + field
        blob += struct.pack("<I", len(data)) + data
    manifest = [(name, kind, etag, len(data)) for name, kind, etag, data in entries]
    return bytes(blob), manifest


def write_bundle(root: str, blob: bytes) -> str:
    target = os.path.join(root, BUNDLE_PATH)
    os.makedirs(os.path.dirname(target), exist_ok=True)
    with open(target, "wb") as handle:
        handle.write(blob)
    return target


def read_committed(root: str) -> bytes:
    target = os.path.join(root, BUNDLE_PATH)
    if not os.path.exists(target):
        return b""
    with open(target, "rb") as handle:
        return handle.read()


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description="Pack the CaptureEngine web UI assets.")
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument("--write", action="store_true", help="regenerate the bundle")
    group.add_argument("--check", action="store_true", help="fail when the bundle is stale")
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args(argv)

    root = project_root()
    try:
        blob, manifest = build_bundle(root)
    except (OSError, ValueError) as error:
        print(f"pack_webui_assets: {error}", file=sys.stderr)
        return 1

    if args.check:
        if read_committed(root) != blob:
            print("pack_webui_assets: the committed bundle is stale; run --write", file=sys.stderr)
            return 1
        if not args.quiet:
            print(f"pack_webui_assets: bundle current ({len(manifest)} assets, {len(blob)} bytes)")
        return 0

    target = write_bundle(root, blob)
    if not args.quiet:
        print(f"pack_webui_assets: wrote {len(manifest)} assets, {len(blob)} bytes to {target}")
        for name, kind, _etag, size in manifest:
            print(f"  {size:>8}  {kind:<32} {name}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
