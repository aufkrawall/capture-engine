#include <gtest/gtest.h>

#include <windows.h>

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>

#include "captureengine/sensors/clr_interop.h"

// The runtime cannot be unloaded from a process again, so every test hosts it in a child: EXPECT_EXIT starts this
// executable anew for its statement. The child finds the parent's folder through the environment: it cannot delete a
// folder whose library it has loaded, so only the parent prepares and removes it.
namespace {

namespace fs = std::filesystem;

constexpr const char* kLibrary = "LibreHardwareMonitorLib.dll";
constexpr std::array<const char*, 4> kPluginFiles = {kLibrary, "System.Memory.dll", "System.Numerics.Vectors.dll",
                                                     "System.Runtime.CompilerServices.Unsafe.dll"};

fs::path PluginSource() {
    return fs::current_path() / "plugins" / "LibreHardwareMonitor";
}

constexpr const wchar_t* kFolderVariable = L"CE_TEST_CLR_INTEROP_FOLDER";

class ScopedFolder {
public:
    ScopedFolder() {
        std::array<wchar_t, 1024> inherited{};
        const DWORD length =
            GetEnvironmentVariableW(kFolderVariable, inherited.data(), static_cast<DWORD>(inherited.size()));
        if (length > 0 && length < inherited.size()) {
            path_ = inherited.data();
            return;
        }
        owner_ = true;
        path_ = fs::temp_directory_path() / ("ce_clr_interop_" + std::to_string(GetCurrentProcessId()));
        fs::create_directories(path_);
        SetEnvironmentVariableW(kFolderVariable, path_.c_str());
    }
    ~ScopedFolder() {
        if (!owner_)
            return;
        SetEnvironmentVariableW(kFolderVariable, nullptr);
        std::error_code ignored;
        fs::remove_all(path_, ignored);
    }
    ScopedFolder(const ScopedFolder&) = delete;
    ScopedFolder& operator=(const ScopedFolder&) = delete;
    bool Owner() const {
        return owner_;
    }
    const fs::path& Path() const {
        return path_;
    }

private:
    fs::path path_;
    bool owner_ = false;
};

// What an unpacker that hands on the archive's origin leaves on every file.
bool MarkAsDownloaded(const fs::path& file) {
    const HANDLE stream = CreateFileW((file.wstring() + L":Zone.Identifier").c_str(), GENERIC_WRITE, 0, nullptr,
                                      CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (stream == INVALID_HANDLE_VALUE)
        return false;
    const std::string text = "[ZoneTransfer]\r\nZoneId=3\r\n";
    DWORD written = 0;
    const bool ok = WriteFile(stream, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) != FALSE;
    CloseHandle(stream);
    return ok && written == text.size();
}

// Ends the process: 0 when the object was created, 1 otherwise, with the reason on stderr.
[[noreturn]] void CreateAndExit(const fs::path& library, const wchar_t* typeName) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ce::clr::Host host;
    std::string token;
    if (!host.Start(token)) {
        fprintf(stderr, "host %s\n", token.c_str());
        fflush(stderr);
        _exit(3);
    }
    HRESULT status = E_FAIL;
    const ce::clr::Object object = host.CreateFromFile(library.wstring(), typeName, status);
    fprintf(stderr, "valid=%d status=0x%08lX\n", object.Valid() ? 1 : 0, static_cast<unsigned long>(status));
    fflush(stderr);
    _exit(object.Valid() ? 0 : 1);
}

}  // namespace

TEST(ClrInteropTest, LoadsASensorLibraryThatIsMarkedAsDownloaded) {
    if (!fs::exists(PluginSource() / kLibrary))
        GTEST_SKIP() << "the sensor library has not been fetched into plugins/LibreHardwareMonitor";
    const ScopedFolder folder;
    for (const char* file : kPluginFiles) {
        if (!folder.Owner())
            break;
        ASSERT_TRUE(fs::copy_file(PluginSource() / file, folder.Path() / file));
        ASSERT_TRUE(MarkAsDownloaded(folder.Path() / file));
    }
    EXPECT_EXIT(CreateAndExit(folder.Path() / kLibrary, L"LibreHardwareMonitor.Hardware.Computer"),
                testing::ExitedWithCode(0), "valid=1 status=0x00000000");
}

// The code must be the exception's own (COR_E_FILENOTFOUND, COR_E_ASSEMBLYEXPECTED), not that of the
// TargetInvocationException reflection wraps it in.
TEST(ClrInteropTest, ReportsWhyALibraryDidNotLoad) {
    const ScopedFolder folder;
    EXPECT_EXIT(CreateAndExit(folder.Path() / "absent.dll", L"Any.Type"), testing::ExitedWithCode(1),
                "valid=0 status=0x80070002");
    const fs::path damaged = folder.Path() / "damaged.dll";
    if (folder.Owner())
        std::ofstream(damaged, std::ios::binary) << "not a library";
    EXPECT_EXIT(CreateAndExit(damaged, L"Any.Type"), testing::ExitedWithCode(1), "valid=0 status=0x80131018");
}

TEST(ClrInteropTest, ReportsATypeTheLibraryDoesNotHave) {
    if (!fs::exists(PluginSource() / kLibrary))
        GTEST_SKIP() << "the sensor library has not been fetched into plugins/LibreHardwareMonitor";
    EXPECT_EXIT(CreateAndExit(PluginSource() / kLibrary, L"LibreHardwareMonitor.Hardware.NoSuchType"),
                testing::ExitedWithCode(1), "valid=0 status=0x80131522");
}
