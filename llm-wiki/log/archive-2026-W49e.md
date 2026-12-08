# llm-wiki Log - Archive 2026-W49e

### 2026-12-05 - Web UI 1C item 7: the installed-game scan over the four parsers

- The scan is `frontend/agent/discovery_scan.{h,cpp}`: seven readers (`discovery_sources.cpp` for Steam, Epic,
  Battle.net and Xbox; `discovery_sources_registry.cpp` for Ubisoft, EA and GOG) hand back a display name, a folder
  and the executable their own metadata names, and `ChooseGameExecutable` (`discovery_exe.cpp`) picks the file with
  the plan's order - manifest name, `*-Win64-Shipping.exe`, `*_x64.exe` under `Support64`, largest PE. Every manifest
  goes through the item 6 parsers and the same 2 MiB cap.
- `discovery_budget.{h,cpp}` is the bound the whole pass stays inside: 512 files, 1024 directories, 32768 entries,
  depth 3 below an install folder and 5000 ms, plus the cancel/parent-exit probe. The bound is checked before every
  read, listing and entry, and `LimitReason` names which one ended the pass so the summary line can say it.
- The executable walk never follows a reparse point - the Win32 listing reports the attribute and
  `Win32DiscoveryAccess::ListDirectory` refuses a link as the first folder as well - and it does not descend into
  `unins*`, `*redist*`, `crash*` or `dxsetup*` folders. `tests/test_discovery_exe.cpp` builds real junctions to pin
  both.
- `discovery_markers.{h,cpp}` is the named list: vendor file and folder names only (Easy Anti-Cheat, BattlEye,
  nProtect GameGuard, PunkBuster, XIGNCODE3), matched exactly and without case, never as a substring. A match yields
  `Safe` - `video_capture=wgc`/`dxgi_dup` with `dll_injection=never` - and a reason naming the file, with the
  sentence's own limit written into it ("the component is installed, not that the game uses it"). A game without a
  marker gets no suggestion, which is not a claim that it is unprotected.
- Lines: `[WebUI.Discovery] steam: found 3, skipped 2 (1 metadata refused, 1 no executable), 12 ms`, one per
  launcher, plus a summary with the counters and the stop reason. `discovery_scan.h` also gained a section in
  `llm-wiki/webui.md` and a `[WebUI.Discovery]` row in its diagnostics table.
- The cache is `DiscoveryCache`: `Refresh(false)` answers the last result, `Refresh(true)` - the page's rescan -
  walks again, and a stopped pass is cached so a redraw cannot restart it by itself.
- Tests: `tests/test_discovery_exe.cpp`, `tests/test_discovery_scan.cpp`, `tests/test_discovery_markers.cpp`, over
  `tests/discovery_test_access.h`, which maps `C:\...` into a scrub directory and scripts the registry, so no test
  writes a real key.
- Not in this unit: no `discover_games` body. Its row carries one root string and one path per string, which cannot
  carry a display name and a selector; widening it and wiring the route is the unit after this one. Nothing was
  built, run or linted; the owed gate is `python build.py --incremental --run-tests --skip-updates --concise`.

### 2026-12-05 - Slice 1D item 3: the overlay preview paints, and a draft is a list of pending values

- `ce_overlay_render_preview` no longer answers `CE_E_UNSUPPORTED`. It resolves the runtime's published settings
  (`SettingsReader::Current()`) and hands `AppConfig::overlay` to `runtime/core/overlay_preview.cpp`, which writes the
  `ce_image_t` the header documents: the canvas is the game extent clamped per edge to `kOverlayPreviewMaxEdge` (4096,
  so the worst case is 64 MiB of caller buffer), `stride` is width * 4 rounded up to 16, and a NULL `pixels` answers
  `needed` before an atlas exists or a pixel is drawn.
- The renderer builds its own `CustomOverlay::Renderer`, font atlas and `CpuRasterBackend` per call (caller thread,
  nothing shared), paints `overlay_panel`'s scene through `overlay_panel::DrawScene` and `DrawFrameTimeGraph`, rasterizes
  with `overlay_cpu_raster::Rasterize`, and un-premultiplies into straight-alpha BGRA - `ce_image_t` promises straight
  alpha while the raster blends premultiplied. It installs none of `overlay_renderer_seams`: a preview is not the hook.
- Why `runtime/core`: `runtime/api` may include `runtime/core/core.h` and nothing else of `runtime/core`
  (`tools/module_boundaries.json`), so `core.h` now includes the light `runtime/core/overlay_preview.h`. The paint seam
  that needs `common/overlay` (`runtime/core/overlay_preview_paint.h`) is included by the renderer and the tests only.
- The draft: `runtime/api/settings_edit.h` declares `PendingSectionEdits(edit, section)`, which copies the open edit's
  own entries for one section (matched with `IniNamesEqual`, so case and blanks do not matter). The renderer only ever
  sees those copies, so a preview cannot alias or mutate an edit. `runtime/core/overlay_preview_config.cpp` applies each
  `[Overlay]` key with a mirror of `config_load_overlay.cpp` (loader defaults, bounds, the "auto" spellings, the palette
  parser, `ConfigReader::GetStr`'s trim), and a key the edit removes resolves to the loader's default, which is what the
  commit would publish. `tests/test_overlay_preview.cpp` (`ThePreviewResolvesAValueTheWayTheLoaderDoes`) holds both
  paths against each other, so a loader change this mirror does not follow fails there.
- The samples: `common/overlay/overlay_preview_samples.{h,cpp}` hold the normal, frame-generation and encoder-overload
  states as fixed `panel::Inputs` plus a literal 182-point frame-time series each (`kGraphPoints` is the hook's 180 slots
  plus one guard sample per edge). No clock, no sensor, no randomness: two previews of the same settings paint identical
  pixels, which is what the hash tests pin.
- The overlay settings are global (`[Overlay]`); per-profile overrides exist for `[DesktopOverlay]` alone, so a preview
  of the injected overlay reads `AppConfig::overlay` as the loader produced it.

- Not verified in that unit: nothing was built, run or linted (the work unit forbade it). The owed gate is
  `python build.py --incremental --run-tests --skip-updates --concise`, along with the first run of
  `tests/test_overlay_preview.cpp`; `runtime/core/overlay_preview.cpp` and `runtime/core/overlay_preview_config.cpp` were
  added to `RUNTIME_FOUNDATION_TEST_SOURCES` for it.

### 2026-12-05 - The overlay core asks its host instead of importing the hook

- `CustomOverlay::Renderer` reached into `hook/runtime/hook_common.h` for `HookLogImportant` (three call sites: the
  font fallback notice, the atlas summary and the rate-limited 16-bit-index overflow line) and for
  `IsProcessTerminating` (`~Renderer` skipped `Shutdown` while the process was exiting). That one include is what kept
  the renderer - and with it `custom_font`, the layout/font policies, `overlay_panel*` and `overlay_cpu_raster` - from
  being usable outside the hook, and it blocked the move to `common/overlay/`.
- `common/overlay/overlay_renderer_seams.h` is the replacement: `InstallLogSink`/`LogLine` (printf-formatted, one
  formatted line to the sink) and `InstallProcessAliveQuery`/`ProcessAlive`. The defaults are the contract that lets a
  renderer run anywhere: no sink means the line is dropped before it is formatted, no query means the process counts as
  alive, so nothing is logged, nothing crashes and teardown still releases the backend.
- Owner: the interface lives in `common/`, not `hook/overlay/`, because the hook installs the real sink and its own
  shutdown flag while the runtime will install its own for the settings preview; `common/` and `runtime/` never include
  `hook/`. `hook/runtime/main_dllmain.cpp` installs `HookLogImportant("%s", line)` and `IsProcessTerminating` in its
  `DllMain`; the line is passed as data because a font face name can contain a `%`. The Vulkan layer links no hook core,
  so its `DllMain` installs `LayerLog("[Important] %s", line)`, the prefix `layer_bridge.cpp`'s `HookLogImportant` gave
  those lines; the flow DLL replaces `main_dllmain.cpp`, so `CEFlow_Init` installs the same pair.
- The `VK_LAYER_CE_OVERLAY` guard around that check is gone: the seam is always defined, and the layer's default
  (alive) is what the guard compiled to. Gate for the next unit's move: the only include in the move set that resolves
  outside `hook/overlay/` is the new seam header, and no other hook symbol appears in those fourteen files
  (`tests/test_overlay_renderer_seams.cpp` pins the sink's text, the quiet default, the long line and the query).
### 2026-12-05 - Web UI 1C item 5, the launch command half that needs no agent

- A `[Profile.<name>]` section may now name `launch=`, the command that starts that game. It is a property of the
  profile like its selector, not an override of a global setting: `config_load.cpp` reads it once per profile section
  (the literal UTF-8 read, so the command keeps its own quoting), `ApplicationProfile::launchCommand` carries it, and
  the schema declares it in the `[Profile.*]` family with `kGlobalOnly` so no page offers it as an inheritable key.
- An absent line, an empty value and a value of blanks all mean "no command", and none is a diagnostic. The text is
  data: nothing validates it as a path, expands it, logs it (a command can carry a token) or starts it; launching is
  the agent unit's job.
- `ce_settings_snapshot` reports it as `profiles[].launch` - the resolved profile's command, or the section's stored
  text when the loader made no profile of it, or `""` when the section names none. Nothing else changed in the wire
  contract: the field was already promised and stayed empty before.
- No page shows a profile property yet (the Games page is still an honest empty state), so no layout row was added;
  `llm-wiki/webui.md` records that the snapshot carries the command until that page lands.
- Tests: `tests/test_config_profile_launch.cpp` (the loader, the three no-command spellings, quotes and arguments, and
  the profile-only shape) plus a snapshot test in `tests/test_capi_settings_introspect.cpp`. No build, test or lint run
  was made in this unit; every check so far is by reading.

### 2026-12-05 - Web UI 1B item 7: the settings export and import

- The `import_preview` route had no caller since the route layer landed. It has one now: the "Backup and logs" tab's
  "Export and import" card, `js/backup.js` over `js/backup_documents.js`. Export builds a JSON or INI document from
  the snapshot in the page (Blob + object URL), and a schema key flagged `secret` is excluded from either format
  unless the switch - off at every mount, naming what it would write - is turned on. Import converts a pasted JSON
  document to the INI text the route takes, previews it, lists every changing key with its diagnostics, and writes
  only on confirmation through the editor's own apply with the preview's revision.
- The layout document gained the third page-built card source, `"source": "backup"`; `webui_layout.cpp` is what
  enumerates the accepted sources, so the parser and the page cannot disagree about it.
- `tests/test_webui_settings_layout.cpp` lost the one place that said the page speaks five settings paths: it now
  holds the header's six against the store's six, exactly as its own comment asked for when the screen landed.
- No build, test or lint run has been made; the asset lint (`tools/tests/test_webui_assets.py`) and
  `pack_webui_assets.py --write` ran, and two throwaway Node harnesses exercised the document writers and the
  preview/apply contract (secret exclusion in both formats, JSON-to-INI conversion, profile refusal, the revision the
  apply names, the 409 path).

### 2026-12-05 - The last five red tests: the schema's aliases were never real

- `WithAliases`/`WithDependsOn` kept their list in a function-local `static` inside a variadic template, so every call
  passing the same argument types shared the array of whichever call ran first: only `General.capture_method`
  resolved, and the schema's whole alias table was effectively empty. `entry_detail::RegisterTextList`
  (`common/config/config_schema.cpp`) now keeps one block per call in a deque that never moves, which is the only way
  the pointer a `SchemaEntry` keeps stays valid for the life of the process.
- The reverse coverage direction compared `Wide(Lower(name))` against a tracker that stores upper-case folded names,
  so it reported all ~370 entries unread. It folds through `CanonicalConfigName` now and counts a family member or a
  legacy section spelling of the entry's own location; `tests/test_config_schema_completeness.cpp` 1a also accepts the
  profile spellings the loader really reads (`Audio.1.enabled`, `Overlay.observer_only`).
- `[Injection] startup_creator_hosts` resolves to `auto` when it is absent - the `AppConfig` member's own initializer,
  which the line-oriented pass only overwrites when the key is present - so `kStartupCreatorHosts` replaces the empty
  `kInjectionList` the schema used to claim.
- Settings documents (`runtime/core/settings_introspection.cpp`): a profile's `effective` map carries only the keys
  that profile overrides, because the loader layers an override over the *global* value and not over the schema
  default; and the import preview names every line of a section nothing reads instead of only the section, capped like
  the diagnostics sink. Durable rule: a value the document shows for a profile must be one a process of that profile
  can observe.

### 2026-12-04 - The FPS limiter's Apply is a coordinator over phase headers

- `hook/pacing/fps_limiter_detail/apply.h` was 823 lines (one `FpsLimiter::Apply` definition, 9-823), over the
  800-line file ceiling. It is 75 lines now and keeps `ReleaseForecastScope`, the runtime-input pass, the
  post-present owner thread and the phase order; every phase is an `inline` member definition in its own header.
- `apply_phases.h` holds the plain-data hand-offs (`ApplyPhaseOutcome`, `ApplyFrame`, `ApplyPacingPlan`,
  `ApplyModePlan`); `apply_prepare.h` the entry and config snapshot plus the inactive reset; `apply_admission.h` the
  FG-aware target adjustment, the group cadence grid, the admission epoch and ordinal, output-group classification,
  the strict-grid gate and the duplicate windows; `apply_mode.h` mode resolution (AUTO fallback and validation), the
  transition log and cadence reset, and the API-native hand-off.
- `apply_reflex.h` holds the Reflex phase (device supply, target, game-Sleep warmup, the handoff decision,
  post-present arming, the CE-owned Sleep fallback, the timer-fallback diagnostics), `apply_timer_cadence.h` the
  timer cadence tail (active duplicate guard, `RunLocalCadence`, front-loaded release arming, forecast settle).
- Each phase's state lives with it, inline because `Apply()` is the per-frame present path: no call boundary is
  added to the present entry. No build, test or lint run has been made.

### 2026-12-04 - Web UI: the first browser run, and the handoff

- A user ran the page: footer in the middle of the window, "0 B" free space, "Capture services starting" forever,
  and every page but Home a placeholder. Nobody had rendered the page; plan item 11 (browser E2E) had been listed
  as remaining instead of built. Built it (fixture in `unit_tests.exe`, CDP test); it reproduced both layout and
  zero bugs before the fixes. Health now reads helpers plus setup status; unbuilt pages say so and offer the
  settings file. Only Slice 1A of seven plan parts exists; handoff state is in `webui.md` "Not implemented yet".

### 2026-12-04 - Web UI Slice 1A audited against webui-plan.md

- Item by item (table in `webui.md` "Slice 1A against the plan"): 1-7 and 10 match, incl. section 9's tokens and
  breakpoints; 8 (API 2.3 telemetry/target) and 11 (fixture server + browser E2E) not built; 9 partial.
- Found and fixed with tests: a page that stopped reading past 256 KiB was dropped by the hub but its socket stayed
  open, so a resumed page got the backlog and then silence (frozen state, no reconnect, a slot held);
  `frontend/app/log_change_gate.h` had no test or user and lost the folded count on a change; section 11's SSE minute
  summary, dropped-client line and prefs read/write failure lines were missing; `PublishToast` had no caller (the
  tray's replay/recovery notices now reach the page through `frontend/app/runtime_notice`).

### 2026-12-04 - Web UI Slice 1A built, then reviewed and fixed

- Built in commit order c2ff7533..b5014c5e (see `webui.md`): wake + launch matrix, `[UI]` keys, HTTP/JSON parsers with
  fuzz harnesses, auth/gate, server, assets, Home page, tray wiring. b5014c5e was committed after the last gate.
- Review findings, each fixed with a regression test: (1) `/auth` skipped the Host/Origin gate the plan promised
  (rebinding page could trade a leaked link for a cookie); (2) the router dropped an `Unavailable` command's reason,
  so the elevated-launch refusal never reached the page; (3) `/events` upgraded HEAD/POST too; (4) fixed 200 ms poll
  sampled status against the pre-wait time: 2.5 Hz, not 4 Hz, and five wakeups a second while idle; (5) with 32
  connections the listener stayed in the poll set and the loop spun a core; (6) blocked writes waited for the next
  timeout; (7) a closing connection parsed and answered a second request behind `Connection: close`; (8) the idle
  close and the tray's link raced (dead link on a click at the 60 s mark); (9) `PublishEvent`/`PublishToast` wrote the
  loop's state from the caller's thread; (10) identical status documents went out 4x a second; (11) a hub client was
  pinged at once (ping counted from 0); (12) a tab left open after the tray exited said "Reconnecting" forever.
- Design now: deadline-driven `WSAPoll` with a self-connected UDP wake socket, accept/write interest per tick, one
  lifecycle lock for link-vs-close plus a bounded event inbox; page probes `api/v1/session` on a stream error.
- Verified: `WebUi*` unit tests (incl. real-socket transport tests for wake and interest), asset lint, Node harness
  for `api.js` (not committed: no JS test infrastructure; plan item 11's E2E should cover it). No browser run.
