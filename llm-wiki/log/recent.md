# llm-wiki Log

### 2026-12-08 - Web UI review follow-up complete: segmenter split, structured too_large retry, cache reparse hardening, mix sample checks, real-segmenter E2E

- Closed every item from the previous handoff in five commits (`08f58435..321d9b1e`):
  1. Split `frontend/agent/agent_media_segment.cpp` (773 lines) into `agent_segment_build.{h,cpp}` (FFmpeg container
     I/O, seeking, pre-roll and fragmented MP4 output; 58 + 465 lines) and `agent_media_segment.cpp` (wire handler,
     path admission, refusal gating and cache; 292 lines).
  2. Extended `kFailedReplyShape` to 0..1 fields with optional `AgentRefusalCode` in field 0 (absent for existing
     refusals, `SegmentTooLarge = 1` for oversized segments), mapped it to `422 segment_too_large` in
     `webui_media_routes.cpp`, and updated `player.js` to halve `pieceMs` only on `422 segment_too_large`, restore
     `pieceMs` on seek walk restarts, and widen `seekPlan` join tolerance to 500 ms with integer ms rounding. Split the
     Node player harness into `tools/tests/webui_player_harness.py` (keeping `test_webui_assets.py` under 800 lines).
  3. Hardened `ReadAgentCacheFile` (`webui_agent_cache_file.cpp`) with `FILE_FLAG_OPEN_REPARSE_POINT` and
     `FILE_ATTRIBUTE_REPARSE_POINT` rejection before path resolution/reads, with symlink and junction tests.
  4. Added decoded AAC waveform assertions in `tests/test_webui_agent_segment_audio_grid.cpp` (2x in-phase sum RMS,
     opposite-phase cancellation <0.02 RMS, and full-scale clipping without integer wraparound).
  5. Added real-segmenter Chromium E2E test `test_8h_the_library_player_plays_seeks_and_switches_tracks_over_real_segments`
     (`tests/webui_library_real_media.h`, isolated `WebUiServerConfig::segment_cache_root`), and fixed `library.js`
     `onTransport` to keep `dialog.stage.dataset.mode` synced on native-to-MSE fallback.
- Refreshed `llm-wiki/webui-library.md` and `llm-wiki/webui-agent.md` to clear stale `ShellExecuteW` / root-restart /
  mix-trim claims and document pre-roll, structured refusals, reparse hardening and the real-segmenter browser step.

### 2026-12-08 - Second Web UI review: pre-roll, mix refusal, B-frame row; handoff state

- Verified against code: (1) encoded pieces began 21-42 ms after their picture (keep_from_ assumed a predecessor), (2)
  MixIn trimmed a track's first run behind the front instead of the audio_mix refusal, (3) player.js `seekPlan`'s +-1 ms
  tolerance restarts the walk on nearly every in-range seek (buffered end sits up to a frame past nextMs) and 422/502 halve
  `pieceMs` for every refusal, never restored. All real.
- Fixed (2) in 8c84dca2 and (1) in the next commit: the segmenter reads the piece's keyframe (`FirstKeyframeStamp`),
  re-seeks `kSegmentAudioPrerollMs` (200) earlier and feeds that sound; `SegmentAudio::SetStart` anchors the encoder at the
  grid sample at or before min(first run, picture start) and keeps from `max(anchor, floor(start) - 1024)` - the frame
  before the one holding the picture, never the priming packet. Copied tracks carry the whole pre-roll (identical packets).
  New rows fail on the old code (5 rows incl. the exact first kept pts).
- Claim (4) (release_held inflates a reordered picture's duration when dts is missing) NOT reproduced: with a real,
  decodable High-profile stream (I_PCM IDRs + skip P/B slices, generated in
  `tests/test_webui_agent_media_segment_pieces.cpp`; source video_delay 2) every output picture lasts 40 ms with and without
  a frame-period fix, so no product change; the row stays as a pin. This build has the H.264 decoder but no H.264 parser:
  a synthetic stream with an unparsable SPS gets dts = pts and the segment is refused ("mux") - real encodes decode in the
  probe, so this only hits garbage bitstreams.
- Left for the next agent: (3) needs the refusal reason on the wire - kFailedReplyShape allows 0 fields; plan was an
  optional field 0 on failed replies (too_large), route code `segment_too_large`, player retries only that, `pieceMs`
  restored on a walk restart, seek join tolerance ~500 ms. Also: `FILE_FLAG_OPEN_REPARSE_POINT` +
  reparse-attribute refusal in `webui_agent_cache_file.cpp`; `llm-wiki/webui-library.md` still says `ShellExecuteW` and
  (near L227) that root changes wait for the next agent start; `llm-wiki/webui-agent.md` needs the pre-roll and the mix
  refusal; a real-segmenter Chromium E2E row (`webui_library_steps.py` still mocks media_segment); a sample-value
  assertion for the mix. `agent_media_segment.cpp` is at 773 lines - split before growing it. No closing gate ran after
  8c84dca2.

### 2026-12-08 - Segment audio review fixes merged and pinned; three small Web UI fixes

- `segmenter-audio-review-fixes` merged (b2b62861), then 8c79ae00 finished the audio unit: encoded pieces start on the
  1024-sample grid, drop packets before `keep_from_` (grid + one frame: the encoder's priming), and run 100 ms
  (`kSegmentAudioOverlapMs`) past the slice; the mix window opens once and moves back to an earlier-starting track while
  nothing is emitted; `-1` encodes ALAC/PCM and copies only browser codecs or undecodable ones. Rows in
  `tests/test_webui_agent_segment_audio_grid.cpp` (55a6648e); each check failed with its fix reverted (off-grid pts 704,
  first pts 47104 < 48000 with priming kept, end 96256 < 100800 without overlap, mix start 4096 > 2048 without the move).
  The frame-writability call has no row: this build's AAC encoder copies samples before `avcodec_send_frame` returns.
- `fragmentTypeOf` answered a type without a track it could not name (458d86d8); `open_external` admitted folders and read
  an undefined `GetLastError` after `ShellExecuteW` (b7fd35a9, now `ShellExecuteExW`, "Win32 2" for a missing file); a
  one-track recording showed the switcher because the file's own audio became a third entry (2fdb8598).
- Rotated this log: 2026-12-05..04 to `archive-2026-W49e.md`, 2026-12-03..02 to `archive-2026-W49d.md`.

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
