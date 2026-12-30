# NVENC Bitrate Reserve (VBR)

Last verified: 2026-12-30 (RTX 5070, synthetic pictures through `VideoEncoder`; no game run yet)

Primary sources:
- `mediaengine/video/encoder_bitrate_reserve.{h,cpp}`, `av1_show_existing_session.{h,cpp}` (`BoundSavings`, `StartReserve`)
- `tools/patches/ffmpeg/0013-nvenc-rate-control-reset.patch`
- `tests/test_encoder_bitrate_reserve.cpp` (model), `tests/test_encoder_bitrate_reserve_nvenc.cpp` (GPU, all three codecs)

## Summary

NVENC's VBR meets the average over the whole session. What quiet parts leave over is kept without limit and spent later at up to the
maximum. CE now empties that account at a keyframe that is due anyway, before it can hold more than 5 s at the maximum bitrate.

## Evidence

- Fortnite session `20261230_015641` (0.1.7170, AV1 4K120, average 125, maximum 200 Mbps): 128 s of black while tabbed out, then
  195 Mbps on average for the last 4.5 minutes, 121 over the whole file. Six other recordings: the running average is always
  steered back to 125-127; after a quiet start 200 Mbps until it is there, then it drops at once.
- Same in tests with H.264, HEVC and AV1: 20 s of a still picture paid for 11-16 s at the maximum on content that settles at half
  of it. Without a quiet part a hard scene gets the maximum for 1-2 s and is near the average after about 4 s.

## Behaviour

- Account per frame: average / fps minus the packet, without frames still in the encoder. At a due keyframe: if the savings plus
  those of one more interval exceed `(maximum - average) x 5 s`, the rate control starts anew with that keyframe.
- Neither bitrate is changed, no extra keyframe is placed, the first frames of the next scene get what they got before.
- How long a scene stays near the maximum depends on what is saved when it begins: 2-4 s in the tests, by design at most about
  5 s plus NVENC's own 2-4 s. A file with long quiet parts ends **below** its average; that is intended.
- Active with `rate_control=vbr` in files and the replay buffer, on NVENC. Not in live streams, with CQ/CBR/CQP, an `rc` in
  `custom_options`, no maximum above the average, no regular keyframes, or where NVENC itself holds frames back (its own lookahead or
  B-frame order: a keyframe is then not the next picture it encodes).
- AMF, Quick Sync and Media Foundation: not looked at.

## Measured (640x360, 4/8 Mbps, 14 s quiet, 24 s busy; without -> with)

| Case | seconds near maximum | scene start QP | highest quiet QP |
|---|---|---|---|
| AV1 defaults | 14 -> 2 | 138.1 -> 138.1 | 4 -> 33 (of 255) |
| HEVC defaults | 14 -> 2 | 27.2 -> 27.2 | 8 -> 18 |
| H.264 defaults | 14 -> 2 | 27.5 -> 27.5 | 8 -> 17 |
| AV1, 4 B-frames, own AQ, qres, lookahead | 14 -> 2 | 129.8 -> 127.0 | 14 -> 27 (of 255) |
| HEVC menu at 45% of the average | 9 -> 4 | 27.2 -> 27.2 | 8 -> 19 |

Keyframe count unchanged; an independent decoder returned all 4560 pictures of every file.

## Rejected

- **Lowering the maximum:** NVENC still wants to spend, so ordinary play would use up every burst.
- **Lowering the average while the account is full** (built and measured): it bounds the account, but the first 6-22 frames of the
  next scene came out at the coarsest QP, because they enter the encoder before the first large packet comes back. Harmless only
  from half the average up, and then black pictures still save without end.
- Test content: noise of single pixels makes AV1 without B-frames stay at the maximum (7.9 for 4 Mbps), with no quiet part and no
  reserve. Noise of 2x2 pixels does not. Not seen with real pictures.

## Diagnostics

`[BitrateReserve] enabled: ...`, `off: <reason>`, `off: NVENC refused ...`, `summary: restarts=N saved=X of Y Mbit`. FFmpeg counts in
`rate_control_resets` and `rate_control_reset_failures`.

## Open

- First game recording: after a black or menu stretch `peak10s` in `[VideoEncoder] Video bitrate:` should stay clearly below the maximum
  more often, and no visible step at the keyframes of a still menu.
- The report of 88-89 for 80 Mbps over a whole file is not explained by this (`nvenc-encoding.md`, "Achieved bitrate and overshoot").
