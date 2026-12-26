# Encoder Auto Selection (`[Video] encoder=auto`)

Last cross-checked: 2026-10-19 (first-frame re-Init kept the binding; introduced 2026-10-18; RTX 5070 unit-test
probe: `auto` -> `av1_nvenc` 10-bit, one 217 ms probe; `h264_auto` -> `h264_nvenc`; AMD/Intel/hybrid paths not yet
run on hardware)

Primary sources:
- `common/config/encoder_auto_request.h` (request grammar), `common/config/config_load_overlay.cpp` (default)
- `common/config/live_stream_config.cpp` (`SelectH264Encoder`: `auto` -> `h264_auto`)
- `mediaengine/video/encoder_auto_select.{h,cpp}` (ranking, `ChooseAutoEncoder`)
- `mediaengine/video/encoder_auto_probe.{h,cpp}` (contract check, real open, per-process cache, provisional name)
- `mediaengine/video/video_encoder_auto.cpp` (`ResolveAutoEncoder`, `EnsureDevice` retry loop)
- `mediaengine/engine/screen_grab_adapter.{h,cpp}`, `mediaengine/engine/mediaengine.cpp` (`MediaEngine_GetD3D11Device`)
- `tests/test_encoder_auto_select.cpp`, `tests/test_encoder_auto_probe.cpp`

## Contract

- `encoder=auto` is the default (template and `GetStr` fallback). `av1_auto`, `hevc_auto`, `h264_auto` restrict the
  family. Any other value is a concrete FFmpeg encoder, used as given and never switched (`README.md`).
- Existing `config.ini` files keep the encoder they name: the template only seeds a missing config and the installer
  writes `config.ini.new` beside an existing one.
- Config loading never resolves: `VideoConfig::encoder` stays `auto` in `AppConfig`, so `MediaEngineConfigEquals`
  stays stable and the hook process never probes. Live streaming maps any auto request to `h264_auto`.

## Ranking and choice

- Candidates per adapter vendor (DXGI `VendorId`): vendor wrapper for AV1, HEVC, H.264 (`_nvenc` 0x10DE, `_amf`
  0x1002, `_qsv` 0x8086), then `av1_mf`, `hevc_mf`, `h264_mf`. Unknown vendors get MF only; software adapters none.
- `bit_depth` auto or 10 -> 10-bit pass first (best candidate that opens at P010 with the HDR contract unless
  `color_space=bt709`), then an 8-bit pass. `bit_depth=8` -> 8-bit pass only. The choice therefore does not depend
  on the per-recording source (HDR or >8 bpc), so it is stable per GPU.
- No device tables: every candidate is opened for real. VP9 is not a candidate: the pipeline has no VP9 option or
  format support, and no Intel generation encodes VP9 without also encoding HEVC.

## `bit_depth=auto` and an encoder without 10-bit

- One policy decides the depth of a recording, `ce::video_format::Use10BitOutput`: 8 and 10 are literal; auto follows a
  10-bit source (R10/FP16 input or a display above 8 bpc) where the encoder records 10-bit, and is 8-bit otherwise. HDR
  output stays 10-bit, so an encoder without it still refuses the recording: HDR is never tone-mapped unasked.
- What the settings rule out is `ce::video::TenBitRefusal` (WMF, H.264 on AMF/Quick Sync, AMF's pre-analysis rate
  controls), the same text the option plan reports. What only the card knows (10-bit H.264 on NVENC, HEVC on old cards)
  is `ProbeEncoderTenBitSdr`: opens the concrete encoder at 10-bit SDR, then at 8-bit, with the probe cache below. Only
  "8-bit opens, 10-bit does not" counts; an encoder that opens with neither is left to the real open and its error.
- `VideoEncoder::ResolveEncoderTenBit` asks at `ensure-device` and `retained-route`, only for a 10-bit SDR source with
  auto, so nobody else pays the probe (about 0.2 s once per process). The answer lives in `AutoEncoderBinding::tenBit`.
- The retained reservoir is converted before the encoder opens and its frames are copied as they are. Once its route is
  10-bit the output stays 10-bit (`slotsAre10Bit`), because a P010 slot in an NV12 recording would be refused frame by frame.
- Log: `[VideoEncoder] bit_depth=auto: 10-bit SDR source is recorded as 8-bit with <encoder> (<reason>)`.
- Until 2026-12-26 auto was 10-bit for every 10-bit source and those encoders did not start the recording.
  `tests/test_video_encoder_auto_depth.cpp` records through WMF and NVENC.

## Probe (`encoder_auto_probe.cpp`)

1. Contract check without the GPU (never cached): compiled in, `ResolveVideoFormat` (pixel/sw format, Quick Sync
   route), `avformat_query_codec` against the configured container (`flv` for live), `BuildEncoderOptionPlan` errors
   (10-bit H.264 on AMF/QSV/MF, HDR H.264, MF 10-bit).
2. Real open on a private D3D11 device of that adapter (VIDEO|BGRA): D3D11VA device + `BindFlags RENDER_TARGET`
   frames (QSV derived from them with `MAP_DIRECT`, as in `EnsureDeviceOnce`), plan codec fields + generated and
   required options, 1280x720, `avcodec_open2`. Custom options are not applied.
3. Cache key `luid|encoder|pix_fmt|sw_format|hdr|sdr`, process lifetime, behind one leaf mutex
   (`g_AutoEncoderMutex`, never held with another CE lock). Device-creation failures are not cached.

## Where the GPU is decided

- `VideoEncoder::Init`: provisional concrete name (`ProvisionalAutoEncoder`: last resolution of the request, else the
  first compiled candidate for the first high-performance GPU's vendor), no probe, so every name-derived helper
  (`EncoderVendorId`, `EncoderUsesSeparateDevice`, `UsesQsvHardwareFrames`, ...) sees a real name.
- `ResolveAutoEncoder(site)` runs at `Start`, `EnsureDeviceOnce` (after the device exists, before any codec use) and
  the retained-route query. Adapter: the encoder's own device, else the inject LUID, else the shared screen-grab
  device. Only while `initDone` is false; a change frees `codecCtx` and the frames contexts (bridge vs CE device and
  QSV derivation belong to the old encoder) and reallocates the context.
- Screen grab: `MediaEngine_GetD3D11Device` passes a probe predicate to `ChooseScreenGrabAdapter`: monitor-driving
  hardware adapters first, then high-performance order; adapters without a usable encoder are passed over; none ->
  the vendor-free choice plus `autoEncoderMissing`. The hybrid-laptop default is the panel's iGPU (no cross-adapter
  copy, dGPU may sleep), not the "best codec anywhere".
- Inject: the encode device is created on the game's LUID, so the game's GPU decides.
- Internal re-initialization keeps the binding: the first frame (`PrepareFrameD3D11`, `ReinitForFormatModeChange`
  while `initDone` is false) and a format-mode change run `ReinitWithSavedConfig`, which restores `autoEncoder`
  (request, resolved adapter, exclusions) around `Init(savedConfig)`. Fixed 2026-10-19: both sites called `Init`
  directly, `savedConfig.encoder` was already concrete, so Init cleared the request and every later
  `ResolveAutoEncoder` returned early - no reselection and no real-open retry from the first frame on. Only an
  external `Init` (a new recording's config) starts a fresh binding.

## Real-open retry

`EnsureDevice` loops `EnsureDeviceOnce`; when it fails with `codecOpenFailed` (a hardware open or QSV derivation)
and no stream was committed, `ResolveAutoEncoder("open-failed", true)` excludes the current name (per VideoEncoder,
cleared on adapter change) and picks the next. Configuration errors (no `codecOpenFailed`) are not retried, so a bad
config never burns candidates. Typical trigger the probe cannot see: H.264 above the hardware's maximum width.
The retry itself is not unit-tested (needs a real failing open); `EncoderAutoProbeTest.FirstFrameReinitialization*`
covers the binding it depends on surviving the first-frame Init.

## Diagnostics

- `[EncoderAuto] encoder=auto: provisional X until the encode GPU is known` (Init).
- `[EncoderAuto] Probe <enc> <pix>/<sw>[ hdr] on "<GPU>": ok|<reason> (N ms)` once per cache entry.
- `[EncoderAuto] request=auto adapter="..." vendor=0x.... luid=... bit_depth=... -> <enc> (10bit= candidates=
  excluded= probes= hw= cached= ms) trail: av1_nvenc:10=ok ... site=<site>`; trail capped at 8 entries.
- `[EncoderAuto] <site>: encoder A -> B`, `... failed its real open; retrying ...`.
- `[EncoderAuto] reinit: request=auto kept with encoder=X resolved=0|1 excluded=N ok=0|1` per internal Init.
- Screen-grab line gains `reason=auto-encoder-*` and `(encoder=auto found no usable encoder on any GPU)`.

## Open questions / stale-risk

- Hardware runs pending on AMD (AMF AV1/HEVC), Intel (QSV, Arc AV1), hybrid laptops and a GPU without AV1.
- FFmpeg logs a failed candidate's own error (e.g. `[av1_nvenc] ... not supported`) once per process; expected.
- A driver update without reboot keeps the cached result until CE restarts (LUIDs normally change with it).
- Fixed 2026-10-19, not auto-specific: the first-frame re-Init runs without a `Stop()` and `Init` allocated new
  `fmtCtx`/`codecCtx` over the old ones (one unopened pair leaked per recording start). `Init` now releases them and
  refuses an open encoder (`recording-output-paths.md`).
