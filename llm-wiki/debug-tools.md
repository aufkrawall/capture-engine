<!--
SPDX-License-Identifier: MIT
Copyright (c) 2026 aufkrawall
-->

# Debug and Binary Analysis Tools

This file is a project-local tool inventory and diagnostic guide. Treat documented paths as hints until verified on the current machine.

## Session log digest (`tools/log_digest.py`)

First step for any session-log question: `python tools/log_digest.py installed/captureengine/logs/<stamp>`
prints files (vendor logs `sl.log`/`nvngx_*.log` marked), processes (pid -> exe from each process's first
line), problems grouped by message template with counts and first/last time, a state-transition timeline
with repeats collapsed, per-file lost lines and the longest silences, and the templates that dominate each
log. Typical size: 20-35 KB for a 2-16 MB session. Narrow with `--pid`, `--since HH:MM:SS`, `--until`.
It reads both the current hook prefix and the pre-0.1.6946 one. Self-test: `--self-test` (runs in the
Python tool self-tests).

## Crash dump triage (`tools/dump_triage.py`)

`python tools/dump_triage.py <dump.dmp>` answers the three questions a minidump must answer after a
foreign crash: where the target faulted (module + RVA, instruction bytes at the address, trap kind),
what code led there (module code pointers on the faulting thread's stack, fault marker on the
matching one), and what that code referenced - relative CALL targets and rip-relative LEA/MOV data
targets (message strings and error records) - with `MISSING from dump` for references the dump did
not capture. The reference scan is heuristic on purpose (no disassembler); a wrong operand only
looks up a wrong address. x64 dumps only. Self-test: `--self-test` (runs in the Python tool
self-tests).

The missing-reference case is why pre-termination dumps now carry the fault neighborhood
(faulting thread stack, code windows around its code pointers, register windows, referenced data -
`captureengine/diagnostics/dump_helper_fault_neighborhood`, ranges added through the same dbghelp
memory callback as the WoW64 stacks). Session 20261010_160937 is the reference case: The Witcher 3
died of its own compiled-in int3 trap and the 182 MB rich dump contained none of the game's error
payload - the report thunk's LEA targets sat in .rdata windows no stack pointed at.

A `crash_external_fatal_exit_NtTerminateProcess_<code>` dump whose context is CE's own termination hook (stack
`HookedNtTerminateProcess` <- `ntdll!RtlUserThreadStart+0x55`) means the thread-start `__except` had already
unwound the fault. From 2026-10-26, `ShouldDumpWithRecordedFault` attaches the recorded fault in that case. In an
older dump, read the first-chance recorder directly: `x capture_hook_x64!*crash_first_chance*g_Slots`, then
`dq <g_Slots> L40`. Each slot is the thread id, a sequence, an EXCEPTION_RECORD at +0x10 and a CONTEXT at +0xB0 (x64).
`.exr <slot+0x10>` and `.cxr <slot+0xB0>` give the faulting instruction and registers (GTA sessions
20261026_165613/_175321, see `third-party-dll-loading.md`). The frames above the fault are usually not in such a
dump, so `k` stops at the fault: CE's exit path has run over them (zeros at the faulting RSP in `dargo5`).

Since 2026-12-16 the log has them. `FatalExitDump: Fault as raised:` (hook log) and the trace section `Unresolved Fault On
The Terminating Thread` print `code addr tid t ageMs stack(ce=N complete=0|1): a <- b <- c`. The recorder copies 8 KiB of
stack when the fault is raised (x64; no unwinding in the exception path), and the exit path unwinds that copy.
- `t` is GetTickCount64, the clock of the trace's timeline. `ageMs` is the fault's age at termination: a crash reporter can hold
  the process for seconds, during which every thread is silent, so log silence before a termination is not a hang.
- `ce=N` counts CE's frames among the printed ones; `complete=0` means the chain left the saved bytes or hit 24 frames.
- `Most Recent Streamline Tag Calls` in the same trace lists the last 64 `slSetTag`/`slSetTagForFrame` calls: buffer types with a
  native resource (`supplied`) and without one (`empty`). Streamline 1.x tag calls are not covered.
- `First-Chance Fault Candidates` says `Not collected` unless the crash diagnostic arm is set; older traces print "No
  first-chance fault candidates recorded" in that case, which says nothing about faults.
- Pre-termination dump names end in `_pid<N>_<hash>.dmp`. Without the id the injector logged `CE session dump present=0` beside
  CE's own dump.

The pre-termination dump owner and the `NtTerminateProcess` forwarder share
a single interlocked state (`common/crash/pre_termination_dump_attempt.h`).
Competing native self-terminations wait for the owner's dump and trace to finish,
with a bounded timeout if the owner is stuck. The minidump is attempted before
the supplementary FG trace. An Avatar save-load crash reached the dump decision
on one thread while another thread entered the termination path, then exited
with a zero-byte FG trace and no helper launch log. The concurrent child probe
in `tests/test_fatal_exit_dump.cpp` checks that the second thread can terminate
only after a readable minidump has been published.

Stack overflows (`0xC00000FD`) get a verdict in `crash.log` before any dump: `StackOverflow attribution:` -
frames unwound with the images' own unwind data, the repeating cycle at the fault, `CE frames=N` over the whole
walk, and the outermost frames, each as `<export name>+offset` (the name the image was linked as, so a renamed
proxy shows what it is). Source: `common/crash/crash_stack_overflow_walk.cpp`, run by the dump worker; it reads
only inside the faulting stack and takes no loader lock. Reference case 20261024_131043: OptiScaler (`WINMM.dll`)
detoured a function in ReShade's `dxgi.dll` twice; its trampoline began with its own first relay, 75k frames of
`WINMM+0x86C67`, no CE frame, thread started by OptiScaler. The user had seen the same startup crash without CE.
## Recording-log chronology and ingress counters

Targeted verification: 2026-10-10. `analyze_capture_av_log_parsers.py` keeps dated log events in
integer microseconds since a fixed calendar epoch, without timezone conversion. Live/stop attribution
and selected-recording windows share that domain. Resetting the epoch to each line's midnight treated
the previous evening as later than the next day's stop: an overnight session mislabeled 1,102 live
app-audio warnings as stop drain and lost its automatic recording window. Month/year rollover,
microsecond precision and midnight-spanning window regressions are in
`analyze_capture_av_selftest_log_chronology.py`.

`[WGC Perf] DropIngress` and `Ingress: ... decimated` print the same `ingressDecimatedDelta`
(`captureengine/media/media_main_threads_wgc.cpp`). The parser normalizes a single counter, preferring
the detailed field and falling back to the older `DropIngress` field; aggregation sums it once.
Two session totals were inflated from 49 to 98 and from 9 to 18. Tests cover both aliases together,
either alone, zero and absent counters. Admission reasons and actual pool/selection faults remain
separate evidence; a decimation count alone does not prove an avoidable repeat.

## FG flow runtime-output attribution

`tests/flow/flow_hook_entry.cpp` checks a constant game-to-CE frame offset for each fake presenter
lifetime. `tests/flow/fakes/fidelityfx/ffx_framegeneration.cpp` assigns a monotonic lifetime ID;
`tests/flow/runtime_output_frame_tracker.h` checks it together with the presenter address.
An allocator may reuse an FFX proxy address after a DLSS interval: in the 0.1.6991 GTA-style run,
the second FFX proxy reused the first address with a valid offset of 900 instead of 0, causing
1200 false mismatches. Pointer-only tracking confused two lifetimes. The deterministic address-reuse
regression fails with the old comparison; offset changes within one lifetime still fail after the fix.
`CEFlow: runtime presenter lifetime=` logs the initial offset once per lifetime; mismatch logs use
`ChangeGate` with lifetime/observed/expected offsets, while total mismatch counts remain exact.
These checks validate the WARP harness's attribution, not real-game pixels or hardware behavior.

## Tool/path resolution precedence

On Windows, `tools/discover-debug-tools.ps1` is the shared non-mutating discovery helper. It writes
three machine-local files into `%LOCALAPPDATA%\LLMDebugTools` (`-OutputRoot` moves the directory,
`-NoWrite` discovers without writing):

- `debug-tool-manifest.json` - per tool `name`/`category`/`status`/`path`/`source`, plus the
  `windows_sdk_debugger_architectures` matrix (one row per tool and architecture)
- `debug-tool-availability.md` - the same inventory as a Markdown table, cheaper to read by hand
- `debug-tool-warnings.txt` - overrides that did not resolve; the helper only writes this file when at
  least one did, and prints its path either way

**No machine tool path belongs in this repository's pages.** Query the manifest instead of pasting a
path into a page or a commit message: every SDK, Visual Studio, Sysinternals and LLVM install puts the
same tool elsewhere, and each update moves it again.

Use the first reliable source available:

1. generated `%LOCALAPPDATA%\LLMDebugTools\debug-tool-manifest.json`
2. local, uncommitted `tool-paths.env` (see `tool-paths.example.env`; `-ToolPathsEnv` names the file)
3. repository-local or pinned tool locations (`build/msys64/clang64/bin`, `external/`)
4. shell discovery such as `Get-Command`, `where.exe`, or `command -v`
5. documented project-specific known-good paths below (repository-relative only)
6. safe system defaults/fallbacks

These are candidate path sources, not permission to replace the repository's declared toolchain,
versions or target architecture. Verify a candidate exists and is the required tool before using it;
if a required tool is missing or declarations conflict, report it instead of silently choosing an
unrelated system/global substitute. Keep SDK/MSVC path generation in the discovery helper.

```powershell
# Re-run after an SDK/Visual Studio/LLVM/Sysinternals update; a missing tool-paths.env is allowed.
pwsh -NoProfile -File .\tools\discover-debug-tools.ps1 -ToolPathsEnv .\tool-paths.env

# Resolve one tool. Check the provenance fields first - they name the checkout and override file the
# manifest was generated for, so a manifest built elsewhere is visible.
$m = Get-Content "$env:LOCALAPPDATA\LLMDebugTools\debug-tool-manifest.json" -Raw | ConvertFrom-Json
$m | Select-Object generated_at, project_root, tool_paths_env
$m.results | Where-Object name -eq 'cdb.exe' | Select-Object name, category, status, path
$m.windows_sdk_debugger_architectures | Where-Object tool -eq 'cdb.exe' | Select-Object architecture, status, path
```

A manifest older than the last toolchain update, or one whose `project_root`/`tool_paths_env` names
another directory, is not evidence: regenerate it. The rule is not theoretical - the AppData file
carried the `llm-prompt-templates` checkout until it was regenerated for this repository on 2026-12-02,
and two older copies under `build/debug-tools/` and `build/verification/audio-audit-tools/` named MSVC
`14.51.36231`, which this Visual Studio install no longer has (`14.44.35207` and `14.52.37025` remain);
both copies were deleted on 2026-12-02 rather than refreshed. Keep generated manifests in
`%LOCALAPPDATA%\LLMDebugTools`, not in the build tree - a second copy only drifts. Regenerated for this
checkout, the manifest resolves everything it models - SDK debuggers for x64/x86/arm64, MSVC
`14.52.37025`, Sysinternals plus `ffmpeg`/`ffprobe` from `%LOCALAPPDATA%\SecurityAuditTools\bin` - with
no warnings. This page meanwhile used to name the debuggers under `Program Files` while the SDK resolves
them under `Program Files (x86)`: that is the failure mode the manifest lookup removes.

`Get-Command <tool>` stays the fallback for tools the helper does not model (the secret scanners
`gitleaks`/`trufflehog` are on `PATH`, see `secret-leak-prevention.md`). Under a write-sandboxed agent
the helper can fail while probing an App Execution Alias (`WinDbgX.exe` under
`%LOCALAPPDATA%\Microsoft\WindowsApps` is access-denied to a sandboxed process, while
`tools/tests/test_debug_tool_discovery.ps1` still passes): read the manifest fields directly then, and
report the reduced coverage.

The discovery helper must not install packages, download tools, edit PATH, or mutate debugger/system state.

## Windows SDK debugger architecture matrix

Windows SDK Debugging Tools commonly live in architecture-specific subdirectories under `Windows Kits\10\Debuggers`, including `x64`, `x86`, `arm`, and `arm64`. The shared discovery helper generates candidates from `ProgramFiles(x86)` and `ProgramFiles`, preferring any matching `WINDOWS_SDK_DEBUGGERS_*` override first and falling back to PATH. Discover the variants relevant to the host and target instead of assuming x64, and record the resolved debugger architecture when it can affect live or dump debugging behavior (particularly 32-bit WoW64 vs native x64).

## Windows debugging and binary analysis tools

- When analyzing crash dumps, use the correct symbol path that includes both the Microsoft symbol server AND the local PDB directory (run from the repository root; the resolved `cdb.exe` path comes from the manifest):
```
cdb -z crash.dmp -y "srv*;installed\captureengine" -c ".ecxr; k; q"
```
The `srv*`-only path misses CE's local PDBs and produces incomplete stack traces.

- When analyzing an OLD session dump after a newer build was installed, add the
  crash handler's per-session symbol archive to the path (it snapshots the PDBs
  of the crashed build at crash time):
```
cdb -z logs\<session>\crash_*.dmp -y "srv*;...\installed\captureengine;...\logs\<session>\symbols" -c ".ecxr; k; q"
```
  Verify the PDB really matches the dump with `!lmi captureengine` (GUID/age)
  before suspecting the symbol store; a mismatch is rare and prints explicit
  warnings.

- Source lines in dump sessions: `l+` alone often reports "Line information
  loading disabled". Use `l+` then `.lines` (that command actually enables it),
  then `ln <addr>` / `u <addr>`.

- ASan/UBSan reports from `build/stages/sanitize/tests/unit_tests.exe` name bogus nearest-export symbols
  (e.g. `ce::dx12_dred::ArmDebugLayerBeforeDeviceCreation` for overlay code): neither ASan nor `llvm-symbolizer`
  reads the matching `unit_tests.pdb`, although it has full debug info. Resolve the `exe+0x14...` frames with cdb
  on the image (RVA = offset minus `0x140000000`); verified 2026-10-20:
```
cdb -z build\stages\sanitize\tests\unit_tests.exe -y build\stages\sanitize\tests -lines -c "ln unit_tests+0x322a1f4; q"
```

- Address math: convert runtime addresses to module offsets (RVA) with a script
  (PE base + section mapping) instead of by hand; manual subtraction slipped
  twice by 0x20000 during one analysis and mis-targeted breakpoints. Prefer
  `module!symbol` / `module!symbol+offset` for breakpoints over `module+offset`
  so the debugger resolves the symbol instead of relying on your arithmetic.

- Heavy inlining (WinMain inlines whole subsystems): `k`/`ln` can attribute a
  crash block to the WRONG inlined function (shared/outlined epilogues make the
  PDB pick one owner). When the attribution contradicts the flow, verify with
  execution: breakpoint a known earlier point and step over calls (`p N`) to
  capture the real path into the crash site.

- `!peb` (live session only) shows the process command line; minimal dumps do
  not include it.

- **A 32-bit game's crash dump is written by CE's x64 helper, and the helper has
  to be told about the 32-bit stacks.** `MiniDumpWriteDump` records a thread's
  stack from the CONTEXT it can see, which for a WoW64 thread written by a
  64-bit dumper is the x64 side - nothing but the syscall thunk. Such a dump
  loads, resolves symbols, and reports registers, and then cannot produce one
  caller: every session before 2026-09-16 (both crashes in commit 339eccf0 and
  Gothic II `20260916_000027`) had to be attributed from opcodes and register
  values alone. `captureengine/diagnostics/dump_helper_wow64_stacks.{h,cpp}` now supplies
  each thread's committed 32-bit stack through dbghelp's `MemoryCallback`, with
  the pointers read inside the thread callback where the target is already
  frozen for the dump. `crash.log` records `DumpHelper: WoW64 target - added N
  32-bit thread stack range(s)`; a run reporting zero means the stacks are
  absent again and the dump is only good for the faulting instruction.
  Range arithmetic and its caps: `common/crash/wow64_stack_range_policy.h`,
  `tests/test_wow64_stack_range_policy.cpp`.

- **A hung WoW64 process can be dumped with CE's own helper, without a debugger attach:**
  `captureengine.exe --dump-helper --dump-helper-pid=<pid> --dump-helper-dir=<dir>
  --dump-helper-hint=<name>.dmp`. It writes through the same path the crash handler uses, so
  the 32-bit stacks are included, and it suspends the target only while writing. Gothic II
  `20260916_011148` was diagnosed this way after the in-process watchdog produced nothing;
  Task Manager's own dump of the same process had no 32-bit stacks. Started by the hook from inside
  a game, the helper inherits the game's `SetDllDirectory`; `captureengine.exe` therefore links with
  `--dependent-load-flag=0xA00` (HotS `20261028_092712`, see regression-testing-and-logging.md).

- Reading a WoW64 dump: open it with the x64 `cdb.exe`, then `.effmach x86`
  before `dds`/`u`/`dd`. `k` still walks the x64 side; walk the 32-bit frames
  from the saved EBP chain (`dds <ebp>`) instead. `!address <esp>` reports the
  stack's reservation even when the bytes are missing, which is how to tell a
  shallow frame from a deep one. Note that `-c` swallows the rest of the command
  string after `.effmach`, so put multi-command scripts in a file and use `-cf`.

- Unhandled C++ exceptions: MinGW/clang raises 0x20474343 (" GCC"), MSVC
  0xE06D7363. The minimal dump normally does NOT contain the thrown exception
  object, so the message is unreadable from the dump; the crash handler now logs
  the object bytes + decoded message to crash.log (see
  common/crash/cpp_exception_message.{h,cpp}).

- Installed Windows tools for `.dmp`, symbol, PE/COFF, Sysinternals, and media/capture analysis. This
  is the inventory of what to look for, not a path list: resolve the path of every entry from the
  discovery manifest (above) and pass it to the command you run.

| Tool | Purpose |
| --- | --- |
| `cdb.exe` | Command-line `.dmp` debugging and stack inspection. Take the architecture from the manifest's debugger matrix (x64 for native dumps, x86 for 32-bit debugging, or x64 plus `.effmach x86` as described above) instead of assuming x64 |
| `windbg.exe` | Interactive `.dmp` debugging (one install per architecture) |
| `WinDbgX.exe` | Interactive WinDbg Preview `.dmp` debugging; reached through an App Execution Alias under `%LOCALAPPDATA%\Microsoft\WindowsApps` |
| `dumpchk.exe` | Validate dump readability and basic dump metadata |
| `symchk.exe` | Verify/download symbols for binaries and dumps |
| `dbh.exe` | Inspect symbols and PDB contents |
| `pdbcopy.exe` | Copy/strip PDBs for symbol handling |
| `symstore.exe` | Add/query files in a symbol store |
| `gflags.exe` | Configure debug/runtime flags; use only with explicit intent |
| `umdh.exe` | Heap snapshot and leak investigation |
| `dumpbin.exe` | Inspect PE/COFF headers, imports, exports, sections, symbols, and disassembly |
| `undname.exe` | Undecorate MSVC C++ symbols |
| `link.exe /dump` | `dumpbin`-style fallback inspection |
| `lib.exe /list` | List static library contents |
| `editbin.exe` | PE/COFF mutation; do not use unless explicitly requested |
| `procdump.exe` | Capture process dumps |
| `procmon.exe` | Trace process, registry, file, and network activity |
| `procexp.exe` | Inspect processes, handles, DLLs, and threads |
| `vmmap.exe` | Inspect process virtual memory layout |
| `handle.exe` | Find open handles |
| `listdlls.exe` | List loaded DLLs for a process |
| `sigcheck.exe` | Inspect signatures, versions, hashes, and VirusTotal metadata |
| `strings.exe` | Extract printable strings from binaries or dumps |
| `ffmpeg.exe` | Media conversion/inspection helper for captures |
| `ffprobe.exe` | Media metadata/probing helper for captures |
| `llvm-strings.exe` | Extract printable strings from COFF objects / DLLs (reliable on `.o`/`.dll` where `grep -a` mis-parses) |
| `llvm-objdump.exe` | Disassemble / inspect sections of the hook DLL/objects |
| `gitleaks.exe` | Secret scanning of git history/ranges |
| `trufflehog.exe` | Secret scanning of git history/ranges |

`build/msys64/clang64/bin` carries the pinned MSYS2 clang/LLVM toolchain (`clang++.exe`,
`llvm-objdump.exe`, `llvm-strings.exe`, `llvm-readobj.exe`, ...) and is the right place for those, but
it no longer ships `ffmpeg.exe`/`ffprobe.exe` (verified 2026-12-02): media tools come from
`FFMPEG_ROOT`, from the security-audit install the manifest records, or from
`external/ffmpeg/bin` - and that last one does not start standalone (missing dependent DLLs), so use
the `ffmpeg`/`ffprobe` the manifest resolves for recordings.

## Commit secret-leak checks

The mandatory pre-commit, post-commit, and outgoing-range procedure is maintained in
`llm-wiki/secret-leak-prevention.md`. It includes staged content, planned messages, exact committed
patches and metadata, scanner commands, manual fallback, artifact review, and remediation.
Resolve scanner availability for the current task rather than relying on historical installation
claims. Gitleaks 8.30.1 was found via `Get-Command` on 2026-10-05; TruffleHog is an optional secondary
scanner. See that procedure for its Windows URI/base-SHA pitfalls.

## DX12 DRED GPU-fault diagnostics (device-hung / `0x887A0006`)

- For the DX12 FG switch test, `--dred` or `[Diagnostics] dred=1` in its local `testappconfig.ini` arms full DRED before the first device. Use the INI for launchers that supply no arguments. The switch app's `0xE000EACC` exit dump can follow a device loss earlier in Present, so correlate the first removed-device log with the DRED report.

- The hook arms **DRED** (Device Removed Extended Data) auto-breadcrumbs + page-fault in `Wrapped_D3D12CreateDevice` before the game's device is created (`hook/d3d12/dx12_dred.cpp`). It is the primary tool for any `DXGI_ERROR_DEVICE_HUNG/REMOVED` (e.g. the x86 DX12 focus/mode-switch freeze): a bare HRESULT is not actionable, DRED names the hung command list and the faulting GPU VA.
- **Default OFF (opt-in)**; enable page-fault-only mode with an empty `ce_dx12_dred` file or env `CE_DX12_DRED=pf`, and full breadcrumbs with `CE_DX12_DRED=1` / `full` only while actively diagnosing a real device-removal. Auto-breadcrumbs (`SetAutoBreadcrumbsEnablement(FORCED_ON)`) make the APPLICATION's every `ID3D12GraphicsCommandList::Reset()` allocate a breadcrumb buffer via a KERNEL GPU allocation (`NtGdiDdDDICreateAllocation/DestroyAllocation`); during the Alt+Tab iflip<->composited mode switch that stalls the present thread for seconds and itself trips the 2 s TDR — i.e. leaving full DRED on caused the very freeze it was meant to capture (`logs/20260606_145929`: `CGraphicsCommandList::Reset -> Dred::AllocateBreadcrumbBuffer -> NtGdiDdDDIDestroyAllocation2`, gap=2646ms). Decision via `ce::dx12_overlay_policy::DecideDredArmMode`. Freeze dumps still capture the CPU-side present-thread stack without DRED.
- On device removal (the two `ProcessFrame` checks, the PostSL render gate, and the freeze watchdog dump) the hook log (`installed/captureengine/logs/<ts>/hook_debug.log`) gets a one-shot block from the affected device:
  - `DX12 DRED: ===== device-removed extended data (<reason>) =====`
  - `DX12 DRED:  node#N queue='...' list='...' completedOps=X/Y  <-- INCOMPLETE (GPU hung in this list)` plus the breadcrumb op window and `ctx@opN=` context strings.
  - `DX12 DRED:  pageFaultVA=0x...` then `[existing]` and `[recently-freed]` allocation names. A faulting VA that matches a **recently-freed** allocation is the smoking gun for stale-resource access (e.g. a backbuffer reallocated during the iflip<->composited mode switch). CE overlay objects are named `CE_OverlayFence` / `CE_OverlayCmdList` / `CE_OverlayAlloc[i]` / `CE_OverlayQueue` / `CE_OverlayOffscreenRT`.
- Confirm DRED is actually armed in a build with: `llvm-strings installed/captureengine/capture_hook_x64.dll | grep "DX12 DRED: armed"`. If absent, the arming was dead-stripped (ThinLTO + `--gc-sections`) — the DRED entry points must stay `__declspec(dllexport)` (`CE_DRED_API`; plain `used` was honored on x64 but stripped on x86).
- DRED auto-breadcrumbs require arming BEFORE device creation. CE arms in `DX12Hook::Init()` (early, on a worker thread); the `Wrapped_D3D12CreateDevice` site is dead in normal builds (`#ifdef ENABLE_D3D12_WRAPPER`, no `d3d12_wrappers.dll`). If injection happens after the game's device is already created, DRED can't arm and `GetAutoBreadcrumbsOutput1` returns failure.
- **Historical v12 upload-ring investigation**: an INCOMPLETE CE overlay command list (`DRAWINDEXEDINSTANCED`) with `pageFaultVA=0` and a render thread parked in the NVIDIA allocation/map path originally motivated per-slot overlay fencing. The fence fixes a real upload-buffer reuse hazard and remains an invariant: never reuse a slot until the GPU completes its frame. That signature alone does **not** prove a ring stomp; the deterministic x86 hang later reproduced with correct fencing and was isolated to font-resource text draws.
- **Current x86 DX12 no-vsync fixed signature (v13)**: healthy 32-bit `dx12_test.exe` logs show `DX12 focus-loss sync policy=v13 draw-every-frame + x86 solid-span text + upload-slot per-frame fence`, `DX12 Overlay: x86 solid-span text path enabled`, and `DX12 DIAG: Texture2D command ... textured=0`. A reappearance of `textured=1` in the x86 no-FG path is a regression.

## DX12 always-on present/ECL timing diagnostics (`DX12 DIAG:` in hook_debug.log)
Built-in, ALWAYS-ON (no env/flag/install), written via `HookLogImportant` to `hook_debug.log`. Added 2026-06-06 to localize x86 DX12 present/ECL stalls; see `dx12-overlay-third-party-coexistence.md` and `handoff-dx12-32bit-crash.md` for the current v13 fixed state. Source: `hook/d3d12/dx12_hook_main.cpp`, `hook/overlay/custom_overlay_dx12.cpp`, and `hook/present/dxgi_shared.cpp`.

- `DX12 DIAG: ExecuteCommandLists SLOW Xms (queue=.. overlayQueue=.. lists=.. devRemoved=0x..)` — a single ECL ≥2 ms (the call includes the real forward where the NV driver's `AllocateCB → NtGdiDdDDICreateAllocation` happens). `devRemoved` non-zero = post-removal spinning, ignore. One early run maxed at 9.5 ms, while a later mid-stall watchdog dump caught an app ECL blocked in the NVIDIA GPU-VA map path; treat the timing window as run-specific rather than using it alone to assign root cause.
- `DX12 DIAG: ECL timing/10s: count=.. maxMs=.. avgMs=..` — 10-second ECL stats for steady-state 32-bit vs 64-bit comparison (note: count/avg inflate AFTER a freeze because the app spins on the dead device).
- `DX12 DIAG: overlay footprint draws=.. vbBytes=.. ibBytes=..` — CE's per-frame overlay GPU work (was identical 32-bit vs 64-bit: draws=4 vb=13760 ib=2064 → not a code-path difference).
- `DX12 DIAG: DetourPresent TOTAL SLOW Xms` / `ProcessFrame (overlay) SLOW Xms` / `overlay-completion wait SLOW Xms` — present-phase split. **Interpretation**: slow TOTAL with no slow ProcessFrame/wait localizes that sample to the real `Present`; slow `wait` implicates outstanding CE overlay work. A slow `ProcessFrame` now includes an always-available breakdown: `external` is routing/policy/swapchain work outside the inner renderer and screenshots; `innerOther` is inner work not accounted to capture or the measured overlay block; `capture` is inject texture publication; overlay `acquire/record/submit/post` divides backbuffer acquisition, command recording, command submission/synchronization, and immediate post-submit work; `queueLockWait` is the external command-queue mutex wait and is already part of `external`; `wrapperInitOverlap=1` proves that wrapper initialization/retry activity started, ended, or remained active across the slow call. `valid=0` means the overlay draw exited before reaching the measured block, so use `innerOther`/`external` rather than treating zero overlay time as proof. These timings localize a stall but do not by themselves identify driver versus CE ownership inside a timed graphics API call.

## DX12 debug-layer diagnostic (env `CE_DX12_DEBUG_LAYER`)

- For cases DRED can only report as a "pure hang" (`pageFaultVA=0`, e.g. the x86 DX12 Alt+Tab overlay-draw hang), CE can enable the D3D12 debug layer to surface the exact resource-state/hazard at the API call. Requires the Graphics Tools optional feature (`C:\Windows\System32\d3d12SDKLayers.dll` — present on this machine). Armed in `DX12Hook::Init()` before device creation (`ce::dx12_dred::ArmDebugLayerBeforeDeviceCreation`).
- Levels: `CE_DX12_DEBUG_LAYER=1` enables the debug layer (lighter); `=2` also enables GPU-based validation (heavier, serializes — can mask timing hangs but catches GPU-side hazards). Unset/`0` = off (default; the debug layer changes timing so it is diagnosis-only).
- The device's `ID3D12InfoQueue` is drained to the hook log every `ProcessFrame` and on device-removal, tagged `DX12 DBGLAYER [<context>] sev=.. cat=.. id=..: <description>`. Run the repro with the env set, then read `hook_debug.log` for those lines around the freeze.

## NVIDIA Vulkan WSI present-path probe (`build/vk-wsi-probe`, untracked)

- Standalone ~15 s reproducer that answers "did NVIDIA's Windows WSI present this swapchain natively, or through a
  layered DXGI swapchain?" from inside the process. Single translation unit; build with the MSYS2 clang:
  `build/msys64/clang64/bin/clang++.exe -O1 -std=c++17 -static -static-libgcc -o vk_wsi_probe.exe vk_wsi_probe.cpp
  -luser32 -lgdi32 -lpsapi -ld3d12 -ldxgi -luuid -lole32`.
- It creates a window plus an ordinary Vulkan 1.1 FIFO swapchain, presents a few frames, and reports the modules
  that appeared at each stage. `--icd-bypass-gpa` additionally patches `nvoglv64.dll`'s `GetProcAddress` import to
  trace (and answer with the module's genuine export) every entry point the ICD resolves; `--trace-gdi` traces the
  GDI pixel-format and `D3DKMTEnumAdapters2` calls the native presenter makes.
- **Reading the answer**: native resolves `wgl*` on `opengl32.dll` and loads `nvppex.dll` + `dispbroker.dll` with
  no D3D at all; layered resolves `CreateDXGIFactory2`, `D3D12CreateDevice`, `DwmGetCompositionTimingInfo`,
  `DCompositionCreateDevice3` and maps `nvwgf2umx.dll`/`nvldumdx.dll`/`d3d12core.dll`/`dcomp.dll`. Do **not** read
  `dxgi.dll` presence as layered: OBS's `graphics-hook64.dll` and RTSS's `rtssvklayer64.dll` map it into every
  Vulkan process here.
- Flags reproduce CE behaviours one at a time without CE: `--preload-sl` / `--preload-sl-core` /
  `--preload-sl-interposer` / `--preload-ngx` (the runtime preload set), `--present-timing` / `--pt-noflag` /
  `--pt-idonly` (the forced-FIFO present-timing pieces), `--ce` (CE's added device/instance extensions plus the
  reserved queue), `--d3d12-first`, `--hook-wgl`, `--fse`, `--doom-usage`, `--delay-ms=N` (wait for CE to inject).
- Inside an injected process CE's own `hook_debug.log` answers the same question authoritatively: the line
  `Vulkan layer owns presentation - exact DXGI swapchain-create pass-through` appears exactly when NVIDIA's WSI
  creates its layered DXGI swapchain. Known limitation: the probe's ICD tracing is not compatible with RTSS's
  Vulkan layer plus CE's loader hooks in one process (RTSSVkLayer64 null-derefs at `vkCreateInstance`), so use CE's
  own log line for in-CE runs.
