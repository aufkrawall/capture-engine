# Elevation service and Windows startup

Last source verification: 2026-12-23. Runtime verification remains in progress.

## Summary and source anchors

Three independent, default-off tray settings control a protected elevation service,
administrator requests on the next launch, and Windows autostart.

- captureengine/elevation/startup_control.*: early bootstrap, authenticated UAC context
  transfer, asynchronous tray setup and preference transaction.
- captureengine/sensors/pawnio_setup.cpp: public API (silent setup requests, status, driver-offer decline); pawnio_setup_core.*:
  dialog-free PawnIO decisions and silent-request admission; pawnio_driver.cpp: Win32 driver install/remove work;
  pawnio_workers.*: the shared silent setup worker (admission under one lock, result collected once).
- captureengine/elevation/startup_preferences.*, common/setup/startup_policy.h: original-user
  SID ownership, atomic preferences and account-based registration policy.
- captureengine/elevation/startup_autostart.cpp: native Task Scheduler COM and user Run key.
- captureengine/elevation/elevation_setup.cpp, elevation_runtime.cpp: protected staging,
  pinned hashes, service ACL, rollback and actual process-exit/removal.
- common/ipc/elevation_protocol.h, elevation_windows.h, elevation_lifetime.h:
  bounded protocol, overlapped cancellation/draining and terminal client lifetime.
- elevationservice/*: minimal x64 LocalSystem service, authenticated pipe,
  isolated CLR/LHM bridge and privileged ETW ownership.
- captureengine/elevation/elevation_client.*, sensor_broker.*, sensor_plugin.*:
  preferred broker backend with existing validation/freshness and local fallback.
- captureengine/display_timing/display_timing_service*, sensor_service.cpp: ordinary ETW
  consumption, desktop monitor queries, correlation and shared-ring publication.
- tools/build/build_elevation_service.py: separate target without media/FFmpeg linkage.

## Second launch (wake)

`WinMain` calls `TryWakeRunningFrontendFromLaunch()` before `ce::startup::Bootstrap()`: an ordinary second launch
(no arguments or `--ui`) posts `CaptureEngine_OpenUi` to the running `CaptureEngineTray` window and exits 0, so an
elevated tray is never re-prompted for; the tray allows the message through UIPI with `ChangeWindowMessageFilterEx`.
`--autostart`/`--silent` only detect a running instance, and `--restart-from-pid=`, `--launch`, `--config=`,
`--auto-record=`, `--ce-*` and `--mode=` never wake. The full launch matrix lives in `webui.md`.

## Installer role

`captureengine.exe --ce-installer-setup --owner-sid=... --owner-admin=0|1 --prefs=0-7 --service=install|remove|keep
--autostart=apply|keep` is run by the installer (see `installer.md`). It requires an elevated process whose parent is
also a live, older, elevated process, validates every argument (`common/setup/installer_setup_policy.h`), then reuses
`Apply()` so service, startup registration and the preference record behave exactly like the tray toggles. Both
`--ce-installer-setup` and `--ce-setup` also call `ce::vulkan_layer::RemoveOwnedHklmRegistrations()` on success when
`desired.elevated` is false, retiring leftover `HKLM` Vulkan implicit-layer entries from earlier elevated runs without
touching `HKCU` or foreign layers.

## Setup actions and application policy

The service, the application's autostart and the launch-elevated preference are separate actions (library groundwork,
`library/06` M9); the tray composes them and a runtime setup component can request each directly.

- Application policy (stays with the frontend/role dispatch): `Bootstrap` (an ordinary controller launch with the stored
  elevated preference relaunches itself through `runas` with `--ce-context=<pipe>` plus the raw argument tail; UAC
  cancel exits that launch and keeps the preference). The tray labels and the request decisions are frontend policy
  (`frontend/app/setup_requests.*`, `setup_model.*`).
- Reusable actions: `RequestElevationService(install)` and `RequestClientAutostart(target, enable)` in
  `startup_control.h` run on one `SetupWorker` (`setup_worker.h`; busy until the result was taken, then
  `TakeSetupResult`/`WaitSetupResult`). Status: `QueryElevationServiceState` (values equal the public setup status),
  `QueryClientAutostart` (`Absent/UserRun/ElevatedTask/Mismatch/Unknown`).
- `common/setup/startup_policy.h` holds the pure decisions: `SetupPlan` (`PlanElevationService`,
  `PlanApplicationAutostart`, `PlanLaunchElevated`), `ExecutePlan` (preference-only, UAC helper or in-process) and
  `AutostartTarget` validation.
- Autostart targets an explicit executable, arguments and registration name. The application's own target (running image,
  `--autostart`, name `CaptureEngine`) keeps preference semantics (Run value or highest-privilege task, record persisted);
  any other target is a plain per-user Run entry and never an elevated task, because the UAC helper only authenticates its
  own image.
- Not yet library-ready: the elevated helper is `ExecutablePath()` and authenticates the pipe server as the same image
  (`SameExecutable`), and service staging copies from `ExecutablePath().parent_path()`. A client whose exe differs from the
  role host needs the role-host path and package directory passed in.
- PawnIO setup (`pawnio_setup.h`): `RequestDriverInstall`/`RequestDriverUninstall` run the decisions in
  `pawnio_setup_core.cpp` on a `SetupWorker` (one request at a time) and report a Win32 status through
  `TakeDriverSetupResult`/`WaitDriverSetupResult`. ERROR_CANCELLED is a declined UAC prompt. captureengine shows no dialog:
  the tray-era install/uninstall dialogs and their entry points were removed (the frontend's driver prompts own the texts).
  Not yet hardware-verified; uninstall needs the sensor process stopped first, which the caller enforces.

## The Web UI's setup rows

`GET /api/v1/setup` and `POST /api/v1/setup {"action":..}` (`frontend/webui/webui_setup_api.h`, `webui_setup_routes.cpp`)
offer the tray menu's setup items on Settings -> Hotkeys and startup and in the first-run wizard
(`assets/js/platform_setup.js`). Both callers use `ce_setup_request`, so the runtime's one-action-at-a-time rule covers
tray and page together; a second request completes as `CE_E_BUSY`.

- The actions are a closed list without arguments, behind the session cookie and the CSRF token. An elevated tray runs
  them without a permission window, exactly as its own menu does.
- Nothing is a settings draft: the page locks the rows, waits for the `command` event (`canceled` = declined prompt) and
  reads the state again. It never assumes an outcome.
- The frontend's native dialogs (`driver_prompts.cpp`) belong to the tray's own requests. The page asks once more before
  it removes the driver, and says when an installed driver still needs the service or administrator rights to be read.
- The browser is the foreground program, so Windows may show the permission window only as a flashing taskbar icon; the
  page says so while it waits. Not yet seen on hardware.
- Not on the page: the tray's Close, and "don't ask again" for the driver offer (a successful install clears it).

## Invariants

The manifest remains asInvoker. Only ordinary controller launches honor the full
elevation preference; workers and utilities bypass it. Bootstrap runs before logs,
tray creation and child startup. Canceling UAC cancels that launch without clearing
the preference. Context metadata precedes the preserved raw argument tail, including
the complete --launch command. The executable directory remains the working directory.

An inherited original-user SID carries ownership through alternate-account UAC
credentials. Controller bootstrap ignores unauthenticated inherited ownership.
A random same-image/PID-verified local pipe transfers the SID and account type;
changing the SID requires an elevated sender. Preferences use one REG_BINARY
record under HKEY_USERS/<initiating SID>/Software/CaptureEngine.

Autostart uses Run when elevation is off, an interactive highest-privilege logon
task for an administrator account when on, and Run followed by UAC credentials
for a standard account. Task ownership and logon trigger use the initiating SID,
with no password, no time limit and battery operation allowed. Reconciliation removes
the other registration and restores the preceding registration on failure. Changing
full elevation while autostart is enabled reconciles immediately; current recording
and process elevation are unchanged.

Setup stages an immutable nonce runtime under the running application's actual directory,
ElevationService/runtime-<32 hex digits> (`common/setup/elevation_runtime_policy.h`). The default installed path is
Program Files/Capture Engine/ElevationService, and custom/portable locations follow the executable. Protected owner/DACLs
prevent ordinary modification. The service binary, four pinned LHM assemblies,
license notices and available service PDBs are copied. Setup/replacement/removal
require UAC. The installing SID can query/start the service. PawnIO driver setup
remains independent.

Replacement/removal derive the preceding runtime from the administrator-owned SCM registration, validating the
exact service binary/nonce layout, LocalSystem role, non-reparse directories and installing SID. This permits migration
from the legacy Program Files/CaptureEngine/ElevationService root and from a previous installation location while
keeping rollback pointed at the old runtime. Cleanup deletes only that validated runtime and empty service directories;
the legacy CaptureEngine parent is removed only when empty and not the current application folder. The application
folder's ACL is never rewritten by service setup. Path/layout regression coverage: tests/test_elevation_runtime_policy.cpp.

The local-only byte pipe validates magic/version/opcode/length/sequence before use.
Hello authenticates actual peer SID/session, matching executable and a self/direct
parent controller whose creation time predates the peer. Its process handle bounds
blocked IO and subscriptions. Requests contain selectors and fixed operations,
never commands, paths or arbitrary ETW providers. Hello/status report capabilities;
samples preserve acquisition time and reuse the existing parser.

`RestoreConfig` (2026-10-24, `kConfigRestoreCapability`) is the one file-writing operation: no payload, it recreates
a missing `config.ini` from the service's own embedded template in the folder its runtime is staged under and never
replaces a file. Hardening and the client side: `configuration.md` first-run invariants. An older service lacks the
capability bit, so the client never sends it there (an unknown opcode drops the connection).

`StartDisplayFlightTrace`/`SealDisplayFlightTrace` (2026-11-11, `kDisplayFlightTraceCapability`) also take no payload:
the service records into and seals within `<installation>\DisplayTraces`, never a client path, and reports the outcome
in the answer instead of the reply error. See `display-stall-trace.md`.

LocalSystem creates, enables, flushes and stops the ETW session. When `ControlTraceW(EVENT_TRACE_CONTROL_QUERY)`
confirms the kernel honored `EVENT_TRACE_USE_MS_FLUSH_TIMER` with `FlushTimer` in 1..8 ms (`HasKernelMillisecondFlushTimer`
in `common/platform/display_timing_etw.h`; observed `LogFileMode=0x18800110, FlushTimer=1` on Windows 11), `service_trace.cpp`
(and local `DisplayTimingService`) skips spawning the redundant 8 ms user-mode `FlushTraceW` polling thread while keeping
it as a defensive fallback. The installing SID
gets only read rights (WMIGUID_QUERY | WMIGUID_NOTIFICATION | TRACELOG_ACCESS_REALTIME, kConsumerTraceRights) on the fixed CE session GUID; OpenTrace succeeds without them but ProcessTrace returns ACCESS_DENIED (observed 2026-10-01 with realtime-only rights; the widened mask is unverified on hardware); teardown removes
that permission. Desktop queries remain interactive. A service trace the worker cannot consume is not retried for that service PID; the local
backend takes over until the service restarts. Broker failure uses the local
backend; unelevated fallback truthfully reports unreadable CPU rails and
permission-dependent display timing.

`sensor_service.cpp` starts `HardwareSensorSources` (native NVML/PDH providers and the brokered LibreHardwareMonitor
`.NET` bridge) on demand only once an active game or screen-grab target exists, skips sampling whenever no target is
active, and stops the sources after 15 s without an active target (`captureengine/sensors/sensor_idle_policy.h`).
Transitions are serialized on the sensor worker. Its local bridge exits before the
broker starts a sensor subscription. PawnIO changes renew that subscription.
Disconnect clears telemetry. Delayed polling retains the last validated sample while
the service/bridge remains active, preserving its acquisition timestamp. Explicit
unreadable samples, empty post-error/restart replies and subscription resets still
invalidate readings. Both bridge and broker use `SensorSnapshotCache`; source and
deterministic retention/serialization tests were verified on 2026-10-13. Reconnection uses
bounded attempts in the existing polling cadence, without synchronization sleeps.

After the last client releases its resources, the service refuses new leases and
stops. Clients monitor its process handle, so an orphaned ETW session cannot mask a service crash.
Replacement/removal disable starts and wait for SCM STOPPED plus actual exit.
Owned child termination is followed by an exit wait. Resident hooks are outside
this feature: injected games must exit before their loaded files are removable.

## Diagnostics and verification

Controller diagnostics cover setup/cancellation, backend changes and bounded
protocol/ETW errors without SID/credential/user-path output. Service PDBs remain
available. Incomplete rollback and cleanup are logged as errors.

tests/test_elevation_protocol.cpp covers all eight policies, argument round trips,
cancellation/persistence rollback, overlapped-read cancellation, actual pipe identity,
sample preservation and concurrent final lease release. The new parser fuzz harness
and committed elevation_protocol corpus are registered. Build self-tests pin runtime
hashes and cache discovery.

Run python tools/run_elevation_integration.py after building for a UAC-approved
temporary install. It refuses an existing service, verifies an ordinary sensor
worker, requires real CPU temperature and display-ring publication from a D3D11
fixture, tests forced controller loss and process exits, removes the service, then
renames/deletes the portable fixture. Missing hardware prerequisites fail explicitly.
Failed runs retain the disposable fixture.

## Open verification

Interactive runtime testing is in progress. Standard-account alternate credentials,
UAC cancellation, real login startup, service toggles during recording and resident-game
file removal need runtime checks. Static/unit/fuzz passes do not establish them.

Service lifecycle notifications follow [NotifyServiceStatusChangeW](https://learn.microsoft.com/en-us/windows/win32/api/winsvc/nf-winsvc-notifyservicestatuschangew); deletion waits for actual registration removal as documented by [DeleteService](https://learn.microsoft.com/en-us/windows/win32/api/winsvc/nf-winsvc-deleteservice).
