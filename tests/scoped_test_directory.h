#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

namespace ce::test_support {

// Deletes a test's folder and everything in it, a link itself and never what it points at. The library's remove_all gives
// up at a directory junction, so every run of a fixture with one used to leave its folder behind. False when something
// could not be deleted.
inline bool RemoveTestTree(const std::filesystem::path& path) noexcept try {
    const DWORD attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES)
        return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND;
    if ((attributes & FILE_ATTRIBUTE_READONLY) != 0)
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
        return DeleteFileW(path.c_str()) != FALSE;
    bool complete = true;
    if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        std::vector<std::filesystem::path> entries;
        std::error_code error;
        for (std::filesystem::directory_iterator entry(path, error), end; !error && entry != end; entry.increment(error))
            entries.push_back(entry->path());
        complete = !error;
        for (const std::filesystem::path& entry : entries)
            complete = RemoveTestTree(entry) && complete;
    }
    return RemoveDirectoryW(path.c_str()) != FALSE && complete;
} catch (...) {
    return false;
}

// Own only a directory this instance created exclusively. Windows can still
// retire a deleted DLL/file after its last handle closes, so neither a clock
// tick nor a fixed test name is a safe lifetime identifier. A directory removed
// while another process (antivirus, indexer, a just-exited child) still holds a
// handle stays delete-pending, and creating that name again fails with
// ERROR_ACCESS_DENIED until the handle closes: fixtures that deleted and
// recreated one fixed name per test failed exactly that way. Never reuse a
// name; a delete-pending leftover of an earlier process with the same id is
// skipped like an existing directory.
class ScopedTestDirectory {
public:
    explicit ScopedTestDirectory(const char* prefix) {
        static std::atomic<uint64_t> sequence{0};
        constexpr int kMaxUnusableNames = 64;
        const auto parent = std::filesystem::temp_directory_path();
        for (int unusable = 0;;) {
            path_ = parent / (std::string(prefix) + "_" + std::to_string(GetCurrentProcessId()) + "_" +
                              std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)));
            std::error_code error;
            if (std::filesystem::create_directory(path_, error))
                break;
            const bool deletePending = error == std::errc::permission_denied ||
                                       (error.category() == std::system_category() &&
                                        error.value() == ERROR_ACCESS_DENIED);
            if (error && (!deletePending || ++unusable >= kMaxUnusableNames))
                throw std::filesystem::filesystem_error("create test directory", path_, error);
        }
    }

    ~ScopedTestDirectory() {
        RemoveTestTree(path_);
    }

    ScopedTestDirectory(const ScopedTestDirectory&) = delete;
    ScopedTestDirectory& operator=(const ScopedTestDirectory&) = delete;

    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

}  // namespace ce::test_support
