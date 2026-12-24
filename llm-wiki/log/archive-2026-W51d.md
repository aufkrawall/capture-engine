# llm-wiki Log Archive: 2026-W51d (2026-12-19)

### 2026-12-19 - The Windows 10 WGC freeze is a deadlock, not the session close

- The reporter's right session (0.1.7168, 19045): callback and encoder stand still 160 s into an MKV recording, minutes before
  the stop. WGC's callback owns the D3D11 device's lock there and CE's lock order was the opposite. Evidence, fix and what is
  measured by whom: `wgc-capture.md`, "The capture callback can own the device's lock". Windows 10 run pending.
- The close-in-background change of the same day addressed a guess. Lesson: a stop that hangs is judged from the last sign of
  life of every thread, not from the stop's own last line.
- New: a live CFR recording without an encoded frame for 10 s is logged and dumped (`[RecordingProgress]`).

### 2026-12-19 - MP4/MOV recordings are hybrid: fragments while recording, a regular file at stop

- `[Output] mp4_mode=hybrid|regular|fragmented` replaces `fragmented_mp4` (read, ignored). Facts, proof and log lines:
  `recording-output-paths.md`, "MP4/MOV file types". User test pending: network drive, long WGC recording, forced end.
- Found on the way: FFmpeg refuses a file that ends inside a `moof`, so some interrupted fragmented recordings were kept as
  `capture_incomplete_*` although all earlier fragments were intact.
- `VideoConfig` is compared as a whole now; the hand-kept field list had missed the MP4 switch.

### 2026-12-19 - Stopping a WGC recording no longer waits for Windows to close the capture

- Began as a guess at the Windows 10 report above, which turned out to be a deadlock. Design, log lines and what is unproven:
  `wgc-capture.md`, "Nothing waits for Windows to close a capture".
- MP4 is not the cause by itself: the WGC stop waits for nothing a stalled writer holds. The repaired file says
  `fragmented_mp4=true` or a file that was already complete, because a plain MP4 without its index cannot be repaired.
- Asking for logs: name the folder from before the restart, with a `media_*.log` inside. The newest one is always the wrong one
  after a hang.

### 2026-12-19 - A game's track starts in place, and a driver stall is no overload

- Both follow from `20261219_192207` and are fixed, hardware run pending. `multi-audio-capture.md`, "The first recorded packet":
  the answer about the stream's delay came milliseconds after the start, so 3 of 6 recordings began 3-7 ms early.
  `cfr-capture-sync.md`, "A stall is no overload".
- Log wording: corrections in silence are `silentCorrections`, no longer gaps or bridges. Check next time: `delay found ...;
  corrected before any of it was recorded` in every recording with at least 0.75 s of game sound before the start.

### 2026-12-19 - WGC against desktop duplication on 0.1.7762: equally smooth

- Session `20261219_192207` (Fortnite, 19:37 min WGC, then 23:08 min desktop duplication): keeping both pictures of a pair works,
  0.38 repeats a second (3.46 before) against 0.49. Numbers: `cfr-capture-sync.md`, "Source frames that repeat a timestamp".
- Tracks exactly as long as the video, bitrate +0.1%. The 5.9 ms "gap" in the game's track was a correction made in
  silence, not a loss. Other repeats are alt-tabs, loading and the game's own 30 and 60 fps screens.
- Rare: the encoder thread was held for 35-75 ms without using CPU, once in play (20:14:31, 2 repeats) and at loading.

### 2026-12-19 - Frames with a repeated timestamp are pictures of their own

- Session `20261219_184509` (0.1.7761, Fortnite, WGC, 15:25 min): 948 of 953 compared second frames showed a new picture and
  none was shown again, so dropping them loses pictures. Numbers and what a fix has to do: `cfr-capture-sync.md`, "Source
  frames that repeat a timestamp".
- Fixed the same day: CFR recordings keep both and the smoother places them. Desktop duplication has no such pairs and was the
  smoother one in the old logs (0.0-1.4 against 2.5-3.5 repeats a second). Hardware run pending.
- `SameStampFramesTest` was flaky (it read back without waiting); the tests now wait, capture still never does.
- Rest of the run clean: no lost audio, all tracks as long as the video, bitrate -0.6% of the target. 1,350 black frames are
  the recording start and an 11 s alt-tab (`[PrivacyBlackout]`), as intended.

### 2026-12-19 - 35 min WGC run on 0.1.7760: audio clean, one open question about the picture

- Session `20261219_174638` (Fortnite): no lost packet in the game's track, also while loading at 85% CPU; `gapEvents=0`,
  `bridged=0/0`; no start warnings. The recording start itself was only at 43% CPU, so the 98% case and the cover have not run.
  Tracks within 0.45 ms at all sampled points; the program stream was renewed at 22:33 (30.14 -> 1.26 ms) without a cut.
- Open: whether the second frame of a pair with one timestamp shows a new picture. Now measured and logged, see
  `cfr-capture-sync.md`, "Source frames that repeat a timestamp". The expected R10 pool refusal is no longer a warning.

### 2026-12-19 - First VBR and drift run: both fine, but the game's track had holes

- Session `20261219_073241` (0.1.7759, Fortnite twice, 15 and 17 min): bitrate +0.1% and +1.1% of the target with one-second
  peaks of 210 and 216 at a maximum of 200 Mbps; the two tracks within 0.2 ms after 3 and 10 min, so the drift fix works;
  video complete, repeats only where the game delivered no frames (start, alt-tab, loading). The network target stalled for up
  to 2.4 s without loss.
- Found: short holes in the game's track, lost and not paused. Fixed by priority, precise polling and a cover for what still
  gets lost; the log now names who lost it. The overrun warning at the start was about sound from before the recording.
  Details: `multi-audio-capture.md`, "Lost packets".

### 2026-12-19 - User report: VBR 10% above its limit, scaling settings shown at the native size

- Scaling rows are hidden while they do nothing (`webui-settings-fields.md`); 0 is accepted and explained as maximum bitrate.
- Overshoot: rate control unchanged until the cause is known. The log now states achieved against target bitrate; candidate
  causes in `nvenc-encoding.md`, "Achieved bitrate and overshoot". Waiting for the user's log.
