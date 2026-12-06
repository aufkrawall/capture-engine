#!/usr/bin/env python3
"""Rasterize the tray icon master drawing into the committed icon files.

``assets/icon/captureengine_icon.svg`` is the one drawing: a slate viewfinder frame plus one indicator per runtime
state (a red dot while recording, a steel-blue ring for the Replay Buffer, a warm hollow frame while shutting down).
This script turns it into the four multi-size ``captureengine/icon_*.ico`` files that ``captureengine.rc`` embeds
and ``frontend/tray/tray.cpp`` loads, so the shape lives in one editable place and the binaries never drift from
it by hand.

    python assets/icon/generate_icons.py             # rewrite the four ICO files and verify what was written
    python assets/icon/generate_icons.py --preview   # also write build/icon_preview/icon_sheet.png

Standard library only, on purpose: no Pillow, no ImageMagick and no SVG renderer to install. The SVG subset is
rect and circle (optionally inside a <g>) with a plain #RRGGBB fill or stroke, and anything else fails loudly
instead of rasterizing something the master does not say. Antialiasing is supersampling. Every ICO entry is
decoded again after writing - PNG through zlib, BMP through its own header - and its border is checked to be
transparent, which is what keeps a 16 px tray icon off the glyphs beside it.

Colour is measured before anything is written. The tray gives the icon no theme input, so one drawing has to read on
the light taskbar and on the dark one: every colour a state paints clears the WCAG 3:1 non-text minimum on both, and
the states stay far enough apart in colour to be told apart. The ratios are printed per state and per size, so a
palette edit that costs legibility fails here instead of in the taskbar.

Entries up to 64 px are 32-bit BGRA bitmaps with their AND mask; 128 and 256 px are PNG-compressed entries,
which is what keeps the committed binaries small.
"""

from __future__ import annotations

import argparse
import math
import os
import struct
import zlib
import xml.etree.ElementTree as ET

# The master's coordinate grid. Every unit below is in this space and scales with the icon size.
GRID = 64.0
# The outermost 4 units stay empty on every side: at 16 px that is exactly the 1 px transparent margin.
MARGIN_UNITS = 4.0
# A stroke thinner than this is mush at 16 px, where 1 unit is a quarter pixel.
MIN_STROKE_UNITS = 6.0

# The tray gives the icon no theme input at runtime, so one drawing has to read on both taskbar surfaces Windows 11
# ships. Each is its name, the colour it is and its straight-alpha channels, in the order the reports print them.
TASKBARS = (
    ("light", "#F3F3F3", (0xF3 / 255.0, 0xF3 / 255.0, 0xF3 / 255.0)),
    ("dark", "#1F1F1F", (0x1F / 255.0, 0x1F / 255.0, 0x1F / 255.0)),
)
# WCAG's floor for a non-text graphic, and the CIE76 delta E under which two states' colours read as one.
MIN_CONTRAST = 3.0
MIN_STATE_DELTA = 20.0

ICON_SIZES = (16, 20, 24, 32, 48, 64, 128, 256)
# Samples per axis and pixel: the small sizes carry the icon's identity, so they get the finer grid.
SAMPLES = {16: 6, 20: 6, 24: 5, 32: 4, 48: 4, 64: 4, 128: 3, 256: 3}
PNG_MIN_SIZE = 128
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"

# One icon per runtime state: the file it is written to, and the master's indicators it adds to the base frame.
ICONS = (
    ("idle", "icon_idle.ico", ()),
    ("recording", "icon_recording.ico", ("recording",)),
    ("replay", "icon_replay.ico", ("replay",)),
    ("shutdown", "icon_shutdown.ico", ("shutdown",)),
)
INDICATORS = ("recording", "replay", "shutdown")

PRESENTATION = ("fill", "stroke", "stroke-width")
GEOMETRY_ATTRIBUTES = {"rect": ("x", "y", "width", "height", "rx", "ry"), "circle": ("cx", "cy", "r")}
IGNORED_ATTRIBUTES = ("id", "display", "data-state")


class Shape:
    """One primitive of the master: its geometry on the grid, the colour it paints and the state it belongs to."""

    __slots__ = ("kind", "center_x", "center_y", "half_x", "half_y", "radius", "stroke_width", "color", "state")

    def __init__(self, kind: str, center: tuple[float, float], half_extents: tuple[float, float], radius: float,
                 stroke_width: float, color: tuple[float, float, float], state: str) -> None:
        self.kind = kind
        self.center_x, self.center_y = center
        # The path's half extents, stroke not included. For a circle they are the radius.
        self.half_x, self.half_y = half_extents
        # The circle radius, or the corner radius of a rectangle.
        self.radius = radius
        self.stroke_width = stroke_width
        self.color = color
        self.state = state

    def covers(self, x: float, y: float) -> bool:
        """Whether a grid point is inside the painted area, the stroke band included."""
        if self.kind == "circle":
            distance = math.hypot(x - self.center_x, y - self.center_y) - self.radius
        else:
            # A rounded rectangle is a box once the corner radius is taken out of its half extents, so its
            # distance is that box's distance minus the radius.
            boxed_x = abs(x - self.center_x) - (self.half_x - self.radius)
            boxed_y = abs(y - self.center_y) - (self.half_y - self.radius)
            # Each axis is clamped on its own before the hypot: an unclamped negative component would inflate
            # the distance along a straight side by the corner offset and pull the sides out into petals.
            outside = math.hypot(max(boxed_x, 0.0), max(boxed_y, 0.0))
            distance = outside + min(max(boxed_x, boxed_y), 0.0) - self.radius
        if self.stroke_width <= 0.0:
            return distance <= 0.0
        return abs(distance) <= self.stroke_width * 0.5

    def bounds(self) -> tuple[float, float, float, float]:
        """The painted box as left, top, right, bottom, stroke included, so the rasterizer can skip empty pixels."""
        reach = self.stroke_width * 0.5
        return (self.center_x - self.half_x - reach, self.center_y - self.half_y - reach,
                self.center_x + self.half_x + reach, self.center_y + self.half_y + reach)


def project_root() -> str:
    return os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))


def parse_master(path: str) -> list[Shape]:
    """Read the master drawing: its base shapes and its per-state indicators, in document order."""
    try:
        root = ET.parse(path).getroot()
    except ET.ParseError as error:
        raise SystemExit(f"{path}: {error}") from error
    if _tag(root) != "svg":
        raise SystemExit(f"{path}: the root element is <{_tag(root)}>, not <svg>")
    expected_view_box = [0.0, 0.0, GRID, GRID]
    try:
        view_box = [float(part) for part in root.get("viewBox", "").split()]
    except ValueError:
        view_box = []
    if view_box != expected_view_box:
        raise SystemExit(f"{path}: the viewBox must be '0 0 {GRID:g} {GRID:g}', found '{root.get('viewBox')}'")
    shapes: list[Shape] = []
    _parse_children(path, root, {}, shapes)
    found = {shape.state for shape in shapes if shape.state}
    if found != set(INDICATORS):
        raise SystemExit(f"{path}: the indicators are {sorted(found)}, need exactly {sorted(INDICATORS)}")
    _check_master_geometry(path, shapes)
    return shapes


def _tag(element: ET.Element) -> str:
    return element.tag.rsplit("}", 1)[-1] if isinstance(element.tag, str) else ""


def _parse_children(path: str, element: ET.Element, inherited: dict[str, str], shapes: list[Shape]) -> None:
    for child in element:
        tag = _tag(child)
        if not tag:
            continue
        attributes = dict(inherited)
        for name in PRESENTATION:
            if name in child.attrib:
                attributes[name] = child.attrib[name]
        known = set(PRESENTATION) | set(IGNORED_ATTRIBUTES) | set(GEOMETRY_ATTRIBUTES.get(tag, ()))
        unknown = sorted(set(child.attrib) - known)
        if unknown:
            raise SystemExit(f"{path}: <{tag}> carries unsupported attribute(s) {unknown}")
        if tag == "g":
            _parse_children(path, child, attributes, shapes)
        elif tag in GEOMETRY_ATTRIBUTES:
            shapes.append(_shape_from(path, tag, child.attrib, attributes))
        else:
            raise SystemExit(f"{path}: <{tag}> is not rasterized; the master may use rect, circle and g only")


def _shape_from(path: str, tag: str, own: dict[str, str], inherited: dict[str, str]) -> Shape:
    state = own.get("data-state", "")
    if state and state not in INDICATORS:
        raise SystemExit(f"{path}: data-state '{state}' is not one of {list(INDICATORS)}")
    if "display" in own and not state:
        raise SystemExit(f"{path}: a hidden base shape would silently change every icon; drop the element instead")
    for name in GEOMETRY_ATTRIBUTES[tag]:
        if name not in ("rx", "ry") and name not in own:
            raise SystemExit(f"{path}: <{tag}> needs its '{name}' attribute")
    fill = _color(path, own.get("fill", inherited.get("fill", "none")))
    stroke = _color(path, own.get("stroke", inherited.get("stroke", "none")))
    if (fill is None) == (stroke is None):
        raise SystemExit(f"{path}: <{tag}> paints with a fill or with a stroke, exactly one of the two")
    stroke_width = _length(path, own.get("stroke-width", inherited.get("stroke-width", "0")))
    if stroke is not None and stroke_width < MIN_STROKE_UNITS:
        raise SystemExit(f"{path}: a {stroke_width:g}-unit stroke is below the {MIN_STROKE_UNITS:g}-unit floor")
    color = fill if fill is not None else stroke
    assert color is not None
    band = stroke_width if stroke is not None else 0.0
    if tag == "circle":
        radius = _length(path, own["r"])
        center = (_length(path, own["cx"]), _length(path, own["cy"]))
        return Shape("circle", center, (radius, radius), radius, band, color, state)
    width = _length(path, own["width"])
    height = _length(path, own["height"])
    corner = _length(path, own.get("rx", own.get("ry", "0")))
    if _length(path, own.get("ry", own.get("rx", "0"))) != corner:
        raise SystemExit(f"{path}: a rectangle carries one corner radius")
    center = (_length(path, own["x"]) + width * 0.5, _length(path, own["y"]) + height * 0.5)
    return Shape("rect", center, (width * 0.5, height * 0.5), min(corner, width * 0.5, height * 0.5), band, color,
                 state)


def _length(path: str, text: str) -> float:
    try:
        return float(text)
    except ValueError as error:
        raise SystemExit(f"{path}: '{text}' is not a plain number; units and calc() are not rasterized") from error


def _color(path: str, text: str) -> tuple[float, float, float] | None:
    if text == "none":
        return None
    if len(text) != 7 or text[0] != "#":
        raise SystemExit(f"{path}: colour '{text}' is not #RRGGBB; named colours and rgba() are not rasterized")
    try:
        return (int(text[1:3], 16) / 255.0, int(text[3:5], 16) / 255.0, int(text[5:7], 16) / 255.0)
    except ValueError as error:
        raise SystemExit(f"{path}: colour '{text}' is not #RRGGBB") from error


def _linear(channel: float) -> float:
    """One sRGB channel in linear light, the scale WCAG's luminance is defined on."""
    return channel / 12.92 if channel <= 0.03928 else ((channel + 0.055) / 1.055) ** 2.4


def relative_luminance(color: tuple[float, float, float]) -> float:
    """WCAG relative luminance of an sRGB colour, from its straight-alpha 0..1 channels."""
    red, green, blue = (_linear(channel) for channel in color)
    return 0.2126 * red + 0.7152 * green + 0.0722 * blue


def contrast_ratio(color: tuple[float, float, float], background: tuple[float, float, float]) -> float:
    """WCAG contrast of `color` drawn on `background`: 1:1 for the same colour, 21:1 for black on white."""
    first, second = relative_luminance(color), relative_luminance(background)
    return (max(first, second) + 0.05) / (min(first, second) + 0.05)


def _lab(color: tuple[float, float, float]) -> tuple[float, float, float]:
    """CIE L*a*b* of an sRGB colour, the space the state-to-state distance below is measured in."""
    red, green, blue = (_linear(channel) for channel in color)
    fx, fy, fz = (value ** (1.0 / 3.0) if value > 0.008856 else 7.787 * value + 16.0 / 116.0 for value in (
        (0.4124 * red + 0.3576 * green + 0.1805 * blue) / 0.95047,
        0.2126 * red + 0.7152 * green + 0.0722 * blue,
        (0.0193 * red + 0.1192 * green + 0.9505 * blue) / 1.08883))
    return 116.0 * fy - 16.0, 500.0 * (fx - fy), 200.0 * (fy - fz)


def color_distance(first: tuple[float, float, float], second: tuple[float, float, float]) -> float:
    """CIE76 delta E, roughly how far apart two colours look to the eye."""
    return math.dist(_lab(first), _lab(second))


def _hex(color: tuple[float, float, float]) -> str:
    """The #RRGGBB the master carries, so a failure names the value to edit rather than three floats."""
    return "#" + "".join(f"{_byte(channel):02X}" for channel in color)


def _check_master_geometry(path: str, shapes: list[Shape]) -> None:
    """The design rules the icons depend on: nothing bleeds into the margin, nothing is too thin to read."""
    for shape in shapes:
        left, top, right, bottom = shape.bounds()
        if min(left, top) < MARGIN_UNITS or max(right, bottom) > GRID - MARGIN_UNITS:
            raise SystemExit(f"{path}: a {shape.state or 'base'} shape reaches into the {MARGIN_UNITS:g}-unit margin")


def check_palette(path: str, shapes: list[Shape]) -> None:
    """Refuse a master whose states cannot be read on a taskbar, or whose states stopped looking different.

    The tray gives the icon no theme input at runtime, so this one drawing carries every state onto both surfaces
    the shell paints it on: each colour a state paints has to clear the non-text contrast minimum on the light and
    on the dark taskbar, and each indicator has to stay far enough from the base frame and from the other
    indicators that the states are still told apart at 16 px. The ratios are printed, so a palette edit shows what
    it measured instead of only failing.
    """
    base = [shape.color for shape in shapes if not shape.state]
    indicators = [(state, shape.color) for state in INDICATORS for shape in shapes if shape.state == state]
    print(f"contrast: floor {MIN_CONTRAST:g}:1 on both taskbars, {MIN_STATE_DELTA:g} delta E between states")
    for label, color in [("base frame (every state)", color) for color in base] + indicators:
        measured = [(name, text, contrast_ratio(color, background)) for name, text, background in TASKBARS]
        ratios = "  ".join(f"{name} {ratio:.2f}:1" for name, _, ratio in measured)
        print(f"  {label:24s} {_hex(color)}  {ratios}")
        for name, text, ratio in measured:
            if ratio < MIN_CONTRAST:
                raise SystemExit(f"{path}: the {label} {_hex(color)} measures {ratio:.2f}:1 on the {name} taskbar "
                                 f"{text}, under the {MIN_CONTRAST:g}:1 floor")
    for index, (label, color) in enumerate(indicators):
        neighbours = [("base frame", color) for color in base] + indicators[index + 1:]
        for other_label, other_color in neighbours:
            distance = color_distance(color, other_color)
            if distance < MIN_STATE_DELTA:
                raise SystemExit(f"{path}: the {label} indicator {_hex(color)} is {distance:.0f} delta E from the "
                                 f"{other_label} {_hex(other_color)}, so the two states would read alike; the floor "
                                 f"is {MIN_STATE_DELTA:g}")


def render(shapes: list[Shape], size: int) -> list[tuple[int, int, int, int]]:
    """Straight-alpha RGBA pixels of `shapes` at `size` px, composited in document order over transparency."""
    samples = SAMPLES[size]
    scale = size / GRID
    # Sample positions inside one pixel, in grid units.
    offsets = [(index + 0.5) / samples / scale for index in range(samples)]
    total = samples * samples
    premultiplied = [[0.0] * (size * size) for _ in range(4)]
    for shape in shapes:
        left, top, right, bottom = shape.bounds()
        first_x = max(0, int(math.floor(left * scale)))
        last_x = min(size, int(math.ceil(right * scale)))
        first_y = max(0, int(math.floor(top * scale)))
        last_y = min(size, int(math.ceil(bottom * scale)))
        red, green, blue = shape.color
        covers = shape.covers
        for pixel_y in range(first_y, last_y):
            row = pixel_y * size
            start_y = pixel_y / scale
            for pixel_x in range(first_x, last_x):
                start_x = pixel_x / scale
                covered = 0
                for offset_y in offsets:
                    y = start_y + offset_y
                    for offset_x in offsets:
                        if covers(start_x + offset_x, y):
                            covered += 1
                if not covered:
                    continue
                alpha = covered / total
                remaining = 1.0 - alpha
                index = row + pixel_x
                premultiplied[0][index] = red * alpha + premultiplied[0][index] * remaining
                premultiplied[1][index] = green * alpha + premultiplied[1][index] * remaining
                premultiplied[2][index] = blue * alpha + premultiplied[2][index] * remaining
                premultiplied[3][index] = alpha + premultiplied[3][index] * remaining
    pixels = []
    for index in range(size * size):
        alpha = premultiplied[3][index]
        if alpha <= 0.0:
            pixels.append((0, 0, 0, 0))
            continue
        pixels.append((_byte(premultiplied[0][index] / alpha), _byte(premultiplied[1][index] / alpha),
                       _byte(premultiplied[2][index] / alpha), _byte(alpha)))
    return pixels


def _byte(value: float) -> int:
    return max(0, min(255, int(round(value * 255.0))))


def png_entry(size: int, pixels: list[tuple[int, int, int, int]]) -> bytes:
    """An 8-bit RGBA PNG of `size` x `size`, byte for byte what an ICO PNG entry carries."""
    return png_file(size, size, pixels)


def png_file(width: int, height: int, pixels: list[tuple[int, int, int, int]]) -> bytes:
    raw = bytearray()
    for row in range(height):
        raw.append(0)  # filter type 0: rows are stored as they are, which the verification reads back
        for column in range(width):
            raw.extend(pixels[row * width + column])
    header = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return PNG_SIGNATURE + _png_chunk(b"IHDR", header) + _png_chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + \
        _png_chunk(b"IEND", b"")


def _png_chunk(tag: bytes, body: bytes) -> bytes:
    return struct.pack(">I", len(body)) + tag + body + struct.pack(">I", zlib.crc32(tag + body) & 0xFFFFFFFF)


def bmp_entry(size: int, pixels: list[tuple[int, int, int, int]]) -> bytes:
    """A 32-bit bottom-up icon bitmap plus its 1-bpp AND mask, which the shell still consults for old paths."""
    xor = bytearray()
    for row in range(size - 1, -1, -1):
        for column in range(size):
            red, green, blue, alpha = pixels[row * size + column]
            xor.extend((blue, green, red, alpha))
    mask_row_bytes = ((size + 31) // 32) * 4
    mask = bytearray()
    for row in range(size - 1, -1, -1):
        line = bytearray(mask_row_bytes)
        for column in range(size):
            if pixels[row * size + column][3] == 0:
                line[column >> 3] |= 0x80 >> (column & 7)
        mask.extend(line)
    header = struct.pack("<IiiHHIIiiII", 40, size, size * 2, 1, 32, 0, len(xor) + len(mask), 0, 0, 0, 0)
    return header + bytes(xor) + bytes(mask)


def write_icon(path: str, entries: list[tuple[int, bytes]]) -> None:
    """Write one multi-size ICO; the directory lists every size, so the shell picks the one it needs."""
    header = struct.pack("<HHH", 0, 1, len(entries))
    offset = 6 + 16 * len(entries)
    directory = b""
    for size, blob in entries:
        stored = 0 if size == 256 else size  # 0 spells 256 in an ICONDIRENTRY
        directory += struct.pack("<BBBBHHII", stored, stored, 0, 0, 1, 32, len(blob), offset)
        offset += len(blob)
    with open(path, "wb") as handle:
        handle.write(header + directory + b"".join(blob for _, blob in entries))


def verify_icon(path: str) -> list[tuple[int, str, int, int, list[tuple[int, int, int, int]]]]:
    """Decode what was written: (size, format, bytes, ink percent, pixels), with the borders checked."""
    with open(path, "rb") as handle:
        data = handle.read()
    reserved, kind, count = struct.unpack_from("<HHH", data, 0)
    if (reserved, kind) != (0, 1):
        raise SystemExit(f"{path}: not an ICO, reserved={reserved} type={kind}")
    if count != len(ICON_SIZES):
        raise SystemExit(f"{path}: {count} entries, expected {len(ICON_SIZES)}")
    verified = []
    for index in range(count):
        width, height, colours, unused, planes, bits, length, offset = struct.unpack_from("<BBBBHHII", data,
                                                                                          6 + 16 * index)
        size = 256 if width == 0 else width
        if (height, colours, unused, planes, bits) != (width, 0, 0, 1, 32):
            raise SystemExit(f"{path}: entry {index} is not a 32-bit square icon")
        blob = data[offset:offset + length]
        if len(blob) != length:
            raise SystemExit(f"{path}: entry {index} runs past the end of the file")
        if size not in ICON_SIZES:
            raise SystemExit(f"{path}: entry {index} is {size} px, which is not a size the icons carry")
        if blob.startswith(PNG_SIGNATURE):
            pixels, form = decode_png(blob), "png"
        else:
            pixels, form = decode_bmp(blob), "bmp"
        verified.append((size, form, length, _check_entry(path, size, pixels), pixels))
    return verified


def decode_png(blob: bytes) -> list[tuple[int, int, int, int]]:
    offset = len(PNG_SIGNATURE)
    width = height = 0
    compressed = b""
    while offset < len(blob):
        length = struct.unpack_from(">I", blob, offset)[0]
        tag = blob[offset + 4:offset + 8]
        body = blob[offset + 8:offset + 8 + length]
        if struct.unpack_from(">I", blob, offset + 8 + length)[0] != zlib.crc32(tag + body) & 0xFFFFFFFF:
            raise SystemExit(f"PNG chunk {tag!r} fails its CRC")
        if tag == b"IHDR":
            width, height, depth, colour, compression, filtering, interlace = struct.unpack_from(">IIBBBBB", body, 0)
            if (depth, colour, compression, filtering, interlace) != (8, 6, 0, 0, 0):
                raise SystemExit("a PNG entry is not 8-bit RGBA, unfiltered and non-interlaced")
        elif tag == b"IDAT":
            compressed += body
        offset += 12 + length
    if not width:
        raise SystemExit("a PNG entry has no IHDR")
    raw = zlib.decompress(compressed)
    stride = width * 4 + 1
    if len(raw) != stride * height:
        raise SystemExit("a PNG entry does not decompress to its declared extent")
    pixels = []
    for row in range(height):
        line = raw[row * stride:(row + 1) * stride]
        if line[0] != 0:
            raise SystemExit("a PNG entry uses a row filter the writer never emits")
        for column in range(width):
            start = 1 + column * 4
            red, green, blue, alpha = line[start:start + 4]
            pixels.append((red, green, blue, alpha))
    return pixels


def decode_bmp(blob: bytes) -> list[tuple[int, int, int, int]]:
    header_size, width, height, planes, bits, compression, image_size = struct.unpack_from("<IiiHHII", blob, 0)
    if (header_size, planes, bits, compression) != (40, 1, 32, 0) or height != width * 2:
        raise SystemExit("a BMP entry is not a 32-bit icon bitmap with the doubled height")
    stride = width * 4
    if header_size + image_size > len(blob):
        raise SystemExit("a BMP entry is shorter than its own header says")
    pixels: list[tuple[int, int, int, int]] = [(0, 0, 0, 0)] * (width * width)
    for row in range(width):
        line = blob[header_size + row * stride:header_size + (row + 1) * stride]
        target = (width - 1 - row) * width
        for column in range(width):
            blue, green, red, alpha = line[column * 4:column * 4 + 4]
            pixels[target + column] = (red, green, blue, alpha)
    # The AND mask is what a path ignoring the alpha channel reads, so it has to agree with it exactly.
    mask_row_bytes = ((width + 31) // 32) * 4
    mask_start = header_size + width * stride
    for row in range(width):
        line = blob[mask_start + row * mask_row_bytes:mask_start + (row + 1) * mask_row_bytes]
        target = (width - 1 - row) * width
        for column in range(width):
            marked = line[column >> 3] >> (7 - (column & 7)) & 1
            if bool(marked) != (pixels[target + column][3] == 0):
                raise SystemExit("a BMP entry's AND mask disagrees with its alpha channel")
    return pixels


def _check_entry(path: str, size: int, pixels: list[tuple[int, int, int, int]]) -> int:
    """Refuse ink on the border, and report how much of the tile the icon covers."""
    for index in range(size):
        for row, column in ((0, index), (size - 1, index), (index, 0), (index, size - 1)):
            if pixels[row * size + column][3]:
                raise SystemExit(f"{path}: the {size} px entry has ink on its border and would bleed into the taskbar")
    return 100 * sum(1 for pixel in pixels if pixel[3]) // (size * size)


def measured_contrast(pixels: list[tuple[int, int, int, int]],
                      background: tuple[float, float, float]) -> float:
    """The strongest contrast the written pixels still reach on `background`.

    The shell alpha-blends the icon onto the taskbar, so a partly covered edge pixel sits part of the way back
    towards the background and gives up that share of its contrast. This reports the pixel the eye locks onto; a
    size where even that one drops under the floor is a size where the state is a smudge.
    """
    best = 1.0
    for red, green, blue, alpha in pixels:
        if not alpha:
            continue
        share = alpha / 255.0
        drawn = (red / 255.0 * share + background[0] * (1.0 - share),
                 green / 255.0 * share + background[1] * (1.0 - share),
                 blue / 255.0 * share + background[2] * (1.0 - share))
        best = max(best, contrast_ratio(drawn, background))
    return best


def write_preview(directory: str, rendered: dict[str, dict[int, list[tuple[int, int, int, int]]]]) -> str:
    """A contact sheet of every state at 1:1 and 4x on a light and a dark band, for the eye rather than a test."""
    columns = (16, 20, 24, 32)
    zoom = 4
    margin, gap = 16, 10
    bands = (((243, 243, 243), 1), ((31, 31, 31), 1), ((243, 243, 243), zoom), ((31, 31, 31), zoom))
    widths = [sum(size * scale for size in columns) + gap * (len(columns) - 1) for _, scale in bands]
    block_height = max(columns) * zoom
    width = margin * (len(bands) + 1) + sum(widths)
    height = margin * (len(ICONS) + 1) + block_height * len(ICONS)
    canvas = [(48, 48, 48, 255)] * (width * height)
    for row, (state, _, _) in enumerate(ICONS):
        top = margin + row * (block_height + margin)
        left = margin
        for (color, scale), block_width in zip(bands, widths):
            _fill(canvas, width, (left, top, left + block_width, top + block_height), color)
            cursor = left
            for size in columns:
                # Tiles sit on the band's floor so the sizes line up like a taskbar row.
                _blit(canvas, width, rendered[state][size], size, cursor, top + block_height - size * scale, scale)
                cursor += size * scale + gap
            left += block_width + margin
    path = os.path.join(directory, "icon_sheet.png")
    with open(path, "wb") as handle:
        handle.write(png_file(width, height, canvas))
    return path


def _fill(canvas: list[tuple[int, int, int, int]], width: int, box: tuple[int, int, int, int],
          color: tuple[int, int, int]) -> None:
    left, top, right, bottom = box
    for row in range(top, bottom):
        for column in range(left, right):
            canvas[row * width + column] = (color[0], color[1], color[2], 255)


def _blit(canvas: list[tuple[int, int, int, int]], width: int, pixels: list[tuple[int, int, int, int]], size: int,
          left: int, top: int, scale: int) -> None:
    """Draw one icon over the canvas, alpha-blended the way the shell draws it over the taskbar."""
    for row in range(size * scale):
        line = top + row
        for column in range(size * scale):
            red, green, blue, alpha = pixels[(row // scale) * size + column // scale]
            if not alpha:
                continue
            index = line * width + left + column
            under = canvas[index]
            share = alpha / 255.0
            canvas[index] = (_byte(red / 255.0 * share + under[0] / 255.0 * (1.0 - share)),
                             _byte(green / 255.0 * share + under[1] / 255.0 * (1.0 - share)),
                             _byte(blue / 255.0 * share + under[2] / 255.0 * (1.0 - share)), 255)


def main() -> int:
    parser = argparse.ArgumentParser(description="Write the tray icon ICO files from the master drawing.")
    parser.add_argument("--preview", action="store_true", help="also write a contact sheet to build/icon_preview")
    arguments = parser.parse_args()

    root = project_root()
    master = os.path.join(root, "assets", "icon", "captureengine_icon.svg")
    shapes = parse_master(master)
    check_palette(master, shapes)
    rendered: dict[str, dict[int, list[tuple[int, int, int, int]]]] = {}
    for state, name, indicators in ICONS:
        picked = [shape for shape in shapes if not shape.state or shape.state in indicators]
        rendered[state] = {size: render(picked, size) for size in ICON_SIZES}
        entries = []
        for size in ICON_SIZES:
            pixels = rendered[state][size]
            entries.append((size, png_entry(size, pixels) if size >= PNG_MIN_SIZE else bmp_entry(size, pixels)))
        path = os.path.join(root, "captureengine", name)
        write_icon(path, entries)
        print(f"captureengine/{name}")
        for size, form, length, ink, pixels in verify_icon(path):
            ratios = [(label, measured_contrast(pixels, background)) for label, _, background in TASKBARS]
            measured = "  ".join(f"{label} {ratio:.2f}:1" for label, ratio in ratios)
            print(f"  {size:3d} px  {form}  {length:6d} bytes  ink {ink:2d}%  border clear  solid ink: {measured}")
            for label, ratio in ratios:
                if ratio < MIN_CONTRAST:
                    raise SystemExit(f"captureengine/{name}: the {size} px entry reaches only {ratio:.2f}:1 on the "
                                     f"{label} taskbar, under the {MIN_CONTRAST:g}:1 floor")

    if arguments.preview:
        directory = os.path.join(root, "build", "icon_preview")
        os.makedirs(directory, exist_ok=True)
        print(f"preview: {write_preview(directory, rendered)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
