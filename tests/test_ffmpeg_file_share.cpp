// FFmpeg's Windows file protocol opens files with every share flag (tools/patches/ffmpeg/
// 0008-win32-file-open-share-delete.patch). Unpatched, _wsopen shares only read and write, so a file
// FFmpeg held open - a Library probe or thumbnail, a post-mux probe - made its owner's rename fail with
// ERROR_SHARING_VIOLATION, and a writer could not open a file whose owner holds DELETE access.
#include <gtest/gtest.h>

#include <windows.h>

#include <atomic>
#include <cstring>
#include <filesystem>
#include <string>

extern "C" {
#include <libavformat/avio.h>
#include <libavutil/error.h>
}

namespace {

std::string Utf8(const std::filesystem::path& path) {
    const std::wstring wide = path.wstring();
    const int bytes =
        WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(static_cast<size_t>(bytes), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), utf8.data(), bytes, nullptr,
                        nullptr);
    return utf8;
}

class FfmpegFileShareTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<uint64_t> s_counter{0};
        // An earlier process with this id may have left its folder behind (seen once, 2026-12-18): take the next name.
        bool created = false;
        for (int attempt = 0; attempt < 100 && !created; ++attempt) {
            directory_ = std::filesystem::temp_directory_path() /
                         (L"ce_ffmpeg_share_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
                          std::to_wstring(++s_counter) + L"_ä中");
            created = std::filesystem::create_directories(directory_);
        }
        ASSERT_TRUE(created);
    }

    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(directory_, error);
    }

    void WriteFile(const std::filesystem::path& path, const std::string& bytes) {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(file, INVALID_HANDLE_VALUE);
        DWORD written = 0;
        ASSERT_TRUE(::WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr));
        CloseHandle(file);
    }

    std::filesystem::path directory_;
};

}  // namespace

TEST_F(FfmpegFileShareTest, OpenReaderDoesNotBlockTheOwnersRenameOrDelete) {
    const std::filesystem::path original = directory_ / L"capture_stage_1.mkv";
    const std::filesystem::path renamed = directory_ / L"capture_1.mkv";
    WriteFile(original, "matroska-bytes");

    AVIOContext* reader = nullptr;
    ASSERT_GE(avio_open(&reader, Utf8(original).c_str(), AVIO_FLAG_READ), 0);
    unsigned char first[8] = {};
    EXPECT_EQ(avio_read(reader, first, 8), 8);

    EXPECT_TRUE(MoveFileExW(original.c_str(), renamed.c_str(), 0)) << "error=" << GetLastError();
    EXPECT_TRUE(DeleteFileW(renamed.c_str())) << "error=" << GetLastError();
    EXPECT_EQ(avio_read(reader, first, 6), 6);  // the open handle keeps reading the renamed, delete-pending file
    EXPECT_EQ(std::memcmp(first, "-bytes", 6), 0);
    avio_closep(&reader);

    EXPECT_FALSE(std::filesystem::exists(original));
    EXPECT_FALSE(std::filesystem::exists(renamed));
}

TEST_F(FfmpegFileShareTest, WriterCoexistsWithAnOwnerHoldingDeleteAccessThatRenamesThroughItsHandle) {
    // The shape of a capture reservation: an owner handle with DELETE access that shares read and write only.
    const std::filesystem::path staging = directory_ / L"capture_stage_2.mka";
    HANDLE owner = CreateFileW(staging.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(owner, INVALID_HANDLE_VALUE);

    AVIOContext* writer = nullptr;
    ASSERT_GE(avio_open(&writer, Utf8(staging).c_str(), AVIO_FLAG_WRITE), 0);
    avio_write(writer, reinterpret_cast<const unsigned char*>("audio-payload"), 13);
    ASSERT_EQ(avio_closep(&writer), 0);

    const std::wstring finalName = (directory_ / L"capture_audio_2.mka").wstring();
    std::string buffer(sizeof(FILE_RENAME_INFO) + finalName.size() * sizeof(wchar_t), '\0');
    auto* rename = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
    rename->ReplaceIfExists = FALSE;
    rename->FileNameLength = static_cast<DWORD>(finalName.size() * sizeof(wchar_t));
    std::memcpy(rename->FileName, finalName.c_str(), rename->FileNameLength);
    EXPECT_TRUE(SetFileInformationByHandle(owner, FileRenameInfo, rename, static_cast<DWORD>(buffer.size())))
        << "error=" << GetLastError();
    CloseHandle(owner);

    EXPECT_FALSE(std::filesystem::exists(staging));
    EXPECT_EQ(std::filesystem::file_size(finalName), 13u);
}

TEST_F(FfmpegFileShareTest, OpenFlagsKeepTheirCrtMeaning) {
    const std::filesystem::path path = directory_ / L"existing.bin";
    AVIOContext* context = nullptr;
    EXPECT_EQ(avio_open(&context, Utf8(path).c_str(), AVIO_FLAG_READ), AVERROR(ENOENT));

    WriteFile(path, "a much longer original payload");
    ASSERT_GE(avio_open(&context, Utf8(path).c_str(), AVIO_FLAG_WRITE), 0);  // O_CREAT | O_TRUNC
    avio_write(context, reinterpret_cast<const unsigned char*>("short"), 5);
    ASSERT_EQ(avio_closep(&context), 0);
    EXPECT_EQ(std::filesystem::file_size(path), 5u);

    ASSERT_GE(avio_open(&context, Utf8(path).c_str(), AVIO_FLAG_READ), 0);
    EXPECT_EQ(avio_size(context), 5);
    ASSERT_EQ(avio_closep(&context), 0);
}
