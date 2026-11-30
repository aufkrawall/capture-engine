#pragma once

// Which fact may suppress native low-latency pacing.
//
// NvAPI's D3D entry points pace the device they are handed and NvAPI's Vulkan entry points
// pace the VkDevice they are handed, so the question is never "does this process map a
// wrapper DLL": a native D3D12 title can map DXVK's d3d11.dll for a D3D11 UI path and still
// present on a real NVIDIA device. The fact is per implementation instead:
//
//   * a device implemented by a d3d11.dll from outside the system directory has no NVIDIA
//     D3D11 device behind it. DXVK, DXUP and any future D3D11 replacement ship their own
//     d3d11.dll, so the module's identity decides - not a version string or a project name;
//   * a Vulkan instance whose engine name announces a D3D->Vulkan translation layer
//     presents another API's frames, which the Vulkan layer reads at vkCreateInstance
//     (the vkd3d precedent sits next to it in vulkan_flip_metering_bridge_policy.h).
//
// Each binary answers for itself - the hook DLL from the device it is handed, the Vulkan
// layer from the instance engine name - and neither ever remembers a negative answer, so a
// replacement that appears after the first device is still caught.

// clang-format off
#include <windows.h>
// clang-format on
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace ce::reflex_translation_wrapper {

inline char LowerAscii(char value) {
    return value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value;
}

inline bool EqualsIgnoreCase(const char* lhs, const char* rhs) {
    if (!lhs || !rhs) {
        return false;
    }
    while (*lhs && *rhs) {
        if (LowerAscii(*lhs++) != LowerAscii(*rhs++)) {
            return false;
        }
    }
    return *lhs == '\0' && *rhs == '\0';
}

// `length` is the prefix's own length; the caller has already bounded `text`.
inline bool EqualsIgnoreCasePrefix(const char* text, const char* prefix, size_t length) {
    if (!text || !prefix) {
        return false;
    }
    for (size_t index = 0; index < length; ++index) {
        if (LowerAscii(text[index]) != LowerAscii(prefix[index])) {
            return false;
        }
    }
    return true;
}

// `modulePath` ends at the file name; everything after the last separator is the file.
inline const char* FileNameOfPath(const char* path) {
    if (!path) {
        return nullptr;
    }
    const char* fileName = path;
    for (const char* cursor = path; *cursor; ++cursor) {
        if (*cursor == '\\' || *cursor == '/') {
            fileName = cursor + 1;
        }
    }
    return fileName;
}

// The system directory this process runs against: System32 for the hook DLL and the layer,
// SysWOW64 for a 32-bit build. Every comparison below uses what this process would load.
inline const char* SystemDirectoryPath() {
    static const char* cached = [] {
        static char directory[MAX_PATH + 1] = {};
        UINT length = GetSystemDirectoryA(directory, MAX_PATH);
        if (length == 0 || length >= MAX_PATH) {
            directory[0] = '\0';
            return static_cast<const char*>(directory);
        }
        while (length > 0 && (directory[length - 1] == '\\' || directory[length - 1] == '/')) {
            directory[length - 1] = '\0';
            --length;
        }
        return static_cast<const char*>(directory);
    }();
    return cached;
}

// Microsoft's own system DLLs live under the system directory; every replacement ships its
// own copy next to the executable, so the path - not the version resource - decides.
inline bool IsSystemDirectoryPath(const char* modulePath) {
    const char* systemDirectory = SystemDirectoryPath();
    if (!modulePath || !modulePath[0] || !systemDirectory || !systemDirectory[0]) {
        return false;
    }
    const size_t length = std::strlen(systemDirectory);
    if (std::strlen(modulePath) <= length || !EqualsIgnoreCasePrefix(modulePath, systemDirectory, length)) {
        return false;
    }
    return modulePath[length] == '\\' || modulePath[length] == '/';
}

// True when the module that implements the device is a d3d11.dll from outside the system
// directory, i.e. a D3D11 implementation that is not Microsoft's. System32's own d3d11.dll
// (native Direct3D 11), a d3d12.dll or D3D12Core.dll (the D3D12 device path) and a
// ReShade-style DXGI proxy (whose vtable entries live in its own dxgi.dll) never match.
inline bool IsReplacementD3D11ImplementationPath(const char* modulePath) {
    const char* fileName = FileNameOfPath(modulePath);
    if (!fileName || !EqualsIgnoreCase(fileName, "d3d11.dll")) {
        return false;
    }
    return !IsSystemDirectoryPath(modulePath);
}

// VkApplicationInfo::pEngineName of a runtime that presents a D3D11 application's frames on
// Vulkan. DXVK names itself "DXVK"; there is no Vulkan-native low-latency consumer in such a
// process (dxvk-nvapi drives the D3D contract instead), so nothing here may pace it. A
// native Vulkan game names its own engine and keeps every native path.
inline bool IsD3D11TranslationEngine(const char* engineName) {
    return engineName && EqualsIgnoreCase(engineName, "dxvk");
}

inline bool IsReadableRange(const void* address, size_t size) {
    if (!address || size == 0) {
        return false;
    }

    MEMORY_BASIC_INFORMATION memory = {};
    if (VirtualQuery(address, &memory, sizeof(memory)) != sizeof(memory) || memory.State != MEM_COMMIT ||
        (memory.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) {
        return false;
    }

    const uintptr_t start = reinterpret_cast<uintptr_t>(address);
    const uintptr_t end = start + size;
    const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(memory.BaseAddress) + memory.RegionSize;
    return end >= start && end <= regionEnd;
}

// A COM object's first word is its vtable. Read defensively: callers hand over whatever the
// graphics hook has, and tests hand over opaque values.
inline bool TryReadComVtableEntry(IUnknown* device, void** firstEntry) {
    if (!firstEntry) {
        return false;
    }
    *firstEntry = nullptr;
    if (!IsReadableRange(device, sizeof(void*))) {
        return false;
    }

    void* const* vtable = nullptr;
    std::memcpy(&vtable, device, sizeof(vtable));
    if (!vtable || !IsReadableRange(vtable, sizeof(void*))) {
        return false;
    }

    void* entry = nullptr;
    std::memcpy(&entry, vtable, sizeof(entry));
    if (!entry) {
        return false;
    }
    *firstEntry = entry;
    return true;
}

// The module that implements this device, i.e. the D3D runtime or the replacement behind it.
inline bool TryGetImplementationModulePath(IUnknown* device, char* path, size_t pathLen) {
    if (!path || pathLen == 0) {
        return false;
    }
    path[0] = '\0';

    void* entry = nullptr;
    if (!TryReadComVtableEntry(device, &entry)) {
        return false;
    }

    HMODULE module = nullptr;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(entry), &module) ||
        !module) {
        return false;
    }

    char loaded[MAX_PATH + 1] = {};
    if (GetModuleFileNameA(module, loaded, MAX_PATH) == 0) {
        return false;
    }
    std::snprintf(path, pathLen, "%s", loaded);
    return path[0] != '\0';
}

}  // namespace ce::reflex_translation_wrapper
