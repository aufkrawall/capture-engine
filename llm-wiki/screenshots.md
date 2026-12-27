# Screenshot Capture And Publication

Last cross-checked: 2026-12-22 (`SelectScreenshotToneMapParams` and `ScreenshotHdrCalibration` switch DWM scRGB HDR screenshots to BT.2408 203-nit diffuse white / 1000-nit floor once `p99.9` proves HDR content, and mark hook HDR and active injected HDR WGC targets as `AbsoluteHdr` directly after `20261222_091900` Witcher 3 WGC darkening on a 400-nit Windows SDR slider; earlier 2026-12-21: Extended Reinhard maxRGB curve; 2026-12-14: `[Screenshot] capture_method` = `auto` | `wgc_monitor` | `wgc_window`; 2026-12-01: `screenshot_include_third_party_overlays`, ABI 79; 2026-10-18: opaque PNGs; 2026-10-13: native FSR screenshot retirement).

Primary sources:
- `common/ipc/shared_defs.h`
- `common/overlay/third_party_capture_policy.h`
- `hook/capture/screenshot_hook.{h,cpp}`
- `hook/ddraw/ddraw_hook_capture{,_frame}.cpp`
- `hook/ddraw/ddraw_hook_overlay_route.cpp`
- `hook/d3d12/dx12_hook_screenshot.cpp`
- `hook/d3d12/dx12_hook_postsl_render_submit.cpp`
- `hook/d3d12/dx12_hook_fsr_screenshot.cpp`, `hook/d3d12/dx12_hook_ffx_proxy_present.cpp`,
  `hook/d3d12/dx12_ffx_suspend_overlay.{h,cpp}` (native FSR no-callback route)
- `hook/d3d12/fsr_screenshot_{composite,policy}.h`, `tests/test_fsr_screenshot_{d3d12,policy}.cpp`
- `captureengine/media/screenshot.{h,cpp}`
- `captureengine/media/screenshot_encoding.{h,cpp}`
- `captureengine/media/screenshot_hdr_encoding.cpp`
- `common/capture/reserved_capture_output.{h,cpp}`
- `tests/test_screenshot_encoding.cpp`
- `tests/test_screenshot_source.cpp`
- `tests/test_screenshot_hook_worker.cpp`

## Summary

Injected screenshots use the current exact shared-memory layout (`SHARED_MEMORY_VERSION`) and the generation-like request-ID protocol introduced with ABI 32. The controller publishes the request ID, pending status, raw path, and a unique completion-event name. The hook copies mapped pixels before returning from the graphics backend and queues one managed filesystem worker. The worker writes a request-bound raw payload to a new `.part` file, flushes and closes it, atomically renames it to `.ready`, publishes the matching result, and signals that request's event. Stale results never satisfy a newer request. A request names the game it is for (`screenshotTargetPid`, ABI 89, 2026-12-26): `CaptureState::PostScreenshotRequest` owns the order in which the fields are written, `ScreenshotRequestFor(pid)` shows it only to that game or its split renderer, and `ClaimScreenshotRequest` hands it out once. Before, whichever hooked game presented next answered. The host waits for the event and the game's process, so a game that ends does not cost the 15-second timeout.

The request state is explicit: request ID, completed request ID, `Idle|Pending|Writing|Succeeded|Busy|Failed`, Windows error, payload kind, raw path, and completion-event name. A busy worker produces an explicit `Busy` result rather than spawning a detached writer or racing the existing task.

Retiring a source or reattaching its PID withdraws the live request ID and wakes the waiter. A matching completed ID preserves the worker's terminal status and payload for that waiter. Posting the next request clears the old completion before publishing its ID, since a restarted controller can reuse the number. Covered by `ScreenshotWorkerTest` and `SourceRetirementTest`.

An image taken from the screen because the hook does not know its colours is one of the same game (`RetakeFromTheScreen`, 2026-12-26): same source attachment as the hook's image, the display while the game fills it, else its window. Both are checked again after the capture, which takes a moment. Otherwise the hook's image is saved as unverified. `TryWgcScreenshot` (`captureengine/media/screenshot_wgc.*`) takes up to three images while Windows does not say what the display shows, keeps the last one and reports it as `colorUnverified`. A hook that attaches withdraws a request addressed to its PID: it was meant for the process that had the id before.

`[Screenshot] color_space=both|auto|bt709` controls the published screenshot rather than the capture source. `both` is the default and publishes an HDR source twice from the one capture: the preserved 10-bit BT.2020/PQ AVIF and the tone-mapped SDR PNG. `auto` preserves an HDR source only as AVIF and writes ordinary SDR as PNG. Explicit `bt709` always publishes a conventional SDR PNG; HDR FP16 scRGB and packed PQ inputs are tone-mapped using the same Extended Reinhard maxRGB curve and negative-channel Rec.2020-to-Rec.709 gamut pull as forced-SDR video. Invalid values log and fall back to `both`. This is independent of `[Video] color_space`.

`[Screenshot] capture_method=auto|wgc_monitor|wgc_window` (default `auto`, profile-overridable) selects how the raw screenshot is captured. `auto` uses the in-game hook when an injected game is active and falls back to desktop capture otherwise (WGC on HDR displays, GDI on SDR). `wgc_monitor` bypasses the hook even for whitelisted injected games and captures the active game's monitor via `WGCCapture::InitForMonitor`, including all third-party and driver overlays (NVIDIA App, AMD Adrenalin, Xbox Game Bar, etc.). `wgc_window` bypasses the hook and captures the active window via `WGCCapture::InitForWindow` (falling back to `wgc_monitor` if no visible window is available). Both WGC modes converge on `CaptureD3D11Texture` -> `SaveRawScreenshot`, preserving native HDR AVIF and Windows-SDR-white-calibrated SDR tone-mapping. `Screenshotter::Take` resolves per-profile overrides from the foreground window first, then the active hooked PID, then global config (`ResolveScreenshotCaptureMethod`).

## Combined HDR And SDR Publication

Both capture routes converge on one `RawScreenshot` before any encoding: the inject hook publishes a raw payload the controller reads back, and WGC/DXGI readback fills the same structure. The combined mode therefore needs nothing from the backends — it encodes the single captured payload twice, so the two variants are pixel-identical in origin and neither route can produce a different pair.

`IsHdrScreenshotSource` decides whether a second variant exists at all, from the payload's declared contract (R10 with BT.2020/PQ, or FP16 with linear scRGB HDR) rather than from storage precision. A capture taken while Windows and the game are in SDR has no HDR variant to preserve, so every policy publishes exactly one PNG for it; the combined mode never fabricates an AVIF out of SDR pixels.

The two encodes run concurrently. The AVIF branch takes the worker thread because it touches no COM, while the WIC PNG writer stays on the caller's already-initialized apartment; a failed `std::thread` construction logs and falls back to sequential encoding instead of dropping a variant. The AVIF pipeline dominates the wall clock by roughly an order of magnitude (about 950 ms versus about 250 ms at 4K per the measurements below), so the pair costs little more than the HDR-only case. Both row-parallel conversions keep their existing bounded worker policy; the brief overlap of two `min(16, hardware_concurrency)` row passes is short relative to the libaom encode that is the actual critical path.

Both variants publish through one `OutputNameSeed` from `ce::capture_output::MakeOutputNameSeed()`, so the pair shares a published name and differs only by extension. Distinct extensions cannot collide under a shared seed, and the ordinary collision-retry loop still applies. A partial result is reported as a failure — the log names which variant failed — but whatever did publish is already a complete, atomically renamed file and is kept rather than deleted. `TakeScreenshot` returns a `ScreenshotResult {saved, paths}` (2026-10-19, library M6): `paths` lists the published files as UTF-8, HDR AVIF first then SDR PNG (`PublishedScreenshotPaths`), empty when nothing published, and non-empty with `saved == false` for that kept partial variant. The controller logs the collapsed paths; notification behavior is unchanged.

## Raw Payload ABI

`ScreenshotRawHeaderV2` is an exact 64-byte packed header with magic `CSR2`, version 2, header/payload/total sizes, dimensions, row pitch, pixel format, color encoding, and request ID. Supported pairs are:

- BGRA8 or RGBA8 with sRGB.
- R10G10B10A2 with BT.2020/PQ.
- R10G10B10A2 with SDR BT.709/G2.2 or sRGB.
- RGBA16F with linear scRGB, distinguished as HDR scene content or an SDR presentation.

**Published screenshots are opaque; the payload's alpha is never image data.** A swapchain's alpha is ignored by
scanout and DWM and GDI leaves it undefined, but until 2026-10-18 the 8-bit BGRA/RGBA path copied it into the 32bpp
PNG. BioShock Infinite x86 DX11 (`20261018_020443`) keeps stale loading-screen UI in its back buffer's alpha, so its
screenshots viewed washed out and partly transparent with ghost "Loading..." text. `ConvertSdrToTightBgra()` writes
alpha 255 for every format and logs `[Screenshot] Source alpha ignored: N of M pixels not opaque (min alpha A)`;
`SavesEightBitSourcesOpaqueWhateverTheirAlpha` decodes the PNG through WIC (fails without the fix).

Both producer and consumer require dimensions `1..16384`, checked 64-bit size arithmetic, a format-aligned row pitch no smaller than the packed row, bounded extra pitch, an exact payload size, and an exact file size. Reads must be complete. Corrupt, truncated, mismatched-request, unknown-format, and overflowed payloads are rejected before allocation or encoding.

## Encoding And Color

- SDR payloads are encoded through WIC as PNG.
- SDR R10 is converted from its declared G2.2 or sRGB transfer to a normal sRGB PNG; SDR FP16 is interpreted as linear Rec.709 and converted directly to sRGB. Neither is mislabeled as HDR merely because its storage has 10-bit/FP16 precision.
- HDR payloads are converted under strict floating-point flags into `YUV444P10LE` and encoded as AVIF with source-built `libaom-av1`.
- Packed R10 input is treated as full-range BT.2020/PQ RGB and converted directly to full-range BT.2020/PQ YUV.
- FP16 scRGB is interpreted as linear BT.709, transformed to linear BT.2020, scaled at 80 nits per scRGB unit, then encoded with ST.2084 before YUV conversion.
- AVIF uses still-picture/realtime mode, `cpu-used=8`, `crf=8`, row multithreading, up to 16 explicit workers, resolution-aware tiles (4x2 at 4K), and BT.2020/PQ metadata. The lower CRF offsets the faster search with higher fidelity and a modest file-size increase. Every codec, mux, packet-write, drain, trailer, and close result is checked.
- HDR-to-PQ/YUV preparation uses the same bounded row-parallel worker policy as HDR-to-SDR. This is especially important for FP16 scRGB, whose exact Rec.709-to-Rec.2020 and ST.2084 math otherwise performs several expensive power operations per component on one thread.
- Forced-SDR screenshots and forced-SDR video share one HDR-to-SDR contract in `common/graphics/hdr_tonemap_policy.h` (consumed directly by `captureengine/media/screenshot_encoding.cpp`, mirrored in HLSL by `mediaengine/video/video_color_conversion_shader.h`, and cross-checked within ±1 LSB across HDR10 PQ and scRGB fixtures by `tests/test_hdr_tonemap_parity.cpp`). Both use Extended Reinhard (`f(x) = x * (1 + x / w^2) / (1 + x)` with `x = max(R, G, B) / whiteNits`, `w = srcPeakNits / whiteNits`) after pulling out-of-gamut negative Rec.709 channels toward luminance. On CPU screenshots, 10-bit PQ decode uses an exact 1024-entry LUT (`DecodeSt2084Code10`) and 8-bit sRGB quantization uses an exact 255-threshold LUT (`QuantizeLinearToSrgb8`), eliminating per-pixel `std::pow` on `R10G10B10A2` inputs (~100 ms at 4K on 16 workers, down from ~543 ms). Full-frame integer histogram peak analysis (`ResolveFramePeakStats` + `SelectScreenshotToneMapParams`) selects **both** `whiteNits` and `peakNits` together: for `ScreenshotHdrCalibration::DwmComposedAuto` scRGB captures (WGC desktop/window/retake), pure-SDR desktop frames (`p99.9 <= sdrWhite * 1.05`, ignoring stray 1-pixel outliers) stay at `white = peak = sdrWhite` (`w = 1.0` → exact 1:1 SDR so white windows stay `#FFFFFF`), frames in `(1.05 * sdrWhite, 1.05 * sdrWhite + min(0.45 * sdrWhite, 100))` smoothly blend both `white` and `peak`, and genuine HDR frames (`p99.9 >= hdrThreshold`) switch both `white` (`203 nits` BT.2408) and `peak` (`max(1000, min(p99.9, 10000))`) to absolute HDR calibration because DWM only scales SDR windows by `DISPLAYCONFIG_SDR_WHITE_LEVEL` and passes HDR swapchains through in absolute nits (session `20261222_091900`: Witcher 3 WGC on a 400-nit Windows SDR slider previously used `white=400, peak=1600` vs hook's `white=203, peak=1000`). Direct swapchain HDR captures (hook HDR10 PQ and native scRGB) and WGC captures targeting an active injected HDR game (its window, or the monitor it fills according to `ProcessFillsMonitor`, asked before the capture and regardless of focus) pass `ScreenshotHdrCalibration::AbsoluteHdr` so even dark HDR scenes (`p99.9 < sdrWhite`) stay on BT.2408 203-nit white. Forced-SDR video never looks at a frame's brightness (zero pulsing); what it does instead: [recording-output-paths.md](recording-output-paths.md), "Forced-SDR video". PNG color metadata is written as full-range RGB/BT.709/sRGB.
- `screenshot_include_overlay` decides *where* in the Present the D3D12 copy is taken, not whether a copy is filtered afterwards. Whoever draws the overlay owns that ordering, and under DLSS/FSR frame generation that is the PostSL callback — which runs **earlier in the same Present than `ProcessFrame`** (`ExecuteStartupRouting` precedes `ExecutePresentCore`). So when `PostSLOwnsThisFramesOverlayDraw()` is true, both variants are taken inside the PostSL submit chunk: the overlay-free copy immediately ahead of the overlay list on the same queue, the overlay-included copy after it. `ProcessFrame` yields both to PostSL in that case; taking the overlay-free shot from `ProcessFrame` captured a backbuffer the overlay was already drawn into (session `20260818_205615`). The submit chunk has sixteen mutually exclusive submit branches, and `ScreenshotPresentThreadPolicyTest` asserts every one of them is immediately preceded by the capture call for the same queue.

DLSS-G suspension changes who owns a particular Present without immediately retiring the proven PostSL backend. The global PostSL active/confirmed latches therefore are not sufficient screenshot evidence: a cutscene cooldown or a contended render lock can make that callback return before it submits, and yielding solely from those latches strands the pending request. Inside a real presented-output callback PostSL still owns ordering; after it returns, ProcessFrame yields only when that same Present records a successful inactive PostSL draw. Otherwise ProcessFrame takes the still-pending request on its live route. The overlay-included tail rechecks that the request remains Pending after `ProcessFrame`, preventing an in-ProcessFrame fallback callback from submitting the same request twice.

`screenshot_include_third_party_overlays` (default `true`, ABI 79) answers the same ordering question for *foreign* injected overlays rather than CE's own: set to `false`, the pending request is served at the frame's first third-party overlay draw/submit, before that overlay's GPU work is forwarded, and the Present site then skips its own copy for that request (`common/overlay/third_party_capture_policy.h`). A frame in which no third-party overlay drew still takes the copy at the Present site, so a request is never dropped, and post-processing runs once ahead of the pre-overlay copy so the same image is never processed twice. Because that snapshot precedes CE's own overlay composite, excluding third-party overlays **takes precedence over `screenshot_include_overlay=true`** on a frame where a foreign overlay draws first - CE's own overlay is absent from that shot too - while a frame without a foreign overlay draw still includes CE's own overlay under `screenshot_include_overlay=true` exactly as before. WGC/DXGI Duplication read the composited display and cannot exclude a foreign overlay drawn into the game window. The policy, the caller classifier and the per-API routing are in [dx12-overlay-third-party-coexistence.md](dx12-overlay-third-party-coexistence.md).

Injected overlay pixels must already obey the captured swapchain contract. Session `20260719_214733` showed the CPU screenshot tone map correctly retained the game while a secondary DX12 adapter had written sRGB endpoints directly into the PQ target; those nominal 10,000-nit saturated pixels were necessarily gamut-compressed toward white. Synchronizing that adapter's HDR/format state fixes the producer. A deterministic packed-RGB10 fixture proves correctly encoded 320-nit Rec.709 green returns as saturated SDR green with opaque PNG alpha.

**Held D3D12 screenshot: one owner of the request, prepared before any GPU work** (`dx12_held_screenshot.cpp`,
`PreparedDx12Screenshot` in `hook/capture/screenshot_hook.h`). With CE's overlay included and foreign ones excluded, the
clean back buffer is copied at the foreign overlay's submit and read back after CE's overlay pass drew onto the copy.
`Prepare()` claims the worker slot and the request (status `Writing`, so `GetPendingScreenshotRequestId` is 0 for every
other route) and records the readback *before* the copy is submitted; `Submit()` only queues it. The readback retains
the texture, its list, allocator and RTV heap until its fence completes. Only the holding thread's Present ends the hold;
another thread may take it once its request is no longer current.
Until 2026-12-11 the request stayed `Pending` while held. PostSL submits CE's overlay under DLSS-G and serves an
overlay-included request right after it, without consulting the frame's capture marks, so it read the back buffer - foreign
overlay included - and took the only slot. The held readback was refused `Busy` (`Hook request 1 failed (wait=0 status=4
error=170)`, hook log `req=1 queued=0`) and the held objects were released under the GPU: `DXGI_ERROR_DEVICE_HUNG` on the
next work of `nv.sl.dlss_g.cmdQ.pacer` (Talos, DLSS-G 4x, Steam + ReShade + OptiScaler, session `20261211_092313`). No
recording is needed to reach it. `FlowThirdPartyCaptureFG.AScreenshot*` covers every FG route; on the old code the DLSS
ones die on the debug layer's in-flight final-release (id 921) and allocator-reset (id 552) errors.

PNG/AVIF encoding occurs in an owned `.part` reservation. After flush and close, that exact file is moved atomically to a fresh collision-safe `.png`/`.avif` name without ever exposing a zero-byte final-extension placeholder. A destination collision is preserved and retried under a suffixed name; no existing output is replaced. Success notification occurs only after publication, while a failed capture now produces an explicit red `Screenshot failed!` notification in both pseudo and inject overlays instead of looking like an ignored hotkey.

## Native FSR No-Callback Route

Native FSR frame generation with AMD owning the swapchain (no app present callback) draws CE's overlay through the
UI-resource route (`active-ui-resource`) or the topmost same-batch route. On that route the presenter-thread
`DetourPresent` takes `kSkipBundleCovers` and runs neither `ProcessFrame` nor PostSL, so none of the servicing points
above ever sees the request. Before this route had its own servicing, the request stayed Pending until the 15-second
hook timeout (`Hook request N failed (wait=258 ...)`: 258 is `WAIT_TIMEOUT`), then the GDI desktop fallback ran in
about 1 s (session `20261012_194528`, GTA5 Enhanced, SDR `B8G8R8A8_UNORM` swapchain).

`DX12_ServiceFSRNoCallbackScreenshotIfPending` (`hook/d3d12/dx12_hook_fsr_screenshot.cpp`) services the request from the
FFX proxy-present prework on the game thread, before the overlay composite writes CE onto the game's UI resource:

- Scene: the proxy backbuffer (the application frame), `PRESENT -> PIXEL_SHADER_RESOURCE -> PRESENT`.
- UI: the registered game UI resource in its FFX state, excluding the CE substitute (overlay storage, not HUD). Blended
  with straight alpha, `ui.rgb * ui.a + scene.rgb * (1 - ui.a)`, or with premultiplied alpha,
  `ui.rgb + scene.rgb * (1 - ui.a)`, according to `g_CachedFFXUiFlags` / `kUiCompositionUsePremulAlpha`.
- Post-processing: `RecordPostProcess` appends the configured sharpen/display-gamma pass to the completed scene/UI
  composite's command list, before closing/submitting it. This applies independently of overlay inclusion; HDR
  gamma-only requests remain passthrough. Borrowed recordings are abandoned if the list cannot be submitted.
- Overlay (when `screenshot_include_overlay` is set): `ce::dx12_ffx_suspend_overlay::RenderWithOutcome` with `reservedSlot = true`
  on the renderer's reserved slot `kScreenshotSlot = kFrameSlotCount - 1`. Backbuffer-indexed and inline final-batch
  slots stay below it. The renderer accepts proven views of the same device and caches the validated view pair.
  It submits the prepared composite and overlay together once the slot is ready. An in-flight slot defers the request
  (at most 60 Presents) without submitting the composite. An incompatible device or failed recording ends the request.
- Readback: the existing `SaveDX12TextureAsScreenshotRaw` path, asynchronous and completed by the worker.
- Lifetime: each capture's command lists, heaps, pipelines and target are retained in `RetiredCaptures` before ECL;
  the post-submit guard allocates no retention storage. The same queue signals a retirement fence after the last
  submission. `GpuCompletion` requires both a successful signal and its completed value; failed signals retain the
  generation until device removal (`UINT64_MAX`). Collection runs on every Present, and pending references survive
  loader-lock destruction. Never-submitted entries are removed immediately. The swapchain backbuffer
  and the game's UI resource are not retained: holding a swapchain buffer reference past submission makes the game's
  `ResizeBuffers` fail, so their local references end on return, as in the normal screenshot path.

Invariants: nothing waits on the GPU on a Present path; the owner queue is the game queue, never AMD's FG queue;
nothing runs unless a request is pending. `FSRScreenshotPolicyTest` (`tests/test_fsr_screenshot_policy.cpp`) pins the
prework order, the reserved slot, no GPU waits, failed/successful signal completion, constant wiring and processing
before overlay inclusion. `FSRScreenshotD3D12Test` uses the production composite shader and pipeline defaults
(`hook/d3d12/fsr_screenshot_pipeline.h`) on WARP. Disabled blend/depth/stencil stages carry valid enum defaults;
the pixel tests cover both alpha conventions and absent/transparent UI, and verify gamma/CAS/RCAS with/without overlay plus
disabled/HDR passthrough. Restoring the defective completion/blend/processing behavior makes its targeted
regression fail. Diagnostics use `ChangeGate`: queued records name `uiAlpha` and `postProcess`; signal failures name
retained resources. No per-Present noise is added.

Open questions and gaps:

- The presenter fallback (`!proxyDriving`, FFX proxy hook not live) still does not service requests; they stall to the timeout.
- WARP verifies the registered alpha equations and SDR post-processing; actual HDR blending and AMD's displayed
  output still need live hardware comparison.
- The composite is the application frame, like the DLSS PostSL path. Alternate interpolated frames are not captured.
- Hardware validation is pending: no GTA FSR FG run has exercised this path yet.

## Backend Invariants

Review on 2026-11-06: `DX12DeviceIdentityTest.AStaleProbeOnTheOtherDeviceProvesNothing` failed when run alone because
the other device's stale `1` matched the first counter value. `dx12_device_identity::Compare` now writes and reads a
probe and its complement before accepting shared private-data storage; it removes its probe on every exit. The test
forces the first-read collision regardless of test order. Two matching reads of different values are required, so a
stale single value cannot admit an unsafe cross-device screenshot copy. Existing device-relation logging diagnoses
rejections; no frame-path work or logging was added.

DirectDraw/Direct3D 7, D3D9, D3D10/11, D3D12, OpenGL, and Vulkan all route mapped pixels through the same request-ID worker boundary. DirectDraw consumes the request at `ComposePresentation`, before the runtime publishes the selected Flip/blit image. Standard BGRX32, BGR24, RGB565, and RGB555 surfaces convert directly to opaque BGRA8; unusual or non-lockable layouts use a one-request GDI DIB fallback. Both routes release the surface before queuing owned pixels, and neither waits for encoding. `screenshot_include_overlay=true` reads after the native or CPU overlay; `false` restores any still-matching CPU composite, reads first, then redraws for the screen. A pending excluded request suppresses the native D3D7 `EndScene` draw for that frame. If the request arrives after native pixels were already written, it remains Pending for the next real frame rather than publishing the wrong variant. Recording and screenshot inclusion phases are selected independently.

**The D3D12 readback is asynchronous and must stay that way**: the render thread records the backbuffer copy, submits it on the queue it is already presenting on, signals a fence and hands the resources to the worker. Waiting there froze the game outright under DLSS frame generation (session `20260818_172155`) — the copy rides the game's own swapchain queue, which a frame-generation runtime only drains once its presenter thread makes progress, and that thread cannot progress while the present call it drives is blocked inside our hook. The producer therefore reserves the single worker slot *before* recording anything, so a submitted copy can never be stranded by a busy queue; the worker waits on the fence in one-second slices, checks `GetDeviceRemovedReason()` between them, and strands (never releases) resources a live GPU may still be reading. The D3D12 producer reads the device from the exact current swapchain resource, retains the selected queue for the submission, and rejects a queue on another device; it never combines a transition-stale global device with a fresh proxy backbuffer. "Another device" is decided by `dx12_device_identity.h`, not by COM identity alone: W3 with Streamline, ReShade, OptiScaler and Steam (session `20261106_195839`) failed every in-game request at the old identity check and fell back to WGC, with both interfaces leading to one device. Private data written through one interface and read through the other proves one device; two real devices keep separate stores, and a view that keeps private data to itself reads as different, which is the safe side. The readback is built from the queue's device view because its command list goes to that queue. Which interface W3 hands out is still unproven: `DX12: D3D12 screenshot sees two device interfaces` names both and their owning modules. The no-callback FSR route accepts the same device relationship when selecting its owner queue and drawing the screenshot overlay. PostSL passes the live base swapchain into this helper rather than retaining an already-released `IDXGISwapChain3` interface. The other backends still copy their mapped pixels before the backend returns, and the mapped memory is never referenced after that. There is no file-size polling, stable-size heuristic, fixed sleep, unchecked BMP parsing, or replace-existing write to an unreserved destination.

Modern inject backends resolve the presentation contract rather than the texture format alone: successful DXGI `SetColorSpace1` calls distinguish SDR R10, HDR10/PQ R10, and linear scRGB; Vulkan uses the swapchain's `VkColorSpaceKHR`. The WGC fallback passes the captured frame's HDR state into R10/FP16 payload classification. Unsupported format/color-space combinations fail instead of publishing a wrong-color file.

**An untracked DXGI colour space is either certain SDR or unknown (2026-12-12, hardware pending).** DXGI has no colour-space getter, so CE knows only the `SetColorSpace1` calls it intercepted. Session `20261212_092059` (late attach to a Vulkan HDR title on NVIDIA's DXGI transport) logged `format=24 tracked=0 colorSpace=0 encoding=SDR-G22-P709 isHDR=0`: HDR10 pixels published as one washed-out PNG, no AVIF. `hook/present/dxgi_color_space_knowledge.cpp` notes at every creation hook whether CE sees all `SetColorSpace1` calls on the new swapchain from then on (`NoteSwapChainCreated`, private data; hook installed, or the chain is wrapped; 2026-12-26). `ClassifyColorSpaceKnowledge`: tracked, default (nothing tracked, watched since its creation) or unknown (everything else; one `first met after N Presents` line per chain). Until 2026-12-26 a first intercepted Present with count 0 was enough for "default", but a game can set HDR10 between the creation and its first Present. `IsColorSpaceAmbiguous` is true for unknown R10G10B10A2 (10-bit SDR exists, so the encoding stays SDR and nothing is guessed from format or pixels) and for FP16 without a declaration: that is linear scRGB, the default Windows documents for it, but HDR on an HDR display only, so it is reported as `UndeclaredScRgb` and media decides by the display (2026-12-26; a rule that took it for HDR everywhere had been reverted because video records it as linear SDR on an SDR display). `SetColorSpace1` calls are recorded while the hook is dormant too: a game that switched HDR with CE closed used to keep its old, seemingly tracked colour space. `ResolveSwapChainPresentationContract` carries the flag into `ScreenshotRawHeaderV2::flags` (`kFlagColorSpaceUnknown`, the former always-zero `reserved32`; unknown bits still invalidate the header). Media (`ShouldRetakeHookScreenshotFromComposedDesktop`) retakes FP16 always and 10-bit images when the source monitor is HDR from WGC - the composed desktop has true colours for HDR10 and 10-bit SDR alike, overlays included; a 10-bit image on an SDR monitor is saved as SDR. A monitor Windows does not describe counts as possibly HDR (`display_color::Mode::kUnknown`), and without a settled encoding the image is announced as unverified. When the retake fails, the hook image is saved: a 10-bit one with `OverlayNotificationType::ScreenshotSavedColorUnverified` (22), "Screenshot saved (colors unverified)", an FP16 one as what the monitor shows (`SettleUndeclaredScRgb`: HDR, or `LinearScRGBSdr` and one PNG; the hook always marks it `LinearScRGB`, which published an SDR game as an HDR AVIF). A later `SetColorSpace1`/forwarded colour space ends the uncertainty. Tests: `DxgiColorSpaceKnowledgeTest.*`, `ScreenshotRawHeaderTest.AcceptsTheColourSpaceUnknownFlagOnly`/`OnlyAnUnknownColourSpaceOnAnHdrDisplayIsRetaken`, `ScreenshotterTest.AnUnverifiedColourCaptureSaysSo`. The overlay on such a chain still draws as SDR (logged as `HDR UNKNOWN` in the DX12 colour log).

When the hook of an HDR game does not deliver, the fallback of `auto` (GDI on a display known to be SDR, otherwise WGC) photographs the display the game is on, which until 2026-12-26 was always the primary one. It still shows the game, so it asks before the capture whether the game fills that monitor (`HdrGameFillsMonitor`) and calibrates like the explicit WGC methods (`SaveWgcScreenshot`; log `using WGC readback (hdrGame=1)`). Until 2026-12-22 it judged by the frame's brightness only, so a dark scene got the Windows slider's white.

Desktop fallback must not wait 15 seconds merely because the injector service exists. The host validates the shared mapping and skips the hook request immediately when `GetSourcePid()==0` or when the source PID is no longer alive. The hook sets `sourcePid` but dies with its process, so a stale PID after a game exit would otherwise block the desktop fallback for the full 15-second hook timeout (session `20260809_165328`: hook screenshot in Robocop OK at 16:53:51, game exited 16:54:00, desktop screenshot 16:54:07 stalled until `Hook request 2 failed (wait=258 ...)` at 16:54:22). `TryHookScreenshot` now verifies source-process liveness before publishing a request (protected sources that deny even the limited query are treated as alive) and resets the request protocol state; the injector also clears the stale hook identity when it detects the source exited, and a failed/timed-out hook request resets the full protocol state so a later injected game never inherits a stale Pending/Writing status. HDR desktop fallback uses WGC. A split-device WGC frame is a consumer-side shared texture published at keyed-mutex key 1: screenshot readback queries the texture's owning D3D11 device/context, acquires key 1 before `CopyResource`/`Map`, and releases key 0 afterward. Using the bootstrap device or omitting mutex ownership can report a successful readback of the allocation's initial all-black contents.

## Diagnostics And Tests

`FlowScreenshot.*` serves real requests in the hook on a WARP game: native swapchain, DLSS-G with and without the overlay, no-callback FSR, and back-buffer and queue device views (the view scenarios failed before `dx12_device_identity.h`). `DX12DeviceIdentityTest` covers the comparison itself. `ScreenshotHookWorkerTest` covers successful `.part` to `.ready` publication and worker failure. `ScreenshotReservationTest`, `ScreenshotDx12ReadbackTest` and `ScreenshotPresentThreadPolicyTest` cover the exclusive worker reservation, single-owner readback move semantics, the producer never waiting or mapping, the DirectDraw presentation request handoff, the worker's sliced wait, every PostSL submit ordering branch, suspended-output fallback ownership, and exact resource/queue device validation. `DDrawPresentPolicyTest` covers before/after-overlay selection, all independent recording/screenshot inclusion combinations, and native-sidecar suppression for an excluded screenshot. `ScreenshotEncodingTest` covers header validation, exact/truncated reads, dimension and size boundaries, deterministic SDR/PQ/scRGB conversion, correctly encoded saturated overlay color, the bounded AVIF thread/tile plan, and publication failure. `ScreenshotColorTest` additionally covers HDR-source classification (ten-bit and FP16 SDR presentations are not HDR), the combined mode publishing a paired AVIF/PNG with one shared stem and no third file for both packed-PQ and scRGB HDR captures, and the combined mode publishing exactly one PNG for an SDR source. `ScreenshotAvifTest` decodes a produced AVIF and verifies dimensions, 10-bit 4:4:4, BT.2020/PQ metadata, and bounded pixel error. `ReservedCaptureOutputTest` proves placeholder-free atomic publication plus collision retry without changing the existing file.

Build `0.1.5116` was validated live on the HDR desktop. Native `auto` produced a non-black 3840x2160 AVIF with AV1 High, `yuv444p10le`, full-range BT.2020-NCL/PQ metadata and a visually correct decoded tone-map preview. Forced `bt709` produced a visually correct 3840x2160 RGBA PNG with full-range RGB, BT.709 primaries and sRGB transfer; the 16-worker 4K CPU tone-map took 57.833 ms and the full WGC-readback/conversion/PNG publication completed in about 450 ms. Both modes logged keyed-mutex acquisition, and the idle injector caused no hook wait.

Session `20260719_221759` exposed two independent latency/UX failures. Its first forced-SDR screenshot completed the 4K tone map in 161.672 ms but failed during the old combined WIC/flush/`ReplaceFile` publication path, so no success notification could appear. The native HDR request reached the encoder at 22:19:44.076 and published at 22:19:59.377, blocking the controller for 15.3 seconds. The new path logs WIC stage/HRESULT, flush Win32 status, HDR-to-PQ time, AVIF encode time, and total time separately. An offline same-frame-class benchmark encoded the old quality profile at 2.864 seconds/2.16 MB; realtime CPU-8 CRF-8 completed in 0.950 seconds/3.24 MB and improved average decoded PSNR from 46.73 dB to 49.51 dB. Fresh end-to-end timing remains a manual runtime check per the user.

## Open Questions / Stale-risk

- Fresh runtime validation is still useful across injected graphics backends and overlay-included HDR game screenshots. Per the user, the remaining inject check is manual; no more interactive test applications should be launched by an agent for this task.
- AVIF interoperability should be rechecked whenever FFmpeg or libaom is upgraded; the source-built encoder and its 4:4:4 capability are part of the packaging contract.
- Native AVIF is high-quality lossy (`crf=8`), not mathematically lossless, and forced-SDR PNG is an 8-bit output. Neither path promises that a hostile synthetic gradient can never reveal quantization; the live checks establish correct color/metadata and absence of the prior black/channel-corruption failures.
