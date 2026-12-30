# llm-wiki Index

Last cross-checked: 2026-10-02 (rewritten as a routing table; per-page detail lives in each page's own header;
the previous paragraph-per-page catalog is in git history before commit "docs: compact agent docs").

`llm-wiki` is derived documentation for agents and maintainers, not the implementation: when wiki and
code/tests/build scripts disagree, the code wins - fix the page and note it in `log/recent.md`.

## How to read

1. Code location: `repo-map.md`. Session logs: `python tools/log_digest.py <session-dir>` first.
2. One or two topic pages from the tables below. **KB** is the page size (2026-10-02): pages over ~60 KB
   cost 15k+ tokens - read their headings first and jump to the section you need.
3. `log/recent.md` for what changed in the last days; archives (`log/archive-*`, `log/README.md`) only for history.

DX12 overlay/injection/FG work needs, in order: `dx12-injection-bootstrap.md`,
`dx12-overlay-third-party-coexistence.md`, `frame-generation/guardrails.md` (search it, do not read it whole),
`overlay-fg-status.md`, `present-interposers.md`; case studies only for precedent.

## Workflow and code

| Page | KB | What it answers |
| --- | ---: | --- |
| `repo-map.md` | 12 | where each subsystem lives, binaries to sources, build units, high-risk areas |
| `webui.md` | 17 | the loopback web UI: sources, launch matrix, handshake, request gate, event stream, server loop and threads, idle shutdown, diagnostics, the pages and their settings, the Games page, what is not implemented yet and the state of the web UI plan |
| `webui-settings-fields.md` | 3 | the settings fields: numbers with units, words or a custom value, what is refused before Apply, and which runtime parser each spelling follows |
| `webui-library.md` | 6 | the Library page: the three settings folders as one grid, the capture time a name carries, HDR AVIF + SDR PNG pairs, the lightbox and its two transport paths (native Range, MSE pieces), the track statement, the three file actions and their routes, the thumbnail route and the tests |
| `webui-agent.md` | 53 | the desktop-user agent: its process, the pipe and its DACL, path confinement and the read-only settings file, the fourteen op bodies (list_windows included), the launch and media segment operations, the discovery scan and the Games page's wire |
| `refactor-roadmap.md` | 9 | refactor rules (mechanical vs behavioral waves, fingerprint proof), wave status, controller C API and media DLL ABI contracts (2026-10-05), library plan; Present-chain/HDR flow coverage and stand-in limits (2026-11-11), flow scenario geometry (2026-11-12) |
| `refactor-contracts.md` | 45 | implemented core ownership, glossary, source/test anchors, locality comparison and pending validation (2026-10-05) |
| `architecture-debt-plan.md` | 42 | parallel graphics/media/build debt and hardware validation; D8/D9/D13 superseded by library plan (2026-10-08) |
| `library/README.md` | 4 | canonical library-first plan and M0-M11 milestone status (adopted 2026-10-08) |
| `library/02-target-architecture.md` | 17 | runtime/client topology, deep module boundaries, threading and process effects |
| `library/03-public-api.md` | 26 | versioned C API and C++ wrapper specification; `include/cengine/cengine.h` (shipped in `sdk/`) is authoritative |
| `library/04-runtime-modules.md` | 24 | runtime module contracts, migrations and interface tests |
| `library/05-frontend-and-role-host.md` | 8 | frontend conversion, role dispatch and migration hazards |
| `library/06-milestones.md` | 15 | ordered commit series, acceptance criteria and gates |
| `library/07-testing-and-verification.md` | 8 | interface/ABI/external-client tests and depth metrics |
| `library/08-decisions-and-open-questions.md` | 10 | library decisions, rejected options and prerequisite evidence questions |
| `library/09-in-process-engine.md` | 20 | phase 2: engine in the client process by default, helper processes optional (M12-M19), effort and branching |
| `library/10-phase2-audit.md` | 10 | phase 2 audit (M12): role globals, process-wide effects, teardown, two-session collisions, package paths, loopback worker |
| `library/11-helper-isolation.md` | 36 | phase 3 (M20-M26, implemented in code 2026-10-21, hardware runs pending): app back to helper processes, in-process coverage, recording recovery, FFmpeg isolation, per-app audio, client-image helpers (DR-51), native sensors |
| `library-delivery.md` | 8 | source-backed v1/child/config prerequisites; delivery order superseded by library plan (2026-10-08) |
| `architecture-inventory.md` | 12 | D0 module inventory, bounded ownership traces, repeatable coupling measurements and exact pending evidence (2026-10-06) |
| `frame-generation/ngx-flow-lifecycle.md` | 6 | D1 intercepted NGX fake, resource/status scenarios, production mutations and pending cold-start/SDK retirement evidence (2026-10-06) |
| `transaction-and-retirement-invariants.md` | 9 | Present pacing, CPU/GPU retirement, audio/time boundaries, override environment ownership and bounded PE/crash invariants (2026-10-12); live hardware scenarios pending |
| `dx12-queue-dispatch.md` | 24 | private queue/device/Present-vtable dispatch, native D3D12 queue ECL/Signal inline hooking (2026-11-21), native translator discovery, frontend Release lifetime, nested caches and refused-slot retry (2026-10-16), real-hook regressions and pending provider/callback lifetime work |
| `build.py.md` | 89 | build/gate flags, lint/sanitizer/clang-tidy ratchets, toolchain, dependency provenance, stable releases |
| `stable-release.md` | 9 | release-stable job, `tools/stable_release.py` preflight/dispatch, shared source cache and git mirrors, toolchain closure proofs, machine build lock, failure history |
| `binary-size.md` | 5 | what makes each shipped image big, how to measure it, enforced image size invariants, open size decisions (2026-10-21) |
| `codestyle.md` | 8 | style and tooling rules, no whole-file formatters, split rules |
| `code-structure.md` | 20 | deep modules, dependency and composition rules, test seams, ownership, public C-API rules (libcengine) |
| `changelog-guidelines.md` | 8 | CHANGELOG / release-note rules and `tools/manage_changelog.py` |
| `regression-testing-and-logging.md` | 112 | test expectations, background log writer (2026-12-18), complete log records, shared ring/restart protocol and commit-driven logger wakeup (2026-10-27), raw timing residual diagnostics (2026-10-27), log metering ownership (2026-10-04), foreground freeze deadline (2026-10-28); first-chance dump policy records `0xC0000420` instead of dumping it (2026-11-30) |
| `secret-leak-prevention.md` | 11 | mandatory staged/message and exact-commit/metadata secret checks, manual fallback and remediation (2026-10-05) |
| `debug-tools.md` | 29 | log digest, dated recording windows/ingress aliases (2026-10-10), tool paths resolved from the AppData discovery manifest instead of the page (2026-12-02), WoW64 dumps, DX12 DIAG, DRED, debug layer |
| `debug-tools-security-audit.md` | 26 | binary/dependency security-audit tooling |
| `known-debt.md` | 9 | accepted debt and falsified audit findings |
| `fuzzing.md` | 6 | libFuzzer harnesses, corpora, `--run-fuzz` |
| `current.md` | 8 | one line per major change up to 2026-09-15 with its topic page (full text archived) |

## Injection, IPC, process model

| Page | KB | What it answers |
| --- | ---: | --- |
| `startup-runtime-overrides.md` | 31 | static Streamline imports, two-phase takeover, import ownership/publication gates, OTA policy, UTF-8 paths, rollback diagnostics and acknowledged loader-init APC loads (2026-10-14; live retest pending) |
| `dx12-injection-bootstrap.md` | 71 | startup/late injection, late attach to Vulkan/OpenGL sees the driver's DXGI transport (2026-12-12), provider/ETW handoff, native image notification ownership and loader-return coalescing; late native-DXGI retry admission and Mirror's Edge/DXUP/Steam live startup (2026-11-06), IPC ownership, Vulkan layer membership, resident-hook reconnect and peer quiescence |
| `process-ipc.md` | 24 | private child channels, child doorbell for command latency (2026-10-18), shared-memory ABI publication, terminal-output worker shutdown (2026-10-12), media stop/finalize, log routing; encoder texture export off the codec lock (2026-11-07) |
| `elevation-and-startup.md` | 8 | elevation service broker, delayed-sample retention (2026-10-13), install-folder runtime/migration, UAC ownership, autostart |
| `installer.md` | 9 | setup/uninstaller payload, transactional replace, config.ini handling |
| `configuration.md` | 39 | config sections and aliases, profiles, the settings schema with its flags and section families, the API 2.3 introspection contract, the `[UI]` keys (2026-12-05), overlay/sensor selectors, reload, encoding |
| `window-heartbeat.md` | 8 | opt-in background presentation-stall recovery: elevation service or own ETW session, move/resize ladder, profile-reload identity refresh and cancellation/shutdown restores (2026-11-04); nudge effect and own session unverified on hardware |
| `third-party-dll-loading.md` | 27 | Configured tool/custom DLL loading; resident-runtime replacement, cached graphics exports and proxy tail-call safety; Vulkan probe ownership; GTA native D3D11 crashed on DXVK adapters from CE's interop (0.1.7345) and Epic's overlay (0.1.7347): resolver fix, interop guard, System32 D3D10/11 adapter guard; DXVK hides NVIDIA GPUs; D3D12 SetFlipConfig -> VK_NV_present_metering bridge for vkd3d (ICD refused it on the first run; driver feedback now reaches the generator); tool-thread suspension and foreign-entry ownership |

## Overlay, frame generation, present path

| Page | KB | What it answers |
| --- | ---: | --- |
| `overlay-rendering.md` | 114 | startup prime removal (2026-11-11, hardware pending); FSR final-batch anchors only on the swapchain's own queue (2026-11-12, after the GTA crash), on a nested presenter's own copy there (2026-11-12, hardware pending); the four overlay layouts and the panel module, fonts and atlas sizes (2026-11-05, hardware pending), graph, DX12 uploads, PC latency, DirectDraw/D3D7 paths, HDR; presentation binding (2026-10-09); uncounted Presents capturable without a generator (2026-10-19); PC latency epochs follow the generator, not its factor (2026-10-25) |
| `overlay-host-telemetry.md` | 13 | host CPU/GPU/RAM telemetry, adapter identity, the LibreHardwareMonitor bridge and its library load (2026-12-28), sensor selection, delayed-sample retention (2026-10-13) |
| `dx12-overlay-third-party-coexistence.md` | 97 | foreign hook chains, late-follower admission and late injection routing (2026-10-12), deep/bypass interception incl. x86 (2026-10-17), CE drawn last at the Present under FSR FG (2026-12-26, hardware pending); game-folder DXGI factory proxies and stack-originator creation identity (2026-12-15); third-party overlay capture exclusion across all 8 hooked APIs (2026-12-01, ABI 79 opt-out, canonical contract); CE's overlay on held clean copies (D3D12 incl. screenshots and FG routes, D3D11/D3D10, 2026-12-02; Vulkan, D3D9, D3D8, OpenGL holders, 2026-12-03). The non-SL Steam bypass record moved to `steam-overlay-bypass.md` (2026-12-15) |
| `steam-overlay-bypass.md` | 36 | the non-Streamline Steam overlay bypass on DX12 (Strange Brigade): vtable[8] fixup and E9-JMP experiments, explicit guarded invoke, Steam null-callback slot recovery, external-chain trampoline, DLSS-FG queue routing; superseded attempts marked, newest build first (split out 2026-12-15) |
| `dxgi-late-overlay-injection.md` | 12 | native entry reservation (x86 since 2026-10-17), late RTSS/DXUP evidence, output admission and restore/re-patch regression (2026-10-12); FG proxy swapchain refusal, vtable-scoped Present retry, non-cyclic nested vtable forwarding and OptiScaler-hosted Streamline identity (2026-12-13) |
| `present-interposers.md` | 21 | NVIDIA Smooth Motion topology, where the overlay goes, its status evidence, and how the FPS limiter paces it (2026-11-06) |
| `overlay-fg-status.md` | 26 | visible FG status publication across DX11/DX12/Vulkan; NGX Neural Rendering is not FG (2026-10-28); one owner for the DLSS FG factor (2026-12-21) |
| `frame-generation/guardrails.md` | 241 | FG switching invariants (DLSS-G/FSR FG/PostSL/FFX), Streamline startup and teardown evidence (2026-11-10), nested presenter under FSR FG (2026-11-12); search, do not read whole |
| `frame-generation/case-studies.md` | 202 | FG incident case studies with evidence |
| `frame-generation/dlss-driver-settings.md` | 15 | DLSS-G DRS keys (`dlss_fg_*`), indicator decoding |
| `frame-generation/streamline-generation-bridge.md` | 30 | `streamline_upgrade`: measured Streamline 1.x ABI, 1.x->2.x bridge |
| `frame-generation/streamline-generation-bridge-runs.md` | 39 | per-run evidence for the bridge (Witcher 3) |
| `frame-generation/xefg.md` | 19 | Intel XeFG (native, OptiScaler `FGOutput=XeFG`), OptiScaler `FGOutput=FSRFG` with two FidelityFX images and default FFX input detours: presenter attribution, runtime-output route on XeFG's queue, `XeFG Nx` status, `SetPresentId` limiter site, XeLL, capture, DLSS-G front, FSR resize lifetime, no-UI-resource overlay on the final-batch route (2026-10-24, flow verified, hardware pending) |
| `frame-generation-switching.md` | 1 | stub: FFX create-entry pins, points to guardrails |
| `vulkan-fg-switch-test.md` | 14 | Vulkan DLSS/FSR switch test app architecture |
| `vulkan-forced-fifo.md` | 43 | `vsync_mode=fifo` under Vulkan, present metering |
| `pseudo-overlay.md` | 25 | GDI pseudo overlay for WGC capture |
| `handoff-dx12-32bit-crash.md` | 12 | fixed 32-bit DX12 overlay crash: trigger, fix, invariants |

## Graphics overrides, pacing, timing

| Page | KB | What it answers |
| --- | ---: | --- |
| `graphics-overrides-and-frame-pacing.md` | 72 | cross-API sampler/config semantics, DirectDraw presentation overrides, Vulkan image count and present-wait queue-depth pacing, DLSS/Streamline DLL override loading and effectiveness log (2026-10-19) |
| `nv-lod-spread-fix.md` | 8 | `nv_lod_spread_fix`: GL/Vulkan ICD LOD-spread branch patch, site validation, one-byte write, RTX Remix bridge (split out 2026-10-19; hardware-validated 2026-09-02) |
| `frame-pacing-and-limiter.md` | 73 | FPS limiter, present depth (D3D11 prerender fence stream; D3D10/11 pre-wait flush, wake stats), pre-limiter capture present-release stamps and DLSS-G idle pacing incl. post-FSR output ratio, post-FSR bypass and pre-FSR Streamline outputs as final-output boundaries, the per-game-frame Reflex warmup (2026-10-19), front-loaded release, limiter modes (auto default, fg_fallback retired) and the FSR FG game-thread proxy site (2026-10-18, hardware pending); paced-vs-skipped cadence slots and why the limiter's own fps cannot prove the output rate (2026-11-30); Reflex under translation layers moved to `reflex-translation-wrapper-gate.md` (2026-12-04) |
| `reflex-translation-wrapper-gate.md` | 10 | Reflex under DXVK/vkd3d-proton: the per-implementation gate, the presenting device handed over on every present, the Vulkan engine name carried into the hook DLL, the ReShade-proxy discriminator that stays cautious (three tests rejected on evidence), HotS's `0xC0000420` not a Reflex symptom (2026-11-30) |
| `display-change-timing.md` | 65 | ETW screen-change timing, independent-session delivery, NVIDIA/Intel/AMD correlation; confirmed composition owns graph source; startup inference and recovery corrected (2026-10-31, live retest pending); HOTS latency recovery verified 2026-10-13 |
| `display-stall-trace.md` | 1 | circular raw ETL of the display pipeline in the elevation service, sealed into the session folder on no-display episodes; `tools/tracing/etl_stall_digest.py` reads it; GTA's cold FG black screen is not CE: the game's ClipCursor loop backs up DWM's queue and the new swapchain waits behind it (seals + standalone repro, 2026-11-13) |
| `display-change-timing-tokens.md` | 1 | compositor presents/flips per composed episode, Win32k composition-token endings (retired/flipped/discarded; version 1 read since 0c4e828d) and per-swapchain `Surface onset` lines in the sensor log (2026-11-11, verified on hardware 0.1.7505) |
| `display-timing-runtime-admission.md` | 3 | DXGI status probes are not frames; runtime queue/cadence admission, latency replay and ignored-probe diagnostics (2026-10-28) |
| `display-timing-split-renderer.md` | 3 | a silent game's renderer process is found by its presents and followed; frame generation in it (ABI 93); Present graph when the display never reports; how to read the log (2026-12-26, pending hardware) |
| `directdraw-late-attach.md` | 3 | attaching to a running DirectDraw game: what counts as proof, the probe for wrappers, the opaque overlay panel when a lock waits for the GPU (2026-12-26, pending hardware) |
| `cross-api-forced-af.md` | 14 | D3D9/D3D6-8/D3D10/OpenGL forced AF and state blocks |
| `dx11-forced-af.md` | 29 | D3D11 forced AF; replacement registry, policy rebasing, cost model (thread memos, x86 counters, wrapper deferral; round 2 measured 2026-10-18), static-table deferral rejected, raw draw-hook loss fixed (2026-10-17) |
| `d3d11-context-dispatch.md` | 8 | d3d11.dll rewrites its contexts' embedded function tables (amortized variants, evidence); CE-owned dispatch tables, forwarders, CFG (2026-10-17) |
| `dx12-forced-af.md` | 5 | D3D12 sampler policy |
| `api-translation-overrides.md` | 10 | cross-API override ownership, memoized raw D3D11 AF and its cost lines (raw + wrapper), HOTS/DXUP thread split and audits (2026-10-17); late-inject output marker and DXUP feature ownership (2026-10-25) |
| `post-processing-sharpen.md` | 24 | CAS/RCAS sharpen + generic display gamma on D3D11/D3D12/Vulkan |
| `ue5-cvar-overrides.md` | 56 | `[UE5]` CVar resolution, RR preset ladder, refusals; image-load discovery and snapshot handoff (2026-10-16) |
| `graphics-api-reporting.md` | 10 | graphics API detection and reporting; D3D10 vs DXVK D3D11 classifier, swapchain verdict kept on the chain, D3D11.x evidence callers, DXUP native D3D11 fallback vs D3D12 output, DXVK D3D8 frontend precedence (2026-11-05) |
| `performance-priority.md` | 10 | process/queue priorities, HAGS, MMCSS |

## Capture, audio, encoding, output

| Page | KB | What it answers |
| --- | ---: | --- |
| `cfr-capture-sync.md` | 174 | CFR/A/V invariants, source frames with a repeated timestamp (2026-12-19, both pictures recorded, validated), single stalls are no overload (2026-12-19), pictures for the slot after a stall (2026-12-18), native FSR capture and inline post-process retirement (2026-10-14), inject lease covers the encoder GPU read (2026-10-15; polled after AV1 repeats 2026-10-19), a frame is read only by its own fence (2026-12-26), capture binding stamp vs reused swapchain address (2026-10-15), DLSS final-output clock causality + in-flight copy fence tail + pair-avoiding horizon playout + pre-limiter inject frames stamped with their present release + inject frame zero by content target with encoder prewarm (2026-10-19), overload pacing, mux byte budget with the bitrate following (2026-12-30), finalize |
| `wgc-capture.md` | 133 | WGC/DXGI duplication, a Windows HDR switch noticed with the next frame (2026-12-26, hardware pending), the Windows 10 deadlock of callback and encoder (2026-12-19), closing a capture never blocks the stop (2026-12-19), captured-target A/V queue compensation (2026-10-14), capacity attribution, privacy blackout, border access never blocks a capture thread (2026-10-24), session-owned repeat totals across detach and source-rate-aware startup reserve/ingress-loss verdict and bounded source-phase timestamp fitting (2026-10-25) |
| `multi-audio-capture.md` | 96 | system/mic/app capture: current model of placement, devices, delays, titles, warnings, start and stop (2026-12-26); outputs that change during a recording and why microphone delays are not measured (2026-12-18); why a program's own stream falls behind and how it is timed (2026-12-18); lost packets, their cover and the capture queue (2026-12-19); epochs, recovery, mixing, process-loopback lifetime; AAC NMR repair (2026-11-07); closed-epoch bootstrap fix (2026-12-06) |
| `d3d9-capture.md` | 16 | native D3D9 capture and its limits; classic Ex-gate unlock and decoded device lock (2026-10-15; hardware run pending) |
| `screenshots.md` | 18 | requests addressed to one game (2026-12-26), unknown vs default DXGI colour space after a late attach and undeclared FP16 (2026-12-26), WGC retake on HDR displays (2026-12-12, hardware pending); held D3D12 screenshot ownership and lifetime (2026-12-11, hardware pending); requests, HDR/SDR classification, publication; opaque PNGs whatever the source alpha (2026-10-18); FSR failed-signal lifetime, alpha and post-processing WARP regressions (2026-10-13; live hardware pending) |
| `recording-output-paths.md` | 15 | what each game presents (HDR reports per process), which game may write frames, textures and frame published as one step, a recording that holds its game, game or screen capture decided once, geometry and colour per frame, and recordings that go on through an HDR switch (2026-12-26, hardware pending); output paths, staging/publication (rename and cleanup through the reservation handle, writer share mode, FFmpeg share-delete patch; 2026-12-12), slow and lost destinations: own output thread, memory, local spool (2026-12-30, hardware pending), media-ended recording notices (2026-11-03), MP4/MOV file types and their recovery (2026-12-19), what recovery may delete (2026-12-26) |
| `nvenc-bitrate-reserve.md` | 13 | VBR: what quiet parts save up is bounded by a new start of NVENC's rate control at a due keyframe (2026-12-30, GPU tests and one game run) |
| `nvenc-encoding.md` | 13 | NVENC policy and FFmpeg patches, pipeline depth vs GPU-queue latency, encoder device bridge (VALIDATED), what each option costs beside a game that fills the GPU, encoder thread, own AQ, own B-frame order, own first pass and own lookahead (2026-12-23, benchmarked, no game run yet) |
| `wgc-reservoir-vram-design.md` | 19 | retained NV12/P010 reservoir, packed P010 slots (bit-exact, 2026-10-25), resize contract, camera history, pre-frame overlay shader preparation; NV12 cursor hardware validated, camera/P010/packed pending |
| `encoder-auto-selection.md` | 6 | `encoder=auto` default: GPU-aware AV1>HEVC>H.264 choice by real open probes, cache, real-open retry, binding kept across first-frame re-Init (2026-10-19; RTX 5070 probe only) |
| `hardware-encoding.md` | 9 | AMF, Quick Sync, Media Foundation (device ownership, MF input lifetime, QSV depth; 2026-10-16); AMF AV1 HDR mastering units (2026-11-01, RX 9070 XT verified) |
| `gpu-api-plan.md` | 19 | where D3D11 stays (D3D11 games, WGC/dup, the Windows media core) and where D3D12/Vulkan comes in: shader scaler + FP16/copy routes and native-YUV face camera implemented (2026-10-26, HW validation pending before deleting SDR VP fallback), Media Foundation kept, dead D3D11On12 code removed, bridge-fed `*_d3d12va`/`*_vulkan` encoders, Linux Vulkan backend |
| `live-streaming.md` | 8 | RTMP/RTMPS streaming; a stream is its own start mode, hotkey and tray item (2026-12-11, no live run yet) |
| `replay-buffer.md` | 5 | Rolling Replay Buffer (`[ReplayBuffer]`, RAM/disk GOP ring, sample-exact remuxer and its audio timestamps (2026-12-26), C API 2.2, `SM_78_`, overlays) |
| `face-camera-overlay.md` | 14 | webcam overlay ingest and composition; native NV12/YUY2/RGB32 path without VideoProcessor MFT, typed cancellation/extraction outcomes (2026-10-27); frame chosen at the slot's content time, inject delay included (2026-10-19) |

## Page maintenance

- Each topic page keeps `Last cross-checked`, primary sources, facts/invariants, and open questions / stale-risk.
- Topic pages hold current understanding; chronology goes to `log/recent.md`. Keep this index one row per page;
  add a row when a page is created and update the KB column when a page grows a lot.
- Code, tests, config and build scripts outrank plan documents and old comments.
