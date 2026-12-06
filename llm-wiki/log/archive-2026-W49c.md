# llm-wiki Log - Archive 2026-W49c

### 2026-12-02 - Debug-tool paths come from the AppData discovery manifest, not the wiki

- `llm-wiki/debug-tools.md` carried machine paths that had drifted away from the install: Windows SDK
  debuggers under `Program Files` while the SDK resolves them under `Program Files (x86)`; MSVC
  `14.44.35207` while `14.51.36231` (Oct-9 manifest) and `14.52.37025` (Dec-1 manifest) came and went;
  Sysinternals under `%LOCALAPPDATA%\Microsoft\WinGet\Packages`, which does not exist on this machine;
  and `build/msys64/clang64/bin/ffmpeg.exe`/`ffprobe.exe`, which the pinned MSYS2 tree no longer ships
  (it has `clang++.exe`, `llvm-objdump.exe`, `llvm-strings.exe`, `llvm-readobj.exe`).
- The page now resolves every tool from `%LOCALAPPDATA%\LLMDebugTools\debug-tool-manifest.json`
  (`debug-tool-availability.md` and `debug-tool-warnings.txt` beside it, overrides from the uncommitted
  `tool-paths.env`, written by `tools/discover-debug-tools.ps1`), documents the regeneration and lookup
  commands, and requires checking `generated_at`/`project_root`/`tool_paths_env` before trusting an
  entry - the file in AppData had been generated for the `llm-prompt-templates` checkout. The tool
  table keeps purposes only; `regression-testing-and-logging.md` and `refactor-contracts.md` no longer
  pass the removed msys64 `ffprobe.exe` and point at the manifest.
- Regenerated in the user's shell (`pwsh -NoProfile -File .\tools\discover-debug-tools.ps1
  -ToolPathsEnv .\tool-paths.env`, 2026-12-02 11:51): `project_root` is this checkout,
  `tool_paths_env` its (absent, tolerated) `tool-paths.env`, zero warnings, and all 28 modeled tools
  resolve - SDK debuggers x64/x86/arm64, MSVC `14.52.37025`, Sysinternals and ffmpeg/ffprobe 8.1.2
  from `%LOCALAPPDATA%\SecurityAuditTools\bin`. `debug-tool-warnings.txt` is absent because the
  helper pipes an empty collection into `Set-Content` then, so the page now says the file only
  appears when an override fails.
- Deleted the two stale generated copies this exposed: `build/debug-tools/` and
  `build/verification/audio-audit-tools/` held 2026-10-09 manifests naming MSVC `14.51.36231` (gone) and
  were read by nothing - only `llm-wiki/debug-tools.md` mentioned them. Generated manifests stay in
  `%LOCALAPPDATA%\LLMDebugTools`; `multi-audio-capture.md` also stops pointing at that directory for
  the audit ffmpeg, which never lived there (the manifest named the security-audit build).
- Verified: the documented lookup snippet resolves `cdb.exe` and its architecture rows from the real
  AppData manifest, `tools/tests/test_debug_tool_discovery.ps1` passes, and every repository-relative
  path the page keeps exists. The helper stops on `WinDbgX.exe` under a write-sandboxed agent (the App
  Execution Alias is access-denied to `Test-Path` there but resolves normally in an ordinary shell), so
  the page says to read the manifest fields directly then and report the reduced coverage.

### 2026-12-02 - D3D12 clean capture now carries CE's own overlay (capture_include_overlay)

- Retest of e8d4720b on 0.1.7574 (session `20261202_092925`, Strange Brigade DX12 + RTSS + Steam,
  `capture_include_third_party_overlays=false`): recording smooth (Publish frame 1 -> 1345 in 10.5 s, 1262 CFR frames,
  RTSS excluded) but CE's own overlay was missing too. The hook said why: `capture_include_overlay is not applied to
  this recording ... recorded from the clean pre-third-party copy without CE's overlay` - a documented precedence
  (the clean copy precedes CE's overlay pass because CE presents below the foreign chain), not a regression.
- Fix: the clean copy is held instead of published (`SharedCaptureD3D12::Handoff::kHeld`: copy executed, fence value
  reserved in `m_FenceValues`, no Signal, no current frame); the same Present's normal overlay pass repeats its draws
  onto it via `RendererBackend::SetMirrorRenderTarget` (DescFree x64 and Texture2D x86 backends; same list, upload
  slot and pipelines), then `SubmitOverlayDraw` -> `DX12_ReleaseHeldCapture` signals on the copy's queue and writes
  the ring. ProcessFrame exit releases a copy no pass drew onto (reason logged); `CaptureFrame` refuses while held.
  Cost: two barriers, one RTV bind and the overlay's draw calls again per recorded frame; no extra full-frame copy.
- Rejected: drawing CE's overlay onto the back buffer at the pre-point (puts RTSS/Steam above CE, against the
  0.1.5960 draw-order requirement), a second full RenderOverlay into the capture list (second layout pass plus an
  upload slot guarded by another fence), a private full-frame copy (extra 4K copy per frame).
- Verified: `FlowThirdPartyCapture.CEsOwnOverlayStaysInEveryFrameRecordedWithout{TheOsd,AD3D11On12Osd}` record 0/24
  frames with CE's overlay with the hold disabled, 24/24 with it, OSD in none (640x400 frame: CE's overlay spans about
  180x130 px and covered the whole 256x160 default).
- VALIDATED on hardware (0.1.7575, session `20261202_104440`, user: "seems to work now"): recording 2
  (`captureThirdPartyOverlays=0`, `captureOverlay=1`) logged `CE's overlay drawn onto the clean pre-third-party copy`
  once, no `recorded without CE's overlay`, `Held clean capture dropped` or `capture refused` lines; Publish advanced
  ~140 frames/s (1047 -> 2289 in 9 s), 1107 CFR frames, finalization healthy. Recording 1 ran with the exclusion off.
- Open: screenshots (`screenshot_include_overlay`) and D3D11/D3D9/Vulkan still let the exclusion win over CE's
  overlay; the shared rule is `ShouldHoldCleanFrameForOwnOverlay` (common/overlay/third_party_capture_policy.h).

### 2026-12-02 - D3D12 capture exclusion froze recordings: DXGI's present list taken for Steam's

- Strange Brigade DX12 + RTSS (D3D11On12 OSD) + Steam, `capture_include_third_party_overlays=false`, 0.1.7572
  (session `20261202_084223`): no crash, but the hook published 2 frames in the 20 s before a focus loss (`Publish
  frame=1` 08:42:52, `frame=2` 08:43:07) and ~10 in the whole recording; the encoder waited 15 s for its CFR start
  frame and the video repeated one frame. `Pacing capture skip` logged once per frame (~140/s); no contention counters.
- Cause (regression from 563a4228, never released): `tracks command list 0CB562F0 created by gameoverlayrenderer64.dll
  through a system translation layer` at 08:42:36.380, 4 ms after `CreateSwapChain: CALLED` - DXGI's own present list,
  created inside Steam's CreateSwapChain hook. DXGI submits it inside every Present, after ProcessFrame reset the frame
  state; the pre-route fired there (gameFrameSubmitted is true because that submission itself is counted), cadence-
  skipped 0.1 ms after the Present site's gate charge, and marked the *next* frame captured, so neither site copied it.
  The rare success (frame 1) came when that submission ran >1.8 ms after the charge.
- Fix: only a system translation layer (`d3d11on12.dll`, `d3d9on12.dll`) attributes a dispatched creation
  (`IsTranslationLayerModulePath`, `SelectTranslatedRequesterFrame`, `ClassifyDispatchedCreation`); DXGI/D3D12 runtime
  lists stay the system's and are logged as `leaves command list ... to the system`. Harness: the game's swap chain
  can now be created through a stand-in (`GameOptions::createSwapchainThrough`); the RTSS stand-in also patches the
  Present entry and draws an OSD natively or through D3D11On12 (`CEFakeOverlay_InstallOsdPresent`).
  `FlowThirdPartyCapture.*` reproduced it before the fix (1 of 24 frames, `tracked()==1`) and passes after it.
- Rejected: refusing submissions "inside CE's Present" via `IsRecursivePresent`'s scope - it is released before
  `ExecutePresentCore`, so it never covers DXGI's present-time submission (probe: frames still 1/24).
- Open: hardware retest; the pre-route still charges the Present site's cadence gate before its copy succeeds
  (DX11 charges only on success) - a failed pre-overlay copy drops that frame instead of falling back.
