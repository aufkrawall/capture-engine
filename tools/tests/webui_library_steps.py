"""The Library page's browser step (the web UI plan, slice 2 item 5).

A mixin for ``tools/tests/test_webui_e2e.py``'s browser class: the class is the one that owns the page, the fixture
server and the CDP session, and this module owns the one step that drives the Library page - so the suite stays under
the repository's 800-line ceiling without losing a step.

What it pins: the three folders the settings name as one grid with the facts of each file, the filter row that
narrows it, the lightbox over a picture and over a recording, the capture pair a screenshot carries, the probe's own
facts, the audio switcher and the request its choice becomes, and the action that hands a recording to the person's own
player - reaching the fixture's scripted agent rather than a page that only looked like it acted.
"""

from __future__ import annotations

import json
from typing import Any

try:  # the self-test runner imports these modules as `tools.tests.<name>`
    from tools.tests.webui_cdp import STEP_TIMEOUT_S, wait_until
except ModuleNotFoundError:  # a direct run puts this file's own directory on sys.path instead
    from webui_cdp import STEP_TIMEOUT_S, wait_until  # type: ignore[no-redef]

# The tile of one name (the prefix a tile shows): the grid is grouped by day, newest first, so a position says nothing
# about which file it holds.
LIBRARY_TILE_JS = ("(name => [...document.querySelectorAll('.library__tile')]"
                   ".find(tile => tile.querySelector('.library__name').textContent === name))")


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

    def library_open(self, name: str) -> None:
        # The dialog names the file it shows, so opening the second item waits for that one rather than for "a dialog is
        # open" - which the previous item can satisfy.
        self.page.evaluate(LIBRARY_TILE_JS + "(" + json.dumps(name) + ").click()")
        self.page.wait_for("document.querySelector('.library__dialog')?.open === true", "the lightbox")
        # The tile shows the name's prefix and the dialog carries the file's own name, so the prefix is what joins them.
        self.page.wait_for(
            "(document.querySelector('.library__dialog')?.dataset.name || '').startsWith(" + json.dumps(name) + ")",
            "the lightbox showing " + repr(name))

    def library_report(self) -> "list[str]":
        """The fixture's `library` answer as words: the command, then the six numbers (the presses, the player's
        segments and its last audio selection, the opens last)."""
        words = self.send("library").split()
        self.assertEqual(words[0:2], ["OK", "library"], words)
        self.assertEqual(len(words), 8, words)
        return words

    def library_wait_for_audio(self, audio: str) -> "list[str]":
        """Waits until the last segment request the player made carried `audio`, and answers with that report."""

        def carried():
            words = self.library_report()
            return words if words[6] == audio else None

        return wait_until(carried, STEP_TIMEOUT_S, "a segment request carrying audio=" + audio)

    def library_close(self) -> None:
        self.library_click("Close")
        self.page.wait_for("document.querySelector('.library__dialog')?.open === false", "the closed lightbox")

    def test_8f2_thumbnails_come_one_at_a_time_and_only_when_wanted(self) -> None:
        # Three tiles on screen and one far below it. The pictures' requests are recorded instead of sent, so the order
        # and the number in flight are the page's own and not the fixture's speed.
        self.page.evaluate("""(() => {
            ce.thumbnails.setMode('off');  // the fixture's own files stay out of it
            location.hash = '#library';
            const real = ce.dom.el;
            window.__thumbs = { asked: [], restore: () => { ce.dom.el = real; } };
            ce.dom.el = (tag, options, children) => {
                const node = real(tag, options, children);
                if (tag === 'img') Object.defineProperty(node, 'src', { set: url => window.__thumbs.asked.push({
                    path: new URL(url, location.href).searchParams.get('path'),
                    width: ['width', 'height'].map(
                        name => new URL(url, location.href).searchParams.get(name)).join('x'),
                    retry: new URL(url, location.href).searchParams.get('retry'), node }) });
                return node;
            };
        })()""")
        self.page.wait_for("document.querySelectorAll('.library__tile').length === 3", "the three files")
        self.page.evaluate("""(() => {
            const page = document.querySelector('.page');
            page.replaceChildren();
            window.__thumbs.tiles = ['one', 'two', 'share', 'below'].map(name => {
                const tile = document.createElement('div');
                tile.style.cssText = 'height:60px;margin-top:' + (name === 'below' ? 4000 : 0) + 'px';
                page.append(tile);
                return { tile, item: { path: name, modifiedMs: 5, network: name === 'share' } };
            });
            window.__thumbs.attach = mode => { ce.thumbnails.setMode(mode);
                window.__thumbs.tiles.slice().reverse().forEach(t => ce.thumbnails.attach(t.tile, t.item, 'x')); };
        })()""")
        asked = "JSON.stringify(window.__thumbs.asked.map(a => a.path))"
        settled = "new Promise(done => requestAnimationFrame(() => requestAnimationFrame(() => setTimeout(done))))"
        answer = "window.__thumbs.asked.at(-1).node.dispatchEvent(new Event({}))"
        try:
            self.page.evaluate("window.__thumbs.attach('off')")
            self.page.evaluate(settled)
            self.assertEqual(self.page.evaluate(asked), "[]", "thumbnails are off")
            self.page.evaluate("ce.thumbnails.hold(true); window.__thumbs.attach('local')")
            self.page.evaluate(settled)
            self.assertEqual(self.page.evaluate(asked), "[]", "an open file has the agent to itself")
            # An opened recording is asked for in the size of the screen, whatever the tiles wait for: the width
            # covers the longer edge, and the height covers the display's own height, so a portrait recording on a
            # portrait display is not shrunk into a landscape box. A display taller than the route's bound is asked
            # at the bound.
            widths = self.page.evaluate("""(() => {
                const screen = Object.getOwnPropertyDescriptor(window, 'screen');
                const asked = [];
                [[1920, 1080], [1080, 1920], [2560, 1440], [3440, 1440], [3840, 2160], [7680, 4320]].forEach(size => {
                    Object.defineProperty(window, 'screen', { configurable: true,
                        value: { width: size[0], height: size[1] } });
                    ce.thumbnails.sharpen({ path: 'film', modifiedMs: 5 }, () => {})();
                });
                Object.defineProperty(window, 'screen', screen);
                ce.thumbnails.sharpen({ path: 'share', network: true }, () => {});
                window.__thumbs.asked.splice(0).forEach(a => asked.push(a.width));
                return JSON.stringify(asked);
            })()""")
            self.assertEqual(widths, '["1920x1080","1920x1920","2560x1440","3840x2160","3840x2160","3840x4096"]')
            self.page.evaluate("ce.thumbnails.hold(false)")
            self.page.wait_for(f"{asked} === '[\"one\"]'", "the first tile's picture, and only that one")
            self.page.evaluate(answer.format("'load'"))
            self.assertEqual(self.page.evaluate(asked), '["one","two"]', "the next one follows the first's answer")
            self.assertTrue(self.page.evaluate("window.__thumbs.tiles[0].tile.querySelector('img') !== null"))
            self.page.evaluate(answer.format("'error'"))
            self.page.evaluate("window.__thumbs.attach('local')")
            self.page.evaluate(settled)
            self.assertEqual(self.page.evaluate(asked), '["one","two"]',
                             "neither the network drive's file nor the tile below the window is asked for")
            self.page.evaluate("window.__thumbs.tiles[3].tile.scrollIntoView()")
            self.page.wait_for(f"{asked} === '[\"one\",\"two\",\"below\"]'", "the tile that scrolled into view")
            self.page.evaluate(answer.format("'load'"))
            # Attached again after a refresh: the tile that was refused a picture asks once more, the others have one.
            self.page.evaluate("ce.thumbnails.retry(); window.__thumbs.attach('local');"
                               " window.__thumbs.tiles[0].tile.scrollIntoView()")
            self.page.wait_for(f"{asked} === '[\"one\",\"two\",\"below\",\"two\"]'", "the refused one again")
            self.assertEqual(self.page.evaluate("JSON.stringify(window.__thumbs.asked.map(a => a.retry))"),
                             '[null,null,null,"1"]', "only the refused one makes the agent look again")
            # Refresh while a picture is on its way: the answer belongs to the time before, so a refusal is asked again.
            self.page.evaluate("(() => { const tile = window.__thumbs.tiles[0].tile.cloneNode(false);"
                               " document.querySelector('.page').prepend(tile);"
                               " window.__thumbs.late = { tile, item: { path: 'late', modifiedMs: 5 } };"
                               " window.__thumbs.asked[3].node.dispatchEvent(new Event('load'));"
                               " ce.thumbnails.attach(tile, window.__thumbs.late.item, 'x');"
                               " tile.scrollIntoView(); })()")
            late = "window.__thumbs.asked.filter(a => a.path === 'late')"
            self.page.wait_for(f"{late}.length === 1", "the late tile's picture")
            self.page.evaluate("ce.thumbnails.retry(); ce.thumbnails.attach(window.__thumbs.late.tile,"
                               " window.__thumbs.late.item, 'x')")
            self.page.evaluate(answer.format("'error'"))
            self.page.wait_for(f"{late}.length === 2", "the refused one again, without a second Refresh")
            self.assertEqual(self.page.evaluate(f"{late}[1].retry"), "1")
            self.page.evaluate(answer.format("'error'"))
            self.page.evaluate(settled)
            self.assertEqual(self.page.evaluate(f"{late}.length"), 2, "and only once")
        finally:
            self.page.evaluate("window.__thumbs.restore(); ce.thumbnails.setMode('all'); ce.thumbnails.hold(false)")
            self.page.evaluate("location.hash = '#home'")
            self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")

    def test_8f3_the_thumbnail_choice_is_in_the_settings(self) -> None:
        self.page.evaluate("ce.palette.open(); (() => { const i = document.querySelector('.palette__input');"
                           " i.value = 'thumbnail'; i.dispatchEvent(new Event('input')); })()")
        self.page.evaluate("document.querySelector('.palette__item').click()")
        option = "document.querySelector('[aria-label=\"Thumbnails\"] [role=\"radio\"]:nth-child({})')"
        self.page.wait_for(f"Boolean({option.format(2)})", "the thumbnail choice")
        self.page.screenshot("8f3_appearance")
        self.page.evaluate(f"{option.format(2)}.click()")
        self.page.wait_for("ce.api.prefs().then(r => r.data.thumbnails === 'local')", "the stored choice")
        self.page.evaluate(f"{option.format(1)}.click()")
        self.page.wait_for("ce.api.prefs().then(r => r.data.thumbnails === 'all')", "the choice put back")
        self.page.evaluate("location.hash = '#home'")
        self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")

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
        # Newest first: the screenshot (11:22) before the replay and the recording (10:10, a millisecond apart), each
        # tile inside one day's section with its heading - the three captures are of one day.
        self.assertEqual([tile.split("|")[0] for tile in tiles], ["screenshot", "Scripted_replay", "capture"], tiles)
        days = self.page.evaluate("""(() => [...document.querySelectorAll('.library__day')].map(day =>
            day.querySelector('.library__day-title').textContent + '|' +
            day.querySelectorAll('.library__tile').length))()""")
        self.assertEqual(len(days), 1, days)
        # The heading is in the page's language whatever the browser's is: a German Windows once put "Montag" here.
        self.assertRegex(
            days[0], r"^(Today|Yesterday|[A-Z][a-z]+day|[A-Z][a-z]{2},? [A-Z][a-z]+ \d{1,2}(, \d{4})?)\|3$")
        tiles = [tiles[2], tiles[1], tiles[0]]  # the assertions below read recording, replay, screenshot
        # The name the runtime wrote is `<prefix>_<seed>`, so a tile names the prefix and the facts carry the rest.
        self.assertTrue(tiles[0].startswith("capture|"), tiles[0])
        self.assertIn("4.1 kB", tiles[0], "the recording's own size")
        # The folder's name belongs to the lightbox: on a tile it read as the game the recording was of.
        self.assertNotIn("Videos", tiles[0], "the tile does not name the folder")
        self.assertIn("Recording", tiles[0], "what it is")
        self.assertTrue(tiles[1].startswith("Scripted_replay|"), tiles[1])
        self.assertIn("Replay", tiles[1])
        self.assertTrue(tiles[2].startswith("screenshot|"), tiles[2])
        self.assertIn("Screenshot", tiles[2])
        # These three names carry a seed, so every meta line starts with a stamp; a time the page could not read is left
        # out rather than shown as an em dash.
        self.assertNotIn("\u2014", tiles[0])

        # The filter row narrows the grid to one kind at a time.
        for label, expected, name in (("Recordings", 1, "capture"), ("Replays", 1, "Scripted_replay"),
                                      ("Screenshots", 1, "screenshot"), ("All", 3, "screenshot")):
            self.page.evaluate("""(() => { const b = [...document.querySelectorAll('.library__filter')]
                .find(x => x.textContent === LABEL); if (b) b.click(); })()""".replace("LABEL", json.dumps(label)))
            self.page.wait_for("document.querySelectorAll('.library__tile').length === " + str(expected),
                               "the " + label + " filter")
            count = self.page.evaluate("document.querySelector('.library__count').textContent")
            self.assertIn(str(expected) + " file", count)
            self.assertTrue(self.page.evaluate("document.querySelector('.library__name').textContent").startswith(name),
                            label)

        # The screenshot: its own bytes at their own size, and the HDR variant of the same capture beside it.
        self.library_open("screenshot")
        self.page.wait_for("document.querySelector('.library__picture')?.naturalWidth === 2", "the picture")
        facts = self.page.evaluate("document.querySelector('.library__facts').textContent")
        self.assertIn("screenshot_20261207T112233456Z_p4242_s0.png", facts, "the file's own name")
        self.assertIn("screenshot_20261207T112233456Z_p4242_s0.avif", facts, "the HDR variant of the same capture")
        self.page.screenshot("8g_library_picture")
        self.assertTrue(self.page.evaluate(
            "[...document.querySelectorAll('.library__actions button')]"
            ".some(b => !b.hidden && b.textContent === 'Open in your image viewer')"), "a picture opens outside too")
        # A press on the picture shows it over the whole window; Escape leads back to the same picture.
        self.page.evaluate("document.querySelector('.library__zoom').click()")
        self.page.wait_for("document.querySelector('.viewer[open] .viewer__picture')?.naturalWidth === 2",
                           "the full-size view")
        frame = self.page.evaluate("(() => { const r = document.querySelector('.viewer').getBoundingClientRect();"
                                   " return [r.width - innerWidth, r.height - innerHeight]; })()")
        self.assertEqual(frame, [0, 0], "the view covers the window")
        self.page.screenshot("8g_library_viewer")
        self.page.evaluate("document.querySelector('.viewer').close()")
        self.assertTrue(self.page.evaluate("document.querySelector('.library__dialog').open"), "back in the lightbox")
        self.library_click("Show the HDR version")
        self.page.wait_for("document.querySelector('.library__picture').src.indexOf('.avif') >= 0",
                           "the HDR version in place")
        self.library_close()

        # The recording. Which path it takes is the browser's answer, not this step's assumption: Chromium demuxes
        # Matroska natively, a browser that does not falls back to the segments, and one that can do neither must say so
        # instead of drawing a dead window. The page puts its decision on the stage, and each answer is checked for what
        # the page promised for it.
        self.library_open("capture")
        self.page.wait_for("document.querySelector('.library__stage')?.dataset.mode", "the player's decision")
        mode = self.page.evaluate("document.querySelector('.library__stage').dataset.mode")
        self.assertIn(mode, ("native", "mse", "none"), mode)
        if mode == "native":
            # What this row can hold this browser to is that it decided, and that the sentence beside the picture is
            # one of the two the page has for a playing file. Whether the element carries a source depends on the
            # browser's own media pipeline (this one demuxes Matroska and then refuses to decode it), and the media
            # route itself is pinned byte for byte in tests/test_webui_media_routes.cpp.
            sentence = self.page.evaluate("document.querySelector('.library__sentence')?.textContent || ''")
            # A native attempt that fails moves the player onto the pieces, which is one of the page's own answers and
            # says so; whether this browser's media pipeline demuxes the fixture's fake Matroska at all is the
            # browser's business, not this row's.
            self.assertIn(sentence, ("",
                                     "Reading a media segment as the desktop user is not implemented in this build.",
                                     "Streaming in segments because this browser cannot play the container directly.",
                                     "This browser cannot decode the codecs this recording holds."),
                          "the player says what it is doing: " + sentence)
        elif mode == "mse":
            # The fixture's agent answers what a build without the segmenter answers, and the page must say exactly
            # that, in place of a player that could only load for ever.
            self.page.wait_for(
                "document.querySelector('.library__unplayable')?.textContent.includes("
                "'Reading a media segment as the desktop user is not implemented in this build.')",
                "the segmenter's own sentence")
        else:
            self.assertEqual(mode, "none")
            self.assertIn("cannot be played",
                          self.page.evaluate("document.querySelector('.library__unplayable').textContent"),
                          "a container this browser cannot play is said, not drawn")
        # The page always offers the probe's row; what the probe then says is pinned in C++ by
        # tests/test_webui_library_routes.cpp (TheProbesAnswerBecomesThePagesFacts), because in a browser run the
        # answer's timing is the fixture's, not the page's.
        self.page.wait_for("document.querySelector('.library__facts').textContent.indexOf('Format') >= 0",
                           "the probe's row")
        # The audio switcher: 'the mixed track', one entry per track the probe reported and the audio the file already
        # holds - which is selected, because that is the selection the walk was started with.
        self.page.wait_for("document.querySelectorAll('.library__track-select option').length === 4",
                           "the audio switcher")
        self.assertFalse(self.page.evaluate("document.querySelector('.library__tracks').hidden"),
                         "a file with two tracks offers the choice")
        options = self.page.evaluate("""(() => [...document.querySelectorAll('.library__track-select option')]
            .map(option => option.value + '=' + option.textContent))()""")
        self.assertEqual(options[0], "-2=All tracks mixed", options)
        self.assertTrue(options[1].startswith("0=Track 1: System audio (aac, 2 channels, 48000 Hz)"), options[1])
        self.assertTrue(options[2].startswith("1=Track 2 (flac, 1 channel, 48000 Hz, eng)"), options[2])
        self.assertEqual(options[3], "-1=Original track (direct)", options[3])
        self.assertEqual(self.page.evaluate("document.querySelector('.library__track-select').value"), "-1",
                         "the switcher names the selection the walk started with, not one it is guessing at")
        self.page.screenshot("8g_library_video")
        # Nothing was pressed, and the switcher has not been touched: whatever the player asked for carried the file's
        # own audio, and a browser that plays the container natively asked for nothing at all.
        report = self.library_report()
        self.assertEqual(report[2:5], ["0", "0", "0"], "no action was pressed yet")
        # The page asked for the file's own audio (-1) before the switcher was drawn, and the switcher now shows exactly
        # that, so the select and the player name the same sound; a browser playing the container natively asked for
        # nothing at all.
        self.assertIn(report[6], ("-", "-1"), report)

        # The switch: a chosen track is a request of its own, so the walk is re-opened for it at the playhead. The
        # fixture answers that request the way a build without a segmenter does, and says which track it was asked for -
        # which is the one thing a page cannot show a browser on its own.
        before = self.library_report()
        self.page.evaluate("""(() => {
            const select = document.querySelector('.library__track-select');
            select.value = '1';
            select.dispatchEvent(new Event('change'));
        })()""")
        switched = self.library_wait_for_audio("1")
        self.assertGreater(int(switched[5]), int(before[5]), "the switch asked for a segment of its own")
        # A recording that cannot be played leaves no dead player behind: the reason, and the one press that plays it.
        self.page.wait_for("Boolean(document.querySelector('.library__unplayable'))", "the placeholder")
        self.assertIn("not implemented in this build",
                      self.page.evaluate("document.querySelector('.library__unplayable').textContent"))
        self.assertFalse(self.page.evaluate("Boolean(document.querySelector('.library__video'))"), "no empty player")
        self.assertEqual(self.page.evaluate("document.querySelector('.library__stage').dataset.mode"), "none",
                         "the stage no longer claims a player")
        self.assertFalse(self.page.evaluate("document.querySelector('.library__tracks').hidden"),
                         "another track can still be chosen")
        self.page.screenshot("8g_library_video_track")

        # The fourth action, and the one the page used to answer with "Show in folder": "Open in your player" is the
        # agent's `open_external`, so this press has to reach the fixture's counter as an open and must not be counted
        # as a reveal. Appended to the report's words, so the counts above keep their positions.
        pressed = self.library_report()
        self.library_click("Open in your player")

        def opened() -> "list[str] | None":
            words = self.library_report()
            return words if int(words[7]) > int(pressed[7]) else None

        reached = wait_until(opened, STEP_TIMEOUT_S, "an open_external request")
        self.assertGreater(int(reached[7]), int(pressed[7]), "the press reached the agent")
        self.assertEqual(reached[2], pressed[2], "an open is its own op, not a reveal")

        # Reveal, rename and recycle are not driven here. Each needs the fixture's own press counter to be at a known
        # value, and that counter is shared by every step in this class: driving them from the browser made this row
        # depend on the order the suite runs in. They are pinned end to end in C++ instead -
        # tests/test_webui_library_actions.cpp walks each one through the router, the name rules, the agent's answer and
        # its own sentence - and the page's wiring of them (the two-press recycle, the rename field keeping the
        # extension, the toast) is exercised by that suite's fixture, not by a browser. Recorded as a gap in
        # llm-wiki/webui-library.md.
        self.library_close()

    def test_8g2_the_full_size_view_asks_for_the_neighbours_ahead(self) -> None:
        # A viewer of its own over four pictures whose addresses are recorded: the one on screen first, then the next
        # one in the walking direction, then the one behind. Each address is asked for more than once because the
        # browser's cache, not the page, is what keeps a picture (webui_library_api.h, `v`).
        self.page.evaluate("""(() => {
            const canvas = document.createElement('canvas');
            canvas.width = canvas.height = 2;
            const picture = canvas.toDataURL('image/png');
            const view = window.__view = { asked: [] };
            view.viewer = ce.libraryViewer.create({ title: item => item, address: item => {
                if (view.asked.at(-1) !== item) view.asked.push(item);
                return picture;
            } });
            document.body.append(view.viewer.root);
            view.viewer.open(['a', 'b', 'c', 'd'], 'b', 1);
        })()""")
        asked = "window.__view.asked.join('')"
        try:
            self.page.wait_for(f"{asked} === 'bca'", "the picture, the next one and the one before")
            self.page.evaluate("document.querySelector('.viewer[open] .viewer__button--after').click()")
            self.page.wait_for(f"{asked} === 'bcacdb'", "the same again one further on")
            self.page.evaluate("document.querySelector('.viewer[open] .viewer__button--before').click()")
            self.page.wait_for(f"{asked} === 'bcacdbac'", "walking back, the one before comes first")
        finally:
            self.page.evaluate("window.__view.viewer.root.close(); window.__view.viewer.root.remove()")

    def test_8g3_a_new_listing_changes_only_the_tiles_that_differ(self) -> None:
        # A grid of its own over 500 records, so what is built, kept and moved can be told node by node.
        self.page.evaluate("""(() => {
            ce.thumbnails.setMode('all');
            const real = { attach: ce.thumbnails.attach };
            const record = n => ({ kind: n % 5 === 0 ? 'screenshots' : 'recordings', folder: 'Videos',
                name: 'clip' + n + '.mp4', path: 'C:\\\\Videos\\\\clip' + n + '.mp4', size: 1000 + n,
                modifiedMs: 1765100000000 + n * 3600000 });
            const state = window.__grid = { record, attached: 0, opened: [], real };
            ce.thumbnails.attach = () => { state.attached += 1; };
            state.items = Array.from({ length: 500 }, (_, i) => record(500 - i));
            state.grid = ce.libraryGrid.create({ open: item => state.opened.push(item.size), refresh: () => {} });
            const page = document.querySelector('.page');
            page.replaceChildren(state.grid.root);
            state.show = items => state.grid.show({ available: true, truncated: false, items });
            state.tiles = () => [...state.grid.root.querySelectorAll('.library__tile')];
            state.names = () => state.tiles().map(t => t.querySelector('.library__name').textContent);
            state.show(state.items);
        })()""")
        try:
            state = "window.__grid"
            self.page.wait_for(f"{state}.tiles().length >= 120", "the first lot")
            built = self.page.evaluate(f"{state}.tiles().length")
            self.assertLess(built, 500, "tiles are built as far as a person has come")
            self.assertEqual(self.page.evaluate(f"{state}.grid.root.querySelector('.library__count').textContent"),
                             "500 files", "the count speaks for the whole list")
            self.assertEqual(self.page.evaluate(f"{state}.grid.shown().length"), 500)

            # One file more, one gone and one changed: every other tile is the very node it was, focus included.
            kept = self.page.evaluate("""(() => {
                const s = window.__grid;
                const before = new Map(s.tiles().map(t => [t.querySelector('.library__name').textContent, t]));
                before.get('clip490.mp4').focus();
                const items = s.items.filter(i => i.name !== 'clip498.mp4')
                    .map(i => i.name === 'clip495.mp4' ? { ...i, size: 7 } : i);
                const moved = [];
                const watch = new MutationObserver(changes => changes.forEach(c => moved.push(
                    ...[...c.addedNodes].filter(n => n.classList?.contains('library__tile')))));
                watch.observe(s.grid.root, { childList: true, subtree: true });
                s.show([s.record(501)].concat(items));
                watch.takeRecords().forEach(c => moved.push(
                    ...[...c.addedNodes].filter(n => n.classList?.contains('library__tile'))));
                watch.disconnect();
                const after = s.tiles();
                return { first: s.names().slice(0, 7),
                    fresh: after.filter(t => ![...before.values()].includes(t))
                        .map(t => t.querySelector('.library__name').textContent),
                    inserted: moved.map(t => t.querySelector('.library__name').textContent),
                    focus: document.activeElement === before.get('clip490.mp4') };
            })()""")
            self.assertEqual(kept["first"], [f"clip{n}.mp4" for n in (501, 500, 499, 497, 496, 495, 494)])
            self.assertEqual(set(kept["fresh"][:2]), {"clip501.mp4", "clip495.mp4"}, kept)
            # The lot has a fixed length, so with one new and one gone nothing enters at its end; no tile moved.
            self.assertEqual(sorted(kept["inserted"]), sorted(kept["fresh"]), "a tile that stayed was not moved")
            self.assertTrue(kept["focus"], "the keyboard's focus stays where it was")

            # A press opens the record of the newest listing.
            self.page.evaluate(f"{state}.tiles()[5].click()")
            self.assertEqual(self.page.evaluate(f"{state}.opened"), [7])

            # The filter speaks for the whole list as well, and going back finds the same tiles.
            self.page.evaluate("window.__grid.keep = window.__grid.tiles()[0]")
            press = "[...{0}.grid.root.querySelectorAll('.library__filter')].find(b => b.textContent === '{1}').click()"
            self.page.evaluate(press.format(state, "Screenshots"))
            self.assertEqual(self.page.evaluate(f"{state}.grid.root.querySelector('.library__count').textContent"),
                             "100 files")
            self.page.evaluate(press.format(state, "All"))
            self.assertTrue(self.page.evaluate(f"{state}.tiles()[0] === {state}.keep"), "the same tile again")

            # Scrolling to the end builds the rest, lot by lot.
            self.page.wait_for("(() => { const c = document.getElementById('content');"
                               " c.scrollTop = c.scrollHeight; return window.__grid.tiles().length === 500; })()",
                               "every tile at the end of the list")
        finally:
            self.page.evaluate("ce.thumbnails.attach = window.__grid.real.attach; window.__grid.grid.destroy();"
                               " document.getElementById('content').scrollTop = 0; location.hash = '#home'")
            self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")

    def test_8g4_the_page_shows_the_newest_listing_and_looks_again_on_return(self) -> None:
        # Two listings on their way at once: the older answer arrives last and must not take the new file away again.
        self.page.evaluate("""(() => {
            ce.thumbnails.setMode('off');
            const real = ce.api.send;
            const held = window.__listing = { waiting: [], restore: () => { ce.api.send = real; } };
            ce.api.send = (method, path, body) => path === 'api/v1/library'
                ? new Promise(done => held.waiting.push(done)) : real(method, path, body);
            held.answer = (at, names) => held.waiting[at]({ ok: true, data: { available: true, items: names.map(
                name => ({ kind: 'recordings', folder: 'Videos', name, path: name, size: 1, modifiedMs: 5 })) } });
            location.hash = '#library';
        })()""")
        names = "[...document.querySelectorAll('.library__name')].map(n => n.textContent).join()"
        try:
            self.page.wait_for("window.__listing.waiting.length === 1", "the first listing")
            self.page.evaluate("document.dispatchEvent(new Event('visibilitychange'))")
            self.page.wait_for("window.__listing.waiting.length === 2", "coming back to the tab reads it again")
            self.page.evaluate("window.__listing.answer(1, ['new.mp4', 'old.mp4'])")
            self.page.wait_for(f"{names} === 'new.mp4,old.mp4'", "the newer answer")
            self.page.evaluate("window.__listing.answer(0, ['old.mp4'])")
            self.page.evaluate("new Promise(done => setTimeout(done))")
            self.assertEqual(self.page.evaluate(names), "new.mp4,old.mp4", "the older answer is not drawn")
        finally:
            self.page.evaluate("window.__listing.restore(); ce.thumbnails.setMode('all'); location.hash = '#home'")
            self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")

    def test_8g5_leaving_while_the_probe_is_pending_starts_nothing_after_destroy(self) -> None:
        # The probe is held, the page is left before it answers, and only then is it answered. Its identity check
        # must not pass against a file the destroyed page still held open: that answer would start the full-screen
        # picture and draw the switcher into a dialog the page has already taken down.
        self.page.evaluate("""(() => {
            ce.thumbnails.setMode('off');  // the call is counted, no picture is actually asked for
            const real = { send: ce.api.send, sharpen: ce.thumbnails.sharpen };
            const held = window.__probe = { waiting: [], sharpened: 0,
                restore: () => { ce.api.send = real.send; ce.thumbnails.sharpen = real.sharpen; } };
            ce.api.send = (method, path, body) => typeof path === 'string' && path.indexOf('api/v1/library/info') === 0
                ? new Promise(done => held.waiting.push(done)) : real.send(method, path, body);
            ce.thumbnails.sharpen = (item, ready) => { held.sharpened += 1; return real.sharpen(item, ready); };
            held.answer = at => held.waiting[at]({ ok: true, data: { durationMs: 6000, video: true, audio: true,
                width: 1920, height: 1080, container: 'matroska',
                audioTracks: [{ index: 0, codec: 'aac', channels: 2, sampleRate: 48000 }] } });
            location.hash = '#library';
        })()""")
        try:
            self.page.wait_for("document.querySelectorAll('.library__tile').length === 3", "the three media files")
            self.library_open("capture")
            self.page.wait_for("window.__probe.waiting.length === 1", "the held probe")
            # Away before the probe answers: the page's destroy() runs with the request still pending.
            self.page.evaluate("location.hash = '#home'")
            self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")
            self.page.evaluate("window.__probe.answer(0)")
            self.page.evaluate("new Promise(done => setTimeout(done))")
            self.assertEqual(self.page.evaluate("window.__probe.sharpened"), 0,
                             "the answer of a destroyed page starts no full-screen picture")
            # The same answer on a page that is still there does start it, so the count above can see the call.
            self.page.evaluate("location.hash = '#library'")
            self.page.wait_for("document.querySelectorAll('.library__tile').length === 3", "the files again")
            self.library_open("capture")
            self.page.wait_for("window.__probe.waiting.length === 2", "the second held probe")
            self.page.evaluate("window.__probe.answer(1)")
            self.page.wait_for("window.__probe.sharpened === 1", "the picture a live page starts")
        finally:
            self.page.evaluate("window.__probe.restore(); ce.thumbnails.setMode('all'); location.hash = '#home'")
            self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "Home again")

    def test_8h_the_library_player_plays_seeks_and_switches_tracks_over_real_segments(self) -> None:
        # The replay tile is a real, decodable 12-second 160x96 H.264 + 2-track PCM Matroska recording backed by the
        # real AgentProbeMedia and AgentMediaSegment bodies. Driving it here pins the whole browser MSE pipeline end to
        # end: real probe -> 415 native-to-MSE fallback -> multi-piece fMP4 append -> Chromium H.264/AAC decode ->
        # buffered seek without walk restart -> track switch to CPU mix (-2) and track 2 (1) preserving playhead.
        self.page.evaluate("location.hash = '#library'")
        self.page.wait_for("document.querySelectorAll('.library__tile').length === 3", "the three media files")
        self.library_open("Scripted_replay")
        self.page.wait_for("document.querySelector('.library__facts').textContent.indexOf('160x96') >= 0",
                           "the real probe resolution")
        self.page.wait_for("document.querySelectorAll('.library__track-select option').length === 4",
                           "the real two-track audio switcher")
        options = self.page.evaluate("""(() => [...document.querySelectorAll('.library__track-select option')]
            .map(option => option.value + '=' + option.textContent))()""")
        self.assertEqual(options[0], "-2=All tracks mixed", options)
        self.assertIn("pcm_s16le, 1 channel, 48000 Hz", options[1])
        self.assertIn("pcm_s16le, 2 channels, 48000 Hz, eng", options[2])
        self.assertEqual(options[3], "-1=Original track (direct)", options)

        # Wait for MSE fallback and real Chromium H.264 + AAC decode across both pieces ([0, 10 s) and [10 s, 12 s)).
        self.page.wait_for(
            "(() => { const v = document.querySelector('.library__video');"
            " return v && v.error === null && v.readyState >= 2 && v.videoWidth === 160 && v.videoHeight === 96"
            " && v.buffered.length >= 1 && v.buffered.end(0) >= 11.5; })()",
            "real MSE playback of both segments")
        self.assertEqual(self.page.evaluate("document.querySelector('.library__stage').dataset.mode"), "mse")
        state = self.page.evaluate("""(() => {
            const v = document.querySelector('.library__video');
            return {
                ranges: v.buffered.length,
                start: v.buffered.start(0),
                end: v.buffered.end(0),
                width: v.videoWidth,
                height: v.videoHeight,
                sentence: document.querySelector('.library__sentence')?.textContent || ''
            };
        })()""")
        self.assertEqual(state["ranges"], 1, f"neighbouring segments joined without a boundary hole: {state}")
        self.assertLessEqual(state["start"], 0.1, f"first piece sounds and buffers from t=0: {state}")
        self.assertGreaterEqual(state["end"], 11.5, f"full 12 s recording buffered: {state}")
        self.assertNotIn("could not", state["sentence"].lower(), state)

        # Buffered seek: seeking to 5.0 s inside the already-buffered [0, 12 s] range must not restart segment fetching.
        before_seek = self.library_report()
        self.page.evaluate("document.querySelector('.library__video').currentTime = 5.0")
        self.page.wait_for(
            "(() => { const v = document.querySelector('.library__video');"
            " return v && !v.seeking && Math.abs(v.currentTime - 5.0) < 0.25 && v.readyState >= 2; })()",
            "buffered seek settled at 5.0 s")
        after_seek = self.library_report()
        self.assertEqual(after_seek[5], before_seek[5],
                         f"buffered seek must not restart segment fetching: before={before_seek}, after={after_seek}")
        self.assertIsNone(self.page.evaluate("document.querySelector('.library__video').error"))

        # Switch to the CPU mix (-2): walk re-opens at ~5.0 s and Chromium decodes the mixed AAC + H.264 stream.
        self.page.evaluate("""(() => {
            const select = document.querySelector('.library__track-select');
            select.value = '-2';
            select.dispatchEvent(new Event('change'));
        })()""")
        self.library_wait_for_audio("-2")
        self.page.wait_for(
            "(() => { const v = document.querySelector('.library__video');"
            " return v && v.error === null && v.readyState >= 2 && v.videoWidth === 160 && v.videoHeight === 96"
            " && v.currentTime >= 4.5 && v.buffered.length >= 1"
            " && v.buffered.end(v.buffered.length - 1) >= 11.5; })()",
            "real MSE decode after switching to the CPU mix (-2)")

        # Switch to Track 2 (1): Chromium decodes the transcoded stereo PCM -> AAC track without error.
        self.page.evaluate("""(() => {
            const select = document.querySelector('.library__track-select');
            select.value = '1';
            select.dispatchEvent(new Event('change'));
        })()""")
        self.library_wait_for_audio("1")
        self.page.wait_for(
            "(() => { const v = document.querySelector('.library__video');"
            " return v && v.error === null && v.readyState >= 2 && v.videoWidth === 160 && v.videoHeight === 96"
            " && v.buffered.length >= 1; })()",
            "real MSE decode after switching to Track 2 (1)")
        self.page.screenshot("8h_library_real_segments")
        self.library_close()

    def test_8i_home_recent_tile_opens_entry_in_library(self) -> None:
        self.page.evaluate("location.hash = '#home'")
        self.page.wait_for("document.querySelectorAll('.recent__tile').length >= 1", "recent captures on Home")
        self.page.evaluate("""(() => {
            const tile = [...document.querySelectorAll('.recent__tile')]
                .find(t => t.querySelector('.recent__name')?.textContent === 'screenshot');
            if (!tile) throw new Error('missing screenshot tile on Home');
            tile.click();
        })()""")
        self.page.wait_for("location.hash === '#library'", "navigated to Library")
        self.page.wait_for("document.querySelector('.library__dialog')?.open === true", "lightbox opened from Home")
        self.page.wait_for(
            "(document.querySelector('.library__dialog')?.dataset.name || '').startsWith('screenshot')",
            "the clicked screenshot opened directly")
        self.library_close()
        self.page.evaluate("location.hash = '#home'")
        self.page.wait_for("Boolean(document.querySelector('.hero__title'))", "back on Home")
