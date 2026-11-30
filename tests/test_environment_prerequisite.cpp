#include "test_environment_prerequisite.h"

#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>

namespace ce::test_support {

namespace {

// The probe lives under the unit-test key root the Vulkan registration tests already use, so HKCU stays readable
// for a manual inspection; a volatile key never reaches the hive file.
constexpr wchar_t kProbeKey[] = L"SOFTWARE\\CaptureEngineTests\\EnvironmentPrerequisite";
constexpr wchar_t kProbeRoot[] = L"SOFTWARE\\CaptureEngineTests";

constexpr char kUserHiveSkipMessage[] =
    "HKCU\\Software is not writable in this session (RegCreateKeyExW reports ERROR_ACCESS_DENIED for the "
    "restricted account that runs the tests)";
constexpr char kVideosKnownFolderSkipMessage[] =
    "the Videos known folder does not resolve to a creatable directory in this session";

std::filesystem::path VideosKnownFolder() {
    PWSTR resolved = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_DEFAULT, nullptr, &resolved)))
        return {};
    const std::filesystem::path folder = resolved != nullptr ? std::filesystem::path(resolved)
                                                             : std::filesystem::path{};
    CoTaskMemFree(resolved);
    return folder;
}

}  // namespace

bool UserHiveIsWritable() {
    HKEY key = nullptr;
    const LONG created = RegCreateKeyExW(HKEY_CURRENT_USER, kProbeKey, 0, nullptr, REG_OPTION_VOLATILE,
                                         KEY_SET_VALUE | KEY_QUERY_VALUE, nullptr, &key, nullptr);
    if (key != nullptr)
        RegCloseKey(key);
    if (created != ERROR_SUCCESS)
        return false;

    RegDeleteKeyW(HKEY_CURRENT_USER, kProbeKey);
    // Leaves the root in place while another test key still sits in it; only an empty root this probe created goes.
    RegDeleteKeyW(HKEY_CURRENT_USER, kProbeRoot);
    return true;
}

bool VideosKnownFolderIsAvailable() {
    const std::filesystem::path folder = VideosKnownFolder();
    if (folder.empty())
        return false;

    // A name no other run shares: the probe reports whether the folder accepts a new entry, never whether one
    // specific name is taken.
    static std::atomic<uint32_t> s_Probe{0};
    for (int attempt = 0; attempt < 8; ++attempt) {
        const std::wstring name = L"ce_environment_probe_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                                  std::to_wstring(s_Probe.fetch_add(1));
        const std::filesystem::path probe = folder / name;
        std::error_code error;
        if (std::filesystem::create_directory(probe, error)) {
            std::filesystem::remove(probe, error);
            return true;
        }
        // A leftover entry of this name in an otherwise writable folder: probe the next name.
        if (!std::filesystem::exists(probe, error))
            return false;
    }
    return false;
}

void SkipIfUserHiveIsNotWritable() {
    if (!UserHiveIsWritable())
        GTEST_SKIP() << kUserHiveSkipMessage;
}

void SkipIfVideosKnownFolderIsUnavailable() {
    if (!VideosKnownFolderIsAvailable())
        GTEST_SKIP() << kVideosKnownFolderSkipMessage;
}

}  // namespace ce::test_support
