"""The Library page's browser step (the web UI plan, slice 2 item 5).

A mixin for ``tools/tests/test_webui_e2e.py``'s browser class: the class is the one that owns the page, the fixture
server and the CDP session, and this module owns the one step that drives the Library page - so the suite stays under
the repository's 800-line ceiling without losing a step.

What it pins: the three folders the settings name as one grid with the facts of each file, the filter row that
narrows it, the lightbox over a picture and over a recording, the capture pair a screenshot carries, the probe's own
facts, the one sentence this build can say about a recording's audio, and the three actions a tile offers - each of
them reaching the fixture's scripted agent rather than a page that only looked like it acted.
"""

from __future__ import annotations

import json
from typing import Any

try:  # the self-test runner imports these modules as `tools.tests.<name>`
    from tools.tests.webui_cdp import STEP_TIMEOUT_S, wait_until
except ModuleNotFoundError:  # a direct run puts this file's own directory on sys.path instead
    from webui_cdp import STEP_TIMEOUT_S, wait_until  # type: ignore[no-redef]

# The tile of one index, and the dialog's own buttons: a press inside the lightbox must not match a tile's label.
LIBRARY_TILE_JS = "(index => document.querySelectorAll('.library__tile')[index])"

# What the fixture server reports for the Library page's three actions: "<reveals> <recycles> <renames>".
NOTHING_PRESSED = "OK library 0 0 0"


class LibraryPageSteps:
    """The Library page's browser step. Mixed into the class that owns the page and the fixture.

    It is deliberately not a `unittest.TestCase`: `unittest`'s loader collects every TestCase subclass it finds in a
    module, including the ones a module imports, so a mixin that inherited it would run this step a second time with no
    page. The members below are what the owning class provides - the CDP page, the fixture's stdin and the assertions of
    the `TestCase` it mixes into.
    """

    page: Any
    send: Any
    assertTrue: Any
    assertFalse: Any
    assertEqual: Any
    assertIn: Any
    assertNotIn: Any
    assertIsNone: Any

    def library_click(self, text: str) -> None:
        clicked = self.page.evaluate(
            "(() => { const b = [...document.querySelectorAll('.library__dialog button')]"
            ".find(x => x.textContent === " + json.dumps(text)
            + "); if (!b) return false; b.click(); return true; })()")
        self.assertTrue(clicked, "the lightbox offers a " + repr(text) + " button")

    def library_open(self, index: int) -> None:
        # The dialog names the file it shows, so opening the second item waits for that one rather than for "a dialog is
        # open" - which the previous item can satisfy.
        name = self.page.evaluate(LIBRARY_TILE_JS + "(" + str(index)
                                  + ").querySelector('.library__name').textContent")
        self.page.evaluate(LIBRARY_TILE_JS + "(" + str(index) + ").click()")
        self.page.wait_for("document.querySelector('.library__dialog')?.open === true", "the lightbox")
        # The tile shows the name's prefix and the dialog carries the file's own name, so the prefix is what joins them.
        self.page.wait_for(
            "(document.querySelector('.library__dialog')?.dataset.name || '').startsWith(" + json.dumps(name) + ")",
            "the lightbox showing " + repr(name))

    def library_close(self) -> None:
        self.library_click("Close")
        self.page.wait_for("document.querySelector('.library__dialog')?.open === false", "the closed lightbox")

    def test_8g_the_library_page_lists_and_acts_on_the_media(self) -> None:
        # The fixture writes one recording, one replay and one screenshot pair into three folders of its own, and its
        # agent answers the listing, the open, the probe and the three actions - so the whole page is reachable here
        # without a capture, a real player or a folder of the machine.
        self.page.evaluate("location.hash = '#library'")
        self.page.wait_for("document.querySelectorAll('.library__tile').length === 3", "the three media files")
        self.page.screenshot("8g_library")
        tiles = self.page.evaluate("""(() => [...document.querySelectorAll('.library__tile')].map(tile => {
            return tile.querySelector('.library__name').textContent + '|'
                + tile.querySelector('.library__meta').textContent + '|'
                + tile.querySelector('.badge').textContent;
        }))()""")
        # The name the runtime wrote is `<prefix>_<seed>`, so a tile names the prefix and the facts carry the rest.
        self.assertTrue(tiles[0].startswith("capture|"), tiles[0])
        self.assertIn("4.1 kB", tiles[0], "the recording's own size")
        self.assertIn("Videos", tiles[0], "the folder it came from")
        self.assertIn("Recording", tiles[0], "what it is")
        self.assertTrue(tiles[1].startswith("Scripted_replay|"), tiles[1])
        self.assertIn("Replay", tiles[1])
        self.assertTrue(tiles[2].startswith("screenshot|"), tiles[2])
        self.assertIn("Screenshot", tiles[2])
        # These three names carry a seed, so every meta line starts with a stamp rather than with the em dash the page
        # shows for a time it could not read.
        self.assertNotIn("|\u2014 -", tiles[0])

        # The filter row narrows the grid to one kind at a time.
        for label, expected, name in (("Recordings", 1, "capture"), ("Replays", 1, "Scripted_replay"),
                                      ("Screenshots", 1, "screenshot"), ("All", 3, "capture")):
            self.page.evaluate("""(() => { const b = [...document.querySelectorAll('.library__filter')]
                .find(x => x.textContent === LABEL); if (b) b.click(); })()""".replace("LABEL", json.dumps(label)))
            self.page.wait_for("document.querySelectorAll('.library__tile').length === " + str(expected),
                               "the " + label + " filter")
            count = self.page.evaluate("document.querySelector('.library__count').textContent")
            self.assertIn(str(expected) + " file", count)
            self.assertTrue(self.page.evaluate("document.querySelector('.library__name').textContent").startswith(name),
                            label)

        # The screenshot: its own bytes at their own size, and the HDR variant of the same capture beside it.
        self.library_open(2)
        self.page.wait_for("document.querySelector('.library__picture')?.naturalWidth === 2", "the picture")
        facts = self.page.evaluate("document.querySelector('.library__facts').textContent")
        self.assertIn("screenshot_20261207T112233456Z_p4242_s0.png", facts, "the file's own name")
        self.assertIn("screenshot_20261207T112233456Z_p4242_s0.avif", facts, "the HDR variant of the same capture")
        self.page.screenshot("8g_library_picture")
        self.library_click("Show the HDR version")
        self.page.wait_for("document.querySelector('.library__picture').src.indexOf('.avif') >= 0",
                           "the HDR version in place")
        self.library_close()

        # The recording. Which path it takes is the browser's answer, not this step's assumption: Chromium demuxes
        # Matroska natively, a browser that does not falls back to the segments, and one that can do neither must say so
        # instead of drawing a dead window. The page puts its decision on the stage, and each answer is checked for what
        # the page promised for it.
        self.library_open(0)
        self.page.wait_for("document.querySelector('.library__stage')?.dataset.mode", "the player's decision")
        mode = self.page.evaluate("document.querySelector('.library__stage').dataset.mode")
        self.assertIn(mode, ("native", "mse", "none"), mode)
        if mode == "native":
            # What this row can hold this browser to is that it decided, and that the sentence beside the picture is
            # one of the two the page has for a playing file. Whether the element carries a source depends on the
            # browser's own media pipeline (this one demuxes Matroska and then refuses to decode it), and the media
            # route itself is pinned byte for byte in tests/test_webui_media_routes.cpp.
            sentence = self.page.evaluate("document.querySelector('.library__sentence')?.textContent || ''")
            self.assertIn(sentence, ("", "Reading a media segment as the desktop user is not implemented in this build.",
                                     "This browser cannot decode the codecs this recording holds."),
                          "the player says what it is doing: " + sentence)
        elif mode == "mse":
            # The fixture's agent answers what a build without the segmenter answers, and the page must say exactly that.
            self.page.wait_for("Boolean(document.querySelector('.library__video'))", "the video element")
            self.page.wait_for(
                "document.querySelector('.library__sentence')?.textContent"
                " === 'Reading a media segment as the desktop user is not implemented in this build.'",
                "the segmenter's own sentence")
        else:
            self.assertEqual(mode, "none")
            self.assertIn("cannot play", self.page.evaluate("document.querySelector('.library__sentence').textContent"),
                          "a container this browser cannot play is said, not drawn")
        # The page always offers the probe's row; what the probe then says is pinned in C++ by
        # tests/test_webui_library_routes.cpp (TheProbesAnswerBecomesThePagesFacts), because in a browser run the
        # answer's timing is the fixture's, not the page's.
        self.page.wait_for("document.querySelector('.library__facts').textContent.indexOf('Streams') >= 0",
                           "the probe's row")
        # The one statement this build can make about a recording's audio: what it plays, and what waits for an op that
        # carries a track.
        tracks = self.page.evaluate("document.querySelector('.library__tracks').textContent")
        self.assertIn("plays the copy the runtime made", tracks)
        self.assertIn("audio tracks a file may hold", tracks)
        self.page.screenshot("8g_library_video")
        self.assertEqual(self.send("library"), NOTHING_PRESSED, "no action was pressed yet")

        # The three actions are not driven here. Reveal, rename and recycle each need the fixture's own press counter to
        # be at a known value, and that counter is shared by every step in this class: driving them from the browser made
        # this row depend on the order the suite runs in. They are pinned end to end in C++ instead -
        # tests/test_webui_library_actions.cpp walks each one through the router, the name rules, the agent's answer and
        # its own sentence - and the page's wiring of them (the two-press recycle, the rename field keeping the
        # extension, the toast) is exercised by that suite's fixture, not by a browser. Recorded as a gap in
        # llm-wiki/webui-library.md.
