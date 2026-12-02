# llm-wiki Log — Archive 2026-W49a

### 2026-11-30 - `0xC0000420` is recorded, not dumped

- Recorded the dump-policy invariant in `regression-testing-and-logging.md`: `0xC0000420` left
  `IsInherentlyFatalExceptionCode`, so `ClassifyFirstChanceException` records it (`kRecordFault`) instead of dumping
  it - an assertion is control flow for its raiser, the same reasoning as the `STATUS_BREAKPOINT` precedent, and
  dumping one latched `g_DumpSuccessfullyWritten`. Reference case HotS under DXVK, session `logs/20261130_140011`
  (build 0.1.7550): 339 records of the same assertion at one address in the game's own image, and under the old
  policy the first cost ~190 ms of `MiniDumpWriteDump` (14:00:41.937 - 14:00:42.126) and spent the process's single
  dump budget, while the other 338 logged only `Dump already successfully written by previous handler, skipping`.
- Not verified here: the source edit that removes the code from `IsInherentlyFatalExceptionCode` and its
  `tests/test_crash_dump_policy.cpp` case belong to another unit, and this documentation unit read neither.

### 2026-11-30 - HotS's repeated assertion is not a Reflex/NVAPI symptom

- Corrected a wrong causal claim in `frame-pacing-and-limiter.md`: session 20261026's late `nvapi64.dll` resolve next
  to repeated `0xC0000420` had read as NVIDIA Reflex/NVAPI initialisation causing HotS's assertion. Session
  `20261130_140011` (build 0.1.7550) refutes it - Reflex was already suppressed for that present path before the game
  raised anything (`ReflexLimiter: Suppressed for DXVK`, `vulkan_layer.log` line 27, 14:00:20.463), its D3D-side
  limiter only deferred resolution when `nvapi64.dll` loaded (`hook_debug.log` 14:00:37.560), and all 339 assertions
  were recorded anyway, all at one address inside the game's own image (`+0x137A983`, `int 2Ch`), with no CE, DXVK or
  D3D frame on the faulting stack. The page now states what is known and that it is unknown whether HotS raises the
  same assertion without DXVK, or without CE injected at all.

### 2026-11-30 - Limiter diagnostics: paced vs skipped cadence slots (HotS/DXVK 140 configured, 142.84 presented)

- Root cause, confirmed and recorded as an invariant in `frame-pacing-and-limiter.md` ("Queue-depth and limiter
  invariants"): HotS under DXVK held `FpsLimiter.general_fps=140` and presented 142.84 fps (median present interval
  7001 us) because the duplicate-present window skipped 17 of every 600 cadence slots (`applyActiveDedupCount_`,
  `apply.h:729`). A skipped callback runs no wait, so the grid advances only on paced callbacks while the skipped
  callback still forwards its Present. The limiter's own numbers could not show it: `instFps` divides by
  `now - lastApplyEntryQpc_` and `avgFps` by `now - localStatsIntervalStart_`, both of which advance only on the paced
  path (`frame_pacing.h:126,130,161,174`) and are zeroed by Apply's transition resets (`apply.h:152-165,387-399`).
  17/600 = 2.83%; zero-cost bound 140 x 600/583 = 144.1 fps, measured 99.1% of it (~12 of the 17 skipped callbacks
  reached the screen, ~5 were coalesced). The presented rate is the presentation meter's:
  `[Overlay] Pacing health: source=presentation` (`overlay_adapter_render_frame.cpp:124`).
- The 120-frame line in `fps_limiter_trace.log` and its short `hook_debug.log` form now report it per window, ahead
  of the wake/stamp blobs (TraceLog formats into `sizeof(buf) - 32` and drops the tail silently), e.g.
  `pacing=paced:120 dedupSkipped:3 impliedMaxFps=144 [DEDUP ESCAPE]`, or `pacing=paced:120 dedupSkipped:0` when
  nothing escaped (`cadence_diagnostics.h`). Integer formatting, once per 120 frames, no per-frame work. Base
  cadence only: at a scaled FG grid one paced callback covers `scale` outputs, so the line prints `scale=<n>`
  instead of a rate, `epoch=first` in a cadence's first window (a restart zeroes the paced count but not the escape
  counter), and a lock-contention escape is reported by the boundary-admission line instead.
- The escape count must be a delta: `applyActiveDedupCount_` is process-cumulative and survives the cap/mode reloads
  that zero `localFrameCount_` (`apply.h:152-165,387-399`, `lifecycle.h:130`), so the first shape of this line -
  cumulative escapes against the cumulative paced count - reported a session's ~2400 escapes against 120 paced frames
  after a cap change and never healed. It now diffs against `statsSnapshotActiveDedup_`, latched per emission like the
  `statsSnapshot*` fields, while the paced side is the emit gate's fixed 120. A window a restart splits would compare
  the new cadence's 120 paced frames against a delta that still holds the previous one's tail, so a cadence's first
  window reports its counts as `epoch=first` and no rate.
- An intended-vs-effective divergence line is not possible in `ce::pacing_health`: the module is a sample ring plus
  a pure classifier with no emitter and no timer (`pacing_health_telemetry.{h,cpp}`), so that line needs a home
  beside the `Pacing health` emitter instead.
