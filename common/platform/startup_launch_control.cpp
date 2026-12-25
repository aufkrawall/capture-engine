// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "startup_launch_control.h"

#include "common/config/config.h"

#include <tlhelp32.h>
#include <array>
#include <cwchar>
#include <algorithm>
#include <cctype>
#include <iterator>

namespace ce::startup_launch {

std::wstring ObjectName(Object object, DWORD pid) {
    const wchar_t* tag = object == Object::Role ? L"Role" : object == Object::Ready ? L"Ready" :
        object == Object::Active ? L"Active" : object == Object::ResumeRequested ? L"ResumeRequested" :
        object == Object::Detach ? L"Detach" : object == Object::Detached ? L"Detached" : L"Gate";
    wchar_t name[80]{};
    swprintf(name, _countof(name), L"Local\\CE_Startup_%s_%08lX", tag, static_cast<unsigned long>(pid));
    return name;
}

bool IsLaunchHost(const std::string& name) {
    // Creation-only coverage of desktop launches, command shells and storefront
    // clients. These processes never become capture/overlay targets through this role.
    constexpr std::array names = {"explorer.exe", "cmd.exe", "powershell.exe", "pwsh.exe", "steam.exe",
                                  "epicgameslauncher.exe", "galaxyclient.exe", "eadesktop.exe",
                                  "origin.exe", "upc.exe", "uplay.exe"};
    for (const char* candidate : names) if (_stricmp(name.c_str(), candidate) == 0) return true;
    std::string normalized = name;
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                    [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return normalized.ends_with(".exe") && normalized.find("launcher") != std::string::npos;
}

ChildKind ClassifyChild(const AppConfig& config, const std::string& name, const std::string& processPath) {
    // Targets retain their normal role; the creation-only role exists solely to
    // reach a target's static imports later in the creator chain. The injector's
    // AttachStartupLaunchHost makes the same whitelist-first distinction.
    const ProcessTargetIdentity identity{name, processPath};
    if (const ApplicationProfile* profile =
            FindApplicationProfileForProcessIdentity(config.applicationProfiles, identity)) {
        return profile->injectionMode != ApplicationInjectionMode::kNone
                   ? ChildKind::GameTarget
                   : ((!kCreationOnlyRoleDormant && IsLaunchHost(name)) ? ChildKind::LaunchHost
                                                                        : ChildKind::Passthrough);
    }
    for (const auto& entry : config.gameWhitelist)
        if (MatchesProcessTarget(entry, identity)) return ChildKind::GameTarget;
    for (const auto& entry : config.overlayWhitelist)
        if (MatchesProcessTarget(entry, identity)) return ChildKind::GameTarget;
    return (!kCreationOnlyRoleDormant && IsLaunchHost(name)) ? ChildKind::LaunchHost : ChildKind::Passthrough;
}

bool IsDesktopShell(const std::string& name) {
    for (const char* candidate : {"explorer.exe", "cmd.exe", "powershell.exe", "pwsh.exe"})
        if (_stricmp(name.c_str(), candidate) == 0) return true;
    return false;
}

CreatorScope ParseCreatorScope(const std::string& value) {
    std::string normalized;
    std::transform(value.begin(), value.end(), std::back_inserter(normalized),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (normalized == "storefronts") return CreatorScope::Storefronts;
    if (normalized == "off" || normalized == "none") return CreatorScope::Off;
    return CreatorScope::Auto;
}

bool HostInCreatorScope(const std::string& name, CreatorScope scope) {
    if (scope == CreatorScope::Off) return false;
    if (scope == CreatorScope::Storefronts && IsDesktopShell(name)) return false;
    return IsLaunchHost(name);
}

bool CanHostCreationHook(HANDLE process) {
    PROCESS_MITIGATION_SYSTEM_CALL_DISABLE_POLICY win32k{};
    PROCESS_MITIGATION_DYNAMIC_CODE_POLICY dynamicCode{};
    PROCESS_MITIGATION_BINARY_SIGNATURE_POLICY signature{};
    if (!GetProcessMitigationPolicy(process, ProcessSystemCallDisablePolicy, &win32k, sizeof(win32k)) ||
        !GetProcessMitigationPolicy(process, ProcessDynamicCodePolicy, &dynamicCode, sizeof(dynamicCode)) ||
        !GetProcessMitigationPolicy(process, ProcessSignaturePolicy, &signature, sizeof(signature)) ||
        win32k.DisallowWin32kSystemCalls || dynamicCode.ProhibitDynamicCode ||
        signature.MicrosoftSignedOnly || signature.StoreSignedOnly) return false;
    HandleGuard token;
    DWORD container = 0;
    DWORD bytes = 0;
    return OpenProcessToken(process, TOKEN_QUERY, token.addressof()) &&
        GetTokenInformation(token.get(), TokenIsAppContainer, &container, sizeof(container), &bytes) && !container;
}

bool HasRole(DWORD pid) {
    HandleGuard role(OpenEventW(SYNCHRONIZE, FALSE, ObjectName(Object::Role, pid).c_str()));
    return static_cast<bool>(role);
}

Gate::Gate(HANDLE mutex, DWORD timeout) : mutex_(mutex), acquired_(false) {
    if (mutex_ && mutex_ != INVALID_HANDLE_VALUE) {
        const DWORD result = WaitForSingleObject(mutex_, timeout);
        acquired_ = result == WAIT_OBJECT_0 || result == WAIT_ABANDONED;
    }
}

void Gate::Release() {
    if (acquired_) { ReleaseMutex(mutex_); acquired_ = false; }
}

Gate::~Gate() { Release(); }

bool WaitForCreator(DWORD childPid, DWORD timeout) {
    HandleGuard snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot) return true;  // Without a parent identity we must never deny injection.
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    DWORD parent = 0;
    if (Process32FirstW(snapshot.get(), &entry)) {
        do {
            if (entry.th32ProcessID == childPid) {
                parent = entry.th32ParentProcessID;
                break;
            }
        } while (Process32NextW(snapshot.get(), &entry));
    }
    if (!parent) return true;
    HandleGuard ready(OpenEventW(SYNCHRONIZE, FALSE, ObjectName(Object::Ready, parent).c_str()));
    if (!ready && !HasRole(parent)) return true;  // Not a creator: nothing to serialize with.
    // A creator signals Ready once its creation hook (and gate) is installed.
    // Wait bounded for that; it is synchronization with a possible import
    // transaction, never an injection delay.
    if (ready && WaitForSingleObject(ready.get(), timeout) == WAIT_OBJECT_0) {
        HandleGuard mutex(OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, ObjectName(Object::Gate, parent).c_str()));
        if (!mutex) return true;  // No gate: no creation transaction can run here.
        Gate gate(mutex.get(), timeout);
        // Only a gate still held after the timeout means a transaction is
        // actively rewriting this child right now, where concurrent injection
        // could corrupt it. That, and only that, refuses the child.
        return gate.Acquired();
    }
    // Readiness never arrived within the bound: the parent never installed its
    // creation hook (retired/dormant creator, or a failed creation-only attach),
    // so there is no transaction to serialize with. Proceed; a creator that will
    // never become ready must not deny its children injection.
    return true;
}

}  // namespace ce::startup_launch
