#pragma once

// clang-format off
#include <windows.h>
#include <dbghelp.h>
// clang-format on
#include <string>

#include "crash_dump_policy.h"

// Installs the unhandled exception filter to generate Minidumps
void InstallCrashHandler();

// Sets the directory where crash dumps will be written.
//
// `archiveInstalledSymbols` also stages the installed PDBs/manifest into `dir\symbols` so a
// dump written there is analyzable later. Pass false while `dir` is only a provisional
// fallback — notably the logs ROOT, used before the session directory name exists. Archiving
// there drops a full symbol copy beside the per-session directories that nothing ever consumes
// (observed as a stray `installed\captureengine\logs\symbols`); the real session directory
// archives its own copy moments later.
void SetCrashDumpDirectory(const std::string& dir, bool archiveInstalledSymbols = true);

// Root of the shared symbol store (normally the logs root). When set, archived
// session artifacts are hard links into `<root>\symbol_store` instead of full
// copies; see crash_symbol_store.h. Unset keeps plain per-directory copies.
void SetCrashSymbolStoreRoot(const std::string& logsRoot);

// Removes store files no retained session links anymore.
void PruneCrashSymbolStore();

// Returns the current directory where crash dumps should be written.
std::string GetCrashDumpDirectory();

// Sets the process name for crash logging
void SetCrashProcessName(const char* name);

// Trace function for debugging the crash handler itself
void TraceCrash(const char* msg);

// Enables TraceCrash output. The in-process worker activates it on the crash
// path; a standalone helper process activates it for its whole run.
void ActivateCrashTrace();

// Optional hook-module callback for recoverable execute faults such as lazy
// trampoline-pool DEP faults. Passing nullptr unregisters the handler.
using CrashExecutionFaultHandler = LONG (*)(EXCEPTION_POINTERS* pExceptionPointers, ULONG_PTR accessType,
                                            ULONG_PTR faultAddr);
void RegisterCrashExecutionFaultHandler(CrashExecutionFaultHandler handler);

// Optional callbacks run on the fatal-crash path right before this process
// writes its own dump, which suspends the process's other threads. One for each
// stage, in this order:
// - Release: what the rest of the desktop waits on. Without it - the
//   controller's low-level keyboard hook - every keystroke on the machine waits
//   for the system hook timeout until the dump is done. Must not wait.
// - Flush: what is worth a short, bounded wait, such as the last log lines.
// A callback runs on the crashing thread with the process in an unknown state:
// it must be idempotent and must not allocate or log. Passing nullptr
// unregisters the stage's callback.
using CrashPreDumpCallback = void (*)();
enum class CrashPreDumpStage { Release, Flush };
void RegisterCrashPreDumpCallback(CrashPreDumpCallback callback, CrashPreDumpStage stage);
// Unregisters `callback` only where it is still the registered one, so a component
// tearing down cannot clear a callback another component registered since.
void UnregisterCrashPreDumpCallback(CrashPreDumpCallback callback);

// The exception an external dump should carry: EXCEPTION_POINTERS in THIS
// process's memory (the helper reads them with ClientPointers) and the thread
// that raised it. The caller keeps both alive until the helper has finished,
// which it does anyway by waiting for it.
struct ExternalDumpException {
    const EXCEPTION_POINTERS* pointers = nullptr;
    DWORD threadId = 0;
};

// Optional hook-module services for the crash-dump worker. The injected hook
// runs inside a host process it does not own, where an in-process dbghelp dump
// has to walk the module list through whatever foreign overlays have hooked the
// loader and version APIs. Registering these lets the worker capture the dump
// from a separate helper process instead, so the host's threads are never
// suspended for the length of that walk. Both members are optional; a nullptr
// member means "unknown/unavailable" and keeps the plain in-process behaviour.
struct CrashDumpEnvironmentHooks {
    // Writes a dump of THIS process from an external helper process under
    // `dumpFileNameHint`. Returns true only when a dump was actually written.
    // `scope` selects what the helper records (crash_dump_policy.h,
    // ExternalDumpScope); a caller that has no reason to shrink the dump passes
    // kRich and gets exactly the dump it always got. `exception` (optional)
    // makes the dump's exception stream name the faulting context.
    bool (*captureWithExternalHelper)(const char* dumpFileNameHint, ce::crash_dump_policy::ExternalDumpScope scope,
                                      const ExternalDumpException* exception) = nullptr;
    // True when a third-party overlay module is loaded in this process.
    bool (*foreignOverlayLoaded)() = nullptr;
};
void RegisterCrashDumpEnvironmentHooks(const CrashDumpEnvironmentHooks& hooks);

// Registered CrashDumpEnvironmentHooks accessors, for every dump producer that
// has to make the same in-process-versus-helper decision (the crash worker and
// the freeze watchdog). Each answers conservatively (false) when the hook
// module registered nothing.
bool HasExternalCrashDumpCapture();
bool CaptureCrashDumpWithExternalHelper(
    const char* dumpFileNameHint,
    ce::crash_dump_policy::ExternalDumpScope scope = ce::crash_dump_policy::ExternalDumpScope::kRich,
    const ExternalDumpException* exception = nullptr);
bool IsForeignOverlayLoadedForCrashDump();

// True once the crash handler captured a dump of this process: a crash dump or
// an Unreal fatal-path dump. A termination that follows needs no second one.
bool HasCapturedCrashDump();

// Writes an additional CE-owned dump for externally handled crashes when we still
// have a live process handle and want a session-local artifact with CE's naming.
bool WriteSupplementalCrashDump(const char* fileNameHint, HANDLE hProcess, DWORD processId,
                                MINIDUMP_TYPE preferredDumpType,
                                PMINIDUMP_EXCEPTION_INFORMATION exceptionParam = nullptr,
                                PMINIDUMP_USER_STREAM_INFORMATION userStreamParam = nullptr,
                                PMINIDUMP_CALLBACK_INFORMATION callbackParam = nullptr);

#ifdef CE_UNIT_TESTS
LONG DispatchCrashExecutionFaultHandlerForTesting(EXCEPTION_POINTERS* pExceptionPointers);
void NotifyCrashPreDumpForTesting();
#endif
