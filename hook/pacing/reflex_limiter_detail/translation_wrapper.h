#pragma once

// Which fact may suppress native low-latency pacing, and when it is known.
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
// The probe is tri-state on purpose: "native" and "replacement" are answers, anything else
// (an opaque pointer, a module already unloaded, a truncated path, a failing
// GetSystemDirectoryA) is not, and callers must keep the fact unknown and ask again rather
// than conclude from a failed probe.

// clang-format off
#include <windows.h>
// clang-format on
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace ce::reflex_translation_wrapper {

// What the module implementing a device says about this present path.
enum class ImplementationDecision {
    // The probe could not answer. Never cached: the next device or the next hand-over of
    // the same device asks again.
    kUnresolved,
    // Microsoft's own implementation: a native D3D11 device (the system's d3d11.dll), a
    // D3D12 device (d3d12.dll/D3D12Core.dll), or a device whose vtable an overlay proxy
    // owns. Native low-latency pacing stays available.
    kNative,
    // A d3d11.dll from outside the system directory, i.e. a D3D11 implementation that is
    // not Microsoft's. Nothing may pace a device behind it.
    kReplacementD3D11,
};

enum class SystemDirectoryKind {
    kUnknown,  // the system directory could not be read, so the answer is not known
    kInside,
    kOutside,
};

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

// A module path may reach us in NT/verbatim form ("\\?\C:\Windows\System32\d3d11.dll",
// "\??\C:\..."); the comparison below is against the plain system directory.
inline const char* NormalizedModulePath(const char* modulePath) {
    if (!modulePath) {
        return nullptr;
    }
    if (std::strlen(modulePath) < 4) {
        return modulePath;
    }
    const bool verbatim = modulePath[0] == '\\' && modulePath[1] == '\\' && modulePath[2] == '?' && modulePath[3] == '\\';
    const bool ntNamespace =
        modulePath[0] == '\\' && modulePath[1] == '?' && modulePath[2] == '?' && modulePath[3] == '\\';
    return verbatim || ntNamespace ? modulePath + 4 : modulePath;
}

// Everything after the last separator is the file name.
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
// SysWOW64 for a 32-bit build. Empty when it cannot be read, which the caller must treat as
// "no answer" rather than "outside".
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

inline SystemDirectoryKind ClassifySystemDirectory(const char* modulePath) {
    const char* normalized = NormalizedModulePath(modulePath);
    const char* systemDirectory = SystemDirectoryPath();
    if (!normalized || !normalized[0] || !systemDirectory || !systemDirectory[0]) {
        // A directory that cannot be read is not evidence of anything.
        return SystemDirectoryKind::kUnknown;
    }
    const size_t length = std::strlen(systemDirectory);
    if (std::strlen(normalized) <= length) {
        return SystemDirectoryKind::kOutside;
    }
    if (!EqualsIgnoreCasePrefix(normalized, systemDirectory, length)) {
        return SystemDirectoryKind::kOutside;
    }
    return normalized[length] == '\\' || normalized[length] == '/' ? SystemDirectoryKind::kInside
                                                                  : SystemDirectoryKind::kOutside;
}

// Whether this process presents through Vulkan at all. The discriminator that makes a replacement
// d3d11.dll the fact we need: a wrapper that translates to Vulkan cannot host a native NVIDIA
// device, while a proxy that keeps Direct3D real (a d3d11.dll-shaped shim over the genuine driver)
// has one and must keep its native low-latency pacing.
inline bool ProcessPresentsThroughVulkan() {
    return GetModuleHandleW(L"vulkan-1.dll") != nullptr;
}

// Whether the d3d11.dll this process has loaded is someone else's. A Vulkan instance's engine name
// is read before such a DLL may be resident - DXVK creates its instance when the game creates its
// device - so a name nothing recognises cannot rule one out on its own; this is what a caller asks
// before it turns that name into the permitting answer an installed IAT patch hangs on. A path that
// cannot be read counts as a replacement: this answer only ever withholds a permission.
inline bool MapsReplacementD3D11Implementation() {
    HMODULE module = GetModuleHandleA("d3d11.dll");
    if (!module) {
        return false;
    }
    char loaded[MAX_PATH + 1] = {};
    const DWORD length = GetModuleFileNameA(module, loaded, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        return true;
    }
    return ClassifySystemDirectory(loaded) == SystemDirectoryKind::kOutside;
}

// The decision for one implementation path. A path that cannot be read, a file that is not
// a d3d11.dll and a d3d11.dll under the system directory are three different answers: the
// first leaves the fact unknown, the other two are conclusive.
inline ImplementationDecision DecideDeviceImplementation(const char* modulePath, bool presentsThroughVulkan) {
    const char* normalized = NormalizedModulePath(modulePath);
    const char* fileName = FileNameOfPath(normalized);
    if (!fileName || !fileName[0]) {
        return ImplementationDecision::kUnresolved;
    }
    if (!EqualsIgnoreCase(fileName, "d3d11.dll")) {
        // d3d12.dll, D3D12Core.dll and an overlay's own dxgi.dll all land here: the device
        // is not implemented by a replacement D3D11 runtime.
        return ImplementationDecision::kNative;
    }
    switch (ClassifySystemDirectory(normalized)) {
        case SystemDirectoryKind::kInside:
            return ImplementationDecision::kNative;
        case SystemDirectoryKind::kOutside:
            // Outside System32 is not enough on its own: only a d3d11.dll that itself presents
            // through Vulkan has no NVIDIA Direct3D device underneath it.
            return presentsThroughVulkan ? ImplementationDecision::kReplacementD3D11
                                         : ImplementationDecision::kNative;
        case SystemDirectoryKind::kUnknown:
            break;
    }
    return ImplementationDecision::kUnresolved;
}

// The engine names D3D->Vulkan translation layers put into VkApplicationInfo::pEngineName:
// DXVK names itself "DXVK", vkd3d and vkd3d-proton name themselves "vkd3d" (see
// vulkan_flip_metering_bridge_policy.h). A D3D11 application presented through one of them has
// no NVIDIA D3D11 device, so no NvAPI D3D entry point can pace it. It does have a Vulkan
// low-latency consumer: dxvk-nvapi translates the application's own NvAPI_D3D_SetSleepMode and
// NvAPI_D3D_Sleep into vkSetLatencySleepModeNV/vkLatencySleepNV on its VkDevice, and CE's layer
// sees those calls. So this name gates the state CE would create itself, never the state the
// application already drives. A native Vulkan game names its own engine and keeps every native
// path.
inline bool IsD3DToVulkanTranslationEngine(const char* engineName) {
    if (!engineName) {
        return false;
    }
    return EqualsIgnoreCase(engineName, "dxvk") || EqualsIgnoreCase(engineName, "vkd3d");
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

    constexpr DWORD kReadable = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ |
                                PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
    if ((memory.Protect & kReadable) == 0) {
        // PAGE_EXECUTE alone is not readable; reading it would fault.
        return false;
    }

    const uintptr_t start = reinterpret_cast<uintptr_t>(address);
    const uintptr_t end = start + size;
    const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(memory.BaseAddress) + memory.RegionSize;
    return end >= start && end <= regionEnd;
}

// A COM object's first word is its function table. Read defensively: callers hand over whatever the
// graphics hook has, and tests hand over opaque values.
inline bool TryReadComVtable(IUnknown* device, void* const** vtable) {
    if (!vtable) {
        return false;
    }
    *vtable = nullptr;
    if (!IsReadableRange(device, sizeof(void*))) {
        return false;
    }

    void* const* table = nullptr;
    // The casts below are type-level only: memcpy still reads the object's own first word as
    // bytes, so the class is never copied as a class and the address it is given is unchanged.
    std::memcpy(static_cast<void*>(&table), static_cast<const void*>(device), sizeof(table));
    if (!table || !IsReadableRange(static_cast<const void*>(table), sizeof(void*))) {
        return false;
    }
    *vtable = table;
    return true;
}

// The first entry of a readable table, null when it cannot be read or is empty.
inline const void* FirstTableEntry(void* const* vtable) {
    if (!vtable || !IsReadableRange(static_cast<const void*>(vtable), sizeof(void*))) {
        return nullptr;
    }
    void* entry = nullptr;
    std::memcpy(static_cast<void*>(&entry), static_cast<const void*>(vtable), sizeof(entry));
    return entry;
}

// A code address in this module. CE's own vtable hooks resolve here - InstallD3D11IdentityQueryHook
// replaces slot 0 in place on every device and context it hooks - so a table entry that points here
// describes CE's detour, never the object's implementation.
inline void OwnModuleCodeMarker() {}

inline HMODULE ModuleOfAddress(const void* address) {
    HMODULE module = nullptr;
    if (!address) {
        return nullptr;
    }
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCSTR>(address), &module)) {
        return nullptr;
    }
    return module;
}

inline HMODULE OwnModule() {
    static HMODULE cached = ModuleOfAddress(reinterpret_cast<const void*>(&OwnModuleCodeMarker));
    return cached;
}

// The module that implements this device, i.e. the D3D runtime or the replacement behind it.
// False means the probe could not answer (unreadable object, module gone, truncated path),
// which callers must not cache.
inline bool TryGetImplementationModulePath(IUnknown* device, char* path, size_t pathLen) {
    if (!path || pathLen == 0) {
        return false;
    }
    path[0] = '\0';

    void* const* vtable = nullptr;
    if (!TryReadComVtable(device, &vtable)) {
        return false;
    }

    // The table's own address names the module that implements the object, and it keeps naming it
    // after a slot hook: a vtable hook overwrites an entry in place and leaves the array where the
    // implementation put it. Resolving the first entry instead reads whatever a hook installed -
    // CE's own detour, since InstallD3D11IdentityQueryHook runs on every device this process hooks -
    // and CE's DLL is not a d3d11.dll, so every implementation behind it would answer "native",
    // which is the one answer that must never be reached by accident.
    HMODULE module = ModuleOfAddress(static_cast<const void*>(vtable));
    if (!module) {
        // A table that is not image memory - another tool copied it into its own heap - has no image
        // to be named by, so its first entry is the only evidence left. An entry in this module is
        // CE's own detour, or CE's dispatch table behind an adopted context: it says what CE
        // installed, never what implements the object, so it is no answer at all.
        const HMODULE entryModule = ModuleOfAddress(FirstTableEntry(vtable));
        if (entryModule && entryModule != OwnModule()) {
            module = entryModule;
        }
    }
    if (!module) {
        return false;
    }

    char loaded[MAX_PATH + 1] = {};
    const DWORD length = GetModuleFileNameA(module, loaded, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) {
        // A path that fills the buffer may be cut short, so its directory is not known.
        return false;
    }
    std::snprintf(path, pathLen, "%s", loaded);
    return path[0] != '\0';
}

}  // namespace ce::reflex_translation_wrapper
