# NVENC Bitrate Reserve (VBR)

Last verified: 2026-12-30 (RTX 5070, synthetic pictures through `VideoEncoder`, and one Fortnite recording)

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
- Neither bitrate is changed, no extra keyframe is placed.
- The next scene's burst depends on what was saved since the last new start, from nothing to the full reserve. If it starts with nothing
  saved, it is encoded like a recording that begins there: 5.3 instead of 8.7 Mbps in the first second, then the average (4). With
  125/200 Mbps and a keyframe every 2 s, black restarts at every keyframe, so 0 to 3.3 s at the maximum are saved up.
- How long a scene stays near the maximum depends on what is saved when it begins: 2-4 s in the tests, by design at most about
  5 s plus NVENC's own 2-4 s. A file with long quiet parts ends **below** its average; that is intended.
- Active with `rate_control=vbr` in files and the replay buffer, on NVENC. Not in live streams, with CQ/CBR/CQP, an `rc` in
  `custom_options`, no maximum above the average, no regular keyframes, or where NVENC itself holds frames back (its own lookahead or
  B-frame order: a keyframe is then not the next picture it encodes).
- AMF, Quick Sync and Media Foundation are unchanged: see "Other encoders".

## Measured (640x360, 4/8 Mbps, 14 s quiet, 24 s busy; without -> with)

| Case | seconds near maximum | scene start QP | highest quiet QP |
|---|---|---|---|
| AV1 defaults | 14 -> 2 | 138.1 -> 138.1 | 4 -> 33 (of 255) |
| HEVC defaults | 14 -> 2 | 27.2 -> 27.2 | 8 -> 18 |
| H.264 defaults | 14 -> 2 | 27.5 -> 27.5 | 8 -> 17 |
| AV1, 4 B-frames, own AQ, qres, lookahead | 14 -> 2 | 129.8 -> 127.0 | 14 -> 27 (of 255) |
| HEVC menu at 45% of the average | 9 -> 4 | 27.2 -> 27.2 | 8 -> 19 |
| HEVC, new start on the scene's first frame | 14 -> 0 | 27.2 -> 30.9 | 8 -> 18 |
| H.264, same | 14 -> 0 | 27.5 -> 30.8 | 8 -> 17 |
| AV1, same | 14 -> 0 | 138.1 -> 141.0 | 4 -> 33 (of 255) |

Keyframe count unchanged; an independent decoder returned all 4560 pictures of every file, and every
picture of clips saved from the replay buffer (AV1, HEVC with B-frames).

Window after 30 s of black, all three codecs alike: 5 s gives 2 s near the maximum, 20 s gives 10 s. 10 s gave none, because its last
new start fell on the scene's first frame; that is a matter of timing and happens with every window. 5 s was kept.

## Game run (2026-12-30, 0.1.7887, Fortnite, WGC, AV1 4K120, 125/200 Mbps, own B-frames, qres, lookahead)

273 s with 30 s of black while tabbed out. Afterwards 220, 184, 161, 128, 65 Mbps in the first seconds, then 127.5 on average over the
remaining 233 s, 11 of them above 185. Highest 10 s: 180, highest 30 s: 151, highest 60 s: 135. Before the change 128 s of black were
followed by 195 for 4.5 minutes. 16 restarts, none refused; keyframes still at most 2.00 s apart; no encoder drops; audio exactly as
long as the video. `saved=-437 Mbit` in the summary: NVENC had spent that much more than the average since the last restart.

## Rejected

- **Lowering the maximum:** NVENC still wants to spend, so ordinary play would use up every burst.
- **Lowering the average while the account is full** (built and measured): it bounds the account, but the first 6-22 frames of the
  next scene came out at the coarsest QP, because they enter the encoder before the first large packet comes back. Harmless only
  from half the average up, and then black pictures still save without end.
- Test content: noise of single pixels makes AV1 without B-frames stay at the maximum (7.9 for 4 Mbps), with no quiet part and no
  reserve. Noise of 2x2 pixels does not. Not seen with real pictures.

## Other encoders (interfaces read 2026-12-30, nothing measured or built)

Whether they save up quiet parts as NVENC does is **unknown**. The user decided to only document this for now.

| Encoder | What the interface offers | Idea |
|---|---|---|
| Quick Sync | `mfxExtCodingOption3::WinBRCMaxAvgKbps` / `WinBRCSize`: maximum bitrate averaged over a sliding window of frames, documented for CBR, VBR, LA, LA_HRD and QVBR (`vpl/mfxstructures.h`). FFmpeg's `qsvenc.c` does not set it | Small FFmpeg patch; ask through Query and leave it out when refused. `WinBRCMaxAvgKbps` is 16 bit and scaled by `BRCParamMultiplier` |
| AMF | Target and peak bitrate, VBV size and initial fullness, enforce HRD (`amfenc_*.c`, AMF headers). No window and no reset of the rate control found | None that is safe without hardware |
| Media Foundation | Mean and maximum bitrate, buffer size, several VBR modes (`mfenc.c`) | Can be measured on the NVIDIA development PC first |

- `buffer_size` is not expected to help: a VBV normally bounds bursts above the maximum, not how long the encoder stays at it.
- Lowering the average in quiet parts starved the next scene on NVENC (see "Rejected"). Reopening the encoder during a recording
  risks stutter and a broken file.
- Risk of the window: a driver may accept it and still handle it badly, e.g. cut quality hard once the limit is reached.
- To learn it from users: 30 s of demanding play, 2 minutes black or still, 2 minutes of the same play, with VBR and the maximum
  well above the average. Affected if the second part stays near the maximum for much longer than the first. Needs the file or its
  bitrate over time; the media log only has the average and the peaks. Logging what was saved up and the seconds near the maximum
  for every encoder would make a normal log enough (idea, not built).

## Diagnostics

`[BitrateReserve] enabled: ...`, `off: <reason>`, `off: NVENC refused ...`, `summary: restarts=N saved=X of Y Mbit`. FFmpeg counts in
`rate_control_resets` and `rate_control_reset_failures`.

## Open

- Whether a step is visible at the keyframes of a still menu has not been judged by eye.
- The report of 88-89 for 80 Mbps over a whole file is not explained by this (`nvenc-encoding.md`, "Achieved bitrate and overshoot").
