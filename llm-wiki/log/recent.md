# llm-wiki Log

### 2026-12-08 - Web UI review fixes: segment confinement, piece timeline, MSE player, settings plumbing, agent roots

- Verified a pasted external review against the tree; fixed what held (commits 53518054..ed771786): the segment
  read-back was opened with the tray's token unconfined (now `webui_agent_cache_file.h`, shared with thumbnails); every
  media segment started at t=0 because the mp4 muxer's `make_zero` default and a missing `frag_discont` (found while
  fixing the player, not in the review; `test_webui_agent_media_segment_pieces.cpp` failed with 0 ms before the fix);
  `player.js` mixed seconds and milliseconds, opened a video-only H.264 SourceBuffer for every file and lost seeks; the
  INI import's 2 MiB bound was unreachable behind the parser's 64 KiB; draft diagnostics were dropped on 422; the error
  pages carried CSP-blocked `<style>`; the agent's roots never followed a settings change.
- Not done here, because another agent's branch `segmenter-audio-review-fixes` (d528222b..07b981c1, unmerged at the
  time) rewrites `agent_segment_audio.cpp`, `agent_file_ops.cpp` and `library.js`: `av_frame_make_writable` before
  refilling the AAC frame, the mix window re-allocated (3.8 MB) whenever it empties, a track whose sound starts before
  the first-arriving track's (refused as `Mix` on that branch), PTS re-sync after the first frame and the clamp of a
  negative start, `OpenTrack` returning false with an Ok outcome, `extended_data` indexing of packed formats, `EAGAIN`
  on send, `av_packet_rescale_ts` on encoded packets, the AAC encoder's 1024-sample priming at every piece boundary of an
  encoded or mixed track, and `open_external`'s `AgentPathKind::Any` / `GetLastError` after `ShellExecuteW`.
- Checked and dropped: ETag/`If-None-Match` handling (immutable assets are never revalidated and the index is
  `no-store`, so a 304 path would never run).

### 2026-12-08 - Web UI slice 2 item 5: the Library page, its six routes and its player

- The page (`js/library.js`, `styles/library.css`) and its transport (`js/player.js`) are the first UI that reads the three
  media folders; `llm-wiki/webui-library.md` is the topic page it produced, and `llm-wiki/webui.md` keeps the shell,
  the server and the other pages. The three new route units are `webui_library_routes.{h,cpp}` (listing, probe, picture
  read) and `webui_library_actions.cpp` (rename, recycle, reveal), with the shared rules in `webui_library_internal.h`
  and the contract in `webui_library_api.h`.
- Two facts the plan assumed and the tree did not hold, both now recorded in the topic page: (1) the agent's `list_folder`
  record carries no write time, so a tile's capture time is read out of the file name, which is where the runtime writes
  it (`<prefix>_YYYYMMDDTHHMMSSmmmZ_p<pid>_s<seq>`); a hand-renamed file shows an em dash. (2) HDR AVIF + SDR PNG pairs
  are real (`screenshot_encoding.cpp` publishes both under one name seed) and the listing joins them; a capture published
  as AVIF alone has no pair.
- Left out on purpose: a track switcher (`media_segment`'s row has no track field - it waits for a row revision) and
  "open in the default player" as an action of its own (no op hands a document to its shell association as the desk user;
  the page's fallback is the existing `reveal`). Both are stated in the page and in the topic page.
- `llm-wiki/log/recent.md` is past its ~230-line rotation point again; the archive rotation is still owed.

### 2026-12-06 - App-audio track silent until final 30 s: closed-epoch bootstrap deadlock + `ERROR_ACCESS_DENIED` worker churn

- Session `20261206_123813` (`0.1.7592`, WGC CFR 120 fps): Track 1 (`FortniteClient-Win64-Shipping.exe` `src=6` co-mixed with `Brave.exe` `src=7` and 20 idle profiles) was silent until the last ~30 s in both `r0003` (`forti_20261206T180711997Z_p7440_s2.mkv`, 819.5 s) and `r0005` (806.5 s).
- Two root causes fixed in separate commits (`81ec8685`, `baa80b14`):
  1. `src=7` (`Brave.exe`) hit ordered `EndOfStream` after `708`/`818` post-start samples (`< 1200` priming threshold) and requested a generation-2 epoch reset before Track 1 bootstrapped; `PullTrackBootstrap` waited forever for more samples from the closed epoch while `AudioLoopPollSource` waited for Pull to drain those samples and ack epoch 2, freezing `src=6` at `encodedCursor=0` until stop-time `forceDrain` trimmed ~13 min (`37.95M` / `37.37M` samples). Fixed across `IsSourceStartupPrimed`, `IsSourceBootstrapReady`, `IsSourceBootstrapTimelineReady`, `ShouldTreatClosedEpochSourceAsSilence`, `ShouldReleaseStalledBootstrapSource` (500 ms CFR bound without trimming), `ShouldSourceParticipateInSharedStartupRebase`, and `ShouldBypassAbsentSharedStartupRebaseParticipants` (250 ms bound), plus blocker diagnostics on `[PullAudio] Track N bootstrap pending`.
  2. `AppAudioCapture::IsProcessRunning` returned `false` when `OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION)` failed with `ERROR_ACCESS_DENIED` on restricted/elevated `Brave.exe` PID `4136`, falsely declaring exit after 1 s and recycling the worker ~1x/s (`771` times in `r0006`). Fixed via `EvaluateProcessLivenessProbe` / `ProbeProcessLiveness` falling back to `CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)` (`cntThreads > 0`) on `ERROR_ACCESS_DENIED`.
- Regression tests added in `tests/test_audio_bootstrap_liveness.cpp`, `tests/test_audio_capture_source.cpp`, and `tests/test_process_tree_selection.cpp`. Not compiled or run yet (user noted recompile currently unavailable); owed gate is `python build.py --incremental --run-tests --skip-updates --concise`.

### 2026-12-06 - Web UI 1C item 3, second half: the tray starts the desktop-user agent

- Until this unit no production code constructed `AgentHost`, so every agent op answered `Unavailable` and the
  elevated launch answered the seam's sentence. `frontend/webui/webui_agent_session.{h,cpp}` is now the session's one
  agent: `EnsureLink()` starts through an injected factory at most once per session object and hands every later caller
  the same link, a refused start becomes a `NoAgentLink` carrying `"The desktop-user agent could not be started."` plus
  `AgentHost::Start`'s own reason, and `Stop()` releases the link - which is `AgentHost`'s destructor, so the pipe
  closes, the agent exits 0 and its job takes a stubborn instance. `Stop()` is idempotent and final: a route that asks
  after it gets the seam's default sentence, never a new process.
- `WebUiController::EnsureStarted` builds the host there: `AgentHostOptions::roots` are the non-empty folders
  `ce_settings_get_resolved_paths` answers (output, replay, screenshot, benchmark, session log; a repeated folder
  travels once; `config_path` is not a root), everything else stays `AgentHost`'s default, and the started link (or the
  refusal) becomes `MakeCapiRuntimeFacade`'s third argument. The first need is the first page session, not the tray's
  start: a tray that never opens a page never spawns an agent, and the early return while `accepting_links()` means a
  second click does not start a second host. `WebUiController::Stop` stops the server first, then releases the facade
  over the runtime handle, then the agent, so no loop thread reaches the agent while it goes and the link pointer the
  facade holds does not outlive the link it was handed; the idle path needed a second caller, so
  `WebUiServerConfig::on_session_end` fires
  once from `WebUiServer::Shutdown` on the loop thread and the controller wires it to the same `AgentSession::Stop`.
- `WebUiControllerOptions::agent_factory` (an `AgentSession::Spawn`) is the product's seam and has no row of its own:
  the controller is not in the test compile set. `tests/test_webui_agent_session.cpp` builds the same `AgentSession`
  over a fake factory and covers: nothing spawned before the first need, one spawn however often asked,
  the stop (and that a stopped or refused session keeps answering), a refused start's sentence reaching the launch
  route with its own words instead of the generic one, the server's idle close ending the agent, a tray-thread
  `Stop()` not using the hook, and the roots filter (`ResolveAgentRoots` over an injected read of the runtime's
  folders: an empty folder dropped, an exact duplicate once, a refused read yielding no roots, `config_path` excluded).
  The controller class itself is not constructed in any test: its `EnsureStarted` needs a
  live runtime handle, the RCDATA bundle and a winsock listener.
- `frontend/webui/webui_agent_session.cpp` joined `FRONTEND_TEST_SOURCES` (it calls no `ce_*` function and no
  `common/` code). Docs: `webui.md` (agent status, the new "When the tray starts it", the idle section, the launch
  route's "Not done", the diagnostics bullet, the handoff) and `configuration.md` `launch=` no longer say the tray
  starts nothing.
- Nothing was built, run or linted; the owed gate is `python build.py --incremental --run-tests --skip-updates
  --concise`.
- Still missing in 1C: `thumbnail`, `probe_media` and `media_segment` have no body; no route asks `discover_games` or
  `find_game_executable`; the Games page, Add game, the first-run wizard, 2 (Library) and 3 (Benchmarks) do not exist.
### 2026-12-06 - Web UI 5.6 event set: the review's findings, fixed with rows over a real `ce_event_t`

- The branch's twelve payload goldens each built their own `RuntimeEvent`, so nothing pinned the ABI adapter:
  `LeafName` could have returned the whole path - which prints the user's output folder in every replay, recording and
  screenshot notice - and `CE_EVENT_RECORDING_RECOVERED` could have read the wrong union member, with every row and the
  browser suite green. `tests/test_webui_events.cpp` has a "the ABI adapter" section now that runs `FromRuntimeEvent`
  over a bare `ce_event_t` (a plain struct, so no runtime): one row per ABI code asserting the kind, the union member's
  fields, `status` -> `ok`, the diagnostic and the `NULL` message, a `C:\Users\TestUser\Videos\clip.mp4` -> `clip.mp4` row
  reused across the three file events and the screenshot's `paths`, a failed screenshot that names no path (nothing is
  dereferenced) and the refusal of an event a page does not act on.
- `WebUiController::PublishToast` had no caller in the product - the tray words its notices through
  `frontend/app/runtime_notice` and queues the runtime event instead - so it is gone, with the `webui_json.h` include it
  alone needed. `webui.md`'s `toast` row now says plainly that nothing in the product publishes one and that the fixture
  server and `tests/test_webui_server.cpp` are what keep the channel covered, through `WebUiServer::PublishEvent`.
- `frontend/webui/webui_router.h` reached `<optional>` only through `webui_runtime_facade.h`; it includes it itself now.
- Nothing was built, run or linted; the owed gate is `python build.py --incremental --run-tests --skip-updates
  --concise`.

### 2026-12-06 - Web UI 1C item 7, second half: the discovery ops on the wire

- `frontend/agent/agent_discovery_ops.{h,cpp}` are the two bodies the agent was missing there, over the scan the
  previous unit built. `discover_games` (row 11, revised in place) pages the cache: request {3,3} = cursor, page size
  1..8, flags (bit 0 walks the machine, 0 answers the cache) and no strings - a caller that could name a root could
  make the agent read any folder it liked. Reply {6,6} = next cursor, entries, more, `LimitReason` code, total
  listable, generation (`DiscoveryCache::scans()`, 0 = never scanned), and two strings per entry:
  `exe|selector|launcher|safety|marker` plus the display name verbatim. The name is its own string because it is free
  text and may hold the record's own `|`; the five parts before it cannot.
- Paging is a slice of one memoized list: deduped by executable ordinal-without-case (the scan appends in launcher
  order, so the first record is the lowest launcher's) and sorted by display name then executable. A generation the
  memo was not built from restarts the page at 0 - the only case a cursor is not honoured - and a cursor past the end
  answers an empty page with `more` = 0, like `list_folder`. An entry whose display name cannot travel (not UTF-8, an
  interior NUL, or over the record bound) is left out while the cursor moves past it, excluded from the total, and
  costs one counted `[WebUI.Discovery] page: N left out (the display name cannot be sent)` line per
  derivation. A page that would overflow the frame is shortened and says `more`.
- `find_game_executable` (row 12, appended, so nothing was renumbered) is the ranking of one folder: request {1,1} =
  flags (0 only), folder; reply {2,2} = `ExeRule` code, `SafetySuggestion`, and four strings - executable, selector,
  marker name, advice sentence. A folder no rule can name an executable in answers `Refused` with the ranking's own
  reason. The walk takes a budget of its own through the new `DiscoveryLimiter::Fresh()`, so a page asking about a
  hundred folders spends a hundred short budgets rather than the scan's, with the same cancel/parent-exit rule.
- `DiscoverGames`'s old row carried one root string and one path per string; it could not carry a display name or a
  selector, which is why this unit revised it rather than adding a third op for the same scan. `DiscoveredGame` gained
  `safety_marker` so the record's fifth part is the name the walk met rather than prose parsed out of the sentence.
- Tests: `tests/test_webui_agent_discovery_ops.cpp` (the pages, the record byte for byte, a name with `|`, the dropped
  entry, flags 0 not scanning again, a budget-stopped pass cached, an empty cache answering generation 0, dedupe and
  order, and the five `find_game_executable` folders), plus a full eight-entry/sixteen-string reply and its refusal at
  nine in `tests/test_webui_agent_protocol.cpp`, `AllOps()` and `ops.size()` at 13, and
  `tests/fuzz/corpus/webui_agent_protocol/discover_games_reply.bin`. Every reply is re-checked against the codec.
  Nothing was built, run or linted; the owed gate is `python build.py --incremental --run-tests --skip-updates
  --concise`.
- Still missing: no route asks either op, and the Games page and Add game do not exist yet, so a page cannot reach
  discovery until the tray side lands.

### 2026-12-06 - Web UI 1C item 8 (first slice): the INI-name rules as one unit, and the profile a page can create

- `frontend/webui/webui_ini_names.{h,cpp}` is the one home of the rules that were private helpers of the settings
  routes: `NamesEqual`/`NameStartsWith`/`ContainsName` (the loader's comparison - blanks around a name dropped,
  `CompareStringOrdinal` ignoreCase over UTF-16, the `IniNamesEqual` of `common/config/config_ini_reader.cpp` written
  out because a frontend unit includes no `common/` header), `IsWritableName`/`IsWritableValue`, the `Profile.` prefix
  and `ProfileSectionName`, plus `kMaxProfileNameBytes` = 248 (the settings API's 256-byte name bound minus the
  prefix, so a whole `[Profile.<name>]` header fits).
- What the routes never had, and the Games page's "Add game" needs, is the rule that turns typed text into a name:
  `ProfileNameFromText` keeps only the bytes a section header can hold (`=` `[` `]` `;` and control bytes go, UTF-8
  continuation bytes stay), collapses a run of blanks into one, trims both ends, cuts to the bound without ending half
  a sequence or on a blank, and answers `Profile` when nothing is left. `UniqueProfileName` appends ` 2`, ` 3`, ... up
  to `existing.size() + 2` - at most `existing.size()` numbers can be taken, so the search always ends - and shortens
  the base so the candidate keeps the bound. `tests/test_webui_ini_names.cpp` pins each rule, the UTF-8 cut included.
- `webui_settings_routes.cpp` calls all of it and no longer touches a Windows header; the route keeps what is only
  its own: the diagnostic layer (`CheckNameLength`, `Refuse`), the contract's request shapes and the document rebuild
  (`SplitStoredAddress`, `DocumentBuilder`, the byte-exact `StartsWith` for stored addresses). The bodies moved
  unchanged, so the route's answers are the same ones and its test file is untouched.
- The store already had the capability behind Add game, proven now:
  `tests/test_settings_store.cpp` `CommitCreatesAMissingProfileSectionAndItsKeysReadBack` commits
  `Profile.Fresh.process` and `Profile.Fresh.launch` on a config.ini without that section, gets the section appended
  after a blank separator, every other byte unchanged, both keys read back, and the loader's profile carrying the
  command's own quoting.
- Not in this slice: no route creates a profile yet (nothing in the tree calls `UniqueProfileName`), so no new log
  line and no page. The naming rules are declarations with tests until the Games page's Add game route asks them.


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

### 2026-12-03 - CE's overlay on the clean pre-third-party copy for Vulkan, D3D9, D3D8 and OpenGL

- Request: with `capture_include_third_party_overlays=false` keep CE's overlay in the recording/screenshot on every API,
  GPU only, no CPU composite. D3D12/11/10 draw onto the capture slot (mirror); the rest cannot, so each holds one GPU copy.
- Vulkan (48e769ed): slots are D3D11/encoder-shared, TRANSFER-only, UNORM-normalized, while the overlay render pass and
  pipeline are swapchain-format, so a holder image of the swapchain's format is copied at the overlay's submit, CE's
  overlay pass draws onto it in the same command buffer (`VulkanBackend` mirror: end pass, begin the holder's), and the
  present reads it. Only when the submit queue is the swapchain's present queue and graphics-capable (`PlanHold`): one
  queue orders copy -> overlay -> reads and the next frame's copy, with no CPU wait. Fence-only submit covers the slot.
- D3D9 (2d793e1a): topology A (overlay hooks Present above CE, begins its scene first) copied at BeginScene before CE's
  overlay existed. Now the snapshot surface is held (`PlanBeginSceneHold`; empty when the game's EndScene already drew
  CE's overlay), mirrored in DrawDX9Overlay, read at the Present site or, in nested-EndScene mode, after CE's overlay in
  that nested scene. Also fixed: a cadence-skipped frame at BeginScene was not settled, so the Present site asked again
  and could record the back buffer RTSS had drawn into.
- D3D8 (56b4c48a): CopyRects back buffer -> render-target holder at the overlay's BeginScene, DX8Backend mirror (no depth
  buffer bound for it), Present publishes the holder (`PlanPresentCapture(..., heldForCeOverlay)` -> `useHeldCopy`). The
  capture readback itself stays CPU (sysmem CopyRects), as before.
- OpenGL (7fd8fc9f): blit into a per-context held FBO at the overlay's first GL call (bindings, unpack buffer and scissor
  restored), OpenGLBackend mirrors both draw paths, the swap reads it with `OpenGLCapture::Source{cadenceDecided}`;
  forgotten on wglDeleteContext; a held screenshot never read is completed as failed.
- Verified: unit tests only (`VulkanHeldCleanFrame.*`, `Dx9PreThirdPartyCaptureTest.*`, `Dx8PreThirdPartyCaptureTest.*`,
  `OpenGLPreThirdPartyCaptureTest.*`), syntax checks, closing gate. No hardware run; no flow test (flow host is D3D12).
  DirectDraw unchanged (CPU capture; exclusion still wins over CE's overlay there).
- Gate findings, fixed: (1) `MirrorTargets` stored `uintptr_t`, truncating 64-bit `VkFramebuffer` in x86 (fb4f5d6f:
  64-bit storage, `AddHandle`/`HandleAt`); (2) the x64 hook's TLS template hit 16416 > 16384 bytes
  (`tools/verify_pe_hardening.py`) from ~40 bytes of new `thread_local` markers - it had only ~16 bytes headroom, so
  new per-frame state goes into module state keyed by thread id, not TLS (f0cec658); (3) `%p` with a Vulkan
  non-dispatchable handle shifts later varargs on x86: use `LayerLogHandle` + `0x%llx` (55c2b08e; ~20 older sites in
  untouched files still warn). Gate 0.1.7582 passed (flow + unit tests, package).

### 2026-12-03 - CE's overlay gone after RTSS injected into a running D3D12 game

- Evidence: Strange Brigade DX12 + Steam on 0.1.7577 (`20261203_000959`), RTSS loaded at 00:11:03. From then on
  `[OVERLAY VISIBILITY] INTERRUPTED/UNPROVEN ... gate=zero-ecl-skip`, `FG-composed inheritance refused` (2000+), and
  ~22k `Ignoring command-list count from third-party overlay caller RTSSHooks64.dll` on the game's queue - from the
  game's render thread and a worker thread on a second queue, i.e. the game's own submissions. The queue slot still held
  D3D12Core's method with CE's inline patch intact (`liveEntry=...9820`, `overlay-owned`).
- Root cause: RTSS (Detours-style, follows entry jumps) hooks the code behind CE's entry patch, so CE's detour sees RTSS
  as the immediate caller of every submission. `IsOverlayOwnedEclSubmission` trusted "overlay caller + CE owns the
  entry" as proof of the overlay's own work; the frame count stayed 0 and `ShouldSkipProcessFrameForZeroECLPresent`
  skipped every Present. Checking CE's own code bytes would not work: RTSS also restore-calls-repatches some hooks.
- VALIDATED 0.1.7579 (`20261203_004645`): RTSS late inject logs `forwarding the application's lists`, no `zero-ecl-skip`;
  the excluded recording kept 120/120 unique ticks at a 183 fps source (d055009b validated too).
- dafeec80: `ApplicationCommandListCache` (lock-free direct-mapped, 4096 slots, in `TrackingState`) remembers lists
  created by non-overlay callers; a batch holding one is the application's forward (`batchHoldsApplicationList`), for
  the ECL count and the third-party capture trigger. Not cleared by `ClearAll` (a resize keeps the game's lists).
  `FlowThirdPartyCapture.AnOverlayForwardingTheGamesSubmissions...` (stand-in `CEFakeOverlay_ForwardExecuteCommandLists`,
  `FlowGame::SubmitThrough`): CE drew 0/24 before, 24/24 after. ReShade's queue proxy had the same misreading on the
  game's first submissions: `AStartupOverlayModuleDoesNotDelayTheFirstDrawOnTheGamesSwapchain` now expects a draw on
  the first Present.

### 2026-12-03 - Excluded D3D12 recording lost two thirds of its frames at 190 fps (cadence asked twice)

- Evidence: Strange Brigade DX12 + RTSS + Steam on 0.1.7576 (`20261202_152459`). Recording 1 (exclusion active): game
  ~190 fps, but `[Inject Perf] Input` ~60/s, `DupStreak` up to 17 ticks (~140 ms frozen), `PubToIngest` ~3.5 ms.
  Recording 2 (Present-site copies, CSV `capture_us` on every row): 183/183 frames. Hook log: `Pacing capture skip`
  with `until=7..220us`, i.e. 1.6-1.8 ms after the previous charge (minSpacing 1823 us at capture 120 fps).
- Root cause: the clean copy (`MaybeCaptureBeforeThirdPartyOverlayECL`) asks the default cadence gate at the OSD's
  submit; `InitOverlaySyncAndFocusHold` (stage4) asked it again at CE's Present. RTSS spends ~3.5 ms between the two,
  past minSpacing, so the Present-site call re-charged the gate, and the next frame's clean copy (5.2 - 3.5 ms later) was
  skipped. At 140 fps (0.1.7575 validation) the gap stayed above minSpacing, which is why it looked fine.
- d055009b: stage4 no longer asks the gate when `thirdPartyFrameState.preThirdPartyVideoCaptured`. D3D11 (own
  `s_preOverlayGate`), D3D9, Vulkan Present sites already skipped the question for a settled frame.
  `FlowThirdPartyCapture.ASlowOsdStillLeavesEveryFrameInTheRecording` (stand-in `CEFakeOverlay_SetOsdCost` 5500 us of a
  6944 us frame): 1/24 frames before, 24/24 after.
- Vulkan CE-overlay-on-clean-copy assessed, not started: slot images are `TRANSFER_SRC|DST` only, normalized to UNORM, and
  the overlay render pass/pipeline use the swapchain format - needs render-target slots (D3D11 interop textures too), a
  slot-format pipeline variant and a held publication. D3D9/D3D8/OpenGL still need a GPU snapshot target.

### 2026-12-02 - CE's overlay on clean copies beyond D3D12 video; FG routes now exclude third-party overlays

- Ask (after the 0.1.7575 validation): screenshots and the other APIs too; must work with Streamline off, DLSS FG, FSR FG,
  XeFG; no performance overhead; no stutter. A CPU composite of CE's overlay into screenshot pixels was started and
  dropped on the user's word ("everything should stay on gpu").
- 64b8ee3b: `RendererBackend::SetMirrorRenderTargets` (D3D12 DescFree/Texture2D, D3D11, D3D10 backends; up to two held
  copies). D3D11/D3D10 recordings hold the ring slot (`DX11Capture::Handoff::kHeld`), screenshots a render-target texture
  (`dx11_held_clean_capture`); D3D12 screenshots `dx12_held_screenshot.cpp`. `FlowThirdPartyCapture.AScreenshot*`: CE's
  overlay missing from 2/2 screenshots without the hold.
- d25a969b: new `FlowThirdPartyCaptureFG.*` found DLSS FG, FSR-with-callback and XeFG recording the OSD in 80/80 outputs:
  the trigger was off for every runtime-owned route, and those routes capture at CE's Present site below the chain. Fixes:
  `kHoldForPresentSite` + adoption with PostSL metadata; two presenting threads (XeFG presents real frames on the game
  thread, generated on its presenter); per-thread submission count; trigger in FSR's transparent ECL path; protected-FFX
  quiesce instead of the overlay route latch. Stand-in OSD now submits on the chain's own queue (fakes tag it) - an OSD on
  the game queue hit debug error 907 under FG.
- 21171c7c: no-callback FSR stamped each output at its copy inside AMD's composition batch, before AMD's pacing wait, so a
  generated output took the previous real output's time (flow deltas 0/6944 us, also with the exclusion off). Published
  now at the Present that shows it (`DX12_PublishCaptureAtPresent`, no-callback Present branch); all FG routes are tested
  for 0.5-1.5x output spacing.
- Open: Vulkan (slots are imported external-memory images normalized to UNORM: render-pass/pipeline compatibility and
  imported usage are unproven, no Vulkan flow harness), D3D9/D3D8/OpenGL (capture sinks are not render targets: a GPU
  mirror needs a snapshot surface, i.e. one extra copy per recorded frame), DirectDraw (CPU route). No hardware run of any
  of the above yet; D3D11 has no end-to-end automated test (flow host is D3D12-only).
