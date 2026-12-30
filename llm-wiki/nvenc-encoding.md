# NVENC Encoding Policy and FFmpeg Patches

Last cross-checked: 2026-12-22 (encoder thread, own adaptive quantization, multi-pass); 2026-10-17 (AV1 show-existing design; FFmpeg flags in `tools/build/build_ffmpeg.py`, `nvenc.c` output_ready/forced_idr)

Primary sources:
- `common/config/config.{h,cpp}`
- `common/capture/capture_policy/recording_health.h`
- `captureengine/config.ini.template`
- `mediaengine/video/video_encoder.{h,cpp}`
- `mediaengine/video/video_encoder_options.{h,cpp}`
- `mediaengine/video/video_metadata.{h,cpp}`
- `tools/patches/ffmpeg/0001-matroska-add-timestamp-precision-option.patch`
- `tools/patches/ffmpeg/0002-nvenc-bframe-cfr-improvements.patch`
- `tools/patches/ffmpeg/0005-nvenc-idr-free-dynamic-bitrate.patch`
- `tools/patches/ffmpeg/0009-nvenc-chroma-sample-location.patch`
- `tools/patches/ffmpeg/{0010-nvenc-qp-delta-map,0011-nvenc-wrapper-picture-order}.patch`
- `mediaengine/video/{encoder_submit_queue,encoder_block_activity,encoder_first_pass,encoder_device_bridge}.{h,cpp}`, `video_encoder_submit_gate.cpp`
- `tests/test_{encoder_submit_queue,encoder_block_activity,encoder_first_pass,nvenc_qp_delta_map,nvenc_picture_order,video_encoder_nvenc_recording}.cpp`
- `mediaengine/video/{av1_obu,av1_show_existing,av1_show_existing_session,encoder_rate_compensation}.{h,cpp}`
- `ffmpeg_build/working/ffmpeg/libavcodec/{nvenc.c,nvenc_av1.c,utils.c}`
- `tests/test_{config,video_encoder_options,video_encoder_source}.cpp`
- `tests/test_recording_health.cpp`
- `tools/tests/test_ffmpeg_patch_utils.py`
- NVIDIA developer forum: `https://forums.developer.nvidia.com/t/ffmpeg-av1-nvenc-encoder-sometimes-generates-undecodeable-bitstreams/364011`

## Summary

NVENC input surfaces must be owned by the submitted `AVFrame`, not recycled by
an application-sized ring. RGB-to-NV12/P010 conversion therefore allocates from
the D3D11 `AVHWFramesContext`, whose textures include
`D3D11_BIND_RENDER_TARGET`; video-processor output views are cached only as
bindings for those texture/subresource pairs. FFmpeg/NVENC retains the frame
until the input is no longer in flight, so B-frame reordering and lookahead
cannot overwrite a surface still referenced by the encoder.

CFR repeats always re-encode cached pixel content. A compressed packet is a
reference-dependent bitstream unit and must never be cloned with rewritten PTS
or DTS, even for H.264/HEVC. Packet replay can corrupt reference state, keyframe
semantics, decoder timing, or codec-specific headers. The AV1 show-existing
repeat (below) is not packet replay: it is a new, header-only temporal unit that
the AV1 syntax defines for exactly this purpose.

## Pipeline depth (surfaces)

FFmpeg's wrapper defaults to 4 input surfaces and `async_depth = surfaces - 1`
(3 frames in flight). `avcodec_send_frame` runs `encode_receive_packet_internal`,
and once the ring is full `output_ready` makes it take the oldest packet with a
blocking `nvEncLockBitstream`. Every frame therefore has to clear CE's D3D11
copy/conversion on the 3D engine plus its NVENC encode within ~2 frame
intervals, or each submit stalls. That was the dx9_test 4K120 "encoder overload"
(session `20261015_205007`): 0.4 ms of conversion waited 13-98 ms behind the
game's frames while NVENC itself had headroom, and the preset made no
difference.

`ResolveNvencSurfaceCount` (`video_encoder_options.h`) sizes the ring by time:
`ceil(fps * kNvencPipelineLatencyBudgetMs / 1000) + 1`, clamped to 4..64
(`MAX_REGISTERED_FRAMES`); 120 fps gives 13 surfaces / 12 in flight. Only
`surfaces` is set: FFmpeg derives `delay` from it and still raises it for
lookahead or B-frames. The D3D11 frame pool is dynamic (`initial_pool_size=0`),
and inject ring leases end at the conversion read, not at the encode, so a
deeper ring holds no capture slots. Cost: one encoder input texture per queued
frame (~25 MB at 4K P010) and a constant packet delay of the budget. A custom
`surfaces`/`delay` wins and logs a warning.

Audio consequence: `wall - encoded` grows by the in-flight frames. CFR uses that
lag only for WGC coverage-loss detection, so `ExcludeEncoderInFlightLagMs`
removes `GetEncoderInFlightFrames()` there (`mediaengine_audio_pull_targets.cpp`,
`..._pull_sync.cpp`). VFR keeps the raw lag because its audio target is the
encoded end itself.
## Capacity health and user authority

CaptureEngine never silently lowers preset, resolution, frame rate, bit depth,
lookahead, rate control, or another encoder setting when NVENC cannot sustain the
requested CFR rate. The user-selected settings remain authoritative. The CFR
pipeline preserves contiguous packets and exact audio endpoints with repeats and
bounded immutable-grid recovery; missing unique pixels are an unavoidable video
quality consequence when physical encode throughput remains below target.

Recording health observes sustained encoder/mux pressure together with exact CFR
timeline debt and latches the historical cause/degraded result. Thus a later GPU
clock recovery clears the current overload/recovery state but cannot relabel an
already damaged recording as healthy. Runtime warnings, the final manifest, and
the analyzer expose that result; `encoder_settings_changed=1` only after a too slow writer. Direct GPU
clock telemetry is intentionally not required: there is no stable cross-vendor
contract, while measured end-to-end encoder capacity and timeline debt describe
the capture-relevant failure regardless of whether clocks, thermals, contention,
drivers, or another system condition caused it.

## Configuration semantics

- `lookahead=off|auto|1..31`: the application always emits an explicit NVENC
  depth. `off` emits zero; `auto` selects 20; explicit depths are clamped to
  `31 - b_frames`. Legacy `true`/`false` strings remain accepted.
- `multipass=auto|disabled|qres|fullres`: `auto` is `disabled` since 2026-12-22
  ("Multi-pass and the own first pass" below). `fullres` is always emitted; `qres`
  is CE's own first pass with VBR and CBR, left out with CQ, NVENC's otherwise.
- `split_encode=0..4`: HEVC and AV1 use NVENC's native split-frame mode. It
  remains one encoder session and one normal bitstream; NVENC divides each frame
  into horizontal strips across the GPU's physical encoder engines. `0` maps to
  FFmpeg's explicit `disabled` token and is the fresh/default policy. `1` maps to
  `forced`, letting the driver select the strip count whenever multiple engines
  exist. `2`, `3`, and `4` request an explicit count and degrade to the number of
  engines available. H.264 accepts only `0` because NVIDIA does not support split
  encoding for that codec. The former `auto`, `disabled`, and `forced` spellings
  remain compatibility inputs; `auto` retains the old driver-selected
  preset/tuning/resolution policy. Splitting can raise throughput enough to make
  slower presets real-time, at a small compression-efficiency cost from
  independently encoded strip boundaries. "Split encoding beside CE's own work"
  below says what is known about the combination.
- `spatial_aq` and `temporal_aq` are independent explicit booleans. CE computes
  the spatial one itself ("Own adaptive quantization" below); `aq_strength` 1-15
  scales it like NVENC's, 0 means 8. NVENC's own runs only without the encoder
  device bridge or with `custom_options=spatial-aq=1`, and then 0 leaves the
  strength to it. Legacy `aq` supplies the default for either new key
  only when that key is absent.
- `b_ref_mode=auto|disabled|each|middle`: `auto` leaves FFmpeg's sentinel
  untouched. The patched wrapper resolves it against the selected GPU after
  capability discovery, choosing `middle` only with active B-frames and
  capability bit 2; otherwise it chooses `disabled`. Explicit modes remain
  authoritative when B-frames are active; a non-disabled explicit mode is
  omitted with a warning when `b_frames=0` so an irrelevant capability cannot
  make codec initialization fail.
- AV1 VBR/CQ with B-frames emits `max_qp_b=200`. This bounds only B-frame QP;
  global `qmin`/`qmax` are intentionally not used because they also alter I/P
  bounds and initial rate-control QPs. CQP does not use the bound.
- AV1 NVENC forces `s12m_tc=0` as a required option after custom options. The
  current FFmpeg/NVENC path can write malformed AV1 timecode metadata, while
  CaptureEngine does not create `AV_FRAME_DATA_S12M_TIMECODE` side data. The
  guard is therefore inert for current captures except for closing that future
  metadata hazard. It does not disable `extra_sei`, A53 closed captions, or HDR
  metadata and does not affect pixels, rate control, timestamps, or latency.

The shipped conservative defaults are split encoding, lookahead, multi-pass and
both AQ modes off; existing split-encode text values remain compatible.

HDR does not use NVENC-private `mastering-display`, `cll`, or
`content_light_level` dictionary keys: those are not options exposed by the
bundled NVENC wrappers. The shared metadata layer instead installs static
side data on the codec context before open (the path NVENC actually consumes),
on every frame, and on the stream parameters. Global headers for both SDR
(4:2:0 left / MPEG-2/4/H.264 siting) and HDR (BT.2020-NCL/PQ, Rec.2100 top-left
4:2:0 siting) are normalized across H.264, HEVC, and AV1. H.264 HDR is rejected;
NVENC HDR uses HEVC or AV1.

The older `[Video] custom_options=split_encode_mode=...` route remains usable
and wins over the dedicated setting, with a migration warning. HEVC weighted
prediction is incompatible with split-frame encoding according to the NVENC
SDK; a custom `weighted_pred` request rejects a forced split rather than opening
an impossible configuration, while automatic mode warns that the split cannot
activate.

## Bundled FFmpeg patch invariants

The NVENC patch distinguishes an omitted preset-controlled option (`-1`) from
an explicit disable (`0`) for lookahead and both AQ modes. It retains FFmpeg's
upstream four-surface lookahead safety margin, weighted-prediction capability
checks, and normal send/receive flush contract. It adds the AV1 B-only maximum
QP option and maps documented NVENC output types (`SKIPPED`, `INTRA_REFRESH`,
`NONREF_P`, and AV1 `SWITCH`) while still rejecting genuinely unknown numeric
types.

Neither bundled source patch changes FFmpeg's S12M/timecode metadata path. The
pinned FFmpeg 8.1.2 `av1_nvenc` option still defaults `s12m_tc` to true and the
shared encoder code still passes `ff_alloc_timecode_sei()` output as AV1
timecode metadata. NVIDIA's public diagnosis separates an FFmpeg payload-syntax
error from a driver byte-alignment limitation; disabling this unused metadata
feature in the application avoids both. A prior application block attempted
`repeat_pps=1` after `avcodec_open2`; it was removed because AV1 has no PPS, the
option is not exposed by `av1_nvenc`, and post-open dictionary writes cannot
change encoder state. Do not add a broader FFmpeg patch unless CaptureEngine
actually needs AV1 S12M timecodes and both failure layers can be validated.

The Matroska patch expresses the requested nanosecond `TimecodeScale` as the
exact stream timebase numerator/denominator instead of integer-dividing one
second by the precision. Track default-duration bounds, early Duration metadata,
and millisecond cluster limits use the same precision. Time-limit-based cluster
rollover remains inside SimpleBlock's signed 16-bit relative-timecode range,
including negative reordered timestamps.

Patch 0005 adds the opt-in `av1_nvenc` option `idr_free_bitrate_change`: with
dynamic bitrate support, bitrate reconfigures keep the GOP and rate-control state
instead of `resetEncoder=1, forceIDR=1`; read-only `dyn_bitrate_supported`,
`bitrate_reconfigs` and `bitrate_reconfig_failures` report the outcome (AV1
show-existing repeats, below).

Patch 0009 (`0009-nvenc-chroma-sample-location.patch`, 2026-12-21) forwards
`AVCodecContext::chroma_sample_location` to NVENC for 4:2:0 non-RGB inputs:
`vui->chromaSampleLocationFlag/Top/Bot` for H.264/HEVC (Annex E `loc - 1`) and
`av1->chromaSamplePosition` (`1 = vertical` for `AVCHROMA_LOC_LEFT`, `2 = colocated`
for `AVCHROMA_LOC_TOPLEFT`). Because `nvenc.c` sets `av1->repeatSeqHdr = 1`,
this fixes both `av1C` global headers and every repeated in-band AV1 keyframe
sequence header at zero CPU cost; previously full-range SDR AV1 `.mp4` files
(including HDR->SDR tone-mapped recordings) carried `CSP_UNKNOWN`, causing
players like `mpv` to fall back to `mpeg1/jpeg` (`center`) on `left`-sited
pixels. Verified on RTX 5070 in `VideoMetadataNvencTest` across AV1, HEVC, and
H.264 (SDR full/limited and HDR).

Patch 0010 (`0010-nvenc-qp-delta-map.patch`, 2026-12-22) adds the opt-in option
`qp_delta_map`: `AVFrame.opaque_ref` carries one int8 per block in raster order
(AV1 64x64 in 0..255 quantizer steps, HEVC 32x32 and H.264 16x16 in QP), which
goes to NVENC as `qpDeltaMap` with `NV_ENC_QP_MAP_DELTA`. A frame without a map,
or with one of the wrong size, is encoded without. Read-only
`qp_delta_map_frames` counts the maps used. `NvencQpDeltaMapTest` proves on the
hardware that each half of the picture follows its own deltas.

Patch 0011 (`picture_order`, B-frames in the wrapper's order), 2026-12-23: see "Own B-frame order". Patches 0012 (`output_on_request`) and 0013
(`block_costs`) served CE's small encode and went with it on 2026-12-24.

`tools/tests/test_ffmpeg_patch_utils.py` strictly applies the source-controlled patches, in order, to
copies of their exact pinned FFmpeg target files. Semantic assertions guard the
invariants above and reject the former unsafe lookahead-margin, capability-
bypass, blanket-picture-type, and flush-drain behavior.

## Achieved bitrate and overshoot (2026-12-19)

`[VideoEncoder] Video bitrate: achieved=.. target=..(+x%) max=.. peak1s=..(+y% of max)@Ns peak10s=..(+z% of max)@Ns bytes=.. dur=.. encoder=.. rc=..
buffer=..` at the end of every recording file (`mediaengine/mux/written_bitrate.h`) counts the video track alone; file
properties add audio and container. Known reasons for a file above its VBR target, from code, not measured on hardware:

- No `buffer_size`: FFmpeg sets the VBV to 2 x the target rate, so a clip may exceed it by up to 2 s of bits (about 10%
  at 20 s, nothing over minutes).
- AV1 show-existing with the game below the recording rate: `SubmittedRateCompensation` simulated over steady and
  jittering cadences spends 0.96 to 1.05 of the target on average, but up to 1.28 in single seconds, and it scales the
  maximum too. `[AV1 ShowExisting] summary` has the factors.
- `max_bitrate=0` or empty sets no maximum, so NVENC keeps the preset's; it does not mean "same as bitrate".

Measured (2026-12-19, av1_nvenc, 4K120, target 125, maximum 200 Mbps): 125.07 over 15 min and 126.43 over 17 min; the highest
second was 5% and 8% above the maximum. 2026-12-20, maximum 150: 124.5 over 34 min and 123.8 over 44 min; the highest
rolling second was 14% and 19% above the maximum, both at the hard cut of returning to the game, the highest ten seconds
0.7% and 0.6%. So judge a rate control by `peak10s` (ten whole seconds; absent below 10 s), not by `peak1s`.

What quiet parts save up is bounded since 2026-12-30: `nvenc-bitrate-reserve.md`. Open: a user reports 88-89 for 80 Mbps. Encoder, clip length, frame rates and the line above decide which one it is.

## Split encoding beside CE's own work (2026-12-24, never run on a GPU with several engines)

- NVIDIA's guide (Video Codec SDK 13.0, 8.14) names what switches splitting off: HEVC weighted prediction, alpha layers, subframe
  readback, output into video memory. It says nothing about QP delta maps, `enablePTD=0`, B-frames or lookahead, neither way.
- The open question is the QP map: CE hands over one per frame, and the driver has to give each strip its own rows. A mistake there
  costs quality without an error. `NvencQpDeltaMapTest.StripsOfASplitFrameFollowTheirOwnRows` and
  `NvencPictureOrderTest.GivesTheStreamNvencMakesItselfWithSplitFramesToo` check it; with one engine they only cover the fallback.
- Log, HEVC and AV1: `[VideoEncoder] NVENC engines=2 split_encoding: forced, 2 strips (asked in N ms)` (`nvenc_engines.h`). The count
  comes from a session of its own that closes before the codec opens. **Pending:** the time that takes, not measured yet.

## Diagnostics and runtime validation

Startup logs show the configured lookahead, split AQ state/strength, B-frame
mode, multipass and split-encode values, and the last-applied AV1 NVENC
`s12m_tc=0` safety option. HDR logs distinguish exact coded color fields from
the configured nominal (not content-measured) mastering/content-light values.
Generated-option logs show the effective
`split_encode_mode` passed to FFmpeg.
The patched wrapper logs the resolved automatic
B-reference mode. The first hardware-frame VP output view logs its format and
bind flags; failures log the texture format, bind flags, array size, and slice.

All submits (inject, screen-grab, repeat) go through
`VideoEncoder::SendFrameToEncoder` (`video_encoder_send.cpp`). The per-second
`[VideoEncoder Timing]` line shows `sendAvg`, `sends`, `submitToPacket`,
`inFlight=current/peak` and `pipeline` (the effective in-flight depth read back
from the opened codec, also logged as `pipeline: surfaces=.. inFlight=..`). A
peak at `pipeline` with a large `sendAvg` means submits waited for the oldest
packet. `[VideoEncoder GPU Stage] path=fresh|repeat|screengrab` explains why:
see `encoder_gpu_stage_probe.h`; partial windows are flushed when the recording
ends. Capture-side WGC/DXGI duplication copies have their own
`[WGC GPU Timing]` line. Whether NVENC itself is saturated shows in
`sensors.log`: `[Metrics] GPU engines ... end=window|encoderIdle|targetChange
... videoEncode=avg/max%` over encoding polls only, every 10 s plus the
recording's tail (`captureengine/app/gpu_engine_breakdown.h`). The counter does
reach 96-100% when NVENC is the limit (dxgi_dup p6, session `20261015_223320`).
Submits blocking near the frame interval at full `inFlight` while `videoEncode`
stays clearly below that (inject p4: 84/86%) means NVENC waits on CE work, not
that NVENC is saturated; see `log/recent.md` 2026-10-15/16 for the inject-only
fence operations suspected of coupling the conversion queue to NVENC (the
redundant GPU `Wait` is gone and the source-read marker precedes the encoder
submit since 2026-10-16; session `20261016_001030` showed no effect).
`[VideoEncoder GPU Timeline] path=fresh|screengrab ... convert= sourceRead=
submit= next=` (`encoder_gpu_timeline.h`, owned by the stage `Monitor`) gives
each step as `gpu avg/max | cpu avg/max` us between five GPU timestamps of one
frame and their submissions; a step whose GPU gap is near one encode time while
its CPU gap is small is where CE's 3D queue waits for NVENC. Session
`20261016_003600` (p4): inject `sourceRead=16237/21489|130/153` (the source-read
fence Signal stalled the queue), dxgi_dup `submit=6849-10799|209-229` (the
repeat-cache copy of the encoder input waits ~one encode but stays healthy).
Rule: never signal an `ID3D11Fence` per frame on the NVENC encoder device.
Root cause found later (`20261016_011829`): every stall sat at the first 3D step
after `VideoProcessorBlt`, whose work on NVIDIA completes behind NVENC's earlier
encodes; SDR output now uses CE's YUV shaders (`video_encoder_convert_yuv.cpp`),
the VideoProcessor remains only for scaled and FP16 SDR conversions. The repeat
cache is staged before the submit (`StageRepeatFrameTexture`): no CE 3D work may
touch a surface after NVENC took it. Validated `20261016_014920`: inject p5 4K120
10-bit holds with no repeats (sendAvg ~0.15 ms, leases one frame);
`20261016_015331`: inject p6 holds with NVENC at 98-100%, i.e. NVENC is the limit
again, matching dxgi_dup.

## Encoder device bridge (NVENC on its own D3D11 device, 2026-10-16, VALIDATED)

`encoder_device_bridge.h` (design and evidence) and `video_encoder_submit_gate.cpp`:
- `CreateEncoderFramesContext` (called by `EnsureDevice`) creates, for `*_nvenc`
  only, a second D3D11 device on the work device's adapter, wraps it in
  `encoderDeviceCtx` and allocates the FFmpeg pool there with
  `MiscFlags = SHARED | SHARED_NTHANDLE` (dynamic pool, slice 0). One probe frame
  is opened on CE's device before the codec opens; any failure logs
  `[EncoderBridge] Separate ... device unavailable (reason)` and falls back to the
  shared device. Quick Sync (derived device), AMF and MF keep the shared device.
- CE never touches `frame->data[0]` directly: `EncoderFrameTexture(frame)` returns
  the cached work-device alias (NT handle opened once per pool texture, both
  references held). Conversion, VP output views, plane RTVs, the repeat copy into
  the pool and `StageRepeatFrameTexture` all use it.
- `SendFrameToEncoder` under the bridge: `HandOffFrameToEncoder` clones the frame,
  signals the work-device fence (+ Flush; harmless there, the work device has no
  NVENC submit) inside the GPU-stage send bracket, and queues it for the encoder
  thread (next section), which waits for the fence on the CPU and sends it.
- Until 2026-12-22 the capture thread did both (a "gate" of 33 ms of frames;
  `gate=` and `gateWaits=` in older logs).
- Expected evidence: timeline `submit` GPU ~0 (it was 7-11 ms), and under
  contention NVENC busy close to 100% at p6.
  Verified so far: `EncoderDeviceBridgeTest` (NV12/P010/BGRA shared across
  devices, fence gating) and `EncoderDeviceBridgeNvencTest` (12 frames through
  h264_nvenc on the encoder device, written on the work device) on the RTX 5070.
  VALIDATED `20261016_183018` (0.1.7183, av1_nvenc 10-bit 4K120 p6, Strange
  Brigade under high GPU load, inject and dxgi_dup): no overload, `sendAvg`
  88-122 us, `gate` peak 2-3 of depth 4, `gateWaits=0` in 147 of 148 one-second
  lines (one 129 us wait), `submitToPacket` ~91.7 ms at `pipeline=12`, healthy
  finalization with exact audio ends (`log/recent.md`).
- Pool frames come only from `ce::media::GetEncoderPoolFrame` (`encoder_pool_frame.h`):
  `av_hwframe_get_buffer` overwrites `frame->hw_frames_ctx` without releasing it, and
  the encode, framegrab and repeat paths used to set that reference beforehand. Each
  frame leaked one frames-context reference, so the pool, its shared textures and
  the bridge's device were never destroyed: invisible in a media process (exit), but
  on a runtime thread every recording left the device (about 22 `nvwgf2umx.dll`
  threads, ~245 MiB VRAM). Found 2026-10-21 by the SDK run's residue attribution;
  teardown now logs `[EncoderBridge] Encoder D3D11 device released (references
  left=N)`, `[MediaEngine] Shared D3D11 device released (...)` and `[WGC] Dedicated
  capture D3D11 device released (...)`, where anything but 0 names a holder.
  `EncoderPoolFrameTest` replays it on FFmpeg's D3D11 frames context.
- Future D3D12/Vulkan encoders (`*_d3d12va`, `*_vulkan`): the same boundary
  applies; they would import the shared pool texture and the fence (D3D12 shared
  fence / Vulkan timeline semaphore) instead of the CPU wait, and conversion stays
  on CE's D3D11 work device. Nothing in the conversion depends on D3D11 video APIs
  except the VP fallback below. Plan and decisions: `gpu-api-plan.md` (2026-10-24).

## A game that fills the GPU: what NVENC still needs (measured 2026-12-22)

RTX 5070, driver 621.47, HAGS on, 4K120 10-bit AV1 P5 VBR unless noted, beside a synthetic D3D12 load; CE's real
`VideoEncoder` through `NvencRecordingTest.DISABLED_KeepsUpWithTheClockUnderLoad` (`CE_BENCH_*`). "Lost" is output slots
without a frame. Real games so far only in the good state, see below.

The PC has two scheduling states, machine-wide. *Good*: other processes get GPU turns inside a game frame. *Bad*: one short
turn per game frame. What starts it, what a turn holds and why not to provoke it again: `performance-priority.md`, "The bad
GPU state". The table is from the bad state. So the question for every feature is how many GPU turns
it needs, and only then how much GPU time (a turn holds 1.5-2 ms):

| Setting | Turn needed | Lost at 60 game fps | at 30 | at 22 |
|---|---|---|---|---|
| plain | batches | 0/600 | 0/480 | 0/480 |
| lookahead 20 (level 0) | batches | 0/480 | 0/480 | 54/480 |
| own spatial AQ, also with lookahead 20 | in the conversion's turn | 0/600 | 0/600 | - |
| NVENC spatial AQ (old path) | every frame | 332/600 | 469/600 | - |
| temporal AQ | every frame | 208/480 | 334/480 | - |
| qres, CBR | every frame | 238/600 | - | - |
| 1 / 2 / 3 / 4 B-frames | every B-frame group | 3 B: 0/600 | 192 / 78 / 0 / 0 of 480 | 3 B: 83/480 |
| 3 B + lookahead 20 + own spatial AQ | every B-frame group | 0/960 | 9/960 (old build with NVENC AQ: 708) | - |

- **Since 2026-12-24 CE takes no turn for B-frames, temporal AQ, qres or lookahead either** ("Own .." below).
  Encoder capacity in fps for 4K 10-bit AV1 P3 beside one 33 ms draw per game frame, which stands in for the bad state (FFmpeg level):

  | | NVENC's own | CE's | without the load |
  |---|---|---|---|
  | single pass, no B-frames | 243 | - | 242 |
  | qres | 111 | 226 | 178 / 228 |
  | temporal AQ | 164 | no work for NVENC | 242 / - |
  | 1 B / 4 B | 143 / 163 | 193 / 193 | - / 192, 193 |
  | 1 B + qres / 4 B + qres | 90 / 120 | 182 / 181 | - / 150, 183 |

  CE's real encoder beside the same load at P5: qres lost 75 of 600 slots with NVENC's pass, none with CE's; P3 + 4 B + lookahead + both AQ + qres,
  HEVC P5 + 2 B with the same, and every single feature lost none.
- **In the bad state itself** (it came back on 2026-12-23 at 22:05), CE's real encoder at 4K120 AV1 10-bit P3, slots lost beside a load that
  fills the GPU at the given game fps. "All" is 4 B with middle, both AQ and qres:

  | | 30 | 22 | 15 |
  |---|---|---|---|
  | all, NVENC's own | 398/600 | - | - |
  | 1 B + both AQ + qres, NVENC's own / CE's | 385 / 2 of 600 | - | - |
  | all, CE's | 0/600 | 0/480 | 0/480 |
  | all + NVENC's lookahead 20 | 0/600 | 0/480 | 140/480 |
  | all + CE's lookahead | 0/600 | 0/480 | 0/480 |

  The rows with CE's work are from 2026-12-23, when its first pass was a small encode with a warm-up; without the warm-up 21/480 and 75/480 at
  22 and 15 fps.
  **Later in a recording, not only at its start** (20 s, 2026-12-24, 0.1.7817 with the motion search): at 30 fps CE's "all + lookahead" and plain lost
  0 of 2400, NVENC's own work 1693 of 2400 all the way through. At 15 fps "all + CE's lookahead" now lost 846 of 2400; in 4-5 s runs both AQ + qres
  lost about half, spatial AQ alone 35/600 and 70/480, plain, qres alone and 4 B alone none. That contradicts the 0/480 above; the
  GPU priority is not the reason (same with five values), the rest is open. The limit is CE's own GPU time per frame.
- **B-frames in NVENC's order:** throughput is about `game fps x (b_frames + 1)`, so more B-frames cope better. Lookahead does not change
  it (177 / 85 / 0 / 0 of 480 at 30 fps). The planned "B-frames switch lookahead on" was therefore rejected.
- **In the good state nothing starves, with the old code either:** P5 + 4 B (middle as reference) + lookahead 20 + spatial AQ +
  temporal AQ + qres beside a 45 fps load lost 0/600 with both builds (probe: qres 135-137 fps), and the new one 0/600 with P1
  beside 27 fps, and with P5, P6, 3 B-frames and HEVC at 200 Mbps beside 28 fps. Strange Brigade DX12, 4K120
  10-bit full range, 0.1.7807, same settings: 13,920 of 13,920 frames at 96-140 game fps (session `20261223_102033`) and 25,606
  of 25,606 at 49-85 fps with the GPU at 100% (`20261223_102944`); `blocked=0` throughout, `queue` peak 3 of 34, `sendAvg`
  about 2.7 ms, `convWait` average 0.6 ms, once 11 ms. Every repeat was `DupSrc` (the game was slower than 120 fps).
- **P3 with everything on also fits, with little to spare** (same game and settings, 0.1.7810, session `20261223_170125`, 96 to over
  400 game fps, rapid scene changes): 15,764 of 15,764 frames, `blocked=0`, `queue` peak 3 of 34, `convWait` at most 2.6 ms, so again
  the good state. NVENC load 77-81% in 10 s averages, single polls up to 94% (P1: 52-59%). Seconds with about 20 repeats
  averaged 77-79%, seconds with few 79-81%: repeats are encoded too, so game fps above 120 adds no encoder work. `sendAvg` was about
  3.6 ms on the encoder thread, 0.13 ms of hand-over on the capture thread.
- **A full queue can come from the capture thread** (Fortnite, dxgi_dup, P3 with everything on, session `20261223_171345`): 111,579 of
  111,579 frames in two recordings, but in the first 131 s of the second one `queue` peaked at 34 of 34 with `blocked=0`, `convWait` at most
  7 ms and NVENC at 77-83%. The capture thread had stalled for up to 116 ms and then delivered the missed frames in one burst, which P3
  with everything on (about 140 fps) only works off slowly. Look for `Slow loop iteration` first; cause: `wgc-capture.md`, privacy blackout.
- **Telling the state from a log:** good is `convWait` far below one game frame; bad is a maximum near a whole game frame.
- Until 2026-12-23 the benchmark ignored a preset, bitrate or encoder given to it (the config reader keeps a key's first value),
  so results labelled P6 or HEVC, also in the message of `3c7e2526`, were AV1 P5 at 125 Mbps. It now prints the settings it used.
- CE never lowers any of these settings by itself; the Web UI notes say what they cost.
- **Two-second pauses** (first seen as "a benchmark program's first conversion hangs", 2026-12-22): the GPU scheduler leaves the
  conversion device's work alone for 2.0 s, mostly at a start. Fixed with an absolute GPU priority for that device; measurements and what did
  not help: `performance-priority.md` "Two-second pauses".

### Best quality at 4K120 without overload (2026-12-23)

AV1 10-bit, own spatial AQ and lookahead unless noted, PSNR in dB on a synthetic game-like scene, fast / slow motion:

| Setting | 200 Mbps | Encoder capacity |
|---|---|---|
| P5 | 48.15 / 50.04 | 165 fps |
| P5 at 125 Mbps; at 300 | 46.06 / 48.29; 49.87 / - | 163-166 fps |
| P4 | 47.81 / - | 160 fps |
| P6 | 48.18 / 50.11 | 130-139 fps |
| P5 + 3 B-frames | 47.75 / 49.94 (worst 5%: -1.4 / -0.7) | 122-138 fps |
| P5 without lookahead | 48.18 / - | 169 fps |
| P5 without spatial AQ | 48.58 / 50.49, flat areas 0.2 lower | 169 fps |

So the bitrate decides (about 2.9 dB per doubling) and costs the encoder no speed; everything else moves less than 0.5 dB.
Recommended: P5, spatial AQ, no B-frames, lookahead, temporal AQ or multi-pass, and the highest bitrate the storage takes. That
set also lost 0/600 in the bad state at 60 and 30 game fps (measured at 125 Mbps). Real footage was not compared.

### Encoder thread

`EncoderSubmitQueue` (`encoder_submit_queue.h`) owns the worker, the queue and its limits. The capture thread hands a
frame over at its conversion fence; the worker waits for the fence, sends the frame and collects packets.

- Elastic: 33 ms of frames always, up to 300 ms while `VideoMemoryAllowsGrowth` leaves the process a tenth of its video
  memory budget; queue plus encoder pipeline stay within FFmpeg's 64 registered frames. When full, `Push()` blocks, so a
  lasting overload still reaches the CFR pacer as wall time.
- **Locks:** the capture thread holds the engine's `muxMutex` and may block in `Push()`, so the worker never takes
  `muxMutex` (it uses `packetWriteMutex`), and no caller of `SendFrameToEncoder` may hold `d3d11Mutex`, which the worker
  needs to read the QP map.
- The show-existing session splits into `PrepareSubmit` (capture thread) and `BeforeSend`/`AfterSend` (worker); rates
  travel with the frame.
- Longest hand-over, before and after: 3 B + lookahead at 30 game fps 57 -> 0.9 ms; plain at 22 fps 23 -> 0.5 ms.
- `[VideoEncoder Timing]`: `queue=cur/peak/base..max blocked=n(avg/max) convWait=avg/max`. `blocked` above 0 means the
  encoder really is too slow; a high `convWait` alone is the game's hold on the GPU.

### Own B-frame order (2026-12-23)

NVENC puts B-frames into coding order by copying every input picture on the 3D engine (undocumented; one 3D job per frame in
`D3DKMTQueryStatistics`, none with `enablePTD=0`). FFmpeg patch 0011 (`picture_order=1`, set by the option plan whenever there
are B-frames) does it in the wrapper: same types, references and order as NVENC, so the same bytes for AV1, HEVC and H.264
with 1-4 B-frames and every reference mode (`tests/test_nvenc_picture_order.cpp`).

- Exception: an AV1 frame alone in the last group before a key frame or the end refreshes one slot, NVENC's two; sizes
  differ by about 1%, and the rate control of what follows with them.
- Capacity: table above; at P5 1 B 122 -> 157 fps, 2 B 128 -> 153, 4 B with middle 133 -> 150.
- Used with lookahead too: one batched 3D job per frame instead of two. NVENC then no longer picks the number of B-frames or
  extra I-frames itself; -0.03 to -0.1 dB on synthetic scenes.
- Log: `B-frames are put into coding order by FFmpeg, without a copy on the 3D engine`, else `by NVENC`.

### Own adaptive quantization

NVENC's AQ, spatial and temporal, runs on the 3D/compute engine and the encode waits for it. `EncoderBlockActivity`
(`encoder_block_activity.h`) does both in one small draw behind the conversion, in the same GPU turn, and reads it back at the
frame's fence. It needs no statistics from NVENC, so it is the same on every GeForce with NVENC (only run on an RTX 5070).

- **Spatial:** mean log2 variance of 4x4 luma samples per 8x8 area for each NVENC block; the delta is `(activity - frame mean) x
  step`, so the rate control keeps the average. Step at strength 8: AV1 4.0 (quantizer steps), HEVC 0.5, H.264 0.25 QP.
- **Temporal:** mean absolute difference to the previous frame at the same samples; `log2(change + 2.5) - activity / 2` against the
  frame's mean, at most 4 either way, x 8.0 / 1.0 / 0.5. Detail that stays gets finer steps because the following frames copy it.
  The previous pool frame is held for the comparison (`HeldFrames`). A repeat reuses the measurement of its source: compared with
  itself it would look like a still scene (+0.06 to +0.08 dB at 60 fps in a 120 fps recording).
- PSNR in dB at 60 Mbps, NVENC spatial + temporal -> own, moving / still camera: HEVC P5 42.16 -> 42.46 / 47.89 -> 48.29; H.264 P4
  38.96 -> 39.55 / 41.19 -> 42.16. AV1 P5 is level with the prototype that used NVENC's block statistics (RTX 40 and newer only, dropped):
  b0 43.12 -> 43.13 / 49.19 -> 49.30, 4 B 42.87 -> 42.98 / 51.37 -> 51.58. That one was +0.2 / +0.4 above the driver's on a still camera, within
  +0.1 / -0.2 on a moving one.
- **Not with lossless** (`tuning=lossless`, `tune`/`preset` in `custom_options`): the map raises the constant QP of 0, measured 13% smaller
  HEVC and 19% smaller H.264 files with a delta of 8. NVENC does not open with its own AQ there, so the plan leaves AQ out with a warning.
- NV12 and P010 only, which is all CE encodes. Costs about one game fps.
- The readback is a plain `Map`: `D3D11_MAP_FLAG_DO_NOT_WAIT` refused one in twenty although the fence was complete.
  Longest wait under load 182 us.
- Log: `[OwnRateWork] CE computes the block QPs: ..`, at the end `N of M frames carried CE's QP map`;
  `unavailable (reason)` means NVENC does it.

### Own lookahead (2026-12-23)

NVENC's lookahead (`rc-lookahead`, level 0) evaluates every frame on the 3D engine, batched, so it survives 22 game fps but not 15, holds its depth in
4K input frames (about 25 MB each at 10 bit) and takes encoder speed. Beside CE's own AQ it improved nothing: -0.09 to +0.02 dB in
four scenes with 0 and 4 B-frames, HEVC the same.

- **CE's** uses the first pass below, which then runs with every rate control. For each 16x16 block of the small frame NVENC's motion search says
  what the frame before leaves over (`mbCost`). A following frame uses as much of a block as that prediction saved:
  `kept *= 1 - cost / (0.5 x deviation + 1.25)`, uses = 1 + the sum of `kept` over the next 4 frames, and the block gets finer steps by
  12 AV1 steps, 2 (HEVC) or 1 QP (H.264) per doubling against the frame's mean (`FollowingCosts`, `LogUses`). A repeat uses all that is left.
- PSNR against no lookahead at 60 Mbps: AV1 +0.11 dB, still camera +0.23, cuts every 40 frames +0.09, HEVC +0.10, H.264 +0.04; flat areas -0.04 to
  +0.18. The first version took the costs from the small encode's block statistics (RTX 40 and newer only): +0.13 / +0.17 / +0.11 / +0.11 / +0.05,
  flat areas 0.10-0.29 worse. 20 frames ahead equal 4, 1 frame gives half.
- **Rejected:** the plain frame difference in place of the costs (no gain in motion), an offset for the whole frame from it (none).
- The queue sends a frame once the next 4 are prepared (`EncoderSubmitQueueLimits::ahead`), so 4 more frames wait there; NVENC's kept 20 and more.
  Delay from hand-over to packet in the bad state at P4: about 90 ms, with NVENC's 170-340 ms and a queue that ran full in 2 of 4 runs.
- `lookahead=N` below 4 is honoured. With `rc-lookahead` in `custom_options`, or where CE's cannot run, NVENC's does, at the full depth.
- AV1 show-existing repeats are no longer ruled out by lookahead then: CE's inserts no key frames.
- Log: `CE computes the block QPs: .. lookahead=4`, at the end `lookahead: 2.97 uses per block` (1.00 means it found nothing to keep).

### Multi-pass and the own first pass

`qres` and `fullres` never improved the picture: CBR at 25 and 60 Mbps, with a scene cut every 45 frames and without, was
0.01-0.06 dB worse, the worst 5% of frames between 0.04 dB better and 0.38 dB worse. VBR gave the same answer. `auto` is a single
pass. What a second pass can do is keep the bitrate steadier at scene cuts.

- **NVENC per frame:** `fullres` is two encodes and no 3D job, so it only costs encoder time (97 fps at P5) and stays NVENC's. `qres`
  is shrink on 3D -> small encode -> evaluate on 3D -> encode, two turns.
- **Own first pass** (`EncoderFirstPass`, `encoder_first_pass.h`) for `qres` with VBR and CBR: CE draws a quarter-size luma frame in the
  conversion's turn, and NVENC's motion search compares it with the one before. The mean of what is left per block beyond 1 per pixel, against the
  mean of the last half second, moves the whole frame's QP through the map, 6 AV1 steps or 1.5 QP per doubling, at most three doublings.
- **Motion search** (`NvencMotionSearch`, `nvenc_motion_search.h`): `enableMEOnlyMode`, H.264, a session of its own that talks to the driver
  directly because FFmpeg cannot run the mode. NVIDIA lists it for every generation since Maxwell (Video Codec SDK 13.0 application note); only run on
  an RTX 5070. Not possible on a D3D12 device. 0.4 ms per frame, 0.94 at most beside 15 game fps in the bad state: only the session's first call
  waits for a GPU turn. About 250 per second cost a 4K AV1 P3 encoder 2.5%. `nvEncGetEncodePresetConfig` refuses the mode; an empty config works.
- **Until 2026-12-24 it was a small encode** (H.264 P1, constant QP 28) in FFmpeg, and the size of its packet decided. The motion search's total follows that
  size with a slope of 0.9-1.1 in five scenes (correlation 0.90-0.98), costs half the encoder time (184 per second: 5.4%) and needs no GPU turn for a
  new texture. That encode did, one game frame each: 113 of 480 slots lost in the first seconds beside 15 game fps.
- CBR 60 Mbps with a cut every 40 frames, single / small encode / motion search: AV1 PSNR 42.65 / 42.63 / 42.64, worst 5% 41.72 / 41.56 / 41.69,
  highest 100 ms x1.23 / x1.14 / x1.13; still camera x1.79 / x1.43 / x1.42. NVENC's own qres raised that peak (x1.29 against x1.21 single). With 4
  B-frames and lookahead, NVENC's was much worse in the worst 5% (40.79 against 41.91).
- Repeats go without a search and take the offset of their source; judged by their own size they cost 0.7 dB.
- **Overlap:** the encoder queue prepares the next frame before it sends this one if its conversion is done (`Callbacks::prepare`), so a
  backlog never leaves NVENC idle.
- **A D3D11 device of its own:** on the main encoder's device each result of the small encode came about 3 ms later and both got 2% slower.
- **`WarmUp()`** shows NVENC every texture once before the first frame. If not one of these searches works, `Init()` fails and NVENC's own first pass and lookahead
  take over (`[OwnRateWork] Own ... unavailable`). It opens them on CE's device first: opened by the first `Draw()` instead, while
  NVENC worked, each held up the capture thread for up to 98 ms (2-4 slots lost at every start, now 0; the log's `N textures opened late` should be 0).
- With `rate_control=cq` `qres` is left out with a warning in the log: same size, -0.03 dB, one GPU turn per frame. With `cqp` NVENC ignores it.
- **An encoder that does not open beside the motion search** (a session of its own; the driver limits how many a PC may have open) is tried once
  more without it, and NVENC does both (`GiveUpMotionSearchForOpen`, `[OwnRateWork] .. did not open beside CE's motion search`). If it fails again,
  the search was not the reason: with `encoder=auto` the next candidate starts with it.
- `multipass`, `rc`, `cq`, `qp`, `rc-lookahead`, `spatial-aq`, `aq-strength` or `temporal-aq` in `custom_options` ask for NVENC's own. FFmpeg knows
  the last four only with a dash; the option plan rewrites the underscore spelling of `config.ini` (`NvencOptionName`).
- Log: `[OwnRateWork] Motion search: N frames, F failed, .. QP offsets a..b, waited ..`; N is without the first frame and repeats.

## AV1 show-existing repeats (2026-10-17, implemented, hardware run pending)

Sources: `mediaengine/video/av1_obu.{h,cpp}` (header reader/writer),
`av1_show_existing.{h,cpp}` (submit ledger), `encoder_rate_compensation.{h,cpp}`,
`av1_show_existing_session.{h,cpp}` (VideoEncoder glue), FFmpeg patch
`tools/patches/ffmpeg/0005-nvenc-idr-free-dynamic-bitrate.patch`; tests
`tests/test_av1_obu.cpp`, `test_av1_show_existing.cpp`, `test_encoder_rate_compensation.cpp`,
`test_av1_show_existing_nvenc.cpp` (RTX hardware), `test_av1_show_existing_roundtrip.cpp`.

Why: session `20261017_193612` (0.1.7214, av1_nvenc 4K120 P010 p6 hq, VBR 125/200,
`b_frames=0`, RTX 5070 = one NVENC engine) averaged 7.39 of 8.33 ms per encode; in
two bursts fresh frames took ~10-13 ms. A re-encoded repeat costs a full NVENC slot,
so the overload pacer exited `reason=repeat_not_cheaper` (fresh 7.12 vs repeat 7.22 ms),
12-14 inject frames were trimmed at the hard cap, peak timeline debt 67 ms.

Mechanism: an eligible repeat slot sends nothing to NVENC. Behind the packet of the
frame it repeats, CE writes `TD (12 00) + OBU_FRAME_HEADER (1A 01 xx)` with
`show_existing_frame=1`, `frame_to_show_map_idx` = lowest bit of that frame's
`refresh_frame_flags` (`xx = 0x88 | idx << 4` without frame ids). For a non-key frame
it carries no residual and changes no decoder state (AV1 5.9.2); libaom and SVT-AV1
emit such units routinely, so this is not packet replay. Packet: `pts=dts=` slot,
duration 1, no key flag; MKV/MP4 strip the TD, FLV (enhanced RTMP `av01`) keeps it.
Slot count, PTS grid and track length are unchanged, so the A/V contract is too.

A composited pointer no longer rules this out by itself (2026-11-06). Session
`20261106_195839` re-encoded 1021 of 1056 repeats of a 12 s source-limited desktop
recording with reason `overlay` at about 42 KB each (51 Mbit/s, encoder headroom down to
90.8 fps), only because a drawn pointer could have moved. `RepeatSlotChangesOverlayPixels`
compares the overlay the slot would compose with the one the frame sent last carries:
position, shape, scale and visibility count, timestamps do not, and a face camera always
counts as a change. A frame copied from the composited cache has an unknown overlay, so
the next slot re-encodes. Wiring needs NVENC and was not run on hardware: the
`[AV1 ShowExisting] summary` should show far fewer `reencoded=overlay` on such a recording.

`[GpuMemory]` carries `rateFactor=` because W3 in that session grew 734 MB of unaccounted
media VRAM (614 to 1348 MB) in exactly its two stretches without frame generation, while
free repeats raised the rate up to x8.57. A larger NVENC rate buffer is only a suspicion;
the field exists to confirm or refute it on the next run.

Rules (all enforced by the ledger, violations disarm the session):
- The repeated frame must be showable: a shown KEY_FRAME is not (spec; libaom
  rejects it), so the first repeat after a key re-encodes. A frame with
  `refresh_frame_flags=0` sits in no slot.
- Eligible: `av1_nvenc`, CFR, `max_b_frames == 0`, lookahead off (NVENC inserts an
  unforced KEY_FRAME at scene cuts, measured), reference-neutral custom options only,
  bundled FFmpeg with patch 0005, rates scalable (`dyn_bitrate_supported`) unless CQP.
  Live streams are eligible.
- Arms only after the sequence header and one pipeline depth of P-frames verified.
- Per repeat: the repeat cache must hold exactly the frame sent last (cursor/face
  camera recompose re-encodes; overlay-freeze degradation qualifies), not right after
  a key, not when the keyframe cap is due, within the ledger bound.
- Keyframes: NVENC keeps its own GOP (counts encoded frames; a forced key resets the
  counter, measured 0/100/340/580 for gop 240 with a force at 100). CE predicts its keys
  and forces one only when repeats stretched a GOP to 2x keyframe_interval in output
  slots. CE-forced keys on the exact output grid were rejected: cutting NVENC's planned
  GOP cost 0.6-3.7 dB, and an open-ended GOP (`gop_size` INT_MAX) cost 2.5 dB even when
  re-encoding.
- Ledger bound: FFmpeg runs NVENC synchronously and returns a packet only after `delay`
  newer submits, so units wait behind it. Files allow 1 s of slots (a pipeline-sized
  bound kept ~60% of repeats encoded at one unique frame in ten); live streams keep the
  pipeline depth. `GetEncoderInFlightFrames` includes pending units.
- A submit that never reaches NVENC (queue drop, send failure) disarms: NVENC's GOP
  counter and CE's prediction diverge.
- Emergency (unshowable frame behind committed units, order mismatch): the slots are
  held as duration on that packet (or left as a gap), error log, disarm.

Rate control: NVENC budgets `averageBitRate / fps` per encoded frame and never sees
timestamps. Unscaled, show-existing cost unique frames 1.4 dB (every 2nd slot) to
8.5 dB (every 10th) under VBR. `SubmittedRateCompensation` scales bit_rate and
rc_max_rate by slots per encoded frame over a 0.5 s window (rounding-aware raise and
lower, short window lowers at once when the source speeds up), applied through patch
0005: FFmpeg's `reconfig_encoder` otherwise sets `resetEncoder=1, forceIDR=1` on every
bitrate change; `idr_free_bitrate_change=1` keeps the GOP and RC state (verified: no
key after a 4x change, `bitrate_reconfigs=1`). Live streams add a hard cap: budgets
in any second stay within 1.10x of the target, paid back down to 0.5x per frame;
a file overshoots only while the short window catches a speed-up (unit bound 1.5x).
Window lengths were chosen by measurement: 0.25 s lost on irregular cadences, 1 s
lagged cadence changes. NVENC rejections cap the factor.

Measured (RTX 5070, 640x360 120 fps VBR 1.5/3M, 720 slots, libaom-decoded luma PSNR
against the source, re-encoding vs show-existing):

| Pattern | NVENC frames | unique dB | shown dB |
|---|---|---|---|
| unique every 2nd | 720 -> 364 | 36.56 -> 39.12 | 36.56 -> 39.12 |
| unique every 10th | 720 -> 78 | 44.65 -> 48.35 | 44.78 -> 48.34 |
| varying cadence (file / live) | 720 -> 361 / 457 | 36.72 -> 37.67 / 37.69 | 37.49 -> 38.67 / 38.49 |
| irregular ~100 fps (file / live) | 720 -> 576 / 579 | 33.76 -> 33.95 / 33.88 | 33.77 -> 33.97 / 33.90 |
| all fresh | 240 -> 240 | byte-identical | byte-identical |

The hardware test asserts no loss (unique and shown PSNR >= re-encoding - 0.1 dB, worst
slot >= - 1 dB, bytes <= max(target, re-encoding) x 1.15). The round trip writes MKV,
MP4 and FLV, reads them back (FLV tags parsed by hand: no FLV demuxer is bundled), and
requires one packet per slot at its PTS, key flags only on keys, and every
show-existing slot to decode bit-identical to the slot before it.

Pacer: nothing changed there. Repeats that skip NVENC measure as ~submit overhead,
so `repeat_not_cheaper` no longer blocks the pacer under NVENC overload; which slots
repeat is still decided only by the existing CFR/pacer logic (smoothness unchanged).
HEVC/H.264 keep re-encoding.

Holds: a packet that cannot be re-shown (unexpected keyframe, unwritable unit) takes the committed slots behind
it as duration (`Av1HeldPacketDuration`: own slot plus holds, also when the finalize flush passes NVENC's 0).
Both video writers cap packet durations at two slots against bogus codec values; the cap now admits the hold
(`ce::mux::ClampCfrVideoPacketDuration` with `Av1ShowExistingSession::HeldSlotsInSink()`, set only around the
sink call). Before 2026-10-18 a hold of more than one slot was cut to two, and as the recording's last packet
the video ended before the CFR timeline and the audio (`test_av1_show_existing_hold_mux.cpp`: 100 ms instead of
150 ms in Matroska and MP4).

Diagnostics: `[AV1 ShowExisting] enabled (file|live): ... NVENC GOP N, CE forces a key
after M slots; arms after D; ledger bound B; bitrate follows encoded frames ...` or
`disabled: reason=...` at open; `armed after N verified packets (orderHintBits frameIds
decoderModel)`; a 10 s `window:` line and a finalize `summary:` (`shown`, `reencoded`
by reason `not_armed|disarmed|overlay|keyframe_due|after_keyframe|no_prior_frame|
ledger_bound`, `pendingPeak`, `holds`, `bitrate=xF (max, changes, peakCapped,
rejected)`, `forcedKeys`); `disarmed[ at pts]: reason=...` once; `NVENC rejected
bitrate xF`. Hardware check: a 4K120 p6 recording with a fluctuating game and a
static desktop phase, plus a short live stream; expect `shown` > 0, `holds=0`,
`rejected=0`, no `disarmed`, and the pacer entering instead of trimming under load.

## Starvation and VRAM backlog (audit 2026-10-16, after the fixes above)

Goal: no encoder starvation and minimal VRAM both with and without GPU
contention from the game. Items 1 and 3 are implemented (run pending).

1. **NVENC on its own D3D11 device (remaining coupling).** Implemented as the
   encoder device bridge above. Every timeline run
   before it showed `submit` = ~7-11 ms GPU against ~0.15 ms CPU in inject and
   dxgi_dup (`015331`: `submit=6813-11767|122-172`). After the staged-cache fix
   the only 3D command in that step after `avcodec_send_frame` is the Done
   timestamp, so on NVIDIA the first D3D11 command after an NVENC encode submit
   on the same device waits for that encode. The 3D queue therefore runs
   `conv N -> encode N submit -> [wait encode N] -> conv N+1`, and NVENC idles
   for conv N+1 plus CE's 3D turn after every frame. Without contention that
   costs ~2% (p6 at 98%). With a GPU-heavy game, CE's 3D turn (behind long game
   DMA packets) becomes per-frame NVENC idle time, so starvation returns.
   Probably the same device-level interop rule explains all the earlier stalls
   (fence Signal, Flush boundary, VP Blt, post-submit cache copy). A GPU-side
   `Wait` on the encoder device was rejected: either NVENC orders behind that
   device's 3D queue (same idle gap, now on the encoder device's 3D turn) or it
   does not honour it (torn input). The CPU wait leaves no 3D command between
   two encodes. Verify: timeline `submit` GPU ~0, then a contention run
   (dx12_test with a higher `gpu_load` so 3D reaches ~99%) at p5/p6, inject and
   dxgi_dup.
2. **Remaining VideoProcessor users** (proposed session "Shader YUV for scaled
   and FP16 SDR conversion"): scaled output (`CanConvertSdrYuvWithShader`
   reason `scaling`) and FP16 SDR input that is not normalized (inject scRGB
   swapchains). They need a shader scaler (area/multi-tap for downscale, left
   siting at output size) and FP16 normalization to the RGB10 intermediate.
   With the bridge the VP no longer shares a device with NVENC, which removes its
   coupling; a shader scaler remains useful for AMF/QSV and for D3D11-free
   conversion later. Scoped as near-term item 1 in `gpu-api-plan.md` (2026-10-24).
3. **VideoProcessor still initialized when unused:** fixed in `c5fb0690`.
   `InitVideoProcessor` only sets the geometry; `EnsureVideoProcessorObjects`
   creates the VP objects right before the Blt fallback, and the BGRA staging
   texture is created on demand there.
4. **Retained WGC/dxgi_dup reservoir is the main VRAM user.** dxgi_dup 4K
   10-bit (`015331` r0002): `copyPoolSlots=64`, prewarmed at startup,
   `estimatedPool=2025MB` (R10, ~31.6 MiB per slot), steady use 41-58 slots,
   because `wgc_smoothness_buffer_max_ms=300` × budget rate 150 fps = 45
   frames. With audio-latency compensation active, the full reservoir target is
   used (`media_main_encoder_06_loop_startup_warmup_sync.cpp`
   `smoothnessTargetDelayQpc`, note `no-op: audio-latency reservoir target
   dominates`), although the measured jitter floor was 16.7 ms (dup
   `deliveryGap max 13.9 ms`, `jitter max 6.1 ms`). The 300 ms comes from WGC
   delivery gaps of 170-200 ms under GPU-bound VRR (Strange Brigade, Fortnite;
   `wgc-capture.md`). WGC 10-bit SDR adds FP16 source buffers (WinRT rejects
   R10 pools): 12 × ~63 MiB ≈ 760 MiB. Options:
   - (a) a per-backend depth: dxgi_dup sized from measured delivery jitter with
     margin instead of 300 ms (needs a contention run; the depth must be fixed at
     start because the A/V delay is not changed live);
   - (b) retained frames stored as P010 instead of R10 (-25%; cursor and
     overlay composite would then happen in YUV);
   - (c) lazy slot growth instead of prewarming 64 (small gain, since the
     reservoir fills to its target);
   - (d) fewer WGC FP16 source buffers if copy-out stays fast under contention.
   Analysis 2026-10-16 (user: no option may make capture less smooth or
   reliable, and simply holding fewer frames is not wanted): with a fixed
   300 ms delay a raw-frame FIFO always holds delay x rate frames. Ingress is
   already metered at 1.25 x output (`kWgcSmoothnessBufferSourceRatePermille`),
   so pruning frames no CFR slot will ever select saves at most ~20% and depends
   on the pacer's nearest-target alignment. Steady use (41-58 of 64 slots) is
   close to the computed need, so lazy growth gains little. The levers that keep
   the full 300 ms are structural:
   - store retained frames already converted to the encoder's YUV (P010 -25%,
     NV12 -62% for 8-bit), ideally as encoder pool frames (zero copy at output).
     Open: cursor/face-camera composition then happens per source frame at
     arrival (needs the cursor state of that frame's content time) or in YUV;
   - hold the delay as encoded packets instead of raw frames: WGC delivers in
     timestamp order, so CFR slots (and repeats for slots without a source
     frame) can be decided on arrival and only compressed packets wait for audio.
     This changes pacing (NVENC must absorb delivery bursts; today the reservoir
     smooths them) and the live-edge/repeat logic, so it is a redesign with its
     own validation, not a tweak.
   Implemented 2026-10-16 (`wgc_retained_yuv=true`, hardware run pending):
   `wgc-reservoir-vram-design.md`. Retained YUV (P010/NV12)
   converted at ingress with the encoder's own parameters, copied into an
   encoder pool frame per output slot, cursor and face camera patched into that
   copy in YUV at the unchanged per-slot timing (arrival-time composition is
   ruled out: on a static desktop every output is a repeat and the cursor would
   freeze). Depth, slot count, selection and A/V contract stay the same. 4K:
   dup 10-bit 2025 -> 1519 MiB, 8-bit 2025 -> 759 MiB; HDR (FP16 retained
   today, budget-capped below 300 ms) -> 1519 MiB at full depth. Zero copy and
   packet-held delay are rejected: overlays and NVENC lifetime need separate
   surfaces anyway, and decide-on-arrival turns delivery gaps into NVENC bursts
   that a 98%-busy p6 encoder cannot absorb, while the raw backlog stays about
   one gap deep. Correction to the figure above: compact WGC uses 8 FP16 source
   buffers at 120 fps (`max(8, (fps+14)/15)`, 12 only from ~166 fps), ~506 MiB.
5. **NVENC pipeline depth:** `surfaces=13 inFlight=12` (100 ms,
   `kNvencPipelineLatencyBudgetMs`) was sized against the VP-coupled queue
   wait. FFmpeg holds `delay` frames before returning packets, so ~12 P010
   pool textures (4K ≈ 24.9 MB each, ~300 MB) stay allocated, plus 92 ms of
   packet latency, even when idle. After item 1, re-size from the measured
   3D-queue latency under contention (separate `delay` from `surfaces` if that
   helps).
6. Other VRAM:
   - inject ring: 16 exported KMT slots (pipeline-owned `EncoderTextureExport`
     since 2026-11-07; 4K RGBA8 ≈ 33 MB each, ~530 MB),
     tied to high-fps sources × content delay;
   - repeat cache: now 2 × P010 (+25 MB for the staged spare).

The encoder still learns its encode-time average during the first 1.5 seconds
of live output, but one-time priming samples cannot raise the bottleneck flag or
the `Encoder approaching capacity` warning. Sustained post-startup pressure
continues to use the same 85% warning threshold and five-second rate limit.

Open runtime-validation boundary: compile/unit coverage cannot prove every
driver/codec/GPU combination. Fresh high-load captures should cover H.264,
HEVC, and AV1; B-frame counts 0 and 4; lookahead off/auto; split AQ modes;
automatic and explicit B-reference modes; split encoding auto/forced/explicit;
and stop/finalization. Multi-engine throughput and compression-efficiency
comparisons require a GPU with multiple physical NVENC engines, such as the
target RTX 4090/5090 class; a single-engine or otherwise unsupported
configuration can validate fallback and bitstream integrity but not scaling.
Check for NVENC initialization errors, device removal, picture-type errors,
corrupted decodes, cadence regressions, and increased encode pressure.

Focused config/option-planning coverage and short 4K/60 preset-p7 forced-split
HEVC/AV1 smoke encodes pass. Clean product build `0.1.5105` and its complete
native/six-test Python gate pass. Multi-engine scaling remains unverified on the
available hardware and must be measured on the target RTX 4090/5090 class.
