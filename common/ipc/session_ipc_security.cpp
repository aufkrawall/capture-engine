// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "common/ipc/session_ipc_security.h"

#include <aclapi.h>
#include <sddl.h>

#include <cwctype>
#include <vector>

#include "common/ipc/elevation_windows.h"
#include "common/logging/logging.h"

namespace ce::session_ipc_security {
namespace {

bool EqualsIgnoreCaseAscii(std::wstring_view left, std::wstring_view right) {
    if (left.size() != right.size())
        return false;
    for (size_t i = 0; i < left.size(); ++i) {
        const wchar_t a = (left[i] >= L'A' && left[i] <= L'Z') ? static_cast<wchar_t>(left[i] - L'A' + L'a') : left[i];
        const wchar_t b =
            (right[i] >= L'A' && right[i] <= L'Z') ? static_cast<wchar_t>(right[i] - L'A' + L'a') : right[i];
        if (a != b)
            return false;
    }
    return true;
}

// Queries the interactive desktop shell's user SID without adding a static user32.dll import
// to headless binaries (such as the elevation service or fuzzers) that link common_sources().
std::wstring QueryDesktopShellUserSid() {
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32)
        return {};
    using GetShellWindowFn = HWND(WINAPI*)();
    using GetWindowThreadProcessIdFn = DWORD(WINAPI*)(HWND, LPDWORD);
    const auto getShellWindow = reinterpret_cast<GetShellWindowFn>(GetProcAddress(user32, "GetShellWindow"));
    const auto getWindowThreadProcessId =
        reinterpret_cast<GetWindowThreadProcessIdFn>(GetProcAddress(user32, "GetWindowThreadProcessId"));
    if (!getShellWindow || !getWindowThreadProcessId)
        return {};
    const HWND shell = getShellWindow();
    if (!shell)
        return {};
    DWORD shellPid = 0;
    getWindowThreadProcessId(shell, &shellPid);
    if (shellPid == 0)
        return {};
    ce::elevation::Handle shellProcess(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, shellPid));
    if (!shellProcess)
        return {};
    return ce::elevation::ProcessUserSid(shellProcess.Get());
}

void ResolveSessionPeerSids(std::wstring& ownerSid, std::wstring& desktopSid) {
    ownerSid = ce::elevation::ProcessUserSid(GetCurrentProcess());
    desktopSid.clear();
    if (ce::elevation::IsElevated()) {
        const std::wstring shellSid = QueryDesktopShellUserSid();
        if (!shellSid.empty() && !EqualsIgnoreCaseAscii(shellSid, ownerSid))
            desktopSid = shellSid;
    }
}

}  // namespace

bool IsValidSidString(std::wstring_view sid) {
    if (sid.size() < 5 || sid.size() > 184)
        return false;
    if (!((sid[0] == L'S' || sid[0] == L's') && sid[1] == L'-' && sid[2] == L'1' && sid[3] == L'-'))
        return false;
    bool previousDash = true;
    for (size_t i = 4; i < sid.size(); ++i) {
        const wchar_t ch = sid[i];
        if (ch >= L'0' && ch <= L'9') {
            previousDash = false;
        } else if (ch == L'-') {
            if (previousDash)
                return false;
            previousDash = true;
        } else {
            return false;
        }
    }
    return !previousDash;
}

std::wstring BuildSessionIpcSddl(std::wstring_view ownerSid, std::wstring_view desktopSid) {
    if (!IsValidSidString(ownerSid))
        return {};
    if (!desktopSid.empty() && !IsValidSidString(desktopSid))
        return {};

    std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;";
    sddl.append(ownerSid);
    sddl.push_back(L')');
    if (!desktopSid.empty() && !EqualsIgnoreCaseAscii(desktopSid, ownerSid)) {
        sddl.append(L"(A;;GA;;;");
        sddl.append(desktopSid);
        sddl.push_back(L')');
    }
    sddl.append(L"S:(ML;;NW;;;ME)");
    return sddl;
}

SessionIpcSecurity::SessionIpcSecurity() {
    std::wstring ownerSid;
    std::wstring desktopSid;
    ResolveSessionPeerSids(ownerSid, desktopSid);
    InitializeFromSddl(BuildSessionIpcSddl(ownerSid, desktopSid));
}

SessionIpcSecurity::SessionIpcSecurity(std::wstring_view ownerSid, std::wstring_view desktopSid) {
    InitializeFromSddl(BuildSessionIpcSddl(ownerSid, desktopSid));
}

SessionIpcSecurity::~SessionIpcSecurity() {
    if (descriptor_)
        LocalFree(descriptor_);
}

void SessionIpcSecurity::InitializeFromSddl(std::wstring sddl) {
    sddl_ = std::move(sddl);
    if (sddl_.empty())
        return;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl_.c_str(), SDDL_REVISION_1, &descriptor_, nullptr)) {
        attributes_ = {sizeof(SECURITY_ATTRIBUTES), descriptor_, FALSE};
    } else {
        descriptor_ = nullptr;
    }
}

SECURITY_ATTRIBUTES* SharedSecurityAttributes() {
    static SessionIpcSecurity s_shared;
    static bool s_loggedFailure = false;
    if (!s_shared.Get() && !s_loggedFailure) {
        s_loggedFailure = true;
        LogWarn("[IPC] Could not build cross-integrity session security descriptor (error=%lu); using OS defaults",
                static_cast<unsigned long>(GetLastError()));
    }
    return s_shared.Get();
}

DWORD GrantKernelObjectSynchronizeForSids(HANDLE object, const std::vector<std::wstring>& sids) {
    if (!object || object == INVALID_HANDLE_VALUE || sids.empty())
        return ERROR_INVALID_PARAMETER;

    std::vector<PSID> convertedSids;
    convertedSids.reserve(sids.size());
    std::vector<EXPLICIT_ACCESSW> entries;
    entries.reserve(sids.size());

    auto freeSids = [&]() {
        for (PSID sid : convertedSids) {
            if (sid)
                LocalFree(sid);
        }
        convertedSids.clear();
    };

    for (const std::wstring& sidText : sids) {
        if (!IsValidSidString(sidText)) {
            freeSids();
            return ERROR_INVALID_SID;
        }
        PSID rawSid = nullptr;
        if (!ConvertStringSidToSidW(sidText.c_str(), &rawSid) || !rawSid) {
            const DWORD error = GetLastError();
            freeSids();
            return error != ERROR_SUCCESS ? error : ERROR_INVALID_SID;
        }
        convertedSids.push_back(rawSid);

        EXPLICIT_ACCESSW access{};
        access.grfAccessPermissions = SYNCHRONIZE;
        access.grfAccessMode = GRANT_ACCESS;
        access.grfInheritance = NO_INHERITANCE;
        access.Trustee.TrusteeForm = TRUSTEE_IS_SID;
        access.Trustee.TrusteeType = TRUSTEE_IS_USER;
        access.Trustee.ptstrName = static_cast<LPWSTR>(rawSid);
        entries.push_back(access);
    }

    PACL currentDacl = nullptr;
    PSECURITY_DESCRIPTOR currentDescriptor = nullptr;
    DWORD status = GetSecurityInfo(object, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &currentDacl,
                                   nullptr, &currentDescriptor);
    PACL updatedDacl = nullptr;
    if (status == ERROR_SUCCESS) {
        status = SetEntriesInAclW(static_cast<ULONG>(entries.size()), entries.data(), currentDacl, &updatedDacl);
    }
    if (status == ERROR_SUCCESS) {
        status = SetSecurityInfo(object, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, updatedDacl,
                                 nullptr);
    }
    if (updatedDacl)
        LocalFree(updatedDacl);
    if (currentDescriptor)
        LocalFree(currentDescriptor);
    freeSids();
    return status;
}

DWORD GrantCurrentProcessSynchronizeForSessionPeers() {
    if (!ce::elevation::IsElevated())
        return ERROR_SUCCESS;

    std::wstring ownerSid;
    std::wstring desktopSid;
    ResolveSessionPeerSids(ownerSid, desktopSid);
    std::vector<std::wstring> sids;
    if (!ownerSid.empty())
        sids.push_back(ownerSid);
    if (!desktopSid.empty())
        sids.push_back(desktopSid);
    if (sids.empty()) {
        LogWarn("[IPC] Elevated host could not resolve user SID for SYNCHRONIZE process access");
        return ERROR_INVALID_SID;
    }

    const DWORD status = GrantKernelObjectSynchronizeForSids(GetCurrentProcess(), sids);
    if (status == ERROR_SUCCESS) {
        LogInfo("[IPC] Granted SYNCHRONIZE-only wait access on elevated host process for %zu session user SID(s)",
                sids.size());
    } else {
        LogWarn("[IPC] Failed to grant SYNCHRONIZE-only wait access on elevated host process (error=%lu)",
                static_cast<unsigned long>(status));
    }
    return status;
}

}  // namespace ce::session_ipc_security
