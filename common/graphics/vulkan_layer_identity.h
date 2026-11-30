#pragma once

// Names and ownership of Capture Engine's Vulkan implicit-layer registration.
//
// Shared by the registration unit (common/graphics/vulkan_layer_registration.cpp) and by the
// uninstaller. The uninstaller must stay a standalone image that imports only Windows system DLLs
// (tools/build/build_installer.py), so nothing here may pull in a project library, logging or the
// Win32 registry API: names and pure predicates only.
//
// Ownership is the safety property: uninstall prunes implicit-layer entries and staged directories
// by these predicates and by nothing else, so a foreign layer's registration (Steam, OBS, RTSS, an
// AMD/NVIDIA loader layer) can never be disturbed by a Capture Engine uninstall.

#include <cstddef>
#include <string>
#include <string_view>

namespace ce::vulkan_layer_identity {

// The manifest files the Vulkan loader is pointed at, one per architecture. The legacy name is
// what pre-rename builds staged; an upgrade leaves it behind, so it is still ours to remove.
inline constexpr wchar_t kManifest64FileName[] = L"VK_LAYER_CE_overlay.json";
inline constexpr wchar_t kManifest32FileName[] = L"VK_LAYER_CE_overlay_x86.json";
inline constexpr wchar_t kLegacyManifestFileName[] = L"VK_LAYER_CAPTURE_overlay.json";

// The loader's implicit-layer list, read by every Vulkan process on the machine.
inline constexpr wchar_t kImplicitLayersKey[] = L"SOFTWARE\\Khronos\\Vulkan\\ImplicitLayers";

// Per-user (under %LOCALAPPDATA%) or all-users (under %ProgramData%) staging root. Each build
// stages into its own "b<build number>" directory below it.
inline constexpr wchar_t kStagingSubdirectory[] = L"CaptureEngine\\vulkan_layers";

// A staging directory belongs to this product only when it is "b" followed by the build number.
inline constexpr wchar_t kStagingDirectoryPrefix = L'b';

inline constexpr wchar_t ToLowerAscii(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c - L'A' + L'a') : c;
}

inline bool EqualsIgnoreCase(std::wstring_view left, std::wstring_view right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t index = 0; index < left.size(); ++index) {
        if (ToLowerAscii(left[index]) != ToLowerAscii(right[index])) {
            return false;
        }
    }
    return true;
}

// The last path component, for a registry value name (a full path) or a bare file name.
inline std::wstring_view FileNameOf(std::wstring_view path) {
    const std::size_t separator = path.find_last_of(L"\\/");
    return separator == std::wstring_view::npos ? path : path.substr(separator + 1);
}

// True when a registry value name or path names one of OUR implicit-layer manifests.
inline bool IsOwnedManifestPath(std::wstring_view path) {
    const std::wstring_view fileName = FileNameOf(path);
    return EqualsIgnoreCase(fileName, kManifest64FileName) || EqualsIgnoreCase(fileName, kManifest32FileName) ||
           EqualsIgnoreCase(fileName, kLegacyManifestFileName);
}

// True when a staged directory name is one this product created and may delete: "b" and one or
// more decimal digits, nothing else. A near miss ("backup", "b", "bx1") is not ours.
inline bool IsStagingDirectoryName(std::wstring_view name) {
    if (name.size() < 2 || ToLowerAscii(name[0]) != kStagingDirectoryPrefix) {
        return false;
    }
    for (std::size_t index = 1; index < name.size(); ++index) {
        if (name[index] < L'0' || name[index] > L'9') {
            return false;
        }
    }
    return true;
}

}  // namespace ce::vulkan_layer_identity
