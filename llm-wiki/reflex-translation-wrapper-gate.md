# Reflex under translation layers: the implementation gate

Split out of `frame-pacing-and-limiter.md` on 2026-12-04 (that page passed the 800-line ceiling); content unchanged
from the 2026-11-30 entries. Last verified 2026-11-30.

## Source anchors

- `hook/pacing/reflex_limiter.h`, `hook/pacing/reflex_limiter_detail/interception.h` (the QueryInterface
  interception and the NvAPI detours), `hook/pacing/reflex_limiter_detail/translation_wrapper.h`,
  `hook/pacing/reflex_limiter_detail/vulkan_layer_engine_name.h`
- `hook/present/dxgi_limiter_stage.cpp` (`DXGIShared::ApplyFpsLimiterStage`)
- `hook/vulkan_layer/` (`IsD3DToVulkanTranslationEngine`, `CEVulkanLayerApplicationEngineName`, `VulkanReflexLimiter`)

## Decisions and evidence

- **Native pacing is suppressed per implementation, never because a process maps a wrapper DLL.** NvAPI paces the
  device it is handed, so `ReflexLimiter::NoteDeviceImplementation` reads the module behind that device and gates when
  it is a `d3d11.dll` outside the system directory (DXVK, DXUP, any future D3D11 shim - the module's identity, not a
  version string). That module is resolved from the address of the device's own function table, never from an entry
  inside it: `InstallD3D11IdentityQueryHook` replaces slot 0 in place on every device and context the process hooks, so
  an entry read after that hook resolves Capture Engine's own DLL - a module whose file name is not `d3d11.dll`, which
  would answer "native" for whatever implementation is really behind the device. A table that is not image memory
  (another tool copied it into its own heap) has no image to name it; its first entry is the fallback, and an entry in
  Capture Engine's own module is a detour rather than an implementation, so it is no answer at all. The Vulkan layer
  gates on its own instance engine name (`IsD3DToVulkanTranslationEngine`: "dxvk" and
  "vkd3d", the sibling of the flip-metering bridge's predicate) to decide what a translated process may pace - see the
  two gate bullets below, because a translated application does own a Vulkan low-latency consumer. A native D3D11/D3D12
  title that also maps DXVK's `d3d11.dll` therefore keeps Reflex, DRS overrides and flip metering. The fact is
  tri-state (unknown / native / wrapper): `Init()` **defers** while
  it is unknown - resolving there would install the filtered `nvapi_QueryInterface` hook, and IAT patches cannot be
  taken back - and runs as soon as a device names a native implementation (the limiter stage supplies the presenting
  Direct3D 11 device on every present, the Vulkan layer reads the engine name at `vkCreateInstance`, and the hook DLL
  pulls that name across the module boundary). A conclusive answer is kept for the process,
  a probe that could not answer is retried; once a replacement device has been seen the latch is sticky
  (`hook/pacing/reflex_limiter_detail/translation_wrapper.h`; session 20261026, Heroes of the Storm on DXVK, where
  `nvapi64.dll` resolved late).
- **The device the limiter may pace is the presenting one, handed over on every present.** Every Direct3D 11 creation
  reports its device only so the implementation question can be answered (`ProbeDeviceImplementation`); taking it over
  there made the last created device the paced one, and the limiter holds no reference to what it is given, so a
  feature probe, a decoder or an already-released device could reach `NvAPI_D3D_SetSleepMode`.
  `DXGIShared::ApplyFpsLimiterStage` (`hook/present/dxgi_limiter_stage.cpp`) resolves the swapchain's own
  `ID3D11Device` immediately before `Apply()` and supplies that - the only place that both knows and holds the device
  being paced, and reachable on a present where the overlay is hidden. The `ID3D11Device` query is also the exclusion:
  a Direct3D 12 swapchain's device is a command queue and keeps its creation-time publication, and a Direct3D 10
  device is never handed over (`NvAPI_D3D_SetSleepMode` on one is invalid). On the detach path
  `FpsLimiter::Shutdown()` drops the device before it clears the interval, so a teardown cannot issue a driver call on
  a pointer nothing owns.
- **A process that presents on Vulkan answers the fact without a Direct3D device.** `inline ReflexLimiter
  g_ReflexLimiter` is one object per module, and the filtered `nvapi_QueryInterface` interception the DLSS
  driver-settings, render-preset and flip-metering consumers need is installed by the hook DLL, which never sees a
  device in such a process. The layer publishes the application's `VkApplicationInfo` engine name (export
  `CEVulkanLayerApplicationEngineName`, pushed at `vkCreateInstance` into the hook's
  `CEHookNoteVulkanApplicationEngineName`) and `ReflexLimiter::Init()` pulls it before it defers
  (`hook/pacing/reflex_limiter_detail/vulkan_layer_engine_name.h`; both names are in
  `tools/verify_vulkan_layer_exports.py`'s required list). An absent or empty name answers nothing, and a stored
  translation name is kept once it is known: it is the direction that forbids work, and a native answer there would
  install an IAT patch that no later "DXVK" can take back.
- **The translation fact gates the state CE would create, not the state the application already drives.** A title that
  asks for Reflex under DXVK or vkd3d-proton reaches the driver through `dxvk-nvapi`, which turns its own
  `NvAPI_D3D_SetSleepMode`/`NvAPI_D3D_Sleep` into `vkSetLatencySleepModeNV`/`vkLatencySleepNV` on its own `VkDevice`,
  and CE's layer sees those calls. `VulkanReflexLimiter` therefore keeps pacing the game-owned
  `VK_NV_low_latency2` path under a translation name and shuts only its own NvAPI Vulkan state (`PrepareLocked`,
  `setSleepMode_`, `getSleepStatus_`, the legacy-context detection). Its recorded swapchain is retired with the
  swapchain in `Capture_vkDestroySwapchainKHR` and again before the device teardown in `ShutdownDevice`, because the
  restore in `Clear`/`ClearLocked` must never address a `VkSwapchainKHR` the application already destroyed - a title
  destroys its swapchain before its device, which is exactly the order that used to reach the driver with a dead
  handle.
- **The ReShade-proxy discriminator has no code-only answer left, and the safe error stays.** A non-system `d3d11.dll`
  plus a mapped `vulkan-1.dll` decides `kReplacementD3D11`, so a proxy that keeps Direct3D real (ReShade's `d3d11.dll`
  proxy mode) costs that game its native low-latency path for the session and leaves it on the timer. That error is the
  safe direction - more latency, no crash, and never a driver call on a device that has no NVIDIA D3D implementation
  behind it. Three candidates were tried and rejected on evidence, not taste: **(a) the adapter's vendor id**
  (`IDXGIAdapter::GetDesc`) fails because DXVK with dxvk-nvapi reports the real NVIDIA vendor
  (`hideNvidiaGpu=False` / `DXVK_ENABLE_NVAPI=1`, the configuration DLSS under DXVK is validated in), so the test would
  call a DXVK device a real one and re-allow NvAPI D3D calls on it - the HotS crash class; **(b) "System32's
  `d3d11.dll` is not mapped"** fails because Capture Engine maps it by full path itself
  (`hook/d3d11/dx11_hook_capture_init.cpp`, `hook/vulkan_layer/layer_capture_d3d11_interop.cpp`), inside exactly the
  processes being classified; **(c) which module implements the device's adapter** - query the device for
  `IDXGIDevice`, resolve the adapter object's vtable to a module, classify that module against the system directory -
  fails because DXVK's `D3D11InternalCreateDevice` does not reject an adapter that is not its own: it logs a warning and
  falls back to a matching one, so a DXVK setup that ships only its own `d3d11.dll` and keeps the system `dxgi.dll` can
  resolve a System32 adapter and read as native, which is the crash class of (a) again. (The adapter a DXVK device hands
  back is reported to be the one it was constructed with; that reading came from a summary of a truncated source file,
  not from a verbatim check, which is a second reason not to hang a shipping decision on it.) Nothing readable from code
  separates a proxy from a translation layer, so the cautious classification stays and the cost is documented here
  rather than paid in the driver.
- **A failed restart-deletion of a moved-aside layer directory is not a defect worth code.** The uninstaller renames a
  staged directory that another process holds to `<dir>.deleted` (`installer/engine_uninstall.cpp`) and calls
  `ScheduleTreeForDeletionAtReboot`, raising `rebootRecommended`; the operating system deletes it at restart. Only a
  restart that itself fails leaves the directory, and nothing in the uninstaller can act after the program is gone.
  Cleanup deliberately covers the current account's `HKCU` and `%LOCALAPPDATA%` plus the machine-wide `HKLM` in both
  views and `ProgramData`; loading another user's hive to edit their per-user layer list buys nothing once `HKLM` is
  clean.
- **HotS's repeated `0xC0000420` is not a Reflex/NVAPI initialisation symptom, and no cause is known.** The earlier
  reading of session 20261026 - a late `nvapi64.dll` resolve sitting next to the repeated `STATUS_ASSERTION_FAILURE`,
  so the limiter's Reflex setup looked implicated - does not survive 2026-11-30: build 0.1.7550 suppressed Reflex for
  that present path *before* the game raised the assertion (`ReflexLimiter: Suppressed for DXVK: this present path's
  implementation is not NVIDIA's, so no nvapi64 resolve, no nvapi_QueryInterface hook, no FPS-limit push and no
  NvAPI sleep in this DLL`, `vulkan_layer.log` line 27 of `logs/20261130_140011`, 14:00:20.463), its D3D-side
  limiter only deferred resolution when `nvapi64.dll` loaded and never resolved it (`ReflexLimiter: Deferring NvAPI
  resolution until a device reports its implementation`, `hook_debug.log` 14:00:37.560), and the game raised
  `0xC0000420` 339 times anyway, between 14:00:41.933 and 14:01:56.052, every one at
  `HeroesOfTheStorm_x64.exe+0x137A983` on `Play Main Thread` over `int 2Ch` (the game's own
  `DbgRaiseAssertionFailure`); the faulting stack holds no CE, DXVK or D3D frame. CE's Reflex path therefore never
  installed its `nvapi_QueryInterface` hook, pushed an interval or issued a sleep in that process, and none of that
  can explain the assertion. **Not** known, and not to be asserted: whether HotS raises the same assertion without
  DXVK, or without Capture Engine injected at all - no run answers that yet. What the assertion does mean for CE is
  a dump-policy question rather than a pacing one: `regression-testing-and-logging.md` records it instead of
  dumping it.
