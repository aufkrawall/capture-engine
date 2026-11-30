#include <gtest/gtest.h>

#include "common/capture/reserved_capture_output.h"
#include "test_environment_prerequisite.h"

#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>

namespace {

class ReservedCaptureOutputTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<uint64_t> s_Counter{0};
        directory =
            std::filesystem::temp_directory_path() /
            (L"capture_output_test_" + std::to_wstring(GetCurrentProcessId()) + L"_" +
             std::to_wstring(GetTickCount64()) + L"_" + std::to_wstring(++s_Counter));
        ASSERT_TRUE(std::filesystem::create_directories(directory));
    }

    void TearDown() override {
        std::error_code error;
        std::filesystem::remove_all(directory, error);
    }

    std::filesystem::path directory;
};

}  // namespace

TEST_F(ReservedCaptureOutputTest, ConfiguredDirectoryExpandsEnvironmentReferencesBeforeRelativeRule) {
    ASSERT_TRUE(SetEnvironmentVariableW(L"CE_CAPTURE_DIR_TEST_ROOT", directory.c_str()));
    const std::filesystem::path exeDirectory = directory / L"exe";

    const std::filesystem::path resolved =
        ce::capture_output::ResolveCaptureDirectory("%CE_CAPTURE_DIR_TEST_ROOT%\\Videos\\Capture Engine", exeDirectory);
    SetEnvironmentVariableW(L"CE_CAPTURE_DIR_TEST_ROOT", nullptr);

    EXPECT_EQ(resolved, directory / L"Videos" / L"Capture Engine");
    EXPECT_TRUE(std::filesystem::is_directory(resolved));
    EXPECT_FALSE(std::filesystem::exists(exeDirectory));
}

TEST_F(ReservedCaptureOutputTest, VideosTokenResolvesToTheVideosKnownFolder) {
    CE_SKIP_IF_VIDEOS_KNOWN_FOLDER_IS_UNAVAILABLE();
    PWSTR videos = nullptr;
    ASSERT_EQ(S_OK, SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_DEFAULT, nullptr, &videos));
    const std::filesystem::path videosFolder(videos);
    CoTaskMemFree(videos);

    const std::wstring leaf = L"ce_videos_token_test_" + directory.filename().wstring();
    const std::filesystem::path resolved =
        ce::capture_output::ResolveCaptureDirectory(std::filesystem::path(L"%videos%\\" + leaf).string(), directory);

    std::error_code error;
    const bool created = std::filesystem::is_directory(videosFolder / leaf, error);
    std::filesystem::remove(videosFolder / leaf, error);
    EXPECT_EQ(resolved, videosFolder / leaf);
    EXPECT_TRUE(created);
}

TEST_F(ReservedCaptureOutputTest, RealVideosEnvironmentVariableIsNotShadowedByTheToken) {
    ASSERT_TRUE(SetEnvironmentVariableW(L"VIDEOS", directory.c_str()));
    const std::filesystem::path resolved =
        ce::capture_output::ResolveCaptureDirectory("%VIDEOS%\\Capture Engine", directory / L"exe");
    SetEnvironmentVariableW(L"VIDEOS", nullptr);

    EXPECT_EQ(resolved, directory / L"Capture Engine");
}

TEST_F(ReservedCaptureOutputTest, DocumentsTokenExpandsToTheDocumentsKnownFolder) {
    PWSTR documents = nullptr;
    ASSERT_EQ(S_OK, SHGetKnownFolderPath(FOLDERID_Documents, KF_FLAG_DEFAULT, nullptr, &documents));
    const std::wstring documentsFolder(documents);
    CoTaskMemFree(documents);

    EXPECT_EQ(ce::capture_output::ExpandConfiguredPathReferences(L"%Documents%\\Capture Engine Benchmarks"),
              documentsFolder + L"\\Capture Engine Benchmarks");
    EXPECT_EQ(ce::capture_output::ExpandConfiguredPathReferences(L"D:\\Plain\\Path"), L"D:\\Plain\\Path");
}

TEST_F(ReservedCaptureOutputTest, UnknownReferencesStayUnexpanded) {
    SetEnvironmentVariableW(L"CE_CAPTURE_DIR_TEST_UNDEFINED", nullptr);
    EXPECT_EQ(ce::capture_output::ExpandConfiguredPathReferences(L"%CE_CAPTURE_DIR_TEST_UNDEFINED%\\x"),
              L"%CE_CAPTURE_DIR_TEST_UNDEFINED%\\x");
}

class ReservedCaptureOutputCollisionTest : public ReservedCaptureOutputTest,
                                           public ::testing::WithParamInterface<const wchar_t*> {};

TEST_P(ReservedCaptureOutputCollisionTest, IdenticalSeedsRetryWithoutChangingExistingFile) {
    const ce::capture_output::OutputNameSeed seed{13380163200123ull, 42, 7};
    auto first = ce::capture_output::ReservedCaptureOutput::ReserveForTesting(directory, L"capture", GetParam(), seed);
    ASSERT_TRUE(first);
    const std::filesystem::path sentinelPath = first.Path();
    ASSERT_TRUE(first.ReleaseToWriter());
    {
        std::ofstream sentinel(sentinelPath, std::ios::binary | std::ios::trunc);
        sentinel << "sentinel-bytes";
    }
    first.Publish();

    auto second = ce::capture_output::ReservedCaptureOutput::ReserveForTesting(directory, L"capture", GetParam(), seed);
    ASSERT_TRUE(second);
    EXPECT_NE(second.Path(), sentinelPath);

    std::ifstream sentinel(sentinelPath, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(sentinel)), std::istreambuf_iterator<char>());
    EXPECT_EQ(bytes, "sentinel-bytes");
}

INSTANTIATE_TEST_SUITE_P(VideoAudioAndScreenshots, ReservedCaptureOutputCollisionTest,
                         ::testing::Values(L"mkv", L"mka", L"png", L"avif"));

TEST_F(ReservedCaptureOutputTest, ReservationPreventsReplacementUntilPublication) {
    const ce::capture_output::OutputNameSeed seed{13380163200456ull, 43, 8};
    auto output = ce::capture_output::ReservedCaptureOutput::ReserveForTesting(directory, L"capture", L"mka", seed);
    ASSERT_TRUE(output);
    const std::filesystem::path path = output.Path();
    ASSERT_TRUE(output.ReleaseToWriter());
    const BOOL deletedWhileReserved = DeleteFileW(path.c_str());
    const DWORD deleteError = GetLastError();
    EXPECT_FALSE(deletedWhileReserved);
    EXPECT_EQ(deleteError, ERROR_SHARING_VIOLATION);

    output.Publish();
    ASSERT_TRUE(DeleteFileW(path.c_str()));
    {
        std::ofstream replacement(path, std::ios::binary);
        replacement << "replacement";
    }

    EXPECT_TRUE(std::filesystem::exists(path));
}

TEST_F(ReservedCaptureOutputTest, AtomicCommitPublishesOnlyOwnedStagingReservation) {
    const ce::capture_output::OutputNameSeed finalSeed{13380163200456ull, 43, 9};
    const ce::capture_output::OutputNameSeed stagingSeed{13380163200456ull, 43, 10};
    auto output =
        ce::capture_output::ReservedCaptureOutput::ReserveForTesting(directory, L"capture", L"avif", finalSeed);
    auto staging =
        ce::capture_output::ReservedCaptureOutput::ReserveForTesting(directory, L"capture_stage", L"part", stagingSeed);
    ASSERT_TRUE(output);
    ASSERT_TRUE(staging);
    const std::filesystem::path outputPath = output.Path();
    const std::filesystem::path stagingPath = staging.Path();
    ASSERT_TRUE(staging.ReleaseToWriter());
    {
        std::ofstream writer(stagingPath, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(writer);
        writer << "complete-staging-payload";
    }

    ASSERT_TRUE(output.CommitStagingFile(staging));
    EXPECT_FALSE(std::filesystem::exists(stagingPath));
    std::ifstream published(outputPath, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(published)), std::istreambuf_iterator<char>());
    EXPECT_EQ(bytes, "complete-staging-payload");
}

TEST_F(ReservedCaptureOutputTest, AtomicNewPathPublicationNeverExposesAFinalPlaceholder) {
    const ce::capture_output::OutputNameSeed stagingSeed{13380163200456ull, 43, 12};
    const ce::capture_output::OutputNameSeed finalSeed{13380163200456ull, 43, 13};
    auto staging =
        ce::capture_output::ReservedCaptureOutput::ReserveForTesting(directory, L"capture_stage", L"part",
                                                                    stagingSeed);
    ASSERT_TRUE(staging);
    const std::filesystem::path stagingPath = staging.Path();
    ASSERT_TRUE(staging.ReleaseToWriter());
    {
        std::ofstream writer(stagingPath, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(writer);
        writer << "complete-staging-payload";
    }

    for (const auto& entry : std::filesystem::directory_iterator(directory))
        EXPECT_NE(entry.path().extension(), L".png");
    ASSERT_TRUE(staging.PublishToNewPathForTesting(directory, L"capture", L"png", finalSeed));
    EXPECT_EQ(staging.Path().extension(), L".png");
    EXPECT_FALSE(std::filesystem::exists(stagingPath));
    std::ifstream published(staging.Path(), std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(published)), std::istreambuf_iterator<char>());
    EXPECT_EQ(bytes, "complete-staging-payload");
}

TEST_F(ReservedCaptureOutputTest, AtomicNewPathPublicationRetriesWithoutReplacingACollision) {
    const ce::capture_output::OutputNameSeed finalSeed{13380163200456ull, 43, 14};
    auto collision =
        ce::capture_output::ReservedCaptureOutput::ReserveForTesting(directory, L"capture", L"png", finalSeed);
    ASSERT_TRUE(collision);
    const std::filesystem::path collisionPath = collision.Path();
    ASSERT_TRUE(collision.ReleaseToWriter());
    {
        std::ofstream writer(collisionPath, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(writer);
        writer << "existing-output";
    }
    collision.Publish();

    const ce::capture_output::OutputNameSeed stagingSeed{13380163200456ull, 43, 15};
    auto staging =
        ce::capture_output::ReservedCaptureOutput::ReserveForTesting(directory, L"capture_stage", L"part",
                                                                    stagingSeed);
    ASSERT_TRUE(staging);
    ASSERT_TRUE(staging.ReleaseToWriter());
    {
        std::ofstream writer(staging.Path(), std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(writer);
        writer << "new-output";
    }

    ASSERT_TRUE(staging.PublishToNewPathForTesting(directory, L"capture", L"png", finalSeed));
    EXPECT_NE(staging.Path(), collisionPath);
    std::ifstream existing(collisionPath, std::ios::binary);
    std::string existingBytes((std::istreambuf_iterator<char>(existing)), std::istreambuf_iterator<char>());
    EXPECT_EQ(existingBytes, "existing-output");
    std::ifstream published(staging.Path(), std::ios::binary);
    std::string publishedBytes((std::istreambuf_iterator<char>(published)), std::istreambuf_iterator<char>());
    EXPECT_EQ(publishedBytes, "new-output");
}

TEST_F(ReservedCaptureOutputTest, RejectsFilenameComponentsThatCouldEscapeTheCaptureDirectory) {
    const ce::capture_output::OutputNameSeed seed{13380163200456ull, 43, 11};
    EXPECT_FALSE(ce::capture_output::ReservedCaptureOutput::ReserveForTesting(directory, L"../capture", L"mkv", seed));
    EXPECT_FALSE(ce::capture_output::ReservedCaptureOutput::ReserveForTesting(directory, L"capture", L"../mkv", seed));
    EXPECT_TRUE(std::filesystem::is_empty(directory));
}

TEST_F(ReservedCaptureOutputTest, RecordingOutputPrefixSanitizesAndReplacesCapture) {
    using ce::capture_output::RecordingOutputPrefix;

    EXPECT_EQ(RecordingOutputPrefix("hots", L"capture"), L"hots");
    EXPECT_EQ(RecordingOutputPrefix("Strange Brigade DX12", L"capture"), L"Strange Brigade DX12");
    EXPECT_EQ(RecordingOutputPrefix("", L"capture"), L"capture");

    // Audio-only mode substitutes "capture" with the profile name and appends "_audio"
    EXPECT_EQ(RecordingOutputPrefix("hots", L"capture_audio"), L"hots_audio");
    EXPECT_EQ(RecordingOutputPrefix("Strange Brigade DX12", L"capture_audio"), L"Strange Brigade DX12_audio");
    EXPECT_EQ(RecordingOutputPrefix("", L"capture_audio"), L"capture_audio");

    // Whitespace trimming and invalid character substitution
    EXPECT_EQ(RecordingOutputPrefix("  Heroes of the Storm  ", L"capture"), L"Heroes of the Storm");
    EXPECT_EQ(RecordingOutputPrefix("Game: Subtitle / DX12", L"capture"), L"Game_ Subtitle _ DX12");
    EXPECT_EQ(RecordingOutputPrefix("   ", L"capture"), L"capture");
    EXPECT_EQ(RecordingOutputPrefix("...", L"capture"), L"capture");

    // Long names are capped within 64 characters
    const std::string longName(100, 'x');
    const std::wstring longPrefix = RecordingOutputPrefix(longName, L"capture");
    EXPECT_EQ(longPrefix.size(), 64u);
    const std::wstring longAudioPrefix = RecordingOutputPrefix(longName, L"capture_audio");
    EXPECT_EQ(longAudioPrefix.size(), 64u);
    EXPECT_EQ(longAudioPrefix.substr(58), L"_audio");

    const std::string emoji = "\xF0\x9F\x98\x80";
    EXPECT_EQ(RecordingOutputPrefix(std::string(63, 'x') + emoji, L"capture"), std::wstring(63, L'x'));
    EXPECT_EQ(RecordingOutputPrefix(std::string(57, 'x') + emoji, L"capture_audio"), std::wstring(57, L'x') + L"_audio");
    EXPECT_EQ(RecordingOutputPrefix(std::string(62, 'x') + emoji, L"capture").size(), 64u);
}

TEST_F(ReservedCaptureOutputTest, AtomicNewPathPublicationSupportsProfileNamesWithSpaces) {
    const ce::capture_output::OutputNameSeed stagingSeed{13380163200456ull, 43, 16};
    const ce::capture_output::OutputNameSeed finalSeed{13380163200456ull, 43, 17};
    auto staging =
        ce::capture_output::ReservedCaptureOutput::ReserveForTesting(directory, L"capture_stage", L"mkv",
                                                                    stagingSeed);
    ASSERT_TRUE(staging);
    const std::filesystem::path stagingPath = staging.Path();
    ASSERT_TRUE(staging.ReleaseToWriter());
    {
        std::ofstream writer(stagingPath, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(writer);
        writer << "strange-brigade-dx12-frame-bytes";
    }

    const std::wstring profilePrefix = ce::capture_output::RecordingOutputPrefix("Strange Brigade DX12", L"capture");
    ASSERT_TRUE(staging.PublishToNewPathForTesting(directory, profilePrefix, L"mkv", finalSeed));
    EXPECT_EQ(staging.Path().extension(), L".mkv");
    EXPECT_EQ(staging.Path().filename().wstring().rfind(L"Strange Brigade DX12_", 0), 0u);
    EXPECT_FALSE(std::filesystem::exists(stagingPath));

    std::ifstream published(staging.Path(), std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(published)), std::istreambuf_iterator<char>());
    EXPECT_EQ(bytes, "strange-brigade-dx12-frame-bytes");
}
