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
- `js/dom.js` - the only place nodes are created (`ce.dom.el`/`append`/`clear`/`set`) and every readout
  formatter (`ce.format`), which answers an em dash for anything absent.
- `js/icons.js` - inline SVG icon set, 16px, 1.5px stroke, `currentColor`, built with `createElementNS`;
  `ce.icons.create(name)`.
- `js/api.js` - routes, CSRF bootstrap, error normalization (never throws) and the event transport chain;
  `ce.api`.
- `js/sse_worker.js` - `SharedWorker` entry point: one `EventSource`, fanned out to every page port and
  republished on a `BroadcastChannel`. Inert if it is ever loaded as a page script.
- `js/home.js` - the Home page: recording hero, hooked game, quick launch, setup health.
  `ce.home.mount(host)` returns `{ destroy }`.
- `js/boot.js` - theme before first paint, sidebar, navigation, page mounting, the connection footer, toasts,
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
  `finalizing`, `revision`, `target` (`pid`, `process`, `profile`, `graphicsApi`, `frameGeneration`,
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
