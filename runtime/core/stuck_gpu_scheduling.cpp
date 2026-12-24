// SPDX-License-Identifier: MIT
// Copyright (c) 2026 aufkrawall
#include "runtime/core/stuck_gpu_scheduling.h"

#include <windows.h>

#include <string>
#include <utility>

#include "common/logging/logging.h"

namespace ce::engine {
namespace {

constexpr wchar_t kApplication[] = L"CaptureEngine";
constexpr wchar_t kUntilRestartKey[] = L"UntilRestart";
constexpr wchar_t kStuckValue[] = L"GpuSchedulingStuck";

LSTATUS KeepInRegistry(const std::wstring& parentPath) {
    // The parent is an ordinary key: below a volatile one nothing lasting could be created any more.
    HKEY parent = nullptr;
    LSTATUS status = RegCreateKeyExW(HKEY_CURRENT_USER, parentPath.c_str(), 0, nullptr, REG_OPTION_NON_VOLATILE,
                                     KEY_CREATE_SUB_KEY, nullptr, &parent, nullptr);
    if (status != ERROR_SUCCESS)
        return status;
    HKEY key = nullptr;
    status = RegCreateKeyExW(parent, kUntilRestartKey, 0, nullptr, REG_OPTION_VOLATILE, KEY_SET_VALUE, nullptr, &key,
                             nullptr);
    RegCloseKey(parent);
    if (status != ERROR_SUCCESS)
        return status;
    const DWORD stuck = 1;
    status = RegSetValueExW(key, kStuckValue, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&stuck), sizeof(stuck));
    RegCloseKey(key);
    return status;
}

}  // namespace

StuckGpuScheduling::UntilRestart VolatileRegistryMemory(const wchar_t* application) {
    const std::wstring parent = std::wstring(L"Software\\") + application;
    return {[path = parent + L"\\" + kUntilRestartKey] {
                DWORD stuck = 0;
                DWORD size = sizeof(stuck);
                return RegGetValueW(HKEY_CURRENT_USER, path.c_str(), kStuckValue, RRF_RT_REG_DWORD, nullptr, &stuck,
                                    &size) == ERROR_SUCCESS &&
                       stuck != 0;
            },
            [parent] {
                const LSTATUS status = KeepInRegistry(parent);
                if (status != ERROR_SUCCESS)
                    LogWarn("[GpuTurns] The stuck GPU scheduling cannot be remembered until the restart (error=%ld)",
                            static_cast<long>(status));
                return status == ERROR_SUCCESS;
            }};
}

StuckGpuScheduling::StuckGpuScheduling() : StuckGpuScheduling(VolatileRegistryMemory(kApplication)) {}

StuckGpuScheduling::StuckGpuScheduling(UntilRestart memory) : memory_(std::move(memory)) {}

bool StuckGpuScheduling::Since(bool found) {
    if (!asked_) {
        asked_ = true;
        stuck_ = memory_.recall();
        if (stuck_)
            LogInfo("[GpuTurns] An earlier recording found GPU scheduling stuck; the PC was not restarted since");
    }
    if (found && !stuck_) {
        stuck_ = true;
        if (memory_.keep())
            LogInfo("[GpuTurns] GPU scheduling is stuck; remembered until the PC restarts");
    }
    return stuck_;
}

}  // namespace ce::engine
