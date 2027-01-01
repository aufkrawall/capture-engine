"""Browser steps for the shell every page shares: one scrollbar, controls that stay put, and the search.

A mixin for ``tools/tests/test_webui_e2e.py``'s browser class, like ``webui_library_steps.py``: the class owns the page,
the fixture server and the CDP session, and this module owns the steps so the suite stays under the 800-line ceiling.

What it pins: Home's live strip and the menu beside its button; only the content column scrolls, on every page; a switch
does not move the page when it is clicked; and the search closes on a press beside it or on its X, finds a game profile
by its name or program, lists each group once and focuses the row it names.

Clicks that a person makes with a mouse are dispatched as mouse events: ``element.click()`` neither moves the focus nor
lands beside a dialog, which are exactly the two behaviours these steps are about.
"""

from __future__ import annotations

import json
from typing import Any, Dict, List

PAGES = ("home", "games", "library", "recording", "audio", "overlay", "enhancements", "benchmarks", "settings")
SCROLL_JS = ("(() => { const d = document.documentElement; const c = document.getElementById('content');"
             " return [d.scrollTop, c.scrollTop, d.scrollHeight - d.clientHeight]; })()")
# Home's live strip: the figures it shows right now, label to value. A hidden strip or figure is not in it.
LIVE_JS = ("JSON.stringify([...document.querySelectorAll('.hero__live:not([hidden]) .stat:not([hidden])')].map("
           "s => [s.querySelector('.stat__label').textContent, s.querySelector('.stat__value').textContent]))")
BUTTON_JS = "(text => [...document.querySelectorAll('button')].find(b => b.textContent === text))"
LABELS_JS = "[...document.querySelectorAll('.palette__label')].map(n => n.textContent)"


class ShellPageSteps:
    """Mixed into the class that owns the page and the fixture; deliberately not a TestCase, so unittest's loader does
    not run these a second time with no page (see LibraryPageSteps)."""

    page: Any
    send: Any
    assertTrue: Any
    assertFalse: Any
    assertEqual: Any
    assertIn: Any
    assertNotIn: Any
    click: Any

    def live(self) -> Dict[str, str]:
        return dict(json.loads(self.page.evaluate(LIVE_JS)))

    def open_page(self, page: str) -> None:
        self.page.evaluate(f"location.hash = '#{page}'")
        self.page.wait_for(f"document.querySelector('.main').dataset.page === {json.dumps(page)}", f"the {page} page")

    def mouse_click(self, x: float, y: float) -> None:
        for kind in ("mousePressed", "mouseReleased"):
            self.page.call("Input.dispatchMouseEvent", type=kind, x=x, y=y, button="left", clickCount=1)

    def click_node(self, expression: str) -> None:
        """A mouse click on the middle of one element, named by a script expression."""
        x, y = self.page.evaluate(
            f"(() => {{ const r = ({expression}).getBoundingClientRect();"
            " return [r.left + r.width / 2, r.top + r.height / 2]; })()")
        self.mouse_click(x, y)

    def search(self, text: str) -> List[str]:
        """Opens the search, types, and answers the labels it offers."""
        self.page.evaluate("ce.palette.open()")
        self.page.evaluate(f"""(() => {{
            const input = document.querySelector('.palette__input');
            input.value = {json.dumps(text)};
            input.dispatchEvent(new Event('input'));
        }})()""")
        return self.page.evaluate(LABELS_JS)

    def choose(self, label: str) -> None:
        chosen = self.page.evaluate(f"""(() => {{
            const option = [...document.querySelectorAll('.palette__item')].find(
                item => item.querySelector('.palette__label').textContent === {json.dumps(label)});
            if (!option) return false;
            option.click();
            return true;
        }})()""")
        self.assertTrue(chosen, f"the search offers {label!r}")

    def test_1c_a_script_that_never_arrives_does_not_end_the_page(self) -> None:
        # What Windows does once in some hundred loads: one connection is refused. The page loads itself again.
        self.page.watched = "Fetch.requestPaused"
        self.page.call("Fetch.enable", patterns=[{"urlPattern": "*thumbnails*"}])
        try:
            self.page.evaluate("window.__ceBeforeReload = true")
            self.page.call("Page.reload", ignoreCache=True)
            refused = self.page.wait_event()
            self.page.call("Fetch.failRequest", requestId=refused["requestId"], errorReason="ConnectionFailed")
        finally:
            self.page.call("Fetch.disable")
            self.page.watched = None
            self.page.events.clear()
        self.page.wait_for("window.__ceBeforeReload === undefined && "
                           "document.getElementById('connection-text')?.textContent === 'Connected'", "the page")
        self.assertEqual(self.page.evaluate("document.getElementById('banner-host').textContent"), "")
        self.assertTrue(self.page.evaluate("Boolean(ce.thumbnails)"), "with the script it missed")
        # The page that works has told the log, and a later failure starts to count anew.
        self.page.wait_for("sessionStorage.getItem('ce-load-problem') === null", "the report")

    def test_1d_a_script_that_is_gone_for_good_ends_in_the_banner(self) -> None:
        self.page.call("Network.enable")
        self.page.call("Network.setBlockedURLs", urls=["*thumbnails*"])
        try:
            self.page.call("Page.reload", ignoreCache=True)
            self.page.wait_for("document.getElementById('banner-host')?.textContent.includes('could not load')",
                               "the banner after the last try")
        finally:
            self.page.call("Network.setBlockedURLs", urls=[])
            self.page.call("Network.disable")
        self.page.reload()
        self.page.wait_for("document.getElementById('connection-text')?.textContent === 'Connected'", "the page")

    def test_1e_a_boot_script_that_is_gone_for_good_is_worded_by_the_guard(self) -> None:
        # boot.js itself never arrives, so no module of the page runs to word the failure or clear the count: the
        # guard says it with the DOM alone, and forgets the retries so a reload by hand starts to count anew. The
        # served name is content-hashed (js/boot.<hash>.js), so the pattern and the named file avoid the hash.
        self.page.call("Network.enable")
        self.page.call("Network.setBlockedURLs", urls=["*js/boot.*"])
        try:
            self.page.call("Page.reload", ignoreCache=True)
            self.page.wait_for("document.getElementById('load-problem') !== null", "the guard's own notice")
            self.assertIn("boot.", self.page.evaluate("document.getElementById('load-problem').textContent"))
            self.assertIn("did not arrive", self.page.evaluate("document.getElementById('load-problem').textContent"))
            self.assertEqual(self.page.evaluate("sessionStorage.getItem('ce-load-problem')"), None,
                             "the exhausted count is forgotten")
        finally:
            self.page.call("Network.setBlockedURLs", urls=[])
            self.page.call("Network.disable")
        # With boot.js back, a reload by hand loads the page and it works.
        self.page.reload()
        self.page.wait_for("document.getElementById('connection-text')?.textContent === 'Connected'", "the page")

    def test_2_home_shows_no_figures_without_a_recording(self) -> None:
        self.page.wait_for("document.querySelector('.hero__title').textContent === 'Ready to record'", "Ready")
        self.assertEqual(self.live(), {}, "figures of a recording that does not exist")
        self.assertNotIn("\u2014", self.page.evaluate("document.querySelector('.hero').innerText"),
                         "a dash where nobody measured anything")
        self.assertEqual(self.page.evaluate("document.querySelector('.health__label').textContent"), "Capture ready")

    def test_3_free_space_and_a_hooked_game_appear_when_reported(self) -> None:
        self.send("telemetry on")
        self.send("target on")
        self.page.wait_for("document.querySelector('.recipe').textContent.includes('512 GB free')", "the free space")
        self.page.wait_for("document.querySelector('.rows__value')?.textContent === 'Game-Win64-Shipping.exe'",
                           "the hooked game")
        self.page.screenshot("3_telemetry_target")
        self.assertIn("Direct3D 12", self.page.evaluate("document.querySelector('.rows').textContent"))

    def test_3b_a_game_that_shows_nothing_gets_a_hint(self) -> None:
        hint = ("[...document.querySelectorAll('.card__body .empty')].find("
                "p => p.textContent.includes('has not seen it draw'))")
        self.send("target off")
        self.page.wait_for("!ce.chrome.status()?.target", "no hooked game")
        self.send("target silent")
        self.page.wait_for("ce.chrome.status()?.target?.graphicsApi === 'none'", "a hooked game without a picture")
        self.assertTrue(self.page.evaluate(f"{hint}.hidden"), "a game that is still starting")
        self.send("target off")
        self.page.wait_for("!ce.chrome.status()?.target", "no hooked game again")
        # The readings do not change any more after this one, so the hint has to come on its own.
        self.page.evaluate("ce.home.silentGameMs = 1")
        self.send("target silent")
        self.page.wait_for(f"!{hint}.hidden", "the hint to restart the game")
        self.page.screenshot("3b_silent_game")
        self.send("target on")
        self.page.wait_for(f"{hint}.hidden", "the hint gone with the first picture")
        self.page.evaluate("ce.home.silentGameMs = 20000")

    def test_4_start_and_stop_recording(self) -> None:
        # What the runtime did not measure takes no place; what it did measure appears while the recording runs.
        self.send("telemetry off")
        self.click("Start recording")
        self.page.wait_for(f"Boolean({BUTTON_JS}('Stop recording'))", "the stop button")
        self.assertEqual(self.live(), {})
        self.send("telemetry on")
        self.page.wait_for(f"{LIVE_JS} !== '[]'", "the live figures")
        live = self.live()
        self.assertEqual(list(live), ["Elapsed", "File size", "Bitrate", "Dropped / repeated"])
        self.assertEqual((live["File size"], live["Bitrate"], live["Dropped / repeated"]),
                         ("700 MB", "48 Mbps", "2 / 1"))
        self.assertTrue(self.page.evaluate("document.querySelector('.meter-row').hidden"),
                        "no buffer level without a replay buffer")
        self.assertIn("The microphone has not picked up any sound yet",
                      self.page.evaluate("document.querySelector('.hero__warnings:not([hidden])').textContent"))
        self.page.screenshot("4_recording")
        self.send("telemetry off")
        self.page.wait_for("document.querySelector('.hero__warnings').hidden", "a warning leaves with its cause")
        self.send("telemetry on")
        self.click("Stop recording")
        self.page.wait_for(f"Boolean({BUTTON_JS}('Start recording'))", "the recording stopped")
        self.assertEqual(self.live(), {}, "the figures leave with the recording")
        # Only a restart of the PC ends this one, so it stays without a recording.
        self.page.wait_for("!document.querySelector('.hero__notice').hidden", "the stuck GPU scheduling")
        self.assertIn("Restart the PC", self.page.evaluate("document.querySelector('.hero__notice').textContent"))
        self.page.screenshot("4_gpu_scheduling_stuck")
        self.send("telemetry off")
        self.page.wait_for("document.querySelector('.hero__notice').hidden", "no notice without a finding")
        repair = "document.querySelector('[data-notice=repair]')"
        self.send("repair waiting")
        self.page.wait_for(f"!{repair}.hidden", "a repair that waits")
        self.assertIn("when the running recording has ended", self.page.evaluate(f"{repair}.textContent"))
        self.send("repair running")
        self.page.wait_for(f"{repair}.textContent.includes('Repairing')", "a repair that runs")
        self.page.wait_for("document.querySelector('.state-chip').textContent.includes('Repairing')",
                           "the repair beside every page")
        self.page.screenshot("4_recording_repair")
        self.send("repair none")
        self.page.wait_for(f"{repair}.hidden", "the notice ends with the repair")
        self.send("telemetry on")
        self.send("recording live replay")
        self.page.wait_for("!document.querySelector('.meter-row').hidden && "
                           "document.querySelector('.meter__value').textContent === '38%'", "the replay meter")
        self.page.wait_for(f"{BUTTON_JS}('Save replay')?.hidden === false", "the save replay button")
        self.assertIn("Buffer size", self.live())
        self.page.screenshot("4_replay")
        self.send("recording live audio")
        self.page.wait_for("document.querySelector('.hero__title').textContent === 'Recording audio'", "audio only")
        self.assertNotIn("Dropped / repeated", self.live(), "an audio recording has no frames")
        self.send("recording idle")
        self.page.wait_for(f"Boolean({BUTTON_JS}('Start recording'))", "idle")

    def test_4b_home_offers_the_other_actions_beside_its_button(self) -> None:
        self.assertFalse(self.page.evaluate("Boolean(document.querySelector('.topbar .record').offsetParent)"),
                         "one Record control on Home, not two")
        self.click_node("document.querySelector('.hero .record__more')")
        self.page.wait_for("!document.querySelector('.hero .record__menu').hidden", "the open menu")
        self.page.screenshot("4b_home_menu")
        self.page.evaluate("document.querySelector('.hero [data-action=\"replay\"]').click()")
        self.page.wait_for("ce.chrome.status().recording.mode === 'replay_buffer'", "the replay buffer")
        self.send("recording idle")
        self.page.wait_for(f"Boolean({BUTTON_JS}('Start recording'))", "idle")

    def test_4b2_streaming_has_its_own_button_once_it_is_set_up(self) -> None:
        stream = "document.querySelector('[data-action=\"start-stream\"]')"
        entry = "document.querySelector('.hero .record__menu [data-action=\"stream\"]')"
        self.assertTrue(self.page.evaluate(f"{stream}.hidden"), "nothing to stream to yet")
        self.click_node("document.querySelector('.hero .record__more')")
        self.assertTrue(self.page.evaluate(f"{entry}.disabled"))
        self.assertIn("Set it up", self.page.evaluate(f"{entry}.title"))
        self.page.evaluate("document.activeElement.dispatchEvent(new KeyboardEvent('keydown', "
                           "{ key: 'Escape', bubbles: true, cancelable: true }))")
        self.send("streaming on")
        self.page.wait_for(f"!{stream}.hidden", "the streaming button")
        self.page.screenshot("4b2_home_streaming")
        self.page.evaluate(f"{stream}.click()")
        self.page.wait_for("ce.chrome.status().recording.mode === 'stream'", "the stream")
        self.page.wait_for(f"Boolean({BUTTON_JS}('Stop streaming'))", "the button that ends it")
        self.assertEqual(self.page.evaluate("document.querySelector('.hero__title').textContent"), "Streaming")
        self.assertTrue(self.page.evaluate(f"{stream}.hidden"))
        self.page.screenshot("4b3_home_live")
        self.send("recording idle")
        self.send("streaming off")
        self.page.wait_for(f"{stream}.hidden && Boolean({BUTTON_JS}('Start recording'))", "idle")

    def test_4c_quick_launch_is_the_last_card_of_games(self) -> None:
        self.assertEqual(self.page.evaluate("document.getElementById('launch-command')"), None, "not on Home")
        self.open_page("games")
        self.assertTrue(self.page.evaluate("document.querySelector('.page').lastElementChild.matches('.quick-launch')"))
        self.assertTrue(self.page.evaluate("document.querySelector('.quick-launch button').disabled"))
        self.page.evaluate("""(() => {
            const input = document.getElementById('launch-command');
            input.value = 'steam://run/1';
            input.dispatchEvent(new Event('input'));
            document.querySelector('.quick-launch button').click();
        })()""")
        self.page.wait_for("document.getElementById('launch-command').value === '' || "
                           "document.querySelector('.quick-launch .field__hint').textContent !== ''", "the answer")
        self.page.screenshot("4c_quick_launch")
        self.open_page("home")

    def test_7a1_only_the_content_column_scrolls(self) -> None:
        for page in PAGES:
            self.open_page(page)
            # The advanced rows make the settings pages as long as they get.
            self.page.evaluate("document.querySelector('.detail-switch[aria-pressed=\"false\"]')?.click()")
            self.assertEqual(self.page.evaluate(SCROLL_JS)[2], 0, f"{page} scrolls the window itself")
        self.open_page("recording")
        self.page.evaluate("document.querySelector('.detail-switch[aria-pressed=\"true\"]')?.click()")

    def test_7a1b_the_top_bar_stays_one_row_on_every_page(self) -> None:
        tops = {}
        for page in PAGES:
            self.open_page(page)
            words, actions = self.page.evaluate("['.topbar__words', '#shell-actions'].map(s => {"
                                                " const r = document.querySelector(s).getBoundingClientRect();"
                                                " return r.top + r.height / 2; })")
            tops[page] = abs(words - actions)
        self.assertEqual({page: gap for page, gap in tops.items() if gap > 12}, {}, "the controls left the title's row")

    def test_7a2_a_switch_far_down_the_page_does_not_move_it(self) -> None:
        self.open_page("overlay")
        row = "document.querySelector('.setting[data-key=\"Overlay.warn_not_recording\"]')"
        self.page.evaluate(f"{row}.scrollIntoView({{ block: 'center' }})")
        before = self.page.evaluate(SCROLL_JS)
        self.assertTrue(before[1] > 0, "the row is below the fold, or this step proves nothing")
        was = self.page.evaluate(f"{row}.querySelector('.switch__input').checked")
        self.click_node(f"{row}.querySelector('.switch__track')")
        self.page.wait_for(f"{row}.querySelector('.switch__input').checked !== {json.dumps(was)}", "the toggled switch")
        self.page.evaluate("new Promise(done => requestAnimationFrame(() => requestAnimationFrame(done)))")
        self.assertEqual(self.page.evaluate(SCROLL_JS), before, "the click moved the page")
        self.page.evaluate("ce.store.reset('Overlay.warn_not_recording')")
        self.page.wait_for("!ce.store.anyDirty()", "the switch put back")

    def test_7b1_the_search_closes_beside_it_and_on_its_x(self) -> None:
        opened = "document.querySelector('.palette').open"
        self.assertEqual(self.search("")[:2], ["Home", "Games"], "an empty search starts with the pages")
        self.click_node("document.querySelector('.palette__input')")
        self.assertTrue(self.page.evaluate(opened), "a click in the field keeps the search open")
        self.page.screenshot("7b_search")
        self.mouse_click(8, 8)
        self.page.wait_for(f"!{opened}", "the search closed by a press beside it")
        self.page.evaluate("ce.palette.open()")
        self.click_node("document.querySelector('.palette__close')")
        self.page.wait_for(f"!{opened}", "the search closed by its X")

    def test_7b2_the_search_finds_a_game_profile(self) -> None:
        self.open_page("home")
        self.assertIn("Racing Game", self.search("racing"))
        self.assertIn("Racing Game", self.search("racing.exe"), "a profile is found by its program")
        self.choose("Racing Game")
        self.page.wait_for("document.querySelector('.main').dataset.page === 'recording'", "the profile's settings")
        self.assertEqual(self.page.evaluate("document.getElementById('scope-select').value"), "Racing Game")
        # On a page a profile overrides, the search switches the scope in place.
        self.page.evaluate("ce.store.setScope('global')")
        self.open_page("audio")
        self.search("racing")
        self.choose("Racing Game")
        self.assertEqual(self.page.evaluate("document.querySelector('.main').dataset.page"), "audio")
        self.assertEqual(self.page.evaluate("ce.store.scope()"), "Racing Game")
        self.page.evaluate("ce.store.setScope('global')")

    def test_7b3_the_search_names_each_group_once(self) -> None:
        self.search("re")
        groups = self.page.evaluate("[...document.querySelectorAll('.palette__group')].map(n => n.textContent)")
        self.assertTrue(len(groups) > 1, "the query meets more than one group, or this step proves nothing")
        self.assertEqual(len(groups), len(set(groups)), f"a heading repeats: {groups}")
        self.page.evaluate("ce.palette.close()")

    def test_7c_the_palette_focuses_a_row_inside_a_built_view(self) -> None:
        self.open_page("enhancements")
        # The search lists every settings row, including those of the two cards a page module builds; choosing one opens
        # its tab and puts the focus on that row's control.
        for label, card, key, tab in (
                ("Quality preset", ".preset-matrix", "DLSS.dlss_preset_quality", "DLSS and Streamline"),
                ("Special K", ".load-order", "ThirdParty.specialk_dll_path", "Third-party tools")):
            self.search(label)
            self.choose(label)
            self.page.wait_for(
                f"Boolean(document.activeElement && document.activeElement.closest('{card}'))",
                f"the focus on the {label} row")
            self.assertEqual(self.page.evaluate("document.activeElement.closest('.setting').dataset.key"), key,
                             "the search focused the row it named")
            self.page.wait_for("document.activeElement.closest('.setting').classList.contains('pointed-out')",
                               f"the {label} row lit up")
            self.assertEqual(
                self.page.evaluate("document.querySelector('.tabs__tab[aria-selected=\"true\"]').textContent"), tab,
                "the row's tab is the one that opened")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the search's focus")
        self.open_page("home")

    def test_7c2_only_the_used_encoder_shows_its_settings(self) -> None:
        self.open_page("recording")
        cards = ("JSON.stringify(['nvenc', 'amf', 'qsv', 'mf'].filter("
                 "id => !document.querySelector(`[data-card=\"${id}\"]`).hidden))")
        self.page.evaluate("ce.store.set('Video.encoder', 'hevc_amf')")
        self.assertEqual(json.loads(self.page.evaluate(cards)), ["amf"])
        # A searched row that does not apply leads to the setting it waits for instead of nowhere.
        self.search("NVENC.preset")
        self.page.evaluate("document.querySelector('.palette__item').click()")
        self.assertEqual(self.page.evaluate("document.activeElement.closest('.setting').dataset.key"), "Video.encoder")
        self.page.screenshot("7c2_encoder")
        self.page.evaluate("ce.store.set('Video.encoder', 'auto')")
        self.page.wait_for("!ce.store.anyDirty()", "the encoder put back")
        self.open_page("home")

    def test_7c3_the_record_menu_offers_every_other_action(self) -> None:
        self.open_page("audio")
        menu = "document.querySelector('.topbar .record__menu')"
        self.send("recording idle")
        self.send("target off")
        self.page.wait_for("!ce.chrome.status()?.target", "no hooked game")
        self.click_node("document.querySelector('.record__more')")
        self.page.wait_for(f"!{menu}.hidden", "the open menu")
        self.page.screenshot("7c3_menu")
        usable = ("JSON.stringify([...document.querySelectorAll('.record__item:not(:disabled)')].map("
                  "b => b.dataset.action))")
        self.assertEqual(json.loads(self.page.evaluate(usable)), ["screenshot", "replay", "audio"],
                         "without a game the benchmark and the overlay have nothing to act on")
        self.send("target on")
        self.page.wait_for(f"{usable} === '[\"screenshot\",\"replay\",\"audio\",\"benchmark\",\"overlay\"]'",
                           "the game's own actions once one is hooked")
        self.mouse_click(700, 500)
        self.page.wait_for(f"{menu}.hidden", "the menu closed by a press beside it")
        # The keyboard opens, walks and leaves it; the focus goes back to the button that opened it.
        self.page.evaluate("document.querySelector('.record__more').click()")
        self.assertEqual(self.page.evaluate("document.activeElement.dataset.action"), "screenshot")
        for key in ("ArrowUp", "Escape"):
            self.page.evaluate(f"document.activeElement.dispatchEvent(new KeyboardEvent('keydown', "
                               f"{{ key: '{key}', bubbles: true, cancelable: true }}))")
        self.assertTrue(self.page.evaluate(f"{menu}.hidden"))
        self.assertTrue(self.page.evaluate("document.activeElement.classList.contains('record__more')"))
        # An entry does what its hotkey does, from the menu and from the search.
        self.page.evaluate("document.querySelector('.record__more').click()")
        self.page.evaluate("document.querySelector('[data-action=\"replay\"]').click()")
        self.page.wait_for("ce.chrome.status().recording.mode === 'replay_buffer'", "the replay buffer")
        self.assertNotIn("Start the replay buffer", self.search("replay buffer"), "it runs already")
        self.page.evaluate("ce.palette.close()")
        self.send("recording idle")
        self.page.wait_for("ce.chrome.status().recording.state === 'idle'", "the buffer stopped")
        self.assertIn("Take a screenshot", self.search("screenshot"))
        self.page.evaluate("ce.palette.close()")
        self.open_page("home")
