"""Browser steps for the Games page, the Add game dialog and a game's own settings pages.

A mixin for ``tools/tests/test_webui_e2e.py``'s browser class, like ``webui_settings_steps.py``. The fixture's runtime
(``tests/webui_games_browser_fixture.h``) keeps the profiles an add, a capture switch and a removal write, so every step
reads both what the page sent (``change``) and what it shows afterwards.

What it pins: injection is never turned on without a question and never preselected when a game is added, one at a time
or several ticked together; the two facts of a game are saved from its line at once; a program is chosen as a file, with
the game's own program offered beside it; and a game without injection has everything only the in-game DLL reads grayed
out and unreachable.
"""

from __future__ import annotations

import json
from typing import Any

try:  # the self-test runner imports these modules as `tools.tests.<name>`
    from tools.tests.webui_cdp import STEP_TIMEOUT_S, wait_until
except ModuleNotFoundError:  # a direct run puts this file's own directory on sys.path instead
    from webui_cdp import STEP_TIMEOUT_S, wait_until  # type: ignore[no-redef]

ROWS_JS = ("[...document.querySelectorAll('.games__view:not([hidden]) .games__list .games__row')]"
           ".map(row => row.querySelector('.games__name').textContent)")
# The last open dialog's button by its text.
SHEET_BUTTON_JS = "(text => [...document.querySelectorAll('.sheet[open] button')].find(b => b.textContent === text))"


class GamesPageSteps:
    """Browser steps. Mixed into the class that owns the page and the fixture; deliberately not a TestCase, so
    unittest's loader does not run them a second time with no page (see LibraryPageSteps)."""

    page: Any
    send: Any
    assertTrue: Any
    assertFalse: Any
    assertEqual: Any
    assertIn: Any

    def _sheet(self, text: str) -> None:
        self.page.wait_for(f"Boolean({SHEET_BUTTON_JS}({json.dumps(text)}))", f"the dialog's {text!r} button")
        self.page.evaluate(f"{SHEET_BUTTON_JS}({json.dumps(text)}).click()")

    def _view(self, name: str) -> None:
        self.page.evaluate(f"document.querySelector('[data-view={name}]').click()")

    def _add_button(self, game: str) -> str:
        return (f"[...document.querySelectorAll('.games__row--find')].find(row => "
                f"row.querySelector('.games__name').textContent === {json.dumps(game)}).querySelector('button')")

    def _pick(self, game: str) -> str:
        return (f"[...document.querySelectorAll('.games__row--find')].find(row => "
                f"row.querySelector('.games__name').textContent === {json.dumps(game)}).querySelector('.games__pick')")

    def _sheet_open(self, text: str) -> None:
        button = (f"[...document.querySelectorAll('.games__view:not([hidden]) .games__selection button')]"
                  f".find(b => b.textContent === {json.dumps(text)})")
        self.page.evaluate(button + ".click()")
        self.page.wait_for("Boolean(document.querySelector('.sheet[open] .choice'))", "the dialog")

    def _change(self, expected: str) -> None:
        wait_until(lambda: self.send("change") == "OK change " + expected, STEP_TIMEOUT_S, f"the change {expected}")

    def _toast(self, text: str) -> None:
        self.page.wait_for("[...document.querySelectorAll('.toast')].some(t => "
                           f"t.textContent === {json.dumps(text)})", f"the toast {text!r}")

    def test_8e1_a_game_s_line_changes_injection_and_capture_at_once(self) -> None:
        self.page.evaluate("location.hash = '#games'")
        self.page.wait_for(f"({ROWS_JS}).length === 1", "the one game that is set up")
        self.assertEqual(self.page.evaluate("document.querySelector('[data-view=mine]').textContent"), "My games (1)")
        row = "document.querySelector('[data-game=\"Racing Game\"]')"
        switch = row + ".querySelector('.switch__input')"
        method = row + ".querySelector('select')"
        self.assertTrue(self.page.evaluate(switch + ".checked"))
        self.assertEqual(self.page.evaluate(method + ".value"), "inject")
        self.assertIn("ban your account", self.page.evaluate(
            "document.querySelector('.games__view:not([hidden]) .inject-warning').textContent"))

        # Off needs no question, and the in-game hook goes with it.
        self.page.evaluate(switch + ".click()")
        self._change("Racing Game 2 video_capture=dxgi_dup;dll_injection=never")
        self.page.wait_for(f"!{switch}.disabled && !{switch}.checked && {method}.value === 'dxgi_dup'",
                           "the line shows what was saved")
        self.assertTrue(self.page.evaluate(
            method + ".querySelector('[value=inject]').disabled"), "the hook cannot be chosen without injection")
        self.page.evaluate(f"(s => {{ s.value = 'none'; s.dispatchEvent(new Event('change')); }})({method})")
        self._change("Racing Game 2 video_capture=none;dll_injection=never")
        self.page.wait_for(f"!{switch}.disabled", "the line unlocked")

        # On asks first, and Cancel means nothing happened.
        self.page.evaluate(switch + ".click()")
        self.page.wait_for("Boolean(document.querySelector('.sheet[open] .inject-warning'))", "the question")
        self.page.screenshot("8e_injection_question")
        self._sheet("Cancel")
        self.assertFalse(self.page.evaluate(switch + ".checked"))
        self.assertEqual(self.send("change"), "OK change Racing Game 2 video_capture=none;dll_injection=never")
        self.page.evaluate(switch + ".click()")
        self._sheet("Turn injection on")
        self._change("Racing Game 2 video_capture=inject;dll_injection=always")
        self.page.wait_for(f"!{switch}.disabled && {switch}.checked", "injection is on")
        self.assertFalse(self.page.evaluate("ce.store.anyDirty()"), "the line saves by itself")
        self.assertFalse(self.page.evaluate("Boolean(document.querySelector('.record-warning'))"),
                         "the duplicate warning switches live only on the Overlay settings page")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the Games page")

    def test_8e2_found_games_are_added_with_an_explicit_choice(self) -> None:
        self._view("find")
        self.page.wait_for(f"({ROWS_JS}).length === 4", "the installed games")
        self.assertIn("not added automatically", self.page.evaluate(
            "document.querySelector('.games__view:not([hidden]) .games__notice').textContent"))
        self.assertEqual(self.page.evaluate(ROWS_JS), ["Other Game", "Puzzle Game", "Racing Game", "Scripted Game"],
                         "sorted by name")
        self.page.screenshot("8e_find")
        self.assertTrue(self.page.evaluate(self._add_button("Racing Game") + ".disabled"), "it is set up already")
        sort = "document.querySelector('.games__view:not([hidden]) .games__toolbar select')"
        self.page.evaluate(f"(s => {{ s.value = 'new'; s.dispatchEvent(new Event('change')); }})({sort})")
        self.assertEqual(self.page.evaluate(ROWS_JS), ["Other Game", "Puzzle Game", "Scripted Game", "Racing Game"])
        self.page.evaluate("(f => { f.value = 'epic'; f.dispatchEvent(new Event('input')); })"
                           "(document.querySelector('.games__view:not([hidden]) .games__filter'))")
        self.assertEqual(self.page.evaluate(ROWS_JS), ["Other Game"], "the filter reads the store as well")

        self.page.evaluate(self._add_button("Other Game") + ".click()")
        self.page.wait_for("Boolean(document.querySelector('.sheet[open] .choice'))", "the Add game dialog")
        self.assertEqual(self.page.evaluate("document.getElementById('game-program').value"),
                         "C:\\Games\\Other Game\\other.exe")
        self.assertEqual(self.page.evaluate("document.querySelectorAll('.choice__input:checked').length"), 0,
                         "nothing is preselected")
        self.assertTrue(self.page.evaluate(f"{SHEET_BUTTON_JS}('Add game').disabled"), "no choice, no add")
        self.page.screenshot("8e_add")
        self.page.evaluate("document.querySelector('.choice--without input').click()")
        self.assertEqual(self.page.evaluate("document.getElementById('game-capture').value"), "dxgi_dup")
        self._sheet("Add game")
        self._toast("Added Other Game.")
        self._change("Other Game 4 process=other.exe;launch=com.epicgames.launcher://apps/other;"
                     "video_capture=dxgi_dup;dll_injection=never")
        self.page.wait_for(self._add_button("Other Game") + ".disabled", "the row says Added")
        self.page.evaluate("(f => { f.value = ''; f.dispatchEvent(new Event('input')); })"
                           "(document.querySelector('.games__view:not([hidden]) .games__filter'))")

    def test_8e2b_ticked_games_are_added_together_with_one_choice(self) -> None:
        self._view("find")
        bar = "document.querySelector('.games__view:not([hidden]) .games__selection')"
        every = bar + ".querySelector('.games__pick')"
        self.page.wait_for(f"!{bar}.hidden", "the selection bar")
        self.assertEqual(self.page.evaluate(bar + ".querySelector('.games__chosen').textContent"),
                         "Tick games to add several at once.")
        self.assertTrue(self.page.evaluate(self._pick("Racing Game") + ".disabled"), "a game that is set up has no box")

        # The box above the list ticks every game not set up yet; one box takes a game back out.
        self.page.evaluate(every + ".click()")
        self.assertEqual(self.page.evaluate(bar + ".querySelector('.games__chosen').textContent"), "2 chosen")
        self.page.evaluate(self._pick("Scripted Game") + ".click()")
        self.assertTrue(self.page.evaluate(every + ".indeterminate"), "some, not all")
        self.page.evaluate(self._pick("Scripted Game") + ".click()")
        self.assertTrue(self.page.evaluate(every + ".checked"))
        self.page.screenshot("8e_find_ticked")

        self._sheet_open("Add 2 games")
        self.assertEqual(self.page.evaluate("[...document.querySelectorAll('.sheet[open] .sheet__games li')]"
                                            ".map(li => li.textContent)"), ["Puzzle Game", "Scripted Game"],
                         "as the list shows them")
        self.assertEqual(self.page.evaluate("document.querySelectorAll('.choice__input:checked').length"), 0,
                         "nothing is preselected for several games either")
        self.assertTrue(self.page.evaluate(f"{SHEET_BUTTON_JS}('Add 2 games').disabled"), "no choice, no add")
        self.page.evaluate("document.querySelector('.sheet[open] .choice--with input').click()")
        self.assertEqual(self.page.evaluate("document.getElementById('game-capture').value"), "inject")
        self.page.screenshot("8e_add_many")
        self._sheet("Add 2 games")
        self._toast("Added 2 games.")
        self._change("Puzzle Game 4 process=puzzle.exe;launch=uplay://launch/635/0;"
                     "video_capture=inject;dll_injection=always | "
                     'Scripted Game 4 process=game.exe;launch="C:\\Games\\Scripted Game\\game.exe";'
                     "video_capture=inject;dll_injection=always")
        both = f"{self._add_button('Puzzle Game')}.disabled && {self._add_button('Scripted Game')}.disabled"
        self.page.wait_for(both, "both rows say Added")
        self.page.wait_for(bar + ".hidden", "nothing is left to tick")

        # Back to the games the later steps expect.
        self._view("mine")
        for game in ("Scripted Game", "Puzzle Game"):
            button = f"[...document.querySelectorAll('[data-game={json.dumps(game)}] .games__actions button')].pop()"
            self.page.wait_for(f"Boolean({button})", f"the line of {game}")
            self.page.evaluate(button + ".click()")
            self.page.evaluate(button + ".click()")
            self._toast(f"Removed {game}.")
        self.page.wait_for(f"({ROWS_JS}).length === 2", "the two games added one at a time")
        self._view("find")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the Games page")

    def test_8e3_a_program_is_chosen_as_a_file(self) -> None:
        self.page.evaluate("document.querySelector('.games__head .button--primary').click()")
        self._sheet("Browse")
        self.page.wait_for("document.getElementById('game-program').value !== ''", "the chosen program")
        self.assertEqual(self.page.evaluate("document.getElementById('game-program').value"),
                         "C:\\Games\\Chosen Game\\start.exe", "the choice itself, not a guess")
        self.assertEqual(self.page.evaluate("document.getElementById('game-name').value"), "Chosen Game")
        self.page.evaluate("document.querySelector('.choice--with input').click()")
        self.assertTrue(self.page.evaluate(
            "document.querySelector('.sheet[open] .inject-warning').offsetParent !== null"))
        self.assertEqual(self.page.evaluate("document.getElementById('game-capture').value"), "inject")
        self.page.screenshot("8e_add_program")
        self._sheet("Use chosen.exe")
        self._sheet("Add game")
        self._toast("Added Chosen Game.")
        self._change('Chosen Game 4 process=chosen.exe;launch="C:\\Games\\Chosen Game\\bin\\chosen.exe";'
                     "video_capture=inject;dll_injection=always")

    def test_8e4_recent_and_running_games_can_be_added(self) -> None:
        self.page.evaluate("document.querySelector('[data-tab=recent]').click()")
        self.page.wait_for(f"({ROWS_JS}).includes('Recent.exe')", "the runtime's recently hooked game")
        self.page.evaluate(self._add_button("Recent.exe") + ".click()")
        self.page.wait_for("document.getElementById('game-name')?.value === 'Recent'", "the dialog for it")
        self.assertEqual(self.page.evaluate("document.getElementById('game-program').value"), "Recent.exe")
        self._sheet("Cancel")
        self.page.evaluate("document.querySelector('[data-tab=running]').click()")
        self.page.wait_for(f"({ROWS_JS}).includes('Running Game')", "the agent's running programs")
        self.page.screenshot("8e_running")
        self.page.evaluate("document.querySelector('[data-tab=installed]').click()")

        # The four games set up by now, and back to the one the other steps expect.
        self._view("mine")
        self.page.wait_for(f"({ROWS_JS}).length === 3", "every added game")
        self.page.screenshot("8e_mine")
        # A narrow window gives a game's controls a second line instead of pushing them out of the card.
        self.page.resize(900, 1000)
        try:
            self.page.screenshot("8e_mine_narrow")
            self.assertFalse(self.page.evaluate(
                "(c => c.scrollWidth > c.clientWidth)(document.querySelector('.content'))"), "nothing sticks out")
        finally:
            self.page.resize(1600, 1000)
        sort = "document.querySelector('.games__view:not([hidden]) .games__toolbar select')"
        self.page.evaluate(f"(s => {{ s.value = 'added'; s.dispatchEvent(new Event('change')); }})({sort})")
        self.assertEqual(self.page.evaluate(ROWS_JS), ["Chosen Game", "Other Game", "Racing Game"], "newest first")
        self.page.evaluate(f"(s => {{ s.value = 'capture'; s.dispatchEvent(new Event('change')); }})({sort})")
        self.assertEqual(self.page.evaluate(ROWS_JS), ["Chosen Game", "Racing Game", "Other Game"], "the hook first")
        for game in ("Chosen Game", "Other Game"):
            button = f"[...document.querySelectorAll('[data-game={json.dumps(game)}] .games__actions button')].pop()"
            self.page.evaluate(button + ".click()")
            self.assertEqual(self.page.evaluate(button + ".textContent"), "Confirm", "one press removes nothing")
            self.page.evaluate(button + ".click()")
            self._toast(f"Removed {game}.")
        self.page.wait_for(f"({ROWS_JS}).length === 1", "the one game again")
        # The choices of the page are kept, for this tab and the next one.
        self.assertEqual(self.page.evaluate("ce.shell.pref('gamesSort')"), "capture")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the Games page")

    def test_8e5_profile_can_be_edited_and_added_with_full_path(self) -> None:
        self.page.evaluate("location.hash = '#games'")
        self._view("mine")
        self.page.wait_for("Boolean(document.querySelector('[data-game=\"Racing Game\"]'))", "the Racing Game row")
        edit_btn = ("[...document.querySelectorAll('[data-game=\"Racing Game\"] .games__actions button')]"
                    ".find(b => b.textContent === 'Edit')")
        self.page.evaluate(edit_btn + ".click()")
        self.page.wait_for("Boolean(document.getElementById('game-edit-name'))", "the Edit game profile dialog")
        self.assertEqual(self.page.evaluate("document.getElementById('game-edit-name').value"), "Racing Game")
        self.assertEqual(self.page.evaluate("document.getElementById('game-edit-process').value"), "racing.exe")
        self.page.evaluate("(n => { n.value = 'Racing Renamed'; n.dispatchEvent(new Event('input')); })"
                           "(document.getElementById('game-edit-name'))")
        self.page.evaluate("(p => { p.value = 'Racing\\\\racing.exe'; p.dispatchEvent(new Event('input')); })"
                           "(document.getElementById('game-edit-process'))")
        self._sheet("Save changes")
        self._toast("Updated Racing Renamed.")
        self.page.wait_for("Boolean(document.querySelector('[data-game=\"Racing Renamed\"]'))", "renamed row")
        self.assertIn("Racing\\racing.exe", self.page.evaluate(
            "document.querySelector('[data-game=\"Racing Renamed\"] .games__meta').textContent"))

        # Restore original name and selector so later tests find Racing Game unchanged.
        edit_back = ("[...document.querySelectorAll('[data-game=\"Racing Renamed\"] .games__actions button')]"
                     ".find(b => b.textContent === 'Edit')")
        self.page.evaluate(edit_back + ".click()")
        self.page.wait_for("Boolean(document.getElementById('game-edit-name'))", "the Edit dialog again")
        self.page.evaluate("(n => { n.value = 'Racing Game'; n.dispatchEvent(new Event('input')); })"
                           "(document.getElementById('game-edit-name'))")
        self.page.evaluate("(p => { p.value = 'racing.exe'; p.dispatchEvent(new Event('input')); })"
                           "(document.getElementById('game-edit-process'))")
        self._sheet("Save changes")
        self._toast("Updated Racing Game.")
        self.page.wait_for("Boolean(document.querySelector('[data-game=\"Racing Game\"]'))", "restored row")

        # Add a game using the full-path matching checkbox, then remove it cleanly.
        self._view("find")
        self.page.wait_for(f"({ROWS_JS}).includes('Scripted Game')", "Scripted Game in Find games")
        self.page.evaluate(self._add_button("Scripted Game") + ".click()")
        self.page.wait_for("Boolean(document.getElementById('game-match-path'))", "full-path checkbox")
        self.page.evaluate("document.getElementById('game-match-path').click()")
        self.page.evaluate("document.querySelector('.choice--without input').click()")
        self._sheet("Add game")
        self._toast("Added Scripted Game.")
        self._change('Scripted Game 4 process=C:\\Games\\Scripted Game\\game.exe;'
                     'launch="C:\\Games\\Scripted Game\\game.exe";video_capture=dxgi_dup;dll_injection=never')
        self._view("mine")
        rm = "[...document.querySelectorAll('[data-game=\"Scripted Game\"] .games__actions button')].pop()"
        self.page.wait_for(f"Boolean({rm})", "Scripted Game row")
        self.page.evaluate(rm + ".click()")
        self.page.evaluate(rm + ".click()")
        self._toast("Removed Scripted Game.")
        self.page.wait_for(f"({ROWS_JS}).length === 1", "back to the one game")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error after profile edit")

    def test_8j_a_game_without_injection_has_its_settings_grayed_out(self) -> None:
        self.page.evaluate("ce.store.setScope('Racing Game'); location.hash = '#overlay'")
        self.page.wait_for("Boolean(document.querySelector('.this-game'))", "the card of the game")
        switch = "document.querySelector('.this-game .switch__input')"
        card = "document.querySelector('[data-card=overlay]')"
        self.assertTrue(self.page.evaluate(switch + ".checked"))
        self.assertFalse(self.page.evaluate(card + ".inert"))
        self.page.screenshot("8j_injected")
        try:
            self.page.evaluate(switch + ".click()")
            self.page.wait_for(card + ".inert", "the overlay's settings went with the injection")
            self.assertTrue(self.page.evaluate("document.querySelector('[data-card=preview]').inert"),
                            "and the preview beside them")
            self.page.wait_for("document.querySelector('.applybar').textContent.includes('2 unsaved changes')",
                               "the card edits the page's draft")
            self.page.screenshot("8j_grayed_out")
            # A card that only has some of them keeps the rest, and what needs no injection stays.
            self.page.evaluate("location.hash = '#recording'")
            self.page.wait_for("Boolean(document.querySelector('[data-card=benchmark]'))", "the Recording page")
            self.assertTrue(self.page.evaluate("document.querySelector('[data-card=benchmark]').inert"))
            self.assertFalse(self.page.evaluate("document.querySelector('[data-card=video]').inert"))
            self.assertFalse(self.page.evaluate(
                "document.querySelector('[data-key=\"Capture.capture_method\"]').offsetParent !== null"),
                "the game's own capture method is the only one on the page")
            self.page.screenshot("8j_recording")
        finally:
            self.page.evaluate("ce.store.resetAll(); ce.store.setScope('global')")
        self.page.wait_for("document.querySelector('.this-game') === null", "the global settings have no game card")
        self.assertFalse(self.page.evaluate("Boolean(document.querySelector('.card--off, .setting--off'))"),
                         "the global settings are never grayed out")
        self.assertEqual(self.page.evaluate("window.__ceErrors"), [], "no script error on the settings pages")

    def test_8j2_the_record_button_and_its_menu_are_one_control_on_every_page(self) -> None:
        # Both halves meet in a straight edge with the same height; the rounded corners are the outer ones only.
        self.page.evaluate("location.hash = '#library'")
        self.page.wait_for("document.querySelector('.main').dataset.page === 'library'", "a page other than Home")
        halves = self.page.evaluate("""(() => {
            const half = node => { const box = node.getBoundingClientRect(); const css = getComputedStyle(node);
                return {left: box.left, right: box.right, height: box.height, width: box.width,
                        inner: [css.borderTopRightRadius, css.borderTopLeftRadius]}; };
            const [main, more] = document.querySelectorAll('.topbar .record > button');
            return {main: half(main), more: half(more)};
        })()""")
        self.assertEqual(halves["main"]["inner"][0], "0px")
        self.assertEqual(halves["more"]["inner"][1], "0px")
        self.assertEqual(halves["main"]["right"], halves["more"]["left"], "no gap between the halves")
        self.assertEqual(halves["main"]["height"], halves["more"]["height"])
        self.assertTrue(halves["more"]["width"] <= 36, f"the arrow is {halves['more']['width']} px wide")
        self.page.evaluate("document.querySelector('.topbar .record__more').click()")
        self.page.wait_for("document.querySelector('.topbar .record__menu').getAnimations().every("
                           "a => a.playState === 'finished')", "the open menu")
        self.page.screenshot("8j_record_menu")
        self.page.evaluate("document.querySelector('.topbar .record__more').click()")
