# llm-wiki Log Archive: 2026-W51b

### 2026-12-15 - `vulkan_fg_switch_test` provider present crash contained; `-fms-extensions` for MS SEH in test apps

- Follow-up to the ReShade/DXGI entry below: the *second* crash (`0xC0000005` inside `amd_fidelityfx_vk`
  reached from `PresentSwapchainImage` -> `pOutQueuePresentKHR`) was pinned down and contained. It is a
  steady-state provider fault, not a transition one - one capture died 4 frames after `event=target-activated`,
  another at frame ~600 after 148 healthy interpolated frames, `rsi=0` on an `inc qword ptr [rsi+38h]` at
  `ffxQuery+0x26e99`.
- Evidence that it is not our Vulkan usage: 6 `--vk-debug` runs produced no VUID errors at all (only loader
  `severity=info` lines); `uf` of the installed PDB shows `PresentSwapchainImage+0x103` is the instruction after
  the indirect `queuePresent` call, so the fault is inside the provider and not in `pOutGetLastPresentCountFFXAPI`;
  the process had no CaptureEngine layer loaded (`VK_LAYER_CE*` absent from the app log) even though CE was running.
- Containment (`testapp/vulkan_fg_switch_wsi_present.cpp`, split out of `testapp/vulkan_fg_switch_wsi.cpp`): FidelityFX-owned present runs under `__try`/`__except` with a
  hardware-fault-only filter (`EXCEPTION_CONTINUE_SEARCH` for everything else so C++ exceptions still unwind).
  On a fault: `ERROR FidelityFX replacement Present faulted code=... at=... address=...`, then a second line with
  frame/image/handle/route, `VK_ERROR_UNKNOWN` returned, `RenderFrame failed without device loss; stopping`, and
  `AbandonFidelityFxAfterProviderFault()` in `Cleanup()` drops `functions`/`replacement` and the provider-owned
  handle first, so no provider teardown call (DestroyContext, replacement destroy, Dispatch, Configure) can reach
  the broken state. `[FG-SUMMARY]` gained `providerPresentFaults=`; the app exits 2 instead of dying with an AV.
- Verified twice: fault injection through the guarded call (`CE_TEST_PRESENT_FAULT`, temporary, removed again)
  gave `faulted code=0xc0000005 at=...fidffx...+0x...` + `providerPresentFaults=1` + exit 2 with no WER crash, and
  the normal path still runs `generated=139` frames with `providerPresentFaults=0`. Ten guarded
  borderless `--duration 10` runs afterwards were all clean (`providerPresentFaults=0`), so the guard has
  not yet been observed on a *natural* fault - the injection run is its evidence for now.
- Build: the guard needs `-fms-extensions` for the Vulkan FG app's units
  (`tools/build/build_testapps.py: vulkan_fg_cflags`). `__SEH__` is already the default unwind model for this
  target, so only syntax support is added; no ABI or exception-model change. `--gtest-filter=VulkanFg*` passed.
- New diagnostic switch (not a fix): `[Vulkan] ffx_async_workloads` / `--ffx-async-workloads` /
  `--no-ffx-async-workloads` toggles `FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT` and
  `configure.allowAsyncWorkloads`. A 10-run A/B was 0/10 in *both* arms, so the option stays a coverage switch and
  the fault must not be attributed to async workloads.
- Measurement caveat for future work: the bare crash rate is low and bursty (seen as 3 of 8 borderless runs earlier,
  then 0/10, then 1/6, then 1/8), so proving any rate change for this fault needs a long soak, not a short A/B.

### 2026-12-15 - `vulkan_fg_switch_test.exe` crash: app-directory ReShade `dxgi.dll` hijacked the DXGI probe; second FFX present crash found (contained in the entry above)

- User report: `installed/testapp/vulkan_fg_switch_test.exe` crashed with no capture engine injecting, while
  `vulkan_test.exe` and other Vulkan games were fine. Evidence used: `vulkan_fg_switch_test.log` (ended right after
  `Async FidelityFX Vulkan runtime preload finished`), WER event 1000 (`nvwgf2umx.dll` 32.0.16.2147 +0x8cf3e4,
  `0xC0000005`), and `ReShade.log`.
- Root cause: `installed/testapp/dxgi.dll` is crosire's ReShade 6.8.0.2158 (untracked; the build deploys no such
  file) for the Direct3D test apps, and `[ThirdParty] reshade_dll_path` is empty, so nothing injected it. `ReShade.log`
  and the app log share PID 5656, so the proxy was mapped into the *Vulkan* app: `slInit` -> NVAPI resolves
  `dxgi.dll` by bare name (cdb thread-0 stack: `nvapi64_impl` < `sl_interposer` <
  `vulkan_fg_switch_test!InitializeStreamlineBeforeVulkan`), the executable-directory copy won the race against the
  system copy, ReShade hooked D3D12, and the process died in the NVIDIA D3D UMD after `sl.common` created its D3D12
  display-probe device. Plain `vulkan_test.exe` links no Streamline/NVAPI, so it never loads DXGI and never sees the
  proxy.
- Fix: `PinSystemDxgi()` maps `%SystemRoot%\System32\dxgi.dll` by full path with `LOAD_LIBRARY_SEARCH_SYSTEM32` as the
  first statement of `InitializeStreamlineBeforeVulkan()`, so the later bare-name lookup reuses the system module.
  Logs `[FG-DIAG] DXGI pin before slInit pinned=1 appProxy=1 path='C:\WINDOWS\system32\dxgi.dll'` before
  `slInit(before Vulkan)`. Reuse semantics verified in a scratch-folder probe with a ReShade copy present: pinned and
  bare-name lookups return the same System32 module, proxy not reached. Do not replace it with
  `SetDefaultDllDirectories` (vendor runtimes load from the executable directory by name).
- Baseline before the fix: 7 runs (6 windowed, 1 borderless) all clean; after the fix, 3 of 8 borderless runs exposed
  a *second*, unrelated crash: `amd_fidelityfx_vk!ffxQuery+0x26e99` `inc qword ptr [rsi+38h]` with `rsi=0`, reached
  from `PresentSwapchainImage` -> `pOutQueuePresentKHR` 4-10 frames after `event=target-activated`
  (`callbackRoute=application`, `routeChanged=0`, all FFX callbacks before it `FFX_API_RETURN_OK`). Rate measured on
  the current binary: 1 of 6 borderless `--duration 8` runs. Left open in `vulkan-fg-switch-test.md` (Open
  Questions) - it may be the provider's swapchain pointer that `DestroyFidelityFxContexts` already documents as
  dereferenceable after presenter retirement. Contained by the SEH guard recorded in the entry above.
- Toolchain notes: the closing gate `python build.py --incremental --run-tests --skip-updates --concise` builds and
  runs the native tests but then fails three Python tool self-tests because `yaml` is not importable from
  `C:\Program Files\Python315`, and test apps are compiled in finalize, which is skipped; `--gtest-filter=...` skips
  the Python stage by design and reached finalize (`BUILD_RC=0`, test app relinked). `--lint` cannot install
  flake8/black/pyright (pip is denied `AppData\Roaming\Python`), and the local clang-format binary is newer than the
  one the tree was formatted with: `--format` rewrote 2,011 files and had to be reverted with `git checkout -- .`, so
  treat a single-file clang-format finding here as version drift, not a real style error.

### 2026-12-15 - Stable release v0.1.7167 (run 49473264995); preflight refused main three times first

- `python tools/stable_release.py dispatch` ran the job's preflight locally before anything dispatched and refused
  three times, each a failure the job would have hit minutes in: flake8 E501 on three lines in
  `tools/tests/webui_player_harness.py` (regressed in `37a4ca39`, fixed in `6c23a269`), then clang-tidy
  `bugprone-nondeterministic-pointer-iteration-order` as a *new* check with 3 findings in the FFX context scans
  (`37c5f696`, justified `NOLINTNEXTLINE` - the loops only raise existence flags) and
  `bugprone-suspicious-include` 4 > 3 for the `amdxcffx_backend.cpp` fake (`a6bb7501`, silenced at the include;
  the baseline only gained the new unit in its scope, 1820 -> 1821).
- The run then succeeded in 51 min 58 s from `a6bb7501`: preflight 15.8 s, FFmpeg closure, `--verify --verify-clean`
  with 1821-TU clang-tidy (155 findings, none above baseline), six assets attested. `gh attestation verify`
  passes on all six; regenerated 0.1.7167 notes matched the published body. Promotion landed as PR #21
  (`bf961cfd`).
- Operational note: the first manually started runner conflicted with the session of the listener that the
  previous, hard-killed run had left behind (`A session for this runner already exists`, broker 409) and only
  reconnected after ~2.5 min of 30 s retries; the API showed `online` while it was still retrying and `offline`
  once the stale session expired, so wait for `Runner reconnected` in `runner-console.log` before dispatching.

### 2026-12-15 - Overlay size slider (`Overlay.scale` 50–300%) with live atlas reload, and WebUI picker folder memory

- Three self-contained commits (`2361d0b8`, `cfd47cc7`, `01c786f9`; `webui.md`, `overlay-rendering.md`, `configuration.md`):
  1. **WebUI file/folder picker memory (`2361d0b8`):** moved `IFileDialog::SetClientGuid` immediately after `CoCreateInstance` (before `GetOptions`/`SetOptions`) in `agent_pick_dialog.cpp` and persisted server-owned `last_folder_dir`, `last_program_dir`, and `last_dll_dir` in `webui_prefs.json` (never exposed to or writable by `/api/v1/prefs`, synchronized via `PreferencesStore::Update`).
  2. **`[Overlay] scale` + live atlas reload (`cfd47cc7`, ABI 83):** replaced `Overlay.font_size` with `Overlay.scale` (50–300%, 1% steps, default 100%, multiplied on top of Windows display DPI; silent legacy `font_size` fallback in `config_load_overlay.cpp`), and added `Renderer::ReloadFont` + `RendererBackend::UpdateFontTexture` across DX8–DX12, `DX12DescFreeBackend`, D3D7 (with auxiliary generation tracking), OpenGL, Vulkan, and `CpuRasterBackend` so scale, font, font weight, and outline thickness apply live immediately after Apply.
  3. **WebUI `slider` widget (`01c786f9`):** added `LayoutWidget::kSlider` (`slider`) pairing an accessible `<input type="range">` (with a default-value `<datalist>` tick mark) with the synced dot-decimal numeric stepper, moved `buildPath` to `rows_collections.js`, and placed `Overlay.scale` ("Overlay size") in Basic Overlay settings.
