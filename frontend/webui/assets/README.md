<!--
SPDX-License-Identifier: MIT
Copyright (c) 2026 aufkrawall
-->

# Web UI assets

Static browser assets for the loopback UI, served from `/s/<session-prefix>/`. No build-time templating, no
framework, no third-party code: classic scripts loaded with `<script defer>` in the order the page lists them,
sharing the global `window.ce`. Content-hashing of the URLs is a build step's job, which is why every `href`
and `src` here is relative.

## Files

- `index.html` - the shell's static skeleton: sidebar frame, topbar, content mount point, footer, toast and
  banner hosts, and the script order.
- `styles/tokens.css` - both theme token sets (`:root[data-theme="dark"]` and `[data-theme="light"]`), the type
  scale, the 4px spacing grid, radii, motion, and the base element styles including the `:focus-visible` ring.
- `styles/layout.css` - shell geometry: sidebar width and the rail/full switch, the content column, the page
  grid, the breakpoints (220px from 1280px up, 56px rail below) and the 1120px content width.
- `styles/components.css` - cards, telemetry stats, definition rows, buttons, inputs, badges, status dots, the
  replay meter, the health list, the empty state, the banner, the toast and the command palette.
- `styles/settings.css` - the section tabs, the scope switcher, the settings rows and the widget styles they use
  (nine of the ten; the ladder is in `views.css`), the expert disclosures, the apply bar, the review popover and the
  palette's group and hint lines.
- `styles/views.css` - the views beside and inside those cards: the Overlay page's two-column tab and its sticky
  preview pane (frame, backdrops, status line), the DLSS preset grid, the Unreal Engine 5 ladder and the
  third-party load order. Its colours come from `tokens.css`; the px literals that remain are the pane's width, the
  two column breakpoints, the checker's cell, the 1px borders, the 180px grid floor and the 32px rung height.
- `js/load_guard.js` - the first script, not deferred: loads the page again (three times at most) when one of its files did
  not arrive, says so itself when the retries are used up and no module of the page is left to word it, and keeps the
  reason for the log. `ce.loadGuard`.
- `js/dom.js` - the only place nodes are created (`ce.dom.el`/`append`/`clear`/`set`) and every readout
  formatter (`ce.format`), which answers an em dash for anything absent.
- `js/icons.js` - inline SVG icon set, 16px, 1.5px stroke, `currentColor`, built with `createElementNS`;
  `ce.icons.create(name)`.
- `js/api.js` - routes, CSRF bootstrap, error normalization (never throws) and the event transport chain;
  `ce.api`.
- `js/sse_worker.js` - `SharedWorker` entry point: one `EventSource`, fanned out to every page port and
  republished on a `BroadcastChannel`. Inert if it is ever loaded as a page script.
- `js/home.js` - the Home page: recording hero with its live strip, hooked game, setup health, recent captures.
  `ce.home.mount(host)` returns `{ destroy }`.
- `js/toasts.js` - the short lines at the bottom right; a failure stays until it is closed.
- `js/thumbnails.js` - the pictures of the Library's and Home's tiles: one request at a time, visible tiles first.
- `js/library_grid.js` - the Library's filter row, day sections and tiles: a new listing changes only the tiles that
  differ, and tiles are built as a person scrolls. `js/library_item.js` words one record of the listing (no DOM).
- `js/library_viewer.js` - a screenshot over the whole window, with the other ones a key away.
- `js/benchmarks_panels.js` - the Benchmarks page's tables and its chart; `js/benchmarks.js` decides what they show.
- `images/icon.svg` - the browser tab's icon.
- `js/sensor_times.js` - the Overlay page's Sensor read times card. `ce.sensorTimes.lines` words its rows (no DOM).
- `js/quick_launch.js` - the Games page's last card: starts a program once, without a profile.
- `js/store.js` - the editor's state: the layout document, the schema, the snapshot, the draft of each scope, the
  deferred live preview, the diagnostics of a refusal and the apply. `ce.store`.
- `js/platform_setup.js` - autostart, administrator privileges, the elevation service and the PawnIO driver: rows that act
  at once and read Windows again afterwards, shown by the `platform_setup` card and the first-run wizard.
  `ce.platformSetup`.
- `js/store_import.js` - importing a settings document into that store: the preview, its confirmation, the way back.
- `js/pending_changes.js` - the unsaved edits of every scope as the one thing the apply bar shows, saves and discards.
- `js/audio_routing_model.js`, `js/audio_cards.js` - the Audio page's rules (no DOM) and its cards: each game's own
  audio, what ends up on each track, and further devices. `js/track_picker.js` is the control all of them use.
- `js/audio_devices.js` - which connected device a setting means and what a device picker offers, by the recorder's own
  rules (no DOM). `js/devices.js` holds the list of devices and tells the rows when it changed. `ce.audioDevices`.
- `js/audio_levels.js` - the Audio page's connected devices with live levels, what is recorded of each, and the microphone
  test. `ce.audioLevels.lines` is the rule behind every line (no DOM).
- `js/value_formats.js` - how a stored text reads in a field, what may be typed there and the sentence for what the
  runtime would not understand (no DOM). `ce.valueFormats`.
- `js/rows.js` - the thirteen row widgets (segmented, toggle, select, number with a unit, slider, choice - words with a
  field for a value of its own -, text, path, hotkey, list, matrix, ladder, tracks) and their wording rules. `ce.rows.create` returns `{ node, update, focus }`.
- `js/row_binding.js` - one live row: the widget from `js/rows.js` plus the state it shows (the value the scope
  resolves, what it inherits, whether it is unsaved, what the runtime refused, whether `depends_on` applies), so a
  card this file renders and a card a page module builds behave the same. `ce.rowBinding.mount`.
- `js/card_sources.js` - the registry of view card sources a layout may name: `overlay_preview` for the pane, and
  the two that lay their own rows out, `dlss_matrix` and `third_party_list`. A view module registers a factory here
  and the settings view asks, so a new view card adds a module rather than a branch. The three older sources,
  `prefs`, `file` and `backup`, are branches of `js/settings_view.js` and are not in this registry; `prefs` renders
  the shell's own card. `ce.cards`.
- `js/settings_view.js` - the settings pages: a layout page, its section tabs, the scope switcher, the cards, the
  expert disclosures with their changed count and the diagnostics on their rows. `ce.settingsView.mount`.
- `js/overlay_preview.js` - the Overlay page's sticky preview pane: the two switchers, the debounced request that
  carries the scope's pending `[Overlay]` values as a `draft`, the BGRA-to-RGBA swap before `putImageData`, and the
  three CSS backdrops plus one screenshot the browser reads from the user's own file.
- `js/enhancements_views.js` - the two Enhancements views: the DLSS presets as one grid per family and the
  third-party tools as one numbered load list, both over the rows the layout names and neither knowing a key.
- `js/apply_bar.js` - the sticky apply bar, `Ctrl+S`, the review popover of what applying would change, and the
  409 banner that asks whether to reload or to keep the page's edits. `ce.applyBar`.
- `js/palette.js` - the `Ctrl+K` command palette and the source registry every page registers into.
  `ce.palette`.
- `layout/settings_layout.json` - where every settings key appears: pages, tabs, cards and rows, plus the keys the
  pages deliberately do not show. `frontend/webui/webui_layout.h` validates it for the server and
  `tests/test_webui_settings_layout.cpp` checks it against the settings schema.
- `js/boot.js` - theme before first paint, sidebar, navigation, page mounting, the connection footer,
  banners and the `Ctrl+K` command palette; `ce.shell`.
- `README.md` - this page.

## The no-markup rule

Invariant 6 of the plan: no `innerHTML`, `outerHTML`, `insertAdjacentHTML`, `document.write`, `eval`,
`new Function`, inline event handler attributes, `javascript:` URLs, external URLs or CDN references. Every
node is built with `createElement`/`createElementNS`, and every string is written through `textContent`
(`ce.dom.set` is the funnel, `ce.format.text` adds the em dash). Styles come from CSS classes, or from
`element.style` for values that are data - currently only the `--fill` custom property of the replay meter.

The page renders under `default-src 'self'; img-src 'self' data: blob:; media-src 'self' blob:;
object-src 'none'; base-uri 'none'; form-action 'self'; frame-ancestors 'none'`: no inline `<style>`, no inline
`<script>`, no `<base>`, no network font and no network image. The one absolute URL in the JS is the SVG
namespace in `js/icons.js`, an identifier the parser resolves internally and never fetches.

## Where the JSON comes from

Every payload is defined by a route or an event of the local server, all relative to the page directory
(`/s/<prefix>/`):

- `GET api/v1/session` gives the CSRF token that every mutating request echoes in `X-CE-CSRF`.
- `GET api/v1/status` carries `state`, `recording` (`state`, `mode`, `elapsedMs`, `bytes`, `bitrateKbps`,
  `droppedFrames`, `repeatedFrames`, `replayFillPermille`, `path`), `output` (`folder`, `freeBytes`),
  `finalizing`, `repair` (`none`, `waiting`, `running`: an interrupted recording), `revision`, `target` (`pid`, `process`, `profile`, `graphicsApi`, `frameGeneration`,
  `frameGenerationFactor`, `fps`, `injected`, `overlayVisible`, `benchmarkActive`) and `health` (`id`, `ok`,
  `label`). Every reading (`elapsedMs` through `replayFillPermille`, `freeBytes`) is `null` when the runtime did
  not measure it, and the page shows an em dash for it. The named `status` event repeats the same object, so
  `js/home.js` renders both through one function.
- `POST api/v1/commands/...` answers `{"request": <n>}`; a refusal is
  `{"error": "<code>", "message": "<sentence>"}` with a non-2xx status, and that sentence is what the banner and
  the toasts show.
- `GET`/`PUT api/v1/prefs` carries `theme`, `sidebar` and `lastPage`. `PUT` sends only the keys that changed.
- `events` is an `EventSource` with the named events `status`, `toast`, `settings`, `agent` and `recording`.
  `js/api.js` and `js/sse_worker.js` both list those names; keep the two lists identical.

## The settings layout

`layout/settings_layout.json` is one document with two halves: the pages, tabs, cards and rows a person sees, and a
`hidden` array naming the keys the pages deliberately do not show, with the reason. A row names its key
(`Overlay.position`), its tier (`basic` or `expert`, the latter behind the card's disclosure), its widget and its
own words; `value_labels` maps a stored value to the friendly text a select or segmented control shows, and `unit`
is the suffix a number row displays. A row that only applies for some values of another key says so with
`depends_on`: `values` lists the ones that show it, `except` the ones that hide it, and a condition the schema states
for the row has to hold as well. Its `omit` also keeps a word out of the list while that key has one value (the
bit-depth row offers no 32-bit for ALAC, which records 24) and carries the sentence a settings file that already holds
the word gets instead. `load_note` is what the setting costs the graphics card: its `text` stands under the row while
the value is none of the note's `off`. A card may instead carry `source`: `prefs` is the theme and sidebar card the
shell builds (they are page preferences, not settings-file keys), `file` is the settings-file card, `backup` is the
export and import card, and `overlay_preview` is the Overlay page's pane, which names no key either. The other two,
`dlss_matrix` and `third_party_list`, name the rows they present and lay them out as a grid and as a numbered load
list; the Unreal Engine 5 ladder needs no source, because it is the `ladder` widget on one row. Those three view
sources are registered in `js/card_sources.js`; `prefs`, `file` and `backup` are built by `js/settings_view.js`
itself. `frontend/webui/webui_layout.h` refuses a document that names any other source.

The document is content-hashed like every other asset, so `js/store.js` names it by its authored path and
`tools/build/pack_webui_assets.py` rewrites that string to the hashed name; `LoadSettingsLayout` on the server
matches the name's stem, so neither side knows the hash.

## Event transport

One stream per origin, in this order, with exactly one active path per page:

1. A `SharedWorker` port - the worker opens the single `EventSource` and posts every message to each page.
2. `BroadcastChannel('ce-webui-events')` - used when the port never answers; the page asks with `{t:'hello'}`
   and accepts a state or event message from whichever tab hosts a worker.
3. A plain `EventSource` owned by this tab - the documented path for browsers without `SharedWorker` and for a
   page opened from the filesystem, where the worker script cannot load at all.

Two bounded timers guard the two failures the page cannot observe otherwise (1200 ms each). A transport that
cannot start reports the connection state instead of throwing: `Live`, `Reconnecting`, or the closed-page
message in the footer.
