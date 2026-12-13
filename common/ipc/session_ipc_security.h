// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#pragma once

// Security descriptors for cross-integrity session IPC between Capture Engine and
// injected hooks / the Vulkan layer.
//
// When Capture Engine runs elevated (UAC split-token High IL, or alternate-account
// elevation) while a game runs at Medium IL as the desktop user, named file
// mappings and events created with NULL SECURITY_ATTRIBUTES inherit the elevated
// token's default DACL (Administrators + SYSTEM, without the user's own SID).
// Medium-IL hooks and the Vulkan layer then get ERROR_ACCESS_DENIED on
// OpenFileMappingW(FILE_MAP_ALL_ACCESS) and OpenProcess(SYNCHRONIZE, hostPid).
//
// This module owns:
//  1. A protected DACL + Medium No-Write-Up mandatory label (S:(ML;;NW;;;ME))
//     for session shared-memory mappings and named events, granting access to
//     SYSTEM, Administrators, the host process user, and (if distinct) the
//     interactive desktop shell user while keeping Low-IL / AppContainer blocked.
//  2. A minimal SYNCHRONIZE-only ACE on the elevated inject process itself so
//     injected hooks and the Vulkan layer can wait on host exit via
//     OpenProcess(SYNCHRONIZE, FALSE, hostPid) without granting any mutation
//     or termination right.

#include <windows.h>

#include <string>
#include <string_view>
#include <vector>

namespace ce::session_ipc_security {

// Validates S-1-<digits and dashes> syntax so malformed input can never alter SDDL structure.
bool IsValidSidString(std::wstring_view sid);

// Builds D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GA;;;<ownerSid>)[(A;;GA;;;<desktopSid>)]S:(ML;;NW;;;ME).
// Returns an empty string if ownerSid is empty/invalid or desktopSid is non-empty and invalid.
std::wstring BuildSessionIpcSddl(std::wstring_view ownerSid, std::wstring_view desktopSid = {});

// Owns a converted security descriptor and SECURITY_ATTRIBUTES for session IPC objects.
class SessionIpcSecurity {
public:
    SessionIpcSecurity();
    explicit SessionIpcSecurity(std::wstring_view ownerSid, std::wstring_view desktopSid = {});
    ~SessionIpcSecurity();

    SessionIpcSecurity(const SessionIpcSecurity&) = delete;
    SessionIpcSecurity& operator=(const SessionIpcSecurity&) = delete;

    SECURITY_ATTRIBUTES* Get() {
        return descriptor_ ? &attributes_ : nullptr;
    }
    PSECURITY_DESCRIPTOR Descriptor() const {
        return descriptor_;
    }
    const std::wstring& Sddl() const {
        return sddl_;
    }

private:
    void InitializeFromSddl(std::wstring sddl);

    std::wstring sddl_;
    PSECURITY_DESCRIPTOR descriptor_ = nullptr;
    SECURITY_ATTRIBUTES attributes_{};
};

// Process-wide cached SECURITY_ATTRIBUTES for cross-integrity session mappings and events.
// Returns nullptr if the security descriptor could not be constructed (caller falls back to default).
SECURITY_ATTRIBUTES* SharedSecurityAttributes();

// Adds SYNCHRONIZE-only (0x00100000) GRANT_ACCESS ACEs for each valid SID onto `object`'s DACL.
// Returns ERROR_SUCCESS on success or a Win32 error code.
DWORD GrantKernelObjectSynchronizeForSids(HANDLE object, const std::vector<std::wstring>& sids);

// When running elevated, grants SYNCHRONIZE-only access on the current process to the current
// user SID (and the interactive desktop shell user SID if distinct) so medium-integrity hooks
// and the Vulkan layer can observe host liveness via OpenProcess(SYNCHRONIZE, ...).
// Returns ERROR_SUCCESS when unelevated (no-op) or after updating the DACL.
DWORD GrantCurrentProcessSynchronizeForSessionPeers();

}  // namespace ce::session_ipc_security
