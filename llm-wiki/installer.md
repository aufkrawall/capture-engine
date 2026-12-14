# Installer and uninstaller

Last verified: source/unit tests, native `--files-only` and off-screen UI tests 2026-12-11 (settings reset). Interactive
runs that touch the machine - UAC prompt, service/startup registration, PawnIO, Installed Apps, shortcuts, launch as
the user - are **unverified** and need a manual run. Stale-risk: medium.

## Summary and source anchors

`captureengine-setup.exe` is a native Win32/GDI wizard (no frameworks, no third-party code, system DLLs only).
`captureengine_uninstall.exe` is a removal-only build of the same sources that ships inside the payload and is
registered in Installed Apps. A prior agent attempt on branch `codex/native-installer` was rejected and shares
nothing with this one.

- `installer/payload_format.h` (pure): footer/index layout, CRC-32, bounds checks, safe relative paths.
- `installer/install_policy.h` (pure): CLI, option defaults, directory rules, config.ini plan, manifest, stale files,
  user-data and temp-name predicates, shortcut ownership.
- `installer/payload.cpp`: footer/index read, streamed block decode (LZMS via `cabinet.dll`, resolved at run time).
- `installer/engine_install.cpp`, `engine_uninstall.cpp`, `files.cpp`: the file transaction, registration, removal.
- `installer/config_files.cpp`: config.ini, config.ini.new, the settings reset with its backup, their ACEs.
- `installer/filesystem_guard.h`: directory leases, resolved paths and filesystem-identity comparison.
- `installer/process_control.cpp`: close a running Capture Engine, stop the elevation service.
- `installer/registration.cpp`, `shortcuts.cpp`, `integration.cpp`: Installed Apps record, shortcuts, ACLs, the program's own roles.
- `installer/ui_*.cpp`, `wizard.h`: window, pages, theme, custom button/checkbox control.
- `installer/main.cpp`: CLI, self-elevation, silent mode, uninstaller hop to a temp copy.
- `common/setup/installer_setup_policy.h` + `captureengine/elevation/startup_control.cpp` (`TryRunInstallerSetup`): the elevated role.
- `tools/build/build_installer.py`, `tools/installer_payload.py`: compile, payload packer, assembly and verification.
- Tests: `tests/test_installer_policy.cpp`, `tests/test_installer_files.cpp`,
  `tools/tests/test_installer_{payload,build,native,ui}.py`. The native unit fixtures use the real file and shell-link units
  in scratch folders, with no registry/service registration.

## File format

`[setup stub PE][data][index][64-byte footer]`. Files are 1 MiB blocks; method Store keeps raw bytes, method Lzms
prefixes each block with its stored length (a block whose stored length equals its content length is raw).
Integrity (CRC-32 per file, footer and index) only; there is no publisher signature. The C++ parser and
`tools/installer_payload.py` must agree on every offset; `PayloadLayoutTest` pins the Python side and
`InstallerPayloadTest` the C++ side. The packer verifies every file with an independent reader before publishing.

## Behaviour and invariants

- **Elevation.** Both binaries are `asInvoker` and relaunch themselves with `runas` for install/uninstall, so
  `--verify-payload`, `--extract=`, `--preview=` and `--files-only` need no prompt. The copy that only asks for
  elevation must not open the log (it would keep the elevated copy from writing its own).
- **Closing.** Processes whose image lies under the folder get `WM_CLOSE` on their windows (the tray window class
  `CaptureEngineTray` quits and stops its children); after `--close-timeout` seconds (default 30) the rest are terminated.
  Games are never touched: a loaded hook DLL is renamed aside, the new file takes its name, the old one is deleted
  at restart (`MOVEFILE_DELAY_UNTIL_REBOOT`).
- **Transaction.** Extract every file to `<name>.cenew`, then rename existing to `<name>.cebak` and the new one into
  place; any failure restores the backups and removes what the run created. `config.ini` is outside the unit.
- **config.ini.** Missing: created. Existing: never read for merging, never written; defaults go to `config.ini.new`.
  Uninstall keeps `config.ini` unless "delete my settings and logs" is ticked; recordings are never deleted.
- **Settings reset** (`kOptResetConfig`, 2026-12-11). Offered on the options page only when the chosen folder holds a
  `config.ini`, never preselected, dropped when the user picks another folder; `--reset-settings` on the command line.
  It runs after the file commit, so a failed installation never resets. `config.ini` is renamed (never copied over) to
  `config-backup-YYYYMMDD-HHMMSS[-N].ini`, then the defaults are written; if either step fails the old file is back and
  a warning says so. A stale `config.ini.new` is removed. Backups are user data: an update never touches them, only
  `--remove-data` deletes them, and only names `IsConfigBackupName` recognises exactly (they can hold stream keys).
  The new file gets an explicit creation time: NTFS name tunnelling would give it the old file's, and the runtime's
  undo journal (`settings_file_writer.cpp`) drops itself only when config.ini was created after the journal was written;
  otherwise a rewrite interrupted before setup ran would bring the old settings back at the next start.
- **Manifest** (`captureengine_install.manifest`) lists exactly the files written. Updates delete only files the old
  manifest listed and the new payload no longer ships; uninstall deletes only manifest files. User data paths are
  never removable through it. Cleanup and rollback resolve the root once and hold read-access directory handles
  without delete sharing while operating on internal folders; a junction or unavailable folder is skipped.
  Internal-folder and leaf opens/deletes/renames use the retained parent object (`NtCreateFile` / `NtSetInformationFile`), preventing
  alias or reparse changes from redirecting the operation while still permitting rollback and loaded-image renames.
  Recursive logs removal inspects the root without following it, so a `logs` junction is removed as a link.
- **Relocation.** Previous-install cleanup compares volume/file IDs on retained directory handles, including aliases
  through junctions or drive mappings. Matching IDs keep the newly installed files; unknown identity leaves the old
  folder with a warning. Distinct-folder deletion uses the resolved old path. Disabled shortcuts are owned by either
  the current or previous folder; foreign shortcuts stay untouched.
- **Uninstall handoff.** The installed launcher waits on a temp copy and propagates its exit code for silent and GUI
  removal. The child validates its live, older parent and retains handles to same-image waiting launchers,
  including the initiating UAC process forwarded explicitly (AppInfo ancestry is not assumed);
  shutdown excludes only those waiting PIDs. Their mapped installed image can be renamed aside and deleted at
  restart. The parent closes its log before the child starts, forwards files-only mode and close timeout, then removes
  the temp copy after the child exits. Both setup and uninstaller explicitly forward `--uninstall`.
- **Permissions.** Program files keep the folder's inherited ACL. `logs`, `captures`, `screenshots`, `benchmarks`,
  `config.ini` and `config.ini.new` get an explicit Users Modify ACE on **every** run (the config files only when
  present), because the app writes the folders as a standard user and the person edits `config.ini` with their own
  editor. Before 2026-10-21 the config ACE was given only to a `config.ini` setup created, so one from an older setup,
  an unmanaged copy or an elevated editor's temp-file-and-rename save kept the folder's read-only inheritance and
  every edit needed UAC (`test_an_existing_config_is_opened_to_ordinary_users_on_every_run`). The ACE definition is
  `common/platform/user_editable_access.h` (shared with an elevated first-run `config.ini`, `configuration.md`);
  `GrantUsersModify` opens the object with `FILE_FLAG_OPEN_REPARSE_POINT` and writes through that handle, and a
  name-surrogate reparse point (junction, symlink) is logged `left as it is` and counts as done. Users can turn an
  emptied `logs` into a junction without privileges, so the elevated grant must never reach a link's target
  (`test_permissions_are_never_granted_through_a_link`). Note: the old `SetNamedSecurityInfoW` did not follow such a
  junction either (probed 2026-10-21 with the 0.1.7280 stub); the handle route makes it explicit. Not checked: whether
  MARTA's propagation into existing children follows a junction planted inside `logs`. The install folder itself
  stays administrator-only: making it user-writable would let any user-level process plant DLLs beside
  `captureengine.exe`, so editors that write swap/backup/temp files next to `config.ini` cannot (rejected).
  The hard-link symbol store lives under `logs`, with a copy fallback.
- **Service and startup.** Setup runs `captureengine.exe --ce-installer-setup ...` (elevated parent required, live and
  older than the child), which reuses `Apply()` from `startup_control.cpp` for the exact tray semantics, rollback
  and preference record. The owner is the desktop shell's user, not setup's token. PawnIO uses the existing
  `--install-pawnio` role (hash + Authenticode verified there). Failures in these steps are warnings, never a rollback.
  The service stages under the selected application folder's `ElevationService` subtree; updates migrate the registered
  runtime from older locations (including the legacy `Program Files/CaptureEngine` root). See `elevation-and-startup.md`.
- **Vulkan implicit-layer HKLM hygiene.** `PreStageVulkanLayerDirectory` pre-stages `<installDir>\vulkan_layers\b<build>`
  and deletes older unlocked `b<old>` directories without registering `ImplicitLayers` (registration stays conditional on
  injectable targets). In `RegisterInstallation` (`!request.filesOnly`), `RemoveOwnedHklmImplicitLayerValues` (shared with
  `engine_uninstall.cpp` in `installer/files.cpp`) prunes CE-owned `HKLM` 64-bit and 32-bit `ImplicitLayers` entries per
  `SelectInstallHklmVulkanRetention` (`installer/install_policy.h`): unelevated installs clear all CE-owned `HKLM` entries,
  while elevated installs retain only existing current-build manifests, never touching foreign layers.
- **Installed Apps** record carries `CaptureEngineSetupRecord=1`; entries without it (another installer's, e.g. the
  rejected attempt's) are not trusted as our install folder.
- **Defaults.** Fresh: all shortcuts, service, autostart, PawnIO on; administrator mode off. Updates keep each earlier
  choice; defaults follow the folder the user picks until an option is touched.

## Testing without touching the machine

`--files-only --dir=<scratch>` runs the file transaction, config.ini rules, manifest and ACLs with no registry,
service, shortcut or driver work and no elevation; without `/S` it opens the real wizard off-screen. Native tests
drive fresh install, update, locked file rollback, a DLL loaded in a running process, junction refusal, process
closing/termination, uninstall and ACLs, plus external-file preservation and real temporary-copy completion/failure;
UI tests click through the pages with real mouse messages. They drive only the setup window of the process they
launched (`find_process_window`, by PID and class): a class-only lookup made two gates running at once in one
checkout drive each other's wizards (2026-10-18, both failed with `'Next' != 'Uninstall'`).
`--preview=<dir>` writes a BMP of every page. Never run setup without `--files-only` on a development machine
unless the point is to test registration: it registers a service, startup entry and Installed Apps record.

## Diagnostics

`%TEMP%\CaptureEngine-Setup.log` / `CaptureEngine-Uninstall.log` (overwritten per run, also to `OutputDebugString`).
Exit codes: 0 ok, 1 failed, 2 cancelled, 3 bad arguments.

## Open questions

- Hardware run: UAC flow with a standard user and alternate admin credentials; shortcuts for the shell user; service
  and Run-key toggles after install; PawnIO silent install; launch-as-user; the initiating UAC launcher of the uninstall hop.
  Files-only temporary-copy completion and failure are covered automatically.
- The service is a machine-wide name: uninstalling one copy removes a service another copy registered.
- Unsigned: SmartScreen/SAC will warn until the file is signed (needs a certificate-aware footer position).
