#include "runtime/settings/settings_file_writer.h"
#include "runtime/settings/settings_store.h"
#include "common/ipc/elevation_windows.h"

#include <gtest/gtest.h>
#include <windows.h>

#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <string>

// How config.ini is written when its folder refuses a new file: the Program Files case of an unelevated runtime, where
// setup grants Modify on config.ini and nothing on the folder. Before settings_file_writer.h every commit there failed
// with IoError, so no web UI change (the first-run marker included) ever reached the file.

using ce::runtime::SettingsEdit;
using ce::runtime::SettingsFileWriter;
using ce::runtime::SettingsStore;
using ce::runtime::SettingsWriteRoute;

namespace {

std::string ReadAll(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

void WriteAll(const std::filesystem::path& path, const std::string& bytes) {
    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    file << bytes;
}

bool SetFolderDacl(const std::filesystem::path& folder, const std::wstring& sddl) {
    ce::elevation::Security security(sddl);
    return security.Descriptor() &&
           SetFileSecurityW(folder.c_str(), DACL_SECURITY_INFORMATION,
                            security.Descriptor()) != FALSE;
}

class SettingsFileWriterTest : public ::testing::Test {
protected:
    void SetUp() override {
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        root_ = std::filesystem::temp_directory_path() /
                ("settings_file_writer." + std::to_string(GetCurrentProcessId()) + "." + info->name());
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
        sid_ = ce::elevation::ProcessUserSid(GetCurrentProcess());
        ASSERT_FALSE(sid_.empty());
        folder_ = root_ / "install";
        journal_ = root_ / "journal";
        std::filesystem::create_directories(folder_);
        ASSERT_TRUE(SetFolderDacl(folder_, L"D:P(A;OICI;FA;;;" + sid_ + L")"));
        path_ = folder_ / "config.ini";
    }
    void TearDown() override {
        SetFolderDacl(folder_, L"D:P(A;OICI;FA;;;" + sid_ + L")");
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
    }

    // The folder lists and reads but takes no new file; config.ini keeps the full access it was created with, as the
    // installer's Users Modify entry gives it (SetFileSecurityW does not propagate to existing children).
    void LockFolder() {
        ASSERT_TRUE(SetFolderDacl(folder_, L"D:P(A;;0x1200a9;;;" + sid_ + L")"));
        ASSERT_FALSE(CreateDirectoryW((folder_ / "probe").c_str(), nullptr)) << "the folder still takes new entries";
    }

    std::unique_ptr<SettingsStore> Open() {
        return std::make_unique<SettingsStore>(path_.wstring(), nullptr, std::function<unsigned long()>{},
                                               journal_.wstring());
    }

    size_t FolderEntries() const {
        size_t count = 0;
        for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator(folder_))
            ++count;
        return count;
    }

    std::wstring sid_;
    std::filesystem::path root_;
    std::filesystem::path folder_;
    std::filesystem::path journal_;
    std::filesystem::path path_;
};

}  // namespace

TEST_F(SettingsFileWriterTest, ACommitInAFolderThatTakesNoNewFileRewritesTheFileInPlace) {
    WriteAll(path_, "; kept\r\n[Video]\r\nfps=60\r\n");
    LockFolder();
    auto store = Open();
    const auto result = store->Commit({SettingsEdit{"UI", "first_run_done", std::string("true")}}, store->Revision());
    ASSERT_EQ(result.status, ce::runtime::CommitStatus::Committed);
    EXPECT_EQ(store->Value("UI", "first_run_done"), std::optional<std::string>("true"));
    const std::string written = ReadAll(path_);
    EXPECT_NE(written.find("; kept\r\n[Video]\r\nfps=60\r\n"), std::string::npos);
    EXPECT_NE(written.find("first_run_done=true"), std::string::npos);
    EXPECT_EQ(FolderEntries(), 1u) << "no temporary file may stay behind";
    EXPECT_FALSE(std::filesystem::exists(SettingsFileWriter(path_.wstring(), journal_.wstring()).JournalPath()))
        << "the undo journal is removed once the rewrite is flushed";
}

TEST_F(SettingsFileWriterTest, AShorterTextCutsTheFileToItsNewLength) {
    WriteAll(path_, "[Video]\r\nfps=60\r\nbitrate=125Mbps\r\n");
    LockFolder();
    SettingsFileWriter writer(path_.wstring(), journal_.wstring());
    const auto result = writer.Write("[Video]\r\n", ReadAll(path_));
    EXPECT_EQ(result.route, SettingsWriteRoute::RewrittenInPlace);
    EXPECT_EQ(result.error, static_cast<unsigned long>(ERROR_ACCESS_DENIED));
    EXPECT_TRUE(result.journaled);
    EXPECT_EQ(ReadAll(path_), "[Video]\r\n");
}

TEST_F(SettingsFileWriterTest, AWritableFolderKeepsTheAtomicRenameAndNeverWritesAJournal) {
    WriteAll(path_, "[Video]\r\nfps=60\r\n");
    SettingsFileWriter writer(path_.wstring(), journal_.wstring());
    const auto result = writer.Write("[Video]\r\nfps=120\r\n", ReadAll(path_));
    EXPECT_EQ(result.route, SettingsWriteRoute::Replaced);
    EXPECT_EQ(ReadAll(path_), "[Video]\r\nfps=120\r\n");
    EXPECT_FALSE(std::filesystem::exists(journal_));
    EXPECT_EQ(FolderEntries(), 1u);
}

TEST_F(SettingsFileWriterTest, AFailedWriteReportsTheErrorAndLeavesNothing) {
    const std::filesystem::path missing = root_ / "gone" / "config.ini";
    SettingsFileWriter writer(missing.wstring(), journal_.wstring());
    const auto result = writer.Write("[Video]\r\n", "");
    EXPECT_EQ(result.route, SettingsWriteRoute::None);
    EXPECT_EQ(result.error, static_cast<unsigned long>(ERROR_PATH_NOT_FOUND));
    EXPECT_FALSE(std::filesystem::exists(journal_));
}

TEST_F(SettingsFileWriterTest, AnInterruptedRewriteIsRolledBackBeforeTheFirstRead) {
    WriteAll(path_, "[Video]\r\nfps=1");  // what a rewrite cut short leaves
    const std::wstring journal = SettingsFileWriter(path_.wstring(), journal_.wstring()).JournalPath();
    std::filesystem::create_directories(journal_);
    WriteAll(journal, "[Video]\r\nfps=60\r\n");
    LockFolder();
    auto store = Open();
    EXPECT_EQ(ReadAll(path_), "[Video]\r\nfps=60\r\n");
    EXPECT_EQ(store->Value("Video", "fps"), std::optional<std::string>("60"));
    EXPECT_FALSE(std::filesystem::exists(journal));
}

TEST_F(SettingsFileWriterTest, AJournalForAFileThatIsGoneIsDropped) {
    SettingsFileWriter writer(path_.wstring(), journal_.wstring());
    std::filesystem::create_directories(journal_);
    WriteAll(writer.JournalPath(), "[Video]\r\nfps=60\r\n");
    const auto recovery = writer.RecoverInterrupted();
    EXPECT_TRUE(recovery.found);
    EXPECT_FALSE(recovery.restored);
    EXPECT_EQ(recovery.error, 0u);
    EXPECT_FALSE(std::filesystem::exists(writer.JournalPath()));
    EXPECT_FALSE(std::filesystem::exists(path_));
}

TEST_F(SettingsFileWriterTest, AJournalNeverUndoesAFileThatReplacedTheTornOne) {
    // Setup's settings reset writes a new config.ini; the undo of a rewrite cut short before it must not bring the
    // old settings back.
    SettingsFileWriter writer(path_.wstring(), journal_.wstring());
    std::filesystem::create_directories(journal_);
    WriteAll(writer.JournalPath(), "[Video]\r\nfps=60\r\n");
    WriteAll(path_, "[Video]\r\nfps=auto\r\n");
    // The creation time setup stamps, an hour after the journal so that no clock granularity matters.
    const HANDLE file = CreateFileW(path_.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0,
                                    nullptr);
    ASSERT_NE(file, INVALID_HANDLE_VALUE);
    FILETIME created{};
    GetSystemTimeAsFileTime(&created);
    ULARGE_INTEGER later{};
    later.LowPart = created.dwLowDateTime;
    later.HighPart = created.dwHighDateTime;
    later.QuadPart += 36'000'000'000ull;
    created.dwLowDateTime = later.LowPart;
    created.dwHighDateTime = later.HighPart;
    EXPECT_TRUE(SetFileTime(file, &created, nullptr, nullptr));
    CloseHandle(file);

    const auto recovery = writer.RecoverInterrupted();
    EXPECT_TRUE(recovery.found);
    EXPECT_FALSE(recovery.restored);
    EXPECT_EQ(recovery.error, 0u);
    EXPECT_EQ(ReadAll(path_), "[Video]\r\nfps=auto\r\n");
    EXPECT_FALSE(std::filesystem::exists(writer.JournalPath()));
}

TEST_F(SettingsFileWriterTest, OneJournalPerTargetWhateverTheSpelling) {
    const SettingsFileWriter lower(L"C:\\Program Files\\Capture Engine\\config.ini", journal_.wstring());
    const SettingsFileWriter upper(L"c:/PROGRAM FILES/capture engine/CONFIG.INI", journal_.wstring());
    const SettingsFileWriter other(L"C:\\Program Files\\Capture Engine\\config.ini.new", journal_.wstring());
    EXPECT_EQ(lower.JournalPath(), upper.JournalPath());
    EXPECT_NE(lower.JournalPath(), other.JournalPath());
}
