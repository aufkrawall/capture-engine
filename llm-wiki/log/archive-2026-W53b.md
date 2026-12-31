# llm-wiki Log Archive: 2026-12-28 .. 2026-12-30

### 2026-12-30 - GPU power missing on a GTX 1050 Ti; the library's NVIDIA update is expensive

- Tester log `20261230_111849`: NVML refuses power and the library asks NVML too, while RTSS uses NVAPI's power monitor. That is now CE's fallback; unconfirmed on his card.
- One wanted GPU value ran all of the library's driver calls every second. Single NVIDIA cards are now read natively, only what is switched on:
  `overlay-host-telemetry.md`, "NVIDIA values without the library". RTX 50 hotspot without the library's GPU part is untested on hardware.

### 2026-12-30 - Dead Space (2023) crashes 7 s after launch: cause open, no fix made

- Tester session `20261230_185427` (0.1.7170, DX12, Streamline 1.x, Steam overlay and RTSS loaded): access violation in the game's job thread
  at `Dead Space.exe+0x13EBC2C`, about 1.4 s after the first Present. No CE frame in the unwound chain. The module loads on that thread at
  18:54:43.87 are later than the fault (`ageMs=2157` at 45.601), so they are its aftermath.
- Decoded from the dump: `field = layout + 0x20 + id * 32` with `id=0xFAE30526`. The layout is `JointModifySet`, whose ids are 0-15. The lookup is right,
  its input is garbage. The caller (`+0x1051BC4C`) lies in the executable's 320 MB RWX `.00cfg` section, which is the copy protection's code.
- Not shown to be CE: the difference to a valid id matches no add/sub/xor of original and patched bytes of the 38 logged inline-hook entries.
  Not ruled out: CE's 15 import-table patches in the executable's `.sxdata` (`RVA 0x19F1A000`), `ntdll` fatal/`LdrLoadDll` inline hooks, combinations of values, RTSS, Steam, or the game alone.
- Diagnostic fixes landed: `FaultNeighborhoodCollector::Collect` now preserves `RSP`-proximity order (`ExtractStackCandidatePointers` in `common/crash/fault_neighborhood_policy.h`) so immediate callers like `[rsp+0x28]` are not evicted by lower-address outer frames; added opt-in zero-overhead `hook_diag_isolate.txt` / `CE_HOOK_ISOLATE` (`hook/runtime/hook_diag_isolate*.h`) with `safe_probe`, `minimal_dx12`, and `dormant` presets for one-build tester bisection.
- Next: tester run with `Dead Space.exe: safe_probe` (and `dormant` if it still crashes), plus baseline check with CE closed / without RTSS. Do not alter default hooking before that.

### 2026-12-30 - Settings for the local cache

- `[Output] local_cache` / `local_cache_dir` with Web UI rows. The switch covers a slow destination only; a lost one is always bridged. A spool
  outside the usual folder leaves a note for recovery: `recording-output-paths.md`, "Slow and lost destinations". Pending on hardware.

### 2026-12-30 - A network share that stalled for nine minutes ruined a recording

- `20261230_040042` r0002: 30% repeats, 20.5 s behind, encoder idle. The spool only started when a write failed. Now the destination has its
  own thread, 64 MB of memory and then the local spool, which is emptied while recording: `recording-output-paths.md`, "Slow and lost destinations".
- The byte budget dropped 95% of the fresh frames and saved 10% of the bytes, because VBR spent them on the rest. It now lowers
  the bitrate and keeps every frame (user decision), and capacity is an average: `cfr-capture-sync.md`, "Mux writer byte budget". Pending on hardware.

### 2026-12-30 - NVENC VBR no longer saves up quiet parts without limit

- Fortnite session `20261230_015641` was healthy, but 128 s of black were followed by 4.5 minutes at 195 of 200 Mbps (average 125).
  NVENC balances the average over the whole session; same with all three codecs. Details: `nvenc-bitrate-reserve.md`.
- `EncoderBitrateReserve` and FFmpeg patch 0013: a new start of the rate control at a due keyframe. A first version that lowered the
  average starved the first frames of the next scene and was dropped. Game run on 0.1.7887 good; AMF and Quick Sync not looked at.

### 2026-12-28 - Sensor library refused when marked as downloaded

- Tester (0.1.7169 portable, GTX 1050 Ti, Windows 10): no CPU temperature/power, GPU power/voltage. `sensors.log`: `Bridge reported
  LibraryLoadFailed`, exit code 2, 0.5 s after launch, elevated. The log had no error code, so the mark is the likely cause, not a
  proven one; a marked copy reproduces it (`0x80131515`).
- Fixed: `Assembly.UnsafeLoadFrom`, and the token carries the exception's HRESULT (`overlay-host-telemetry.md`).
- That card also refuses NVML's power query (`metrics=0xc2`). LibreHardwareMonitor asks the same call, so GPU power probably stays blank.
