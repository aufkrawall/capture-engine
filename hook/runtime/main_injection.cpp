#include "main_internal.h"

#include "attach_report.h"
#include "child_inject_policy.h"
#include "hook_diag_isolate.h"
#include "hook/ngx/ngx_ota_runtime.h"
#include "hook/overrides/published_graphics_config.h"
#include "hook/streamline/streamline_interposer_takeover.h"
#include "common/config/process_selector.h"
#include "common/ipc/selector_policy_mapping.h"
#include "common/platform/startup_launch_control.h"
#include "common/platform/utf8.h"

namespace {
void PublishLdrLoadDllTrampoline(void* trampoline, void*) {
  OriginalLdrLoadDll.store(reinterpret_cast<LdrLoadDll_t>(trampoline), std::memory_order_release);
}

ce::config::ProcessSelectorEvaluation EvaluatePublishedSelectors(
    const char* list, size_t listSize, const char* name, const std::string& processPath) {
  ce::config::ProcessSelectorEvaluation best;
  if (!list || !name)
    return best;
  const char* current = list;
  const char* end = list + listSize;
  while (current < end && *current != '\0') {
    const size_t remaining = static_cast<size_t>(end - current);
    const size_t length = strnlen(current, remaining);
    if (length == remaining)
      break;
    const ce::config::ProcessSelectorEvaluation evaluation =
        ce::config::EvaluateProcessSelectorUtf8(std::string_view(current, length), std::string_view(name),
                                                std::string_view(processPath));
    if (evaluation.verdict != ce::config::ProcessSelectorVerdict::kNoMatch &&
        (best.verdict == ce::config::ProcessSelectorVerdict::kNoMatch ||
         evaluation.specificity >= best.specificity)) {
      best = evaluation;
    }
    current += length + 1;
  }
  return best;
}

struct CurrentProcessIdentity {
  std::string name;
  std::string path;
};

CurrentProcessIdentity CurrentProcessIdentityUtf8() {
  std::wstring widePath(32768, L'\0');
  const DWORD length =
      GetModuleFileNameW(nullptr, widePath.data(), static_cast<DWORD>(widePath.size()));
  if (length == 0 || length >= widePath.size())
    return {};
  widePath.resize(length);
  CurrentProcessIdentity identity;
  identity.path = ce::utf8::FromWide(widePath);
  identity.name = ce::utf8::FromWide(std::filesystem::path(widePath).filename().wstring());
  return identity;
}

std::string AcpPathToUtf8(const std::string& path) {
  if (path.empty())
    return {};
  const int wideLength =
      MultiByteToWideChar(CP_ACP, 0, path.data(), static_cast<int>(path.size()), nullptr, 0);
  if (wideLength <= 0)
    return {};
  std::wstring wide(static_cast<size_t>(wideLength), L'\0');
  MultiByteToWideChar(CP_ACP, 0, path.data(), static_cast<int>(path.size()), wide.data(), wideLength);
  return ce::utf8::FromWide(wide);
}

}  // namespace

bool isProcessWhitelistedFast(const char *name) {
  if (!name)
    return false;

  // 1. Internal Whitelist
  if (_stricmp(name, "captureengine.exe") == 0 ||
      _stricmp(name, "captureengine_x86.exe") == 0) {
    return true;
  }

  // 2. Shared Memory Whitelist Cache (Fastest & Safest)
  // Reliance on Shared Memory avoids Disk I/O in DllMain.
  HANDLE hDisc = OpenHostDiscoveryMapping();
  if (hDisc) {
    DiscoveryInfo *pDisc = (DiscoveryInfo *)MapViewOfFile(
        hDisc, FILE_MAP_READ, 0, 0, sizeof(DiscoveryInfo));
    ce::config::ProcessSelectorEvaluation selection;
    if (pDisc) {
      if (ValidateDiscoveryInfo(pDisc)) {
        const CurrentProcessIdentity identity = CurrentProcessIdentityUtf8();
        const bool policyAvailable = ce::selector_policy::Read(
            pDisc->GetInjectPid(), pDisc->selectorPolicyGeneration, [&](std::string_view policy) {
              selection = EvaluatePublishedSelectors(policy.data(), policy.size(),
                  identity.name.empty() ? name : identity.name.c_str(), identity.path);
            });

        // A Vulkan layer may have proven that this exact process is the direct
        // child renderer of the published profile target. Accept only that PID;
        // the executable name itself is not added to the whitelist.
        if (policyAvailable && selection.verdict == ce::config::ProcessSelectorVerdict::kNoMatch) {
          wchar_t sharedMemName[64] = {};
          GenerateSharedMemName(sharedMemName, _countof(sharedMemName),
                                pDisc->GetInjectPid());
          HANDLE sharedMapping =
              OpenFileMappingW(FILE_MAP_READ, FALSE, sharedMemName);
          if (sharedMapping) {
            auto *sharedMemory = static_cast<SharedMemoryLayout *>(MapViewOfFile(
                sharedMapping, FILE_MAP_READ, 0, 0, sizeof(SharedMemoryLayout)));
            if (ValidateSharedMemory(sharedMemory) &&
                ce::vulkan_renderer_policy::IsPublishedInheritedRenderer(
                    GetCurrentProcessId(),
                    ce::inherited_renderer::RendererPid(
                        sharedMemory->runtimeState.inheritedRendererClaim.load(
                            std::memory_order_acquire)))) {
              selection.verdict = ce::config::ProcessSelectorVerdict::kAllow;
              g_InheritedRendererProcess.store(true, std::memory_order_release);
            }
            if (sharedMemory)
              UnmapViewOfFile(sharedMemory);
            CloseHandle(sharedMapping);
          }
        }
      }
      UnmapViewOfFile(pDisc);
    }
    CloseHandle(hDisc);
    return selection.verdict == ce::config::ProcessSelectorVerdict::kAllow;
  }

  // Config.ini fallback removed from DllMain - safer to stay dormant if
  // CaptureEngine hasn't explicitly whitelisted via Shared Memory yet.
  return false;
}

// Helper: Identify Service Processes for Safe Unload
bool IsServiceProcess(const char *name) {
  if (!name)
    return false;
  // These processes are safe to unload from (services, non-interactive).
  // Returning FALSE in DllMain allows the OS to unload us cleanly.
  return (
      _stricmp(name, "svchost.exe") == 0 || _stricmp(name, "lsass.exe") == 0 ||
      _stricmp(name, "services.exe") == 0 || _stricmp(name, "smss.exe") == 0 ||
      _stricmp(name, "wininit.exe") == 0 || _stricmp(name, "csrss.exe") == 0 ||
      _stricmp(name, "conhost.exe") == 0 ||
      _stricmp(name, "dllhost.exe") == 0 || // COM Surrogate
      _stricmp(name, "sihost.exe") == 0 ||
      _stricmp(name, "pwahelper.exe") == 0 ||
      _stricmp(name, "PerfWatson.exe") == 0 ||
      _stricmp(name, "DataExchangeHost.exe") == 0 ||
      _stricmp(name, "GamebarFTServer.exe") == 0 ||
      _stricmp(name, "WerFault.exe") == 0 || // Windows Error Reporting
      _stricmp(name, "ApplicationFrameHost.exe") == 0); // SpecialK lists this
}

// Install on the worker, outside DllMain's loader lock, before config I/O,
// graphics scans or preloads. Streamline keeps its original kernel32 imports,
// so the DllMain IAT pass alone cannot redirect its first native core load.
void InstallLowLevelLoaderHook(const char *phase) {
  if (ce::hook_diag_isolate::SkipLdrLoadDllHook()) {
    static std::atomic<bool> s_loggedSkipLdr{false};
    if (!s_loggedSkipLdr.exchange(true, std::memory_order_relaxed)) {
      HookLogImportant("HookDiagIsolate: skipping ntdll!LdrLoadDll inline hook (phase=%s, no_ldr_hook)",
                       phase ? phase : "unspecified");
    }
    return;
  }
  if (!(NeedsLoaderRedirectionHook() || NeedsLowLevelModuleLoadObservationHook()) ||
      OriginalLdrLoadDll.load(std::memory_order_acquire)) {
    return;
  }
  HMODULE ntdll = GetModuleHandleA("ntdll.dll");
  void *target = ntdll ? reinterpret_cast<void*>(GetProcAddress(ntdll, "LdrLoadDll")) : nullptr;
  void *trampoline = nullptr;
  if (target && InlineHook::InstallPublished(target, reinterpret_cast<void*>(&HookedLdrLoadDll),
                                             &trampoline, PublishLdrLoadDllTrampoline, nullptr)) {
    HookLogImportant("Installed LdrLoadDll hook for module-load observation and optional DLL redirection "
                     "(phase=%s)", phase ? phase : "unspecified");
  } else {
    HookLogImportant("LdrLoadDll hook unavailable (phase=%s); the hook-thread install retries before preloads",
                     phase ? phase : "unspecified");
  }
}

// Installs (or re-installs) CE's kernel32 loader and process-creation hooks
// across every module currently mapped.
//
// This runs twice on purpose. The first pass is in DllMain, before the graphics
// IAT work, because the loader hook is both the cheapest hook CE installs and
// the one whose value decays fastest: anything that maps before it exists can
// never be redirected, and a Streamline/NGX title resolves a large part of its
// runtime within the first few hundred milliseconds. Measured on session
// 20260918_162809, CE's DLL was live at 19:53:39.190 but this ran at 19:53:39.520
// - 330 ms of DXGI/D3D10/D3D11/D3D12 patching stood in between, and every module
// mapped in that window was unreachable.
//
// The second pass is on the hook thread, and it is not redundant: IAT patching
// only reaches import tables that exist when it runs, so modules mapped since
// DllMain need the pass repeated. PatchIATAllModules is idempotent per slot, so
// the overlap costs a re-scan and nothing else.
//
// DllMain safety is the same argument the graphics IAT hooks already rely on:
// this resolves addresses in an already-loaded kernel32 and writes import
// slots. It loads nothing, so it cannot re-enter the loader.
void InstallKernel32LoaderHooks(const char *phase) {
  if (phase && _stricmp(phase, "DllMain") == 0) {
    ce::published_config::ResolveEarlyRuntimeOverridePaths();
    ce::streamline_interposer_takeover::ArmEarlyFromDllMain();
  }
  HookLog("Installing LoadLibrary/CreateProcess hooks via IAT patching (%s)...",
          phase ? phase : "unspecified");

  // Temporary plain pointers for IAT hook init, then stored atomically so other
  // threads never observe a half-written set.
  LoadLibraryA_t tmpLoadLibraryA = nullptr;
  LoadLibraryW_t tmpLoadLibraryW = nullptr;
  LoadLibraryExA_t tmpLoadLibraryExA = nullptr;
  LoadLibraryExW_t tmpLoadLibraryExW = nullptr;
  CreateProcessA_t tmpCreateProcessA = nullptr;
  CreateProcessW_t tmpCreateProcessW = nullptr;

  IATHook::InitializeKernel32Hooks(
      (void *)&HookedLoadLibraryA, (void **)&tmpLoadLibraryA,
      (void *)&HookedLoadLibraryW, (void **)&tmpLoadLibraryW,
      (void *)&HookedLoadLibraryExA, (void **)&tmpLoadLibraryExA,
      (void *)&HookedLoadLibraryExW, (void **)&tmpLoadLibraryExW,
      (void *)&HookedCreateProcessA, (void **)&tmpCreateProcessA,
      (void *)&HookedCreateProcessW, (void **)&tmpCreateProcessW);

  // A repeat pass resolves the same kernel32 exports, so storing them again is
  // harmless; a failed resolution must not overwrite a good pointer with null.
  if (tmpLoadLibraryA)
    OriginalLoadLibraryA.store(tmpLoadLibraryA, std::memory_order_release);
  if (tmpLoadLibraryW)
    OriginalLoadLibraryW.store(tmpLoadLibraryW, std::memory_order_release);
  if (tmpLoadLibraryExA)
    OriginalLoadLibraryExA.store(tmpLoadLibraryExA, std::memory_order_release);
  if (tmpLoadLibraryExW)
    OriginalLoadLibraryExW.store(tmpLoadLibraryExW, std::memory_order_release);
  if (tmpCreateProcessA)
    OriginalCreateProcessA.store(tmpCreateProcessA, std::memory_order_release);
  if (tmpCreateProcessW)
    OriginalCreateProcessW.store(tmpCreateProcessW, std::memory_order_release);
  ce::streamline_interposer_takeover::InstallModuleHandleHooksForAllModules();
}

// Worker-thread request. The path is UTF-16 because the remote load is
// LoadLibraryW: an ANSI path turns every install-path character outside the
// system code page into '?' before it ever reaches the child.
struct ChildInjectRequest {
  HANDLE hProcess;
  HANDLE hThread;
  wchar_t dllPath[MAX_PATH];
  bool resume = true;
};

static DWORD WINAPI ChildInjectWorker(LPVOID param) {
  auto p = std::unique_ptr<ChildInjectRequest>(
      static_cast<ChildInjectRequest *>(param));

  if (!ce::startup_launch::WaitForCreator(GetProcessId(p->hProcess))) {
    HookLog("[ChildInject] Creator transaction unavailable; remote loader injection refused");
    if (p->resume) ResumeThread(p->hThread);
    CloseHandle(p->hProcess);
    CloseHandle(p->hThread);
    return 1;
  }

  SIZE_T pathBytes = (wcslen(p->dllPath) + 1) * sizeof(wchar_t);
  LPVOID pRemote =
      VirtualAllocEx(p->hProcess, NULL, pathBytes, MEM_COMMIT, PAGE_READWRITE);
  if (!pRemote) {
    HookLog("[ChildInject] VirtualAllocEx failed: %lu", GetLastError());
    if (p->resume) ResumeThread(p->hThread);
    CloseHandle(p->hProcess);
    CloseHandle(p->hThread);
    return 1;
  }

  if (!WriteProcessMemory(p->hProcess, pRemote, p->dllPath, pathBytes, NULL)) {
    HookLog("[ChildInject] WriteProcessMemory failed: %lu", GetLastError());
    VirtualFreeEx(p->hProcess, pRemote, 0, MEM_RELEASE);
    if (p->resume) ResumeThread(p->hThread);
    CloseHandle(p->hProcess);
    CloseHandle(p->hThread);
    return 1;
  }

  LPVOID pLoadLib =
      (LPVOID)GetProcAddress(GetModuleHandleA("kernel32.dll"), "LoadLibraryW");
  HANDLE hRemote = CreateRemoteThread(
      p->hProcess, NULL, 0, (LPTHREAD_START_ROUTINE)pLoadLib, pRemote, 0, NULL);
  if (!hRemote) {
    HookLog("[ChildInject] CreateRemoteThread failed: %lu", GetLastError());
    VirtualFreeEx(p->hProcess, pRemote, 0, MEM_RELEASE);
    if (p->resume) ResumeThread(p->hThread);
    CloseHandle(p->hProcess);
    CloseHandle(p->hThread);
    return 1;
  }

  // A remote LoadLibraryW that has not finished can still be reading the path:
  // CE's own DllMain holds the loader lock for hundreds of milliseconds. Like
  // captureengine/injection/injection_inject.cpp, a timed-out wait retains the remote
  // buffer for the child's lifetime instead of freeing it under a live reader,
  // and is reported as pending rather than as a completed injection.
  const DWORD waitResult = WaitForSingleObject(hRemote, 5000);
  if (waitResult != WAIT_OBJECT_0) {
    HookLog("[ChildInject] Remote LoadLibraryW still pending (wait=%lu error=%lu); "
            "retaining the remote path buffer until process exit",
            (unsigned long)waitResult, GetLastError());
    CloseHandle(hRemote);
    if (p->resume) ResumeThread(p->hThread);
    CloseHandle(p->hProcess);
    CloseHandle(p->hThread);
    return 0;
  }

  DWORD remoteModule = 0;
  const BOOL gotExitCode = GetExitCodeThread(hRemote, &remoteModule);
  CloseHandle(hRemote);
  if (gotExitCode && remoteModule != 0) {
    HookLog("[ChildInject] Injected into child process.");
  } else if (gotExitCode) {
    HookLog("[ChildInject] LoadLibraryW failed in child process (module=0).");
  } else {
    HookLog("[ChildInject] GetExitCodeThread failed: %lu", GetLastError());
  }

  VirtualFreeEx(p->hProcess, pRemote, 0, MEM_RELEASE);
  if (p->resume) ResumeThread(p->hThread);
  CloseHandle(p->hProcess);
  CloseHandle(p->hThread);
  return (gotExitCode && remoteModule != 0) ? 0 : 1;
}

void InjectIntoChild(HANDLE hProcess, HANDLE hThread, bool resume) {
  // Detect child process bitness. Cross-bitness injection (64→32 or 32→64)
  // cannot work via CreateRemoteThread+LoadLibraryA because the LoadLibraryA
  // address from our kernel32.dll is the wrong bitness. The captureengine host
  // process handles injecting the correct arch DLL independently, so we skip
  // cross-arch children here to avoid crashing them.
  BOOL childIsWow64 = FALSE;
  BOOL selfIsWow64 = FALSE;
  IsWow64Process(hProcess, &childIsWow64);
  IsWow64Process(GetCurrentProcess(), &selfIsWow64);
  if (childIsWow64 != selfIsWow64) {
    HookLog("[ChildInject] Skipping cross-bitness child (self wow64=%d, child "
            "wow64=%d) — let captureengine handle it",
            (int)selfIsWow64, (int)childIsWow64);
    if (resume) ResumeThread(hThread);
    return;
  }

  auto p = std::make_unique<ChildInjectRequest>();
  p->resume = resume;
  if (!ce::child_inject_policy::GetHookModulePathW(g_hModule, p->dllPath, MAX_PATH)) {
    HookLog("[ChildInject] Could not resolve hook DLL path: %lu", GetLastError());
    if (resume) ResumeThread(hThread);
    return;
  }

  // Duplicate handles so the worker thread owns them
  HANDLE hCurrent = GetCurrentProcess();
  if (!DuplicateHandle(hCurrent, hProcess, hCurrent, &p->hProcess, 0, FALSE,
                       DUPLICATE_SAME_ACCESS) ||
      !DuplicateHandle(hCurrent, hThread, hCurrent, &p->hThread, 0, FALSE,
                       DUPLICATE_SAME_ACCESS)) {
    HookLog("[ChildInject] DuplicateHandle failed: %lu", GetLastError());
    if (p->hProcess) CloseHandle(p->hProcess);
    if (resume) ResumeThread(hThread);
    return;
  }

  HANDLE hWorker = CreateThread(NULL, 0, ChildInjectWorker, p.get(), 0, NULL);
  if (hWorker) {
    CloseHandle(hWorker); // Detach — worker cleans up
    // NOLINTNEXTLINE(bugprone-unused-return-value) - ownership intentionally transferred to the detached worker
    p.release();
  } else {
    HookLog("[ChildInject] CreateThread failed: %lu", GetLastError());
    CloseHandle(p->hProcess);
    CloseHandle(p->hThread);
    if (resume) ResumeThread(hThread); // Release only CE's own suspension.
  }
}

// Helper: Check if executable should be injected into.
// Only injects if the process name is on the discovery-memory whitelist.
// The skip list provides a safety backstop for common non-game processes.
// `exePath` is the resolved program path (ce::child_inject_policy::ProgramPath):
// lpApplicationName verbatim, or the command line's first token with quotes
// stripped and arguments cut off. Comparing the substring after the last slash
// of the raw string kept the arguments and closing quote of a
// `CreateProcessW(NULL, "\"C:\\Games\\foo\\game.exe\" -dx12")` launch in the
// name, so the common launch shape failed both the .exe-suffix and whitelist
// tests and early in-process child injection never fired for it.
bool ShouldInjectChild(const char *exePath) {
  if (!exePath)
    return false;

  // Extract filename from path
  std::string filename(ce::child_inject_policy::FileNameOfPath(exePath));

  // Convert to lowercase
  const std::string lowerName = ce::utf8::AsciiLowerCopy(filename);

  // Only inject into .exe files
  if (lowerName.length() < 4 ||
      lowerName.substr(lowerName.length() - 4) != ".exe") {
    return false;
  }

   // Skip common system and launcher processes (safety backstop)
  static const char *skipList[] = {"cmd.exe",
                                   "powershell.exe",
                                   "pwsh.exe",
                                   "powershell_ise.exe",
                                   "conhost.exe",
                                   "explorer.exe",
                                   "wscript.exe",
                                   "cscript.exe",
                                   "mshta.exe",
                                   "reg.exe",
                                   "rundll32.exe",
                                   "sdiagnhost.exe",
                                   "regsvr32.exe",
                                   "msiexec.exe",
                                   "taskkill.exe",
                                   "tasklist.exe",
                                   "schtasks.exe",
                                   "wmic.exe",
                                   "mmc.exe",
                                   "steam.exe",
                                   "steamwebhelper.exe",
                                   "gameoverlayui.exe",
                                   "crashpad_handler.exe",
                                   "vc_redist",
                                   "setup",
                                   "install",
                                   "launcher.exe",
                                   "bootstrapper.exe",
                                   "updater.exe",
                                   "epicwebhelper.exe",
                                   "eadesktop.exe",
                                   "origin.exe",
                                   "upc.exe",
                                   "uplay.exe",
                                   "galaxyclient.exe",
                                   nullptr};

  for (int i = 0; skipList[i] != nullptr; i++) {
    std::string_view entry(skipList[i]);
    // Exact-match .exe filenames; substring-match generic terms (vc_redist, setup, install)
    if (entry.ends_with(".exe")) {
      if (lowerName == entry) {
        return false;
      }
    } else {
      if (lowerName.find(skipList[i]) != std::string::npos) {
        return false;
      }
    }
  }

  // Primary check: only inject if the process is on the discovery whitelist.
  // This prevents injection into arbitrary child processes not explicitly
  // approved by CaptureEngine.
  HANDLE hDisc = OpenHostDiscoveryMapping();
  if (!hDisc) {
    // No discovery memory — CaptureEngine not running or not ready. Don't inject.
    return false;
  }
  DiscoveryInfo *pDisc = (DiscoveryInfo *)MapViewOfFile(
      hDisc, FILE_MAP_READ, 0, 0, sizeof(DiscoveryInfo));
  ce::config::ProcessSelectorEvaluation selection;
  if (pDisc) {
    if (ValidateDiscoveryInfo(pDisc)) {
      ce::selector_policy::Read(pDisc->GetInjectPid(), pDisc->selectorPolicyGeneration,
          [&](std::string_view policy) {
            selection = EvaluatePublishedSelectors(policy.data(), policy.size(), filename.c_str(), exePath);
          });
    }
    UnmapViewOfFile(pDisc);
  }
  CloseHandle(hDisc);
  return selection.verdict == ce::config::ProcessSelectorVerdict::kAllow;
}

// Hooked CreateProcessA - Inject into whitelisted child processes only
BOOL WINAPI HookedCreateProcessA(LPCSTR lpApp, LPSTR lpCmd,
                                 LPSECURITY_ATTRIBUTES lpPA,
                                 LPSECURITY_ATTRIBUTES lpTA, BOOL bInherit,
                                 DWORD dwFlags, LPVOID lpEnv, LPCSTR lpDir,
                                 LPSTARTUPINFOA lpSI,
                                 LPPROCESS_INFORMATION lpPI) {
  CreateProcessA_t original = GetOriginalCreateProcessA();
  if (!original) {
    return FALSE;
  }
  if (HookIsShuttingDown()) {
    return original(lpApp, lpCmd, lpPA, lpTA, bInherit, dwFlags, lpEnv, lpDir, lpSI, lpPI);
  }

  const char *exePath = lpApp ? lpApp : lpCmd;

  // ngx_ota=off: refuse the NGX updater before it is created. `_nvngx.dll`
  // treats a failed launch as "use the cache", so this is a supported outcome
  // rather than a broken call. Reported as ACCESS_DENIED because that is what
  // it is - CE denied it.
  if (ce::ngx_ota::ShouldRefuseProcessLaunch(exePath)) {
    ce::ngx_ota::NoteUpdaterLaunchRefused(exePath);
    if (lpPI) {
      *lpPI = PROCESS_INFORMATION{};
    }
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
  }
  // Not refused - but if it was the updater, say so and say why, or the log
  // cannot distinguish "CE never saw it" from "the mode allows it".
  ce::ngx_ota::NoteUpdaterLaunchAllowed(exePath);

  bool shouldInject = ShouldInjectChild(
      AcpPathToUtf8(std::string(ce::child_inject_policy::ProgramPath(lpApp, lpCmd))).c_str());

  DWORD modifiedFlags = shouldInject ? (dwFlags | CREATE_SUSPENDED) : dwFlags;
  BOOL result = original(lpApp, lpCmd, lpPA, lpTA, bInherit, modifiedFlags,
                         lpEnv, lpDir, lpSI, lpPI);
  const DWORD error = GetLastError();

  if (result && lpPI && shouldInject) {
    HookLog("[ChildInject] CreateProcessA: Whitelisted child: %s", exePath);
    InjectIntoChild(lpPI->hProcess, lpPI->hThread, !(dwFlags & CREATE_SUSPENDED));
  } else if (result && lpPI) {
    ce::attach_report::NoteChildLaunch(AcpPathToUtf8(std::string(ce::child_inject_policy::ProgramFileName(lpApp, lpCmd))),
                                       lpPI->dwProcessId);
  }
  SetLastError(error);
  return result;
}

// Hooked CreateProcessW - Inject into whitelisted child processes only
BOOL WINAPI HookedCreateProcessW(LPCWSTR lpApp, LPWSTR lpCmd,
                                 LPSECURITY_ATTRIBUTES lpPA,
                                 LPSECURITY_ATTRIBUTES lpTA, BOOL bInherit,
                                 DWORD dwFlags, LPVOID lpEnv, LPCWSTR lpDir,
                                 LPSTARTUPINFOW lpSI,
                                 LPPROCESS_INFORMATION lpPI) {
  CreateProcessW_t original = GetOriginalCreateProcessW();
  if (!original) {
    return FALSE;
  }
  if (HookIsShuttingDown()) {
    return original(lpApp, lpCmd, lpPA, lpTA, bInherit, dwFlags, lpEnv, lpDir, lpSI, lpPI);
  }

  // Decide the NGX question on the caller's own wide string, BEFORE the narrow
  // conversion below. WideCharToMultiByte writes nothing when the destination
  // is too small, so a command line longer than the buffer used to leave
  // exePath empty and let the updater through unrecognized - the failure mode
  // was silence, not an error. See HookedCreateProcessA for why refusing is a
  // supported outcome rather than a broken call.
  const wchar_t *ngxTarget = lpApp ? lpApp : lpCmd;
  if (ce::ngx_ota::ShouldRefuseProcessLaunch(ngxTarget)) {
    ce::ngx_ota::NoteUpdaterLaunchRefused(ngxTarget);
    if (lpPI) {
      *lpPI = PROCESS_INFORMATION{};
    }
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
  }
  // See HookedCreateProcessA: an updater launch CE let through has to be
  // distinguishable from one CE never saw.
  ce::ngx_ota::NoteUpdaterLaunchAllowed(ngxTarget);

  // Convert wide to narrow for the whitelist check. The buffer is deliberately
  // larger than MAX_PATH: when lpApplicationName is null the argument is a full
  // command line, which routinely exceeds 260 characters, and a conversion that
  // does not fit silently yields an empty name - which reads as "not
  // whitelisted" rather than as a failure. Which of the two arrived decides how
  // the program is resolved: lpApplicationName is a path (spaces are legal and
  // unquoted), only a command line needs its first token parsed. The UTF-8
  // conversion is ASCII-transparent for that quote/whitespace parse.
  char exePath[2048] = {0};
  const char *applicationPath = nullptr;
  const char *commandLine = nullptr;
  if (lpApp) {
    WideCharToMultiByte(CP_UTF8, 0, lpApp, -1, exePath, sizeof(exePath), NULL, NULL);
    applicationPath = exePath;
  } else if (lpCmd) {
    WideCharToMultiByte(CP_UTF8, 0, lpCmd, -1, exePath, sizeof(exePath), NULL, NULL);
    commandLine = exePath;
  }

  bool shouldInject =
      ShouldInjectChild(std::string(ce::child_inject_policy::ProgramPath(applicationPath, commandLine)).c_str());

  DWORD modifiedFlags = shouldInject ? (dwFlags | CREATE_SUSPENDED) : dwFlags;
  BOOL result = original(lpApp, lpCmd, lpPA, lpTA, bInherit, modifiedFlags,
                         lpEnv, lpDir, lpSI, lpPI);
  const DWORD error = GetLastError();

  if (result && lpPI && shouldInject) {
    HookLog("[ChildInject] CreateProcessW: Whitelisted child: %s", exePath);
    InjectIntoChild(lpPI->hProcess, lpPI->hThread, !(dwFlags & CREATE_SUSPENDED));
  } else if (result && lpPI) {
    ce::attach_report::NoteChildLaunch(ce::child_inject_policy::ProgramFileName(applicationPath, commandLine),
                                       lpPI->dwProcessId);
  }
  SetLastError(error);
  return result;
}
