# Known and Accepted Debt

Last verified: 2026-08-09 (open heap corruption entry: 2026-12-15)

Primary sources:
- `AGENTS.md`
- `tools/clang_tidy_baseline.json`
- `tools/file_size_baseline.json`
- `build.py` (`run_lint`, `evaluate_clang_tidy_baseline`, `clang_tidy_scope_gap`)
- `tools/tests/test_clang_tidy_baseline.py`

## Purpose

Debt that has been deliberately accepted, with the reasoning, so later audits do not
re-derive it and later agents do not "fix" it without weighing the same trade-off.
Items here are *recorded*, not endorsed. Anything that becomes cheap or safe to fix
should be fixed and removed from this page.

## Open: one heap corruption at Talos startup, culprit unknown (2026-12-15)

Session `20261215_162654` (build 0.1.7734, Talos + Steam overlay + OptiScaler 10.0.0-dev as `winmm.dll`, NVAPI 621.47),
seen once; nine starts the same day on 0.1.7730/0.1.7733 exited normally, as did the next one on 0.1.7734
(`20261215_163530`). The user suspects OptiScaler; no evidence for or against it yet.

- `0xC0000374`, `HEAP_FAILURE_LFH_BITMAP_MISMATCH`, ~0.2 s after process start. The detecting thread is CE's hook thread
  in `LoadConfig` -> `ParseUtf8Ini` -> `malloc`. No Present had happened.
- The heap offered a 0x50-byte LFH block whose header still said busy. It held `CUDA_PATH=...`, a string of some C
  runtime's private environment copy, and was freed by its owner after the failure (both bitmap and header say free in
  the dump). Neighbouring headers decode correctly: no linear overrun.
- `RtlFreeHeap` marks the header free before it clears the bitmap bit, both under the subsegment lock, so one correct
  free cannot cause this. A double free or stale free elsewhere fits; the dump does not show by whom.
- Running in the same window: a short-lived thread that loads, unloads and reloads `nvapi64.dll`/`nvapi64_impl.dll`
  (also present in five checked good starts), and Steam's loader hook on the main thread.
- CE's part is unproven either way. CE has no direct heap calls in the hook; `_putenv` in `DllMain` makes `ucrtbase` clone
  the narrow environment, `SetEnvironmentVariable` publishes the NGX switch, `ThreadQuiescence` had resumed peers ~4 ms
  earlier (suspend/resume only, no context writes).
- Next evidence if it returns: full page heap for the game executable (the user's decision, it changes a system setting);
  it stops at the faulty free itself. The external dump helper also captured a moving process and lost the NVAPI
  thread's context (`Win32 error 31`).

## Oversized source files

The debt is resolved as of 2026-07-28. `tools/file_size_baseline.json` now has
`count: 0` and `total: 0`, and the live source-size scan reports no governed source
file above the 800-line ceiling. The 39 entries that remained after the earlier
wrapper, shared-capture, crash-handler, screenshot, and IPC work are now represented
by ordered bounded fragments, with a working target of roughly 650 lines per fragment.

The earlier `.inl` fragment convention is retired: no `.inl` files remain.
C++ units are now proper semantic `.cpp` files (class skeletons stay in headers,
bodies move out as out-of-line definitions; phase functions use per-call state
structs), with anonymous-namespace state, file-static ownership, ABI, compiler
flags, and include/preprocessor context preserved inside each unit. Conditional
groups must not cross unit boundaries; the WGC `HAS_WGC` / fallback branches
remain explicitly guarded by the wrapper unit. Python entry points are compatibility facades that
execute ordered semantic `.py` units in one module-global namespace, preserving
`python build.py`, `import build`, monkeypatching, constants, and CLI behavior.
`build.read_source_text()` and `tests/source_fragment_reader.h` expose the logical
source to source-policy tests rather than making tests depend on the small facade.

Future bounded-source work must: choose preprocessor- or top-level-AST-safe cuts; keep
performance-sensitive state in the same translation unit; update explicit source,
Vulkan-layer, and strict-FP lists; prove exact logical reassembly (or an explicit
conditional transformation); run focused tests and the appropriate `--verify` gate;
and leave the baseline at zero. Python facade-unit files are shared-namespace
implementation details and are excluded from standalone flake8/pyright discovery;
the facades, compileall, source-reassembly checks, runtime tests, and full gates remain
the validation boundary. This is a tooling constraint, not permission to suppress a
new file that exceeds 800 lines.

## clang-tidy baseline

`tools/clang_tidy_baseline.json` is now at **zero accepted warnings across 28 checks**,
measured over **552 translation units** (verified 2026-08-06). The remaining findings
were either fixed at the root or annotated with targeted `NOLINT` comments carrying a
concrete rationale; no check was disabled globally.

Cleanup dispositions by category:

- Real correctness/performance fixes: rate-limit counters moved out of conditions,
  assignment chains removed from `if` conditions, explicit `strtol` parsing for CLI
  and config inputs, `std::llround`/`std::lround` for rounding, explicit `void*` casts
  for Win32/VTable APIs, noexcept-safe destructor teardown, and `std::move`/const-ref
  parameter fixes.
- Targeted `NOLINT` with rationale: intentional narrowing in graphics/timing math,
  zero-initialized Windows/Vulkan structs whose enum fields are assigned before use,
  non-throwing `std::mutex`-family statics, bitwise identity comparisons for sampler
  caches, order-independent pointer-map iteration, and moved-from contract checks in
  tests.
- `bugprone-throwing-static-initialization` is at zero because the remaining global
  objects are either non-allocating/trivial or were made `noexcept`; the annotations
  document each case.
- `bugprone-exception-escape` is at zero: teardown destructors now catch and log
  suppressed exceptions instead of letting them escape, and standalone test-app `main`
  functions carry an annotated exception boundary.

The baseline scope semantics are unchanged: counts are per translation unit, a warning
inside a header is counted once per TU that includes it, partial databases never fold
counts down, and increases remain fatal.

### Concurrent test-suite hygiene

The isolated sanitizer suite runs concurrently with the clean product unit suite during
`--verify`. Two shared-state defects made that combination fail under full CPU load and
were fixed:

- Config tests used `test_config.ini` / `test_whitelist_entry.ini` in the current
  working directory; both suites clobbered each other's files. Paths now include the
  process id.
- FPS-limiter timing tests asserted on wall-clock and failed under load (widened
  margins and medians only made them slower to fail). Since 2026-10-01 every
  `Apply()`-level test runs on a virtual clock (`FpsLimiter::SetClockSourceForTesting`,
  `ReflexLimiter::SetTickSourceForTesting`, fixture `VirtualLimiterClock`) and asserts
  the exact deadline. Only the real `SmartWait` tests read the real clock, and they assert
  only load-proof claims (never early; sub-tick never arms the timer); the path choice is
  the pure `SmartWaitArmsKernelTimer`. 40/40 suite repeats passed at 2x CPU oversubscription.

## Duplicated overlay telemetry conversion

The identical four-line FPS / 1% low / 0.1% low / frame-time-std-dev conversion block
appears in four backends:

- `hook/d3d11/dx11_hook.cpp:2383`
- `hook/d3d12/dx12_hook_main*.cpp` (line anchors predate the semantic-unit split; see repo-map.md)
- `hook/vulkan_layer/vulkan_layer.cpp:1281`
- `hook/wrappers/dxgi_swapchain_wrap.cpp:1088`

Low risk (the values are non-negative telemetry, so the `(double + 0.5)` cast is
correct), but it is a genuine four-way duplication and a reasonable extraction
candidate if that area is touched for another reason.

## Module/test mapping

Several mid-size production modules have no dedicated test file:
`captureengine/media/wgc_capture.cpp` (5,281), `mediaengine/audio/app_audio_capture.cpp` (1,749),
`captureengine/media/dxgi_dup_capture.cpp` (625), `mediaengine/audio/process_loopback_capture.cpp`
(597).

This is **partly by design**: the project extracts decision logic into testable policy
headers and tests those instead — `common/capture/capture_pipeline_policy.h` (3,476 lines) is
covered by `tests/test_capture_pipeline_policy.cpp` (3,178 lines). Close the gap only
where behaviour is not already reachable through a policy header; do not add
file-per-file tests for their own sake.

## Falsified findings — do not re-raise

## Decisions recorded by the 2026-08-06 audit-fix pass

### SPSC ring buffers: `DropOld`/`Overwrite` fail closed

`common/platform/ring_buffer.h` (`LockFreeRingBuffer` and `DynamicRingBuffer`) documents
and enforces a `DropNew`-only concurrency contract. Replacing the oldest
element would require advancing the read index before writing the reclaimed
slot, which lets a concurrent consumer read a torn element (data race), so the
full-buffer branch drops the new element instead for `DropOld`/`Overwrite`/
`Block`. Production uses `DropNew` only (the fixed-layout ABI frame ring has
its own machinery); tests assert the fail-closed contract plus a concurrent
torn-read stress test. Do not re-introduce overwrite semantics without a
generation-tagged slot scheme.

### CET enforcement bit is deferred to lld support

Windows reads CET compatibility from the `IMAGE_DEBUG_TYPE_EX_DLLCHARACTERISTICS`
(type 0x14) debug entry carrying `IMAGE_DLL_CHARACTERISTICS_EX_CET_COMPAT`,
not from `DllCharacteristics` (16-bit field; the old 0x20000 spelling cannot
fit). The clang64 -> lld GNU-mode linker cannot emit that entry (no
`/cetcompat`), so first-party x64 binaries keep `-fcf-protection=full` codegen
without the enforcement bit. Verified against `kernel32.dll` (type-0x14 entry
with `EX_CET_COMPAT (0x1)`). Re-enable when lld gains `/cetcompat` or the link
driver switches to lld-link, then require the entry in
`tools/verify_pe_hardening.py` and add a patcher test with a synthetic PE
(MZ + PE signature + COFF + optional header; DllCharacteristics at optional
offset 0x46).

### Config reload watches (mtime, size) identity

The controller reloads `config.ini` on any (mtime, size) identity change with
first-check baseline semantics, so an older-mtime replacement (editor restore,
sync) is not missed. Keep the 1 s poll and the baseline-on-first-check rule.

Checked during the 2026-07-24 audit and confirmed **not** defects:

- **IPC deserialization over-read.** `common/ipc/process_ipc.cpp:302-310` cross-checks
  `bytesRead` against `totalSize` and `headerSize + payloadSize`, bounds `payloadSize`
  by `PROCESS_MAX_PAYLOAD`, and enforces NUL-termination. `ProcessMessage` is a fixed
  308-byte struct with an inline payload array. Now pinned by
  `tests/test_ipc_message_validation.cpp`.
- **The 19 `bugprone-incorrect-roundings` "timing bugs".** Every `(double + 0.5)` cast
  sits on a guaranteed-non-negative value: the four backend telemetry blocks above, and
  `mediaengine/video/video_encoder.cpp:145`, which is guarded by an explicit negative-input
  early return.
- **`mediaengine/video/video_encoder.cpp:6801-6802` integer division.** `outputDesc.Width / 2`
  computes a chroma-plane viewport for P010, whose dimensions are even by construction.
